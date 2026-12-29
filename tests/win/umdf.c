// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Install a device whose drivers are DLLs for version 2 of the User-Mode
 * Driver Framework (testumdf.dll, two times: for the device, and as a filter
 * above that), and use it in all the ways that such a driver can support.
 *
 *	umdf64.exe [driver]
 *	umdf32.exe client path		what a 32-bit program does with the device
 *
 * As on 64-bit Windows, only 64-bit programs can install it.
 */
#include "wintest.h"
#include <winioctl.h>
#include <initguid.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include <devpropdef.h>
#include <dbt.h>
#include "testumdf.h"

#define SERVICES "Software\\Microsoft\\Windows NT\\CurrentVersion\\WUDF\\Services\\"

static const GUID interface_guid = UMDF_INTERFACE, event_guid = UMDF_EVENT, class_guid = UMDF_CLASS;
static const char hardware_id[] = "Root\\LswUmdf\0";
static char device_path[200];

/* %s: what refers to the reflector, the directory of the drivers, what's special in the .Wdf section */
static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=LswUmdf\n"
	"ClassGuid={3b5a52a1-6d41-4e4a-9c59-0e1d3a2b7713}\n"
	"Provider=%%Provider%%\n"
	"DriverVer=12/25/2026,1.2.3.4\n"
	"[ClassInstall32]\n"
	"AddReg=ClassReg\n"
	"[ClassReg]\n"
	"HKR,,,,\"LSW test devices\"\n"
	"[Manufacturer]\n"
	"%%Provider%%=Models,NTamd64,NTx86\n"
	"[Models.NTamd64]\n"
	"%%DeviceName%%=Install,Root\\LswUmdf\n"
	"[Models.NTx86]\n"
	"%%DeviceName%%=Install,Root\\LswUmdf\n"
	"%s"
	"[DestinationDirs]\n"
	"DefaultDestDir=%s\n"
	"[Files]\n"
	"lswumdf.dll\n"
	"lswumdffilter.dll\n"
	"[DeviceReg]\n"
	"HKR,,FromInf,0x00010001,0x1234\n"
	"[Install.NT.Wdf]\n"
	"%s"
	"UmdfService=lswumdf,Driver\n"
	"UmdfService=lswumdffilter,Filter\n"
	"UmdfServiceOrder=lswumdf,lswumdffilter\n"
	"[Driver]\n"
	"UmdfLibraryVersion=2.15.0\n"
	"ServiceBinary=%s\\lswumdf.dll\n"
	"[Filter]\n"
	"UmdfLibraryVersion=2.15.0\n"
	"ServiceBinary=%s\\lswumdffilter.dll\n"
	"[SourceDisksNames]\n"
	"1=%%DeviceName%%\n"
	"[SourceDisksFiles]\n"
	"lswumdf.dll=1\n"
	"lswumdffilter.dll=1\n"
	"[Strings]\n"
	"Provider=\"LSW\"\n"
	"DeviceName=\"LSW test device\"\n";

/* the reflector is a part of Windows, and its service is described in each package */
static const char own_service[] =
	"[Install.NT]\n"
	"CopyFiles=Files\n"
	"[Install.NT.HW]\n"
	"AddReg=DeviceReg\n"
	"[Install.NT.Services]\n"
	"AddService=WUDFRd,0x000001fa,WUDFRD_ServiceInstall\n"
	"[WUDFRD_ServiceInstall]\n"
	"DisplayName=\"Reflector\"\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%12%\\WUDFRd.sys\n";

/* or comes from its own .inf file */
static const char included[] =
	"[Install.NT]\n"
	"Include=wudfrd.inf\n"
	"Needs=WUDFRD.NT\n"
	"CopyFiles=Files\n"
	"[Install.NT.HW]\n"
	"Include=wudfrd.inf\n"
	"Needs=WUDFRD.NT.HW\n"
	"AddReg=DeviceReg\n"
	"[Install.NT.Services]\n"
	"Include=wudfrd.inf\n"
	"Needs=WUDFRD.NT.Services\n";

/***** programs that use the device, 32-bit ones too *****/

static struct umdf_state state;

static HANDLE open_file(const char *name, DWORD flags)
{
	char path[300];

	snprintf(path, sizeof(path), "%s%s", device_path, name);
	return CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
			   OPEN_EXISTING, flags, NULL);
}

static int get_state(HANDLE dev)
{
	DWORD n = 0;

	return DeviceIoControl(dev, IOCTL_UMDF_STATE, NULL, 0, &state, sizeof(state), &n, NULL) &&
	       n == sizeof(state) && state.size == sizeof(state);
}

static void test_buffers(HANDLE dev, int neither)
{
	static UCHAR in[100000], out[100000];
	char text[100] = "";
	ULONG i, bad;
	DWORD n = 0;

	for (i = 0; i < sizeof(in); i++)
		in[i] = i * 7;
	CHECK(DeviceIoControl(dev, IOCTL_UMDF_ECHO, in, sizeof(in), out, sizeof(out), &n, NULL) && n == sizeof(out),
	      "%lu", n);
	for (i = bad = 0; i < sizeof(in); i++)
		bad += (UCHAR)~in[i] != out[i];
	CHECK(!bad, "%lu", bad);
	CHECK(!DeviceIoControl(dev, IOCTL_UMDF_ECHO, in, 10, out, 9, &n, NULL) &&
	      GetLastError() == ERROR_INSUFFICIENT_BUFFER);
	CHECK(!DeviceIoControl(dev, IOCTL_UMDF_ECHO, NULL, 0, out, 9, &n, NULL) &&
	      GetLastError() == ERROR_INSUFFICIENT_BUFFER);
	CHECK(!DeviceIoControl(dev, TESTDRV_CTL(99, METHOD_BUFFERED), NULL, 0, NULL, 0, &n, NULL) &&
	      GetLastError() == ERROR_INVALID_FUNCTION);

	memcpy(out, in, sizeof(out));
	CHECK(DeviceIoControl(dev, IOCTL_UMDF_DIRECT, NULL, 0, out, sizeof(out), &n, NULL) && n == sizeof(out));
	for (i = bad = 0; i < sizeof(in); i++)
		bad += (UCHAR)(in[i] + 1) != out[i];
	CHECK(!bad, "%lu", bad);
	memset(out, 3, 2000);
	memset(out + 2000, 4, 3000);
	CHECK(DeviceIoControl(dev, IOCTL_UMDF_IN_DIRECT, out, 1, out + 1, 4000, &n, NULL) && n == 1999, "%lu", n);

	memset(out, 0, sizeof(out));
	if (neither) {
		CHECK(DeviceIoControl(dev, IOCTL_UMDF_NEITHER, in, sizeof(in), out, sizeof(out), &n, NULL) &&
		      n == sizeof(out));
		for (i = bad = 0; i < sizeof(in); i++)
			bad += (UCHAR)(in[i] + 1) != out[i];
		CHECK(!bad, "%lu", bad);
	} else {
		CHECK(!DeviceIoControl(dev, IOCTL_UMDF_NEITHER, in, sizeof(in), out, sizeof(out), &n, NULL) &&
		      GetLastError() == ERROR_INVALID_FUNCTION);
	}

	CHECK(WriteFile(dev, "some text", 10, &n, NULL) && n == 10, "%lu", n);
	CHECK(ReadFile(dev, text, sizeof(text), &n, NULL) && n == 10 && !strcmp(text, "some text"), "%lu %s", n, text);
	CHECK(ReadFile(dev, text, 4, &n, NULL) && n == 4, "%lu", n);
}

static void test_queues(void)
{
	HANDLE dev = open_file("", FILE_FLAG_OVERLAPPED), dev2 = open_file("", FILE_FLAG_OVERLAPPED);
	OVERLAPPED ov[4] = { 0 }, now = { 0 };
	ULONG left = 0, ms = 100;
	double start;
	DWORD n;
	int i;

	CHECK(dev != INVALID_HANDLE_VALUE && dev2 != INVALID_HANDLE_VALUE);
	now.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	for (i = 0; i < 4; i++) {
		ov[i].hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		CHECK(!DeviceIoControl(i == 3 ? dev2 : dev, IOCTL_UMDF_PARK, NULL, 0, NULL, 0, NULL, &ov[i]) &&
		      GetLastError() == ERROR_IO_PENDING, "%d", i);
	}
	/* others are still served; the first one that came is the first one that goes */
	CHECK((DeviceIoControl(dev2, IOCTL_UMDF_RELEASE, NULL, 0, &left, sizeof(left), NULL, &now) ||
	       GetLastError() == ERROR_IO_PENDING) && GetOverlappedResult(dev2, &now, &n, TRUE) && n == sizeof(left) &&
	      left == 3, "%lu", left);
	CHECK(GetOverlappedResult(dev, &ov[0], &n, TRUE) && !n);
	CHECK(WaitForSingleObject(ov[1].hEvent, 50) == WAIT_TIMEOUT);
	CHECK(CancelIoEx(dev, &ov[1]));
	CHECK(!GetOverlappedResult(dev, &ov[1], &n, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED);
	/* the others of a file go with it */
	CloseHandle(dev2);
	CHECK(!WaitForSingleObject(ov[3].hEvent, 5000));
	CHECK(ov[3].Internal == 0xc0000120, "%#lx", (ULONG)ov[3].Internal);
	CHECK(WaitForSingleObject(ov[2].hEvent, 50) == WAIT_TIMEOUT);
	CHECK(CancelIo(dev));
	CHECK(!GetOverlappedResult(dev, &ov[2], &n, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED);

	start = seconds();
	CHECK(!DeviceIoControl(dev, IOCTL_UMDF_LATER, &ms, sizeof(ms), NULL, 0, NULL, &now) &&
	      GetLastError() == ERROR_IO_PENDING);
	CHECK(GetOverlappedResult(dev, &now, &n, TRUE));
	CHECK(seconds() - start > 0.08 && seconds() - start < 3, "%.3f", seconds() - start);
	for (i = 0; i < 4; i++)
		CloseHandle(ov[i].hEvent);
	CloseHandle(now.hEvent);
	CloseHandle(dev);
}

static void test_files(HANDLE dev)
{
	ULONG created, cleaned, closed;
	struct umdf_file file;
	HANDLE dev2;
	DWORD n;
	int i;

	CHECK(get_state(dev));
	created = state.created;
	cleaned = state.cleaned;
	closed = state.closed;
	dev2 = open_file("\\some\\name", 0);
	CHECK(dev2 != INVALID_HANDLE_VALUE);
	memset(&file, 0xcc, sizeof(file));
	CHECK(DeviceIoControl(dev2, IOCTL_UMDF_FILE, NULL, 0, &file, sizeof(file), &n, NULL) && n == sizeof(file));
	CHECK(file.ioctls == 1 && !wcscmp(file.name, L"\\some\\name"), "%lu %ls", file.ioctls, file.name);
	CHECK(DeviceIoControl(dev2, IOCTL_UMDF_FILE, NULL, 0, &file, sizeof(file), &n, NULL));
	CHECK(file.ioctls == 2, "%lu", file.ioctls);
	CHECK(open_file("\\denied", 0) == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(get_state(dev));
	CHECK(state.created == created + 2 && state.cleaned == cleaned && state.closed == closed, "%lu %lu %lu",
	      state.created - created, state.cleaned - cleaned, state.closed - closed);
	CloseHandle(dev2);
	for (i = 0; i < 50 && get_state(dev) && state.closed == closed; i++)
		Sleep(20);
	CHECK(state.cleaned == cleaned + 1 && state.closed == closed + 1, "%lu %lu", state.cleaned - cleaned,
	      state.closed - closed);
}

static void test_impersonation(int allowed)
{
	static const struct { DWORD sqos, level, ok; } tests[] = {
		{ 0, SecurityImpersonation, 1 },
		{ 0, SecurityIdentification, 1 },
		{ SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, SecurityIdentification, 1 },
		{ SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, SecurityImpersonation, 0 },
		{ SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, SecurityIdentification, 0 },
		{ SECURITY_SQOS_PRESENT | SECURITY_IMPERSONATION, SecurityImpersonation, 1 },
	};
	struct umdf_client client;
	WCHAR user[64] = L"";
	DWORD n = 64;
	HANDLE dev;
	int i, ok;

	GetUserNameW(user, &n);
	for (i = 0; i < ARRAYSIZE(tests); i++) {
		dev = open_file("", tests[i].sqos);
		CHECK(dev != INVALID_HANDLE_VALUE);
		memset(&client, 0xcc, sizeof(client));
		CHECK(DeviceIoControl(dev, IOCTL_UMDF_IMPERSONATE, (void *)&tests[i].level, sizeof(tests[i].level), &client,
				      sizeof(client), &n, NULL) && n == sizeof(client), "%d", i);
		/* the .inf file has a word to say */
		ok = tests[i].ok && (allowed || tests[i].level <= SecurityIdentification);
		CHECK((!client.status) == ok && client.calls == ok && !client.after, "%d: %#lx %lu %lu", i, client.status,
		      client.calls, client.after);
		CHECK(client.pid == GetCurrentProcessId(), "%lu", client.pid);
		if (ok)
			CHECK(client.level == tests[i].level, "%d: %lu", i, client.level);
		if (ok && tests[i].level == SecurityImpersonation)
			CHECK(!wcscmp(client.user, user), "%ls", client.user);
		CloseHandle(dev);
	}
}

static void test_targets(HANDLE dev)
{
	struct umdf_filter filter;
	struct report report;
	WCHAR path[200];
	DWORD n;

	MultiByteToWideChar(CP_ACP, 0, device_path, -1, path, 200);
	CHECK(DeviceIoControl(dev, IOCTL_UMDF_TARGET, path, wcslen(path) * sizeof(WCHAR), &report, sizeof(report), &n,
			      NULL) && n == sizeof(report));
	checks += report.checks;
	failures += report.failures;
	if (report.failures)
		printf("in the driver:\n%s", report.text);
	CHECK(report.checks > 5, "%lu", report.checks);

	/* a file that a driver opens is one for the driver below it */
	memset(&filter, 0xcc, sizeof(filter));
	CHECK(DeviceIoControl(dev, IOCTL_UMDF_FILTER, NULL, 0, &filter, sizeof(filter), &n, NULL) && n == sizeof(filter));
	checks += filter.report.checks;
	failures += filter.report.failures;
	if (filter.report.failures)
		printf("in the filter:\n%s", filter.report.text);
	CHECK(filter.passed > 5 && filter.echo == ~0x12345678u, "%lu %#lx", filter.passed, filter.echo);
	CHECK(!filter.created && filter.file.ioctls == 2 && !wcscmp(filter.file.name, L"\\from filter"), "%#lx %lu %ls",
	      filter.created, filter.file.ioctls, filter.file.name);
}

static struct {
	HANDLE event;
	DWORD size;
	ULONG name_offset;
	GUID guid;
	char data[64];
} got;

static DWORD CALLBACK notified(HCMNOTIFICATION notification, void *context, CM_NOTIFY_ACTION action,
			       CM_NOTIFY_EVENT_DATA *data, DWORD size)
{
	if (action != CM_NOTIFY_ACTION_DEVICECUSTOMEVENT)
		return ERROR_SUCCESS;
	got.size = data->u.DeviceHandle.DataSize;
	got.name_offset = data->u.DeviceHandle.NameOffset;
	got.guid = data->u.DeviceHandle.EventGuid;
	memcpy(got.data, data->u.DeviceHandle.Data, min(got.size, sizeof(got.data)));
	SetEvent(got.event);
	return ERROR_SUCCESS;
}

static void test_event(HANDLE dev)
{
	CONFIGRET (WINAPI *register_notification)(CM_NOTIFY_FILTER *, void *, PCM_NOTIFY_CALLBACK, HCMNOTIFICATION *);
	CONFIGRET (WINAPI *unregister)(HCMNOTIFICATION);
	HMODULE mod = LoadLibraryA("cfgmgr32.dll");
	CM_NOTIFY_FILTER filter = { sizeof(filter) };
	HCMNOTIFICATION notification;
	DWORD n;

	register_notification = (void *)GetProcAddress(mod, "CM_Register_Notification");
	unregister = (void *)GetProcAddress(mod, "CM_Unregister_Notification");
	got.event = CreateEventA(NULL, TRUE, FALSE, NULL);
	filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
	filter.u.DeviceHandle.hTarget = dev;
	CHECK(!(n = register_notification(&filter, NULL, notified, &notification)), "%#lx", n);
	CHECK(DeviceIoControl(dev, IOCTL_UMDF_EVENT, "event 1", 8, NULL, 0, &n, NULL));
	CHECK(!WaitForSingleObject(got.event, 5000));
	CHECK(got.size >= 8 && got.size < 16 && !strcmp(got.data, "event 1") && IsEqualGUID(&got.guid, &event_guid) &&
	      got.name_offset == ~0u, "%lu %ld %s", got.size, got.name_offset, got.data);
	unregister(notification);
	CloseHandle(got.event);
}

static void test_device(int with_neither, int impersonation)
{
	HANDLE dev = open_file("", 0);
	ULONG timers;

	CHECK(dev != INVALID_HANDLE_VALUE, "%s", device_path);
	if (dev == INVALID_HANDLE_VALUE)
		return;
	CHECK(get_state(dev), "%lu", state.size);
	CHECK(state.pid && state.pid != GetCurrentProcessId());
	timers = state.timers;
	test_buffers(dev, with_neither);
	test_queues();
	test_files(dev);
	test_impersonation(impersonation);
	test_targets(dev);
	test_event(dev);
	CHECK(get_state(dev) && state.timers > timers + 3, "%lu %lu", timers, state.timers);
	CloseHandle(dev);

	/* its other name */
	dev = CreateFileA("\\\\.\\LswUmdfTest", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0,
			  NULL);
	CHECK(dev != INVALID_HANDLE_VALUE);
	CHECK(get_state(dev));
	CloseHandle(dev);
}

/* the same in a 32-bit program */
/* returns the exit code */
static DWORD run(char *command)
{
	PROCESS_INFORMATION process;
	STARTUPINFOA startup = { sizeof(startup) };
	DWORD ret = ~0u;

	if (!CreateProcessA(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process))
		return ret;
	CHECK(!WaitForSingleObject(process.hProcess, 60000));
	CHECK(GetExitCodeProcess(process.hProcess, &ret));
	CloseHandle(process.hProcess);
	CloseHandle(process.hThread);
	return ret;
}

static void test_32bit(int with_neither, int impersonation)
{
	char exe[MAX_PATH], command[1000];
	DWORD n;

	GetModuleFileNameA(NULL, exe, sizeof(exe));
	strcpy(strrchr(exe, '\\') + 1, "umdf32.exe");
	if (GetFileAttributesA(exe) == INVALID_FILE_ATTRIBUTES) {
		printf("there is no umdf32.exe\n");
		return;
	}
	snprintf(command, sizeof(command), "\"%s\" client %s %d %d", exe, device_path, with_neither, impersonation);
	CHECK(!(n = run(command)), "%lu", n);
}

/***** installation *****/

static BOOL (WINAPI *get_device_property)(HDEVINFO, SP_DEVINFO_DATA *, const DEVPROPKEY *, DEVPROPTYPE *, BYTE *, DWORD,
					  DWORD *, DWORD);
static BOOL (WINAPI *get_interface_property)(HDEVINFO, SP_DEVICE_INTERFACE_DATA *, const DEVPROPKEY *, DEVPROPTYPE *,
					     BYTE *, DWORD, DWORD *, DWORD);
static CONFIGRET (WINAPI *disable_device)(DEVINST, ULONG), (WINAPI *enable_device)(DEVINST, ULONG);

/* the number of devices that can be used now */
static int find(void)
{
	struct { SP_DEVICE_INTERFACE_DETAIL_DATA_A data; char space[300]; } detail;
	static const DEVPROPKEY key = { UMDF_PROPERTIES, 3 };
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	HDEVINFO set = SetupDiGetClassDevsA(&interface_guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	WCHAR text[64] = L"";
	DEVPROPTYPE type;
	int n;

	for (n = 0; SetupDiEnumDeviceInterfaces(set, NULL, &interface_guid, n, &iface); n++) {
		detail.data.cbSize = sizeof(detail.data);
		CHECK(SetupDiGetDeviceInterfaceDetailA(set, &iface, &detail.data, sizeof(detail), NULL, NULL));
		snprintf(device_path, sizeof(device_path), "%s", detail.data.DevicePath);
		if (!get_interface_property(set, &iface, &key, &type, (BYTE *)text, sizeof(text), NULL, 0) ||
		    wcscmp(text, L"written by the driver"))
			device_path[0] = 0;
	}
	SetupDiDestroyDeviceInfoList(set);
	return n;
}

static int wait_for(int count)
{
	int i, n = -1;

	for (i = 0; i < 100 && (n = find()) != count; i++)
		Sleep(100);
	return n;
}

static ULONG problem_of(DEVINST node)
{
	ULONG status = 0, problem = 0;

	if (CM_Get_DevNode_Status(&status, &problem, node, 0))
		return ~0u;
	return status & DN_HAS_PROBLEM ? problem : status & DN_STARTED ? 0 : 1000;
}

static ULONG read_value(HKEY root, const char *path, const char *name)
{
	ULONG value = 0xdead;
	DWORD size = sizeof(value);
	HKEY key;

	if (RegOpenKeyExA(root, path, 0, KEY_READ | KEY_WOW64_64KEY, &key))
		return 0xbad;
	RegQueryValueExA(key, name, NULL, NULL, (BYTE *)&value, &size);
	RegCloseKey(key);
	return value;
}

static void set_parameter(const char *name, ULONG value)
{
	static const char *const services[] = { "lswumdf", "lswumdffilter" };
	char path[200];
	HKEY key;
	int i;

	for (i = 0; i < 2; i++) {
		sprintf(path, SERVICES "%s\\Parameters", services[i]);
		CHECK(!RegCreateKeyExA(HKEY_LOCAL_MACHINE, path, 0, NULL, 0, KEY_WRITE | KEY_WOW64_64KEY, NULL, &key, NULL));
		CHECK(!RegSetValueExA(key, name, 0, REG_DWORD, (BYTE *)&value, sizeof(value)));
		RegCloseKey(key);
	}
}

static void check_registry(HDEVINFO set, SP_DEVINFO_DATA *device, const char *drivers, int second)
{
	static const DEVPROPKEY property = { UMDF_PROPERTIES, 2 };
	WCHAR text[64] = L"";
	char list[100] = "", binary[MAX_PATH] = "";
	DWORD size = sizeof(list);
	DEVPROPTYPE type;
	HKEY key;

	key = SetupDiOpenDevRegKey(set, device, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
	CHECK(key != INVALID_HANDLE_VALUE);
	CHECK(!RegGetValueA(key, "WUDF", "DriverList", RRF_RT_REG_MULTI_SZ, NULL, list, &size));
	CHECK(!strcmp(list, "lswumdf") && !strcmp(list + 8, "lswumdffilter"), "%s", list);
	CHECK(read_value(key, "WUDF", "MethodNeitherAction") == (second ? 0xdead : 1));
	/* what the driver has written */
	CHECK(read_value(key, "lswumdf", "Written") == 4321, "%lu", read_value(key, "lswumdf", "Written"));
	RegCloseKey(key);

	size = sizeof(binary);
	CHECK(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, SERVICES "lswumdf", 0, KEY_READ | KEY_WOW64_64KEY, &key));
	CHECK(!RegQueryValueExA(key, "ImagePath", NULL, NULL, (BYTE *)binary, &size));
	CHECK(!strnicmp(binary, drivers, strlen(drivers)), "%s", binary);
	RegCloseKey(key);

	CHECK(get_device_property(set, device, &property, &type, (BYTE *)text, sizeof(text), NULL, 0) &&
	      type == DEVPROP_TYPE_STRING && !wcscmp(text, L"written by the driver"), "%ls", text);
}

/* the framework that the driver wants */
static void test_versions(DEVINST node)
{
	static const struct { ULONG major, minor, minimum, starts, newer, functions, structures; } versions[] = {
		{ 2, 0, 0, 1 }, { 2, 15, 0, 1 }, { 2, 17, 0, 1 }, { 2, 19, 0, 1 }, { 2, 21, 0, 1 }, { 2, 23, 0, 1 },
		{ 2, 25, 25, 1, 0 }, { 2, 27, 15, 1, 0 }, { 2, 29, 15, 1, 0 }, { 2, 31, 15, 1, 0 },
		/* newer ones: only if the driver can do without what's new */
		{ 2, 36, 33, 1, 1, 274, 78 }, { 2, 36, 36, 0 }, { 3, 0, 0, 0 },
		{ 2, 33, 33, 1, 0 },
	};
	HANDLE dev;
	ULONG n;
	int i;

	for (i = 0; i < ARRAYSIZE(versions); i++) {
		CHECK(!(n = disable_device(node, 0)), "%#lx", n);
		CHECK(!find());
		set_parameter("TestMajorVersion", versions[i].major);
		set_parameter("TestVersion", versions[i].minor);
		set_parameter("TestMinimumVersion", versions[i].minimum);
		enable_device(node, 0);
		if (!versions[i].starts) {
			CHECK(!find() && problem_of(node) && problem_of(node) < 1000, "%d: %lu", i, problem_of(node));
			continue;
		}
		CHECK((n = wait_for(1)) == 1 && !problem_of(node), "2.%lu: %lu, %lu", versions[i].minor, n, problem_of(node));
		/* version 2.0 has no properties of interfaces */
		if (versions[i].minor && !device_path[0])
			CHECK(0, "2.%lu: no interface property", versions[i].minor);
		dev = CreateFileA("\\\\.\\LswUmdfTest", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
				  0, NULL);
		CHECK(dev != INVALID_HANDLE_VALUE);
		memset(&state, 0, sizeof(state));
		CHECK(get_state(dev));
		CHECK(state.version == versions[i].minor && state.client_is_newer == versions[i].newer, "2.%lu: %lu %lu",
		      versions[i].minor, state.version, state.client_is_newer);
		if (versions[i].newer)
			CHECK(state.function_count == versions[i].functions && state.structure_count == versions[i].structures,
			      "%lu %lu", state.function_count, state.structure_count);
		CHECK(state.report.checks > 15 && !state.report.failures, "2.%lu:\n%s", versions[i].minor, state.report.text);
		checks += state.report.checks;
		CloseHandle(dev);
	}
}

static int is_directory(const WCHAR *path)
{
	DWORD attributes = GetFileAttributesW(path);

	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static void test_restart(DEVINST node)
{
	HANDLE dev, old;
	ULONG n;

	CHECK((dev = open_file("", 0)) != INVALID_HANDLE_VALUE);
	CHECK(get_state(dev));
	CHECK(state.prepared == 1 && !state.released && state.d0_entries == 1 && !state.d0_exits && state.io_started == 1,
	      "%lu %lu %lu %lu %lu", state.prepared, state.released, state.d0_entries, state.d0_exits, state.io_started);
	CHECK(wcsstr(state.data_directory, L"lswumdf"), "%ls", state.data_directory);
	CHECK(is_directory(state.data_directory), "%ls", state.data_directory);
	CHECK(is_directory(state.device_directory), "%ls", state.device_directory);
	CloseHandle(dev);
	CHECK(!(n = disable_device(node, 0)), "%#lx", n);
	CHECK(!find());
	CHECK(problem_of(node) == CM_PROB_DISABLED, "%lu", problem_of(node));
	CHECK(!(n = enable_device(node, 0)), "%#lx", n);
	CHECK((n = wait_for(1)) == 1, "%lu", n);
	CHECK((dev = open_file("", 0)) != INVALID_HANDLE_VALUE);
	CHECK(get_state(dev) && state.prepared == 1 && !state.released);

	/* there can be a new one while a program still has a file of the old one */
	old = dev;
	CHECK(!(n = disable_device(node, 0)), "%#lx", n);
	CHECK((n = wait_for(0)) == 0, "%lu", n);
	CHECK(!(n = enable_device(node, 0)), "%#lx", n);
	CHECK((n = wait_for(1)) == 1, "%lu", n);
	CHECK((dev = open_file("", 0)) != INVALID_HANDLE_VALUE);
	CHECK(get_state(dev) && state.created == 1 && !state.released);
	CHECK(!get_state(old));
	CloseHandle(old);
	CHECK(get_state(dev) && state.created == 1 && !state.cleaned && !state.closed && !state.released);
	CloseHandle(dev);
}

static const char *get_events(void)
{
	static char text[64];
	DWORD size = sizeof(text);

	text[0] = 0;
	RegGetValueA(HKEY_LOCAL_MACHINE, UMDF_EVENTS, "Events", RRF_RT_REG_SZ, NULL, text, &size);
	return text;
}

/* A device goes away while somebody uses it: its driver hears of it at once, and has to keep what belongs to
 * the file until that is closed. */
static void test_removal(HDEVINFO set, SP_DEVINFO_DATA *device, int in_use)
{
	SP_DEVINSTALL_PARAMS_A params = { sizeof(params) };
	OVERLAPPED ov = { 0 };
	HANDLE dev;
	DWORD n;
	HKEY key;
	int i;

	CHECK(!RegCreateKeyExA(HKEY_LOCAL_MACHINE, UMDF_EVENTS, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, NULL));
	/* the driver may still have to hear that other files are closed */
	Sleep(300);
	RegDeleteValueA(key, "Events");
	if (!in_use) {
		CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, device));
		for (i = 0; i < 50 && !strchr(get_events(), 'D'); i++)
			Sleep(100);
		CHECK(!strcmp(get_events(), "XRD"), "%s", get_events());
		RegCloseKey(key);
		RegDeleteKeyA(HKEY_LOCAL_MACHINE, UMDF_EVENTS);
		return;
	}
	CHECK((dev = open_file("", FILE_FLAG_OVERLAPPED)) != INVALID_HANDLE_VALUE);
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	CHECK(!DeviceIoControl(dev, IOCTL_UMDF_PARK, NULL, 0, NULL, 0, NULL, &ov) && GetLastError() == ERROR_IO_PENDING);
	CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, device));
	CHECK(SetupDiGetDeviceInstallParamsA(set, device, &params));
	printf("     flags %#lx, events %s\n", params.Flags, get_events());
	CHECK(!WaitForSingleObject(ov.hEvent, 5000));
	CHECK(!GetOverlappedResult(dev, &ov, &n, FALSE));
	printf("     the request ended with error %lu\n", GetLastError());
	CHECK(!DeviceIoControl(dev, IOCTL_UMDF_STATE, NULL, 0, &state, sizeof(state), &n, &ov) &&
	      (GetLastError() != ERROR_IO_PENDING || !GetOverlappedResult(dev, &ov, &n, TRUE)));
	printf("     the next one with error %lu\n", GetLastError());
	CHECK(open_file("", 0) == INVALID_HANDLE_VALUE);
	printf("     nobody can open it, error %lu\n", GetLastError());
	Sleep(300);
	CHECK(!strcmp(get_events(), "SXR"), "%s", get_events());
	CloseHandle(dev);
	for (i = 0; i < 50 && !strchr(get_events(), 'D'); i++)
		Sleep(100);
	CHECK(!strcmp(get_events(), "SXRCLD"), "%s", get_events());
	CloseHandle(ov.hEvent);
	RegCloseKey(key);
	RegDeleteKeyA(HKEY_LOCAL_MACHINE, UMDF_EVENTS);
}

static void expand(char *path, const char *name)
{
	GetSystemDirectoryA(path, MAX_PATH);
	strcat(path, name);
}

static void test_package(const char *driver, int second)
{
	SP_DEVINFO_DATA device = { sizeof(device) };
	char path[MAX_PATH], dir[MAX_PATH], drivers[MAX_PATH], text[400], *name = "";
	BOOL reboot = TRUE;
	HDEVINFO set;
	HANDLE dev;
	FILE *f;
	int i, n;

	GetTempPathA(sizeof(dir) - 20, dir);
	strcat(dir, "lswumdf");
	CreateDirectoryA(dir, NULL);
	SetCurrentDirectoryA(dir);
	CHECK(CopyFileA(driver, "lswumdf.dll", FALSE) && CopyFileA(driver, "lswumdffilter.dll", FALSE), "%s", driver);
	f = fopen("lswumdf.inf", "w");
	CHECK(f != NULL);
	if (!f)
		return;
	fprintf(f, inf, second ? included : own_service, second ? "13" : "12,UMDF",
		second ? "" : "UmdfMethodNeitherAction=Copy\nUmdfImpersonationLevel=Impersonation\n",
		second ? "%13%" : "%12%\\UMDF", second ? "%13%" : "%12%\\UMDF");
	fclose(f);
	GetFullPathNameA("lswumdf.inf", sizeof(path), path, NULL);
	expand(drivers, second ? "\\DriverStore\\FileRepository\\" : "\\drivers\\UMDF\\");

	RegDeleteTreeA(HKEY_LOCAL_MACHINE, SERVICES "lswumdf");
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, SERVICES "lswumdffilter");
	set_parameter("FromInf", 0x4567);
	set = SetupDiCreateDeviceInfoList(&class_guid, NULL);
	CHECK(set != INVALID_HANDLE_VALUE);
	CHECK(SetupDiCreateDeviceInfoA(set, "LswUmdf", &class_guid, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(set, &device, SPDRP_HARDWAREID, (const BYTE *)hardware_id,
						sizeof(hardware_id)));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &device));
	if (second) {
		snprintf(text, sizeof(text), "pnputil.exe /add-driver \"%s\" /install", path);
		CHECK(!(n = run(text)), "%d", n);
	} else {
		CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, path, INSTALLFLAG_FORCE, &reboot));
		CHECK(!reboot);
	}
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_SERVICE, NULL, (BYTE *)text, sizeof(text), NULL) &&
	      !stricmp(text, "WUDFRd"), "%s", text);

	CHECK((n = wait_for(1)) == 1 && device_path[0], "%d", n);
	if (n == 1) {
		check_registry(set, &device, drivers, second);
		test_restart(device.DevInst);
		test_device(!second, !second);
		test_32bit(!second, !second);
		if (!second)
			test_versions(device.DevInst);
		CHECK((dev = open_file("", 0)) != INVALID_HANDLE_VALUE);
		CHECK(get_state(dev));
		CHECK(state.report.checks > 30 && !state.report.failures, "in the driver:\n%s", state.report.text);
		checks += state.report.checks;
		CloseHandle(dev);
		test_removal(set, &device, second);
	} else {
		CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &device));
	}
	CHECK((n = wait_for(0)) == 0, "%d", n);
	SetupDiDestroyDeviceInfoList(set);
	set = SetupDiGetClassDevsA(NULL, "ROOT\\LSWUMDF", NULL, DIGCF_ALLCLASSES);
	for (i = 0; SetupDiEnumDeviceInfo(set, i, &device); i++)
		SetupDiCallClassInstaller(DIF_REMOVE, set, &device);
	SetupDiDestroyDeviceInfoList(set);

	/* nothing uses the drivers any more */
	if (!second) {
		for (i = 0; i < 2; i++) {
			expand(text, i ? "\\drivers\\UMDF\\lswumdffilter.dll" : "\\drivers\\UMDF\\lswumdf.dll");
			for (n = 0; n < 50 && !DeleteFileA(text); n++)
				Sleep(50);
			CHECK(GetFileAttributesA(text) == INVALID_FILE_ATTRIBUTES, "%s", text);
		}
	}
	CHECK(!RegDeleteTreeA(HKEY_LOCAL_MACHINE, SERVICES "lswumdf"));
	CHECK(!RegDeleteTreeA(HKEY_LOCAL_MACHINE, SERVICES "lswumdffilter"));
	CHECK(!SetupCopyOEMInfA("lswumdf.inf", NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, path, sizeof(path), NULL, &name) &&
	      GetLastError() == ERROR_FILE_EXISTS);
	CHECK(SetupUninstallOEMInfA(name, SUOI_FORCEDELETE, NULL), "%s", name);
}

int main(int argc, char **argv)
{
	HMODULE mod = LoadLibraryA("setupapi.dll"), cfgmgr = LoadLibraryA("cfgmgr32.dll");
	char path[MAX_PATH];
	BOOL wow64 = FALSE;

	if (argc > 4 && !strcmp(argv[1], "client")) {
		snprintf(device_path, sizeof(device_path), "%s", argv[2]);
		test_device(atoi(argv[3]), atoi(argv[4]));
		return finish("umdf client");
	}
	if (IsWow64Process(GetCurrentProcess(), &wow64) && wow64) {
		printf("umdf64.exe installs the driver, and starts this program for the 32-bit part\n");
		return finish("umdf");
	}
	get_device_property = (void *)GetProcAddress(mod, "SetupDiGetDevicePropertyW");
	get_interface_property = (void *)GetProcAddress(mod, "SetupDiGetDeviceInterfacePropertyW");
	disable_device = (void *)GetProcAddress(cfgmgr, "CM_Disable_DevNode");
	enable_device = (void *)GetProcAddress(cfgmgr, "CM_Enable_DevNode");

	if (argc > 1) {
		GetFullPathNameA(argv[1], sizeof(path), path, NULL);
	} else {
		GetModuleFileNameA(NULL, path, sizeof(path));
		sprintf(strrchr(path, '\\') + 1, "testumdf%d.dll", (int)sizeof(void *) * 8);
	}
	test_package(path, 0);
	test_package(path, 1);
	return finish("umdf");
}
