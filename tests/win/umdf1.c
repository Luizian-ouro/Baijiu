// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Install devices whose drivers are DLLs for version 1 of the User-Mode Driver
 * Framework (testumdf1.dll, two times: for the device, and as a filter above
 * that), and stacks where one of the two is for version 2 (testumdf.dll).
 *
 *	umdf164.exe [WINTEST=name of a package]
 *	umdf132.exe client path ...	what a 32-bit program does with the device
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
#include "testumdf1.h"

#define SERVICES "Software\\Microsoft\\Windows NT\\CurrentVersion\\WUDF\\Services\\"

static const GUID interface_guid = UMDF_INTERFACE, class_guid = UMDF_CLASS;
static const char hardware_id[] = "Root\\LswUmdf1\0";
static char device_path[200];

/* what the function driver and the filter are written for, and what the .inf file says */
static struct package {
	const char *name;
	int version, filter_version;
	int synchronized;
	int store;			/* the drivers stay where the package is */
	int coinstaller;		/* 1: named but not there, 2: one that wants to update the framework */
} packages[] = {
	{ "first", 1, 1, 0, 0, 2 },
	{ "synchronized", 1, 1, 1, 1, 1 },
	{ "above version 2", 2, 1, 0, 1, 0 },
	{ "below version 2", 1, 2, 0, 0, 0 },
}, *package = packages;

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=LswUmdf\n"
	"ClassGuid={3b5a52a1-6d41-4e4a-9c59-0e1d3a2b7713}\n"
	"Provider=%Provider%\n"
	"DriverVer=12/25/2026,1.2.3.4\n"
	"[ClassInstall32]\n"
	"AddReg=ClassReg\n"
	"[ClassReg]\n"
	"HKR,,,,\"LSW test devices\"\n"
	"[Manufacturer]\n"
	"%Provider%=Models,NTamd64,NTx86\n"
	"[Models.NTamd64]\n"
	"%DeviceName%=Install,Root\\LswUmdf1\n"
	"[Models.NTx86]\n"
	"%DeviceName%=Install,Root\\LswUmdf1\n"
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
	"ServiceBinary=%12%\\WUDFRd.sys\n"
	"[Files]\n"
	"lswumdf1.dll\n"
	"lswumdf1filter.dll\n"
	"[SourceDisksNames]\n"
	"1=%DeviceName%\n"
	"[SourceDisksFiles]\n"
	"lswumdf1.dll=1\n"
	"lswumdf1filter.dll=1\n"
	"[Strings]\n"
	"Provider=\"LSW\"\n"
	"DeviceName=\"LSW test device\"\n"
	"[Install.NT.Wdf]\n"
	"UmdfMethodNeitherAction=Copy\n"
	"UmdfImpersonationLevel=Impersonation\n"
	"UmdfService=lswumdf1,Driver\n"
	"UmdfService=lswumdf1filter,Filter\n"
	"UmdfServiceOrder=lswumdf1,lswumdf1filter\n";

static const char coinstaller_inf[] =
	"[Install.NT.CoInstallers]\n"
	"AddReg=CoInstallerReg\n"
	"CopyFiles=CoInstallerFiles\n"
	"[CoInstallerReg]\n"
	"HKR,,CoInstallers32,0x00010000,\"WudfUpdate_01011.dll\"\n"
	"[CoInstallerFiles]\n"
	"WudfUpdate_01011.dll\n"
	"[SourceDisksFiles]\n"
	"WudfUpdate_01011.dll=1\n";

/***** programs that use the device, 32-bit ones too *****/

static struct umdf_state state;

static HANDLE open_file(const char *name, DWORD flags)
{
	char path[300];

	snprintf(path, sizeof(path), "%s%s", device_path, name);
	return CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
			   OPEN_EXISTING, flags, NULL);
}

static BOOL control(HANDLE dev, ULONG code, void *in, DWORD in_size, void *out, DWORD out_size, DWORD expected)
{
	DWORD n = 0;

	return DeviceIoControl(dev, code, in, in_size, out, out_size, &n, NULL) && n == expected;
}

static int get_state(HANDLE dev)
{
	return control(dev, IOCTL_UMDF_STATE, NULL, 0, &state, sizeof(state), sizeof(state)) &&
	       state.size == sizeof(state);
}

static void add_report(const char *where, const struct report *report)
{
	checks += report->checks;
	failures += report->failures;
	if (report->failures)
		printf("in the %s:\n%s", where, report->text);
}

static void test_buffers(HANDLE dev)
{
	static UCHAR in[100000], out[100000];
	char text[100] = "";
	HRESULT error;
	ULONG i, bad;
	DWORD n = 0;

	for (i = 0; i < sizeof(in); i++)
		in[i] = i * 7;
	CHECK(control(dev, IOCTL_UMDF_ECHO, in, sizeof(in), out, sizeof(out), sizeof(out)));
	for (i = bad = 0; i < sizeof(in); i++)
		bad += (UCHAR)~in[i] != out[i];
	CHECK(!bad, "%lu", bad);
	CHECK(!control(dev, IOCTL_UMDF_ECHO, in, 10, out, 9, 0) && GetLastError() == ERROR_INSUFFICIENT_BUFFER);
	CHECK(!control(dev, IOCTL_UMDF_ECHO, NULL, 0, out, 9, 0) && GetLastError() == ERROR_INSUFFICIENT_BUFFER);
	CHECK(!control(dev, TESTDRV_CTL(99, METHOD_BUFFERED), NULL, 0, NULL, 0, 0) &&
	      GetLastError() == ERROR_INVALID_FUNCTION);

	memcpy(out, in, sizeof(out));
	CHECK(control(dev, IOCTL_UMDF_DIRECT, NULL, 0, out, sizeof(out), sizeof(out)));
	for (i = bad = 0; i < sizeof(in); i++)
		bad += (UCHAR)(in[i] + 1) != out[i];
	CHECK(!bad, "%lu", bad);
	memset(out, 3, 2000);
	memset(out + 2000, 4, 3000);
	CHECK(control(dev, IOCTL_UMDF_IN_DIRECT, out, 1, out + 1, 4000, 1999));
	memset(out, 0, sizeof(out));
	CHECK(control(dev, IOCTL_UMDF_NEITHER, in, sizeof(in), out, sizeof(out), sizeof(out)));
	for (i = bad = 0; i < sizeof(in); i++)
		bad += (UCHAR)(in[i] + 1) != out[i];
	CHECK(!bad, "%lu", bad);

	CHECK(WriteFile(dev, "some text", 10, &n, NULL) && n == 10, "%lu", n);
	CHECK(ReadFile(dev, text, sizeof(text), &n, NULL) && n == 10 && !strcmp(text, "some text"), "%lu %s", n, text);
	CHECK(ReadFile(dev, text, 4, &n, NULL) && n == 4, "%lu", n);
	if (package->version != 1)
		return;

	/* the input stays what it was while the driver writes the output */
	memset(in, 1, 50);
	CHECK(control(dev, IOCTL_UMDF1_BUFFERS, in, 50, out, 100, 0));
	/* programs see the error that the driver has chosen */
	error = HRESULT_FROM_WIN32(ERROR_NO_MEDIA_IN_DRIVE);
	CHECK(!control(dev, IOCTL_UMDF1_ERROR, &error, sizeof(error), out, 100, 0) &&
	      GetLastError() == ERROR_NO_MEDIA_IN_DRIVE);
	error = HRESULT_FROM_NT(0xc000009d);	/* STATUS_DEVICE_NOT_CONNECTED */
	CHECK(!control(dev, IOCTL_UMDF1_ERROR, &error, sizeof(error), out, 100, 0) &&
	      GetLastError() == ERROR_DEVICE_NOT_CONNECTED);
	error = S_OK;
	CHECK(control(dev, IOCTL_UMDF1_ERROR, &error, sizeof(error), out, 100, 5));
}

static BOOL start(HANDLE dev, ULONG code, void *in, DWORD in_size, void *out, DWORD out_size, OVERLAPPED *ov)
{
	return DeviceIoControl(dev, code, in, in_size, out, out_size, NULL, ov) || GetLastError() == ERROR_IO_PENDING;
}

static BOOL ended(HANDLE dev, OVERLAPPED *ov, DWORD expected)
{
	DWORD n = 0;

	return !WaitForSingleObject(ov->hEvent, 5000) && GetOverlappedResult(dev, ov, &n, FALSE) && n == expected;
}

static DWORD WINAPI other_overlap(void *dev)
{
	OVERLAPPED ov = { .hEvent = CreateEventA(NULL, TRUE, FALSE, NULL) };
	ULONG value = 0;

	CHECK(start(dev, IOCTL_UMDF1_OVERLAP, NULL, 0, &value, sizeof(value), &ov));
	CHECK(ended(dev, &ov, sizeof(value)));
	CloseHandle(ov.hEvent);
	return value;
}

static void test_queues(void)
{
	HANDLE dev = open_file("", FILE_FLAG_OVERLAPPED), dev2 = open_file("", FILE_FLAG_OVERLAPPED);
	ULONG left = 0, ms = 100, value[2] = { 0 };
	OVERLAPPED ov[4] = { 0 }, now = { 0 };
	struct umdf1_seen seen;
	struct report report;
	double begin;
	int i;
	HANDLE thread;

	CHECK(dev != INVALID_HANDLE_VALUE && dev2 != INVALID_HANDLE_VALUE);
	now.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	if (package->version == 1)
		CHECK(start(dev, IOCTL_UMDF1_SEEN, NULL, 0, &seen, sizeof(seen), &now) && ended(dev, &now, sizeof(seen)));
	for (i = 0; i < 4; i++) {
		ov[i].hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		CHECK(!DeviceIoControl(i == 3 ? dev2 : dev, IOCTL_UMDF_PARK, NULL, 0, NULL, 0, NULL, &ov[i]) &&
		      GetLastError() == ERROR_IO_PENDING, "%d", i);
	}
	/* others are still served; the first one that came is the first one that goes */
	CHECK(start(dev2, IOCTL_UMDF_RELEASE, NULL, 0, &left, sizeof(left), &now) && ended(dev2, &now, 4) && left == 3,
	      "%lu", left);
	CHECK(ended(dev, &ov[0], 0));
	CHECK(WaitForSingleObject(ov[1].hEvent, 50) == WAIT_TIMEOUT);
	CHECK(CancelIoEx(dev, &ov[1]));
	CHECK(!ended(dev, &ov[1], 0) && GetLastError() == ERROR_OPERATION_ABORTED);
	/* the others of a file go with it */
	CloseHandle(dev2);
	CHECK(!WaitForSingleObject(ov[3].hEvent, 5000));
	CHECK(ov[3].Internal == 0xc0000120, "%#lx", (ULONG)ov[3].Internal);
	CHECK(WaitForSingleObject(ov[2].hEvent, 50) == WAIT_TIMEOUT);
	CHECK(CancelIo(dev));
	CHECK(!ended(dev, &ov[2], 0) && GetLastError() == ERROR_OPERATION_ABORTED);

	begin = seconds();
	CHECK(!DeviceIoControl(dev, IOCTL_UMDF_LATER, &ms, sizeof(ms), NULL, 0, NULL, &now) &&
	      GetLastError() == ERROR_IO_PENDING);
	CHECK(ended(dev, &now, 0));
	CHECK(seconds() - begin > 0.08 && seconds() - begin < 3, "%.3f", seconds() - begin);
	if (package->version != 1)
		goto done;

	CHECK(start(dev, IOCTL_UMDF1_SEEN, NULL, 0, &seen, sizeof(seen), &now) && ended(dev, &now, sizeof(seen)));
	CHECK(seen.canceled_on_queue == 3 && !seen.canceled, "%lu %lu", seen.canceled_on_queue, seen.canceled);
	/* one that the driver has taken */
	CHECK(!DeviceIoControl(dev, IOCTL_UMDF1_CANCELABLE, NULL, 0, NULL, 0, NULL, &ov[0]) &&
	      GetLastError() == ERROR_IO_PENDING);
	CHECK(WaitForSingleObject(ov[0].hEvent, 50) == WAIT_TIMEOUT);
	CHECK(CancelIoEx(dev, &ov[0]));
	CHECK(!ended(dev, &ov[0], 0) && GetLastError() == ERROR_OPERATION_ABORTED);
	CHECK(start(dev, IOCTL_UMDF1_SEEN, NULL, 0, &seen, sizeof(seen), &now) && ended(dev, &now, sizeof(seen)));
	CHECK(!seen.canceled_on_queue && seen.canceled == 1, "%lu %lu", seen.canceled_on_queue, seen.canceled);
	CHECK(!DeviceIoControl(dev, IOCTL_UMDF1_CANCELABLE, NULL, 0, NULL, 0, NULL, &ov[0]) &&
	      GetLastError() == ERROR_IO_PENDING);
	CHECK(start(dev, IOCTL_UMDF1_UNMARK, NULL, 0, NULL, 0, &now) && ended(dev, &now, 0));
	CHECK(ended(dev, &ov[0], 7));

	/* whether callbacks run at the same time */
	thread = CreateThread(NULL, 0, other_overlap, dev, 0, NULL);
	CHECK(start(dev, IOCTL_UMDF1_OVERLAP, NULL, 0, &value[0], sizeof(value[0]), &ov[0]));
	CHECK(ended(dev, &ov[0], sizeof(value[0])));
	CHECK(!WaitForSingleObject(thread, 5000));
	GetExitCodeThread(thread, &value[1]);
	CloseHandle(thread);
	CHECK(max(value[0], value[1]) == (package->synchronized ? 1 : 2), "%lu %lu", value[0], value[1]);

	memset(&report, 0, sizeof(report));
	CHECK(start(dev, IOCTL_UMDF1_QUEUES, NULL, 0, &report, sizeof(report), &now) && ended(dev, &now, sizeof(report)));
	add_report("driver", &report);
	CHECK(report.checks > 20, "%lu", report.checks);
done:
	for (i = 0; i < 4; i++)
		CloseHandle(ov[i].hEvent);
	CloseHandle(now.hEvent);
	CloseHandle(dev);
}

static void test_files(HANDLE dev)
{
	OVERLAPPED ov = { .Offset = 0x89abcdef, .OffsetHigh = 0x1234567 };
	ULONG created, cleaned, closed;
	struct umdf1_params params;
	struct umdf1_seen seen;
	struct umdf_file file;
	LARGE_INTEGER size;
	char buffer[8];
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
	CHECK(control(dev2, IOCTL_UMDF_FILE, NULL, 0, &file, sizeof(file), sizeof(file)));
	CHECK(file.ioctls == 1 && !wcscmp(file.name, L"\\some\\name"), "%lu %ls", file.ioctls, file.name);
	CHECK(control(dev2, IOCTL_UMDF_FILE, NULL, 0, &file, sizeof(file), sizeof(file)));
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
	if (package->version != 1)
		return;

	dev2 = CreateFileA(device_path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(dev2 != INVALID_HANDLE_VALUE);
	CHECK(WriteFile(dev2, "12345", 5, &n, &ov) && n == 5);
	ov.Offset++;
	CHECK(ReadFile(dev2, buffer, 7, &n, &ov) && n == 5);
	CHECK(control(dev2, IOCTL_UMDF1_PARAMS, NULL, 0, &params, sizeof(params), sizeof(params)));
	CHECK(params.sharing == FILE_SHARE_WRITE && params.options >> 24 == 1, "%#lx %#lx", params.sharing, params.options);
	CHECK((params.access & (FILE_READ_DATA | FILE_WRITE_DATA)) == (FILE_READ_DATA | FILE_WRITE_DATA), "%#lx",
	      params.access);
	CHECK(params.write_size == 5 && params.write_offset == 0x123456789abcdefull, "%lu %#llx", params.write_size,
	      params.write_offset);
	CHECK(params.read_size == 7 && params.read_offset == 0x123456789abcdf0ull, "%lu %#llx", params.read_size,
	      params.read_offset);
	CHECK(params.pid == GetCurrentProcessId() && params.initiator == GetCurrentProcessId(), "%lu %lu", params.pid,
	      params.initiator);
	CHECK(params.is_32bit == (sizeof(void *) == 4) && params.mode == 2 && !params.from_driver && params.io_type == 2,
	      "%lu %lu %lu %lu", params.is_32bit, params.mode, params.from_driver, params.io_type);

	CHECK(control(dev2, IOCTL_UMDF1_SEEN, NULL, 0, &seen, sizeof(seen), sizeof(seen)));
	CHECK(FlushFileBuffers(dev2));
	size.QuadPart = 0;
	CHECK(GetFileSizeEx(dev2, &size) && size.QuadPart == 12345, "%#llx", size.QuadPart);
	CHECK(control(dev2, IOCTL_UMDF1_SEEN, NULL, 0, &seen, sizeof(seen), sizeof(seen)));
	CHECK(seen.flushes == 1 && seen.queries == 1 && !seen.sets, "%lu %lu %lu", seen.flushes, seen.queries, seen.sets);
	CHECK(seen.query_class == 5 && seen.query_size == 24, "%lu %lu", seen.query_class, seen.query_size);
	CloseHandle(dev2);
}

static void test_impersonation(void)
{
	static const struct { DWORD sqos, level, ok; } tests[] = {
		{ 0, SecurityImpersonation, 1 },
		{ SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, SecurityIdentification, 1 },
		{ SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, SecurityImpersonation, 0 },
		{ SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, SecurityIdentification, 0 },
	};
	struct umdf_client client;
	WCHAR user[64] = L"";
	DWORD n = 64;
	HANDLE dev;
	int i;

	GetUserNameW(user, &n);
	for (i = 0; i < ARRAYSIZE(tests); i++) {
		dev = open_file("", tests[i].sqos);
		CHECK(dev != INVALID_HANDLE_VALUE);
		memset(&client, 0xcc, sizeof(client));
		CHECK(control(dev, IOCTL_UMDF_IMPERSONATE, (void *)&tests[i].level, sizeof(tests[i].level), &client,
			      sizeof(client), sizeof(client)), "%d", i);
		CHECK((!client.status) == tests[i].ok && client.calls == tests[i].ok && !client.after, "%d: %#lx %lu %lu", i,
		      client.status, client.calls, client.after);
		CHECK(client.pid == GetCurrentProcessId(), "%lu", client.pid);
		if (tests[i].ok)
			CHECK(client.level == tests[i].level, "%d: %lu", i, client.level);
		if (tests[i].ok && tests[i].level == SecurityImpersonation)
			CHECK(!wcscmp(client.user, user), "%ls", client.user);
		CloseHandle(dev);
	}
}

static void test_targets(HANDLE dev)
{
	struct umdf_filter filter;
	struct report report;
	WCHAR path[200], name[20] = { 0 };

	MultiByteToWideChar(CP_ACP, 0, device_path, -1, path, 180);
	memset(&report, 0, sizeof(report));
	CHECK(control(dev, IOCTL_UMDF_TARGET, path, wcslen(path) * sizeof(WCHAR), &report, sizeof(report), sizeof(report)));
	add_report("driver", &report);
	CHECK(report.checks > 5, "%lu", report.checks);

	wcscat(path, L"\\passed");
	if (package->version == 1)
		CHECK(control(dev, IOCTL_UMDF1_PASS_ON, path, (wcslen(path) + 1) * sizeof(WCHAR), name, sizeof(name),
			      sizeof(L"passed")) && !wcscmp(name, L"passed"));

	/* a file that a driver opens is one for the driver below it */
	memset(&filter, 0, sizeof(filter));
	CHECK(control(dev, IOCTL_UMDF_FILTER, NULL, 0, &filter, sizeof(filter), sizeof(filter)));
	add_report("filter", &filter.report);
	CHECK(filter.passed > 5 && filter.echo == ~0x12345678u, "%lu %#lx", filter.passed, filter.echo);
	CHECK(!filter.created && filter.file.ioctls == 2 && !wcscmp(filter.file.name, L"\\from filter"), "%#lx %lu %ls",
	      filter.created, filter.file.ioctls, filter.file.name);
}

static HANDLE got_event;
static char got_data[64];

static DWORD CALLBACK notified(HCMNOTIFICATION notification, void *context, CM_NOTIFY_ACTION action,
			       CM_NOTIFY_EVENT_DATA *data, DWORD size)
{
	static const GUID event_guid = UMDF_EVENT;

	if (action != CM_NOTIFY_ACTION_DEVICECUSTOMEVENT || !IsEqualGUID(&data->u.DeviceHandle.EventGuid, &event_guid))
		return ERROR_SUCCESS;
	memcpy(got_data, data->u.DeviceHandle.Data, min(data->u.DeviceHandle.DataSize, sizeof(got_data) - 1));
	SetEvent(got_event);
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
	got_event = CreateEventA(NULL, TRUE, FALSE, NULL);
	filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
	filter.u.DeviceHandle.hTarget = dev;
	CHECK(!(n = register_notification(&filter, NULL, notified, &notification)), "%#lx", n);
	CHECK(control(dev, IOCTL_UMDF_EVENT, (void *)"event 1", 8, NULL, 0, 0));
	CHECK(!WaitForSingleObject(got_event, 5000));
	CHECK(!strcmp(got_data, "event 1"), "%s", got_data);
	unregister(notification);
	CloseHandle(got_event);
}

static void test_device(void)
{
	HANDLE dev = open_file("", 0);

	CHECK(dev != INVALID_HANDLE_VALUE, "%s", device_path);
	if (dev == INVALID_HANDLE_VALUE)
		return;
	CHECK(get_state(dev), "%lu", state.size);
	CHECK(state.pid && state.pid != GetCurrentProcessId());
	test_buffers(dev);
	test_queues();
	test_files(dev);
	test_impersonation();
	test_targets(dev);
	test_event(dev);
	CloseHandle(dev);

	/* its other name */
	dev = CreateFileA("\\\\.\\LswUmdfTest", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0,
			  NULL);
	CHECK(dev != INVALID_HANDLE_VALUE);
	CHECK(get_state(dev));
	CloseHandle(dev);
}

/* the same in a 32-bit program */
static void test_32bit(void)
{
	PROCESS_INFORMATION process;
	STARTUPINFOA startup = { sizeof(startup) };
	char exe[MAX_PATH], command[1000];
	DWORD ret = ~0u;

	GetModuleFileNameA(NULL, exe, sizeof(exe));
	strcpy(strrchr(exe, '\\') + 1, "umdf132.exe");
	if (GetFileAttributesA(exe) == INVALID_FILE_ATTRIBUTES) {
		printf("there is no umdf132.exe\n");
		return;
	}
	snprintf(command, sizeof(command), "\"%s\" client %s %d", exe, device_path, (int)(package - packages));
	CHECK(CreateProcessA(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process));
	CHECK(!WaitForSingleObject(process.hProcess, 60000));
	CHECK(GetExitCodeProcess(process.hProcess, &ret) && !ret, "%lu", ret);
	CloseHandle(process.hProcess);
	CloseHandle(process.hThread);
}

/***** installation *****/

static CONFIGRET (WINAPI *disable_device)(DEVINST, ULONG), (WINAPI *enable_device)(DEVINST, ULONG);
static BOOL (WINAPI *get_device_property)(HDEVINFO, SP_DEVINFO_DATA *, const DEVPROPKEY *, DEVPROPTYPE *, BYTE *, DWORD,
					  DWORD *, DWORD);

/* the number of devices that can be used now */
static int find(void)
{
	struct { SP_DEVICE_INTERFACE_DETAIL_DATA_A data; char space[300]; } detail;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	HDEVINFO set = SetupDiGetClassDevsA(&interface_guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	int n;

	for (n = 0; SetupDiEnumDeviceInterfaces(set, NULL, &interface_guid, n, &iface); n++) {
		detail.data.cbSize = sizeof(detail.data);
		CHECK(SetupDiGetDeviceInterfaceDetailA(set, &iface, &detail.data, sizeof(detail), NULL, NULL));
		snprintf(device_path, sizeof(device_path), "%s", detail.data.DevicePath);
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

/* what the .inf file and the driver have written */
/* the sample drivers for USB devices don't work without this */
static void check_bus(DEVINST node, const char *expected)
{
	ULONG type = 0, bus = 0, size = sizeof(GUID);
	GUID guid;
	char text[40];

	CHECK(!CM_Get_DevNode_Registry_PropertyA(node, CM_DRP_BUSTYPEGUID, &type, &guid, &size, 0));
	CHECK(type == REG_BINARY && size == sizeof(GUID));
	snprintf(text, sizeof(text), "%08lx", guid.Data1);
	CHECK(!strcmp(text, expected), "%s", text);
	size = sizeof(bus);
	CHECK(!CM_Get_DevNode_Registry_PropertyA(node, CM_DRP_LEGACYBUSTYPE, &type, &bus, &size, 0));
	CHECK(type == REG_DWORD && size == sizeof(DWORD) && bus == 15 /* PNPBus */, "%lu", bus);
	size = sizeof(bus);
	CHECK(!CM_Get_DevNode_Registry_PropertyA(node, CM_DRP_BUSNUMBER, &type, &bus, &size, 0));
	CHECK(type == REG_DWORD && size == sizeof(DWORD));
}

static void check_registry(HDEVINFO set, SP_DEVINFO_DATA *device)
{
	static const DEVPROPKEY property = { UMDF_PROPERTIES, 2 };
	char list[100] = "", clsid[64] = "";
	WCHAR text[64] = L"";
	DWORD size = sizeof(list), value = 0;
	DEVPROPTYPE type;
	HKEY key;

	key = SetupDiOpenDevRegKey(set, device, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
	CHECK(key != INVALID_HANDLE_VALUE);
	CHECK(!RegGetValueA(key, "WUDF", "DriverList", RRF_RT_REG_MULTI_SZ, NULL, list, &size));
	CHECK(!strcmp(list, "lswumdf1") && !strcmp(list + 9, "lswumdf1filter"), "%s", list);
	size = sizeof(value);
	CHECK(!RegGetValueA(key, "lswumdf1", "Written", RRF_RT_REG_DWORD, NULL, &value, &size) && value == 4321, "%lu", value);
	RegCloseKey(key);
	CHECK(get_device_property(set, device, &property, &type, (BYTE *)text, sizeof(text), NULL, 0) &&
	      type == DEVPROP_TYPE_STRING && !wcscmp(text, L"written by the driver"), "%ls", text);
	size = sizeof(clsid);
	if (package->version == 1)
		CHECK(!RegGetValueA(HKEY_LOCAL_MACHINE, SERVICES "lswumdf1", "DriverCLSID", RRF_RT_REG_SZ, NULL, clsid, &size) &&
		      !stricmp(clsid, "{3b5a52a1-6d41-4e4a-9c59-0e1d3a2b7721}"), "%s", clsid);
}

static void test_restart(DEVINST node)
{
	HANDLE dev;
	ULONG n;

	CHECK((dev = open_file("", 0)) != INVALID_HANDLE_VALUE);
	CHECK(get_state(dev));
	CHECK(state.prepared == 1 && !state.released && state.d0_entries == 1 && !state.d0_exits && state.io_started == 1,
	      "%lu %lu %lu %lu %lu", state.prepared, state.released, state.d0_entries, state.d0_exits, state.io_started);
	CloseHandle(dev);
	CHECK(!(n = disable_device(node, 0)), "%#lx", n);
	CHECK(!find());
	CHECK(problem_of(node) == CM_PROB_DISABLED, "%lu", problem_of(node));
	CHECK(!(n = enable_device(node, 0)), "%#lx", n);
	CHECK((n = wait_for(1)) == 1, "%lu", n);
	CHECK((dev = open_file("", 0)) != INVALID_HANDLE_VALUE);
	CHECK(get_state(dev) && state.prepared == 1 && !state.released);
	CloseHandle(dev);
}

static const char *wait_for_events(char last)
{
	static char text[64];
	DWORD size;
	int i;

	for (i = 0; i < 50; i++) {
		size = sizeof(text);
		text[0] = 0;
		RegGetValueA(HKEY_LOCAL_MACHINE, UMDF_EVENTS, "Events", RRF_RT_REG_SZ, NULL, text, &size);
		if (strchr(text, last))
			break;
		Sleep(100);
	}
	return text;
}

/* The device goes away, with a program that still uses it: the driver has to keep what belongs to the file until
 * that is closed. */
static void test_removal(HDEVINFO set, SP_DEVINFO_DATA *device, int in_use)
{
	OVERLAPPED ov = { 0 };
	const char *events;
	HANDLE dev;
	HKEY key;

	CHECK(!RegCreateKeyExA(HKEY_LOCAL_MACHINE, UMDF_EVENTS, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, NULL));
	/* the driver may still have to hear that other files are closed */
	Sleep(300);
	RegDeleteValueA(key, "Events");
	if (in_use) {
		CHECK((dev = open_file("", FILE_FLAG_OVERLAPPED)) != INVALID_HANDLE_VALUE);
		ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		CHECK(!DeviceIoControl(dev, IOCTL_UMDF_PARK, NULL, 0, NULL, 0, NULL, &ov) &&
		      GetLastError() == ERROR_IO_PENDING);
		CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, device));
		CHECK(!ended(dev, &ov, 0));
		CHECK(open_file("", 0) == INVALID_HANDLE_VALUE);
		events = wait_for_events('R');
		CHECK(!strcmp(events, "SXR"), "%s", events);
		CloseHandle(dev);
		CloseHandle(ov.hEvent);
		events = wait_for_events('D');
		CHECK(!strncmp(events, "SXRCLD", 6), "%s", events);
	} else {
		CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, device));
		events = wait_for_events('D');
		CHECK(!strncmp(events, "XRD", 3), "%s", events);
	}
	/* that was its last device */
	if (package->version == 1) {
		events = wait_for_events('U');
		CHECK(events[strlen(events) - 1] == 'U', "%s", events);
	}
	RegCloseKey(key);
	RegDeleteKeyA(HKEY_LOCAL_MACHINE, UMDF_EVENTS);
}

/* the parts of the .inf file that are different */
static void write_inf(FILE *f)
{
	static const char *const sections[] = { "Driver", "Filter" }, *const files[] = { "", "filter" };
	const char *dir = package->store ? "%13%" : "%12%\\UMDF";
	int i;

	fputs(inf, f);
	fprintf(f, "[DestinationDirs]\nDefaultDestDir=%s\n", package->store ? "13" : "12,UMDF");
	if (package->coinstaller)
		fprintf(f, "CoInstallerFiles=11\n%s", coinstaller_inf);
	fprintf(f, "[DeviceReg]\nHKR,,FromInf,0x00010001,0x1234\n");
	if (package->synchronized)
		fprintf(f, "HKR,,Synchronized,0x00010001,1\n");
	for (i = 0; i < 2; i++) {
		fprintf(f, "[%s]\nServiceBinary=%s\\lswumdf1%s.dll\n", sections[i], dir, files[i]);
		if ((i ? package->filter_version : package->version) == 1)
			fprintf(f, "UmdfLibraryVersion=1.%d.0\nDriverCLSID={3b5a52a1-6d41-4e4a-9c59-0e1d3a2b772%d}\n",
				i ? 9 : 11, i + 1);
		else
			fprintf(f, "UmdfLibraryVersion=2.15.0\n");
	}
}

static void get_driver(char *path, int version)
{
	GetModuleFileNameA(NULL, path, MAX_PATH);
	sprintf(strrchr(path, '\\') + 1, version == 1 ? "testumdf1%d.dll" : "testumdf%d.dll", (int)sizeof(void *) * 8);
}

/* there can be one from a run that has been stopped */
static void remove_devices(void)
{
	SP_DEVINFO_DATA device = { sizeof(device) };
	HDEVINFO set = SetupDiGetClassDevsA(NULL, "ROOT\\LSWUMDF1", NULL, DIGCF_ALLCLASSES);
	int i;

	for (i = 0; SetupDiEnumDeviceInfo(set, i, &device); i++)
		SetupDiCallClassInstaller(DIF_REMOVE, set, &device);
	SetupDiDestroyDeviceInfoList(set);
}

static void test_package(void)
{
	static const char *const services[] = { "lswumdf1", "lswumdf1filter" };
	SP_DEVINFO_DATA device = { sizeof(device) };
	char path[MAX_PATH], dir[MAX_PATH], text[400], *name = "";
	const DWORD parameter = 0x4567;
	BOOL reboot = TRUE;
	HDEVINFO set;
	HANDLE dev;
	FILE *f;
	int i, n;

	remove_devices();
	GetTempPathA(sizeof(dir) - 20, dir);
	strcat(dir, "lswumdf1");
	CreateDirectoryA(dir, NULL);
	SetCurrentDirectoryA(dir);
	get_driver(path, package->version);
	CHECK(CopyFileA(path, "lswumdf1.dll", FALSE), "%s", path);
	get_driver(path, package->filter_version);
	CHECK(CopyFileA(path, "lswumdf1filter.dll", FALSE), "%s", path);
	DeleteFileA("WudfUpdate_01011.dll");
	if (package->coinstaller == 2) {
		get_driver(path, 1);
		CHECK(CopyFileA(path, "WudfUpdate_01011.dll", FALSE), "%s", path);
	}
	f = fopen("lswumdf1.inf", "w");
	CHECK(f != NULL);
	if (!f)
		return;
	write_inf(f);
	fclose(f);
	GetFullPathNameA("lswumdf1.inf", sizeof(path), path, NULL);

	for (i = 0; i < 2; i++) {
		sprintf(text, SERVICES "%s", services[i]);
		RegDeleteTreeA(HKEY_LOCAL_MACHINE, text);
		strcat(text, "\\Parameters");	/* for the driver that needs version 2 */
		RegSetKeyValueA(HKEY_LOCAL_MACHINE, text, "FromInf", REG_DWORD, &parameter, sizeof(parameter));
	}
	set = SetupDiCreateDeviceInfoList(&class_guid, NULL);
	CHECK(set != INVALID_HANDLE_VALUE);
	CHECK(SetupDiCreateDeviceInfoA(set, "LswUmdf1", &class_guid, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(set, &device, SPDRP_HARDWAREID, (const BYTE *)hardware_id,
						sizeof(hardware_id)));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &device));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, path, INSTALLFLAG_FORCE, &reboot));
	CHECK(!reboot);
	/* our framework isn't older than any other */
	CHECK(RegDeleteKeyA(HKEY_LOCAL_MACHINE, UMDF1_KEY) == ERROR_FILE_NOT_FOUND);

	CHECK((n = wait_for(1)) == 1, "%d, problem %lu", n, problem_of(device.DevInst));
	if (n == 1) {
		check_registry(set, &device);
		check_bus(device.DevInst, "1530ea73");
		test_restart(device.DevInst);
		test_device();
		test_32bit();
		CHECK((dev = open_file("", 0)) != INVALID_HANDLE_VALUE);
		CHECK(get_state(dev));
		add_report("driver", &state.report);
		CHECK(state.report.checks > 30, "%lu", state.report.checks);
		CloseHandle(dev);
		test_removal(set, &device, package->synchronized);
	} else {
		CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &device));
	}
	CHECK((n = wait_for(0)) == 0, "%d", n);
	SetupDiDestroyDeviceInfoList(set);
	remove_devices();

	for (i = 0; i < 2; i++) {
		if (!package->store) {
			/* nothing uses the drivers any more */
			GetSystemDirectoryA(text, MAX_PATH);
			sprintf(text + strlen(text), "\\drivers\\UMDF\\%s.dll", services[i]);
			for (n = 0; n < 50 && !DeleteFileA(text); n++)
				Sleep(50);
			CHECK(GetFileAttributesA(text) == INVALID_FILE_ATTRIBUTES, "%s", text);
		}
		sprintf(text, SERVICES "%s", services[i]);
		CHECK(!RegDeleteTreeA(HKEY_LOCAL_MACHINE, text));
	}
	CHECK(!SetupCopyOEMInfA("lswumdf1.inf", NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, path, sizeof(path), NULL, &name) &&
	      GetLastError() == ERROR_FILE_EXISTS);
	CHECK(SetupUninstallOEMInfA(name, SUOI_FORCEDELETE, NULL), "%s", name);
}

/***** a USB driver, for the device of tests/usb/device.c as in usbdrv.c *****/

static const char usb_inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=LswUmdf\n"
	"ClassGuid={3b5a52a1-6d41-4e4a-9c59-0e1d3a2b7713}\n"
	"Provider=\"LSW\"\n"
	"DriverVer=12/25/2026,1.2.3.4\n"
	"[ClassInstall32]\n"
	"AddReg=ClassReg\n"
	"[ClassReg]\n"
	"HKR,,,,\"LSW test devices\"\n"
	"[Manufacturer]\n"
	"\"LSW\"=Models,NTamd64,NTx86\n"
	"[Models.NTamd64]\n"
	"\"LSW USB device\"=Install,USB\\VID_1209&PID_0001\n"
	"[Models.NTx86]\n"
	"\"LSW USB device\"=Install,USB\\VID_1209&PID_0001\n"
	"[Install.NT]\n"
	"CopyFiles=Files\n"
	"[Install.NT.HW]\n"
	"AddReg=DeviceReg\n"
	"[DeviceReg]\n"
	"HKR,,LowerFilters,0x00010008,WinUsb\n"
	"[Install.NT.Services]\n"
	"AddService=WUDFRd,0x000001fa,WUDFRD_ServiceInstall\n"
	"AddService=WinUsb,0x000001f8,WinUsb_ServiceInstall\n"
	"[WUDFRD_ServiceInstall]\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%12%\\WUDFRd.sys\n"
	"[WinUsb_ServiceInstall]\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%12%\\WinUSB.sys\n"
	"[Files]\n"
	"lswumdf1usb.dll\n"
	"[SourceDisksNames]\n"
	"1=\"LSW\"\n"
	"[SourceDisksFiles]\n"
	"lswumdf1usb.dll=1\n"
	"[DestinationDirs]\n"
	"Files=12,UMDF\n"
	"[Install.NT.Wdf]\n"
	"KmdfService=WINUSB,WinUsb_Install\n"
	"UmdfDispatcher=WinUsb\n"
	"UmdfService=lswumdf1usb,Driver\n"
	"UmdfServiceOrder=lswumdf1usb\n"
	"[WinUsb_Install]\n"
	"KmdfLibraryVersion=1.9\n"
	"[Driver]\n"
	"UmdfLibraryVersion=1.9.0\n"
	"DriverCLSID={3b5a52a1-6d41-4e4a-9c59-0e1d3a2b7723}\n"
	"ServiceBinary=%12%\\UMDF\\lswumdf1usb.dll\n";

#define USB_ID "USB\\VID_1209&PID_0001"

static BOOL plug(const char *command)
{
	char program[MAX_PATH], line[MAX_PATH * 2];
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;

	GetEnvironmentVariableA("LSW_USB_DEVICE", program, sizeof(program));
	snprintf(line, sizeof(line), "\"\\\\?\\unix%s\" %s", program, command);
	if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
		return FALSE;
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return TRUE;
}

static BOOL find_usb(SP_DEVINFO_DATA *device, DWORD flags)
{
	HDEVINFO set = SetupDiGetClassDevsA(NULL, USB_ID, NULL, DIGCF_ALLCLASSES | flags);
	SP_DEVINFO_DATA info = { sizeof(info) };
	BOOL ret = SetupDiEnumDeviceInfo(set, 0, &info);

	if (device)
		*device = info;
	SetupDiDestroyDeviceInfoList(set);
	return ret;
}

static void test_usb_device(void)
{
	UCHAR data[3000], in[3000];
	struct report report;
	const char *events;
	OVERLAPPED ov = { 0 }, other = { 0 };
	HANDLE dev;
	HKEY key;
	DWORD n;
	int i;

	CHECK((dev = open_file("", FILE_FLAG_OVERLAPPED)) != INVALID_HANDLE_VALUE);
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	memset(&report, 0, sizeof(report));
	CHECK(start(dev, IOCTL_UMDF1_USB, NULL, 0, &report, sizeof(report), &ov) && ended(dev, &ov, sizeof(report)));
	add_report("USB driver", &report);
	CHECK(report.checks > 100, "%lu", report.checks);

	/* a program's data go through the driver to the device; meanwhile the driver wants to suspend it */
	Sleep(500);
	for (i = 0; i < 3000; i++)
		data[i] = i * 3;
	CHECK(WriteFile(dev, data, 3000, NULL, &ov) || GetLastError() == ERROR_IO_PENDING);
	CHECK(ended(dev, &ov, 3000));
	CHECK(!ReadFile(dev, in, 3000, NULL, &ov) && GetLastError() == ERROR_IO_PENDING);
	n = 3000;
	other.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	CHECK(start(dev, IOCTL_UMDF1_USB, &n, sizeof(n), &report, sizeof(report), &other) && ended(dev, &other, sizeof(report)));
	CHECK(ended(dev, &ov, 3000));
	for (i = 1; i < 3000 && in[i] == (UCHAR)(in[i - 1] + 1); i++);
	CHECK(i == 3000, "%d", i);
	CloseHandle(other.hEvent);
	CHECK(!ReadFile(dev, in, 3000, NULL, &ov) && GetLastError() == ERROR_IO_PENDING);
	CHECK(WaitForSingleObject(ov.hEvent, 50) == WAIT_TIMEOUT);
	CHECK(CancelIo(dev));
	CHECK(!ended(dev, &ov, 0) && GetLastError() == ERROR_OPERATION_ABORTED);

	/* it's pulled out while a program and the driver itself read from it */
	CHECK(!RegCreateKeyExA(HKEY_LOCAL_MACHINE, UMDF_EVENTS, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, NULL));
	RegDeleteValueA(key, "Events");
	CHECK(!ReadFile(dev, in, 3000, NULL, &ov) && GetLastError() == ERROR_IO_PENDING);
	CHECK(plug("stop"));
	CHECK(!WaitForSingleObject(ov.hEvent, 5000));
	CHECK(!GetOverlappedResult(dev, &ov, &n, FALSE));
	CHECK(!wait_for(0));
	CloseHandle(dev);
	CloseHandle(ov.hEvent);
	events = wait_for_events('D');
	CHECK(!strncmp(events, "SXRD", 4), "%s", events);
	RegCloseKey(key);
	RegDeleteKeyA(HKEY_LOCAL_MACHINE, UMDF_EVENTS);
}

static void test_usb(void)
{
	SP_DEVINFO_DATA device;
	char path[MAX_PATH], dir[MAX_PATH], inf[MAX_PATH] = "";
	DWORD size = sizeof(inf);
	BOOL reboot = TRUE;
	HDEVINFO set;
	HKEY key;
	FILE *f;
	int i, n;

	GetTempPathA(sizeof(dir) - 20, dir);
	strcat(dir, "lswumdf1");
	CreateDirectoryA(dir, NULL);
	SetCurrentDirectoryA(dir);
	get_driver(path, 1);
	CHECK(CopyFileA(path, "lswumdf1usb.dll", FALSE), "%s", path);
	f = fopen("lswumdf1usb.inf", "w");
	CHECK(f != NULL);
	if (!f)
		return;
	fputs(usb_inf, f);
	fclose(f);
	GetFullPathNameA("lswumdf1usb.inf", sizeof(path), path, NULL);

	CHECK(plug("single"));
	for (i = 0; i < 300 && !find_usb(&device, DIGCF_PRESENT); i++)
		Sleep(100);
	CHECK(i < 300);
	if (i == 300)
		return;
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, USB_ID, path, INSTALLFLAG_FORCE, &reboot));
	CHECK((n = wait_for(1)) == 1, "%d, problem %lu", n, problem_of(device.DevInst));
	check_bus(device.DevInst, "9d7debbc");
	if (n == 1)
		test_usb_device();
	else
		CHECK(plug("stop"));

	/* the next test wants the usual driver */
	set = SetupDiGetClassDevsA(NULL, USB_ID, NULL, DIGCF_ALLCLASSES);
	device.cbSize = sizeof(device);
	for (i = 0; SetupDiEnumDeviceInfo(set, i, &device); i++) {
		key = SetupDiOpenDevRegKey(set, &device, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
		CHECK(!RegQueryValueExA(key, "InfPath", NULL, NULL, (BYTE *)inf, &size));
		RegCloseKey(key);
		CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &device));
	}
	CHECK(i == 1, "%d", i);
	SetupDiDestroyDeviceInfoList(set);
	CHECK(SetupUninstallOEMInfA(inf, SUOI_FORCEDELETE, NULL), "%s", inf);
}

int main(int argc, char **argv)
{
	HMODULE mod = LoadLibraryA("setupapi.dll"), cfgmgr = LoadLibraryA("cfgmgr32.dll");
	char path[MAX_PATH];
	BOOL wow64 = FALSE;
	LONG before;

	if (argc > 3 && !strcmp(argv[1], "client")) {
		snprintf(device_path, sizeof(device_path), "%s", argv[2]);
		package = &packages[atoi(argv[3])];
		test_device();
		return finish("umdf1 client");
	}
	if (IsWow64Process(GetCurrentProcess(), &wow64) && wow64) {
		printf("umdf164.exe installs the driver, and starts this program for the 32-bit part\n");
		return finish("umdf1");
	}
	get_device_property = (void *)GetProcAddress(mod, "SetupDiGetDevicePropertyW");
	disable_device = (void *)GetProcAddress(cfgmgr, "CM_Disable_DevNode");
	enable_device = (void *)GetProcAddress(cfgmgr, "CM_Enable_DevNode");

	for (package = packages; package < packages + ARRAYSIZE(packages); package++) {
		if (!test_wanted(package->name))
			continue;
		get_driver(path, 2);
		if ((package->version == 2 || package->filter_version == 2) &&
		    GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
			printf("SKIP %s, there is no %s\n", package->name, path);
			continue;
		}
		before = failures;
		test_package();
		printf("%-4s %s\n", failures == before ? "ok" : "FAIL", package->name);
		fflush(stdout);
	}
	if (test_wanted("usb")) {
		if (!GetEnvironmentVariableA("LSW_USB_DEVICE", path, sizeof(path))) {
			printf("SKIP usb, LSW_USB_DEVICE isn't set\n");
		} else {
			before = failures;
			test_usb();
			printf("%-4s usb\n", failures == before ? "ok" : "FAIL");
		}
	}
	return finish("umdf1");
}
