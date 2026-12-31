// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * The task scheduler: tasks really run, at their times and when somebody asks,
 * for programs, for scripts and for schtasks.exe.
 *
 *   tasks64.exe [slow]	"slow" has the tests that take minutes
 */
#define COBJMACROS
#include "wintest.h"
#include <initguid.h>
#include <oleauto.h>
#include <taskschd.h>

#define SCHED_S_HAS_NOT_RUN		((HRESULT)0x00041303)
#define SCHED_S_RUNNING			((HRESULT)0x00041301)
#define SCHED_S_TERMINATED		((HRESULT)0x00041306)
#define SCHED_E_NOT_RUNNING		((HRESULT)0x8004130b)
#define SCHED_E_MALFORMED		((HRESULT)0x8004131a)
#define SCHED_E_IS_DISABLED		((HRESULT)0x80041326)

static ITaskService *service;
static ITaskFolder *folder;
static WCHAR self[MAX_PATH], out[MAX_PATH];
static const VARIANT none = { .vt = VT_EMPTY };

/* what the tasks run: a line about itself in a file, then the exit code */
static int child(int argc, WCHAR **argv)
{
	DWORD session = 0, wait = _wtoi(argv[3]), written;
	WCHAR line[1024], desktop[64] = L"";
	TOKEN_ELEVATION elevation = {0};
	HANDLE token, file;
	DWORD size;
	int i;

	OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token);
	GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
	ProcessIdToSessionId(GetCurrentProcessId(), &session);
	GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
				  desktop, sizeof(desktop), &size);
	swprintf(line, 1024, L"elevated=%d desktop=%ls pid=%lu dir=", !!elevation.TokenIsElevated,
		 desktop, GetCurrentProcessId());
	GetCurrentDirectoryW(1024 - wcslen(line), line + wcslen(line));
	for (i = 5; i < argc; i++) {
		wcscat(line, L" [");
		wcscat(line, argv[i]);
		wcscat(line, L"]");
	}
	wcscat(line, L"\n");
	file = CreateFileW(argv[2], FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
			   OPEN_ALWAYS, 0, NULL);
	WriteFile(file, line, wcslen(line) * sizeof(WCHAR), &written, NULL);
	CloseHandle(file);
	Sleep(wait);
	return _wtoi(argv[4]);
}

/* the lines so far */
static int read_output(WCHAR *buf, DWORD chars)
{
	HANDLE file = CreateFileW(out, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
				  OPEN_EXISTING, 0, NULL);
	DWORD size = 0, i, lines = 0;

	buf[0] = 0;
	if (file == INVALID_HANDLE_VALUE)
		return 0;
	ReadFile(file, buf, (chars - 1) * sizeof(WCHAR), &size, NULL);
	CloseHandle(file);
	buf[size / sizeof(WCHAR)] = 0;
	for (i = 0; buf[i]; i++)
		lines += buf[i] == '\n';
	return lines;
}

static double slow = 1;	/* an emulated machine may need seconds to start a program */

static int wait_lines(int count, double limit, WCHAR *buf, DWORD chars)
{
	double end = seconds() + limit * slow;
	int lines;

	while ((lines = read_output(buf, chars)) < count && seconds() < end)
		Sleep(50);
	return lines;
}

static VARIANT vstr(const WCHAR *str)
{
	VARIANT var;

	V_VT(&var) = VT_BSTR;
	V_BSTR(&var) = SysAllocString(str);
	return var;
}

struct options {
	const WCHAR *triggers, *settings, *principal, *args;
	int wait, code;
};

static WCHAR *make_xml(const struct options *opt)
{
	static WCHAR xml[8192];

	swprintf(xml, 8192, L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\n"
		 L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\n"
		 L"<RegistrationInfo><Author>lsw</Author></RegistrationInfo>\n"
		 L"<Triggers>%ls</Triggers>\n"
		 L"<Principals><Principal id=\"Author\">%ls</Principal></Principals>\n"
		 L"<Settings><DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
		 L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>%ls</Settings>\n"
		 L"<Actions Context=\"Author\"><Exec><Command>%ls</Command>"
		 L"<Arguments>child \"%ls\" %d %d %ls</Arguments>"
		 L"<WorkingDirectory>C:\\windows</WorkingDirectory></Exec></Actions></Task>\n",
		 opt->triggers ? opt->triggers : L"",
		 opt->principal ? opt->principal : L"<LogonType>InteractiveToken</LogonType>",
		 opt->settings ? opt->settings : L"", self, out, opt->wait, opt->code,
		 opt->args ? opt->args : L"");
	return xml;
}

static HRESULT register_task(const WCHAR *name, const struct options *opt, IRegisteredTask **task)
{
	BSTR str = SysAllocString(name), xml = SysAllocString(make_xml(opt));
	HRESULT hr;

	*task = NULL;
	hr = ITaskFolder_RegisterTask(folder, str, xml, TASK_CREATE_OR_UPDATE, none, none,
				      TASK_LOGON_INTERACTIVE_TOKEN, none, task);
	SysFreeString(str);
	SysFreeString(xml);
	DeleteFileW(out);
	return hr;
}

static void remove_task(const WCHAR *name, IRegisteredTask *task)
{
	BSTR str = SysAllocString(name);
	HRESULT hr;

	if (task) {
		IRegisteredTask_Stop(task, 0);
		IRegisteredTask_Release(task);
	}
	hr = ITaskFolder_DeleteTask(folder, str, 0);
	CHECK(hr == S_OK, "%#lx", hr);
	SysFreeString(str);
}

static TASK_STATE wait_state(IRegisteredTask *task, TASK_STATE wanted, double limit)
{
	double end = seconds() + limit;
	TASK_STATE state;

	do {
		state = 0;
		IRegisteredTask_get_State(task, &state);
		if (state == wanted)
			break;
		Sleep(50);
	} while (seconds() < end);
	return state;
}

static void local_time(WCHAR *buf, int offset)
{
	FILETIME ft;
	SYSTEMTIME st;
	ULARGE_INTEGER t;

	GetLocalTime(&st);
	SystemTimeToFileTime(&st, &ft);
	t.LowPart = ft.dwLowDateTime;
	t.HighPart = ft.dwHighDateTime;
	t.QuadPart += offset * 10000000ll;
	ft.dwLowDateTime = t.LowPart;
	ft.dwHighDateTime = t.HighPart;
	FileTimeToSystemTime(&ft, &st);
	swprintf(buf, 32, L"%04d-%02d-%02dT%02d:%02d:%02d", st.wYear, st.wMonth, st.wDay,
		 st.wHour, st.wMinute, st.wSecond);
}

/* somebody asks for it */
static void test_run(void)
{
	struct options opt = { .code = 7, .args = L"$(Arg0) &quot;$(Arg1)&quot; %windir% end" };
	WCHAR buf[2048];
	IRegisteredTask *task;
	IRunningTask *running;
	SAFEARRAY *array;
	VARIANT params;
	LONG result, i;
	DATE date;
	HRESULT hr;
	double begin;
	int lines;

	hr = register_task(L"run", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!task)
		return;
	hr = IRegisteredTask_get_LastRunTime(task, &date);
	CHECK(hr == SCHED_S_HAS_NOT_RUN, "%#lx", hr);
	hr = IRegisteredTask_get_LastTaskResult(task, &result);
	CHECK(SUCCEEDED(hr) && result == SCHED_S_HAS_NOT_RUN, "%#lx %#lx", hr, result);
	hr = IRegisteredTask_get_NextRunTime(task, &date);
	CHECK(hr == S_OK && !date, "%#lx %f", hr, date);

	array = SafeArrayCreateVector(VT_BSTR, 0, 2);
	for (i = 0; i < 2; i++) {
		BSTR str = SysAllocString(i ? L"two words" : L"one");

		SafeArrayPutElement(array, &i, str);
		SysFreeString(str);
	}
	V_VT(&params) = VT_ARRAY | VT_BSTR;
	V_ARRAY(&params) = array;
	running = NULL;
	begin = seconds();
	hr = IRegisteredTask_Run(task, params, &running);
	CHECK(hr == S_OK, "%#lx", hr);
	if (running)
		IRunningTask_Release(running);
	VariantClear(&params);
	lines = wait_lines(1, 20, buf, 2048);
	slow = 1 + seconds() - begin;
	CHECK(lines == 1, "%d", lines);
	CHECK(wcsstr(buf, L"elevated=0 desktop=Default") != NULL, "%ls", buf);
	CHECK(wcsstr(buf, L"[one] [two words]") != NULL, "%ls", buf);
	CHECK(wcsstr(buf, L"windows [one]") != NULL, "%ls", buf);
	CHECK(wcsstr(buf, L"[end]") != NULL && !wcschr(buf, '%'), "%ls", buf);
	CHECK(wait_state(task, TASK_STATE_READY, 10) == TASK_STATE_READY, "still runs");
	hr = IRegisteredTask_get_LastTaskResult(task, &result);
	CHECK(hr == S_OK && result == 7, "%#lx %ld", hr, result);
	hr = IRegisteredTask_get_LastRunTime(task, &date);
	CHECK(hr == S_OK && date > 40000, "%#lx %f", hr, date);

	/* the service keeps it for the next session */
	{
		static const WCHAR cache[] = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Schedule\\TaskCache\\";
		WCHAR id[64] = L"", key[256];
		BYTE info[64];
		DWORD size = sizeof(id);
		LONG err;

		swprintf(key, 256, L"%lsTree\\LswTest\\run", cache);
		err = RegGetValueW(HKEY_LOCAL_MACHINE, key, L"Id", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, NULL, id, &size);
		CHECK(!err && id[0] == '{', "%ld %ls", err, id);
		swprintf(key, 256, L"%lsTasks\\%ls", cache, id);
		size = sizeof(info);
		err = RegGetValueW(HKEY_LOCAL_MACHINE, key, L"DynamicInfo", RRF_RT_REG_BINARY | RRF_SUBKEY_WOW6464KEY,
				   NULL, info, &size);
		CHECK(!err && *(ULONGLONG *)(info + 12), "%ld", err);
	}

	/* one string */
	DeleteFileW(out);
	params = vstr(L"single");
	hr = IRegisteredTask_Run(task, params, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	VariantClear(&params);
	wait_lines(1, 20, buf, 2048);
	CHECK(wcsstr(buf, L"[single] []") != NULL, "%ls", buf);
	remove_task(L"run", task);

	/* with the rights of an administrator */
	opt.principal = L"<LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel>";
	hr = register_task(L"run", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IRegisteredTask_Run(task, none, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	wait_lines(1, 20, buf, 2048);
	CHECK(wcsstr(buf, L"elevated=1 desktop=Default") != NULL, "%ls", buf);

	hr = IRegisteredTask_put_Enabled(task, VARIANT_FALSE);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IRegisteredTask_Run(task, none, NULL);
	CHECK(hr == SCHED_E_IS_DISABLED, "%#lx", hr);
	hr = IRegisteredTask_RunEx(task, none, 0, 0, NULL, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	Sleep(500);
	lines = wait_lines(2, 0, buf, 2048);
	CHECK(lines == 1, "%d", lines);
	remove_task(L"run", task);

	/* the account of the system has no window */
	opt.principal = L"<UserId>S-1-5-18</UserId>";
	hr = register_task(L"run", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IRegisteredTask_Run(task, none, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	lines = wait_lines(1, 20, buf, 2048);
	CHECK(lines == 1, "%d", lines);
	remove_task(L"run", task);
}

static void test_running(void)
{
	struct options opt = { .wait = 60000 };
	IRunningTaskCollection *list;
	IRunningTask *running, *other;
	IRegisteredTask *task;
	WCHAR buf[2048], *p;
	TASK_STATE state;
	LONG count, result;
	HANDLE process;
	DWORD pid = 0;
	VARIANT index;
	BSTR str, guid;
	HRESULT hr;

	hr = register_task(L"running", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!task)
		return;
	hr = IRegisteredTask_Stop(task, 0);
	CHECK(hr == S_FALSE, "%#lx", hr);
	running = NULL;
	hr = IRegisteredTask_Run(task, none, &running);
	CHECK(hr == S_OK && running, "%#lx %p", hr, running);
	if (!running)
		goto done;
	wait_lines(1, 20, buf, 2048);
	hr = IRunningTask_get_Name(running, &str);
	CHECK(hr == S_OK && !wcscmp(str, L"running"), "%#lx", hr);
	SysFreeString(str);
	hr = IRunningTask_get_Path(running, &str);
	CHECK(hr == S_OK && !wcscmp(str, L"\\LswTest\\running"), "%#lx %ls", hr, str);
	SysFreeString(str);
	hr = IRunningTask_get_InstanceGuid(running, &guid);
	CHECK(hr == S_OK && wcslen(guid) == 38, "%#lx %ls", hr, guid);
	hr = IRunningTask_get_State(running, &state);
	CHECK(hr == S_OK && state == TASK_STATE_RUNNING, "%#lx %d", hr, state);
	hr = IRunningTask_Refresh(running);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IRunningTask_get_CurrentAction(running, &str);
	CHECK(hr == S_OK && str && !wcsicmp(str, self), "%#lx %ls", hr, str);
	SysFreeString(str);
	hr = IRunningTask_get_EnginePID(running, &pid);
	p = wcsstr(buf, L"pid=");
	CHECK(hr == S_OK && pid && p && wcstoul(p + 4, NULL, 10) == pid, "%#lx %lu %ls", hr, pid, buf);
	hr = IRegisteredTask_get_State(task, &state);
	CHECK(hr == S_OK && state == TASK_STATE_RUNNING, "%#lx %d", hr, state);
	hr = IRegisteredTask_get_LastTaskResult(task, &result);
	CHECK(hr == S_OK && result == SCHED_S_RUNNING, "%#lx %#lx", hr, result);

	/* those of the task, and all */
	hr = IRegisteredTask_GetInstances(task, 0, &list);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr == S_OK) {
		hr = IRunningTaskCollection_get_Count(list, &count);
		CHECK(hr == S_OK && count == 1, "%#lx %ld", hr, count);
		V_VT(&index) = VT_I4;
		V_I4(&index) = 1;
		hr = IRunningTaskCollection_get_Item(list, index, &other);
		CHECK(hr == S_OK, "%#lx", hr);
		if (hr == S_OK) {
			hr = IRunningTask_get_InstanceGuid(other, &str);
			CHECK(hr == S_OK && !wcscmp(str, guid), "%#lx", hr);
			SysFreeString(str);
			IRunningTask_Release(other);
		}
		V_I4(&index) = 2;
		hr = IRunningTaskCollection_get_Item(list, index, &other);
		CHECK(FAILED(hr), "%#lx", hr);
		IRunningTaskCollection_Release(list);
	}
	SysFreeString(guid);
	hr = ITaskService_GetRunningTasks(service, TASK_ENUM_HIDDEN, &list);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr == S_OK) {
		hr = IRunningTaskCollection_get_Count(list, &count);
		CHECK(hr == S_OK && count >= 1, "%#lx %ld", hr, count);
		IRunningTaskCollection_Release(list);
	}

	/* it ends early */
	process = OpenProcess(SYNCHRONIZE, FALSE, pid);
	CHECK(process != NULL, "process %lu", pid);
	hr = IRunningTask_Stop(running);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(!WaitForSingleObject(process, 10000), "still runs");
	CloseHandle(process);
	CHECK(wait_state(task, TASK_STATE_READY, 10) == TASK_STATE_READY, "still runs");
	hr = IRunningTask_Refresh(running);
	CHECK(hr == SCHED_E_NOT_RUNNING, "%#lx", hr);
	hr = IRunningTask_Stop(running);
	CHECK(hr == SCHED_E_NOT_RUNNING, "%#lx", hr);
	hr = IRegisteredTask_get_LastTaskResult(task, &result);
	CHECK(hr == S_OK && result == SCHED_S_TERMINATED, "%#lx %#lx", hr, result);
	IRunningTask_Release(running);

	hr = IRegisteredTask_Run(task, none, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	wait_lines(2, 20, buf, 2048);
	hr = IRegisteredTask_Stop(task, 0);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(wait_state(task, TASK_STATE_READY, 10) == TASK_STATE_READY, "still runs");
done:
	remove_task(L"running", task);
}

/* when it runs already */
static void test_instances(void)
{
	static const struct {
		const WCHAR *settings;
		int first, second;	/* how many started, right after the second request and later */
	} tests[] = {
		{ L"<MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>", 1, 1 },
		{ L"<MultipleInstancesPolicy>Parallel</MultipleInstancesPolicy>", 2, 2 },
		{ L"<MultipleInstancesPolicy>Queue</MultipleInstancesPolicy>", 1, 2 },
		{ L"<MultipleInstancesPolicy>StopExisting</MultipleInstancesPolicy>", 2, 2 },
	};
	IRegisteredTask *task;
	WCHAR buf[2048];
	HRESULT hr;
	int i, lines;

	for (i = 0; i < 4; i++) {
		struct options opt = { .settings = tests[i].settings, .wait = 5000 * slow };

		hr = register_task(L"instances", &opt, &task);
		CHECK(hr == S_OK, "%d: %#lx", i, hr);
		if (!task)
			continue;
		IRegisteredTask_Run(task, none, NULL);
		lines = wait_lines(1, 20, buf, 2048);
		CHECK(lines == 1, "%d: %d", i, lines);
		hr = IRegisteredTask_Run(task, none, NULL);
		CHECK(SUCCEEDED(hr), "%d: %#lx", i, hr);
		lines = wait_lines(2, 3, buf, 2048);
		CHECK(lines == tests[i].first, "%d: %d", i, lines);
		if (tests[i].second != tests[i].first) {
			lines = wait_lines(2, 20, buf, 2048);
			CHECK(lines == tests[i].second, "%d: %d", i, lines);
		}
		remove_task(L"instances", task);
	}
}

/* at a time */
static void test_time(void)
{
	struct options opt = {0};
	WCHAR start[32], end[32], triggers[512], buf[2048];
	IRegisteredTask *task;
	SYSTEMTIME from, to, *times;
	DWORD count;
	double begin;
	DATE date, now;
	HRESULT hr;
	int lines;

	local_time(start, 4);
	swprintf(triggers, 512, L"<TimeTrigger><StartBoundary>%ls</StartBoundary></TimeTrigger>", start);
	opt.triggers = triggers;
	begin = seconds();
	hr = register_task(L"time", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!task)
		return;
	hr = IRegisteredTask_get_NextRunTime(task, &date);
	GetLocalTime(&from);
	SystemTimeToVariantTime(&from, &now);
	CHECK(hr == S_OK && date > now - 1e-5 && date < now + 1e-4, "%#lx %f, now %f", hr, date, now);
	lines = wait_lines(1, 20, buf, 2048);
	CHECK(lines == 1, "%d", lines);
	CHECK(seconds() - begin > 2.5, "after %.2f s", seconds() - begin);
	hr = IRegisteredTask_get_NextRunTime(task, &date);
	CHECK(hr == S_OK && !date, "%#lx %f", hr, date);
	remove_task(L"time", task);

	/* a trigger that is too late */
	local_time(start, -60);
	swprintf(triggers, 512, L"<TimeTrigger><StartBoundary>%ls</StartBoundary></TimeTrigger>", start);
	hr = register_task(L"time", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	Sleep(1000);
	CHECK(!read_output(buf, 2048), "%ls", buf);
	remove_task(L"time", task);

	/* when it is registered, and gone when the time is over */
	local_time(start, -1);
	local_time(end, 5);
	swprintf(triggers, 512, L"<RegistrationTrigger><StartBoundary>%ls</StartBoundary><EndBoundary>%ls</EndBoundary>"
		 L"</RegistrationTrigger>", start, end);
	opt.settings = L"<DeleteExpiredTaskAfter>PT0S</DeleteExpiredTaskAfter>";
	hr = register_task(L"time", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	lines = wait_lines(1, 20, buf, 2048);
	CHECK(lines == 1, "%d", lines);
	begin = seconds();
	do {
		TASK_STATE state;

		hr = IRegisteredTask_get_State(task, &state);
		Sleep(100);
	} while (hr == S_OK && seconds() - begin < 20);
	CHECK(FAILED(hr), "%#lx", hr);
	if (SUCCEEDED(hr))
		remove_task(L"time", task);
	else
		IRegisteredTask_Release(task);

	/* times in advance */
	opt.settings = NULL;
	opt.triggers = L"<CalendarTrigger><StartBoundary>2031-01-30T08:15:00</StartBoundary>"
		L"<ScheduleByMonth><DaysOfMonth><Day>31</Day></DaysOfMonth><Months><January/><February/><March/><April/>"
		L"<May/><June/><July/><August/><September/><October/><November/><December/></Months></ScheduleByMonth>"
		L"</CalendarTrigger>";
	hr = register_task(L"time", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	memset(&from, 0, sizeof(from));
	from.wYear = 2031;
	from.wMonth = from.wDay = 1;
	to = from;
	to.wYear = 2032;
	count = 0;
	times = NULL;
	hr = IRegisteredTask_GetRunTimes(task, &from, &to, &count, &times);
	CHECK(hr == S_OK && count == 7, "%#lx %lu", hr, count);
	if (hr == S_OK && count == 7) {
		CHECK(times[0].wMonth == 1 && times[0].wDay == 31 && times[0].wHour == 8 && times[0].wMinute == 15,
		      "%u-%u %u:%u", times[0].wMonth, times[0].wDay, times[0].wHour, times[0].wMinute);
		CHECK(times[1].wMonth == 3 && times[6].wMonth == 12, "%u %u", times[1].wMonth, times[6].wMonth);
	}
	CoTaskMemFree(times);
	remove_task(L"time", task);
}

/* longer than it may */
static void test_limit(void)
{
	WCHAR settings[128];
	struct options opt = { .settings = settings, .wait = 600000 };
	IRegisteredTask *task;
	WCHAR buf[2048];
	double begin;
	LONG result;
	HRESULT hr;

	swprintf(settings, 128, L"<ExecutionTimeLimit>PT%dS</ExecutionTimeLimit>", (int)(3 * slow));
	hr = register_task(L"limit", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!task)
		return;
	IRegisteredTask_Run(task, none, NULL);
	CHECK(wait_lines(1, 20, buf, 2048) == 1, "didn't start");
	begin = seconds();
	CHECK(wait_state(task, TASK_STATE_READY, 20 * slow) == TASK_STATE_READY, "still runs");
	CHECK(seconds() - begin < 15 * slow, "%.2f s", seconds() - begin);
	hr = IRegisteredTask_get_LastTaskResult(task, &result);
	CHECK(hr == S_OK && (result == SCHED_S_TERMINATED || result == (LONG)0x800710e0 || result == (LONG)0xc000013a),
	      "%#lx %#lx", hr, result);
	remove_task(L"limit", task);
}

/* scripts only have IDispatch */
static HRESULT call(IDispatch *obj, const WCHAR *name, WORD flags, VARIANT *result, int argc, VARIANT *argv)
{
	DISPPARAMS params = {0};
	DISPID id, put = DISPID_PROPERTYPUT;
	VARIANT args[10];
	HRESULT hr;
	int i;

	if (result)
		VariantInit(result);
	hr = IDispatch_GetIDsOfNames(obj, &IID_NULL, (WCHAR **)&name, 1, LOCALE_USER_DEFAULT, &id);
	if (FAILED(hr))
		return hr;
	for (i = 0; i < argc; i++)
		args[argc - 1 - i] = argv[i];
	params.rgvarg = args;
	params.cArgs = argc;
	if (flags == DISPATCH_PROPERTYPUT) {
		params.rgdispidNamedArgs = &put;
		params.cNamedArgs = 1;
	}
	hr = IDispatch_Invoke(obj, id, &IID_NULL, LOCALE_USER_DEFAULT, flags, &params, result, NULL, NULL);
	for (i = 0; i < argc; i++)
		if (V_VT(&argv[i]) == VT_BSTR)
			VariantClear(&argv[i]);
	return hr;
}

static IDispatch *get_object(IDispatch *obj, const WCHAR *name)
{
	VARIANT var;
	HRESULT hr = call(obj, name, DISPATCH_PROPERTYGET, &var, 0, NULL);

	CHECK(hr == S_OK && V_VT(&var) == VT_DISPATCH, "%ls: %#lx type %d", name, hr, V_VT(&var));
	return hr == S_OK && V_VT(&var) == VT_DISPATCH ? V_DISPATCH(&var) : NULL;
}

static void put_value(IDispatch *obj, const WCHAR *name, VARIANT value)
{
	HRESULT hr = call(obj, name, DISPATCH_PROPERTYPUT, NULL, 1, &value);

	CHECK(hr == S_OK, "%ls: %#lx", name, hr);
}

static VARIANT vint(int value)
{
	VARIANT var;

	V_VT(&var) = VT_I4;
	V_I4(&var) = value;
	return var;
}

static VARIANT vbool(BOOL value)
{
	VARIANT var;

	V_VT(&var) = VT_BOOL;
	V_BOOL(&var) = value ? VARIANT_TRUE : VARIANT_FALSE;
	return var;
}

static void test_script(void)
{
	IDispatch *svc, *dir, *def = NULL, *obj, *trigger = NULL, *action = NULL, *task = NULL, *tasks, *item;
	WCHAR arguments[600], buf[2048], name[] = L"Path";
	VARIANT var, args[7], item_var;
	IEnumVARIANT *each = NULL;
	DISPPARAMS params = {0};
	ULONG fetched;
	HRESULT hr;
	int found = 0;
	WCHAR *names[1] = { name };
	DISPID id;

	hr = CoCreateInstance(&CLSID_TaskScheduler, NULL, CLSCTX_INPROC_SERVER, &IID_IDispatch, (void **)&svc);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = call(svc, L"connect", DISPATCH_METHOD, NULL, 0, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = call(svc, L"NoSuchName", DISPATCH_METHOD, NULL, 0, NULL);
	CHECK(hr == DISP_E_UNKNOWNNAME, "%#lx", hr);
	args[0] = vstr(L"\\LswTest");
	hr = call(svc, L"GetFolder", DISPATCH_METHOD, &var, 1, args);
	CHECK(hr == S_OK && V_VT(&var) == VT_DISPATCH, "%#lx %d", hr, V_VT(&var));
	dir = V_DISPATCH(&var);
	args[0] = vint(0);
	hr = call(svc, L"NewTask", DISPATCH_METHOD, &var, 1, args);
	CHECK(hr == S_OK && V_VT(&var) == VT_DISPATCH, "%#lx %d", hr, V_VT(&var));
	if (hr != S_OK)
		return;
	def = V_DISPATCH(&var);

	obj = get_object(def, L"RegistrationInfo");
	put_value(obj, L"Description", vstr(L"from a script"));
	put_value(obj, L"Author", vstr(L"lsw"));
	IDispatch_Release(obj);
	obj = get_object(def, L"Settings");
	put_value(obj, L"StartWhenAvailable", vbool(TRUE));
	put_value(obj, L"DisallowStartIfOnBatteries", vbool(FALSE));
	put_value(obj, L"StopIfGoingOnBatteries", vbool(FALSE));
	IDispatch_Release(obj);
	obj = get_object(def, L"Triggers");
	args[0] = vint(TASK_TRIGGER_DAILY);
	hr = call(obj, L"Create", DISPATCH_METHOD, &var, 1, args);
	CHECK(hr == S_OK && V_VT(&var) == VT_DISPATCH, "%#lx %d", hr, V_VT(&var));
	trigger = V_DISPATCH(&var);
	put_value(trigger, L"StartBoundary", vstr(L"2031-05-01T10:00:00"));	/* of ITrigger */
	put_value(trigger, L"DaysInterval", vint(2));				/* of IDailyTrigger */
	put_value(trigger, L"Id", vstr(L"daily"));
	IDispatch_Release(trigger);
	IDispatch_Release(obj);
	obj = get_object(def, L"Actions");
	args[0] = vint(TASK_ACTION_EXEC);
	hr = call(obj, L"Create", DISPATCH_METHOD, &var, 1, args);
	CHECK(hr == S_OK && V_VT(&var) == VT_DISPATCH, "%#lx %d", hr, V_VT(&var));
	action = V_DISPATCH(&var);
	put_value(action, L"Path", vstr(self));
	swprintf(arguments, 600, L"child \"%ls\" 0 3 script", out);
	put_value(action, L"Arguments", vstr(arguments));
	IDispatch_Release(action);
	IDispatch_Release(obj);

	/* the last argument is optional */
	DeleteFileW(out);
	args[0] = vstr(L"script");
	V_VT(&args[1]) = VT_DISPATCH;
	V_DISPATCH(&args[1]) = def;
	args[2] = vint(TASK_CREATE_OR_UPDATE);
	V_VT(&args[3]) = VT_EMPTY;
	V_VT(&args[4]) = VT_EMPTY;
	args[5] = vint(TASK_LOGON_INTERACTIVE_TOKEN);
	hr = call(dir, L"RegisterTaskDefinition", DISPATCH_METHOD, &var, 6, args);
	CHECK(hr == S_OK && V_VT(&var) == VT_DISPATCH, "%#lx %d", hr, V_VT(&var));
	if (hr == S_OK) {
		SYSTEMTIME st;

		task = V_DISPATCH(&var);
		hr = call(task, L"NextRunTime", DISPATCH_PROPERTYGET, &var, 0, NULL);
		VariantTimeToSystemTime(V_DATE(&var), &st);
		CHECK(hr == S_OK && V_VT(&var) == VT_DATE && st.wYear == 2031 && st.wMonth == 5 && st.wHour == 10,
		      "%#lx %d %u-%u", hr, V_VT(&var), st.wYear, st.wMonth);
		/* the path is what an object is in a string */
		hr = IDispatch_Invoke(task, DISPID_VALUE, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET,
				      &params, &var, NULL, NULL);
		CHECK(hr == S_OK && V_VT(&var) == VT_BSTR && !wcscmp(V_BSTR(&var), L"\\LswTest\\script"), "%#lx", hr);
		VariantClear(&var);
		V_VT(&args[0]) = VT_EMPTY;
		hr = call(task, L"Run", DISPATCH_METHOD, &var, 1, args);
		CHECK(hr == S_OK && V_VT(&var) == VT_DISPATCH, "%#lx %d", hr, V_VT(&var));
		VariantClear(&var);
		wait_lines(1, 20, buf, 2048);
		CHECK(wcsstr(buf, L"[script]") != NULL, "%ls", buf);
		IDispatch_Release(task);
	}

	/* For Each task In folder.GetTasks(0) */
	args[0] = vint(0);
	hr = call(dir, L"GetTasks", DISPATCH_METHOD, &var, 1, args);
	CHECK(hr == S_OK && V_VT(&var) == VT_DISPATCH, "%#lx %d", hr, V_VT(&var));
	if (hr == S_OK) {
		tasks = V_DISPATCH(&var);
		hr = IDispatch_Invoke(tasks, DISPID_NEWENUM, &IID_NULL, LOCALE_USER_DEFAULT,
				      DISPATCH_PROPERTYGET | DISPATCH_METHOD, &params, &var, NULL, NULL);
		CHECK(hr == S_OK && V_VT(&var) == VT_UNKNOWN, "%#lx %d", hr, V_VT(&var));
		if (hr == S_OK) {
			hr = IUnknown_QueryInterface(V_UNKNOWN(&var), &IID_IEnumVARIANT, (void **)&each);
			CHECK(hr == S_OK, "%#lx", hr);
			VariantClear(&var);
		}
		while (each && IEnumVARIANT_Next(each, 1, &item_var, &fetched) == S_OK) {
			CHECK(V_VT(&item_var) == VT_DISPATCH, "%d", V_VT(&item_var));
			item = V_DISPATCH(&item_var);
			hr = call(item, L"name", DISPATCH_PROPERTYGET, &var, 0, NULL);
			found += hr == S_OK && !wcscmp(V_BSTR(&var), L"script");
			VariantClear(&var);
			VariantClear(&item_var);
		}
		CHECK(found == 1, "%d", found);
		if (each)
			IEnumVARIANT_Release(each);
		IDispatch_Release(tasks);
	}
	hr = IDispatch_GetIDsOfNames(dir, &IID_NULL, names, 1, LOCALE_USER_DEFAULT, &id);
	CHECK(hr == S_OK && id == 0, "%#lx %ld", hr, id);
	args[0] = vstr(L"script");
	args[1] = vint(0);
	hr = call(dir, L"DeleteTask", DISPATCH_METHOD, NULL, 2, args);
	CHECK(hr == S_OK, "%#lx", hr);
	IDispatch_Release(def);
	IDispatch_Release(dir);
	IDispatch_Release(svc);
}

static void test_errors(void)
{
	struct options opt = { .triggers = L"<TimeTrigger></TimeTrigger>" };
	IRegisteredTaskCollection *tasks;
	IRegisteredTask *task;
	BSTR sddl, name;
	VARIANT var;
	LONG count;
	HRESULT hr;

	hr = register_task(L"error", &opt, &task);
	CHECK(FAILED(hr), "%#lx", hr);
	name = SysAllocString(L"error");
	sddl = SysAllocString(L"<Task");
	hr = ITaskFolder_RegisterTask(folder, name, sddl, TASK_CREATE, none, none, TASK_LOGON_NONE, none, &task);
	CHECK(hr == SCHED_E_MALFORMED, "%#lx", hr);
	SysFreeString(sddl);
	hr = ITaskFolder_GetTask(folder, name, &task);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), "%#lx", hr);
	SysFreeString(name);

	/* those that don't want to be seen; and who may do what */
	opt.triggers = NULL;
	opt.settings = L"<Hidden>true</Hidden>";
	hr = register_task(L"hidden", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = ITaskFolder_GetTasks(folder, 0, &tasks);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IRegisteredTaskCollection_get_Count(tasks, &count);
	CHECK(hr == S_OK && count == 0, "%#lx %ld", hr, count);
	IRegisteredTaskCollection_Release(tasks);
	hr = ITaskFolder_GetTasks(folder, TASK_ENUM_HIDDEN, &tasks);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IRegisteredTaskCollection_get_Count(tasks, &count);
	CHECK(hr == S_OK && count == 1, "%#lx %ld", hr, count);
	IRegisteredTaskCollection_Release(tasks);

	var = vstr(L"D:P(A;;FA;;;BA)(A;;FR;;;BU)");
	hr = IRegisteredTask_SetSecurityDescriptor(task, V_BSTR(&var), 0);
	CHECK(hr == S_OK, "%#lx", hr);
	sddl = NULL;
	hr = IRegisteredTask_GetSecurityDescriptor(task, DACL_SECURITY_INFORMATION, &sddl);
	CHECK(hr == S_OK && sddl && wcsstr(sddl, L"(A;;FA;;;BA)") && wcsstr(sddl, L"BU)"), "%#lx %ls", hr, sddl);
	SysFreeString(sddl);
	VariantClear(&var);
	remove_task(L"hidden", task);
}

static void test_repeat(void)
{
	struct options opt = {0};
	WCHAR start[32], triggers[512], buf[2048];
	IRegisteredTask *task;
	HRESULT hr;
	int lines;

	local_time(start, 2);
	swprintf(triggers, 512, L"<TimeTrigger><Repetition><Interval>PT1M</Interval><Duration>PT5M</Duration></Repetition>"
		 L"<StartBoundary>%ls</StartBoundary></TimeTrigger>", start);
	opt.triggers = triggers;
	hr = register_task(L"repeat", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	lines = wait_lines(2, 80, buf, 2048);
	CHECK(lines == 2, "%d", lines);
	remove_task(L"repeat", task);

	/* only when the program can't be started; its exit code doesn't matter */
	opt.triggers = NULL;
	opt.settings = L"<RestartOnFailure><Interval>PT1M</Interval><Count>3</Count></RestartOnFailure>";
	wcscpy(buf, self);
	GetTempPathW(MAX_PATH, self);
	wcscat(self, L"lsw later.exe");
	DeleteFileW(self);
	hr = register_task(L"repeat", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	IRegisteredTask_Run(task, none, NULL);
	Sleep(2000);
	CopyFileW(buf, self, FALSE);
	lines = wait_lines(1, 80, buf, 2048);
	CHECK(lines == 1, "%d", lines);
	Sleep(500);
	DeleteFileW(self);
	remove_task(L"repeat", task);
}

/* what a program that runs schtasks.exe gets */
static DWORD schtasks(const WCHAR *args, WCHAR *output, DWORD chars)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	STARTUPINFOW si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	WCHAR command[1024];
	char buf[8192];
	HANDLE rd, wr;
	DWORD code = ~0u, size, total = 0;

	output[0] = 0;
	swprintf(command, 1024, L"schtasks.exe %ls", args);
	CreatePipe(&rd, &wr, &sa, 0);
	SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdOutput = si.hStdError = wr;
	si.hStdInput = CreateFileW(L"NUL", GENERIC_READ, 0, &sa, OPEN_EXISTING, 0, NULL);
	if (!CreateProcessW(NULL, command, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
		CHECK(0, "%ls", command);
		return ~0u;
	}
	CloseHandle(wr);
	CloseHandle(si.hStdInput);
	while (total < sizeof(buf) - 1 && ReadFile(rd, buf + total, sizeof(buf) - 1 - total, &size, NULL) && size)
		total += size;
	buf[total] = 0;
	MultiByteToWideChar(CP_OEMCP, 0, buf, -1, output, chars);
	WaitForSingleObject(pi.hProcess, 20000);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	CloseHandle(rd);
	return code;
}

#define NAME L"/tn \"LswTest\\from schtasks\" "

static void test_schtasks(void)
{
	WCHAR args[1024], text[8192], buf[2048];
	DWORD code;

	DeleteFileW(out);
	swprintf(args, 1024, L"/create " NAME L"/tr \"'%ls' child '%ls' 0 9 schtasks\" /sc weekly /mo 2 /d MON,fri /st 23:45", self, out);
	code = schtasks(args, text, 8192);
	CHECK(code == 0 && wcsstr(text, L"SUCCESS: The scheduled task \"LswTest\\from schtasks\" has successfully been created."),
	      "%lu %ls", code, text);
	/* it exists, and nobody is there who could say yes */
	code = schtasks(args, text, 8192);
	CHECK(code == 1, "%lu %ls", code, text);
	wcscat(args, L" /f");
	code = schtasks(args, text, 8192);
	CHECK(code == 0, "%lu %ls", code, text);

	code = schtasks(L"/Query " NAME L"/xml", text, 8192);
	CHECK(code == 0 && !wcsncmp(text, L"<?xml", 5) && wcsstr(text, L"<WeeksInterval>2</WeeksInterval>") &&
	      wcsstr(text, L"<Monday") && wcsstr(text, L"<Friday") && !wcsstr(text, L"<Sunday") && wcsstr(text, L"T23:45:00<"),
	      "%lu %ls", code, text);
	/* as on Windows, and why a task of schtasks stays Ready on a laptop: the
	 * engine refuses to start it on batteries before it reaches any action */
	CHECK(wcsstr(text, L"<DisallowStartIfOnBatteries>true</DisallowStartIfOnBatteries>") != NULL,
	      "%lu %ls", code, text);
	code = schtasks(L"/query " NAME L"/fo csv /nh", text, 8192);
	CHECK(code == 0 && !wcsncmp(text, L"\"\\LswTest\\from schtasks\",\"", 26) && wcsstr(text, L",\"Ready\"\r\n"),
	      "%lu %ls", code, text);

	code = schtasks(L"/run " NAME, text, 8192);
	CHECK(code == 0 && wcsstr(text, L"SUCCESS: Attempted to run the scheduled task"), "%lu %ls", code, text);
	wait_lines(1, 20, buf, 2048);
	CHECK(wcsstr(buf, L"[schtasks]") != NULL, "%ls", buf);
	Sleep(500);
	code = schtasks(L"/query " NAME L"/fo LIST /v", text, 8192);
	CHECK(code == 0 && wcsstr(text, L"Last Result:                          9\r\n") &&
	      wcsstr(text, L"Days:                                 MON, FRI\r\n") &&
	      wcsstr(text, L"Schedule Type:                        Weekly\r\n"), "%lu %ls", code, text);

	swprintf(args, 1024, L"/change " NAME L"/tr \"\\\"%ls\\\" child \\\"%ls\\\" 60000 0 changed\" /rl HIGHEST /st 01:02", self, out);
	code = schtasks(args, text, 8192);
	CHECK(code == 0, "%lu %ls", code, text);
	code = schtasks(L"/change " NAME L"/disable", text, 8192);
	CHECK(code == 0, "%lu %ls", code, text);
	code = schtasks(L"/run " NAME, text, 8192);
	CHECK(code == 1 && wcsstr(text, L"ERROR: "), "%lu %ls", code, text);
	code = schtasks(L"/change /enable " NAME, text, 8192);
	CHECK(code == 0, "%lu %ls", code, text);
	code = schtasks(NAME L"/run", text, 8192);
	CHECK(code == 0, "%lu %ls", code, text);
	wait_lines(2, 20, buf, 2048);
	CHECK(wcsstr(buf, L"elevated=1") && wcsstr(buf, L"[changed]"), "%ls", buf);
	code = schtasks(L"/query " NAME, text, 8192);
	CHECK(code == 0 && wcsstr(text, L"Running") && wcsstr(text, L"Folder: \\LswTest\r\n"), "%lu %ls", code, text);
	code = schtasks(L"/end " NAME, text, 8192);
	CHECK(code == 0 && wcsstr(text, L"SUCCESS: "), "%lu %ls", code, text);

	code = schtasks(L"/delete /f " NAME, text, 8192);
	CHECK(code == 0 && wcsstr(text, L"was successfully deleted."), "%lu %ls", code, text);
	code = schtasks(L"/query " NAME, text, 8192);
	CHECK(code == 1 && wcsstr(text, L"ERROR: The system cannot find the file specified."), "%lu %ls", code, text);
	code = schtasks(L"/create " NAME L"/tr a /sc never", text, 8192);
	CHECK(code == (DWORD)E_FAIL, "%lx %ls", code, text);
}

/* The session alone: a task at a time must run after this program is gone.
 * tests/win/tasks-session.sh starts lsw-session with no program, runs this
 * mode, and waits for the output file.  The battery condition is off in the
 * XML like in every task here; with the default of schtasks, the engine would
 * keep the task Ready on a laptop and never run it, which is not what this
 * test is about. */
static void test_session_create(void)
{
	struct options warm = { .code = 0, .args = L"session-warm" };
	struct options opt = { .code = 0, .args = L"session" };
	WCHAR start[32], triggers[512], buf[2048];
	IRegisteredTask *task;
	IRunningTask *running;
	HRESULT hr;
	double begin;
	int offset, lines;

	/* what this machine needs to start a program, as test_run measures it */
	hr = register_task(L"session warm", &warm, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!task)
		return;
	running = NULL;
	begin = seconds();
	hr = IRegisteredTask_Run(task, none, &running);
	CHECK(hr == S_OK, "%#lx", hr);
	if (running)
		IRunningTask_Release(running);
	lines = wait_lines(1, 20, buf, 2048);
	CHECK(lines == 1, "%d", lines);
	slow = 1 + seconds() - begin;
	remove_task(L"session warm", task);

	offset = (int)(10 * slow);
	if (offset < 10)
		offset = 10;
	if (offset > 120)
		offset = 120;	/* bounded, even on a very slow machine */
	local_time(start, offset);
	swprintf(triggers, 512, L"<TimeTrigger><StartBoundary>%ls</StartBoundary></TimeTrigger>", start);
	opt.triggers = triggers;
	hr = register_task(L"session", &opt, &task);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!task)
		return;
	CHECK(!read_output(buf, 2048), "%ls", buf);
	printf("session: slow=%.2f offset=%d\n", slow, offset);
	fflush(stdout);
	IRegisteredTask_Release(task);
	/* the task and the folder stay: the shell checks them after it fired */
}

static void test_session_check(void)
{
	IRegisteredTask *task;
	LONG result;
	DATE date;
	BSTR str;
	WCHAR buf[2048];
	HRESULT hr;
	int lines;

	str = SysAllocString(L"session");
	hr = ITaskFolder_GetTask(folder, str, &task);
	SysFreeString(str);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!task)
		return;
	lines = read_output(buf, 2048);
	CHECK(lines == 1, "%d lines: %ls", lines, buf);
	CHECK(wcsstr(buf, L"[session]") != NULL, "%ls", buf);
	/* the file comes before the engine has reaped the instance */
	CHECK(wait_state(task, TASK_STATE_READY, 60) == TASK_STATE_READY, "still runs");
	hr = IRegisteredTask_get_LastTaskResult(task, &result);
	CHECK(hr == S_OK && result == 0, "%#lx %ld", hr, result);
	hr = IRegisteredTask_get_NextRunTime(task, &date);
	CHECK(hr == S_OK && !date, "%#lx %f", hr, date);
	remove_task(L"session", task);
}

int wmain(int argc, WCHAR **argv)
{
	ITaskFolder *root;
	BSTR str;
	HRESULT hr;

	if (argc > 4 && !wcscmp(argv[1], L"child"))
		return child(argc, argv);

	GetModuleFileNameW(NULL, self, MAX_PATH);
	GetTempPathW(MAX_PATH, out);
	wcscat(out, L"lsw tasks.txt");
	/* the shell names the file that the task appends to, in Windows form */
	if (argc > 2 && (!wcscmp(argv[1], L"session-create") || !wcscmp(argv[1], L"session-check")))
		lstrcpynW(out, argv[2], MAX_PATH);
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	hr = CoCreateInstance(&CLSID_TaskScheduler, NULL, CLSCTX_INPROC_SERVER, &IID_ITaskService, (void **)&service);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = ITaskService_Connect(service, none, none, none, none);
	CHECK(hr == S_OK, "%#lx", hr);
	str = SysAllocString(L"\\");
	hr = ITaskService_GetFolder(service, str, &root);
	CHECK(hr == S_OK, "%#lx", hr);
	SysFreeString(str);
	str = SysAllocString(L"LswTest");
	hr = ITaskFolder_CreateFolder(root, str, none, &folder);
	if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
		hr = ITaskFolder_GetFolder(root, str, &folder);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr != S_OK)
		return finish("tasks");

	if (argc > 1 && !wcscmp(argv[1], L"session-create")) {
		test_session_create();
		ITaskFolder_Release(folder);
		ITaskFolder_Release(root);
		ITaskService_Release(service);
		SysFreeString(str);
		CoUninitialize();
		/* no DeleteFolder and no DeleteFile: the task must survive us */
		return finish("tasks session-create");
	}
	if (argc > 1 && !wcscmp(argv[1], L"session-check"))
		test_session_check();
	else if (argc > 1 && !wcscmp(argv[1], L"slow")) {
		RUN(test_repeat);
	} else {
		RUN(test_run);
		RUN(test_running);
		RUN(test_instances);
		RUN(test_time);
		RUN(test_limit);
		RUN(test_script);
		RUN(test_errors);
		RUN(test_schtasks);
	}
	ITaskFolder_Release(folder);
	hr = ITaskFolder_DeleteFolder(root, str, 0);
	CHECK(hr == S_OK, "%#lx", hr);
	SysFreeString(str);
	ITaskFolder_Release(root);
	ITaskService_Release(service);
	CoUninitialize();
	DeleteFileW(out);
	return finish("tasks");
}
