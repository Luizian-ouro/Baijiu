// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Virtual disks (virtdisk.dll): creates image files in a directory of its own,
 * attaches them, and checks the disks, the volumes and the files.
 *
 * All that this writes to, partitions or formats are disks that belong to these
 * image files, see open_disk() and check_letter().
 *
 * vdisk64 [directory]: keeps the images there, for a check by other programs
 */
#include "wintest.h"
#include <initguid.h>
#include <winioctl.h>
#include <ntddscsi.h>
#include <virtdisk.h>
#include <shellapi.h>
#include <sddl.h>
#include "isoimage.h"

#define MB (1024 * 1024ull)

/* missing in mingw's headers */
#ifndef ERROR_VHD_DRIVE_FOOTER_MISSING
#define ERROR_VHD_DRIVE_FOOTER_MISSING   0xc03a0001
#define ERROR_VIRTDISK_PROVIDER_NOT_FOUND 0xc03a0014
#define ERROR_VIRTDISK_NOT_VIRTUAL_DISK  0xc03a0015
#endif
#ifndef IOCTL_DISK_SET_DISK_ATTRIBUTES
#define IOCTL_DISK_SET_DISK_ATTRIBUTES   CTL_CODE(IOCTL_DISK_BASE, 0x3d, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define DISK_ATTRIBUTE_OFFLINE           1
typedef struct {
	DWORD Version;
	BOOLEAN Persist;
	BYTE Reserved1[3];
	DWORDLONG Attributes, AttributesMask;
	DWORD Reserved2[4];
} SET_DISK_ATTRIBUTES;
#endif
DWORD WINAPI GetAllAttachedVirtualDiskPhysicalPaths(ULONG *size, WCHAR *paths);

/* CREATE_VIRTUAL_DISK_PARAMETERS, whose second version lacks a member there */
struct create_params {
	CREATE_VIRTUAL_DISK_VERSION Version;
	struct {
		GUID UniqueId;
		ULONGLONG MaximumSize;
		ULONG BlockSizeInBytes;
		ULONG SectorSizeInBytes;
		ULONG PhysicalSectorSizeInBytes;
		const WCHAR *ParentPath;
		const WCHAR *SourcePath;
		OPEN_VIRTUAL_DISK_FLAG OpenFlags;
		VIRTUAL_STORAGE_TYPE ParentVirtualStorageType;
		VIRTUAL_STORAGE_TYPE SourceVirtualStorageType;
		GUID ResiliencyGuid;
	} Version2;
};

static DWORD create_disk(const VIRTUAL_STORAGE_TYPE *type, const WCHAR *path, VIRTUAL_DISK_ACCESS_MASK access,
			 CREATE_VIRTUAL_DISK_FLAG flags, struct create_params *param, HANDLE *handle)
{
	return CreateVirtualDisk((VIRTUAL_STORAGE_TYPE *)type, path, access, NULL, flags, 0, (CREATE_VIRTUAL_DISK_PARAMETERS *)param,
				 NULL, handle);
}

static const VIRTUAL_STORAGE_TYPE vhd = { VIRTUAL_STORAGE_TYPE_DEVICE_VHD, { 0xec984aec, 0xa0f9, 0x47e9,
	{ 0x90, 0x1f, 0x71, 0x41, 0x5a, 0x66, 0x34, 0x5b } } };
static const VIRTUAL_STORAGE_TYPE vhdx = { VIRTUAL_STORAGE_TYPE_DEVICE_VHDX, { 0xec984aec, 0xa0f9, 0x47e9,
	{ 0x90, 0x1f, 0x71, 0x41, 0x5a, 0x66, 0x34, 0x5b } } };
static const VIRTUAL_STORAGE_TYPE iso = { VIRTUAL_STORAGE_TYPE_DEVICE_ISO, { 0xec984aec, 0xa0f9, 0x47e9,
	{ 0x90, 0x1f, 0x71, 0x41, 0x5a, 0x66, 0x34, 0x5b } } };
static const VIRTUAL_STORAGE_TYPE any_type;

static WCHAR dir[MAX_PATH];
static BOOL keep;

static const WCHAR *image(const WCHAR *name)
{
	static WCHAR paths[8][MAX_PATH];
	static int next;
	WCHAR *path = paths[next++ % 8];

	swprintf(path, MAX_PATH, L"%ls\\%ls", dir, name);
	return path;
}

static BOOL ioctl(HANDLE file, DWORD code, const void *in, DWORD in_size, void *out, DWORD size, DWORD *done)
{
	OVERLAPPED ovl = { 0 };
	DWORD ret_size = 0;
	BOOL ret;

	ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	ret = DeviceIoControl(file, code, (void *)in, in_size, out, size, &ret_size, &ovl);
	if (!ret && GetLastError() == ERROR_IO_PENDING)
		ret = GetOverlappedResult(file, &ovl, &ret_size, TRUE);
	CloseHandle(ovl.hEvent);
	if (done)
		*done = ret_size;
	return ret;
}

static BOOL transfer(HANDLE file, ULONGLONG pos, void *data, DWORD size, BOOL write)
{
	OVERLAPPED ovl = { 0 };
	DWORD done = 0;
	BOOL ret;

	ovl.Offset = pos;
	ovl.OffsetHigh = pos >> 32;
	ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	ret = write ? WriteFile(file, data, size, NULL, &ovl) : ReadFile(file, data, size, NULL, &ovl);
	if (ret || GetLastError() == ERROR_IO_PENDING)
		ret = GetOverlappedResult(file, &ovl, &done, TRUE);
	CloseHandle(ovl.hEvent);
	return ret && done == size;
}

/***********************************************************************
 * the disk of a handle
 */

struct disk {
	HANDLE file;
	DWORD  number;
	WCHAR  path[MAX_PATH];
};

/* only what belongs to an image, and only if it is a virtual disk of the right size */
static BOOL open_disk(HANDLE handle, ULONGLONG size, struct disk *disk)
{
	STORAGE_PROPERTY_QUERY query = { StorageDeviceProperty, PropertyStandardQuery };
	union { STORAGE_DEVICE_DESCRIPTOR desc; char data[1024]; } u = {{ 0 }};
	GET_LENGTH_INFORMATION length = {{{ 0 }}};
	STORAGE_DEVICE_NUMBER number = { 0 };
	ULONG len = sizeof(disk->path);
	DWORD ret;

	disk->file = INVALID_HANDLE_VALUE;
	ret = GetVirtualDiskPhysicalPath(handle, &len, disk->path);
	CHECK(!ret, "%lu", ret);
	if (ret)
		return FALSE;
	CHECK(len == (wcslen(disk->path) + 1) * sizeof(WCHAR), "%lu", len);
	disk->file = CreateFileW(disk->path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
				 FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, NULL);
	if (disk->file == INVALID_HANDLE_VALUE)
		disk->file = CreateFileW(disk->path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
					 FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, NULL);
	CHECK(disk->file != INVALID_HANDLE_VALUE, "%ls", disk->path);
	if (disk->file == INVALID_HANDLE_VALUE)
		return FALSE;
	ret = ioctl(disk->file, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &u, sizeof(u), NULL) &&
	      u.desc.BusType == 15 /* BusTypeFileBackedVirtual */ &&
	      u.desc.VendorIdOffset && !strncmp(u.data + u.desc.VendorIdOffset, "Msft", 4) &&
	      u.desc.ProductIdOffset && !strncmp(u.data + u.desc.ProductIdOffset, "Virtual ", 8) &&
	      ioctl(disk->file, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length, sizeof(length), NULL) &&
	      length.Length.QuadPart == size &&
	      ioctl(disk->file, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), NULL);
	CHECK(ret, "%ls isn't the right disk, vendor %s, %lld bytes", disk->path, u.data + u.desc.VendorIdOffset, length.Length.QuadPart);
	disk->number = number.DeviceNumber;
	if (!ret) {
		CloseHandle(disk->file);
		disk->file = INVALID_HANDLE_VALUE;
	}
	return ret;
}

static BOOL check_letter(char letter, DWORD disk, DWORD type)
{
	char name[] = "\\\\.\\?:";
	STORAGE_DEVICE_NUMBER number;
	HANDLE file;
	BOOL ret;

	name[4] = letter;
	file = CreateFileA(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	ret = ioctl(file, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), NULL) &&
	      number.DeviceNumber == disk && number.DeviceType == type;
	CloseHandle(file);
	return ret;
}

static char find_letter(DWORD disk, DWORD type)
{
	DWORD drives = GetLogicalDrives();
	int i;

	for (i = 0; i < 26; i++)
		if ((drives & (1 << i)) && GetDriveTypeA((char[]){ 'A' + i, ':', '\\', 0 }) != DRIVE_REMOTE &&
		    check_letter('A' + i, disk, type))
			return 'A' + i;
	return 0;
}

static char wait_for_letter(DWORD disk, DWORD type)
{
	char letter;
	int i;

	for (i = 0; i < 200; i++) {
		if ((letter = find_letter(disk, type)))
			return letter;
		Sleep(50);
	}
	CHECK(0, "no letter for disk %lu", disk);
	return 0;
}

static BOOL wait_letter_gone(char letter)
{
	int i;

	for (i = 0; i < 200; i++) {
		if (!(GetLogicalDrives() & (1 << (letter - 'A'))))
			return TRUE;
		Sleep(50);
	}
	return FALSE;
}

/***********************************************************************
 * images
 */

static HANDLE create_image(const VIRTUAL_STORAGE_TYPE *type, const WCHAR *path, ULONGLONG size, ULONG block, ULONG sector,
			   CREATE_VIRTUAL_DISK_FLAG flags, const WCHAR *parent)
{
	struct create_params param = { CREATE_VIRTUAL_DISK_VERSION_2 };
	HANDLE handle = NULL;
	DWORD ret;

	param.Version2.MaximumSize = size;
	param.Version2.BlockSizeInBytes = block;
	param.Version2.SectorSizeInBytes = sector;
	param.Version2.ParentPath = parent;
	ret = create_disk(type, path, VIRTUAL_DISK_ACCESS_NONE, flags, &param, &handle);
	CHECK(!ret, "%ls: %lu", path, ret);
	return ret ? NULL : handle;
}

static DWORD open_image_flags(const WCHAR *path, VIRTUAL_DISK_ACCESS_MASK access, OPEN_VIRTUAL_DISK_FLAG flags, HANDLE *handle)
{
	*handle = NULL;
	return OpenVirtualDisk((VIRTUAL_STORAGE_TYPE *)&any_type, path, access, flags, NULL, handle);
}

static HANDLE open_image(const WCHAR *path)
{
	HANDLE handle;
	DWORD ret = open_image_flags(path, VIRTUAL_DISK_ACCESS_ALL, 0, &handle);

	CHECK(!ret, "%ls: %lu", path, ret);
	return ret ? NULL : handle;
}

static DWORD attach(HANDLE handle, ATTACH_VIRTUAL_DISK_FLAG flags)
{
	ATTACH_VIRTUAL_DISK_PARAMETERS param = { ATTACH_VIRTUAL_DISK_VERSION_1 };

	return AttachVirtualDisk(handle, NULL, flags, 0, &param, NULL);
}

static DWORD get_info(HANDLE handle, GET_VIRTUAL_DISK_INFO_VERSION version, GET_VIRTUAL_DISK_INFO *info)
{
	ULONG size = sizeof(*info), used = 0;

	memset(info, 0, sizeof(*info));
	info->Version = version;
	return GetVirtualDiskInformation(handle, &size, info, &used);
}

static void test_parameters(void)
{
	OPEN_VIRTUAL_DISK_PARAMETERS open = { OPEN_VIRTUAL_DISK_VERSION_2 };
	struct create_params create = { CREATE_VIRTUAL_DISK_VERSION_2 };
	VIRTUAL_STORAGE_TYPE type = vhd;
	const WCHAR *path = image(L"param.vhd");
	WCHAR name[MAX_PATH];
	HANDLE handle, file;
	ULONG size;
	DWORD ret;

	ret = open_image_flags(image(L"missing.vhd"), VIRTUAL_DISK_ACCESS_ALL, 0, &handle);
	CHECK(ret == ERROR_FILE_NOT_FOUND, "%lu", ret);
	ret = open_image_flags(image(L"missing\\missing.vhd"), VIRTUAL_DISK_ACCESS_ALL, 0, &handle);
	CHECK(ret == ERROR_PATH_NOT_FOUND, "%lu", ret);
	ret = OpenVirtualDisk(&type, path, VIRTUAL_DISK_ACCESS_ALL, 0, &open, &handle);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);

	/* not an image */
	file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	SetFilePointer(file, 65536, NULL, FILE_BEGIN);
	SetEndOfFile(file);
	CloseHandle(file);
	ret = open_image_flags(path, VIRTUAL_DISK_ACCESS_ALL, 0, &handle);
	CHECK(ret == ERROR_FILE_CORRUPT || ret == ERROR_VIRTDISK_PROVIDER_NOT_FOUND || ret == ERROR_VHD_DRIVE_FOOTER_MISSING, "%lu", ret);
	ret = OpenVirtualDisk(&type, path, VIRTUAL_DISK_ACCESS_ALL, 0, NULL, &handle);
	CHECK(ret == ERROR_VHD_DRIVE_FOOTER_MISSING || ret == ERROR_FILE_CORRUPT, "%#lx", ret);
	create.Version2.MaximumSize = 8 * MB;
	ret = create_disk(&type, path, VIRTUAL_DISK_ACCESS_NONE, 0, &create, &handle);
	CHECK(ret == ERROR_FILE_EXISTS, "%lu", ret);
	DeleteFileW(path);

	ret = create_disk(&type, path, VIRTUAL_DISK_ACCESS_ALL, 0, &create, &handle);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);
	create.Version2.MaximumSize = 0;
	ret = create_disk(&type, path, VIRTUAL_DISK_ACCESS_NONE, 0, &create, &handle);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);
	create.Version2.MaximumSize = 8 * MB + 100;
	ret = create_disk(&type, path, VIRTUAL_DISK_ACCESS_NONE, 0, &create, &handle);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);
	CHECK(GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES);

	if (!(handle = create_image(&vhd, path, 8 * MB, 0, 0, 0, NULL)))
		return;
	size = sizeof(name);
	ret = GetVirtualDiskPhysicalPath(handle, &size, name);
	CHECK(ret, "a path without a disk");
	ret = DetachVirtualDisk(handle, 0, 0);
	CHECK(ret == ERROR_NOT_FOUND, "%lu", ret);
	CloseHandle(handle);
	/* a handle that isn't one */
	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	ret = attach(file, 0);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);
	CloseHandle(file);

	/* handles without the right to do it */
	ret = open_image_flags(path, VIRTUAL_DISK_ACCESS_GET_INFO, 0, &handle);
	CHECK(!ret, "%lu", ret);
	ret = attach(handle, 0);
	CHECK(ret == ERROR_ACCESS_DENIED, "%lu", ret);
	CloseHandle(handle);
	CHECK(DeleteFileW(path));
}

static void test_info(void)
{
	static const struct {
		const VIRTUAL_STORAGE_TYPE *type;
		const WCHAR *name;
		ULONG block, sector;
		CREATE_VIRTUAL_DISK_FLAG flags;
		ULONG subtype;
	} tests[] = {
		{ &vhd,  L"info1.vhd",  0,          0,    0, 3 },
		{ &vhd,  L"info2.vhd",  512 * 1024, 512,  0, 3 },
		{ &vhd,  L"info3.vhd",  0,          0,    CREATE_VIRTUAL_DISK_FLAG_FULL_PHYSICAL_ALLOCATION, 2 },
		{ &vhdx, L"info1.vhdx", 0,          0,    0, 3 },
		{ &vhdx, L"info2.vhdx", 1 << 20,    4096, 0, 3 },
		{ &vhdx, L"info3.vhdx", 0,          0,    CREATE_VIRTUAL_DISK_FLAG_FULL_PHYSICAL_ALLOCATION, 2 },
	};
	GET_VIRTUAL_DISK_INFO info, id;
	SET_VIRTUAL_DISK_INFO set;
	HANDLE handle;
	ULONG size, i;
	DWORD ret;

	for (i = 0; i < ARRAYSIZE(tests); i++) {
		ULONG sector = tests[i].sector ? tests[i].sector : 512;
		ULONG block = tests[i].subtype == 2 ? 0 : tests[i].block ? tests[i].block : tests[i].type == &vhd ? 2 << 20 : 32 << 20;

		if (!(handle = create_image(tests[i].type, image(tests[i].name), 12 * MB, tests[i].block, tests[i].sector, tests[i].flags, NULL)))
			continue;
		ret = get_info(handle, GET_VIRTUAL_DISK_INFO_SIZE, &info);
		CHECK(!ret && info.Size.VirtualSize == 12 * MB && info.Size.SectorSize == sector, "%lu %llu %lu", ret,
		      info.Size.VirtualSize, info.Size.SectorSize);
		CHECK(info.Size.BlockSize == block, "%ls: %lu", tests[i].name, info.Size.BlockSize);
		CHECK(tests[i].subtype == 2 ? info.Size.PhysicalSize >= 12 * MB : info.Size.PhysicalSize < 12 * MB, "%llu", info.Size.PhysicalSize);
		ret = get_info(handle, GET_VIRTUAL_DISK_INFO_VIRTUAL_STORAGE_TYPE, &info);
		CHECK(!ret && info.VirtualStorageType.DeviceId == tests[i].type->DeviceId &&
		      IsEqualGUID(&info.VirtualStorageType.VendorId, &vhd.VendorId), "%lu %lu", ret, info.VirtualStorageType.DeviceId);
		ret = get_info(handle, GET_VIRTUAL_DISK_INFO_PROVIDER_SUBTYPE, &info);
		CHECK(!ret && info.ProviderSubtype == tests[i].subtype, "%lu %lu", ret, info.ProviderSubtype);
		ret = get_info(handle, GET_VIRTUAL_DISK_INFO_IS_4K_ALIGNED, &info);
		CHECK(!ret && info.Is4kAligned, "%lu %d", ret, info.Is4kAligned);
		ret = get_info(handle, GET_VIRTUAL_DISK_INFO_IS_LOADED, &info);
		CHECK(!ret && !info.IsLoaded, "%lu %d", ret, info.IsLoaded);
		ret = get_info(handle, GET_VIRTUAL_DISK_INFO_PARENT_IDENTIFIER, &info);
		CHECK(ret, "a parent");
		ret = get_info(handle, GET_VIRTUAL_DISK_INFO_IDENTIFIER, &id);
		CHECK(!ret && !IsEqualGUID(&id.Identifier, &GUID_NULL), "%lu", ret);
		size = 8;
		ret = GetVirtualDiskInformation(handle, &size, &info, NULL);
		CHECK(ret == ERROR_INVALID_PARAMETER || ret == ERROR_INSUFFICIENT_BUFFER, "%lu", ret);

		memset(&set, 0, sizeof(set));
		set.Version = SET_VIRTUAL_DISK_INFO_IDENTIFIER;
		set.UniqueIdentifier.Data1 = 0x12345678 + i;
		ret = SetVirtualDiskInformation(handle, &set);
		CHECK(!ret, "%lu", ret);
		CloseHandle(handle);

		if (!(handle = open_image(image(tests[i].name))))
			continue;
		ret = get_info(handle, GET_VIRTUAL_DISK_INFO_IDENTIFIER, &info);
		CHECK(!ret && info.Identifier.Data1 == 0x12345678 + i, "%lu %lx", ret, info.Identifier.Data1);
		CloseHandle(handle);
		if (!keep)
			CHECK(DeleteFileW(image(tests[i].name)));
	}
}

/***********************************************************************
 * random reads and writes; expected is what is on the disk
 */

static ULONG seed;

static ULONG rnd(ULONG max)
{
	seed = seed * 1103515245 + 12345;
	return (ULONG)(((ULONGLONG)(seed >> 1 & 0x3fffffff) * max) >> 30);
}

static void fill(BYTE *data, ULONG size)
{
	ULONG value = rnd(0x40000000), i;

	for (i = 0; i < size / 4; i++)
		((ULONG *)data)[i] = value += 0x9e3779b9;
}

static void random_io(HANDLE file, BYTE *expected, ULONGLONG size, ULONG sector, ULONG count)
{
	const ULONG max = 256 * 1024;
	BYTE *buffer = VirtualAlloc(NULL, max, MEM_COMMIT, PAGE_READWRITE);
	ULONG i, len, errors = 0, different = 0;
	ULONGLONG pos;

	for (i = 0; i < count; i++) {
		len = (1 + rnd(rnd(4) ? 16 : max / sector)) * sector;
		pos = (ULONGLONG)rnd((size - len) / sector + 1) * sector;
		if (rnd(3)) {
			if (rnd(8))
				fill(buffer, len);
			else
				memset(buffer, 0, len);
			if (transfer(file, pos, buffer, len, TRUE))
				memcpy(expected + pos, buffer, len);
			else
				errors++;
		} else if (!transfer(file, pos, buffer, len, FALSE)) {
			errors++;
		} else if (memcmp(buffer, expected + pos, len)) {
			different++;
		}
	}
	CHECK(!errors && !different, "%lu errors, %lu with other data", errors, different);
	VirtualFree(buffer, 0, MEM_RELEASE);
}

static void check_contents(HANDLE file, const BYTE *expected, ULONGLONG size)
{
	const ULONG max = 1 << 20;
	BYTE *buffer = VirtualAlloc(NULL, max, MEM_COMMIT, PAGE_READWRITE);
	ULONG errors = 0, different = 0;
	ULONGLONG pos;

	for (pos = 0; pos < size; pos += max) {
		ULONG len = min(max, size - pos);

		if (!transfer(file, pos, buffer, len, FALSE))
			errors++;
		else if (memcmp(buffer, expected + pos, len))
			different++;
	}
	CHECK(!errors && !different, "%lu errors, %lu MB with other data", errors, different);
	VirtualFree(buffer, 0, MEM_RELEASE);
}

/* for the comparison by another program */
static void save_contents(const WCHAR *name, const BYTE *expected, ULONGLONG size)
{
	WCHAR raw[MAX_PATH];
	HANDLE file;
	DWORD done;

	if (!keep)
		return;
	swprintf(raw, MAX_PATH, L"%ls.raw", image(name));
	file = CreateFileW(raw, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK(WriteFile(file, expected, size, &done, NULL) && done == size);
	CloseHandle(file);
}

static void test_contents(void)
{
	static const struct {
		const VIRTUAL_STORAGE_TYPE *type;
		const WCHAR *name;
		ULONG block, sector;
		CREATE_VIRTUAL_DISK_FLAG flags;
	} tests[] = {
		{ &vhd,  L"io1.vhd",  0,          0,    0 },
		{ &vhd,  L"io2.vhd",  512 * 1024, 512,  0 },
		{ &vhd,  L"io3.vhd",  0,          0,    CREATE_VIRTUAL_DISK_FLAG_FULL_PHYSICAL_ALLOCATION },
		{ &vhdx, L"io1.vhdx", 0,          0,    0 },
		{ &vhdx, L"io2.vhdx", 1 << 20,    512,  0 },
		{ &vhdx, L"io3.vhdx", 1 << 20,    4096, 0 },
		{ &vhdx, L"io4.vhdx", 0,          0,    CREATE_VIRTUAL_DISK_FLAG_FULL_PHYSICAL_ALLOCATION },
	};
	const ULONGLONG size = 24 * MB;
	GET_VIRTUAL_DISK_INFO info;
	struct disk disk;
	HANDLE handle;
	BYTE *expected;
	ULONG i;
	DWORD ret;

	for (i = 0; i < ARRAYSIZE(tests); i++) {
		DISK_GEOMETRY geometry = {{{ 0 }}};
		ULONG sector = tests[i].sector ? tests[i].sector : 512;

		seed = 100 + i;
		expected = calloc(1, size);
		if (!(handle = create_image(tests[i].type, image(tests[i].name), size, tests[i].block, tests[i].sector, tests[i].flags, NULL)))
			continue;
		ret = attach(handle, 0);
		CHECK(!ret, "%ls: %lu", tests[i].name, ret);
		if (!ret && open_disk(handle, size, &disk)) {
			ret = attach(handle, 0);
			CHECK(ret == ERROR_SHARING_VIOLATION, "%lu", ret);
			ret = get_info(handle, GET_VIRTUAL_DISK_INFO_IS_LOADED, &info);
			CHECK(!ret && info.IsLoaded, "%lu %d", ret, info.IsLoaded);
			CHECK(ioctl(disk.file, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &geometry, sizeof(geometry), NULL) &&
			      geometry.BytesPerSector == sector && geometry.MediaType == FixedMedia, "%lu %u",
			      geometry.BytesPerSector, geometry.MediaType);
			random_io(disk.file, expected, size, sector, 200);
			check_contents(disk.file, expected, size);
			CloseHandle(disk.file);
		}
		if (!ret) {
			ret = DetachVirtualDisk(handle, 0, 0);
			CHECK(!ret, "%lu", ret);
			CHECK(CreateFileW(disk.path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE);
		}
		CloseHandle(handle);

		/* another time, read only */
		if (!(handle = open_image(image(tests[i].name))))
			continue;
		ret = attach(handle, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY | ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
		CHECK(!ret, "%lu", ret);
		if (!ret && open_disk(handle, size, &disk)) {
			check_contents(disk.file, expected, size);
			CHECK(!transfer(disk.file, 0, expected, 4096, TRUE) &&
			      (GetLastError() == ERROR_WRITE_PROTECT || GetLastError() == ERROR_ACCESS_DENIED));
			CloseHandle(disk.file);
		}
		/* closing the last handle is enough */
		CloseHandle(handle);
		ret = open_image_flags(image(tests[i].name), VIRTUAL_DISK_ACCESS_ALL, 0, &handle);
		CHECK(!ret && !attach(handle, 0) && !DetachVirtualDisk(handle, 0, 0), "%lu", ret);
		CloseHandle(handle);

		save_contents(tests[i].name, expected, size);
		if (!keep)
			CHECK(DeleteFileW(image(tests[i].name)));
		free(expected);
	}
}

/***********************************************************************
 * differencing disks, and what changes images
 */

static void write_image(const WCHAR *path, BYTE *expected, ULONGLONG size, ULONG count)
{
	struct disk disk;
	HANDLE handle = open_image(path);
	DWORD ret;

	if (!handle)
		return;
	ret = attach(handle, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
	CHECK(!ret, "%lu", ret);
	if (!ret && open_disk(handle, size, &disk)) {
		random_io(disk.file, expected, size, 512, count);
		CloseHandle(disk.file);
	}
	CloseHandle(handle);
}

static void check_image(const WCHAR *path, const BYTE *expected, ULONGLONG size)
{
	struct disk disk;
	HANDLE handle = open_image(path);
	DWORD ret;

	if (!handle)
		return;
	ret = attach(handle, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY | ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
	CHECK(!ret, "%lu", ret);
	if (!ret && open_disk(handle, size, &disk)) {
		check_contents(disk.file, expected, size);
		CloseHandle(disk.file);
	}
	CloseHandle(handle);
}

static ULONGLONG file_size(const WCHAR *path)
{
	WIN32_FILE_ATTRIBUTE_DATA data = { 0 };

	GetFileAttributesExW(path, GetFileExInfoStandard, &data);
	return ((ULONGLONG)data.nFileSizeHigh << 32) | data.nFileSizeLow;
}

static void test_differencing(void)
{
	MERGE_VIRTUAL_DISK_PARAMETERS merge = { MERGE_VIRTUAL_DISK_VERSION_1 };
	SET_VIRTUAL_DISK_INFO set = { SET_VIRTUAL_DISK_INFO_PARENT_PATH };
	const ULONGLONG size = 16 * MB;
	WCHAR parent[MAX_PATH], child[MAX_PATH], moved[MAX_PATH];
	union { GET_VIRTUAL_DISK_INFO info; char data[1024]; } u;
	OPEN_VIRTUAL_DISK_PARAMETERS open = { OPEN_VIRTUAL_DISK_VERSION_1 };
	BYTE *base = calloc(1, size), *expected = malloc(size);
	GET_VIRTUAL_DISK_INFO info;
	HANDLE handle;
	ULONG i, len;
	DWORD ret;

	for (i = 0; i < 2; i++) {
		const VIRTUAL_STORAGE_TYPE *type = i ? &vhdx : &vhd;

		seed = 200 + i;
		memset(base, 0, size);
		wcscpy(parent, image(i ? L"parent.vhdx" : L"parent.vhd"));
		wcscpy(child, image(i ? L"child.vhdx" : L"child.vhd"));
		wcscpy(moved, image(i ? L"moved.vhdx" : L"moved.vhd"));
		if (!(handle = create_image(type, parent, size, 0, 0, 0, NULL)))
			return;
		CloseHandle(handle);
		write_image(parent, base, size, 60);

		if (!(handle = create_image(type, child, 0, 0, 0, 0, parent)))
			return;
		ret = get_info(handle, GET_VIRTUAL_DISK_INFO_PROVIDER_SUBTYPE, &info);
		CHECK(!ret && info.ProviderSubtype == 4, "%lu %lu", ret, info.ProviderSubtype);
		memset(&u, 0, sizeof(u));
		u.info.Version = GET_VIRTUAL_DISK_INFO_PARENT_LOCATION;
		len = sizeof(u);
		ret = GetVirtualDiskInformation(handle, &len, &u.info, NULL);
		CHECK(!ret && u.info.ParentLocation.ParentResolved && !_wcsicmp(u.info.ParentLocation.ParentLocationBuffer, parent),
		      "%lu %d %ls", ret, u.info.ParentLocation.ParentResolved, u.info.ParentLocation.ParentLocationBuffer);
		CloseHandle(handle);

		memcpy(expected, base, size);
		check_image(child, expected, size);
		write_image(child, expected, size, 60);
		check_image(child, expected, size);
		check_image(parent, base, size);

		/* the parent elsewhere */
		CHECK(MoveFileW(parent, moved));
		ret = open_image_flags(child, VIRTUAL_DISK_ACCESS_ALL, 0, &handle);
		CHECK(ret, "opened without its parent");
		if (!ret)
			CloseHandle(handle);
		ret = open_image_flags(child, VIRTUAL_DISK_ACCESS_ALL, OPEN_VIRTUAL_DISK_FLAG_NO_PARENTS, &handle);
		CHECK(!ret, "%lu", ret);
		set.ParentFilePath = moved;
		ret = SetVirtualDiskInformation(handle, &set);
		CHECK(!ret, "%lu", ret);
		CloseHandle(handle);
		check_image(child, expected, size);

		/* into the parent */
		open.Version1.RWDepth = 2;
		ret = OpenVirtualDisk((VIRTUAL_STORAGE_TYPE *)type, child, VIRTUAL_DISK_ACCESS_ALL, 0, &open, &handle);
		CHECK(!ret, "%lu", ret);
		merge.Version1.MergeDepth = 1;
		ret = MergeVirtualDisk(handle, 0, &merge, NULL);
		CHECK(!ret, "%lu", ret);
		CloseHandle(handle);
		check_image(moved, expected, size);

		save_contents(i ? L"moved.vhdx" : L"moved.vhd", expected, size);
		CHECK(DeleteFileW(child));
		if (!keep)
			CHECK(DeleteFileW(moved));
	}
	free(expected);
	free(base);
}

static void test_changes(void)
{
	COMPACT_VIRTUAL_DISK_PARAMETERS compact = { COMPACT_VIRTUAL_DISK_VERSION_1 };
	EXPAND_VIRTUAL_DISK_PARAMETERS expand = { EXPAND_VIRTUAL_DISK_VERSION_1 };
	RESIZE_VIRTUAL_DISK_PARAMETERS resize = { RESIZE_VIRTUAL_DISK_VERSION_1 };
	const ULONGLONG size = 16 * MB, new_size = 40 * MB;
	BYTE *expected = calloc(1, new_size);
	VIRTUAL_DISK_PROGRESS progress;
	WCHAR path[MAX_PATH];
	GET_VIRTUAL_DISK_INFO info;
	OVERLAPPED ovl = { 0 };
	ULONGLONG before;
	struct disk disk;
	HANDLE handle;
	DWORD ret, done;
	ULONG i;

	ovl.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	for (i = 0; i < 2; i++) {
		seed = 300 + i;
		memset(expected, 0, new_size);
		wcscpy(path, image(i ? L"change.vhdx" : L"change.vhd"));
		if (!(handle = create_image(i ? &vhdx : &vhd, path, size, i ? 1 << 20 : 512 * 1024, 0, 0, NULL)))
			return;
		CloseHandle(handle);
		write_image(path, expected, size, 150);
		memset(expected + 4 * MB, 0, 8 * MB);
		handle = open_image(path);
		CHECK(!attach(handle, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER));
		if (open_disk(handle, size, &disk)) {
			CHECK(transfer(disk.file, 4 * MB, expected + 4 * MB, 8 * MB, TRUE));
			CloseHandle(disk.file);
		}
		CHECK(!DetachVirtualDisk(handle, 0, 0));

		before = file_size(path);
		ret = CompactVirtualDisk(handle, 0, &compact, NULL);
		CHECK(!ret, "%lu", ret);
		CHECK(file_size(path) <= before - 7 * MB, "%llu -> %llu", before, file_size(path));

		/* and larger, once while a program waits, once attached */
		expand.Version1.NewSize = new_size - 8 * MB;
		ResetEvent(ovl.hEvent);
		ret = ExpandVirtualDisk(handle, 0, &expand, &ovl);
		CHECK(!ret || ret == ERROR_IO_PENDING, "%lu", ret);
		CHECK(!WaitForSingleObject(ovl.hEvent, 10000));
		ret = GetVirtualDiskOperationProgress(handle, &ovl, &progress);
		CHECK(!ret && !progress.OperationStatus && progress.CurrentValue == progress.CompletionValue, "%lu %lu", ret,
		      progress.OperationStatus);
		CHECK(GetOverlappedResult(handle, &ovl, &done, FALSE));
		ret = get_info(handle, GET_VIRTUAL_DISK_INFO_SIZE, &info);
		CHECK(!ret && info.Size.VirtualSize == new_size - 8 * MB, "%lu %llu", ret, info.Size.VirtualSize);
		ret = attach(handle, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
		CHECK(!ret, "%lu", ret);
		if (i) {
			/* only this format can do it with the disk in use */
			expand.Version1.NewSize = new_size;
			ret = ExpandVirtualDisk(handle, 0, &expand, NULL);
			CHECK(!ret, "%lu", ret);
			if (open_disk(handle, new_size, &disk)) {
				check_contents(disk.file, expected, new_size);
				random_io(disk.file, expected, new_size, 512, 60);
				CloseHandle(disk.file);
			}
			CHECK(!DetachVirtualDisk(handle, 0, 0));
		} else {
			CHECK(!DetachVirtualDisk(handle, 0, 0));
			expand.Version1.NewSize = new_size;
			CHECK(!ExpandVirtualDisk(handle, 0, &expand, NULL));
		}
		CloseHandle(handle);
		check_image(path, expected, new_size);

		if (i) {
			/* without a partition table the end is never safe */
			handle = open_image(path);
			resize.Version1.NewSize = size;
			ret = ResizeVirtualDisk(handle, 0, &resize, NULL);
			CHECK(ret, "cut off data");
			ret = ResizeVirtualDisk(handle, RESIZE_VIRTUAL_DISK_FLAG_ALLOW_UNSAFE_VIRTUAL_SIZE, &resize, NULL);
			CHECK(!ret, "%lu", ret);
			CloseHandle(handle);
			check_image(path, expected, size);
			save_contents(L"change.vhdx", expected, size);
		} else {
			save_contents(L"change.vhd", expected, new_size);
		}
		if (!keep)
			CHECK(DeleteFileW(path));
	}
	CloseHandle(ovl.hEvent);
	free(expected);
}

/***********************************************************************
 * with file systems
 */

static int format_drive(char letter, const char *fs, const char *label)
{
	char command[MAX_PATH + 100], system[MAX_PATH];
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	DWORD code = ~0u;
	HANDLE null = CreateFileA("NUL", GENERIC_WRITE, 0, &(SECURITY_ATTRIBUTES){ sizeof(SECURITY_ATTRIBUTES), NULL, TRUE },
				  OPEN_EXISTING, 0, NULL);

	GetSystemDirectoryA(system, sizeof(system));
	sprintf(command, "%s\\format.com %c: /fs:%s /v:%s /q /y", system, letter, fs, label);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdOutput = si.hStdError = null;
	if (CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	}
	CloseHandle(null);
	return code;
}

static BOOL write_file(char letter, const char *name, const BYTE *data, DWORD size)
{
	char path[MAX_PATH];
	HANDLE file;
	DWORD done = 0;
	BOOL ret;

	sprintf(path, "%c:\\%s", letter, name);
	file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	ret = WriteFile(file, data, size, &done, NULL) && done == size;
	CloseHandle(file);
	return ret;
}

static BOOL check_file(char letter, const char *name, const BYTE *data, DWORD size)
{
	char path[MAX_PATH];
	BYTE *buffer = malloc(size + 1);
	DWORD done = 0;
	HANDLE file;
	BOOL ret;

	sprintf(path, "%c:\\%s", letter, name);
	file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (file == INVALID_HANDLE_VALUE) {
		free(buffer);
		return FALSE;
	}
	ret = ReadFile(file, buffer, size + 1, &done, NULL) && done == size && !memcmp(buffer, data, size);
	CloseHandle(file);
	free(buffer);
	return ret;
}

static BOOL create_partition(HANDLE file, ULONGLONG size, DWORD signature)
{
	union { DRIVE_LAYOUT_INFORMATION_EX info; char data[sizeof(DRIVE_LAYOUT_INFORMATION_EX) + 3 * sizeof(PARTITION_INFORMATION_EX)]; }
		layout = {{ PARTITION_STYLE_MBR, 4 }};
	PARTITION_INFORMATION_EX *part = layout.info.PartitionEntry;
	CREATE_DISK create = { PARTITION_STYLE_MBR };

	create.Mbr.Signature = layout.info.Mbr.Signature = signature;
	part->StartingOffset.QuadPart = MB;
	part->PartitionLength.QuadPart = size - MB;
	part->Mbr.PartitionType = PARTITION_IFS;
	part->RewritePartition = TRUE;
	return ioctl(file, IOCTL_DISK_CREATE_DISK, &create, sizeof(create), NULL, 0, NULL) &&
	       ioctl(file, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, &layout, sizeof(layout), NULL, 0, NULL);
}

/* the disk behind a volume or a file */
static void check_dependency(const char *path, DWORD flags, const WCHAR *file_name, const WCHAR *disk)
{
	GET_STORAGE_DEPENDENCY_FLAG query = GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES;
	STORAGE_DEPENDENCY_INFO *info = calloc(1, 4096);
	STORAGE_DEPENDENCY_INFO_TYPE_2 *entry = (STORAGE_DEPENDENCY_INFO_TYPE_2 *)((char *)info + 8);
	HANDLE handle;
	ULONG used = 0;
	DWORD ret;

	handle = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	CHECK(handle != INVALID_HANDLE_VALUE, "%s", path);
	info->Version = STORAGE_DEPENDENCY_INFO_VERSION_2;
	ret = GetStorageDependencyInformation(handle, query, 4096, info, &used);
	if (!file_name) {
		CHECK(ret == ERROR_VIRTDISK_NOT_VIRTUAL_DISK, "%#lx", ret);
	} else {
		const WCHAR *name = file_name + wcslen(file_name);

		CHECK(!ret && info->NumberEntries >= 1, "%#lx %lu", ret, info->NumberEntries);
		if (!ret && info->NumberEntries) {
			ULONG len = wcslen(entry->DependentVolumeRelativePath);

			CHECK(!_wcsicmp(entry->DependencyDeviceName, disk), "%ls", entry->DependencyDeviceName);
			CHECK(!wcsncmp(entry->HostVolumeName, L"\\\\?\\Volume{", 11), "%ls", entry->HostVolumeName);
			CHECK(!wcsncmp(entry->DependentVolumeName, L"\\\\?\\Volume{", 11), "%ls", entry->DependentVolumeName);
			CHECK(len < wcslen(file_name) && !_wcsicmp(name - len, entry->DependentVolumeRelativePath) &&
			      entry->DependentVolumeRelativePath[0] == '\\', "%ls", entry->DependentVolumeRelativePath);
			CHECK((entry->DependencyTypeFlags & flags) == flags, "%x", entry->DependencyTypeFlags);
			CHECK(entry->AncestorLevel == 1, "%lu", entry->AncestorLevel);
			CHECK(used <= 4096 && used > 8 + sizeof(*entry), "%lu", used);
		}
		ret = GetStorageDependencyInformation(handle, query, 8, info, &used);
		CHECK(ret == ERROR_INSUFFICIENT_BUFFER, "%#lx", ret);
	}
	CloseHandle(handle);
	free(info);
}

static void test_volumes(void)
{
	static const char *systems[] = { "NTFS", "FAT32", "exFAT" };
	const ULONGLONG size = 80 * MB;
	const DWORD data_size = 3000000;
	BYTE *data = malloc(data_size);
	WCHAR path[MAX_PATH], volume[64];
	char root[] = "?:\\", fs[32], label[32], letter;
	struct disk disk;
	HANDLE handle;
	DWORD ret;
	ULONG i;

	fill(data, data_size);
	for (i = 0; i < ARRAYSIZE(systems); i++) {
		swprintf(path, MAX_PATH, L"%ls\\fs%lu.%ls", dir, i, i & 1 ? L"vhd" : L"vhdx");
		if (!(handle = create_image(i & 1 ? &vhd : &vhdx, path, size, 0, 0, 0, NULL)))
			continue;
		ret = attach(handle, 0);
		CHECK(!ret, "%lu", ret);
		if (ret || !open_disk(handle, size, &disk)) {
			CloseHandle(handle);
			continue;
		}
		CHECK(create_partition(disk.file, size, 0x4c535700 + i));
		letter = wait_for_letter(disk.number, FILE_DEVICE_DISK);
		CloseHandle(disk.file);
		if (letter && check_letter(letter, disk.number, FILE_DEVICE_DISK)) {
			ret = format_drive(letter, systems[i], "VIRTUAL");
			CHECK(!ret, "%lu", ret);
			root[0] = letter;
			CHECK(GetVolumeInformationA(root, label, sizeof(label), NULL, NULL, NULL, fs, sizeof(fs)) &&
			      !_stricmp(fs, systems[i]) && !strcmp(label, "VIRTUAL"), "%s %s", fs, label);
			CHECK(write_file(letter, "data.bin", data, data_size));
			CHECK(check_file(letter, "data.bin", data, data_size));
			check_dependency(root, 0, path, disk.path);
		}
		/* with files that were written a moment ago */
		ret = DetachVirtualDisk(handle, 0, 0);
		CHECK(!ret, "%lu", ret);
		CloseHandle(handle);
		if (letter)
			CHECK(wait_letter_gone(letter));

		handle = open_image(path);
		ret = attach(handle, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY);
		CHECK(!ret, "%lu", ret);
		if (!ret && open_disk(handle, size, &disk)) {
			CloseHandle(disk.file);
			if ((letter = wait_for_letter(disk.number, FILE_DEVICE_DISK))) {
				CHECK(check_file(letter, "data.bin", data, data_size));
				CHECK(!write_file(letter, "new.txt", data, 100));
				root[0] = letter;
				check_dependency(root, DEPENDENT_DISK_FLAG_READ_ONLY, path, disk.path);
			}
			CHECK(!DetachVirtualDisk(handle, 0, 0));
			if (letter)
				CHECK(wait_letter_gone(letter));
		}

		/* no letter, but a volume */
		ret = attach(handle, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
		CHECK(!ret, "%lu", ret);
		if (!ret && open_disk(handle, size, &disk)) {
			CloseHandle(disk.file);
			Sleep(1000);
			CHECK(!find_letter(disk.number, FILE_DEVICE_DISK));
			(void)volume;
		}
		CloseHandle(handle);
		if (!keep)
			CHECK(DeleteFileW(path));
	}
	check_dependency("C:\\", 0, NULL, NULL);
	free(data);
}

static void test_iso(void)
{
	BYTE *contents = create_iso(), sector[2048];
	const WCHAR *path = image(L"disc.iso");
	WCHAR all[2048], *p;
	GET_VIRTUAL_DISK_INFO info;
	struct disk disk;
	char root[] = "?:\\", label[32], fs[32], letter;
	HANDLE file, handle;
	DWORD ret, done;
	ULONG size;

	file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK(WriteFile(file, contents, ISO_SECTORS * 2048, &done, NULL) && done == ISO_SECTORS * 2048);
	CloseHandle(file);

	ret = OpenVirtualDisk((VIRTUAL_STORAGE_TYPE *)&iso, path, VIRTUAL_DISK_ACCESS_READ, 0, NULL, &handle);
	CHECK(!ret, "%lu", ret);
	if (ret)
		return;
	ret = get_info(handle, GET_VIRTUAL_DISK_INFO_SIZE, &info);
	CHECK(!ret && info.Size.VirtualSize == ISO_SECTORS * 2048 && info.Size.SectorSize == 2048, "%lu %llu %lu", ret,
	      info.Size.VirtualSize, info.Size.SectorSize);
	ret = attach(handle, 0);
	CHECK(ret == ERROR_ACCESS_DENIED || ret == ERROR_INVALID_PARAMETER || ret == ERROR_WRITE_PROTECT, "%lu", ret);
	ret = attach(handle, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY);
	CHECK(!ret, "%lu", ret);
	if (!ret && open_disk(handle, ISO_SECTORS * 2048, &disk)) {
		CHECK(!_wcsnicmp(disk.path, L"\\\\.\\CDROM", 9), "%ls", disk.path);
		CHECK(transfer(disk.file, 100 * 2048, sector, 2048, FALSE) && !memcmp(sector, contents + 100 * 2048, 2048));
		CloseHandle(disk.file);

		size = sizeof(all);
		ret = GetAllAttachedVirtualDiskPhysicalPaths(&size, all);
		CHECK(!ret, "%lu", ret);
		for (p = all; !ret && *p && _wcsicmp(p, disk.path); p += wcslen(p) + 1)
			;
		CHECK(!ret && *p, "%ls isn't listed", disk.path);

		if ((letter = wait_for_letter(disk.number, FILE_DEVICE_CD_ROM))) {
			root[0] = letter;
			CHECK(GetDriveTypeA(root) == DRIVE_CDROM, "%u", GetDriveTypeA(root));
			CHECK(GetVolumeInformationA(root, label, sizeof(label), NULL, NULL, NULL, fs, sizeof(fs)) &&
			      !strcmp(label, ISO_LABEL) && !strcmp(fs, "CDFS"), "%s %s", label, fs);
			CHECK(check_file(letter, ISO_FILE, (BYTE *)ISO_TEXT, strlen(ISO_TEXT)));
			check_dependency(root, DEPENDENT_DISK_FLAG_READ_ONLY, path, disk.path);

			/* ejecting the disc detaches it */
			file = CreateFileA((char[]){ '\\', '\\', '.', '\\', letter, ':', 0 }, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
					   NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
			CHECK(ioctl(file, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0, NULL, 0, NULL));
			CloseHandle(file);
			CHECK(wait_letter_gone(letter));
			ret = DetachVirtualDisk(handle, 0, 0);
			CHECK(ret == ERROR_NOT_FOUND, "%lu", ret);
		}
	}
	CloseHandle(handle);
	CHECK(DeleteFileW(path));
	free(contents);
}

/***********************************************************************
 * lifetime
 */

/* disks without OVERLAPPED have a position like files */
static void test_position(void)
{
	const ULONGLONG size = 8 * MB;
	LARGE_INTEGER pos = {{ 0 }}, zero = {{ 0 }};
	WCHAR path[MAX_PATH];
	struct disk disk;
	HANDLE handle, file;
	DWORD done, i;
	BYTE *data;

	wcscpy(path, image(L"position.vhd"));
	if (!(handle = create_image(&vhd, path, size, 0, 0, 0, NULL)))
		return;
	CHECK(!attach(handle, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER));
	if (!open_disk(handle, size, &disk)) {
		CloseHandle(handle);
		return;
	}
	data = VirtualAlloc(NULL, 65536, MEM_COMMIT, PAGE_READWRITE);
	file = CreateFileW(disk.path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	for (i = 0; i < 16; i++) {
		memset(data, i + 1, 4096);
		CHECK(WriteFile(file, data, 4096, &done, NULL) && done == 4096, "%lu: %lu", i, done);
	}
	pos.QuadPart = -1;
	CHECK(SetFilePointerEx(file, zero, &pos, FILE_CURRENT) && pos.QuadPart == 65536, "%lld", pos.QuadPart);
	for (i = 0; i < 16; i += 3) {
		pos.QuadPart = i * 4096;
		CHECK(SetFilePointerEx(file, pos, NULL, FILE_BEGIN));
		CHECK(ReadFile(file, data, 512, &done, NULL) && done == 512 && data[0] == i + 1 && data[511] == i + 1, "%lu: %u", i, data[0]);
		pos.QuadPart = 4096;
		CHECK(SetFilePointerEx(file, pos, &pos, FILE_CURRENT) && pos.QuadPart == i * 4096 + 512 + 4096, "%lld", pos.QuadPart);
		CHECK(ReadFile(file, data, 512, &done, NULL) && done == 512 && data[0] == (i + 1) % 16 + (i < 15), "%lu: %u", i, data[0]);
	}
	/* the end is the end */
	pos.QuadPart = size - 4096;
	CHECK(SetFilePointerEx(file, pos, NULL, FILE_BEGIN));
	memset(data, 99, 4096);
	CHECK(WriteFile(file, data, 4096, &done, NULL) && done == 4096, "%lu", done);
	pos.QuadPart = 0;
	CHECK(SetFilePointerEx(file, zero, &pos, FILE_CURRENT) && pos.QuadPart == size, "%lld", pos.QuadPart);
	CHECK(!WriteFile(file, data, 4096, &done, NULL));
	CHECK(SetFilePointerEx(file, zero, &pos, FILE_CURRENT) && pos.QuadPart == size, "%lld", pos.QuadPart);
	/* an offset sets it too */
	CHECK(transfer(file, 8192, data, 4096, FALSE) && data[0] == 3, "%u", data[0]);
	CHECK(ReadFile(file, data, 4096, &done, NULL) && done == 4096 && data[0] == 4, "%u", data[0]);
	/* others have their own */
	CHECK(transfer(disk.file, 0, data, 4096, FALSE) && data[0] == 1, "%u", data[0]);
	CHECK(ReadFile(file, data, 4096, &done, NULL) && done == 4096 && data[0] == 5, "%u", data[0]);
	CloseHandle(file);
	CloseHandle(disk.file);
	VirtualFree(data, 0, MEM_RELEASE);
	CloseHandle(handle);
	CHECK(DeleteFileW(path));
}

static DWORD create_child(const VIRTUAL_STORAGE_TYPE *type, const WCHAR *path, const WCHAR *parent, HANDLE *handle)
{
	struct create_params param = { CREATE_VIRTUAL_DISK_VERSION_2 };

	*handle = NULL;
	param.Version2.ParentPath = parent;
	return create_disk(type, path, VIRTUAL_DISK_ACCESS_NONE, 0, &param, handle);
}

static void set_access(const WCHAR *path, const WCHAR *sddl)
{
	PSECURITY_DESCRIPTOR sd;

	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL), "%lu", GetLastError());
	CHECK(SetFileSecurityW(path, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sd), "%lu", GetLastError());
	LocalFree(sd);
}

/* The driver must not open files that the program can't. Only a file system of Windows has rights for that, and the one
 * for them is in an image. */
static void test_access(void)
{
	const ULONGLONG size = 80 * MB, inner_size = 8 * MB;
	HANDLE handle, inner, other;
	WCHAR path[MAX_PATH], name[MAX_PATH], child[MAX_PATH];
	struct disk disk, inner_disk;
	char letter;
	DWORD ret;

	wcscpy(path, image(L"outer.vhdx"));
	if (!(handle = create_image(&vhdx, path, size, 0, 0, 0, NULL)))
		return;
	ret = attach(handle, 0);
	CHECK(!ret, "%lu", ret);
	if (ret || !open_disk(handle, size, &disk)) {
		CloseHandle(handle);
		return;
	}
	CHECK(create_partition(disk.file, size, 0x4c535780));
	letter = wait_for_letter(disk.number, FILE_DEVICE_DISK);
	CloseHandle(disk.file);
	if (letter && check_letter(letter, disk.number, FILE_DEVICE_DISK) && !format_drive(letter, "NTFS", "OUTER")) {
		swprintf(name, MAX_PATH, L"%hc:\\inner.vhdx", letter);
		swprintf(child, MAX_PATH, L"%hc:\\child.vhdx", letter);

		/* an image in an image */
		if ((inner = create_image(&vhdx, name, inner_size, 0, 0, 0, NULL))) {
			ret = attach(inner, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
			CHECK(!ret, "%lu", ret);
			if (open_disk(inner, inner_size, &inner_disk))
				CloseHandle(inner_disk.file);

			set_access(name, L"D:P(A;;GR;;;WD)");
			/* the one that's open stays so */
			ret = open_image_flags(name, VIRTUAL_DISK_ACCESS_ALL, 0, &other);
			CHECK(ret == ERROR_ACCESS_DENIED, "%lu", ret);
			ret = open_image_flags(name, VIRTUAL_DISK_ACCESS_GET_INFO, 0, &other);
			CHECK(!ret, "%lu", ret);
			if (!ret)
				CloseHandle(other);
			ret = DetachVirtualDisk(inner, 0, 0);
			CHECK(!ret, "%lu", ret);
			CloseHandle(inner);

			ret = open_image_flags(name, VIRTUAL_DISK_ACCESS_ALL, 0, &other);
			CHECK(ret == ERROR_ACCESS_DENIED, "%lu", ret);
			ret = open_image_flags(name, VIRTUAL_DISK_ACCESS_READ, 0, &other);
			CHECK(!ret, "%lu", ret);
			if (!ret) {
				ret = attach(other, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY | ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
				CHECK(!ret, "%lu", ret);
				CloseHandle(other);
			}

			set_access(name, L"D:P(A;;FA;;;SY)");
			CHECK(CreateFileW(name, GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE &&
			      GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
			ret = open_image_flags(name, VIRTUAL_DISK_ACCESS_READ, 0, &other);
			CHECK(ret == ERROR_ACCESS_DENIED, "%lu", ret);
			ret = create_child(&vhdx, child, name, &other);
			CHECK(ret == ERROR_ACCESS_DENIED, "%lu", ret);
			CHECK(GetFileAttributesW(child) == INVALID_FILE_ATTRIBUTES);
			set_access(name, L"D:P(A;;FA;;;WD)");
			ret = create_child(&vhdx, child, name, &other);
			CHECK(!ret, "%lu", ret);
			if (!ret)
				CloseHandle(other);
		}
	}
	ret = DetachVirtualDisk(handle, 0, 0);
	CHECK(!ret, "%lu", ret);
	CloseHandle(handle);
	CHECK(DeleteFileW(path));
}

static void test_lifetime(void)
{
	const ULONGLONG size = 8 * MB;
	WCHAR path[MAX_PATH];
	HANDLE handle, handle2;
	struct disk disk;
	double start;
	DWORD ret;
	ULONG i;

	wcscpy(path, image(L"life.vhd"));
	if (!(handle = create_image(&vhd, path, size, 0, 0, 0, NULL)))
		return;
	/* two handles, one disk */
	ret = open_image_flags(path, VIRTUAL_DISK_ACCESS_ALL, 0, &handle2);
	CHECK(!ret, "%lu", ret);
	ret = attach(handle, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
	CHECK(!ret, "%lu", ret);
	if (open_disk(handle2, size, &disk))
		CloseHandle(disk.file);
	CloseHandle(handle2);
	CHECK(open_disk(handle, size, &disk));
	CloseHandle(disk.file);
	CloseHandle(handle);
	CHECK(CreateFileW(disk.path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE);

	/* stays until somebody detaches it */
	if (!(handle = open_image(path)))
		return;
	ret = attach(handle, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER | ATTACH_VIRTUAL_DISK_FLAG_PERMANENT_LIFETIME);
	CHECK(!ret, "%lu", ret);
	CloseHandle(handle);
	ret = open_image_flags(path, VIRTUAL_DISK_ACCESS_DETACH | VIRTUAL_DISK_ACCESS_GET_INFO, 0, &handle);
	CHECK(!ret, "%lu", ret);
	if (open_disk(handle, size, &disk))
		CloseHandle(disk.file);
	CHECK(!DeleteFileW(path) && GetLastError() == ERROR_SHARING_VIOLATION);
	ret = DetachVirtualDisk(handle, 0, 0);
	CHECK(!ret, "%lu", ret);
	CloseHandle(handle);

	/* a program that keeps the disk open doesn't stop it */
	if (!(handle = open_image(path)))
		return;
	CHECK(!attach(handle, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER));
	if (open_disk(handle, size, &disk)) {
		BYTE *sector = VirtualAlloc(NULL, 4096, MEM_COMMIT, PAGE_READWRITE);

		ret = DetachVirtualDisk(handle, 0, 0);
		CHECK(!ret, "%lu", ret);
		CHECK(!transfer(disk.file, 0, sector, 4096, FALSE));
		CloseHandle(disk.file);
		VirtualFree(sector, 0, MEM_RELEASE);
	}

	start = seconds();
	for (i = 0; i < 20; i++) {
		ret = attach(handle, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
		CHECK(!ret, "%lu: %lu", i, ret);
		ret = DetachVirtualDisk(handle, 0, 0);
		CHECK(!ret, "%lu: %lu", i, ret);
	}
	printf("attached and detached in %.0f ms\n", (seconds() - start) * 1000 / 20);
	CloseHandle(handle);
	CHECK(DeleteFileW(path));
}

static DWORD WINAPI rescan_thread(void *arg)
{
	HANDLE file = arg;

	/* until the disk is gone */
	while (ioctl(file, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, NULL))
		;
	return 0;
}

/* goes away while the system still looks for the volumes */
static void test_changing(void)
{
	const ULONGLONG size = 16 * MB;
	SET_DISK_ATTRIBUTES attributes = { sizeof(attributes) };
	WCHAR path[MAX_PATH];
	struct disk disk;
	HANDLE handle, thread;
	DWORD ret;
	ULONG i;

	wcscpy(path, image(L"changing.vhdx"));
	if (!(handle = create_image(&vhdx, path, size, 0, 0, 0, NULL)))
		return;
	CHECK(!attach(handle, ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER));
	if (open_disk(handle, size, &disk)) {
		CHECK(create_partition(disk.file, size, 0x4c535710));
		CloseHandle(disk.file);
	}
	CHECK(!DetachVirtualDisk(handle, 0, 0));

	attributes.AttributesMask = DISK_ATTRIBUTE_OFFLINE;
	for (i = 0; i < 30; i++) {
		ret = attach(handle, i % 3 ? 0 : ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
		CHECK(!ret, "%lu: %lu", i, ret);
		if (ret || !open_disk(handle, size, &disk))
			break;
		thread = NULL;
		if (i & 1) {
			thread = CreateThread(NULL, 0, rescan_thread, disk.file, 0, NULL);
			Sleep(i);
		} else {
			attributes.Attributes = DISK_ATTRIBUTE_OFFLINE;
			CHECK(ioctl(disk.file, IOCTL_DISK_SET_DISK_ATTRIBUTES, &attributes, sizeof(attributes), NULL, 0, NULL));
			attributes.Attributes = 0;
			CHECK(ioctl(disk.file, IOCTL_DISK_SET_DISK_ATTRIBUTES, &attributes, sizeof(attributes), NULL, 0, NULL));
		}
		ret = DetachVirtualDisk(handle, 0, 0);
		CHECK(!ret, "%lu: %lu", i, ret);
		if (thread) {
			ret = WaitForSingleObject(thread, 20000);
			CHECK(!ret, "%lu: %lu", i, ret);
			CloseHandle(thread);
		}
		CloseHandle(disk.file);
	}
	CloseHandle(handle);
	CHECK(DeleteFileW(path));
}

/***********************************************************************
 * the shell
 */

static BOOL shell_verb(const WCHAR *path, const WCHAR *verb)
{
	SHELLEXECUTEINFOW info = { sizeof(info), SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI };
	DWORD code = 1;

	info.lpVerb = verb;
	info.lpFile = path;
	info.nShow = SW_SHOWNORMAL;
	if (!ShellExecuteExW(&info) || !info.hProcess)
		return FALSE;
	if (WaitForSingleObject(info.hProcess, 30000))
		TerminateProcess(info.hProcess, 1);
	GetExitCodeProcess(info.hProcess, &code);
	CloseHandle(info.hProcess);
	return !code;
}

struct explorer {
	char letter;
	HWND window;
};

static BOOL CALLBACK find_explorer(HWND window, LPARAM param)
{
	struct explorer *find = (struct explorer *)param;
	char class[64], title[256], drive[] = { find->letter, ':', 0 };

	if (!GetClassNameA(window, class, sizeof(class)) || !IsWindowVisible(window) || !GetWindowTextA(window, title, sizeof(title)))
		return TRUE;
	if (_stricmp(class, "ExploreWClass") && _stricmp(class, "ExplorerWClass") && _stricmp(class, "CabinetWClass"))
		return TRUE;
	if (!strstr(title, drive) && !strstr(title, ISO_LABEL) && !strstr(title, "DOUBLE"))
		return TRUE;
	find->window = window;
	return FALSE;
}

/* a double click shows the files, "unmount" of the menu takes the disk away */
static void test_shell(void)
{
	const ULONGLONG size = 40 * MB;
	BYTE *contents = create_iso();
	struct explorer find;
	struct disk disk;
	WCHAR path[MAX_PATH];
	HANDLE file, handle;
	DWORD ret, done;
	char letter;
	int i, j;

	for (i = 0; i < 2; i++) {
		DWORD type = i ? FILE_DEVICE_DISK : FILE_DEVICE_CD_ROM;

		wcscpy(path, image(i ? L"double click.vhdx" : L"double click.iso"));
		if (!i) {
			file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
			CHECK(WriteFile(file, contents, ISO_SECTORS * 2048, &done, NULL) && done == ISO_SECTORS * 2048);
			CloseHandle(file);
		} else {
			if (!(handle = create_image(&vhdx, path, size, 0, 0, 0, NULL)))
				break;
			CHECK(!attach(handle, 0));
			if (open_disk(handle, size, &disk)) {
				CHECK(create_partition(disk.file, size, 0x4c535711));
				CloseHandle(disk.file);
				letter = wait_for_letter(disk.number, FILE_DEVICE_DISK);
				if (letter && check_letter(letter, disk.number, FILE_DEVICE_DISK))
					CHECK(!format_drive(letter, "NTFS", "DOUBLE"));
			}
			CloseHandle(handle);
		}

		CHECK(shell_verb(path, NULL), "%ls", path);
		ret = open_image_flags(path, VIRTUAL_DISK_ACCESS_GET_INFO | VIRTUAL_DISK_ACCESS_DETACH, 0, &handle);
		CHECK(!ret, "%lu", ret);
		if (!ret && open_disk(handle, i ? size : ISO_SECTORS * 2048, &disk)) {
			CloseHandle(disk.file);
			CHECK((letter = find_letter(disk.number, type)));
			find.letter = letter;
			find.window = NULL;
			for (j = 0; j < 100 && !find.window; j++) {
				EnumWindows(find_explorer, (LPARAM)&find);
				if (!find.window)
					Sleep(100);
			}
			CHECK(find.window != NULL, "no window for drive %c", letter);
			if (find.window)
				PostMessageA(find.window, WM_CLOSE, 0, 0);
			CHECK(shell_verb(path, L"unmount"));
			CHECK(letter && wait_letter_gone(letter));
			CHECK(DetachVirtualDisk(handle, 0, 0) == ERROR_NOT_FOUND);
		}
		CloseHandle(handle);
		CHECK(DeleteFileW(path), "%lu", GetLastError());
	}
	free(contents);
}

int main(int argc, char **argv)
{
	WCHAR temp[MAX_PATH];

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1) {
		MultiByteToWideChar(CP_ACP, 0, argv[1], -1, dir, MAX_PATH);
		keep = TRUE;
	} else {
		GetTempPathW(MAX_PATH, temp);
		GetLongPathNameW(temp, temp, MAX_PATH);
		swprintf(dir, MAX_PATH, L"%lsvdisk%lx", temp, GetTickCount() ^ GetCurrentProcessId() << 20);
	}
	CreateDirectoryW(dir, NULL);

	RUN(test_parameters);
	RUN(test_info);
	RUN(test_contents);
	RUN(test_differencing);
	RUN(test_changes);
	RUN(test_position);
	RUN(test_volumes);
	RUN(test_iso);
	RUN(test_access);
	RUN(test_lifetime);
	RUN(test_changing);
	RUN(test_shell);
	if (!keep)
		CHECK(RemoveDirectoryW(dir));
	return finish("vdisk");
}
