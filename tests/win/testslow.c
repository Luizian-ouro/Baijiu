// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver that takes as long to start as its key says ("Delay", in
 * milliseconds) and answers what is there ("Status"), for services.c.
 * "DeviceDelay" is the time that it needs for a device.
 */
#include <ntifs.h>

static ULONG get_value(HANDLE key, const WCHAR *name)
{
	char buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
	KEY_VALUE_PARTIAL_INFORMATION *info = (void *)buffer;
	UNICODE_STRING str;
	ULONG size;

	RtlInitUnicodeString(&str, name);
	if (ZwQueryValueKey(key, &str, KeyValuePartialInformation, info, sizeof(buffer), &size) || info->Type != REG_DWORD)
		return 0;
	return *(ULONG *)info->Data;
}

static LARGE_INTEGER device_delay;

static NTSTATUS NTAPI add_device(DRIVER_OBJECT *driver, DEVICE_OBJECT *device)
{
	KeDelayExecutionThread(KernelMode, FALSE, &device_delay);
	return STATUS_NO_SUCH_DEVICE;
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	OBJECT_ATTRIBUTES attr;
	LARGE_INTEGER delay;
	NTSTATUS status;
	HANDLE key;

	InitializeObjectAttributes(&attr, path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	if ((status = ZwOpenKey(&key, KEY_READ, &attr)))
		return status;
	delay.QuadPart = get_value(key, L"Delay") * -10000LL;
	device_delay.QuadPart = get_value(key, L"DeviceDelay") * -10000LL;
	status = get_value(key, L"Status");
	ZwClose(key);
	if (delay.QuadPart)
		KeDelayExecutionThread(KernelMode, FALSE, &delay);
	if (device_delay.QuadPart)
		driver->DriverExtension->AddDevice = add_device;
	driver->DriverUnload = unload;
	return status;
}
