// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Partition tables (IoReadPartitionTableEx() and the like) of a disk in memory
 */
#include <ntifs.h>
#include <ntddk.h>
#include <ntdddisk.h>
#include "testddi.h"

#define TAG 'ksid'
#define MB 0x100000ull
#define DISK_SIZE (16 * MB)

NTKERNELAPI VOID FASTCALL HalExamineMBR(DEVICE_OBJECT *device, ULONG sector_size, ULONG type, void **buffer);

/* only winioctl.h of mingw-w64 has this */
typedef struct _CREATE_DISK {
	PARTITION_STYLE PartitionStyle;
	union {
		struct {
			ULONG Signature;
		} Mbr;
		struct {
			GUID DiskId;
			ULONG MaxPartitionCount;
		} Gpt;
	};
} CREATE_DISK;

struct disk {
	struct test_device header;
	DEVICE_OBJECT *device;
	ULONG sector_size;
	UCHAR *data;
	NTSTATUS geometry_status, write_status;
	int later;		/* a worker thread completes the requests */
	LONG reads, writes, wrong;
};

struct later {
	PIO_WORKITEM item;
	IRP *irp;
	NTSTATUS status;
	ULONG_PTR information;
};

static void NTAPI complete_later(DEVICE_OBJECT *device, void *arg)
{
	struct later *later = arg;

	later->irp->IoStatus.Status = later->status;
	later->irp->IoStatus.Information = later->information;
	IoCompleteRequest(later->irp, IO_NO_INCREMENT);
	IoFreeWorkItem(later->item);
	ExFreePool(later);
}

static NTSTATUS finish_irp(struct disk *disk, IRP *irp, NTSTATUS status, ULONG_PTR information)
{
	struct later *later;

	if (disk->later) {
		later = ExAllocatePoolWithTag(NonPagedPool, sizeof(*later), TAG);
		later->item = IoAllocateWorkItem(disk->device);
		later->irp = irp;
		later->status = status;
		later->information = information;
		IoMarkIrpPending(irp);
		IoQueueWorkItem(later->item, complete_later, DelayedWorkQueue, later);
		return STATUS_PENDING;
	}
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = information;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static NTSTATUS disk_ioctl(struct disk *disk, IRP *irp, IO_STACK_LOCATION *stack)
{
	ULONG size = stack->Parameters.DeviceIoControl.OutputBufferLength;
	DISK_GEOMETRY *geometry = irp->AssociatedIrp.SystemBuffer;
	GET_LENGTH_INFORMATION *length = irp->AssociatedIrp.SystemBuffer;

	if (disk->geometry_status)
		return finish_irp(disk, irp, disk->geometry_status, 0);
	switch (stack->Parameters.DeviceIoControl.IoControlCode) {
	case IOCTL_DISK_GET_DRIVE_GEOMETRY:
		if (size < sizeof(*geometry))
			break;
		geometry->BytesPerSector = disk->sector_size;
		geometry->MediaType = FixedMedia;
		geometry->SectorsPerTrack = 63;
		geometry->TracksPerCylinder = 255;
		geometry->Cylinders.QuadPart = DISK_SIZE / disk->sector_size / 63 / 255;
		return finish_irp(disk, irp, STATUS_SUCCESS, sizeof(*geometry));
	case IOCTL_DISK_GET_LENGTH_INFO:
		if (size < sizeof(*length))
			break;
		length->Length.QuadPart = DISK_SIZE;
		return finish_irp(disk, irp, STATUS_SUCCESS, sizeof(*length));
	}
	return finish_irp(disk, irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static NTSTATUS disk_dispatch(DEVICE_OBJECT *device, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	struct disk *disk = device->DeviceExtension;
	LONGLONG offset = stack->Parameters.Read.ByteOffset.QuadPart;
	ULONG length = stack->Parameters.Read.Length;
	void *data;

	switch (stack->MajorFunction) {
	case IRP_MJ_DEVICE_CONTROL:
		return disk_ioctl(disk, irp, stack);
	case IRP_MJ_READ:
	case IRP_MJ_WRITE:
		/* a disk can't read or write anything but whole sectors */
		if ((offset | length) % disk->sector_size || !length || offset < 0 || offset + length > DISK_SIZE ||
		    KeGetCurrentIrql() != PASSIVE_LEVEL ||
		    !irp->MdlAddress || !(data = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority))) {
			disk->wrong++;
			return finish_irp(disk, irp, STATUS_INVALID_PARAMETER, 0);
		}
		if (stack->MajorFunction == IRP_MJ_READ) {
			disk->reads++;
			RtlCopyMemory(data, disk->data + offset, length);
		} else if (disk->write_status) {
			return finish_irp(disk, irp, disk->write_status, 0);
		} else {
			disk->writes++;
			RtlCopyMemory(disk->data + offset, data, length);
		}
		return finish_irp(disk, irp, STATUS_SUCCESS, length);
	}
	return finish_irp(disk, irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static struct disk *create_disk(ULONG sector_size, int later)
{
	DEVICE_OBJECT *device;
	struct disk *disk;
	NTSTATUS status;

	status = IoCreateDevice(test_driver, sizeof(*disk), NULL, FILE_DEVICE_DISK, 0, FALSE, &device);
	CHECK(!status, "status %lx", status);
	disk = device->DeviceExtension;
	disk->header.dispatch = disk_dispatch;
	disk->device = device;
	disk->sector_size = sector_size;
	disk->later = later;
	disk->data = ExAllocatePoolWithTag(NonPagedPool, DISK_SIZE, TAG);
	CHECK(disk->data != NULL);
	RtlZeroMemory(disk->data, DISK_SIZE);
	device->Flags |= DO_DIRECT_IO;
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	return disk;
}

static void delete_disk(struct disk *disk)
{
	CHECK(!disk->wrong, "%ld wrong requests", disk->wrong);
	CHECK(disk->reads != 0);
	ExFreePool(disk->data);
	IoDeleteDevice(disk->device);
}

static int is_empty(const struct disk *disk)
{
	ULONG i;

	for (i = 0; i < DISK_SIZE / sizeof(ULONG); i++)
		if (((ULONG *)disk->data)[i])
			return 0;
	return 1;
}

static ULONG get_ulong(const UCHAR *p)
{
	ULONG value;

	RtlCopyMemory(&value, p, sizeof(value));
	return value;
}

static ULONG crc32(const UCHAR *data, ULONG size)
{
	ULONG crc = ~0u, i;

	while (size--) {
		crc ^= *data++;
		for (i = 0; i < 8; i++)
			crc = crc >> 1 ^ (crc & 1 ? 0xedb88320 : 0);
	}
	return ~crc;
}

/* the entry of a partition table of the old kind */
static void check_entry(struct disk *disk, ULONGLONG sector, int index, UCHAR active, UCHAR type, ULONG start, ULONG size)
{
	const UCHAR *data = disk->data + sector * disk->sector_size, *entry = data + 446 + index * 16;

	CHECK(data[510] == 0x55 && data[511] == 0xaa, "sector %I64u", sector);
	CHECK(entry[0] == active && entry[4] == type, "%x %x", entry[0], entry[4]);
	CHECK(get_ulong(entry + 8) == start, "%lu not %lu", get_ulong(entry + 8), start);
	CHECK(get_ulong(entry + 12) == size, "%lu not %lu", get_ulong(entry + 12), size);
}

static void set_mbr(PARTITION_INFORMATION_EX *info, LONGLONG start, LONGLONG length, UCHAR type, BOOLEAN active)
{
	info->PartitionStyle = PARTITION_STYLE_MBR;
	info->StartingOffset.QuadPart = start;
	info->PartitionLength.QuadPart = length;
	info->Mbr.PartitionType = type;
	info->Mbr.BootIndicator = active;
	info->RewritePartition = TRUE;
}

static void check_mbr(const PARTITION_INFORMATION_EX *info, LONGLONG start, LONGLONG length, UCHAR type,
		      BOOLEAN active, ULONG number, BOOLEAN recognized)
{
	CHECK(info->PartitionStyle == PARTITION_STYLE_MBR);
	CHECK(info->StartingOffset.QuadPart == start, "start %I64x not %I64x", info->StartingOffset.QuadPart, start);
	CHECK(info->PartitionLength.QuadPart == length, "length %I64x not %I64x", info->PartitionLength.QuadPart, length);
	CHECK(info->PartitionNumber == number, "number %lu not %lu", info->PartitionNumber, number);
	CHECK(info->Mbr.PartitionType == type, "type %x not %x", info->Mbr.PartitionType, type);
	CHECK(info->Mbr.BootIndicator == active);
	CHECK(info->Mbr.RecognizedPartition == recognized);
}

static DRIVE_LAYOUT_INFORMATION_EX *alloc_layout(ULONG style, ULONG count)
{
	SIZE_T size = offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry[count]);
	DRIVE_LAYOUT_INFORMATION_EX *layout = ExAllocatePoolWithTag(PagedPool, size, TAG);

	RtlZeroMemory(layout, size);
	layout->PartitionStyle = style;
	layout->PartitionCount = count;
	return layout;
}

static void check_unreadable(struct disk *disk)
{
	DRIVE_LAYOUT_INFORMATION_EX *layout = (void *)1;
	DRIVE_LAYOUT_INFORMATION *old = (void *)1;
	DISK_SIGNATURE signature;
	NTSTATUS status;
	void *buffer = (void *)1;

	status = IoReadPartitionTableEx(disk->device, &layout);
	CHECK(!NT_SUCCESS(status) && !layout, "status %lx, %p", status, layout);
	status = IoReadPartitionTable(disk->device, disk->sector_size, FALSE, &old);
	CHECK(!NT_SUCCESS(status) && !old, "status %lx, %p", status, old);
	status = IoReadDiskSignature(disk->device, disk->sector_size, &signature);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	status = IoVerifyPartitionTable(disk->device, FALSE);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	HalExamineMBR(disk->device, disk->sector_size, PARTITION_IFS, &buffer);
	CHECK(!buffer);
}

static void check_raw(ULONG sector_size, int later)
{
	struct disk *disk = create_disk(sector_size, later);
	DRIVE_LAYOUT_INFORMATION_EX *layout = alloc_layout(PARTITION_STYLE_MBR, 4);
	SET_PARTITION_INFORMATION_EX set = { PARTITION_STYLE_MBR };
	DISK_SIGNATURE signature;
	NTSTATUS status;

	check_unreadable(disk);
	status = IoReadDiskSignature(disk->device, sector_size, &signature);
	CHECK(status == STATUS_DISK_CORRUPT_ERROR, "status %lx", status);
	status = IoVerifyPartitionTable(disk->device, TRUE);
	CHECK(status == STATUS_DISK_CORRUPT_ERROR, "status %lx", status);

	/* there is no table that could be changed */
	set_mbr(&layout->PartitionEntry[0], MB, MB, PARTITION_IFS, FALSE);
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(status == STATUS_UNSUCCESSFUL, "status %lx", status);
	layout->PartitionStyle = PARTITION_STYLE_GPT;
	layout->PartitionCount = 0;
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(status == STATUS_UNSUCCESSFUL, "status %lx", status);
	set.Mbr.PartitionType = PARTITION_IFS;
	status = IoSetPartitionInformationEx(disk->device, 1, &set);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	status = IoSetPartitionInformation(disk->device, sector_size, 1, PARTITION_IFS);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	CHECK(!disk->writes && is_empty(disk));

	/* what the driver says is passed on */
	disk->geometry_status = STATUS_NO_MEDIA_IN_DEVICE;
	check_unreadable(disk);
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(status == STATUS_NO_MEDIA_IN_DEVICE, "status %lx", status);
	status = IoCreateDisk(disk->device, NULL);
	CHECK(status == STATUS_NO_MEDIA_IN_DEVICE, "status %lx", status);
	disk->geometry_status = 0;
	disk->sector_size = 100;
	check_unreadable(disk);
	disk->sector_size = sector_size;

	/* a file system without a table; the numbers are those of a real one */
	RtlCopyMemory(disk->data, "\xeb\x52\x90NTFS    ", 11);
	disk->data[11] = (UCHAR)sector_size;
	disk->data[12] = (UCHAR)(sector_size >> 8);
	disk->data[13] = 8;
	disk->data[510] = 0x55;
	disk->data[511] = 0xaa;
	ExFreePool(layout);
	status = IoReadPartitionTableEx(disk->device, &layout);
	CHECK(!status, "status %lx", status);
	CHECK(layout->PartitionStyle == PARTITION_STYLE_MBR && layout->PartitionCount == 1);
	check_mbr(&layout->PartitionEntry[0], 0, DISK_SIZE, PARTITION_IFS, FALSE, 1, TRUE);
	ExFreePool(layout);
	delete_disk(disk);
}

static void test_disk_raw(void)
{
	check_raw(512, 0);
	check_raw(4096, 0);
	check_raw(512, 1);
}

static void check_old_table(struct disk *disk)
{
	DRIVE_LAYOUT_INFORMATION *old;
	PARTITION_INFORMATION *info;
	NTSTATUS status;

	status = IoReadPartitionTable(disk->device, disk->sector_size, FALSE, &old);
	CHECK(!status, "status %lx", status);
	CHECK(old->PartitionCount == 12 && old->Signature == 0x12345678, "%lu, %lx", old->PartitionCount, old->Signature);
	info = &old->PartitionEntry[1];
	CHECK(info->StartingOffset.QuadPart == 4 * MB && info->PartitionLength.QuadPart == 4 * MB);
	CHECK(info->PartitionType == PARTITION_XINT13_EXTENDED && !info->PartitionNumber && !info->RecognizedPartition);
	info = &old->PartitionEntry[4];
	CHECK(info->StartingOffset.QuadPart == 5 * MB && info->PartitionLength.QuadPart == MB);
	CHECK(info->PartitionType == PARTITION_IFS && info->PartitionNumber == 3 && info->RecognizedPartition);

	/* nothing changes */
	status = IoWritePartitionTable(disk->device, disk->sector_size, 63, 255, old);
	CHECK(!status, "status %lx", status);
	ExFreePool(old);

	status = IoReadPartitionTable(disk->device, disk->sector_size, TRUE, &old);
	CHECK(!status, "status %lx", status);
	CHECK(old->PartitionCount == 3, "%lu", old->PartitionCount);
	CHECK(old->PartitionEntry[0].PartitionNumber == 1 && old->PartitionEntry[0].StartingOffset.QuadPart == MB);
	CHECK(old->PartitionEntry[0].BootIndicator == TRUE);
	CHECK(old->PartitionEntry[1].PartitionNumber == 3 && old->PartitionEntry[1].StartingOffset.QuadPart == 5 * MB);
	CHECK(old->PartitionEntry[2].PartitionNumber == 4 && old->PartitionEntry[2].StartingOffset.QuadPart == 7 * MB);
	ExFreePool(old);
}

static void check_mbr_disk(ULONG sector_size, int later)
{
	struct disk *disk = create_disk(sector_size, later);
	CREATE_DISK create = { PARTITION_STYLE_MBR };
	SET_PARTITION_INFORMATION_EX set = { PARTITION_STYLE_MBR };
	DRIVE_LAYOUT_INFORMATION_EX *layout, *copy;
	ULONG mb = (ULONG)(MB / sector_size), sum, i;
	DISK_SIGNATURE signature;
	NTSTATUS status;
	UCHAR *buffer;

	create.Mbr.Signature = 0x12345678;
	RtlFillMemory(disk->data, 440, 0x90);	/* a boot loader stays where it is */
	status = IoCreateDisk(disk->device, &create);
	CHECK(!status, "status %lx", status);
	CHECK(get_ulong(disk->data + 440) == 0x12345678 && disk->data[0] == 0x90 && disk->data[439] == 0x90);
	for (i = 0; i < 4; i++)
		check_entry(disk, 0, i, 0, 0, 0, 0);
	status = IoReadPartitionTableEx(disk->device, &layout);
	CHECK(!status, "status %lx", status);
	CHECK(layout->PartitionStyle == PARTITION_STYLE_MBR && layout->PartitionCount == 4, "%lu", layout->PartitionCount);
	CHECK(layout->Mbr.Signature == 0x12345678, "%lx", layout->Mbr.Signature);
	for (i = 0; i < 4; i++)
		check_mbr(&layout->PartitionEntry[i], 0, 0, 0, FALSE, 0, FALSE);
	ExFreePool(layout);

	/* two partitions, and an extended one with two more */
	layout = alloc_layout(PARTITION_STYLE_MBR, 12);
	layout->Mbr.Signature = 0x12345678;
	set_mbr(&layout->PartitionEntry[0], MB, 3 * MB, PARTITION_IFS, TRUE);
	set_mbr(&layout->PartitionEntry[1], 4 * MB, 4 * MB, PARTITION_XINT13_EXTENDED, FALSE);
	set_mbr(&layout->PartitionEntry[2], 8 * MB, 8 * MB, 0x83, FALSE);
	set_mbr(&layout->PartitionEntry[4], 5 * MB, MB, PARTITION_IFS, FALSE);
	set_mbr(&layout->PartitionEntry[5], 6 * MB, 2 * MB, PARTITION_EXTENDED, FALSE);
	set_mbr(&layout->PartitionEntry[8], 7 * MB, MB, PARTITION_FAT32, FALSE);
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(!status, "status %lx", status);
	check_entry(disk, 0, 0, 0x80, PARTITION_IFS, mb, 3 * mb);
	check_entry(disk, 0, 1, 0, PARTITION_XINT13_EXTENDED, 4 * mb, 4 * mb);
	check_entry(disk, 0, 2, 0, 0x83, 8 * mb, 8 * mb);
	check_entry(disk, 0, 3, 0, 0, 0, 0);
	/* the first number of a logical one belongs to its own table, the one of the next table to the extended partition */
	check_entry(disk, 4 * mb, 0, 0, PARTITION_IFS, mb, mb);
	check_entry(disk, 4 * mb, 1, 0, PARTITION_EXTENDED, 2 * mb, 2 * mb);
	check_entry(disk, 6 * mb, 0, 0, PARTITION_FAT32, mb, mb);
	check_entry(disk, 6 * mb, 1, 0, 0, 0, 0);
	CHECK(disk->data[439] == 0x90);

	status = IoReadPartitionTableEx(disk->device, &copy);
	CHECK(!status, "status %lx", status);
	CHECK(copy->PartitionCount == 12, "%lu", copy->PartitionCount);
	check_mbr(&copy->PartitionEntry[0], MB, 3 * MB, PARTITION_IFS, TRUE, 1, TRUE);
	check_mbr(&copy->PartitionEntry[1], 4 * MB, 4 * MB, PARTITION_XINT13_EXTENDED, FALSE, 0, FALSE);
	check_mbr(&copy->PartitionEntry[2], 8 * MB, 8 * MB, 0x83, FALSE, 2, FALSE);
	check_mbr(&copy->PartitionEntry[4], 5 * MB, MB, PARTITION_IFS, FALSE, 3, TRUE);
	check_mbr(&copy->PartitionEntry[5], 6 * MB, 2 * MB, PARTITION_EXTENDED, FALSE, 0, FALSE);
	check_mbr(&copy->PartitionEntry[8], 7 * MB, MB, PARTITION_FAT32, FALSE, 4, TRUE);
	ExFreePool(copy);
	check_old_table(disk);
	status = IoVerifyPartitionTable(disk->device, FALSE);
	CHECK(!status, "status %lx", status);

	/* only the type of one of them */
	set.Mbr.PartitionType = 0x84;
	status = IoSetPartitionInformationEx(disk->device, 4, &set);
	CHECK(!status, "status %lx", status);
	check_entry(disk, 6 * mb, 0, 0, 0x84, mb, mb);
	status = IoSetPartitionInformation(disk->device, sector_size, 2, PARTITION_IFS);
	CHECK(!status, "status %lx", status);
	check_entry(disk, 0, 2, 0, PARTITION_IFS, 8 * mb, 8 * mb);
	check_entry(disk, 4 * mb, 0, 0, PARTITION_IFS, mb, mb);
	disk->writes = 0;
	status = IoSetPartitionInformationEx(disk->device, 5, &set);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	status = IoSetPartitionInformationEx(disk->device, 0, &set);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	set.PartitionStyle = PARTITION_STYLE_GPT;
	status = IoSetPartitionInformationEx(disk->device, 1, &set);
	CHECK(!NT_SUCCESS(status), "status %lx", status);

	/* impossible tables */
	layout->PartitionEntry[2].PartitionLength.QuadPart = 9 * MB;
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	layout->PartitionEntry[2].PartitionLength.QuadPart = 8 * MB - 1;
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	layout->PartitionEntry[2].PartitionLength.QuadPart = 8 * MB;
	layout->PartitionStyle = PARTITION_STYLE_GPT;
	layout->PartitionCount = 0;
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(status == STATUS_UNSUCCESSFUL, "status %lx", status);
	layout->PartitionStyle = PARTITION_STYLE_RAW;
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	CHECK(!disk->writes, "%ld", disk->writes);

	status = IoReadDiskSignature(disk->device, sector_size, &signature);
	CHECK(!status, "status %lx", status);
	CHECK(signature.PartitionStyle == PARTITION_STYLE_MBR && signature.Mbr.Signature == 0x12345678);
	for (i = 0, sum = signature.Mbr.CheckSum; i < 512; i += 4)
		sum += get_ulong(disk->data + i);
	CHECK(!sum, "%lx", sum);

	HalExamineMBR(disk->device, sector_size, PARTITION_IFS, (void **)&buffer);
	CHECK(buffer != NULL);
	if (buffer) {
		CHECK(RtlCompareMemory(buffer, disk->data, 512) == 512);
		ExFreePool(buffer);
	}
	HalExamineMBR(disk->device, sector_size, 0x54, (void **)&buffer);
	CHECK(!buffer);

	/* the chain is broken: what is left can still be read */
	disk->data[6 * MB + 510] = 0;
	status = IoVerifyPartitionTable(disk->device, FALSE);
	CHECK(status == STATUS_DISK_CORRUPT_ERROR, "status %lx", status);
	status = IoVerifyPartitionTable(disk->device, TRUE);
	CHECK(status == STATUS_DISK_CORRUPT_ERROR, "status %lx", status);
	status = IoReadPartitionTableEx(disk->device, &copy);
	CHECK(!status, "status %lx", status);
	CHECK(copy->PartitionCount == 8, "%lu", copy->PartitionCount);
	ExFreePool(copy);
	disk->data[6 * MB + 510] = 0x55;
	/* and one that never ends */
	RtlCopyMemory(disk->data + 6 * MB + 446 + 16, disk->data + 4 * MB + 446 + 16, 16);
	status = IoVerifyPartitionTable(disk->device, FALSE);
	CHECK(status == STATUS_DISK_CORRUPT_ERROR, "status %lx", status);
	status = IoReadPartitionTableEx(disk->device, &copy);
	CHECK(!status, "status %lx", status);
	ExFreePool(copy);

	disk->write_status = STATUS_MEDIA_WRITE_PROTECTED;
	layout->PartitionStyle = PARTITION_STYLE_MBR;
	layout->PartitionCount = 12;
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(status == STATUS_MEDIA_WRITE_PROTECTED, "status %lx", status);
	status = IoCreateDisk(disk->device, NULL);
	CHECK(status == STATUS_MEDIA_WRITE_PROTECTED, "status %lx", status);
	disk->write_status = 0;

	/* a new extended partition doesn't show what has been there before */
	layout->PartitionCount = 4;
	layout->PartitionEntry[1].StartingOffset.QuadPart = 6 * MB;
	layout->PartitionEntry[1].PartitionLength.QuadPart = 2 * MB;
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(!status, "status %lx", status);
	check_entry(disk, 6 * mb, 0, 0, 0, 0, 0);
	ExFreePool(layout);

	status = IoCreateDisk(disk->device, NULL);
	CHECK(!status, "status %lx", status);
	check_unreadable(disk);
	delete_disk(disk);
}

static void test_disk_mbr(void)
{
	check_mbr_disk(512, 0);
	check_mbr_disk(4096, 0);
	check_mbr_disk(512, 1);
}

static const GUID disk_id = { 0x11111111, 0x2222, 0x3333, { 0x44, 0x44, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55 } };
static const GUID data_type = { 0xebd0a0a2, 0xb9e5, 0x4433, { 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 } };
static const GUID linux_type = { 0x0fc63daf, 0x8483, 0x4772, { 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 } };

static void check_gpt_header(struct disk *disk, int second)
{
	ULONG last = (ULONG)(DISK_SIZE / disk->sector_size - 1), lba = second ? last : 1, crc;
	ULONG count = 128 * 128 / disk->sector_size;
	UCHAR *data = disk->data + (ULONGLONG)lba * disk->sector_size, header[92];

	RtlCopyMemory(header, data, sizeof(header));
	CHECK(RtlCompareMemory(header, "EFI PART", 8) == 8);
	CHECK(get_ulong(header + 8) == 0x10000 && get_ulong(header + 12) == 92);
	crc = get_ulong(header + 16);
	RtlZeroMemory(header + 16, 4);
	CHECK(crc32(header, 92) == crc);
	CHECK(get_ulong(header + 24) == lba && get_ulong(header + 32) == (second ? 1 : last));
	CHECK(get_ulong(header + 40) == 2 + count, "%lu", get_ulong(header + 40));
	CHECK(get_ulong(header + 48) == last - 1 - count, "%lu", get_ulong(header + 48));
	CHECK(RtlCompareMemory(header + 56, &disk_id, sizeof(GUID)) == sizeof(GUID));
	CHECK(get_ulong(header + 72) == (second ? last - count : 2), "%lu", get_ulong(header + 72));
	CHECK(get_ulong(header + 80) == 128 && get_ulong(header + 84) == 128);
	CHECK(crc32(disk->data + (ULONGLONG)get_ulong(header + 72) * disk->sector_size, 128 * 128) == get_ulong(header + 88));
}

static void check_gpt_partitions(struct disk *disk)
{
	DRIVE_LAYOUT_INFORMATION_EX *layout;
	PARTITION_INFORMATION_EX *info;
	NTSTATUS status;

	status = IoReadPartitionTableEx(disk->device, &layout);
	CHECK(!status, "status %lx", status);
	if (status)
		return;
	CHECK(layout->PartitionStyle == PARTITION_STYLE_GPT && layout->PartitionCount == 2, "%lu", layout->PartitionCount);
	CHECK(RtlCompareMemory(&layout->Gpt.DiskId, &disk_id, sizeof(GUID)) == sizeof(GUID));
	CHECK(layout->Gpt.StartingUsableOffset.QuadPart == 2 * disk->sector_size + 128 * 128);
	CHECK(layout->Gpt.UsableLength.QuadPart == DISK_SIZE - 3 * disk->sector_size - 2 * 128 * 128);
	CHECK(layout->Gpt.MaxPartitionCount == 128);
	info = &layout->PartitionEntry[0];
	CHECK(info->PartitionStyle == PARTITION_STYLE_GPT && info->PartitionNumber == 1);
	CHECK(info->StartingOffset.QuadPart == MB && info->PartitionLength.QuadPart == 2 * MB);
	CHECK(RtlCompareMemory(&info->Gpt.PartitionType, &data_type, sizeof(GUID)) == sizeof(GUID));
	CHECK(RtlCompareMemory(&info->Gpt.PartitionId, &disk_id, sizeof(GUID)) == sizeof(GUID));
	CHECK(info->Gpt.Attributes == 0x8000000000000001ull);
	CHECK(!wcscmp(info->Gpt.Name, L"first one"));
	info = &layout->PartitionEntry[1];
	CHECK(info->PartitionNumber == 2);
	CHECK(info->StartingOffset.QuadPart == 8 * MB && info->PartitionLength.QuadPart == 4 * MB);
	CHECK(RtlCompareMemory(&info->Gpt.PartitionType, &linux_type, sizeof(GUID)) == sizeof(GUID));
	CHECK(!wcscmp(info->Gpt.Name, L"a name as long as is possible: 1234"), "%ls", info->Gpt.Name);
	ExFreePool(layout);
}

static void check_gpt_disk(ULONG sector_size, int later)
{
	struct disk *disk = create_disk(sector_size, later);
	ULONGLONG last = DISK_SIZE - sector_size;
	CREATE_DISK create = { PARTITION_STYLE_GPT };
	SET_PARTITION_INFORMATION_EX set = { PARTITION_STYLE_GPT };
	DRIVE_LAYOUT_INFORMATION_EX *layout;
	DRIVE_LAYOUT_INFORMATION *old;
	PARTITION_INFORMATION_EX *info;
	DISK_SIGNATURE signature;
	NTSTATUS status;
	int i;

	create.Gpt.DiskId = disk_id;
	create.Gpt.MaxPartitionCount = 128;
	status = IoCreateDisk(disk->device, &create);
	CHECK(!status, "status %lx", status);
	check_entry(disk, 0, 0, 0, 0xee, 1, (ULONG)(DISK_SIZE / sector_size - 1));
	check_gpt_header(disk, 0);
	check_gpt_header(disk, 1);
	status = IoReadPartitionTableEx(disk->device, &layout);
	CHECK(!status, "status %lx", status);
	CHECK(layout->PartitionStyle == PARTITION_STYLE_GPT && !layout->PartitionCount);
	ExFreePool(layout);

	layout = alloc_layout(PARTITION_STYLE_GPT, 2);
	layout->Gpt.DiskId = disk_id;
	info = &layout->PartitionEntry[0];
	info[0].PartitionStyle = info[1].PartitionStyle = PARTITION_STYLE_GPT;
	info[0].StartingOffset.QuadPart = MB;
	info[0].PartitionLength.QuadPart = 2 * MB;
	info[0].Gpt.PartitionType = data_type;
	info[0].Gpt.PartitionId = disk_id;
	info[0].Gpt.Attributes = 0x8000000000000001ull;
	wcscpy(info[0].Gpt.Name, L"first one");
	info[1].StartingOffset.QuadPart = 8 * MB;
	info[1].PartitionLength.QuadPart = 4 * MB;
	info[1].Gpt.PartitionType = linux_type;
	info[1].Gpt.PartitionId = data_type;
	wcscpy(info[1].Gpt.Name, L"a name as long as is possible: 1234");
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(!status, "status %lx", status);
	check_gpt_header(disk, 0);
	check_gpt_header(disk, 1);
	check_gpt_partitions(disk);
	status = IoReadPartitionTable(disk->device, sector_size, FALSE, &old);
	CHECK(!NT_SUCCESS(status) && !old, "status %lx", status);

	/* there are two of them, and one is enough */
	for (i = 0; i < 4; i++) {
		static const ULONG offsets[] = { 56, 0, 88, 200 };
		UCHAR *bytes[] = { disk->data + sector_size, disk->data + 2 * sector_size, disk->data + last,
				   disk->data + last - 128 * 128 };
		UCHAR *byte = bytes[i] + offsets[i];

		status = IoVerifyPartitionTable(disk->device, FALSE);
		CHECK(!status, "%d: status %lx", i, status);
		*byte ^= 0x40;
		check_gpt_partitions(disk);
		disk->writes = 0;
		status = IoVerifyPartitionTable(disk->device, FALSE);
		CHECK(status == STATUS_DISK_CORRUPT_ERROR, "%d: status %lx", i, status);
		CHECK(!disk->writes);
		status = IoReadDiskSignature(disk->device, sector_size, &signature);
		CHECK(!status, "status %lx", status);
		CHECK(signature.PartitionStyle == PARTITION_STYLE_GPT);
		CHECK(RtlCompareMemory(&signature.Gpt.DiskId, &disk_id, sizeof(GUID)) == sizeof(GUID));
		status = IoVerifyPartitionTable(disk->device, TRUE);
		CHECK(!status, "%d: status %lx", i, status);
		check_gpt_header(disk, 0);
		check_gpt_header(disk, 1);
		check_gpt_partitions(disk);
	}

	set.Gpt = layout->PartitionEntry[1].Gpt;
	set.Gpt.PartitionType = data_type;
	wcscpy(set.Gpt.Name, L"other");
	status = IoSetPartitionInformationEx(disk->device, 2, &set);
	CHECK(!status, "status %lx", status);
	ExFreePool(layout);
	check_gpt_header(disk, 0);
	check_gpt_header(disk, 1);
	status = IoReadPartitionTableEx(disk->device, &layout);
	CHECK(!status, "status %lx", status);
	info = &layout->PartitionEntry[1];
	CHECK(info->StartingOffset.QuadPart == 8 * MB && info->PartitionLength.QuadPart == 4 * MB);
	CHECK(RtlCompareMemory(&info->Gpt.PartitionType, &data_type, sizeof(GUID)) == sizeof(GUID));
	CHECK(!wcscmp(info->Gpt.Name, L"other"));
	status = IoSetPartitionInformationEx(disk->device, 3, &set);
	CHECK(!NT_SUCCESS(status), "status %lx", status);

	/* not over the second table */
	disk->writes = 0;
	info->PartitionLength.QuadPart = 8 * MB;
	status = IoWritePartitionTableEx(disk->device, layout);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	CHECK(!disk->writes, "%ld", disk->writes);
	ExFreePool(layout);

	disk->data[sector_size + 20]++;
	disk->data[last + 20]++;
	status = IoVerifyPartitionTable(disk->device, TRUE);
	CHECK(status == STATUS_DISK_CORRUPT_ERROR, "status %lx", status);
	check_unreadable(disk);
	disk->data[sector_size + 20]--;
	disk->data[last + 20]--;

	/* nothing of it is left when the disk gets a table of the other kind */
	create.PartitionStyle = PARTITION_STYLE_MBR;
	create.Mbr.Signature = 5;
	status = IoCreateDisk(disk->device, &create);
	CHECK(!status, "status %lx", status);
	status = IoReadPartitionTableEx(disk->device, &layout);
	CHECK(!status, "status %lx", status);
	CHECK(layout->PartitionStyle == PARTITION_STYLE_MBR && layout->Mbr.Signature == 5);
	ExFreePool(layout);
	CHECK(!get_ulong(disk->data + sector_size) && !get_ulong(disk->data + last));
	delete_disk(disk);
}

static void test_disk_gpt(void)
{
	check_gpt_disk(512, 0);
	check_gpt_disk(4096, 0);
	check_gpt_disk(512, 1);
}

const struct test disk_tests[] = {
	{ "test_disk_raw", test_disk_raw },
	{ "test_disk_mbr", test_disk_mbr },
	{ "test_disk_gpt", test_disk_gpt },
	{ NULL }
};
