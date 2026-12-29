// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A kernel driver with a disk in memory, for disks.c: what the drivers of
 * programs that show image files as drives do.  It knows nothing about file
 * systems.  The value "Megabytes" of the service is the size.
 */
#include <ntifs.h>
#include <ntdddisk.h>
#include <mountdev.h>

#define TAG 'dswl'
#define SECTOR 512

/* which requests are going to fail: some of a kind, after others that work */
struct errors {
	ULONG reads;
	ULONG writes;
	LONG after;
	LONG count;
	ULONG delay;	/* of every write, in ms */
};

/* since they have been set the last time */
struct results {
	LONG failed;	/* requests */
	LONG overlaps;	/* writes of a thread that has not finished the last one yet */
};

struct disk {
	UCHAR *data;
	ULONGLONG size;
	BOOLEAN read_only;
	ULONG changes;
	struct errors errors;
	struct results results;
	PKTHREAD writer;
};

static DEVICE_OBJECT *device;
static UNICODE_STRING device_name = RTL_CONSTANT_STRING(L"\\Device\\LswDisk");

static NTSTATUS complete(IRP *irp, NTSTATUS status, ULONG_PTR information)
{
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = information;
	IoCompleteRequest(irp, status ? IO_NO_INCREMENT : IO_DISK_INCREMENT);
	return status;
}

static NTSTATUS NTAPI open_close(DEVICE_OBJECT *dev, IRP *irp)
{
	return complete(irp, STATUS_SUCCESS, FILE_OPENED);
}

static BOOLEAN has_error(struct disk *disk, UCHAR major)
{
	if (!(major == IRP_MJ_READ ? disk->errors.reads : disk->errors.writes))
		return FALSE;
	if (InterlockedDecrement(&disk->errors.after) >= 0)
		return FALSE;
	if (InterlockedDecrement(&disk->errors.count) < 0)
		return FALSE;
	InterlockedIncrement(&disk->results.failed);
	return TRUE;
}

static NTSTATUS NTAPI read_write(DEVICE_OBJECT *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	struct disk *disk = dev->DeviceExtension;
	ULONGLONG pos = stack->Parameters.Read.ByteOffset.QuadPart;
	ULONG size = stack->Parameters.Read.Length;
	LARGE_INTEGER time;
	void *buffer;

	if (!size)
		return complete(irp, STATUS_SUCCESS, 0);
	if ((pos | size) % SECTOR)
		return complete(irp, STATUS_INVALID_PARAMETER, 0);
	if (pos > disk->size || size > disk->size - pos)
		return complete(irp, STATUS_INVALID_PARAMETER, 0);
	if (stack->MajorFunction == IRP_MJ_WRITE && disk->read_only)
		return complete(irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
	if (stack->MajorFunction == IRP_MJ_WRITE && disk->errors.delay) {
		if (disk->writer == KeGetCurrentThread())
			InterlockedIncrement(&disk->results.overlaps);
		disk->writer = KeGetCurrentThread();
		time.QuadPart = disk->errors.delay * -10000LL;
		KeDelayExecutionThread(KernelMode, FALSE, &time);
		disk->writer = NULL;
	}
	if (has_error(disk, stack->MajorFunction))
		return complete(irp, STATUS_IO_DEVICE_ERROR, 0);
	buffer = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority);
	if (!buffer)
		return complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
	if (stack->MajorFunction == IRP_MJ_WRITE)
		RtlCopyMemory(disk->data + pos, buffer, size);
	else
		RtlCopyMemory(buffer, disk->data + pos, size);
	return complete(irp, STATUS_SUCCESS, size);
}

static NTSTATUS NTAPI flush(DEVICE_OBJECT *dev, IRP *irp)
{
	return complete(irp, STATUS_SUCCESS, 0);
}

#define IOCTL_SET_READ_ONLY CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SET_ERRORS    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)

static NTSTATUS NTAPI control(DEVICE_OBJECT *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG size = stack->Parameters.DeviceIoControl.OutputBufferLength;
	ULONG in_size = stack->Parameters.DeviceIoControl.InputBufferLength;
	struct disk *disk = dev->DeviceExtension;
	void *buffer = irp->AssociatedIrp.SystemBuffer;

	switch (stack->Parameters.DeviceIoControl.IoControlCode) {
	case IOCTL_DISK_GET_DRIVE_GEOMETRY: {
		DISK_GEOMETRY *geometry = buffer;

		if (size < sizeof(*geometry))
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		geometry->Cylinders.QuadPart = disk->size / (16 * 63 * SECTOR);
		geometry->MediaType = FixedMedia;
		geometry->TracksPerCylinder = 16;
		geometry->SectorsPerTrack = 63;
		geometry->BytesPerSector = SECTOR;
		return complete(irp, STATUS_SUCCESS, sizeof(*geometry));
	}
	case IOCTL_DISK_GET_LENGTH_INFO: {
		GET_LENGTH_INFORMATION *length = buffer;

		if (size < sizeof(*length))
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		length->Length.QuadPart = disk->size;
		return complete(irp, STATUS_SUCCESS, sizeof(*length));
	}
	case IOCTL_DISK_GET_PARTITION_INFO: {
		PARTITION_INFORMATION *info = buffer;

		if (size < sizeof(*info))
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		RtlZeroMemory(info, sizeof(*info));
		info->PartitionLength.QuadPart = disk->size;
		info->PartitionType = PARTITION_HUGE;
		info->RecognizedPartition = TRUE;
		return complete(irp, STATUS_SUCCESS, sizeof(*info));
	}
	case IOCTL_DISK_CHECK_VERIFY:
	case IOCTL_STORAGE_CHECK_VERIFY:
	case IOCTL_STORAGE_CHECK_VERIFY2:
		if (size >= sizeof(ULONG)) {
			*(ULONG *)buffer = disk->changes;
			return complete(irp, STATUS_SUCCESS, sizeof(ULONG));
		}
		return complete(irp, STATUS_SUCCESS, 0);
	case IOCTL_DISK_IS_WRITABLE:
		return complete(irp, disk->read_only ? STATUS_MEDIA_WRITE_PROTECTED : STATUS_SUCCESS, 0);
	case IOCTL_DISK_MEDIA_REMOVAL:
	case IOCTL_STORAGE_MEDIA_REMOVAL:
	case IOCTL_DISK_VERIFY:
	case IOCTL_DISK_SET_PARTITION_INFO:
		return complete(irp, STATUS_SUCCESS, 0);
	case IOCTL_MOUNTDEV_QUERY_DEVICE_NAME: {
		MOUNTDEV_NAME *name = buffer;
		ULONG needed = FIELD_OFFSET(MOUNTDEV_NAME, Name) + device_name.Length;

		if (size < sizeof(*name))
			return complete(irp, STATUS_INVALID_PARAMETER, 0);
		name->NameLength = device_name.Length;
		if (size < needed)
			return complete(irp, STATUS_BUFFER_OVERFLOW, sizeof(*name));
		RtlCopyMemory(name->Name, device_name.Buffer, device_name.Length);
		return complete(irp, STATUS_SUCCESS, needed);
	}
	case IOCTL_SET_READ_ONLY:
		if (in_size < sizeof(ULONG))
			return complete(irp, STATUS_INVALID_PARAMETER, 0);
		disk->read_only = *(ULONG *)buffer != 0;
		return complete(irp, STATUS_SUCCESS, 0);
	case IOCTL_SET_ERRORS:
		if (in_size < sizeof(struct errors) || size < sizeof(struct results))
			return complete(irp, STATUS_INVALID_PARAMETER, 0);
		disk->errors = *(struct errors *)buffer;
		*(struct results *)buffer = disk->results;
		disk->results.failed = disk->results.overlaps = 0;
		return complete(irp, STATUS_SUCCESS, sizeof(struct results));
	}
	return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	struct disk *disk = device->DeviceExtension;

	ExFreePoolWithTag(disk->data, TAG);
	IoDeleteDevice(device);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *registry)
{
	RTL_QUERY_REGISTRY_TABLE query[2] = { { 0 } };
	ULONG megabytes = 64;
	struct disk *disk;
	NTSTATUS status;

	query[0].Flags = RTL_QUERY_REGISTRY_DIRECT;
	query[0].Name = (WCHAR *)L"Megabytes";
	query[0].EntryContext = &megabytes;
	RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, registry->Buffer, query, NULL, NULL);

	status = IoCreateDevice(driver, sizeof(*disk), &device_name, FILE_DEVICE_DISK, 0, FALSE, &device);
	if (status)
		return status;
	disk = device->DeviceExtension;
	disk->size = (ULONGLONG)megabytes << 20;
	disk->data = ExAllocatePoolWithTag(NonPagedPool, disk->size, TAG);
	if (!disk->data) {
		IoDeleteDevice(device);
		return STATUS_NO_MEMORY;
	}
	RtlZeroMemory(disk->data, disk->size);
	driver->MajorFunction[IRP_MJ_CREATE] = open_close;
	driver->MajorFunction[IRP_MJ_CLOSE] = open_close;
	driver->MajorFunction[IRP_MJ_CLEANUP] = open_close;
	driver->MajorFunction[IRP_MJ_READ] = read_write;
	driver->MajorFunction[IRP_MJ_WRITE] = read_write;
	driver->MajorFunction[IRP_MJ_FLUSH_BUFFERS] = flush;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = control;
	driver->DriverUnload = unload;
	device->Flags |= DO_DIRECT_IO;
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	return STATUS_SUCCESS;
}
