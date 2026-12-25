// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Install and start a driver that uses Microsoft's driver framework (KMDF),
 * testwdf.sys, and check from outside what it does.
 *
 *	wdf.exe [driver]
 */
#include "wintest.h"
#include <winioctl.h>
#include <winsvc.h>
#include "testwdf.h"

static HANDLE dev = INVALID_HANDLE_VALUE;
static SC_HANDLE service;

static HANDLE open_device(const char *name, DWORD flags)
{
	return CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
			   OPEN_EXISTING, flags, NULL);
}

static int start_driver(const char *arg)
{
	char path[MAX_PATH], full[MAX_PATH];
	SC_HANDLE manager;
	SERVICE_STATUS status;

	if (arg) {
		strcpy(path, arg);
	} else {
		GetModuleFileNameA(NULL, path, sizeof(path));
		sprintf(strrchr(path, '\\') + 1, "testwdf%d.sys", (int)sizeof(void *) * 8);
	}
	GetFullPathNameA(path, sizeof(full), full, NULL);
	CHECK((manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS)) != NULL);
	if (!manager)
		return 0;
	/* left over from a run that crashed */
	if ((service = OpenServiceA(manager, "lswwdf", SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, "lswwdf", "lswwdf", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, full, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	if (!service)
		return 0;
	CHECK(StartServiceA(service, 0, NULL), "%s", full);
	dev = open_device("\\\\.\\LswWdf", 0);
	CHECK(dev != INVALID_HANDLE_VALUE);
	return dev != INVALID_HANDLE_VALUE;
}

static void test_self(void)
{
	static struct report report;
	DWORD n = 0;

	CHECK(DeviceIoControl(dev, IOCTL_SELF_TEST, NULL, 0, &report, sizeof(report), &n, NULL));
	CHECK(n == sizeof(report) && report.checks > 100, "%lu checks", report.checks);
	checks += report.checks;
	failures += report.failures;
	if (report.failures)
		printf("in the driver:\n%s", report.text);
}

static void test_buffers(void)
{
	unsigned char in[100], out[100];
	DWORD n = 0;
	int i, ok;

	for (i = 0; i < 100; i++)
		in[i] = i;
	memset(out, 0, sizeof(out));
	CHECK(DeviceIoControl(dev, IOCTL_WDF_ECHO, in, 50, out, 100, &n, NULL));
	CHECK(n == 50 && out[0] == 255 && out[49] == 206 && !out[50]);
	SetLastError(0);
	CHECK(!DeviceIoControl(dev, IOCTL_WDF_ECHO, in, 50, out, 20, &n, NULL));
	CHECK(GetLastError() == ERROR_INSUFFICIENT_BUFFER);
	CHECK(!DeviceIoControl(dev, TESTDRV_CTL(99, METHOD_BUFFERED), in, 50, out, 20, &n, NULL));
	CHECK(GetLastError() == ERROR_INVALID_FUNCTION);

	CHECK(DeviceIoControl(dev, IOCTL_WDF_DIRECT, NULL, 0, in, sizeof(in), &n, NULL));
	for (i = 0, ok = 1; i < 100; i++)
		ok &= in[i] == i + 1;
	CHECK(ok && n == 100);

	CHECK(DeviceIoControl(dev, IOCTL_WDF_NEITHER, in, 100, out, 100, &n, NULL));
	for (i = 0, ok = 1; i < 100; i++)
		ok &= out[i] == i + 2;
	CHECK(ok && n == 100);
	CHECK(!DeviceIoControl(dev, IOCTL_WDF_NEITHER, (void *)0x10000 - 16, 100, out, 100, &n, NULL));
	CHECK(GetLastError() == ERROR_NOACCESS, "%lu", GetLastError());
}

static void test_storage(void)
{
	char text[] = "to be or not to be", back[64];
	OVERLAPPED ov = { .Offset = 4090 };
	DWORD n = 0;

	CHECK(WriteFile(dev, text, sizeof(text), &n, &(OVERLAPPED){ .Offset = 100 }));
	CHECK(n == sizeof(text));
	memset(back, 0, sizeof(back));
	CHECK(ReadFile(dev, back, sizeof(back), &n, &(OVERLAPPED){ .Offset = 103 }));
	CHECK(n == sizeof(back) && !strcmp(back, text + 3));
	CHECK(WriteFile(dev, text, sizeof(text), &n, &ov));
	CHECK(n == 6);
	ov.Offset = 4096;
	CHECK(!ReadFile(dev, back, sizeof(back), &n, &ov));
	CHECK(GetLastError() == ERROR_HANDLE_EOF);
}

static void test_files(void)
{
	struct file_info info, info2;
	HANDLE file;
	DWORD n, count = 0;

	memset(&info, 0, sizeof(info));
	file = open_device("\\\\.\\LswWdf\\folder\\file", 0);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(DeviceIoControl(file, IOCTL_WDF_FILE, NULL, 0, &info, sizeof(info), &n, NULL));
	CHECK(info.ioctls == 1, "%lu", info.ioctls);
	CHECK(!wcscmp(info.name, L"\\folder\\file"), "%ls", info.name);
	CHECK(DeviceIoControl(file, IOCTL_WDF_FILE, NULL, 0, &info, sizeof(info), &n, NULL));
	CHECK(info.ioctls == 2);
	CloseHandle(file);
	/* the end of a file object may take a moment */
	do {
		Sleep(count);
		CHECK(DeviceIoControl(dev, IOCTL_WDF_FILE, NULL, 0, &info2, sizeof(info2), &n, NULL));
	} while (info2.closed == info.closed && ++count < 50);
	CHECK(info2.cleaned == info.cleaned + 1 && info2.closed == info.closed + 1, "%lu %lu, %lu %lu",
	      info.cleaned, info2.cleaned, info.closed, info2.closed);
	CHECK(info2.created == info.created);

	file = open_device("\\\\.\\LswWdf\\no", 0);
	CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND, "%lu", GetLastError());
	CHECK(DeviceIoControl(dev, IOCTL_WDF_FILE, NULL, 0, &info2, sizeof(info2), &n, NULL));
	CHECK(info2.created == info.created + 1);
}

static void test_pending(void)
{
	OVERLAPPED ov[4] = { 0 };
	HANDLE file = open_device("\\\\.\\LswWdf", FILE_FLAG_OVERLAPPED);
	DWORD n, start, ms = 100;
	ULONG left = 99;
	int i;

	CHECK(file != INVALID_HANDLE_VALUE);
	for (i = 0; i < 4; i++)
		ov[i].hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);

	/* a timer completes it */
	start = GetTickCount();
	CHECK(!DeviceIoControl(file, IOCTL_WDF_LATER, &ms, sizeof(ms), NULL, 0, NULL, &ov[0]));
	CHECK(GetLastError() == ERROR_IO_PENDING);
	CHECK(GetOverlappedResult(file, &ov[0], &n, TRUE));
	CHECK(GetTickCount() - start >= 90, "%lu ms", GetTickCount() - start);

	/* requests wait in a queue without a callback, first come, first served */
	for (i = 0; i < 4; i++) {
		CHECK(!DeviceIoControl(file, IOCTL_WDF_PARK, NULL, 0, NULL, 0, NULL, &ov[i]));
		CHECK(GetLastError() == ERROR_IO_PENDING);
	}
	CHECK(DeviceIoControl(dev, IOCTL_WDF_RELEASE, NULL, 0, &left, sizeof(left), &n, NULL));
	CHECK(left == 3, "%lu", left);
	CHECK(GetOverlappedResult(file, &ov[0], &n, TRUE));
	CHECK(!GetOverlappedResult(file, &ov[1], &n, FALSE) && GetLastError() == ERROR_IO_INCOMPLETE);

	/* one of them is canceled in the queue */
	CHECK(CancelIoEx(file, &ov[1]));
	CHECK(!GetOverlappedResult(file, &ov[1], &n, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED);
	CHECK(DeviceIoControl(dev, IOCTL_WDF_RELEASE, NULL, 0, &left, sizeof(left), &n, NULL));
	CHECK(left == 1, "%lu", left);
	CHECK(GetOverlappedResult(file, &ov[2], &n, TRUE));
	CHECK(!DeviceIoControl(dev, IOCTL_WDF_RELEASE, NULL, 0, NULL, 0, &n, NULL));
	CHECK(GetLastError() == ERROR_INSUFFICIENT_BUFFER);

	/* one that the driver has, and wants to know about it */
	CHECK(!DeviceIoControl(file, IOCTL_WDF_CANCELABLE, NULL, 0, NULL, 0, NULL, &ov[0]));
	CHECK(GetLastError() == ERROR_IO_PENDING);
	CHECK(CancelIoEx(file, &ov[0]));
	CHECK(!GetOverlappedResult(file, &ov[0], &n, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED);

	/* the rest goes with the handle */
	CloseHandle(file);
	CHECK(WaitForSingleObject(ov[3].hEvent, 5000) == WAIT_OBJECT_0);
	for (i = 0; i < 4; i++)
		CloseHandle(ov[i].hEvent);
}

static LONG others;

static DWORD WINAPI sequence_thread(void *arg)
{
	HANDLE file = open_device("\\\\.\\LswWdf", 0);
	struct sequence s;
	ULONG in, out, i, bad = 0;
	DWORD n;

	for (i = 0; i < 20; i++) {
		if (!DeviceIoControl(file, IOCTL_WDF_SEQUENTIAL, NULL, 0, &s, sizeof(s), &n, NULL))
			bad++;
		else if (s.others)
			InterlockedIncrement(&others);
		in = i * 77;
		if (!DeviceIoControl(file, IOCTL_WDF_ECHO, &in, 4, &out, 4, &n, NULL) || out != ~in)
			bad++;
	}
	CloseHandle(file);
	return bad;
}

static void test_threads(void)
{
	HANDLE threads[8];
	struct sequence s = { 0 };
	DWORD n, bad;
	int i;

	for (i = 0; i < 8; i++)
		threads[i] = CreateThread(NULL, 0, sequence_thread, NULL, 0, NULL);
	for (i = 0; i < 8; i++) {
		CHECK(WaitForSingleObject(threads[i], 60000) == WAIT_OBJECT_0);
		GetExitCodeThread(threads[i], &bad);
		CHECK(!bad, "%lu", bad);
		CloseHandle(threads[i]);
	}
	CHECK(!others, "%ld requests at the same time", others);
	CHECK(DeviceIoControl(dev, IOCTL_WDF_SEQUENTIAL, NULL, 0, &s, sizeof(s), &n, NULL));
	CHECK(s.number == 161, "%lu", s.number);
}

int main(int argc, char **argv)
{
	SERVICE_STATUS status;
	int i;

	if (start_driver(argv[1])) {
		RUN(test_self);
		RUN(test_buffers);
		RUN(test_storage);
		RUN(test_files);
		RUN(test_pending);
		RUN(test_threads);
		CloseHandle(dev);
	}
	if (service) {
		/* the driver can be unloaded, and loaded again */
		for (i = 0; i < 2; i++) {
			CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status), "%lu", GetLastError());
			dev = open_device("\\\\.\\LswWdf", 0);
			CHECK(dev == INVALID_HANDLE_VALUE);
			if (i)
				break;
			CHECK(StartServiceA(service, 0, NULL), "%lu", GetLastError());
			dev = open_device("\\\\.\\LswWdf", 0);
			CHECK(dev != INVALID_HANDLE_VALUE);
			CloseHandle(dev);
		}
		DeleteService(service);
		CloseServiceHandle(service);
	}
	return finish("wdf");
}
