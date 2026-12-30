// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Functions of the kernel that drivers import.  testddi.sys calls them; this
 * program only starts it and prints what it has found.
 *
 * ddi32.exe [32|64]: which driver to use
 */
#include "wintest.h"
#include <winioctl.h>
#include <winsvc.h>
#include "testddi.h"

static SC_HANDLE service;

static HANDLE start_driver(int bits)
{
	char path[MAX_PATH];
	SERVICE_STATUS status;
	SC_HANDLE manager;
	int i;

	GetModuleFileNameA(NULL, path, sizeof(path));
	sprintf(strrchr(path, '\\') + 1, "testddi%d.sys", bits);
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	CHECK(manager != NULL);
	/* left over from a run that crashed */
	if ((service = OpenServiceA(manager, TESTDDI_NAME, SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, TESTDDI_NAME, TESTDDI_NAME, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	CloseServiceHandle(manager);
	if (!service)
		return INVALID_HANDLE_VALUE;
	if (!StartServiceA(service, 0, NULL)) {
		/* on a slow machine the other drivers of the process may take longer than the service manager waits */
		CHECK(GetLastError() == ERROR_SERVICE_REQUEST_TIMEOUT);
		for (i = 0; i < 1200 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_RUNNING; i++)
			Sleep(100);
		CHECK(status.dwCurrentState == SERVICE_RUNNING, "state %lu", status.dwCurrentState);
	}
	return CreateFileA("\\\\.\\" TESTDDI_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
}

static void stop_driver(void)
{
	SERVICE_STATUS status;
	int i;

	CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status));
	for (i = 0; i < 100 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED, "state %lu", status.dwCurrentState);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
}

int main(int argc, char **argv)
{
	static struct result result;
	char name[100];
	HANDLE device;
	DWORD size;
	ULONG i;

	device = start_driver(argc > 1 ? atoi(argv[1]) : (int)sizeof(void *) * 8);
	CHECK(device != INVALID_HANDLE_VALUE);
	for (i = 0; device != INVALID_HANDLE_VALUE; i++) {
		if (!DeviceIoControl(device, IOCTL_TEST_NAME, &i, sizeof(i), name, sizeof(name), &size, NULL)) {
			CHECK(i && GetLastError() == ERROR_NO_MORE_ITEMS);
			break;
		}
		if (!test_wanted(name))
			continue;
		if (!DeviceIoControl(device, IOCTL_TEST_RUN, &i, sizeof(i), &result, sizeof(result), &size, NULL)) {
			CHECK(0, "%s doesn't end", name);
			break;
		}
		checks += result.checks;
		failures += result.failures;
		printf("%.*s%-4s %s\n", (int)result.length, result.text, result.failures ? "FAIL" : "ok", name);
		fflush(stdout);
	}
	CloseHandle(device);
	if (service)
		stop_driver();
	return finish("ddi");
}
