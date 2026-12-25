// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Install and start a kernel driver, testdrv.sys, and check from outside what
 * it does.
 *
 *	driver.exe [driver [hardware]]
 */
#include "wintest.h"
#include <winioctl.h>
#include <winsvc.h>
#include "testdrv.h"

static HANDLE dev = INVALID_HANDLE_VALUE;
static SC_HANDLE service;
static char self[MAX_PATH];
static struct event events[200];

static int ioctl(DWORD code, void *in, DWORD in_size, void *out, DWORD out_size, DWORD *size)
{
	DWORD n;

	return DeviceIoControl(dev, code, in, in_size, out, out_size, size ? size : &n, NULL);
}

static int start_driver(const char *arg)
{
	char path[MAX_PATH], full[MAX_PATH], *p;
	SC_HANDLE manager;
	SERVICE_STATUS status;

	if (arg) {
		strcpy(path, arg);
	} else {
		strcpy(path, self);
		p = strrchr(path, '\\');
		sprintf(p + 1, "testdrv%d.sys", (int)sizeof(void *) * 8);
	}
	GetFullPathNameA(path, sizeof(full), full, NULL);
	CHECK((manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS)) != NULL);
	if (!manager)
		return 0;
	/* left over from a run that crashed */
	if ((service = OpenServiceA(manager, "lswtest", SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, "lswtest", "lswtest", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, full, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	if (!service)
		return 0;
	CHECK(StartServiceA(service, 0, NULL), "%s", full);
	dev = CreateFileA("\\\\.\\LswTest", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
			  FILE_ATTRIBUTE_NORMAL, NULL);
	CHECK(dev != INVALID_HANDLE_VALUE);
	return dev != INVALID_HANDLE_VALUE;
}

static void test_self(void)
{
	static struct report report;

	CHECK(ioctl(IOCTL_SELF_TEST, NULL, 0, &report, sizeof(report), NULL));
	checks += report.checks;
	failures += report.failures;
	if (report.failures)
		printf("testdrv.c:\n%s", report.text);
	CHECK(report.checks > 40);
}

static void test_requests(void)
{
	struct pointers ptrs;
	ULONG number = 41, answer = 0, i;
	UCHAR buf[10000];
	OVERLAPPED ov = { 0 };
	HANDLE save = dev;
	DWORD n;

	memset(buf, 7, sizeof(buf));
	CHECK(ioctl(IOCTL_DIRECT, NULL, 0, buf, sizeof(buf), &n) && n == sizeof(buf));
	for (i = 0; i < sizeof(buf) && buf[i] == 8; i++)
		;
	CHECK(i == sizeof(buf), "byte %lu is %d", i, buf[i % sizeof(buf)]);

	ptrs.in = (ULONG_PTR)&number;
	ptrs.out = (ULONG_PTR)&answer;
	CHECK(ioctl(IOCTL_NEITHER, &ptrs, sizeof(ptrs), NULL, 0, NULL));
	CHECK(answer == 42, "%lu", answer);

	answer = 0;
	CHECK(ioctl(IOCTL_PEND, NULL, 0, &answer, sizeof(answer), &n) && n == sizeof(answer));
	CHECK(answer == 0x600d);

	dev = CreateFileA("\\\\.\\LswTest", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
			  FILE_FLAG_OVERLAPPED, NULL);
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	CHECK(!DeviceIoControl(dev, IOCTL_PEND_FOREVER, NULL, 0, NULL, 0, &n, &ov) &&
	      GetLastError() == ERROR_IO_PENDING);
	CHECK(WaitForSingleObject(ov.hEvent, 50) == WAIT_TIMEOUT);
	CHECK(CancelIo(dev));
	CHECK(WaitForSingleObject(ov.hEvent, 10000) == WAIT_OBJECT_0);
	CHECK(!GetOverlappedResult(dev, &ov, &n, FALSE) && GetLastError() == ERROR_OPERATION_ABORTED);
	CloseHandle(ov.hEvent);
	CloseHandle(dev);
	dev = save;

	CHECK(!ioctl(TESTDRV_CTL(100, METHOD_BUFFERED), NULL, 0, NULL, 0, NULL) &&
	      GetLastError() == ERROR_INVALID_FUNCTION);
}

/* start this program again, with arguments */
static HANDLE spawn(const char *args, HANDLE out, PROCESS_INFORMATION *pi)
{
	STARTUPINFOA si = { sizeof(si) };
	char cmd[MAX_PATH * 2];

	if (out) {
		si.dwFlags = STARTF_USESTDHANDLES;
		si.hStdOutput = si.hStdError = out;
	}
	snprintf(cmd, sizeof(cmd), "\"%s\" %s", self, args);
	if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, pi)) {
		memset(pi, 0, sizeof(*pi));
		return NULL;
	}
	return pi->hProcess;
}

#define SHARED_SIZE 200000	/* several pages and more than one 64 KB block */

/* prints the address of some memory, checks later what it looks like */
static int child_memory(void)
{
	ULONG *mem = VirtualAlloc(NULL, SHARED_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	ULONG i, bad = 0;
	char line[16];

	for (i = 0; i < SHARED_SIZE / 4; i++)
		mem[i] = i;
	printf("%llx\n", (ULONGLONG)(ULONG_PTR)mem);
	fflush(stdout);
	if (!fgets(line, sizeof(line), stdin))
		return 100;
	for (i = 0; i < SHARED_SIZE / 4; i++)
		if (mem[i] != i + 1100)
			bad++;
	return bad ? 1 : 0;
}

static void test_other_process(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	HANDLE out_read, out_write, in_read, in_write;
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	struct memory mem = { 0 };
	struct process_info info;
	char cmd[MAX_PATH * 2], line[64] = "";
	DWORD n = 0, code = 0;
	ULONG pid;

	CreatePipe(&out_read, &out_write, &sa, 0);
	CreatePipe(&in_read, &in_write, &sa, 0);
	SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = in_read;
	si.hStdOutput = si.hStdError = out_write;
	sprintf(cmd, "\"%s\" --memory", self);
	CHECK(CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi));
	CloseHandle(out_write);
	CloseHandle(in_read);
	while (!strchr(line, '\n')) {
		DWORD got;

		if (!ReadFile(out_read, line + n, sizeof(line) - 1 - n, &got, NULL) || !got)
			break;
		n += got;
		line[n] = 0;
	}
	mem.address = strtoull(line, NULL, 16);
	mem.pid = pi.dwProcessId;
	mem.size = SHARED_SIZE;
	CHECK(mem.address, "%s", line);
	mem.add = 100;
	CHECK(ioctl(IOCTL_COPY, &mem, sizeof(mem), NULL, 0, NULL));
	mem.add = 1000;
	CHECK(ioctl(IOCTL_ATTACH, &mem, sizeof(mem), NULL, 0, NULL));

	pid = pi.dwProcessId;
	CHECK(ioctl(IOCTL_PROCESS_INFO, &pid, sizeof(pid), &info, sizeof(info), NULL));
	CHECK(info.peb);
	CHECK(info.base);
	/* cut off after 15 characters, like the real one */
	CHECK(!_strnicmp(info.name, strrchr(self, '\\') + 1, 14), "%.16s", info.name);
	pid = 0x7ffffffc;
	CHECK(!ioctl(IOCTL_PROCESS_INFO, &pid, sizeof(pid), &info, sizeof(info), NULL));

	WriteFile(in_write, "go\n", 3, &n, NULL);
	CHECK(WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0);
	GetExitCodeProcess(pi.hProcess, &code);
	CHECK(code == 0, "%lu", code);
	CloseHandle(out_read);
	CloseHandle(in_write);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
}

static const struct event *find_event(DWORD count, ULONG type, ULONG pid, const WCHAR *name)
{
	DWORD i;

	for (i = 0; i < count; i++)
		if (events[i].type == type && events[i].pid == pid &&
		    (!name || wcsstr(events[i].name, name)))
			return &events[i];
	return NULL;
}

static void test_notifications(void)
{
	const struct event *start, *exit, *thread, *image, *ntdll;
	PROCESS_INFORMATION pi, denied;
	ULONG on = 1;
	DWORD n = 0, code, count;
	HMODULE dll;
	int i;

	CHECK(ioctl(IOCTL_WATCH, &on, sizeof(on), NULL, 0, NULL));
	CHECK(spawn("--exit 5 some-argument", NULL, &pi) != NULL);
	CHECK(WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0);
	GetExitCodeProcess(pi.hProcess, &code);
	CHECK(code == 5, "%lu", code);

	/* the callback says no */
	SetLastError(0);
	CHECK(!spawn("--exit 6 forbidden-by-driver", NULL, &denied) && GetLastError() == ERROR_ACCESS_DENIED);

	dll = LoadLibraryA("msacm32.dll");
	CHECK(dll != NULL);

	/* exits are not waited for */
	for (i = 0; i < 100; i++) {
		if (!ioctl(IOCTL_GET_EVENTS, NULL, 0, events, sizeof(events), &n))
			break;
		if (find_event(n / sizeof(*events), EV_PROCESS_EXIT, pi.dwProcessId, NULL) &&
		    find_event(n / sizeof(*events), EV_IMAGE, GetCurrentProcessId(), L"msacm32"))
			break;
		Sleep(50);
	}
	CHECK(i < 100, "after %d tries", i);
	count = n / sizeof(*events);
	start = find_event(count, EV_PROCESS_START, pi.dwProcessId, NULL);
	exit = find_event(count, EV_PROCESS_EXIT, pi.dwProcessId, NULL);
	thread = find_event(count, EV_THREAD_START, pi.dwProcessId, NULL);
	image = find_event(count, EV_IMAGE, pi.dwProcessId, L"driver");
	ntdll = find_event(count, EV_IMAGE, pi.dwProcessId, L"ntdll.dll");
	CHECK(start && exit && start < exit);
	if (start) {
		CHECK(start->other == GetCurrentProcessId(), "%lx", start->other);
		CHECK(wcsstr(start->name, L"driver") != NULL, "%ls", start->name);
		CHECK(wcsstr(start->command, L"some-argument") != NULL, "%ls", start->command);
	}
	CHECK(thread && thread->other == pi.dwThreadId);
	CHECK(thread > start);
	CHECK(find_event(count, EV_THREAD_EXIT, pi.dwProcessId, NULL) != NULL);
	CHECK(image && image->base && image > start);
	CHECK(ntdll && ntdll->base);
	image = find_event(count, EV_IMAGE, GetCurrentProcessId(), L"msacm32");
	CHECK(image && image->base == (ULONG_PTR)dll);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	FreeLibrary(dll);

	on = 0;
	CHECK(ioctl(IOCTL_WATCH, &on, sizeof(on), NULL, 0, NULL));
	CHECK(spawn("--exit 6 forbidden-by-driver", NULL, &denied) != NULL);
	CHECK(WaitForSingleObject(denied.hProcess, 60000) == WAIT_OBJECT_0);
	CloseHandle(denied.hThread);
	CloseHandle(denied.hProcess);
}

static void test_protection(void)
{
	PROCESS_INFORMATION pi;
	HANDLE handle, dup;
	ULONG pid, zero = 0;

	CHECK(spawn("--sleep", NULL, &pi) != NULL);
	pid = pi.dwProcessId;
	CHECK(ioctl(IOCTL_PROTECT, &pid, sizeof(pid), NULL, 0, NULL));

	handle = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
	CHECK(handle != NULL);
	SetLastError(0);
	CHECK(!TerminateProcess(handle, 9) && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(WaitForSingleObject(handle, 0) == WAIT_TIMEOUT);
	CloseHandle(handle);

	/* the handle from before still has everything, its copy does not */
	CHECK(DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(), &dup, 0, FALSE,
			      DUPLICATE_SAME_ACCESS));
	CHECK(!TerminateProcess(dup, 9));
	CloseHandle(dup);

	CHECK(ioctl(IOCTL_PROTECT, &zero, sizeof(zero), NULL, 0, NULL));
	handle = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
	CHECK(TerminateProcess(handle, 9));
	CHECK(WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0);
	CloseHandle(handle);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
}

static void test_unload(void)
{
	SERVICE_STATUS status = { 0 };
	int i;

	CloseHandle(dev);
	CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status));
	for (i = 0; i < 100 && QueryServiceStatus(service, &status) &&
	     status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	CHECK(CreateFileA("\\\\.\\LswTest", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE);
}

int main(int argc, char **argv)
{
	GetModuleFileNameA(NULL, self, sizeof(self));
	if (argc > 1 && !strcmp(argv[1], "--memory"))
		return child_memory();
	if (argc > 2 && !strcmp(argv[1], "--exit"))
		return atoi(argv[2]);
	if (argc > 1 && !strcmp(argv[1], "--sleep")) {
		Sleep(60000);
		return 0;
	}
	if (start_driver(argc > 1 ? argv[1] : NULL)) {
		RUN(test_self);
		RUN(test_requests);
		RUN(test_other_process);
		RUN(test_notifications);
		RUN(test_protection);
		RUN(test_unload);
	}
	return finish("driver");
}
