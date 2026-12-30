// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver that calls functions of the kernel and looks at what they do.  The
 * checks are in the files ddi*.c.
 */
#include <ntifs.h>
#include <ntddk.h>
#include <stdarg.h>
#include "testddi.h"

#define TAG 'iddl'

int __cdecl _vsnprintf(char *str, size_t size, const char *format, va_list args);
int __cdecl _snprintf(char *str, size_t size, const char *format, ...);

static const struct test *const files[] = { nmr_tests, disk_tests, io_tests, rtl_tests, lib_tests };
static UNICODE_STRING device_name, link_name;
static struct result *result;	/* of the test that runs */
static KSPIN_LOCK lock;
LONG checks;
DRIVER_OBJECT *test_driver;

void report(const char *file, int line, const char *cond, const char *format, ...)
{
	char text[600];
	va_list args;
	KIRQL irql;
	int len;

	if ((len = _snprintf(text, sizeof(text), "%s:%d: %s: ", file, line, cond)) < 0)
		len = 0;
	va_start(args, format);
	if ((line = _vsnprintf(text + len, sizeof(text) - len, format, args)) < 0)
		line = 0;
	va_end(args);
	len += line;
	KeAcquireSpinLock(&lock, &irql);
	if (result) {
		result->failures++;
		if (len + 1 < (int)(sizeof(result->text) - result->length)) {
			RtlCopyMemory(result->text + result->length, text, len);
			result->text[result->length + len] = '\n';
			result->length += len + 1;
		}
	}
	KeReleaseSpinLock(&lock, irql);
}

struct thread {
	void (*func)(void *arg);
	void *arg, *object;
};

static void NTAPI thread_start(void *arg)
{
	struct thread *thread = arg;

	thread->func(thread->arg);
	PsTerminateSystemThread(STATUS_SUCCESS);
}

void *start_thread(void (*func)(void *arg), void *arg)
{
	struct thread *thread = ExAllocatePoolWithTag(NonPagedPool, sizeof(*thread), TAG);
	HANDLE handle;
	NTSTATUS status;

	thread->func = func;
	thread->arg = arg;
	status = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL, thread_start, thread);
	CHECK(!status, "status %lx", status);
	if (status)
		return NULL;
	status = ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, NULL, KernelMode, &thread->object, NULL);
	CHECK(!status, "status %lx", status);
	ZwClose(handle);
	return thread;
}

int wait_thread(void *arg, ULONG ms)
{
	struct thread *thread = arg;
	LARGE_INTEGER timeout;
	NTSTATUS status;

	if (!thread)
		return 0;
	timeout.QuadPart = ms * -10000ll;
	status = KeWaitForSingleObject(thread->object, Executive, KernelMode, FALSE, &timeout);
	if (status)
		return 0;
	ObDereferenceObject(thread->object);
	ExFreePool(thread);
	return 1;
}

void sleep_ms(ULONG ms)
{
	LARGE_INTEGER time;

	time.QuadPart = ms * -10000ll;
	KeDelayExecutionThread(KernelMode, FALSE, &time);
}

static const struct test *get_test(ULONG index)
{
	const struct test *test;
	ULONG i;

	for (i = 0; i < ARRAYSIZE(files); i++)
		for (test = files[i]; test->name; test++)
			if (!index--)
				return test;
	return NULL;
}

static NTSTATUS dispatch_ioctl(IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
	ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out = stack->Parameters.DeviceIoControl.OutputBufferLength;
	void *buffer = irp->AssociatedIrp.SystemBuffer;
	const struct test *test = NULL;
	NTSTATUS status = STATUS_SUCCESS;
	ULONG size = 0;

	if (in < sizeof(ULONG)) {
		status = STATUS_INVALID_PARAMETER;
	} else if (!(test = get_test(*(ULONG *)buffer))) {
		status = STATUS_NO_MORE_ENTRIES;
	} else if (code == IOCTL_TEST_NAME) {
		size = (ULONG)strlen(test->name) + 1;
		if (out >= size)
			RtlCopyMemory(buffer, test->name, size);
		else
			status = STATUS_BUFFER_TOO_SMALL;
	} else if (code == IOCTL_TEST_RUN && out >= sizeof(*result)) {
		/* the device is exclusive, and ddi.c runs one after the other */
		RtlZeroMemory(buffer, sizeof(*result));
		checks = 0;
		result = buffer;
		test->func();
		result->checks = checks;
		result = NULL;
		size = sizeof(*result);
	} else {
		status = STATUS_INVALID_DEVICE_REQUEST;
	}
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = status ? 0 : size;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static NTSTATUS NTAPI dispatch(DEVICE_OBJECT *device, IRP *irp)
{
	UCHAR major = IoGetCurrentIrpStackLocation(irp)->MajorFunction;
	NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

	if (device->DeviceExtension)
		return ((struct test_device *)device->DeviceExtension)->dispatch(device, irp);
	if (major == IRP_MJ_DEVICE_CONTROL)
		return dispatch_ioctl(irp);
	if (major == IRP_MJ_CREATE || major == IRP_MJ_CLOSE || major == IRP_MJ_CLEANUP)
		status = STATUS_SUCCESS;
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = 0;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	IoDeleteSymbolicLink(&link_name);
	while (driver->DeviceObject)
		IoDeleteDevice(driver->DeviceObject);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	DEVICE_OBJECT *device;
	NTSTATUS status;
	int i;

	KeInitializeSpinLock(&lock);
	RtlInitUnicodeString(&device_name, L"\\Device\\" TESTDDI_NAME);
	RtlInitUnicodeString(&link_name, L"\\DosDevices\\" TESTDDI_NAME);
	if ((status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, TRUE, &device)))
		return status;
	if ((status = IoCreateSymbolicLink(&link_name, &device_name))) {
		IoDeleteDevice(device);
		return status;
	}
	test_driver = driver;
	for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
		driver->MajorFunction[i] = dispatch;
	driver->DriverUnload = unload;
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	return STATUS_SUCCESS;
}
