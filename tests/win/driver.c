// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Install and start a kernel driver, testdrv.sys, and check from outside what
 * it does.
 *
 *	driver.exe [driver]
 *	driver.exe --hardware off|sensors|full
 */
#include "wintest.h"
#include <stddef.h>
#include <winioctl.h>
#include <winsvc.h>
#include <sddl.h>
#include <winternl.h>
#include <psapi.h>
#include <setupapi.h>
#include "testdrv.h"

NTSTATUS NTAPI NtLoadDriver(UNICODE_STRING *);
NTSTATUS NTAPI NtUnloadDriver(UNICODE_STRING *);

static HANDLE dev = INVALID_HANDLE_VALUE;
static SC_HANDLE service;
static char self[MAX_PATH], driver_path[MAX_PATH];
static struct event events[200];

static int ioctl(DWORD code, void *in, DWORD in_size, void *out, DWORD out_size, DWORD *size)
{
	DWORD n;

	return DeviceIoControl(dev, code, in, in_size, out, out_size, size ? size : &n, NULL);
}

static int start_driver(const char *arg)
{
	char path[MAX_PATH], *p;
	SC_HANDLE manager;
	SERVICE_STATUS status;

	if (arg) {
		strcpy(path, arg);
	} else {
		strcpy(path, self);
		p = strrchr(path, '\\');
		sprintf(p + 1, "testdrv%d.sys", (int)sizeof(void *) * 8);
	}
	GetFullPathNameA(path, sizeof(driver_path), driver_path, NULL);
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
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, driver_path, "LswTest", NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	if (!service)
		return 0;
	CHECK(StartServiceA(service, 0, NULL), "%s", driver_path);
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

/* the driver finds a device, and is told when it goes away */
static void test_detected_device(void)
{
	static const GUID test_interface = TESTDRV_INTERFACE;
	static struct report report;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	SP_DEVINFO_DATA node = { sizeof(node) };
	struct notified notified = { 0 };
	char id[200] = "";
	HDEVINFO set;
	int i;

	CHECK(ioctl(IOCTL_DETECT, NULL, 0, &report, sizeof(report), NULL));
	checks += report.checks;
	failures += report.failures;
	if (report.failures)
		printf("testdrv.c:\n%s", report.text);
	CHECK(report.checks > 25, "%lu", report.checks);

	set = SetupDiGetClassDevsA(&test_interface, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	CHECK(set != INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, NULL, &test_interface, 0, &iface));
	CHECK(SetupDiEnumDeviceInfo(set, 0, &node) && SetupDiGetDeviceInstanceIdA(set, &node, id, sizeof(id), NULL));
	CHECK(!_strnicmp(id, "ROOT\\", 5), "%s", id);
	CHECK(!SetupDiEnumDeviceInterfaces(set, NULL, &test_interface, 1, &iface));
	CHECK(SetupDiRemoveDevice(set, &node));
	SetupDiDestroyDeviceInfoList(set);
	for (i = 0; i < 50; i++) {
		struct notified more;

		CHECK(ioctl(IOCTL_NOTIFIED, NULL, 0, &more, sizeof(more), NULL));
		notified.removals += more.removals;
		notified.arrivals += more.arrivals;
		notified.completes += more.completes;
		notified.remove_irps += more.remove_irps;
		notified.other += more.other;
		if (notified.removals && notified.completes && notified.remove_irps)
			break;
		Sleep(100);
	}
	CHECK(notified.removals == 1 && !notified.arrivals, "%lu, %lu", notified.removals, notified.arrivals);
	CHECK(notified.completes == 1, "%lu", notified.completes);
	CHECK(notified.remove_irps == 1, "%lu", notified.remove_irps);
	CHECK(!notified.other);
	set = SetupDiGetClassDevsA(&test_interface, NULL, NULL, DIGCF_DEVICEINTERFACE);
	CHECK(set != INVALID_HANDLE_VALUE && !SetupDiEnumDeviceInterfaces(set, NULL, &test_interface, 0, &iface));
	SetupDiDestroyDeviceInfoList(set);
}

static void test_read_write(void)
{
	static const DWORD sizes[] = { 8, 100, 0x1000, 0x12345, 412236 };
	OVERLAPPED ov = { 0 };
	ULONGLONG *buf;
	DWORD i, j, n;
	HANDLE event;
	UCHAR *data;

	event = OpenEventW(SYNCHRONIZE, FALSE, L"Global\\" TESTDRV_EVENT);
	CHECK(event != NULL, "%lu", GetLastError());
	CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
	buf = VirtualAlloc(NULL, 0x100000, MEM_COMMIT, PAGE_READWRITE);
	for (i = 0; i < ARRAYSIZE(sizes); i++) {
		data = (UCHAR *)buf + i * 0x2108;
		*(ULONGLONG *)data = (ULONG_PTR)data;
		n = 0xdeadbeef;
		CHECK(WriteFile(dev, data, sizes[i], &n, NULL), "%lu: %lu", sizes[i], GetLastError());
		CHECK(n == sizes[i] - 8, "%lu: %lu", sizes[i], n);
		CHECK(!WaitForSingleObject(event, 0));

		memset(data, 0xaa, sizes[i] + 1);
		ov.Offset = 5 * i;
		n = 0xdeadbeef;
		CHECK(ReadFile(dev, data, sizes[i], &n, &ov), "%lu: %lu", sizes[i], GetLastError());
		CHECK(n == sizes[i] / 2, "%lu: %lu", sizes[i], n);
		for (j = 0; j < sizes[i] / 2 && data[j] == (UCHAR)(5 * i + j); j++)
			;
		CHECK(j == sizes[i] / 2, "%lu: byte %lu is %#x", sizes[i], j, data[j]);
		for (; j <= sizes[i] && data[j] == 0xaa; j++)
			;
		CHECK(j == sizes[i] + 1, "%lu: byte %lu is %#x", sizes[i], j, data[j]);
		CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
	}
	/* the driver says no */
	n = 0xdeadbeef;
	SetLastError(0);
	CHECK(!WriteFile(dev, buf, 4, &n, NULL) && GetLastError() == ERROR_INVALID_PARAMETER, "%lu", GetLastError());
	CHECK(!n, "%lu", n);
	VirtualFree(buf, 0, MEM_RELEASE);
	CloseHandle(event);
}

static void test_requests(void)
{
	struct buffers buffers;
	struct pointers ptrs;
	ULONG number = 41, answer = 0, i;
	UCHAR buf[10000], first = 5, *page;
	OVERLAPPED ov = { 0 };
	HANDLE save = dev;
	DWORD n, prot;

	/* nothing for the driver to look at */
	CHECK(ioctl(IOCTL_NOTHING, NULL, 0, NULL, 0, &n) && !n);
	CHECK(ioctl(IOCTL_NOTHING_DIRECT, NULL, 0, NULL, 0, &n) && !n);
	memset(buf, 7, sizeof(buf));
	CHECK(ioctl(IOCTL_DIRECT, NULL, 0, buf, sizeof(buf), &n) && n == sizeof(buf));
	for (i = 0; i < sizeof(buf) && buf[i] == 8; i++)
		;
	CHECK(i == sizeof(buf), "byte %lu is %d", i, buf[i % sizeof(buf)]);
	/* no buffer: that's no error for the system, but this driver doesn't like it */
	SetLastError(0);
	CHECK(!ioctl(IOCTL_DIRECT, NULL, 0, NULL, 0, &n) && GetLastError() == ERROR_INVALID_PARAMETER);

	ptrs.in = (ULONG_PTR)&number;
	ptrs.out = (ULONG_PTR)&answer;
	CHECK(ioctl(IOCTL_NEITHER, &ptrs, sizeof(ptrs), NULL, 0, NULL));
	CHECK(answer == 42, "%lu", answer);

	/* memory that the driver may only read */
	page = VirtualAlloc(NULL, 0x3000, MEM_COMMIT, PAGE_READWRITE);
	for (i = 0; i < 0x3000; i++)
		page[i] = (UCHAR)(first + i);
	CHECK(ioctl(IOCTL_IN_DIRECT, &first, 1, page, 0x3000, &n) && n == 0x3000, "%lx", n);
	CHECK(VirtualProtect(page, 0x3000, PAGE_READONLY, &prot));
	CHECK(ioctl(IOCTL_IN_DIRECT, &first, 1, page, 0x3000, &n) && n == 0x3000, "%lx", n);
	CHECK(page[0] == first && page[0x2fff] == (UCHAR)(first + 0x2fff));
	first += 0x10;
	CHECK(ioctl(IOCTL_IN_DIRECT, &first, 1, page + 0x1010, 0x1234, &n) && n == 0x1234, "%lx", n);
	/* the driver reads this before it writes to it */
	ptrs.in = ptrs.out = (ULONG_PTR)page;
	number = *(ULONG *)page;
	CHECK(VirtualProtect(page, 0x1000, PAGE_READWRITE, &prot));
	CHECK(ioctl(IOCTL_NEITHER, &ptrs, sizeof(ptrs), NULL, 0, NULL));
	CHECK(*(ULONG *)page == number + 1);
	VirtualFree(page, 0, MEM_RELEASE);

	/* memory at a very low address, where Wine normally has something of its own */
	for (page = (UCHAR *)0x20000; page < (UCHAR *)0x110000; page += 0x10000)
		if (VirtualAlloc(page, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
			break;
	if (page < (UCHAR *)0x110000) {
		ptrs.in = (ULONG_PTR)page;
		ptrs.out = (ULONG_PTR)(page + 0x800);
		*(ULONG *)page = 77;
		CHECK(ioctl(IOCTL_NEITHER, &ptrs, sizeof(ptrs), NULL, 0, NULL));
		CHECK(*(ULONG *)(page + 0x800) == 78, "%p: %lu", page, *(ULONG *)(page + 0x800));
		VirtualFree(page, 0, MEM_RELEASE);
	}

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

	/* programs rely on this driver having finished when the function returns */
	for (i = 0; i < 100; i++) {
		CHECK(!DeviceIoControl(dev, IOCTL_PEND_FOREVER, NULL, 0, NULL, 0, &n, &ov) &&
		      GetLastError() == ERROR_IO_PENDING);
		CHECK(CancelIoEx(dev, &ov));
		if (!HasOverlappedIoCompleted(&ov) || WaitForSingleObject(ov.hEvent, 0))
			break;
	}
	CHECK(i == 100, "%lu", i);
	CHECK(!CancelIoEx(dev, &ov) && GetLastError() == ERROR_NOT_FOUND);
	WaitForSingleObject(ov.hEvent, 10000);
	CloseHandle(ov.hEvent);
	CloseHandle(dev);
	dev = save;

	/* the system buffer is another one */
	memset(&buffers, 0, sizeof(buffers));
	CHECK(ioctl(IOCTL_USER_BUFFER, NULL, 0, &buffers, sizeof(buffers), &n) && n == offsetof(struct buffers, direct));
	CHECK(buffers.user == (ULONG_PTR)&buffers, "%#llx instead of %p", buffers.user, &buffers);
	CHECK(buffers.system && buffers.system != buffers.user);
	CHECK(buffers.direct == 0x12345678, "%#lx", buffers.direct);

	CHECK(!ioctl(TESTDRV_CTL(100, METHOD_BUFFERED), NULL, 0, NULL, 0, NULL) &&
	      GetLastError() == ERROR_INVALID_FUNCTION);
}

/* start this program again, with arguments */
static ULONG read_key(ULONG attributes, ULONG access, struct key *result)
{
	memset(result, 0, sizeof(*result));
	result->attributes = attributes;
	result->access = access;
	CHECK(ioctl(IOCTL_READ_KEY, result, sizeof(*result), result, sizeof(*result), NULL));
	return result->open;
}

static void test_permissions(void)
{
	static const char path[] = "System\\CurrentControlSet\\Services\\lswtest\\Parameters";
	SECURITY_DESCRIPTOR *none = NULL, *all = NULL;
	ULONG value = 0x1234;
	struct key result;
	HKEY key, other;
	LSTATUS ret;

	ret = RegCreateKeyExA(HKEY_LOCAL_MACHINE, path, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, NULL);
	CHECK(!ret, "%ld", ret);
	CHECK(!RegSetValueExA(key, "value", 0, REG_DWORD, (BYTE *)&value, sizeof(value)));
	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorA("D:P(D;;GA;;;WD)", SDDL_REVISION_1,
								   (void **)&none, NULL));
	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorA("D:P(A;;GA;;;WD)", SDDL_REVISION_1,
								   (void **)&all, NULL));
	CHECK(!RegSetKeySecurity(key, DACL_SECURITY_INFORMATION, none));

	/* no program gets at the key, but the driver does, and it needn't say what it wants */
	ret = RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &other);
	CHECK(ret == ERROR_ACCESS_DENIED, "%ld", ret);
	CHECK(!read_key(0, KEY_READ, &result) && !result.query && result.value == value, "%#lx %#lx %#lx",
	      result.open, result.query, result.value);
	CHECK(!read_key(0, READ_CONTROL, &result) && !result.query && result.value == value, "%#lx %#lx %#lx",
	      result.open, result.query, result.value);
	/* OBJ_FORCE_ACCESS_CHECK */
	CHECK(read_key(0x400, KEY_READ, &result) == 0xc0000022, "%#lx", result.open);

	CHECK(!RegSetKeySecurity(key, DACL_SECURITY_INFORMATION, all));
	RegCloseKey(key);
	ret = RegDeleteKeyA(HKEY_LOCAL_MACHINE, path);
	CHECK(!ret, "%ld", ret);
	LocalFree(none);
	LocalFree(all);
}

/* open the second device, or something in it; returns the error */
static DWORD open_secure(const char *name, DWORD access)
{
	HANDLE file = CreateFileA(name, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);

	if (file == INVALID_HANDLE_VALUE)
		return GetLastError();
	CloseHandle(file);
	return 0;
}

static const char secure_name[] = "\\\\.\\LswSecure", secure_below[] = "\\\\.\\LswSecure\\some\\name";

static struct secure *make_secure(ULONG how, const WCHAR *sddl, ULONG characteristics, const GUID *class)
{
	static struct secure secure;

	memset(&secure, 0, sizeof(secure));
	secure.how = how;
	secure.characteristics = characteristics;
	wcscpy(secure.sddl, sddl);
	if (class) {
		secure.use_class = TRUE;
		secure.class = *class;
	}
	CHECK(ioctl(IOCTL_SECURE, &secure, sizeof(secure), &secure, sizeof(secure), NULL));
	return &secure;
}

static SERVICE_STATUS service_status = { SERVICE_WIN32_OWN_PROCESS };
static SERVICE_STATUS_HANDLE service_handle;

static DWORD WINAPI service_control(DWORD control, DWORD type, void *data, void *context)
{
	return NO_ERROR;
}

static void WINAPI service_main(DWORD argc, char **argv)
{
	service_handle = RegisterServiceCtrlHandlerExA("lswtest2", service_control, NULL);
	service_status.dwCurrentState = SERVICE_STOPPED;
	service_status.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;
	/* 1 more than the error */
	service_status.dwServiceSpecificExitCode = open_secure(secure_name, GENERIC_READ | GENERIC_WRITE) + 1;
	SetServiceStatus(service_handle, &service_status);
}

/* what a service gets when it opens the device */
static DWORD open_in_service(void)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), service;
	SERVICE_STATUS status = { 0 };
	char cmd[MAX_PATH + 20];
	int i;

	snprintf(cmd, sizeof(cmd), "\"%s\" --service", self);
	service = CreateServiceA(manager, "lswtest2", "lswtest2", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, cmd, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	CHECK(StartServiceA(service, 0, NULL));
	for (i = 0; i < 100; i++) {
		if (!QueryServiceStatus(service, &status) || status.dwCurrentState == SERVICE_STOPPED)
			break;
		Sleep(100);
	}
	CHECK(status.dwCurrentState == SERVICE_STOPPED && status.dwWin32ExitCode == ERROR_SERVICE_SPECIFIC_ERROR);
	DeleteService(service);
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	return status.dwServiceSpecificExitCode - 1;
}

static void check_dacl(const char *expected)
{
	PSECURITY_DESCRIPTOR sd = NULL;
	char buffer[500], *str = NULL;
	DWORD size;

	if (GetFileSecurityA(secure_name, DACL_SECURITY_INFORMATION, buffer, sizeof(buffer), &size))
		sd = buffer;
	CHECK(sd != NULL);
	if (!sd)
		return;
	CHECK(ConvertSecurityDescriptorToStringSecurityDescriptorA(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &str, NULL));
	CHECK(str && !strcmp(str, expected), "%s, expected %s", str, expected);
	LocalFree(str);
}

/* {1c0f3c7a-3d0e-4d5c-8f0b-6a5e2d1b9c44}, no other class has it */
static const GUID test_class = { 0x1c0f3c7a, 0x3d0e, 0x4d5c, { 0x8f, 0x0b, 0x6a, 0x5e, 0x2d, 0x1b, 0x9c, 0x44 } };
#define TEST_CLASS "System\\CurrentControlSet\\Control\\Class\\{1c0f3c7a-3d0e-4d5c-8f0b-6a5e2d1b9c44}"

static void test_device_security(void)
{
	static const DWORD both = GENERIC_READ | GENERIC_WRITE;
	const ULONG access_denied = 0xc0000022;
	SECURITY_DESCRIPTOR *sd = NULL;
	struct secure *secure;
	DWORD value, size;
	LSTATUS ret;
	HKEY key;

	secure = make_secure(SECURE_CREATE, L"D:P(A;;GA;;;WD)", 0, NULL);
	CHECK(!secure->create && !secure->open && !secure->forced_open, "%#lx %#lx %#lx", secure->create, secure->open,
	      secure->forced_open);
	CHECK(secure->type == FILE_DEVICE_UNKNOWN && !secure->exclusive, "%#lx %lu", secure->type, secure->exclusive);
	CHECK(!open_secure(secure_name, both));
	CHECK(!open_secure(secure_below, both));

	/* SDDL_DEVOBJ_KERNEL_ONLY: no program can open it, but drivers can */
	secure = make_secure(SECURE_CREATE, L"D:P", 0, NULL);
	CHECK(!secure->create && !secure->open, "%#lx %#lx", secure->create, secure->open);
	CHECK(secure->forced_open == access_denied, "%#lx", secure->forced_open);
	CHECK(open_secure(secure_name, both) == ERROR_ACCESS_DENIED);
	CHECK(open_secure(secure_name, 0) == ERROR_ACCESS_DENIED);
	CHECK(open_in_service() == ERROR_ACCESS_DENIED);
	/* what is in the device is up to the driver, except if it doesn't want to be asked */
	CHECK(!open_secure(secure_below, both));
	secure = make_secure(SECURE_CREATE, L"D:P", 0x100 /* FILE_DEVICE_SECURE_OPEN */, NULL);
	CHECK(!secure->create, "%#lx", secure->create);
	CHECK(open_secure(secure_name, both) == ERROR_ACCESS_DENIED);
	CHECK(open_secure(secure_below, both) == ERROR_ACCESS_DENIED);

	/* SDDL_DEVOBJ_SYS_ALL: only services */
	secure = make_secure(SECURE_CREATE, L"D:P(A;;GA;;;SY)", 0x100, NULL);
	CHECK(!secure->create && !secure->open, "%#lx %#lx", secure->create, secure->open);
	CHECK(open_secure(secure_name, both) == ERROR_ACCESS_DENIED);
	CHECK(!open_in_service());
	/* the same as the library of the WDK does it */
	secure = make_secure(SECURE_LATER, L"", 0x100, NULL);
	CHECK(!secure->create && !secure->open, "%#lx %#lx", secure->create, secure->open);
	CHECK(open_secure(secure_name, both) == ERROR_ACCESS_DENIED);
	CHECK(open_secure(secure_below, both) == ERROR_ACCESS_DENIED);
	CHECK(!open_in_service());

	/* SDDL_DEVOBJ_SYS_ALL_ADM_RWX_WORLD_R_RES_R */
	secure = make_secure(SECURE_CREATE, L"D:P(A;;GA;;;SY)(A;;GRGWGX;;;BA)(A;;GR;;;WD)(A;;GR;;;RC)", 0x100, NULL);
	CHECK(!secure->create, "%#lx", secure->create);
	CHECK(!open_secure(secure_name, both));
	check_dacl("D:P(A;;FA;;;SY)(A;;0x1201bf;;;BA)(A;;FR;;;WD)(A;;FR;;;RC)");
	secure = make_secure(SECURE_CREATE, L"D:P(A;;GR;;;WD)(A;;WD;;;BA)", 0x100, NULL);
	CHECK(!secure->create, "%#lx", secure->create);
	CHECK(!open_secure(secure_name, GENERIC_READ));
	CHECK(!open_secure(secure_name, MAXIMUM_ALLOWED));
	CHECK(open_secure(secure_name, GENERIC_WRITE) == ERROR_ACCESS_DENIED);
	CHECK(open_secure(secure_below, both) == ERROR_ACCESS_DENIED);

	/* a program changes it, for example a service that lets others in */
	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorA("D:P(A;;GRGW;;;WD)", SDDL_REVISION_1, (void **)&sd, NULL));
	CHECK(SetFileSecurityA(secure_name, DACL_SECURITY_INFORMATION, sd));
	LocalFree(sd);
	CHECK(!open_secure(secure_name, both));
	CHECK(!open_secure(secure_below, both));
	check_dacl("D:P(A;;0x12019f;;;WD)");

	/* mistakes */
	secure = make_secure(SECURE_CREATE, L"nonsense", 0, NULL);
	CHECK(secure->create >= 0xc0000000, "%#lx", secure->create);
	CHECK(open_secure(secure_name, 0) == ERROR_FILE_NOT_FOUND);
	secure = make_secure(SECURE_UNNAMED, L"D:P", 0, NULL);
	CHECK(secure->create == 0xc000000d, "%#lx", secure->create);

	/* the administrator has the last word */
	secure = make_secure(SECURE_CREATE, L"D:P", 0, &test_class);
	CHECK(!secure->create, "%#lx", secure->create);
	CHECK(open_secure(secure_name, both) == ERROR_ACCESS_DENIED);
	ret = RegCreateKeyExA(HKEY_LOCAL_MACHINE, TEST_CLASS "\\Properties", 0, NULL, 0, KEY_WRITE | KEY_WOW64_64KEY, NULL,
			      &key, NULL);
	CHECK(!ret, "%ld", ret);
	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorA("D:P(A;;GA;;;WD)", SDDL_REVISION_1, (void **)&sd, &size));
	CHECK(!RegSetValueExA(key, "Security", 0, REG_BINARY, (BYTE *)sd, size));
	LocalFree(sd);
	value = FILE_DEVICE_SMARTCARD;
	CHECK(!RegSetValueExA(key, "DeviceType", 0, REG_DWORD, (BYTE *)&value, sizeof(value)));
	value = TRUE;
	CHECK(!RegSetValueExA(key, "Exclusive", 0, REG_DWORD, (BYTE *)&value, sizeof(value)));
	RegCloseKey(key);
	secure = make_secure(SECURE_CREATE, L"D:P", 0, &test_class);
	CHECK(!secure->create && secure->type == FILE_DEVICE_SMARTCARD && secure->exclusive, "%#lx %#lx %lu",
	      secure->create, secure->type, secure->exclusive);
	CHECK(!open_secure(secure_name, both));
	RegDeleteKeyExA(HKEY_LOCAL_MACHINE, TEST_CLASS "\\Properties", KEY_WOW64_64KEY, 0);
	RegDeleteKeyExA(HKEY_LOCAL_MACHINE, TEST_CLASS, KEY_WOW64_64KEY, 0);

	make_secure(SECURE_NONE, L"", 0, NULL);
	CHECK(open_secure(secure_name, 0) == ERROR_FILE_NOT_FOUND);
}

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

/* Drivers may wait in the thread of the program as long as they want, only for that one. */

static ULONG wake(ULONG how, ULONG event)
{
	struct wait wait = { how, event };
	ULONG count = -1;

	CHECK(ioctl(IOCTL_WAKE, &wait, sizeof(wait), &count, sizeof(count), NULL));
	return count;
}

static DWORD WINAPI wait_thread(void *arg)
{
	ULONG_PTR what = (ULONG_PTR)arg;
	struct wait wait = { what & 0xff, what >> 8 };
	HANDLE file = CreateFileA("\\\\.\\LswTest", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	ULONG status = -1;
	DWORD n;

	if (!DeviceIoControl(file, IOCTL_WAIT, &wait, sizeof(wait), &status, sizeof(status), &n, NULL))
		status = GetLastError() | 0x10000000;
	CloseHandle(file);
	return status;
}

static HANDLE start_waiting(ULONG how, ULONG event)
{
	return CreateThread(NULL, 0, wait_thread, (void *)(ULONG_PTR)(how | event << 8), 0, NULL);
}

static void wait_for_count(ULONG count)
{
	double end = seconds() + 10;
	ULONG now;

	while ((now = wake(WAKE_COUNT, 0)) != count && seconds() < end)
		Sleep(1);
	CHECK(now == count, "%lu requests wait", now);
}

static DWORD WINAPI pong_thread(void *arg)
{
	struct wait wait = { WAIT_KERNEL, 0 };
	ULONG i, status, bad = 0;

	for (i = 0; i < 500; i++) {
		wait.event = 0;
		bad += !ioctl(IOCTL_WAIT, &wait, sizeof(wait), &status, sizeof(status), NULL);
		wait.event = 1;
		bad += !ioctl(IOCTL_WAKE, &wait, sizeof(wait), &status, sizeof(status), NULL);
	}
	return bad;
}

static void test_waiting(void)
{
	HANDLE threads[WAIT_EVENTS], thread, file;
	struct wait wait = { WAIT_KERNEL, 1 };
	UCHAR buf[100];
	DWORD n, code, i;
	double start;
	ULONG status;

	for (i = 0; i < WAIT_EVENTS; i++)
		threads[i] = start_waiting(i % 2 ? WAIT_KERNEL : WAIT_ALERTABLE, i);
	wait_for_count(WAIT_EVENTS);
	/* others don't notice */
	memset(buf, 7, sizeof(buf));
	CHECK(ioctl(IOCTL_DIRECT, NULL, 0, buf, sizeof(buf), &n) && n == sizeof(buf) && buf[99] == 8);
	file = CreateFileA("\\\\.\\LswTest", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	CloseHandle(file);
	for (i = WAIT_EVENTS; i--; ) {
		CHECK(WaitForSingleObject(threads[i], 0) == WAIT_TIMEOUT);
		wake(WAIT_KERNEL, i);
		CHECK(WaitForSingleObject(threads[i], 10000) == WAIT_OBJECT_0, "%lu", i);
		CHECK(GetExitCodeThread(threads[i], &code) && !code, "%lx", code);
		CloseHandle(threads[i]);
	}
	CHECK(!wake(WAKE_COUNT, 0));

	/* waits that end by themselves */
	thread = start_waiting(WAIT_DELAY, 0);
	wait_for_count(1);
	CHECK(WaitForSingleObject(thread, 0) == WAIT_TIMEOUT);
	CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
	CloseHandle(thread);

	wake(WAKE_LOCK, 0);
	for (i = 0; i < 3; i++)
		threads[i] = start_waiting(WAIT_PUSH_LOCK, 0);
	wait_for_count(3);
	CHECK(WaitForMultipleObjects(3, threads, FALSE, 20) == WAIT_TIMEOUT);
	wake(WAKE_UNLOCK, 0);
	CHECK(WaitForMultipleObjects(3, threads, TRUE, 10000) == WAIT_OBJECT_0);
	for (i = 0; i < 3; i++)
		CloseHandle(threads[i]);

	/* a program that goes away */
	thread = start_waiting(WAIT_ALERTABLE, 3);
	wait_for_count(1);
	TerminateThread(thread, 1);
	wait_for_count(0);
	CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
	CloseHandle(thread);

	/* files that the driver doesn't close at once */
	start = seconds();
	for (i = 0; i < 5; i++) {
		HANDLE save = dev;

		dev = CreateFileA("\\\\.\\LswTest", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(dev != INVALID_HANDLE_VALUE);
		wake(SLOW_CLOSE, 0);
		CloseHandle(dev);
		dev = save;
		if (i % 2)
			wake(WAKE_COUNT, 0);
	}
	CHECK(!wake(CLOSE_OVERLAPS, 0));
	CHECK(seconds() - start >= 0.15, "%f s", seconds() - start);

	/* two that wait for each other */
	thread = CreateThread(NULL, 0, pong_thread, NULL, 0, NULL);
	start = seconds();
	for (i = 0; i < 500; i++) {
		wake(WAIT_KERNEL, 0);
		if (!ioctl(IOCTL_WAIT, &wait, sizeof(wait), &status, sizeof(status), NULL))
			break;
	}
	CHECK(i == 500, "%lu", i);
	printf("     %.0f us for two requests that wait and two that end this\n", (seconds() - start) * 2000);
	CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
	CHECK(GetExitCodeThread(thread, &code) && !code, "%lu", code);
	CloseHandle(thread);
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

struct module {
	HANDLE section;
	void *mapped_base, *base;
	ULONG size, flags;
	WORD load_order, init_order, load_count, name_offset;
	char name[256];
};

#define INFO_LENGTH_MISMATCH	((NTSTATUS)0xc0000004)

struct modules {
	ULONG count;
	struct module module[1];
};

static BOOL find_module(const char *name, struct module *ret, char *first)
{
	struct modules *modules = NULL;
	ULONG i, size = 0;
	BOOL found = FALSE;

	while (NtQuerySystemInformation(11 /* SystemModuleInformation */, modules, size, &size) == INFO_LENGTH_MISMATCH)
		modules = realloc(modules, size);
	if (!modules)
		return FALSE;
	strcpy(first, modules->module[0].name);
	for (i = 0; i < modules->count && !found; i++) {
		*ret = modules->module[i];
		found = !_stricmp(ret->name + ret->name_offset, name);
	}
	free(modules);
	return found;
}

/* what programs see of the drivers that are loaded */
static void test_module_list(void)
{
	char name[MAX_PATH], first[256], path[MAX_PATH + 20];
	struct module module;
	void *list[512];
	DWORD needed = 0, i;
	HANDLE file;

	strcpy(name, strrchr(driver_path, '\\') + 1);
	CHECK(find_module(name, &module, first), "%s isn't in the list", name);
	CHECK(!strcmp(first, "\\SystemRoot\\system32\\ntoskrnl.exe"), "%s", first);
	CHECK(module.size > 0x1000 && module.size < 0x1000000, "%#lx", module.size);
	sprintf(path, "\\??\\%s", driver_path);
	CHECK(!_stricmp(module.name, path), "%s instead of %s", module.name, path);
	CHECK(!find_module("no such.sys", &module, first));

	/* as programs open the files */
	CHECK(find_module("ntoskrnl.exe", &module, first));
	sprintf(path, "\\\\?\\GLOBALROOT%s", module.name);
	file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE, "%s", path);
	CloseHandle(file);

	CHECK(EnumDeviceDrivers(list, sizeof(list), &needed) && needed > 2 * sizeof(void *), "%lu", needed);
	if (sizeof(void *) == 4)	/* Windows doesn't tell them the addresses */
		return;
	for (i = 0; i < needed / sizeof(void *); i++) {
		CHECK((LONG_PTR)list[i] < 0 || i < 2, "%lu: %p", i, list[i]);
		CHECK(GetDeviceDriverBaseNameA(list[i], path, sizeof(path)), "%lu", i);
		if (!_stricmp(path, name))
			break;
	}
	CHECK(i < needed / sizeof(void *), "%s isn't there", name);
}

static void test_unload(void)
{
	SERVICE_STATUS status = { 0 };
	struct module module;
	char first[256];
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
	CHECK(!find_module(strrchr(driver_path, '\\') + 1, &module, first), "still in the list");
}

#define LOAD_KEY "System\\CurrentControlSet\\Services\\lswload"
#define PRIVILEGE_NOT_HELD	((NTSTATUS)0xc0000061)
#define NAME_NOT_FOUND		((NTSTATUS)0xc0000034)
#define ALREADY_LOADED		((NTSTATUS)0xc000010e)
#define DEVICE_NOT_READY	((NTSTATUS)0xc00000a3)

static int set_load_privilege(BOOL enable)
{
	TOKEN_PRIVILEGES privs = { 1 };
	HANDLE token;
	int ret;

	OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token);
	LookupPrivilegeValueA(NULL, "SeLoadDriverPrivilege", &privs.Privileges[0].Luid);
	privs.Privileges[0].Attributes = enable ? SE_PRIVILEGE_ENABLED : 0;
	ret = AdjustTokenPrivileges(token, FALSE, &privs, 0, NULL, NULL) && !GetLastError();
	CloseHandle(token);
	return ret;
}

static int have_device(void)
{
	HANDLE handle = CreateFileA("\\\\.\\LswTest", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);

	if (handle == INVALID_HANDLE_VALUE)
		return 0;
	CloseHandle(handle);
	return 1;
}

/* programs that bring a driver often have no service for it, only a key */
static void test_load(void)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), other;
	char path[MAX_PATH + 4];
	SERVICE_STATUS state;
	UNICODE_STRING name;
	NTSTATUS status;
	DWORD value;
	HKEY key;

	RegDeleteTreeA(HKEY_LOCAL_MACHINE, LOAD_KEY);
	RtlInitUnicodeString(&name, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\lswload");

	CHECK(set_load_privilege(FALSE));
	CHECK((status = NtLoadDriver(&name)) == PRIVILEGE_NOT_HELD, "%#lx", status);
	CHECK((status = NtUnloadDriver(&name)) == PRIVILEGE_NOT_HELD, "%#lx", status);
	CHECK(set_load_privilege(TRUE));
	CHECK((status = NtLoadDriver(&name)) == NAME_NOT_FOUND, "%#lx", status);
	CHECK((status = NtUnloadDriver(&name)) == NAME_NOT_FOUND, "%#lx", status);

	/* no such file */
	CHECK(!RegCreateKeyA(HKEY_LOCAL_MACHINE, LOAD_KEY, &key));
	sprintf(path, "\\??\\%s.none", driver_path);
	RegSetValueExA(key, "ImagePath", 0, REG_EXPAND_SZ, (BYTE *)path, strlen(path) + 1);
	value = 1;
	RegSetValueExA(key, "Type", 0, REG_DWORD, (BYTE *)&value, 4);
	value = 3;
	RegSetValueExA(key, "Start", 0, REG_DWORD, (BYTE *)&value, 4);
	CHECK((status = NtLoadDriver(&name)) == NAME_NOT_FOUND, "%#lx", status);

	/* one that doesn't want to */
	sprintf(path, "\\??\\%s", driver_path);
	RegSetValueExA(key, "ImagePath", 0, REG_EXPAND_SZ, (BYTE *)path, strlen(path) + 1);
	value = DEVICE_NOT_READY;
	RegSetValueExA(key, "Fail", 0, REG_DWORD, (BYTE *)&value, 4);
	CHECK((status = NtLoadDriver(&name)) == DEVICE_NOT_READY, "%#lx", status);
	CHECK(!have_device());
	RegDeleteValueA(key, "Fail");

	CHECK((status = NtUnloadDriver(&name)) == NAME_NOT_FOUND, "%#lx", status);
	CHECK((status = NtLoadDriver(&name)) == 0, "%#lx", status);
	CHECK(have_device());
	CHECK((status = NtLoadDriver(&name)) == ALREADY_LOADED, "%#lx", status);
	CHECK((status = NtUnloadDriver(&name)) == 0, "%#lx", status);
	CHECK(!have_device());
	CHECK((status = NtUnloadDriver(&name)) == NAME_NOT_FOUND, "%#lx", status);

	/* the driver doesn't need the key once it runs */
	CHECK((status = NtLoadDriver(&name)) == 0, "%#lx", status);
	RegCloseKey(key);
	CHECK(!RegDeleteTreeA(HKEY_LOCAL_MACHINE, LOAD_KEY));
	CHECK(have_device());
	CHECK((status = NtUnloadDriver(&name)) == NAME_NOT_FOUND, "%#lx", status);
	CHECK(have_device());

	/* and can still become a service */
	other = CreateServiceA(manager, "lswload", "lswload", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
			       SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, driver_path, NULL, NULL, NULL, NULL, NULL);
	CHECK(other != NULL);
	CHECK((status = NtUnloadDriver(&name)) == 0, "%#lx", status);
	CHECK(!have_device());
	CHECK(QueryServiceStatus(other, &state) && state.dwCurrentState == SERVICE_STOPPED);

	/* or be loaded like this though it is one */
	CHECK((status = NtLoadDriver(&name)) == 0, "%#lx", status);
	CHECK(have_device());
	CHECK(ControlService(other, SERVICE_CONTROL_STOP, &state));
	CHECK(!have_device());
	CHECK(DeleteService(other));
	CloseServiceHandle(other);
	other = OpenServiceA(manager, "lswload", SERVICE_QUERY_STATUS);
	CHECK(!other && GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST);
	CHECK(RegOpenKeyA(HKEY_LOCAL_MACHINE, LOAD_KEY, &key) == ERROR_FILE_NOT_FOUND);
	CloseServiceHandle(manager);
}

#define TWIN_KEY "System\\CurrentControlSet\\Services\\lswtwin"

static DWORD WINAPI load_twin(void *arg)
{
	union {
		WCHAR name[80];
		ULONG status;
	} buf = { L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\lswtwin" };

	return ioctl(IOCTL_LOAD, buf.name, sizeof(buf.name), &buf, sizeof(buf), NULL) ? buf.status : ~0u;
}

static DWORD service_state(SC_HANDLE handle)
{
	SERVICE_STATUS status = { 0 };

	QueryServiceStatus(handle, &status);
	return status.dwCurrentState;
}

/* a driver can load another one, which the service control manager has to know about */
static void test_loaded_by_driver(SC_HANDLE twin)
{
	SERVICE_STATUS status;
	DWORD code;
	HANDLE thread;
	int i;

	CHECK(service_state(twin) == SERVICE_STOPPED);
	for (i = 0; i < 2; i++) {
		CHECK((code = load_twin(NULL)) == 0, "%#lx", code);
		CHECK(service_state(twin) == SERVICE_RUNNING);
		CHECK(!StartServiceA(twin, 0, NULL) && GetLastError() == ERROR_SERVICE_ALREADY_RUNNING, "%lu", GetLastError());
		CHECK(service_state(twin) == SERVICE_RUNNING);
		CHECK(ControlService(twin, SERVICE_CONTROL_STOP, &status), "%lu", GetLastError());
		CHECK(service_state(twin) == SERVICE_STOPPED);
		CHECK(service_state(service) == SERVICE_RUNNING);
	}

	/* while somebody starts it */
	for (i = 0; i < 4; i++) {
		thread = CreateThread(NULL, 0, load_twin, NULL, 0, NULL);
		Sleep(i * 100);
		if (!StartServiceA(twin, 0, NULL))
			CHECK(GetLastError() == ERROR_SERVICE_ALREADY_RUNNING, "%d %lu", i, GetLastError());
		WaitForSingleObject(thread, INFINITE);
		CHECK(GetExitCodeThread(thread, &code) && (!code || code == ALREADY_LOADED), "%d %#lx", i, code);
		CloseHandle(thread);
		CHECK((code = service_state(twin)) == SERVICE_RUNNING, "%d %lu", i, code);
		CHECK(ControlService(twin, SERVICE_CONTROL_STOP, &status), "%d %lu", i, GetLastError());
		CHECK(service_state(twin) == SERVICE_STOPPED);
	}
}

static void test_load_twice(void)
{
	union {
		WCHAR name[80];
		struct load load;
	} buf = { L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\lswtwin" };
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), twin;
	struct load *l = &buf.load;
	char path[MAX_PATH];
	DWORD value = 1;
	int first;

	/* another file, or it would have the same variables */
	GetTempPathA(sizeof(path) - 12, path);
	strcat(path, "lswtwin.sys");
	CHECK(CopyFileA(driver_path, path, FALSE));
	twin = CreateServiceA(manager, "lswtwin", "lswtwin", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
			      SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, "LswTest", NULL, NULL, NULL, NULL);
	CHECK(twin != NULL);
	CHECK(!RegSetKeyValueA(HKEY_LOCAL_MACHINE, TWIN_KEY, "Twin", REG_DWORD, &value, sizeof(value)));

	CHECK(ioctl(IOCTL_LOAD_TWICE, buf.name, sizeof(buf.name), &buf, sizeof(buf), NULL));
	first = !l->first;	/* either of them can be */
	CHECK((first ? l->first : l->second) == 0 && (first ? l->second : l->first) == ALREADY_LOADED,
	      "%#lx %#lx", l->first, l->second);
	CHECK(l->ready == 2, "%lu", l->ready);
	CHECK(l->again == ALREADY_LOADED, "%#lx", l->again);
	CHECK(l->unload == 0, "%#lx", l->unload);
	test_loaded_by_driver(twin);

	CHECK(DeleteService(twin));
	CloseServiceHandle(twin);
	CloseServiceHandle(manager);
	CHECK(DeleteFileA(path));
}

static const char *dependencies(SC_HANDLE service)
{
	static struct { QUERY_SERVICE_CONFIGA config; char space[2000]; } buffer;
	DWORD n;

	return QueryServiceConfigA(service, &buffer.config, sizeof(buffer), &n) ? buffer.config.lpDependencies : "?";
}

/* services are started after the ones that they need */
static void test_dependencies(void)
{
	static const char names[] = "lswneeded\0LswNobody\0+LswGroup\0";
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), needed, service;
	SERVICE_STATUS state;
	const char *str;

	needed = CreateServiceA(manager, "lswneeded", "lswneeded", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, driver_path, NULL, NULL, NULL, NULL, NULL);
	CHECK(needed != NULL, "%lu", GetLastError());
	service = CreateServiceA(manager, "lswneeds", "lswneeds", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, "c:\\no\\such\\service.exe", NULL, NULL,
				 names, NULL, NULL);
	CHECK(service != NULL, "%lu", GetLastError());
	str = dependencies(service);
	CHECK(!memcmp(str, names, sizeof(names)), "%s", str);
	str = dependencies(needed);
	CHECK(!*str, "%s", str);
	/* a change of something else keeps them */
	CHECK(ChangeServiceConfigA(service, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, NULL, NULL, NULL,
				   NULL, NULL, NULL, "LSW needs others"));
	str = dependencies(service);
	CHECK(!memcmp(str, names, sizeof(names)), "%s", str);
	CHECK(ChangeServiceConfigA(service, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, NULL, NULL, NULL,
				   "lswneeded\0", NULL, NULL, NULL));
	str = dependencies(service);
	CHECK(!memcmp(str, "lswneeded\0", 11), "%s", str);

	CHECK(QueryServiceStatus(needed, &state) && state.dwCurrentState == SERVICE_STOPPED);
	CHECK(!have_device());
	SetLastError(0);
	CHECK(!StartServiceA(service, 0, NULL));
	CHECK(GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND, "%lu", GetLastError());
	CHECK(QueryServiceStatus(needed, &state) && state.dwCurrentState == SERVICE_RUNNING, "%lu", state.dwCurrentState);
	CHECK(have_device());
	CHECK(ControlService(needed, SERVICE_CONTROL_STOP, &state));
	CHECK(!have_device());

	CHECK(ChangeServiceConfigA(service, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, NULL, NULL, NULL,
				   "", NULL, NULL, NULL));
	str = dependencies(service);
	CHECK(!*str, "%s", str);
	CHECK(!StartServiceA(service, 0, NULL));
	CHECK(!have_device());
	CHECK(DeleteService(service));
	CHECK(DeleteService(needed));
	CloseServiceHandle(service);
	CloseServiceHandle(needed);
	CloseServiceHandle(manager);
}

static ULONG hardware(enum hardware_op op, ULONGLONG address, ULONG size, ULONGLONG *value)
{
	struct hardware hw = { .op = op, .size = size, .address = address, .value = value ? *value : 0 };
	DWORD n;

	CHECK(ioctl(IOCTL_HARDWARE, &hw, sizeof(hw), &hw, sizeof(hw), &n) && n == sizeof(hw));
	if (value)
		*value = hw.value;
	return hw.status;
}

static ULONGLONG hw_read(enum hardware_op op, ULONGLONG address, ULONG size)
{
	ULONGLONG value = 0;

	CHECK(!hardware(op, address, size, &value));
	return value;
}

static void hw_write(enum hardware_op op, ULONGLONG address, ULONG size, ULONGLONG value)
{
	CHECK(!hardware(op, address, size, &value));
}

/* What drivers get to see with each of the levels of the module parameter "hw".
 * This is for a virtual machine that has QEMU's "edu" device. */
static const char *hw_level;

static void test_hardware(void)
{
	int sensors = !strcmp(hw_level, "sensors"), full = !strcmp(hw_level, "full");
	ULONGLONG v, w, bar = 0;
	ULONG slot, edu = 0, status;
	int i;

	/* registers of the processor; without access to them they are 0 */
	v = hw_read(HW_MSR_READ, 0x198, 8);
	CHECK(sensors || full ? v != 0 : v == 0, "%#llx", v);
	/* where the kernel is entered: a function of our own */
	if (sizeof(void *) == 8)
		CHECK(hw_read(HW_MSR_READ, 0xc0000082, 8) >> 32);
	/* must not have an effect, or this was the last system call */
	hw_write(HW_MSR_WRITE, 0xc0000082, 8, 0x1234);

	/* the host bridge is made by Intel, and there is no slot 31, function 7 */
	status = hardware(HW_PCI_READ, 0, 2, &v);
	if (sensors || full) {
		CHECK(!status && v == 0x8086, "%#llx", v);
		CHECK(!hardware(HW_PCI_READ, 0, 4, &v) && (v & 0xffff) == 0x8086);
		v = 0;
		CHECK(hardware(HW_PCI_READ, 0xff << 16, 4, &v) == 0xc000000e && v == 0xffff, "%#llx", v);
		hw_write(HW_PORT_WRITE, 0xcf8, 4, 0x80000000);
		CHECK(hw_read(HW_PORT_READ, 0xcfc, 4) == hw_read(HW_PCI_READ, 0, 4));
	} else {
		CHECK(status == 0xc0000001);
	}

	/* the clock; without access there is nothing at any port */
	hw_write(HW_PORT_WRITE, 0x70, 1, 0);
	v = hw_read(HW_PORT_READ, 0x71, 1);
	CHECK(v >> 8 == 0xaaaaaa, "%#llx", v);
	v &= 0xff;
	if (!full) {
		CHECK(v == 0xff, "%#llx", v);
		CHECK(hw_read(HW_PORT_READ, 0x80, 2) == 0xaaaaffff);
		CHECK(hw_read(HW_PORT_READ, 0x80, 4) == 0xffffffff);
		CHECK(hw_read(HW_PORT_STRING, 0x71, 1) == 0xffffffff);
		CHECK(hw_read(HW_MAP_READ, 0xf0000, 4) == 0xffffffff);
		return;
	}
	CHECK(v < 0x60 && (v & 0xf) < 10, "%#llx", v);
	for (i = 0; i < 40 && (hw_read(HW_PORT_READ, 0x71, 1) & 0xff) == v; i++)
		Sleep(100);
	CHECK(i < 40);
	hw_write(HW_PORT_WRITE, 0x70, 1, 0x7e);
	v = hw_read(HW_PORT_READ, 0x71, 1);
	hw_write(HW_PORT_WRITE, 0x71, 1, 0x5a);
	CHECK(hw_read(HW_PORT_STRING, 0x71, 1) == 0x5a5a5a5a);
	hw_write(HW_PORT_WRITE, 0x71, 1, v & 0xff);

	/* a device with memory */
	for (slot = 0; slot < 32 && !edu; slot++) {
		v = 0;
		if (!hardware(HW_PCI_READ, slot << 16, 4, &v) && v == 0x11e81234)
			edu = slot;
	}
	CHECK(edu);
	bar = hw_read(HW_PCI_READ, edu << 16 | 0x10, 4) & ~0xfull;
	CHECK((hw_read(HW_MAP_READ, bar, 4) & 0xff) == 0xed);
	w = 0x12345678;
	CHECK(!hardware(HW_MAP_WRITE, bar + 4, 4, &w) && w == 0xedcba987, "%#llx", w);
	/* no DMA, and no RAM */
	v = hw_read(HW_PCI_READ, edu << 16 | 4, 2) | 4;
	CHECK(hardware(HW_PCI_WRITE, edu << 16 | 4, 2, &v));
	CHECK(hw_read(HW_MAP_READ, 0x1000000, 4) == 0xffffffff);
	hw_write(HW_PCI_WRITE, edu << 16 | 0x3c, 1, 0x42);
	CHECK(hw_read(HW_PCI_READ, edu << 16 | 0x3c, 1) == 0x42);
}

int main(int argc, char **argv)
{
	GetModuleFileNameA(NULL, self, sizeof(self));
	if (argc > 1 && !strcmp(argv[1], "--memory"))
		return child_memory();
	if (argc > 2 && !strcmp(argv[1], "--exit"))
		return atoi(argv[2]);
	if (argc > 1 && !strcmp(argv[1], "--service")) {
		static char name[] = "lswtest2";
		SERVICE_TABLE_ENTRYA table[] = { { name, service_main }, { NULL, NULL } };

		return !StartServiceCtrlDispatcherA(table);
	}
	if (argc > 1 && !strcmp(argv[1], "--sleep")) {
		Sleep(60000);
		return 0;
	}
	if (argc > 2 && !strcmp(argv[1], "--hardware")) {
		hw_level = argv[2];
		if (start_driver(NULL)) {
			RUN(test_hardware);
			RUN(test_unload);
		}
		return finish("hardware");
	}
	if (start_driver(argc > 1 ? argv[1] : NULL)) {
		RUN(test_self);
		RUN(test_detected_device);
		RUN(test_requests);
		RUN(test_read_write);
		RUN(test_waiting);
		RUN(test_permissions);
		RUN(test_device_security);
		RUN(test_other_process);
		RUN(test_notifications);
		RUN(test_protection);
		RUN(test_load_twice);
		RUN(test_module_list);
		RUN(test_unload);
		RUN(test_load);
		RUN(test_dependencies);
	}
	return finish("driver");
}
