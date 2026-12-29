// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * What disk tools ask \\.\PhysicalDrive0 and the volumes: the answers have to
 * fit together, and nothing may change a disk.
 *
 * usage: diskinfo.exe [--show] [--wait] [--ids]
 *
 * --show prints what the disks look like, and --wait does all of it again after
 * a key, with a disk that may have been removed.  --ids prints only what programs
 * recognize disks by, which must be the same the next time.  Every request that would change
 * something has a wrong size, or a handle without the right to do it, so that
 * this can run on a real Windows, too.
 */
#include "wintest.h"
#include <stddef.h>
#include <winioctl.h>
#include <setupapi.h>
#include <cfgmgr32.h>

#define SHARE (FILE_SHARE_READ | FILE_SHARE_WRITE)
/* mingw doesn't have that */
#define GET_DISK_ATTRIBUTES_CODE 0x700f0
#define ATTRIBUTE_READ_ONLY 2

static const GUID basic_data = { 0xebd0a0a2, 0xb9e5, 0x4433, { 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 } };
static const GUID disk_interface = { 0x53f56307, 0xb6bf, 0x11d0, { 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b } };
static const GUID disk_class = { 0x4d36e967, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };
static BOOL show;
static DWORD returned;

static HANDLE open_name(DWORD access, const char *format, ...)
{
	char name[64] = "\\\\.\\";
	va_list args;

	va_start(args, format);
	vsnprintf(name + 4, sizeof(name) - 4, format, args);
	va_end(args);
	return CreateFileA(name, access, SHARE, NULL, OPEN_EXISTING, 0, NULL);
}

static BOOL ask(HANDLE handle, DWORD code, void *data, DWORD size)
{
	returned = 0;
	SetLastError(0);
	return DeviceIoControl(handle, code, NULL, 0, data, size, &returned, NULL);
}

static BOOL query(HANDLE handle, STORAGE_PROPERTY_ID id, void *data, DWORD size)
{
	STORAGE_PROPERTY_QUERY query = { id, PropertyStandardQuery };

	returned = 0;
	SetLastError(0);
	return DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), data, size, &returned, NULL);
}

static NTSTATUS open_native(const WCHAR *name, HANDLE *handle)
{
	OBJECT_ATTRIBUTES attr;
	IO_STATUS_BLOCK io;
	UNICODE_STRING str;

	RtlInitUnicodeString(&str, name);
	InitializeObjectAttributes(&attr, &str, OBJ_CASE_INSENSITIVE, NULL, NULL);
	return NtOpenFile(handle, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attr, &io, SHARE, FILE_SYNCHRONOUS_IO_NONALERT);
}

static DRIVE_LAYOUT_INFORMATION_EX *get_layout(HANDLE disk)
{
	DWORD size = offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry[256]);
	DRIVE_LAYOUT_INFORMATION_EX *layout = calloc(1, size);

	CHECK(ask(disk, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, layout, size));
	CHECK(returned >= offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry[layout->PartitionCount]), "%lu", returned);
	return layout;
}

static PARTITION_INFORMATION_EX *find_partition(DRIVE_LAYOUT_INFORMATION_EX *layout, DWORD number)
{
	DWORD i;

	for (i = 0; i < layout->PartitionCount; i++)
		if (layout->PartitionEntry[i].PartitionNumber == number)
			return &layout->PartitionEntry[i];
	return NULL;
}

/* the partitions after the first four are inside of an extended one */
static BOOL is_in_extended(DRIVE_LAYOUT_INFORMATION_EX *layout, const PARTITION_INFORMATION_EX *part)
{
	DWORD i;

	for (i = 0; i < layout->PartitionCount; i++) {
		PARTITION_INFORMATION_EX *extended = &layout->PartitionEntry[i];

		if ((extended->Mbr.PartitionType == PARTITION_EXTENDED ||
		     extended->Mbr.PartitionType == PARTITION_XINT13_EXTENDED) &&
		    part->StartingOffset.QuadPart > extended->StartingOffset.QuadPart &&
		    part->StartingOffset.QuadPart + part->PartitionLength.QuadPart <=
		    extended->StartingOffset.QuadPart + extended->PartitionLength.QuadPart)
			return TRUE;
	}
	return FALSE;
}

static void check_layout(HANDLE disk, DWORD number, ULONGLONG size)
{
	DRIVE_LAYOUT_INFORMATION_EX *layout = get_layout(disk), small;
	PARTITION_INFORMATION_EX info;
	DWORD i, j;

	if (layout->PartitionCount > 1) {
		CHECK(!ask(disk, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, &small, sizeof(small)));
		CHECK(GetLastError() == ERROR_INSUFFICIENT_BUFFER);
	}
	if (show && layout->PartitionStyle == PARTITION_STYLE_GPT)
		printf("  GPT %08lx, %lu partitions\n", layout->Gpt.DiskId.Data1, layout->PartitionCount);
	else if (show)
		printf("  MBR %08lx, %lu partitions\n", layout->Mbr.Signature, layout->PartitionCount);
	if (layout->PartitionStyle == PARTITION_STYLE_MBR)
		CHECK(layout->PartitionCount % 4 == 0, "%lu", layout->PartitionCount);

	for (i = 0; i < layout->PartitionCount; i++) {
		PARTITION_INFORMATION_EX *part = &layout->PartitionEntry[i];

		CHECK(part->PartitionStyle == layout->PartitionStyle);
		if (!part->PartitionLength.QuadPart)
			continue;
		if (show && part->PartitionStyle == PARTITION_STYLE_GPT)
			printf("  %2lu: %12llu + %12llu %08lx %08lx %#llx %ls\n", part->PartitionNumber, part->StartingOffset.QuadPart,
			       part->PartitionLength.QuadPart, part->Gpt.PartitionType.Data1, part->Gpt.PartitionId.Data1,
			       (ULONGLONG)part->Gpt.Attributes, part->Gpt.Name);
		else if (show)
			printf("  %2lu: %12llu + %12llu %02x%s%s\n", part->PartitionNumber, part->StartingOffset.QuadPart,
			       part->PartitionLength.QuadPart, part->Mbr.PartitionType, part->Mbr.BootIndicator ? " boot" : "",
			       part->Mbr.RecognizedPartition ? " recognized" : "");
		if (part->PartitionStyle == PARTITION_STYLE_MBR && part->PartitionNumber > 4)
			CHECK(is_in_extended(layout, part), "%lu", part->PartitionNumber);
		CHECK(part->StartingOffset.QuadPart + part->PartitionLength.QuadPart <= size, "%lu", part->PartitionNumber);
		for (j = 0; j < i; j++)
			CHECK(!part->PartitionNumber || part->PartitionNumber != layout->PartitionEntry[j].PartitionNumber,
			      "%lu", part->PartitionNumber);
	}
	CHECK(ask(disk, IOCTL_DISK_GET_PARTITION_INFO_EX, &info, sizeof(info)));
	CHECK(info.PartitionStyle == layout->PartitionStyle, "%d", info.PartitionStyle);
	CHECK(!info.PartitionNumber && !info.StartingOffset.QuadPart, "%lu", info.PartitionNumber);
	CHECK(info.PartitionLength.QuadPart == size, "%llu", info.PartitionLength.QuadPart);
	free(layout);
}

static void check_properties(HANDLE disk)
{
	char buffer[1024];
	STORAGE_DEVICE_DESCRIPTOR *desc = (STORAGE_DEVICE_DESCRIPTOR *)buffer;
	STORAGE_DESCRIPTOR_HEADER header;
	STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR align;
	STORAGE_ADAPTER_DESCRIPTOR adapter;
	DEVICE_SEEK_PENALTY_DESCRIPTOR seek;
	DEVICE_TRIM_DESCRIPTOR trim;
	STORAGE_PROPERTY_QUERY exists = { StorageDeviceProperty, PropertyExistsQuery };
	DWORD size;

	CHECK(query(disk, StorageDeviceProperty, &header, sizeof(header)));
	CHECK(returned == sizeof(header) && header.Version == sizeof(*desc) && header.Size >= sizeof(*desc), "%lu", header.Size);
	size = header.Size;
	memset(buffer, 0xcc, sizeof(buffer));
	CHECK(query(disk, StorageDeviceProperty, desc, sizeof(buffer)));
	CHECK(returned == size && desc->Size == size, "%lu %lu", returned, desc->Size);
	CHECK(!desc->DeviceType, "%u", desc->DeviceType);
	CHECK(desc->VendorIdOffset < size && desc->ProductIdOffset < size && desc->ProductRevisionOffset < size &&
	      desc->SerialNumberOffset < size);
	CHECK(desc->BusType > BusTypeUnknown && desc->BusType < BusTypeMax, "%d", desc->BusType);
	CHECK(desc->ProductIdOffset != 0);
	if (show)
		printf("  bus %d%s '%s' '%s' '%s' '%s'\n", desc->BusType, desc->RemovableMedia ? " removable" : "",
		       desc->VendorIdOffset ? buffer + desc->VendorIdOffset : "", buffer + desc->ProductIdOffset,
		       desc->ProductRevisionOffset ? buffer + desc->ProductRevisionOffset : "",
		       desc->SerialNumberOffset ? buffer + desc->SerialNumberOffset : "");
	CHECK(DeviceIoControl(disk, IOCTL_STORAGE_QUERY_PROPERTY, &exists, sizeof(exists), NULL, 0, &returned, NULL));

	CHECK(query(disk, StorageAdapterProperty, &adapter, sizeof(adapter)));
	CHECK(adapter.BusType == desc->BusType && adapter.MaximumTransferLength, "%u", adapter.BusType);
	CHECK(query(disk, StorageAccessAlignmentProperty, &align, sizeof(align)));
	CHECK(align.BytesPerLogicalSector >= 512 && align.BytesPerPhysicalSector >= align.BytesPerLogicalSector, "%lu %lu",
	      align.BytesPerLogicalSector, align.BytesPerPhysicalSector);
	CHECK(query(disk, StorageDeviceSeekPenaltyProperty, &seek, sizeof(seek)));
	CHECK(query(disk, StorageDeviceTrimProperty, &trim, sizeof(trim)));
	if (show)
		printf("  sectors %lu/%lu%s%s\n", align.BytesPerLogicalSector, align.BytesPerPhysicalSector,
		       seek.IncursSeekPenalty ? " seek penalty" : "", trim.TrimEnabled ? " trim" : "");
}

/* Without rights, or with a size that no disk accepts. */
static void check_protection(HANDLE disk, DWORD number)
{
	static const DWORD codes[] = {
		IOCTL_DISK_SET_DRIVE_LAYOUT_EX, IOCTL_DISK_SET_DRIVE_LAYOUT, IOCTL_DISK_SET_PARTITION_INFO,
		IOCTL_DISK_SET_PARTITION_INFO_EX, IOCTL_DISK_CREATE_DISK, IOCTL_DISK_DELETE_DRIVE_LAYOUT, IOCTL_DISK_GROW_PARTITION,
		IOCTL_DISK_FORMAT_TRACKS, IOCTL_DISK_FORMAT_TRACKS_EX, IOCTL_DISK_REASSIGN_BLOCKS, IOCTL_DISK_UPDATE_DRIVE_SIZE,
		0x7c0f4 /* IOCTL_DISK_SET_DISK_ATTRIBUTES */, 0x2d9404 /* IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES */,
		0x4d004 /* IOCTL_SCSI_PASS_THROUGH */, 0x4d014 /* IOCTL_SCSI_PASS_THROUGH_DIRECT */,
		0x4d02c /* IOCTL_ATA_PASS_THROUGH */, 0x4d030 /* IOCTL_ATA_PASS_THROUGH_DIRECT */, 0x7c084 /* SMART_SEND_DRIVE_COMMAND */,
	};
	struct {
		DWORD version, reserved;
		ULONGLONG flags;
	} attributes;
	HANDLE handle;
	char buffer[512];
	DWORD i, done;

	for (i = 0; i < ARRAYSIZE(codes); i++)
		CHECK(!DeviceIoControl(disk, codes[i], NULL, 0, NULL, 0, &done, NULL), "%#lx", codes[i]);
	handle = open_name(GENERIC_READ | GENERIC_WRITE, "PhysicalDrive%lu", number);
	if (handle != INVALID_HANDLE_VALUE) {
		CHECK(!WriteFile(handle, buffer, 1, &done, NULL));
		CloseHandle(handle);
	}
	CHECK(ask(disk, GET_DISK_ATTRIBUTES_CODE, &attributes, sizeof(attributes)));
	if (GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version")) {
		CHECK(attributes.flags == ATTRIBUTE_READ_ONLY, "%#llx", attributes.flags);
		CHECK(!ask(disk, IOCTL_DISK_IS_WRITABLE, NULL, 0) && GetLastError() == ERROR_WRITE_PROTECT);
	}
}

static void check_names(DWORD number)
{
	STORAGE_DEVICE_NUMBER devnum;
	WCHAR name[64], target[64];
	HANDLE handle;
	NTSTATUS status;

	swprintf(name, ARRAYSIZE(name), L"PhysicalDrive%lu", number);
	CHECK(QueryDosDeviceW(name, target, ARRAYSIZE(target)));
	swprintf(name, ARRAYSIZE(name), L"\\Device\\Harddisk%lu\\DR", number);
	CHECK(!wcsncmp(target, name, wcslen(name)), "%ls", target);
	CHECK(!(status = open_native(target, &handle)), "%#lx", status);
	CHECK(ask(handle, IOCTL_STORAGE_GET_DEVICE_NUMBER, &devnum, sizeof(devnum)) && devnum.DeviceNumber == number);
	CloseHandle(handle);
	swprintf(name, ARRAYSIZE(name), L"\\Device\\Harddisk%lu\\Partition0", number);
	CHECK(!(status = open_native(name, &handle)), "%#lx", status);
	CHECK(ask(handle, IOCTL_STORAGE_GET_DEVICE_NUMBER, &devnum, sizeof(devnum)) && devnum.DeviceNumber == number);
	CloseHandle(handle);
}

static void test_disks(void)
{
	DWORD number, count = 0;

	for (number = 0; number < 64; number++) {
		HANDLE disk = open_name(0, "PhysicalDrive%lu", number);
		DISK_GEOMETRY geometry;
		union {
			DISK_GEOMETRY_EX info;
			char buffer[256];
		} geometry_ex;
		GET_LENGTH_INFORMATION length;
		STORAGE_DEVICE_NUMBER devnum;
		STORAGE_HOTPLUG_INFO hotplug;
		GET_MEDIA_TYPES types;
		DISK_PARTITION_INFO *partitions;
		VOLUME_DISK_EXTENTS extents;
		ULONGLONG size;

		if (disk == INVALID_HANDLE_VALUE)
			continue;
		count++;
		CHECK(ask(disk, IOCTL_STORAGE_GET_DEVICE_NUMBER, &devnum, sizeof(devnum)));
		CHECK(devnum.DeviceType == FILE_DEVICE_DISK && devnum.DeviceNumber == number && !devnum.PartitionNumber, "%lu %lu",
		      devnum.DeviceNumber, devnum.PartitionNumber);

		CHECK(!ask(disk, IOCTL_DISK_GET_DRIVE_GEOMETRY, &geometry, sizeof(geometry) - 1));
		CHECK(GetLastError() == ERROR_INSUFFICIENT_BUFFER);
		CHECK(ask(disk, IOCTL_DISK_GET_DRIVE_GEOMETRY, &geometry, sizeof(geometry)) && returned == sizeof(geometry));
		CHECK(ask(disk, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, &geometry_ex, sizeof(DISK_GEOMETRY_EX)));
		CHECK(returned == sizeof(DISK_GEOMETRY_EX), "%lu", returned);
		CHECK(ask(disk, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, &geometry_ex, sizeof(geometry_ex)));
		CHECK(!memcmp(&geometry_ex, &geometry, sizeof(geometry)));
		size = geometry_ex.info.DiskSize.QuadPart;
		CHECK(geometry.Cylinders.QuadPart * geometry.TracksPerCylinder * geometry.SectorsPerTrack * geometry.BytesPerSector <= size);
		partitions = (DISK_PARTITION_INFO *)geometry_ex.info.Data;
		CHECK(partitions->SizeOfPartitionInfo == sizeof(*partitions), "%lu", partitions->SizeOfPartitionInfo);
		if (show)
			printf("PhysicalDrive%lu: %llu bytes\n", number, size);

		/* that needs the right to read */
		if (ask(disk, IOCTL_DISK_GET_LENGTH_INFO, &length, sizeof(length)))
			CHECK(length.Length.QuadPart == size, "%llu %llu", length.Length.QuadPart, size);
		else
			CHECK(GetLastError() == ERROR_ACCESS_DENIED);
		CHECK(ask(disk, IOCTL_STORAGE_GET_HOTPLUG_INFO, &hotplug, sizeof(hotplug)) && hotplug.Size == sizeof(hotplug));
		CHECK(ask(disk, IOCTL_STORAGE_GET_MEDIA_TYPES_EX, &types, sizeof(types)) && types.DeviceType == FILE_DEVICE_DISK);
		CHECK(ask(disk, IOCTL_STORAGE_CHECK_VERIFY2, NULL, 0));
		CHECK(!ask(disk, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, &extents, sizeof(extents)));
		check_properties(disk);
		check_layout(disk, number, size);
		check_names(number);
		check_protection(disk, number);
		CloseHandle(disk);
	}
	CHECK(count > 0);
}

/* the volumes are partitions of the disks */
static void test_volumes(void)
{
	DWORD drives = GetLogicalDrives(), i, volumes = 0;

	for (i = 0; i < 26; i++) {
		char root[] = { 'A' + i, ':', '\\', 0 };
		DRIVE_LAYOUT_INFORMATION_EX *layout;
		PARTITION_INFORMATION_EX info, *part;
		GET_LENGTH_INFORMATION length;
		STORAGE_DEVICE_NUMBER devnum;
		VOLUME_DISK_EXTENTS extents;
		HANDLE volume, disk;

		if (!(drives >> i & 1) || (GetDriveTypeA(root) != DRIVE_FIXED && GetDriveTypeA(root) != DRIVE_REMOVABLE) || i < 2)
			continue;
		volume = open_name(0, "%c:", root[0]);
		CHECK(volume != INVALID_HANDLE_VALUE, "%s", root);
		if (volume == INVALID_HANDLE_VALUE)
			continue;
		if (!ask(volume, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, &extents, sizeof(extents))) {
			/* a disk of another driver, or a volume on several disks */
			CloseHandle(volume);
			continue;
		}
		volumes++;
		CHECK(extents.NumberOfDiskExtents == 1);
		CHECK(ask(volume, IOCTL_STORAGE_GET_DEVICE_NUMBER, &devnum, sizeof(devnum)));
		CHECK(devnum.DeviceNumber == extents.Extents[0].DiskNumber && devnum.PartitionNumber, "%s %lu %lu", root,
		      devnum.DeviceNumber, extents.Extents[0].DiskNumber);
		CHECK(ask(volume, IOCTL_DISK_GET_PARTITION_INFO_EX, &info, sizeof(info)));
		CHECK(info.PartitionNumber == devnum.PartitionNumber &&
		      info.StartingOffset.QuadPart == extents.Extents[0].StartingOffset.QuadPart &&
		      info.PartitionLength.QuadPart == extents.Extents[0].ExtentLength.QuadPart, "%s", root);
		if (ask(volume, IOCTL_DISK_GET_LENGTH_INFO, &length, sizeof(length)))
			CHECK(length.Length.QuadPart == info.PartitionLength.QuadPart);
		CHECK(ask(volume, IOCTL_DISK_IS_WRITABLE, NULL, 0));
		check_properties(volume);
		CloseHandle(volume);
		if (show)
			printf("%s is on PhysicalDrive%lu, partition %lu\n", root, devnum.DeviceNumber, devnum.PartitionNumber);

		disk = open_name(0, "PhysicalDrive%lu", devnum.DeviceNumber);
		CHECK(disk != INVALID_HANDLE_VALUE);
		layout = get_layout(disk);
		part = find_partition(layout, devnum.PartitionNumber);
		CHECK(part && !memcmp(part, &info, sizeof(info)), "%s", root);
		if (part && part->PartitionStyle == PARTITION_STYLE_GPT)
			CHECK(!memcmp(&part->Gpt.PartitionType, &basic_data, sizeof(basic_data)));
		else if (part)
			CHECK(part->Mbr.RecognizedPartition);
		free(layout);
		CloseHandle(disk);

		volume = open_name(0, "Harddisk%luPartition%lu", devnum.DeviceNumber, devnum.PartitionNumber);
		CHECK(volume != INVALID_HANDLE_VALUE, "%lu %lu", devnum.DeviceNumber, devnum.PartitionNumber);
		CHECK(ask(volume, IOCTL_DISK_GET_PARTITION_INFO_EX, &info, sizeof(info)) &&
		      info.PartitionNumber == devnum.PartitionNumber);
		CloseHandle(volume);
	}
	CHECK(volumes > 0);
}

/* opens the next disk that setupapi knows */
static HANDLE open_interface(HDEVINFO set, DWORD index, SP_DEVINFO_DATA *device, char *path)
{
	union {
		SP_DEVICE_INTERFACE_DETAIL_DATA_A data;
		char buffer[MAX_PATH + 64];
	} detail;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };

	device->cbSize = sizeof(*device);
	detail.data.cbSize = sizeof(detail.data);
	if (!SetupDiEnumDeviceInterfaces(set, NULL, &disk_interface, index, &iface))
		return NULL;
	CHECK(iface.Flags & SPINT_ACTIVE);
	CHECK(SetupDiGetDeviceInterfaceDetailA(set, &iface, &detail.data, sizeof(detail), NULL, device));
	strcpy(path, detail.data.DevicePath);
	return CreateFileA(path, 0, SHARE, NULL, OPEN_EXISTING, 0, NULL);
}

/* setupapi has the same disks */
static void test_setupapi(void)
{
	HDEVINFO set = SetupDiGetClassDevsA(&disk_interface, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE), all;
	DWORD i, j, count = 0, classes = 0, found[64] = { 0 };
	SP_DEVINFO_DATA device;
	char path[MAX_PATH], id[256], name[256], ids[512], ids2[256];

	CHECK(set != INVALID_HANDLE_VALUE);
	all = SetupDiGetClassDevsA(&disk_class, NULL, NULL, DIGCF_PRESENT);
	CHECK(all != INVALID_HANDLE_VALUE);
	for (i = 0;; i++) {
		HANDLE disk = open_interface(set, i, &device, path);
		char buffer[1024] = "";
		STORAGE_DEVICE_DESCRIPTOR *desc = (STORAGE_DEVICE_DESCRIPTOR *)buffer;
		STORAGE_DEVICE_NUMBER devnum = { 0 };
		ULONG status = 0, problem = 1;

		if (!disk)
			break;
		CHECK(disk != INVALID_HANDLE_VALUE, "%s", path);
		if (disk == INVALID_HANDLE_VALUE)
			continue;
		CHECK(ask(disk, IOCTL_STORAGE_GET_DEVICE_NUMBER, &devnum, sizeof(devnum)) && !devnum.PartitionNumber);
		CHECK(devnum.DeviceNumber < 64 && !found[devnum.DeviceNumber]++, "%lu", devnum.DeviceNumber);
		CHECK(query(disk, StorageDeviceProperty, desc, sizeof(buffer)));
		CloseHandle(disk);
		count++;

		CHECK(IsEqualGUID(&device.ClassGuid, &disk_class));
		CHECK(SetupDiGetDeviceInstanceIdA(set, &device, id, sizeof(id), NULL));
		CHECK(!strnicmp(id, desc->BusType == BusTypeUsb ? "USBSTOR\\DISK&" : "SCSI\\DISK&",
				desc->BusType == BusTypeUsb ? 13 : 10), "%s", id);
		CHECK(CM_Get_DevNode_Status(&status, &problem, device.DevInst, 0) == CR_SUCCESS);
		CHECK((status & (DN_STARTED | DN_DRIVER_LOADED)) == (DN_STARTED | DN_DRIVER_LOADED) && !problem, "%lx %lu", status, problem);
		CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_FRIENDLYNAME, NULL, (BYTE *)name, sizeof(name), NULL));
		CHECK(strstr(name, buffer + desc->ProductIdOffset) != NULL, "%s", name);
		CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_HARDWAREID, NULL, (BYTE *)ids, sizeof(ids), NULL));
		CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_CLASS, NULL, (BYTE *)ids2, sizeof(ids2), NULL));
		CHECK(!strcmp(ids2, "DiskDrive"), "%s", ids2);
		if (show)
			printf("PhysicalDrive%lu: %s '%s' %s\n", devnum.DeviceNumber, id, name, ids);
		for (j = 0; SetupDiEnumDeviceInfo(all, j, &device); j++) {
			CHECK(SetupDiGetDeviceInstanceIdA(all, &device, ids, sizeof(ids), NULL));
			if (!stricmp(ids, id))
				classes++;
		}
	}
	CHECK(classes == count, "%lu %lu", classes, count);
	for (i = 0; i < 64; i++) {
		HANDLE disk = open_name(0, "PhysicalDrive%lu", i);

		CHECK((disk != INVALID_HANDLE_VALUE) == found[i], "%lu", i);
		if (disk != INVALID_HANDLE_VALUE)
			CloseHandle(disk);
	}
	SetupDiDestroyDeviceInfoList(set);
	SetupDiDestroyDeviceInfoList(all);
}

static void print_ids(void)
{
	HDEVINFO set = SetupDiGetClassDevsA(&disk_interface, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	SP_DEVINFO_DATA device;
	char path[MAX_PATH], id[256];
	HANDLE disk;
	DWORD i;

	for (i = 0; (disk = open_interface(set, i, &device, path)); i++) {
		char buffer[1024] = "";
		STORAGE_DEVICE_DESCRIPTOR *desc = (STORAGE_DEVICE_DESCRIPTOR *)buffer;

		if (query(disk, StorageDeviceProperty, desc, sizeof(buffer)) &&
		    SetupDiGetDeviceInstanceIdA(set, &device, id, sizeof(id), NULL))
			printf("%s %s\n", id, desc->SerialNumberOffset ? buffer + desc->SerialNumberOffset : "no serial number");
		CloseHandle(disk);
	}
	SetupDiDestroyDeviceInfoList(set);
}

static void find_changes(void)
{
	HANDLE disks[64];
	DWORD number;

	for (number = 0; number < 64; number++)
		disks[number] = open_name(0, "PhysicalDrive%lu", number);
	getchar();
	for (number = 0; number < 64; number++) {
		STORAGE_DEVICE_NUMBER devnum;
		HANDLE disk;

		if (disks[number] == INVALID_HANDLE_VALUE)
			continue;
		if (!ask(disks[number], IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0))
			printf("PhysicalDrive%lu: error %lu\n", number, GetLastError());
		disk = open_name(0, "PhysicalDrive%lu", number);
		/* another one can have its number now */
		CHECK(disk != INVALID_HANDLE_VALUE ||
		      !ask(disks[number], IOCTL_STORAGE_GET_DEVICE_NUMBER, &devnum, sizeof(devnum)), "%lu", number);
		if (disk != INVALID_HANDLE_VALUE)
			CloseHandle(disk);
		CloseHandle(disks[number]);
	}
}

int main(int argc, char **argv)
{
	int i, wait = 0;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--show"))
			show = TRUE;
		if (!strcmp(argv[i], "--wait"))
			wait = 1;
		if (!strcmp(argv[i], "--ids")) {
			print_ids();
			return 0;
		}
	}
	RUN(test_disks);
	RUN(test_volumes);
	RUN(test_setupapi);
	if (wait) {
		find_changes();
		RUN(test_disks);
		RUN(test_volumes);
		RUN(test_setupapi);
	}
	return finish("diskinfo");
}
