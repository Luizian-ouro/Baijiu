/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * What programs do with files, on a directory or a drive that is given as the
 * argument.  It is meant for the drives of file system drivers (WinFsp, Dokan),
 * but works on any other one, too.
 */
#include "wintest.h"
#include <winioctl.h>
#include <winnetwk.h>
#include <process.h>
#include <psapi.h>
#include <sddl.h>

static WCHAR root[MAX_PATH];     /* with a backslash at the end */
static WCHAR base[MAX_PATH];     /* our directory there */
static WCHAR self[MAX_PATH];
static BOOL case_sensitive;       /* some file systems are */
static BOOL is_fat;
static BOOL winbtrfs;             /* these don't come from us but from that driver, see its source: */
static BOOL dokan;                /* that driver does a few things differently */

static const WCHAR *path(const WCHAR *name)
{
	static __thread WCHAR buffers[8][MAX_PATH];
	static __thread unsigned next;
	WCHAR *ret = buffers[next++ & 7];

	swprintf(ret, MAX_PATH, L"%ls%ls", base, name);
	return ret;
}

static HANDLE open_file(const WCHAR *name, DWORD access, DWORD disposition, DWORD flags)
{
	return CreateFileW(path(name), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			   NULL, disposition, flags, NULL);
}

static BOOL write_file(const WCHAR *name, const void *data, DWORD size)
{
	HANDLE file = open_file(name, GENERIC_WRITE, CREATE_ALWAYS, 0);
	DWORD done = 0;
	BOOL ret;

	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	ret = WriteFile(file, data, size, &done, NULL) && done == size;
	return CloseHandle(file) && ret;
}

static DWORD read_file(const WCHAR *name, void *data, DWORD size)
{
	HANDLE file = open_file(name, GENERIC_READ, OPEN_EXISTING, 0);
	DWORD done = 0;

	if (file == INVALID_HANDLE_VALUE)
		return ~0u;
	if (!ReadFile(file, data, size, &done, NULL))
		done = ~0u;
	CloseHandle(file);
	return done;
}

static void fill(BYTE *data, DWORD size, DWORD seed)
{
	DWORD i;

	for (i = 0; i < size; i++)
		data[i] = (i * 7 + (i >> 8) * 13 + (i >> 16) + seed) & 0xff;
}

static DWORD first_difference(const BYTE *a, const BYTE *b, DWORD size)
{
	DWORD i;

	for (i = 0; i < size; i++)
		if (a[i] != b[i])
			break;
	return i;
}

static void test_volume(void)
{
	WCHAR label[MAX_PATH], fs[MAX_PATH], name[MAX_PATH];
	ULARGE_INTEGER avail, total, unused;
	DWORD serial, max_len = 0, flags = 0, spc, bps, clusters, all;
	UINT type;

	label[0] = fs[0] = 0;
	CHECK(GetVolumeInformationW(root, label, MAX_PATH, &serial, &max_len, &flags, fs, MAX_PATH));
	CHECK(fs[0], "no file system name");
	is_fat = !wcsncmp(fs, L"FAT", 3);
	/* it says "NTFS" to 32-bit programs, but NTFS can't share blocks between files */
	winbtrfs = !wcscmp(fs, L"Btrfs") || (!wcscmp(fs, L"NTFS") && (flags & 0x08000000));
	CHECK(max_len >= 255, "%lu", max_len);
	CHECK((flags & FILE_CASE_PRESERVED_NAMES) || dokan, "flags %#lx", flags);
	printf("     %ls: label \"%ls\", file system %ls, serial %08lx, flags %#lx\n", root, label, fs, serial, flags);

	CHECK(GetDiskFreeSpaceExW(root, &avail, &total, &unused));
	CHECK(total.QuadPart && avail.QuadPart <= total.QuadPart);
	CHECK(GetDiskFreeSpaceW(root, &spc, &bps, &clusters, &all));
	CHECK(spc && bps && all);

	type = GetDriveTypeW(root);
	CHECK(type != DRIVE_NO_ROOT_DIR && type != DRIVE_UNKNOWN, "type %u", type);
	if (root[1] == ':' && !root[3])
		CHECK(GetLogicalDrives() & (1u << ((root[0] | 0x20) - 'a')), "%#lx", GetLogicalDrives());

	CHECK(GetVolumePathNameW(path(L"some\\file"), name, MAX_PATH));
	if (root[1] == ':' && !root[3])
		CHECK(!lstrcmpiW(name, root), "%ls", name);
	CHECK(GetFileAttributesW(root) != INVALID_FILE_ATTRIBUTES);
	CHECK(GetFileAttributesW(root) & FILE_ATTRIBUTE_DIRECTORY);
}

static void test_create(void)
{
	static const struct { DWORD disposition, error; BOOL ok; } missing[] =
	{
		{ OPEN_EXISTING, ERROR_FILE_NOT_FOUND, FALSE },
		{ TRUNCATE_EXISTING, ERROR_FILE_NOT_FOUND, FALSE },
		{ CREATE_NEW, 0, TRUE },
		{ CREATE_ALWAYS, 0, TRUE },
		{ OPEN_ALWAYS, 0, TRUE },
	}, existing[] =
	{
		{ OPEN_EXISTING, 0, TRUE },
		{ TRUNCATE_EXISTING, 0, TRUE },
		{ CREATE_NEW, ERROR_FILE_EXISTS, FALSE },
		{ CREATE_ALWAYS, ERROR_ALREADY_EXISTS, TRUE },
		{ OPEN_ALWAYS, ERROR_ALREADY_EXISTS, TRUE },
	};
	HANDLE file, second;
	char buffer[16];
	DWORD i, error;

	for (i = 0; i < ARRAYSIZE(missing); i++) {
		SetLastError(0xdeadbeef);
		file = open_file(L"create", GENERIC_READ | GENERIC_WRITE, missing[i].disposition, 0);
		error = GetLastError();
		CHECK((file != INVALID_HANDLE_VALUE) == missing[i].ok && error == missing[i].error,
		      "missing %lu: %p %lu", i, file, error);
		if (file == INVALID_HANDLE_VALUE)
			continue;
		CloseHandle(file);
		CHECK(DeleteFileW(path(L"create")));
	}
	for (i = 0; i < ARRAYSIZE(existing); i++) {
		CHECK(write_file(L"create", "content", 7));
		SetLastError(0xdeadbeef);
		file = open_file(L"create", GENERIC_READ | GENERIC_WRITE, existing[i].disposition, 0);
		error = GetLastError();
		CHECK((file != INVALID_HANDLE_VALUE) == existing[i].ok && (error == existing[i].error || error == 0xdeadbeef),
		      "existing %lu: %p %lu", i, file, error);
		if (file == INVALID_HANDLE_VALUE)
			continue;
		CHECK(GetFileSize(file, NULL) ==
		      (existing[i].disposition == OPEN_EXISTING || existing[i].disposition == OPEN_ALWAYS ? 7 : 0),
		      "existing %lu: size %lu", i, GetFileSize(file, NULL));
		CloseHandle(file);
	}

	SetLastError(0);
	CHECK(open_file(L"nothing\\file", GENERIC_READ, OPEN_EXISTING, 0) == INVALID_HANDLE_VALUE);
	/* the file system decides whether it tells the difference */
	CHECK(GetLastError() == ERROR_PATH_NOT_FOUND || GetLastError() == ERROR_FILE_NOT_FOUND);
	CHECK(GetFileAttributesW(path(L"nothing")) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND);

	/* sharing */
	file = CreateFileW(path(L"create"), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	second = CreateFileW(path(L"create"), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(second != INVALID_HANDLE_VALUE);
	CloseHandle(second);
	SetLastError(0);
	second = open_file(L"create", GENERIC_WRITE, OPEN_EXISTING, 0);
	CHECK(second == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION);
	SetLastError(0);
	CHECK(!DeleteFileW(path(L"create")) && GetLastError() == ERROR_SHARING_VIOLATION);
	CloseHandle(file);

	/* the access that a handle was opened with */
	CHECK(write_file(L"create", "content", 7));
	file = open_file(L"create", GENERIC_READ, OPEN_EXISTING, 0);
	SetLastError(0);
	CHECK(!WriteFile(file, "x", 1, &i, NULL) && GetLastError() == ERROR_ACCESS_DENIED);
	CloseHandle(file);
	file = open_file(L"create", GENERIC_WRITE, OPEN_EXISTING, 0);
	SetLastError(0);
	CHECK(!ReadFile(file, buffer, 1, &i, NULL) && GetLastError() == ERROR_ACCESS_DENIED);
	CloseHandle(file);

	file = open_file(L"temporary", GENERIC_WRITE | DELETE, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(GetFileAttributesW(path(L"temporary")) != INVALID_FILE_ATTRIBUTES);
	CloseHandle(file);
	CHECK(GetFileAttributesW(path(L"temporary")) == INVALID_FILE_ATTRIBUTES);

	CHECK(DeleteFileW(path(L"create")));
	SetLastError(0);
	CHECK(!DeleteFileW(path(L"create")) && GetLastError() == ERROR_FILE_NOT_FOUND);
}

static void test_read_write(void)
{
	static const DWORD sizes[] = { 1, 100, 4095, 4096, 4097, 65535, 65536, 65537, 100001, 262144, 1048576 + 17 };
	const DWORD max = 1048576 + 17;
	BYTE *data = malloc(max), *back = malloc(max + 16);
	LARGE_INTEGER pos, size;
	DWORD i, done, diff;
	HANDLE file;

	for (i = 0; i < ARRAYSIZE(sizes); i++) {
		fill(data, sizes[i], i);
		CHECK(write_file(L"data", data, sizes[i]), "size %lu", sizes[i]);
		memset(back, 0xcc, max + 16);
		done = read_file(L"data", back, max + 16);
		CHECK(done == sizes[i], "size %lu: read %lu", sizes[i], done);
		diff = first_difference(data, back, sizes[i]);
		CHECK(diff == sizes[i], "size %lu: different at %lu", sizes[i], diff);
		CHECK(back[sizes[i]] == 0xcc, "size %lu: more than that", sizes[i]);
	}

	/* a file position */
	file = open_file(L"data", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(GetFileSizeEx(file, &size) && size.QuadPart == max);
	for (i = 0; i < 20; i++) {
		DWORD where = (i * 54321) % (max - 1000);

		CHECK(SetFilePointer(file, where, NULL, FILE_BEGIN) == where);
		CHECK(ReadFile(file, back, 1000, &done, NULL) && done == 1000);
		CHECK(!memcmp(back, data + where, 1000), "at %lu", where);
		CHECK(SetFilePointer(file, 0, NULL, FILE_CURRENT) == where + 1000);
		CHECK(SetFilePointer(file, -500, NULL, FILE_CURRENT) == where + 500);
		memset(data + where + 500, i, 100);
		CHECK(WriteFile(file, data + where + 500, 100, &done, NULL) && done == 100);
		CHECK(SetFilePointer(file, 0, NULL, FILE_CURRENT) == where + 600);
	}
	CHECK(SetFilePointer(file, 0, NULL, FILE_BEGIN) == 0);
	CHECK(ReadFile(file, back, max + 16, &done, NULL) && done == max);
	diff = first_difference(data, back, max);
	CHECK(diff == max, "different at %lu", diff);
	CHECK(ReadFile(file, back, 16, &done, NULL) && !done);

	/* with an offset, which moves the position, too */
	{
		OVERLAPPED ov = { .Offset = 12345 };

		CHECK(ReadFile(file, back, 100, &done, &ov) && done == 100 && !memcmp(back, data + 12345, 100));
		CHECK(SetFilePointer(file, 0, NULL, FILE_CURRENT) == 12445);
		ov.Offset = max;
		SetLastError(0);
		CHECK(!ReadFile(file, back, 100, &done, &ov) && GetLastError() == ERROR_HANDLE_EOF);
	}

	/* the size */
	CHECK(SetFilePointer(file, 5000, NULL, FILE_BEGIN) == 5000 && SetEndOfFile(file));
	CHECK(GetFileSize(file, NULL) == 5000);
	pos.QuadPart = 200000;
	CHECK(SetFilePointerEx(file, pos, NULL, FILE_BEGIN) && WriteFile(file, "end", 3, &done, NULL) && done == 3);
	CHECK(GetFileSize(file, NULL) == 200003);
	CHECK(SetFilePointer(file, 0, NULL, FILE_BEGIN) == 0);
	CHECK(ReadFile(file, back, max, &done, NULL) && done == 200003, "%lu", done);
	CHECK(!memcmp(back, data, 5000) && !memcmp(back + 200000, "end", 3));
	for (i = 5000; i < 200000 && !back[i]; i++)
		;
	CHECK(i == 200000, "not zero at %lu", i);
	CHECK(FlushFileBuffers(file));
	CloseHandle(file);

	/* appending */
	CHECK(write_file(L"data", "one", 3));
	file = open_file(L"data", FILE_APPEND_DATA | SYNCHRONIZE, OPEN_EXISTING, 0);
	CHECK(WriteFile(file, "two", 3, &done, NULL) && done == 3);
	CHECK(SetFilePointer(file, 0, NULL, FILE_BEGIN) == 0);
	CHECK(WriteFile(file, "three", 5, &done, NULL) && done == 5);
	CloseHandle(file);
	CHECK(read_file(L"data", back, 100) == 11 && !memcmp(back, "onetwothree", 11), "%.11s", back);

	/* buffers of the disk */
	{
		BYTE *aligned = VirtualAlloc(NULL, 0x20000, MEM_COMMIT, PAGE_READWRITE);

		file = open_file(L"data", GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS,
				 FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH);
		CHECK(file != INVALID_HANDLE_VALUE);
		fill(aligned, 0x20000, 5);
		CHECK(WriteFile(file, aligned, 0x20000, &done, NULL) && done == 0x20000);
		CHECK(SetFilePointer(file, 0x8000, NULL, FILE_BEGIN) == 0x8000);
		memset(aligned, 0, 0x20000);
		CHECK(ReadFile(file, aligned, 0x10000, &done, NULL) && done == 0x10000);
		fill(data, 0x20000, 5);
		CHECK(!memcmp(aligned, data + 0x8000, 0x10000));
		CloseHandle(file);
		VirtualFree(aligned, 0, MEM_RELEASE);
	}
	CHECK(DeleteFileW(path(L"data")));
	free(data);
	free(back);
}

static LONG apc_count;

static void CALLBACK io_apc(DWORD error, DWORD size, OVERLAPPED *ov)
{
	if (!error && size == 1000)
		InterlockedIncrement(&apc_count);
}

static void test_overlapped(void)
{
	enum { COUNT = 16, SIZE = 10000 };
	BYTE *data = malloc(COUNT * SIZE), *back = calloc(COUNT, SIZE);
	OVERLAPPED ov[COUNT], *ret;
	HANDLE file, port;
	DWORD done, i;
	ULONG_PTR key;

	fill(data, COUNT * SIZE, 3);
	file = open_file(L"async", GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS, FILE_FLAG_OVERLAPPED);
	CHECK(file != INVALID_HANDLE_VALUE);
	memset(ov, 0, sizeof(ov));
	for (i = 0; i < COUNT; i++) {
		ov[i].Offset = i * SIZE;
		ov[i].hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
		CHECK(WriteFile(file, data + i * SIZE, SIZE, NULL, &ov[i]) || GetLastError() == ERROR_IO_PENDING);
	}
	for (i = 0; i < COUNT; i++)
		CHECK(GetOverlappedResult(file, &ov[i], &done, TRUE) && done == SIZE, "write %lu: %lu", i, done);
	for (i = 0; i < COUNT; i++) {
		ResetEvent(ov[i].hEvent);
		CHECK(ReadFile(file, back + i * SIZE, SIZE, NULL, &ov[i]) || GetLastError() == ERROR_IO_PENDING);
	}
	for (i = 0; i < COUNT; i++) {
		CHECK(GetOverlappedResult(file, &ov[i], &done, TRUE) && done == SIZE, "read %lu: %lu", i, done);
		CloseHandle(ov[i].hEvent);
	}
	CHECK(!memcmp(data, back, COUNT * SIZE));

	/* the end of the file */
	memset(&ov[0], 0, sizeof(ov[0]));
	ov[0].Offset = COUNT * SIZE - 10;
	ov[0].hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	CHECK(ReadFile(file, back, 100, NULL, &ov[0]) || GetLastError() == ERROR_IO_PENDING);
	CHECK(GetOverlappedResult(file, &ov[0], &done, TRUE) && done == 10, "%lu", done);
	ov[0].Offset = COUNT * SIZE;
	SetLastError(0);
	CHECK(!ReadFile(file, back, 100, NULL, &ov[0]));
	if (GetLastError() == ERROR_IO_PENDING)
		CHECK(!GetOverlappedResult(file, &ov[0], &done, TRUE));
	CHECK(GetLastError() == ERROR_HANDLE_EOF);
	CloseHandle(ov[0].hEvent);

	/* completion routines */
	memset(ov, 0, sizeof(ov));
	apc_count = 0;
	for (i = 0; i < 4; i++) {
		ov[i].Offset = i * 1000;
		CHECK(ReadFileEx(file, back, 1000, &ov[i], io_apc));
	}
	for (i = 0; i < 40 && apc_count < 4; i++)
		SleepEx(100, TRUE);
	CHECK(apc_count == 4, "%ld", apc_count);
	CloseHandle(file);

	/* a port */
	file = open_file(L"async", GENERIC_READ, OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
	port = CreateIoCompletionPort(file, NULL, 77, 0);
	CHECK(port != NULL);
	memset(ov, 0, sizeof(ov));
	for (i = 0; i < 4; i++) {
		ov[i].Offset = i * 1000;
		CHECK(ReadFile(file, back + i * 1000, 1000, NULL, &ov[i]) || GetLastError() == ERROR_IO_PENDING);
	}
	for (i = 0; i < 4; i++)
		CHECK(GetQueuedCompletionStatus(port, &done, &key, &ret, 5000) && key == 77 && done == 1000);
	CHECK(!memcmp(back, data, 4000));
	CloseHandle(file);
	CloseHandle(port);
	CHECK(DeleteFileW(path(L"async")));
	free(data);
	free(back);
}

/*
 * \\server\share\..., or nothing for a local file.  FALSE if that isn't known:
 * 32-bit programs cannot ask a network provider that only has a 64-bit library.
 */
static BOOL get_share_path(const WCHAR *name, WCHAR *share)
{
	const WCHAR *file = path(name);
	WCHAR drive[] = { root[0], ':', 0 }, buffer[2 * MAX_PATH];
	REMOTE_NAME_INFOW *info = (REMOTE_NAME_INFOW *)buffer;
	DWORD size = MAX_PATH;

	share[0] = 0;
	if (root[1] != ':') {
		lstrcpyW(share, file);
	} else if (GetDriveTypeW(root) == DRIVE_REMOTE) {
		DWORD ret = WNetGetConnectionW(drive, share, &size);

		if (ret && sizeof(void *) == 4)
			return FALSE;
		CHECK(!ret, "error %lu", ret);
		CHECK(share[0] == '\\' && share[1] == '\\', "%ls", share);
		size = sizeof(buffer);
		ret = WNetGetUniversalNameW(file, REMOTE_NAME_INFO_LEVEL, buffer, &size);
		CHECK(!ret, "error %lu", ret);
		if (ret)
			return FALSE;
		CHECK(!lstrcmpiW(info->lpConnectionName, share), "%ls", info->lpConnectionName);
		CHECK(!lstrcmpiW(info->lpRemainingPath, file + 2), "%ls", info->lpRemainingPath);
		lstrcatW(share, file + 2);
		CHECK(!lstrcmpiW(info->lpUniversalName, share), "%ls", info->lpUniversalName);
		CHECK(GetFileAttributesW(share) != INVALID_FILE_ATTRIBUTES, "%ls", share);
	} else {
		CHECK(WNetGetConnectionW(drive, share, &size) == ERROR_NOT_CONNECTED);
		share[0] = 0;
	}
	return TRUE;
}

/* FAT rounds times: two seconds for the last change, a day for the last access */
static BOOL same_time(const FILETIME *time, const FILETIME *expected, ULONGLONG granularity)
{
	LONGLONG diff = ((LONGLONG)time->dwHighDateTime << 32 | time->dwLowDateTime) -
			((LONGLONG)expected->dwHighDateTime << 32 | expected->dwLowDateTime);

	if (diff && is_fat)
		return diff > -(LONGLONG)(granularity * 10000000) && diff < (LONGLONG)(granularity * 10000000);
	return !diff;
}

static void test_attributes(void)
{
	WCHAR mount[MAX_PATH];
	WIN32_FILE_ATTRIBUTE_DATA info;
	BY_HANDLE_FILE_INFORMATION by_handle;
	FILETIME created, accessed, written, back[3], now;
	SYSTEMTIME st = { 2001, 2, 0, 3, 4, 5, 6, 700 };
	HANDLE file, second;
	WCHAR name[MAX_PATH];
	WCHAR share[2 * MAX_PATH];
	BOOL know_share;
	DWORD len, attr;

	CHECK(write_file(case_sensitive ? L"attributes.txt" : L"Attributes.TXT", "12345", 5));
	GetSystemTimeAsFileTime(&now);
	CHECK(GetFileAttributesExW(path(L"attributes.txt"), GetFileExInfoStandard, &info));
	CHECK(info.nFileSizeLow == 5 && !info.nFileSizeHigh);
	CHECK((((ULONGLONG)now.dwHighDateTime << 32 | now.dwLowDateTime) + 50000000 -
	       ((ULONGLONG)info.ftLastWriteTime.dwHighDateTime << 32 | info.ftLastWriteTime.dwLowDateTime)) / 10000000 < 65,
	      "%08lx%08lx, now %08lx%08lx", info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime,
	      now.dwHighDateTime, now.dwLowDateTime);

	CHECK(SetFileAttributesW(path(L"attributes.txt"), FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN));
	attr = GetFileAttributesW(path(L"attributes.txt"));
	CHECK((attr & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN)) ==
	      (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN), "%#lx", attr);
	SetLastError(0);
	CHECK(open_file(L"attributes.txt", GENERIC_WRITE, OPEN_EXISTING, 0) == INVALID_HANDLE_VALUE);
	CHECK(GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(!DeleteFileW(path(L"attributes.txt")) && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(SetFileAttributesW(path(L"attributes.txt"), FILE_ATTRIBUTE_NORMAL));

	file = open_file(L"attributes.txt", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0);
	SystemTimeToFileTime(&st, &written);
	st.wYear++;
	SystemTimeToFileTime(&st, &created);
	st.wYear++;
	SystemTimeToFileTime(&st, &accessed);
	CHECK(SetFileTime(file, &created, &accessed, &written));
	CHECK(GetFileTime(file, &back[0], &back[1], &back[2]));
	CHECK(same_time(&back[1], &accessed, 24 * 60 * 60) && same_time(&back[2], &written, 2));
	CHECK(GetFileInformationByHandle(file, &by_handle));
	CHECK(by_handle.nFileSizeLow == 5 && by_handle.nNumberOfLinks == 1);
	CHECK(same_time(&by_handle.ftLastWriteTime, &written, 2));
	CHECK(GetFileType(file) == FILE_TYPE_DISK, "%lu", GetFileType(file));

	second = open_file(L"attributes.txt", 0, OPEN_EXISTING, 0);
	CHECK(second != INVALID_HANDLE_VALUE);
	{
		BY_HANDLE_FILE_INFORMATION other = by_handle;

		CHECK(GetFileInformationByHandle(second, &other));
		CHECK(other.nFileIndexLow == by_handle.nFileIndexLow && other.nFileIndexHigh == by_handle.nFileIndexHigh);
		CHECK(other.dwVolumeSerialNumber == by_handle.dwVolumeSerialNumber);
	}
	CloseHandle(second);

	name[0] = 0;
	len = GetFinalPathNameByHandleW(file, name, MAX_PATH, FILE_NAME_NORMALIZED);
	CHECK(len && len < MAX_PATH);
	know_share = get_share_path(L"attributes.txt", share);
	if (!know_share)
		CHECK(!wcsncmp(name, L"\\\\?\\UNC\\", 8), "%ls", name);
	else if (share[0])
		CHECK(!wcsncmp(name, L"\\\\?\\UNC\\", 8) && !lstrcmpiW(name + 8, share + 2), "%ls", name);
	else
		CHECK(!wcsncmp(name, L"\\\\?\\", 4) && !lstrcmpiW(name + 4, path(L"attributes.txt")), "%ls", name);
	len = GetFinalPathNameByHandleW(file, name, MAX_PATH, FILE_NAME_NORMALIZED | VOLUME_NAME_NONE);
	CHECK(len && len < MAX_PATH);
	if (know_share) {
		const WCHAR *expect = share + 1;

		/* what follows the drive or the folder that the volume is mounted on */
		if (!share[0]) {
			CHECK(GetVolumePathNameW(path(L"attributes.txt"), mount, MAX_PATH));
			expect = path(L"attributes.txt") + lstrlenW(mount) - 1;
		}
		CHECK(!lstrcmpiW(name, expect), "%ls", name);
	}
	CloseHandle(file);
	CHECK(DeleteFileW(path(L"attributes.txt")));
}

static DWORD count_files(const WCHAR *pattern, WIN32_FIND_DATAW *last)
{
	WIN32_FIND_DATAW data;
	DWORD count = 0;
	HANDLE find;

	find = FindFirstFileW(path(pattern), &data);
	if (find == INVALID_HANDLE_VALUE)
		return 0;
	do {
		count++;
		if (last)
			*last = data;
	} while (FindNextFileW(find, &data));
	CHECK(GetLastError() == ERROR_NO_MORE_FILES);
	FindClose(find);
	return count;
}

/* Mount the volume on a directory of another one, if the mount manager knows it. */
static void test_mount_points(void)
{
	WCHAR volume[64], other[64], temp[MAX_PATH], dir[MAX_PATH + 1], file[2 * MAX_PATH], names[1024], *p;
	BOOL found_root = FALSE, found_dir = FALSE;
	DWORD len, attr;
	HANDLE handle;

	if (!GetVolumeNameForVolumeMountPointW(root, volume, 64)) {
		/* the driver has created the drive on its own */
		CHECK(GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_NO_VOLUME_ID ||
		      GetLastError() == ERROR_INVALID_NAME || GetLastError() == ERROR_INVALID_PARAMETER ||
		      GetLastError() == ERROR_NOT_A_REPARSE_POINT || GetLastError() == ERROR_PATH_NOT_FOUND);
		return;
	}
	CHECK(!wcsncmp(volume, L"\\\\?\\Volume{", 11) && lstrlenW(volume) == 49, "%ls", volume);

	GetTempPathW(MAX_PATH, temp);
	swprintf(dir, MAX_PATH, L"%lsmount%lu", temp, GetCurrentProcessId());
	CHECK(CreateDirectoryW(dir, NULL));
	lstrcatW(dir, L"\\");
	CHECK(!GetVolumeNameForVolumeMountPointW(dir, other, 64));
	CHECK(SetVolumeMountPointW(dir, volume), "%ls %ls", dir, volume);
	CHECK(GetVolumeNameForVolumeMountPointW(dir, other, 64) && !lstrcmpW(other, volume), "%ls", other);
	attr = GetFileAttributesW(dir);

	/* the same files with three names */
	CHECK(write_file(L"mounted.txt", "123", 3));
	swprintf(file, 2 * MAX_PATH, L"%ls%ls", dir, path(L"mounted.txt") + lstrlenW(root));
	attr = GetFileAttributesW(file);
	CHECK(attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY), "%#lx %ls", attr, file);
	CHECK(GetVolumePathNameW(file, names, 1024) && !lstrcmpiW(names, dir), "%ls", names);
	CHECK(GetVolumeInformationW(dir, NULL, 0, NULL, NULL, NULL, NULL, 0));

	handle = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(handle != INVALID_HANDLE_VALUE);
	names[0] = 0;
	CHECK(GetFinalPathNameByHandleW(handle, names, 1024, VOLUME_NAME_GUID));
	CHECK(!wcsncmp(names, volume, 49) && !lstrcmpiW(names + 49, path(L"mounted.txt") + lstrlenW(root)), "%ls", names);
	CloseHandle(handle);

	swprintf(file, 2 * MAX_PATH, L"%ls%ls", volume, path(L"mounted.txt") + lstrlenW(root));
	CHECK(GetFileAttributesW(file) == attr, "%ls", file);

	len = 0;
	CHECK(!GetVolumePathNamesForVolumeNameW(volume, names, 1, &len) && GetLastError() == ERROR_MORE_DATA);
	CHECK(GetVolumePathNamesForVolumeNameW(volume, names, 1024, &len));
	for (p = names; *p; p += lstrlenW(p) + 1) {
		if (!lstrcmpiW(p, root))
			found_root = TRUE;
		if (!lstrcmpiW(p, dir))
			found_dir = TRUE;
	}
	CHECK(found_root && found_dir, "%ls", names);

	CHECK(DeleteVolumeMountPointW(dir));
	CHECK(!GetVolumeNameForVolumeMountPointW(dir, other, 64));
	CHECK(!DeleteVolumeMountPointW(dir));
	CHECK(GetVolumePathNamesForVolumeNameW(volume, names, 1024, &len));
	for (p = names; *p; p += lstrlenW(p) + 1)
		CHECK(lstrcmpiW(p, dir));
	CHECK(RemoveDirectoryW(dir));
	CHECK(DeleteFileW(path(L"mounted.txt")));
}

static void test_directories(void)
{
	WIN32_FIND_DATAW data;
	const WCHAR *pattern;
	WCHAR name[64];
	HANDLE dir;
	DWORD i;

	CHECK(CreateDirectoryW(path(L"dir"), NULL));
	SetLastError(0);
	CHECK(!CreateDirectoryW(path(case_sensitive ? L"dir" : L"DIR"), NULL) &&
	      GetLastError() == ERROR_ALREADY_EXISTS);
	CHECK(!CreateDirectoryW(path(L"no\\dir"), NULL) && GetLastError() == ERROR_PATH_NOT_FOUND);
	CHECK(GetFileAttributesW(path(L"dir")) & FILE_ATTRIBUTE_DIRECTORY);
	CHECK(count_files(L"dir\\*", NULL) == 2);
	CHECK(!count_files(L"dir\\*.txt", NULL) && GetLastError() == ERROR_FILE_NOT_FOUND);

	for (i = 0; i < 300; i++) {
		swprintf(name, ARRAYSIZE(name), L"dir\\A file with a longer name %lu.%ls", i, i % 3 ? L"txt" : L"dat");
		CHECK(write_file(name, name, i));
	}
	CHECK(count_files(L"dir\\*", NULL) == 302, "%lu", count_files(L"dir\\*", NULL));
	CHECK(count_files(L"dir\\*.*", NULL) == 302);
	CHECK(count_files(L"dir\\*.dat", NULL) == 100, "%lu", count_files(L"dir\\*.dat", NULL));
	/* a question mark before the dot can stand for nothing, too */
	pattern = case_sensitive ? L"dir\\A file*name 7?.*" : L"dir\\a FILE*name 7?.*";
	CHECK(count_files(pattern, NULL) == 11, "%lu", count_files(pattern, NULL));
	pattern = case_sensitive ? L"dir\\A file with a longer name 299.txt" : L"dir\\a file with a longer name 299.txt";
	CHECK(count_files(pattern, &data) == 1);
	CHECK(!wcscmp(data.cFileName, L"A file with a longer name 299.txt"), "%ls", data.cFileName);
	CHECK(data.nFileSizeLow == 299 && !(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY));

	SetLastError(0);
	CHECK(!RemoveDirectoryW(path(L"dir")) && GetLastError() == ERROR_DIR_NOT_EMPTY);
	CHECK(!DeleteFileW(path(L"dir")) && GetLastError() == ERROR_ACCESS_DENIED);

	/* a directory as the start of a path */
	CHECK(SetCurrentDirectoryW(path(L"dir")));
	CHECK(GetFileAttributesW(L"A file with a longer name 1.txt") != INVALID_FILE_ATTRIBUTES);
	CHECK(GetFileAttributesW(L"..\\dir\\A file with a longer name 1.txt") != INVALID_FILE_ATTRIBUTES);
	CHECK(SetCurrentDirectoryW(L"C:\\"));

	dir = open_file(L"dir", FILE_LIST_DIRECTORY, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
	CHECK(dir != INVALID_HANDLE_VALUE);
	{
		BYTE *buffer = malloc(4096);
		FILE_ID_BOTH_DIR_INFO *info;
		DWORD count = 0;

		while (GetFileInformationByHandleEx(dir, FileIdBothDirectoryInfo, buffer, 4096))
			for (info = (void *)buffer;; info = (void *)((BYTE *)info + info->NextEntryOffset)) {
				count++;
				if (!info->NextEntryOffset)
					break;
			}
		CHECK(GetLastError() == ERROR_NO_MORE_FILES);
		CHECK(count == 302, "%lu", count);
		free(buffer);
	}
	CloseHandle(dir);

	for (i = 0; i < 300; i++) {
		swprintf(name, ARRAYSIZE(name), L"dir\\A file with a longer name %lu.%ls", i, i % 3 ? L"txt" : L"dat");
		CHECK(DeleteFileW(path(name)));
	}
	CHECK(RemoveDirectoryW(path(L"dir")));
	CHECK(GetFileAttributesW(path(L"dir")) == INVALID_FILE_ATTRIBUTES);
}

/* Dokan tells its file systems a new name with the server and the share (its issue 1099) */
static BOOL can_rename(void)
{
	return !dokan || root[0] != '\\';
}

static void test_rename(void)
{
	WCHAR temp[MAX_PATH], other[MAX_PATH];
	char buffer[16];
	HANDLE file;

	if (!can_rename())
		return;

	CHECK(write_file(L"first", "1", 1) && write_file(L"second", "22", 2));
	CHECK(CreateDirectoryW(path(L"sub"), NULL));
	CHECK(MoveFileW(path(L"first"), path(L"third")));
	CHECK(GetFileAttributesW(path(L"first")) == INVALID_FILE_ATTRIBUTES);
	CHECK(read_file(L"third", buffer, 16) == 1);
	SetLastError(0);
	CHECK(!MoveFileW(path(L"third"), path(L"second")) && GetLastError() == ERROR_ALREADY_EXISTS);
	CHECK(MoveFileExW(path(L"third"), path(L"second"), MOVEFILE_REPLACE_EXISTING));
	CHECK(read_file(L"second", buffer, 16) == 1);
	CHECK(MoveFileW(path(L"second"), path(L"sub\\moved")));
	CHECK(read_file(L"sub\\moved", buffer, 16) == 1 && buffer[0] == '1');
	SetLastError(0);
	CHECK(!MoveFileW(path(L"sub\\moved"), path(L"nothing\\moved")) && (GetLastError() == ERROR_PATH_NOT_FOUND || GetLastError() == ERROR_FILE_NOT_FOUND));
	CHECK(MoveFileW(path(L"sub"), path(case_sensitive ? L"sub2" : L"Sub2")));
	CHECK(read_file(L"sub2\\moved", buffer, 16) == 1);
	CHECK(MoveFileW(path(L"sub2\\moved"), path(L"sub2\\MOVED")));

	/* while it is open */
	file = open_file(L"sub2\\MOVED", GENERIC_READ | DELETE, OPEN_EXISTING, 0);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(MoveFileW(path(L"sub2\\MOVED"), path(L"open")));
	{
		struct { BOOLEAN replace; HANDLE root; ULONG len; WCHAR name[MAX_PATH]; } info = { .replace = TRUE };

		lstrcpyW(info.name, path(L"by handle"));
		info.len = lstrlenW(info.name) * sizeof(WCHAR);
		CHECK(SetFileInformationByHandle(file, FileRenameInfo, &info, sizeof(info)));
		CHECK(GetFileAttributesW(path(L"by handle")) != INVALID_FILE_ATTRIBUTES);
	}
	{
		FILE_DISPOSITION_INFO info = { TRUE };

		CHECK(SetFileInformationByHandle(file, FileDispositionInfo, &info, sizeof(info)));
	}
	CloseHandle(file);
	CHECK(GetFileAttributesW(path(L"by handle")) == INVALID_FILE_ATTRIBUTES);

	/* to and from another drive */
	GetTempPathW(MAX_PATH, temp);
	swprintf(other, MAX_PATH, L"%lsfsdrive%lu.tmp", temp, GetCurrentProcessId());
	CHECK(write_file(L"copy", "copied", 6));
	CHECK(CopyFileW(path(L"copy"), other, FALSE));
	CHECK(DeleteFileW(path(L"copy")));
	CHECK(MoveFileExW(other, path(L"copy2"), MOVEFILE_COPY_ALLOWED));
	CHECK(GetFileAttributesW(other) == INVALID_FILE_ATTRIBUTES);
	CHECK(read_file(L"copy2", buffer, 16) == 6 && !memcmp(buffer, "copied", 6));
	CHECK(CopyFileW(path(L"copy2"), path(L"copy3"), TRUE));
	SetLastError(0);
	CHECK(!CopyFileW(path(L"copy2"), path(L"copy3"), TRUE) && GetLastError() == ERROR_FILE_EXISTS);
	CHECK(write_file(L"new", "new", 3));
	CHECK(ReplaceFileW(path(L"copy3"), path(L"new"), path(L"backup"), 0, NULL, NULL));
	CHECK(read_file(L"copy3", buffer, 16) == 3 && read_file(L"backup", buffer, 16) == 6);
	CHECK(DeleteFileW(path(L"copy2")) && DeleteFileW(path(L"copy3")) && DeleteFileW(path(L"backup")));
	CHECK(RemoveDirectoryW(path(L"sub2")));
}

static DWORD volume_flags(void)
{
	DWORD flags = 0;

	GetVolumeInformationW(root, NULL, 0, NULL, NULL, &flags, NULL, 0);
	return flags;
}

static DWORD link_count(HANDLE file, ULONGLONG *index)
{
	BY_HANDLE_FILE_INFORMATION info = { 0 };

	CHECK(GetFileInformationByHandle(file, &info));
	if (index)
		*index = ((ULONGLONG)info.nFileIndexHigh << 32) | info.nFileIndexLow;
	return info.nNumberOfLinks;
}

static BOOL has_final_name(HANDLE file, const WCHAR *name)
{
	WCHAR buffer[MAX_PATH] = L"";
	DWORD len = GetFinalPathNameByHandleW(file, buffer, MAX_PATH, 0), name_len = lstrlenW(name);

	return len > name_len && len < MAX_PATH && !lstrcmpW(buffer + len - name_len, name) && buffer[len - name_len - 1] == '\\';
}

/* several names of a file */
static void test_links(void)
{
	WCHAR first[MAX_PATH], name[MAX_PATH];
	WIN32_FIND_DATAW data;
	ULONGLONG index, other;
	HANDLE file, file2;
	char buffer[16];
	int i;

	if (!(volume_flags() & FILE_SUPPORTS_HARD_LINKS)) {
		CHECK(write_file(L"one", "1", 1));
		lstrcpyW(first, path(L"one"));
		CHECK(!CreateHardLinkW(path(L"two"), first, NULL));
		CHECK(DeleteFileW(first));
		return;
	}
	CHECK(CreateDirectoryW(path(L"links"), NULL));
	CHECK(write_file(L"one", "first", 5));
	lstrcpyW(first, path(L"one"));
	CHECK(CreateHardLinkW(path(L"links\\two"), first, NULL));
	SetLastError(0);
	CHECK(!CreateHardLinkW(path(L"links\\two"), first, NULL) && GetLastError() == ERROR_ALREADY_EXISTS);
	CHECK(!CreateHardLinkW(path(L"dirlink"), path(L"links"), NULL));
	CHECK(read_file(L"links\\two", buffer, 16) == 5 && !memcmp(buffer, "first", 5));
	CHECK(write_file(L"links\\two", "something", 9));
	CHECK(read_file(L"one", buffer, 16) == 9 && !memcmp(buffer, "something", 9));
	CHECK(count_files(L"links\\*", &data) && data.nFileSizeLow == 9);
	CHECK(count_files(L"one", &data) == 1 && data.nFileSizeLow == 9);

	/* a handle knows how it was opened */
	file = open_file(L"one", GENERIC_READ, OPEN_EXISTING, 0);
	file2 = open_file(L"links\\two", GENERIC_READ, OPEN_EXISTING, 0);
	CHECK(file != INVALID_HANDLE_VALUE && file2 != INVALID_HANDLE_VALUE);
	CHECK(link_count(file, &index) == 2 && link_count(file2, &other) == 2 && index == other);
	CHECK(has_final_name(file, L"one") && has_final_name(file2, L"two"));
	CHECK(MoveFileW(path(L"links\\two"), path(L"links\\second")));
	CHECK(has_final_name(file, L"one") && has_final_name(file2, L"second"));
	CloseHandle(file2);

	/* removing one doesn't touch the others */
	CHECK(DeleteFileW(path(L"links\\second")));
	CHECK(GetFileAttributesW(path(L"links\\second")) == INVALID_FILE_ATTRIBUTES);
	CHECK(GetFileAttributesW(path(L"one")) != INVALID_FILE_ATTRIBUTES);
	CHECK(link_count(file, NULL) == 1);
	CHECK(CreateHardLinkW(path(L"third"), first, NULL) && link_count(file, NULL) == 2);
	{
		FILE_DISPOSITION_INFO info = { TRUE };

		file2 = open_file(L"one", DELETE, OPEN_EXISTING, 0);
		CHECK(SetFileInformationByHandle(file2, FileDispositionInfo, &info, sizeof(info)));
		CloseHandle(file2);
	}
	CHECK(GetFileAttributesW(path(L"third")) != INVALID_FILE_ATTRIBUTES);
	CHECK(open_file(L"one", GENERIC_READ, OPEN_EXISTING, 0) == INVALID_HANDLE_VALUE);
	CHECK(ReadFile(file, buffer, 9, &(DWORD){ 0 }, NULL) && !memcmp(buffer, "something", 9));
	CloseHandle(file);
	CHECK(GetFileAttributesW(first) == INVALID_FILE_ATTRIBUTES);
	CHECK(read_file(L"third", buffer, 16) == 9);

	file = open_file(L"third", GENERIC_READ, OPEN_EXISTING, 0);
	lstrcpyW(first, path(L"third"));
	for (i = 0; i < 20; i++) {
		swprintf(name, MAX_PATH, L"links\\a rather long name for a file %d", i);
		CHECK(CreateHardLinkW(path(name), first, NULL));
	}
	CHECK(link_count(file, NULL) == 21);
	file2 = open_file(L"links\\a rather long name for a file 7", DELETE, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE);
	CHECK(file2 != INVALID_HANDLE_VALUE);
	CloseHandle(file2);
	CHECK(GetFileAttributesW(path(L"links\\a rather long name for a file 7")) == INVALID_FILE_ATTRIBUTES);
	CHECK(link_count(file, NULL) == 20);
	CloseHandle(file);

	/* a name takes the place of another one */
	CHECK(write_file(L"other", "other", 5));
	CHECK(MoveFileExW(path(L"other"), path(L"links\\a rather long name for a file 3"), MOVEFILE_REPLACE_EXISTING));
	CHECK(read_file(L"links\\a rather long name for a file 3", buffer, 16) == 5);
	CHECK(read_file(L"third", buffer, 16) == 9);
	CHECK(MoveFileExW(path(L"links\\a rather long name for a file 4"), path(L"links\\a rather long name for a file 5"),
	                  MOVEFILE_REPLACE_EXISTING));
	CHECK(read_file(L"links\\a rather long name for a file 5", buffer, 16) == 9);
	file = open_file(L"third", GENERIC_READ, OPEN_EXISTING, 0);
	CHECK(link_count(file, NULL) == 18);
	CloseHandle(file);
	CHECK(DeleteFileW(first));
	for (i = 0; i < 20; i++) {
		if (i == 4 || i == 7)
			continue;
		swprintf(name, MAX_PATH, L"links\\a rather long name for a file %d", i);
		CHECK(read_file(name, buffer, 16) == (i == 3 ? 5 : 9));
		CHECK(DeleteFileW(path(name)));
	}
	CHECK(RemoveDirectoryW(path(L"links")));
}

struct junction {
	DWORD tag;
	WORD size, reserved;
	WORD name_offset, name_len, print_offset, print_len;
	WCHAR names[2 * MAX_PATH];
};

static BOOL make_junction(const WCHAR *name, const WCHAR *target)
{
	struct junction data = { IO_REPARSE_TAG_MOUNT_POINT };
	DWORD ret, error;
	HANDLE dir;
	BOOL ok;

	data.name_len = swprintf(data.names, MAX_PATH, L"\\??\\%ls", target) * sizeof(WCHAR);
	data.print_offset = data.name_len + sizeof(WCHAR);
	lstrcpyW(data.names + data.print_offset / sizeof(WCHAR), target);
	data.print_len = lstrlenW(target) * sizeof(WCHAR);
	data.size = 8 + data.print_offset + data.print_len + sizeof(WCHAR);
	dir = open_file(name, GENERIC_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
	if (dir == INVALID_HANDLE_VALUE)
		return FALSE;
	ok = DeviceIoControl(dir, FSCTL_SET_REPARSE_POINT, &data, data.size + 8, NULL, 0, &ret, NULL);
	error = GetLastError();
	CloseHandle(dir);
	SetLastError(error);
	return ok;
}

/* names that lead to something else */
static void test_symbolic_links(void)
{
	BYTE data[0x4000];
	struct junction *junction = (struct junction *)data;
	WCHAR target[MAX_PATH], temp[MAX_PATH];
	WIN32_FIND_DATAW find;
	char buffer[16];
	HANDLE file;
	DWORD ret;

	if (!(volume_flags() & FILE_SUPPORTS_REPARSE_POINTS))
		return;
	/* junctions can't lead to a share */
	if (root[0] == '\\')
		return;
	CHECK(CreateDirectoryW(path(L"real"), NULL) && CreateDirectoryW(path(L"real\\sub"), NULL));
	CHECK(write_file(L"real\\sub\\file", "contents", 8));

	/* a junction */
	CHECK(CreateDirectoryW(path(L"junction"), NULL));
	lstrcpyW(target, path(L"real"));
	CHECK(make_junction(L"junction", target));
	CHECK(GetFileAttributesW(path(L"junction")) == (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
	CHECK(count_files(L"junction", &find) == 1 && (find.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
	      find.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT, "%#lx %#lx", find.dwFileAttributes, find.dwReserved0);
	CHECK(count_files(L"junction\\s*", &find) == 1 && !lstrcmpW(find.cFileName, L"sub"));
	CHECK(read_file(L"junction\\sub\\file", buffer, 16) == 8 && !memcmp(buffer, "contents", 8));
	CHECK(write_file(L"junction\\new", "new", 3) && read_file(L"real\\new", buffer, 16) == 3);
	CHECK(MoveFileW(path(L"junction\\new"), path(L"junction\\sub\\moved")) && DeleteFileW(path(L"real\\sub\\moved")));
	file = open_file(L"junction\\sub\\file", GENERIC_READ, OPEN_EXISTING, 0);
	CHECK(file != INVALID_HANDLE_VALUE && has_final_name(file, L"real\\sub\\file"));
	CloseHandle(file);
	SetLastError(0);
	CHECK(!make_junction(L"real", target) && GetLastError() == ERROR_DIR_NOT_EMPTY);

	/* what is stored */
	file = open_file(L"junction", 0, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
	CHECK(file != INVALID_HANDLE_VALUE);
	ret = 0;
	CHECK(DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, NULL, 0, data, sizeof(data), &ret, NULL));
	CHECK(junction->tag == IO_REPARSE_TAG_MOUNT_POINT && ret == junction->size + 8u);
	CHECK(junction->print_len == lstrlenW(target) * sizeof(WCHAR) &&
	      !memcmp((char *)junction->names + junction->print_offset, target, junction->print_len));
	SetLastError(0);
	/* WinFsp has its own opinion */
	CHECK(!DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, NULL, 0, data, 16, &ret, NULL) &&
	      (GetLastError() == ERROR_MORE_DATA || GetLastError() == ERROR_INSUFFICIENT_BUFFER));
	CloseHandle(file);

	/* links to files and directories */
	if (!CreateSymbolicLinkW(path(L"link"), L"real\\sub\\file", 0)) {
		CHECK(GetLastError() == ERROR_PRIVILEGE_NOT_HELD);
	} else {
		CHECK(GetFileAttributesW(path(L"link")) & FILE_ATTRIBUTE_REPARSE_POINT);
		CHECK(read_file(L"link", buffer, 16) == 8);
		CHECK(write_file(L"link", "other", 5) && read_file(L"real\\sub\\file", buffer, 16) == 5);
		CHECK(CreateSymbolicLinkW(path(L"real\\up"), L"..\\real\\sub", SYMBOLIC_LINK_FLAG_DIRECTORY));
		CHECK(read_file(L"real\\up\\file", buffer, 16) == 5);
		CHECK(read_file(L"junction\\up\\file", buffer, 16) == 5);
		lstrcpyW(target, path(L"real\\sub\\file"));
		CHECK(CreateSymbolicLinkW(path(L"absolute"), target, 0));
		CHECK(read_file(L"absolute", buffer, 16) == 5);
		CHECK(CreateSymbolicLinkW(path(L"rooted"), target + 2, 0));
		CHECK(read_file(L"rooted", buffer, 16) == 5);

		/* to another drive */
		GetTempPathW(MAX_PATH, temp);
		swprintf(target, MAX_PATH, L"%lslinked%lu", temp, GetCurrentProcessId());
		CHECK(CreateSymbolicLinkW(path(L"away"), target, 0));
		SetLastError(0);
		CHECK(GetFileAttributesW(path(L"away")) != INVALID_FILE_ATTRIBUTES);
		CHECK(open_file(L"away", GENERIC_READ, OPEN_EXISTING, 0) == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND);
		CHECK(write_file(L"away", "elsewhere", 9) && read_file(L"away", buffer, 16) == 9);
		CHECK(GetFileAttributesW(target) != INVALID_FILE_ATTRIBUTES);
		CHECK(DeleteFileW(path(L"away")));
		CHECK(GetFileAttributesW(target) != INVALID_FILE_ATTRIBUTES && DeleteFileW(target));

		/* one that leads to itself */
		CHECK(CreateSymbolicLinkW(path(L"loop"), L"loop", 0));
		SetLastError(0);
		CHECK(open_file(L"loop", GENERIC_READ, OPEN_EXISTING, 0) == INVALID_HANDLE_VALUE &&
		      GetLastError() == ERROR_CANT_RESOLVE_FILENAME);

		/* it is only a name for these */
		CHECK(MoveFileW(path(L"link"), path(L"link2")) && read_file(L"link2", buffer, 16) == 5);
		CHECK(DeleteFileW(path(L"loop")) && DeleteFileW(path(L"link2")) && DeleteFileW(path(L"absolute")) &&
		      DeleteFileW(path(L"rooted")) && RemoveDirectoryW(path(L"real\\up")));
	}
	CHECK(GetFileAttributesW(path(L"real\\sub\\file")) != INVALID_FILE_ATTRIBUTES);

	/* back to a normal directory */
	file = open_file(L"junction", GENERIC_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
	CHECK(file != INVALID_HANDLE_VALUE);
	memset(data, 0, 8);
	junction->tag = IO_REPARSE_TAG_SYMLINK;
	SetLastError(0);
	if (!winbtrfs) /* takes any tag for a directory */
		CHECK(!DeviceIoControl(file, FSCTL_DELETE_REPARSE_POINT, data, 8, NULL, 0, &ret, NULL) &&
		      GetLastError() == ERROR_REPARSE_TAG_MISMATCH);
	junction->tag = IO_REPARSE_TAG_MOUNT_POINT;
	CHECK(DeviceIoControl(file, FSCTL_DELETE_REPARSE_POINT, data, 8, NULL, 0, &ret, NULL));
	SetLastError(0);
	CHECK(!DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, NULL, 0, data, sizeof(data), &ret, NULL) &&
	      GetLastError() == ERROR_NOT_A_REPARSE_POINT);
	CloseHandle(file);
	CHECK(GetFileAttributesW(path(L"junction")) == FILE_ATTRIBUTE_DIRECTORY);
	lstrcpyW(target, path(L"real\\sub"));
	CHECK(make_junction(L"junction", target) && read_file(L"junction\\file", buffer, 16) > 0);
	CHECK(RemoveDirectoryW(path(L"junction")));
	CHECK(DeleteFileW(path(L"real\\sub\\file")) && RemoveDirectoryW(path(L"real\\sub")) && RemoveDirectoryW(path(L"real")));
}

static DWORD get_ranges(HANDLE file, ULONGLONG pos, ULONGLONG size, FILE_ALLOCATED_RANGE_BUFFER *ranges, DWORD max)
{
	FILE_ALLOCATED_RANGE_BUFFER in;
	DWORD ret = 0;

	in.FileOffset.QuadPart = pos;
	in.Length.QuadPart = size;
	SetLastError(0);
	if (!DeviceIoControl(file, FSCTL_QUERY_ALLOCATED_RANGES, &in, sizeof(in), ranges, max * sizeof(*ranges), &ret, NULL)
	    && GetLastError() != ERROR_MORE_DATA)
		return ~0u;
	return ret / sizeof(*ranges);
}

static ULONGLONG allocation_size(HANDLE file)
{
	FILE_STANDARD_INFO info = { 0 };

	CHECK(GetFileInformationByHandleEx(file, FileStandardInfo, &info, sizeof(info)));
	return info.AllocationSize.QuadPart;
}

static void test_sparse(void)
{
	static BYTE data[0x40000], buffer[0x40000];
	FILE_ALLOCATED_RANGE_BUFFER ranges[8];
	FILE_ZERO_DATA_INFORMATION zero;
	LARGE_INTEGER pos;
	HANDLE file;
	DWORD ret, i;

	if (!(volume_flags() & FILE_SUPPORTS_SPARSE_FILES))
		return;
	fill(data, sizeof(data), 77);
	file = open_file(L"sparse", GENERIC_READ | GENERIC_WRITE, CREATE_NEW, 0);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(DeviceIoControl(file, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &ret, NULL));
	CHECK(GetFileAttributesW(path(L"sparse")) & FILE_ATTRIBUTE_SPARSE_FILE);
	pos.QuadPart = 0x2000000;
	CHECK(SetFilePointerEx(file, pos, NULL, FILE_BEGIN) && SetEndOfFile(file));
	CHECK(allocation_size(file) < 0x100000);
	CHECK(!get_ranges(file, 0, pos.QuadPart, ranges, 8));

	pos.QuadPart = 0x1000000;
	CHECK(SetFilePointerEx(file, pos, NULL, FILE_BEGIN) && WriteFile(file, data, sizeof(data), &ret, NULL));
	CHECK(FlushFileBuffers(file));
	CHECK(get_ranges(file, 0, 0x2000000, ranges, 8) == 1);
	CHECK(ranges[0].FileOffset.QuadPart <= 0x1000000 &&
	      ranges[0].FileOffset.QuadPart + ranges[0].Length.QuadPart >= 0x1000000 + (LONGLONG)sizeof(data));
	CHECK(ranges[0].Length.QuadPart < 0x100000);
	/* it always looks at the whole file, and has another error if there are too many */
	CHECK(!get_ranges(file, 0, 0x800000, ranges, 8) || winbtrfs);
	CHECK(allocation_size(file) >= sizeof(data) && allocation_size(file) < 0x200000);

	/* a hole in the middle */
	zero.FileOffset.QuadPart = 0x1010100;
	zero.BeyondFinalZero.QuadPart = 0x1030100;
	CHECK(DeviceIoControl(file, FSCTL_SET_ZERO_DATA, &zero, sizeof(zero), NULL, 0, &ret, NULL));
	memset(data + 0x10100, 0, 0x20000);
	CHECK(SetFilePointerEx(file, pos, NULL, FILE_BEGIN) && ReadFile(file, buffer, sizeof(buffer), &ret, NULL) && ret == sizeof(buffer));
	CHECK((i = first_difference(data, buffer, sizeof(buffer))) == sizeof(buffer), "at %#lx", i);
	CHECK(get_ranges(file, 0, 0x2000000, ranges, 8) == 2);
	CHECK((get_ranges(file, 0, 0x2000000, ranges, 1) == 1 && GetLastError() == ERROR_MORE_DATA) || winbtrfs);

	/* the other attributes don't change that */
	CHECK(SetFileAttributesW(path(L"sparse"), FILE_ATTRIBUTE_HIDDEN));
	if (winbtrfs) /* they do there */
		CHECK(DeviceIoControl(file, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &ret, NULL));
	CHECK((GetFileAttributesW(path(L"sparse")) & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SPARSE_FILE)) ==
	      (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SPARSE_FILE));
	CloseHandle(file);

	file = open_file(L"sparse", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(get_ranges(file, 0, 0x2000000, ranges, 8) == 2);
	pos.QuadPart = 0x800000;
	CHECK(SetFilePointerEx(file, pos, NULL, FILE_BEGIN) && SetEndOfFile(file));
	CHECK(SetFilePointerEx(file, (LARGE_INTEGER){ .QuadPart = 0 }, NULL, FILE_BEGIN));
	CHECK(ReadFile(file, buffer, sizeof(buffer), &ret, NULL) && ret == sizeof(buffer));
	for (i = 0; i < sizeof(buffer) && !buffer[i]; i++)
		;
	CHECK(i == sizeof(buffer));
	/* there is space for everything again */
	CHECK(DeviceIoControl(file, FSCTL_SET_SPARSE, &(BOOLEAN){ FALSE }, sizeof(BOOLEAN), NULL, 0, &ret, NULL));
	CHECK(!(GetFileAttributesW(path(L"sparse")) & FILE_ATTRIBUTE_SPARSE_FILE));
	CHECK(allocation_size(file) >= 0x800000);
	CHECK(get_ranges(file, 0, 0x800000, ranges, 8) == 1);
	CloseHandle(file);
	CHECK(DeleteFileW(path(L"sparse")));
}

static void test_locks(void)
{
	OVERLAPPED ov = { .Offset = 10 }, ov2 = { .Offset = 10 };
	HANDLE a, b;
	char buffer[100];
	DWORD done;

	memset(buffer, 'x', sizeof(buffer));
	CHECK(write_file(L"locks", buffer, sizeof(buffer)));
	a = open_file(L"locks", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0);
	b = open_file(L"locks", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
	CHECK(LockFile(a, 10, 0, 10, 0));
	SetLastError(0);
	CHECK(!LockFileEx(b, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, 5, 0, &ov) &&
	      GetLastError() == ERROR_LOCK_VIOLATION);
	ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	ov2.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	SetLastError(0);
	if (ReadFile(b, buffer, 10, &done, &ov2) || GetLastError() == ERROR_IO_PENDING) {
		CHECK(!GetOverlappedResult(b, &ov2, &done, TRUE));
	}
	CHECK(GetLastError() == ERROR_LOCK_VIOLATION);
	CHECK(SetFilePointer(a, 10, NULL, FILE_BEGIN) == 10);
	CHECK(ReadFile(a, buffer, 10, &done, NULL) && done == 10);

	/* waits until the other one is gone */
	CHECK(LockFileEx(b, LOCKFILE_EXCLUSIVE_LOCK, 0, 5, 0, &ov) || GetLastError() == ERROR_IO_PENDING);
	CHECK(WaitForSingleObject(ov.hEvent, 200) == WAIT_TIMEOUT);
	CHECK(UnlockFile(a, 10, 0, 10, 0));
	CHECK(WaitForSingleObject(ov.hEvent, 5000) == WAIT_OBJECT_0);
	CHECK(GetOverlappedResult(b, &ov, &done, FALSE));
	SetLastError(0);
	CHECK(!LockFile(a, 10, 0, 10, 0) && GetLastError() == ERROR_LOCK_VIOLATION);
	CloseHandle(b);
	CHECK(LockFile(a, 10, 0, 10, 0));
	SetLastError(0);
	CHECK(!UnlockFile(a, 11, 0, 10, 0) && GetLastError() == ERROR_NOT_LOCKED);
	CloseHandle(a);
	CloseHandle(ov.hEvent);
	CloseHandle(ov2.hEvent);
	CHECK(DeleteFileW(path(L"locks")));
}

static BOOL wait_change(HANDLE dir, OVERLAPPED *ov, BYTE *buffer, DWORD action, const WCHAR *name)
{
	FILE_NOTIFY_INFORMATION *info = (void *)buffer;
	DWORD done, i;

	/* there may be other ones before that */
	for (i = 0; i < 10; i++) {
		if (WaitForSingleObject(ov->hEvent, 5000) || !GetOverlappedResult(dir, ov, &done, FALSE))
			return FALSE;
		if (done)
			for (info = (void *)buffer;; info = (void *)((BYTE *)info + info->NextEntryOffset)) {
				if (info->Action == action && info->FileNameLength == lstrlenW(name) * sizeof(WCHAR) &&
				    !memcmp(info->FileName, name, info->FileNameLength))
					return TRUE;
				if (!info->NextEntryOffset)
					break;
			}
		ResetEvent(ov->hEvent);
		ReadDirectoryChangesW(dir, buffer, 4096, TRUE, 0x17f, NULL, ov, NULL);
	}
	return FALSE;
}

static void test_changes(void)
{
	const WCHAR *name = L"file";
	OVERLAPPED ov = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
	BYTE *buffer = malloc(4096);
	HANDLE dir, change;
	DWORD done;

	CHECK(CreateDirectoryW(path(L"watched"), NULL));
	dir = open_file(L"watched", FILE_LIST_DIRECTORY, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED);
	CHECK(dir != INVALID_HANDLE_VALUE);
	CHECK(ReadDirectoryChangesW(dir, buffer, 4096, TRUE, 0x17f, NULL, &ov, NULL));
	CHECK(WaitForSingleObject(ov.hEvent, 100) == WAIT_TIMEOUT);
	CHECK(write_file(L"watched\\file", "1", 1));
	CHECK(wait_change(dir, &ov, buffer, FILE_ACTION_ADDED, L"file"));
	ResetEvent(ov.hEvent);
	CHECK(ReadDirectoryChangesW(dir, buffer, 4096, TRUE, 0x17f, NULL, &ov, NULL));
	if (can_rename()) {
		CHECK(MoveFileW(path(L"watched\\file"), path(L"watched\\renamed")));
		CHECK(wait_change(dir, &ov, buffer, FILE_ACTION_RENAMED_NEW_NAME, L"renamed"));
		ResetEvent(ov.hEvent);
		CHECK(ReadDirectoryChangesW(dir, buffer, 4096, TRUE, 0x17f, NULL, &ov, NULL));
		name = L"renamed";
	}
	CHECK(DeleteFileW(path(can_rename() ? L"watched\\renamed" : L"watched\\file")));
	CHECK(wait_change(dir, &ov, buffer, FILE_ACTION_REMOVED, name));

	/* one that is given up */
	ResetEvent(ov.hEvent);
	CHECK(ReadDirectoryChangesW(dir, buffer, 4096, FALSE, FILE_NOTIFY_CHANGE_SECURITY, NULL, &ov, NULL));
	CancelIoEx(dir, &ov);
	CHECK(!GetOverlappedResult(dir, &ov, &done, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED);
	CloseHandle(dir);

	change = FindFirstChangeNotificationW(path(L"watched"), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
	CHECK(change != INVALID_HANDLE_VALUE);
	CHECK(WaitForSingleObject(change, 100) == WAIT_TIMEOUT);
	CHECK(write_file(L"watched\\again", "1", 1));
	CHECK(WaitForSingleObject(change, 5000) == WAIT_OBJECT_0);
	CHECK(FindNextChangeNotification(change));
	CHECK(FindCloseChangeNotification(change));
	CHECK(DeleteFileW(path(L"watched\\again")));
	CHECK(RemoveDirectoryW(path(L"watched")));
	CloseHandle(ov.hEvent);
	free(buffer);
}

static void test_mapping(void)
{
	const DWORD size = 200000;
	BYTE *data = malloc(size), *back = malloc(size), *view;
	HANDLE file, mapping;
	DWORD diff, done;

	fill(data, size, 9);
	CHECK(write_file(L"mapped", data, size));
	file = open_file(L"mapped", GENERIC_READ, OPEN_EXISTING, 0);
	mapping = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
	CHECK(mapping != NULL);
	view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
	CHECK(view != NULL);
	if (view) {
		diff = first_difference(data, view, size);
		CHECK(diff == size, "different at %lu", diff);
		CHECK(!view[size]);
		UnmapViewOfFile(view);
	}
	CloseHandle(mapping);
	CloseHandle(file);

	file = open_file(L"mapped", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0);
	mapping = CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, 0, NULL);
	CHECK(mapping != NULL);
	view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0x10000, 0x10000);
	CHECK(view != NULL);
	if (view) {
		CHECK(!memcmp(view, data + 0x10000, 0x10000));
		memset(view + 100, 0x55, 5000);
		memset(data + 0x10000 + 100, 0x55, 5000);
		CHECK(FlushViewOfFile(view, 0));
		CHECK(SetFilePointer(file, 0, NULL, FILE_BEGIN) == 0);
		CHECK(ReadFile(file, back, size, &done, NULL) && done == size);
		diff = first_difference(data, back, size);
		CHECK(diff == size, "different at %lu", diff);
		memset(view + 30000, 0x66, 10);
		memset(data + 0x10000 + 30000, 0x66, 10);
		UnmapViewOfFile(view);
	}
	CloseHandle(mapping);
	CloseHandle(file);
	CHECK(read_file(L"mapped", back, size) == size);
	diff = first_difference(data, back, size);
	CHECK(diff == size, "different at %lu", diff);
	CHECK(DeleteFileW(path(L"mapped")));
	free(data);
	free(back);
}

/* what programs do with views while they, or others, also use the file in other ways */
static void test_mapping_changes(void)
{
	const DWORD size = 100000;
	BYTE *data = malloc(size), *back = malloc(size), *view, *second;
	HANDLE file, other, mapping, image;
	WCHAR name[MAX_PATH];
	LARGE_INTEGER pos;
	DWORD diff, done, i;

	/* an empty file, and a directory */
	file = open_file(L"mapped", GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS, 0);
	CHECK(file != INVALID_HANDLE_VALUE);
	SetLastError(0);
	CHECK(!CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL) && GetLastError() == ERROR_FILE_INVALID);
	SetLastError(0);
	CHECK(!CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 100, NULL) &&
	      (GetLastError() == ERROR_NOT_ENOUGH_MEMORY || GetLastError() == ERROR_FILE_INVALID));

	/* the size of the mapping makes the file longer */
	mapping = CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, size, NULL);
	CHECK(mapping != NULL);
	CHECK(GetFileSize(file, NULL) == size, "size %lu", GetFileSize(file, NULL));
	view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 0);
	CHECK(view != NULL);
	if (!view)
		goto done;
	for (i = 0; i < size && !view[i]; i++)
		;
	CHECK(i == size);
	fill(data, size, 3);
	memcpy(view, data, size);

	/* another handle, with and without the cache, sees it at once */
	CHECK(SetFilePointer(file, 0, NULL, FILE_BEGIN) == 0);
	CHECK(ReadFile(file, back, size, &done, NULL) && done == size);
	diff = first_difference(data, back, size);
	CHECK(diff == size, "different at %lu", diff);
	CHECK(read_file(L"mapped", back, size) == size);
	diff = first_difference(data, back, size);
	CHECK(diff == size, "different at %lu", diff);

	/* a second view, of another mapping */
	other = open_file(L"mapped", GENERIC_READ, OPEN_EXISTING, 0);
	image = CreateFileMappingW(other, NULL, PAGE_READONLY, 0, 0, NULL);
	CHECK(image != NULL);
	second = MapViewOfFile(image, FILE_MAP_READ, 0, 0, 0);
	CHECK(second != NULL);
	CloseHandle(image);
	CloseHandle(other);
	if (second) {
		CHECK(!memcmp(second, data, size));
		view[12345] ^= 0xff;
		data[12345] ^= 0xff;
		CHECK(second[12345] == data[12345]);

		/* What is written to the file gets into the views, sooner or later.  Dokan tries to drop the
		 * cached data before it writes, which isn't possible while there are views. */
		CHECK(FlushViewOfFile(view, 0));
		if (!dokan)
			memset(data + 50000, 0x77, 10000);
		CHECK(SetFilePointer(file, 50000, NULL, FILE_BEGIN) == 50000);
		CHECK(WriteFile(file, data + 50000, 10000, &done, NULL) && done == 10000);
		for (i = 0; i < 200 && memcmp(second, data, size); i++)
			Sleep(10);
		diff = first_difference(data, second, size);
		CHECK(diff == size, "different at %lu", diff);
		diff = first_difference(data, view, size);
		CHECK(diff == size, "different at %lu", diff);
	}

	/* the file is in use */
	pos.QuadPart = 5000;
	CHECK(SetFilePointerEx(file, pos, NULL, FILE_BEGIN));
	SetLastError(0);
	CHECK(!SetEndOfFile(file) && GetLastError() == ERROR_USER_MAPPED_FILE);
	CHECK(GetFileSize(file, NULL) == size);
	SetLastError(0);
	CHECK(!DeleteFileW(path(L"mapped")));

	/* it can grow, though */
	pos.QuadPart = size + 5000;
	CHECK(SetFilePointerEx(file, pos, NULL, FILE_BEGIN));
	CHECK(SetEndOfFile(file));
	CHECK(GetFileSize(file, NULL) == size + 5000);

	if (second)
		UnmapViewOfFile(second);
	CloseHandle(mapping);

	/* the view is enough to keep it */
	view[1] ^= 0xff;
	data[1] ^= 0xff;
	SetLastError(0);
	CHECK(!DeleteFileW(path(L"mapped")));
	UnmapViewOfFile(view);
	CHECK(read_file(L"mapped", back, size) == size);
	diff = first_difference(data, back, size);
	CHECK(diff == size, "different at %lu", diff);

	/* now it can be shorter */
	pos.QuadPart = 5000;
	CHECK(SetFilePointerEx(file, pos, NULL, FILE_BEGIN));
	CHECK(SetEndOfFile(file));

	/* changes that the file doesn't get */
	mapping = CreateFileMappingW(file, NULL, PAGE_WRITECOPY, 0, 0, NULL);
	CHECK(mapping != NULL);
	view = MapViewOfFile(mapping, FILE_MAP_COPY, 0, 0, 0);
	CHECK(view != NULL);
	if (view) {
		CHECK(!memcmp(view, data, 5000));
		CHECK(!view[5000]);
		memset(view, 0x11, 5000);
		CHECK(FlushViewOfFile(view, 0));
		CHECK(GetMappedFileNameW(GetCurrentProcess(), view, name, MAX_PATH));
		CHECK(wcsstr(name, L"\\mapped") != NULL, "%ls", name);
		UnmapViewOfFile(view);
	}
	CloseHandle(mapping);
	CHECK(read_file(L"mapped", back, size) == 5000);
	CHECK(!memcmp(back, data, 5000));

	/* that's not a program */
	SetLastError(0);
	CHECK(!CreateFileMappingW(file, NULL, PAGE_READONLY | SEC_IMAGE, 0, 0, NULL) && GetLastError() == ERROR_BAD_EXE_FORMAT);

	/* without the right to write, or to read */
	other = open_file(L"mapped", GENERIC_READ, OPEN_EXISTING, 0);
	SetLastError(0);
	CHECK(!CreateFileMappingW(other, NULL, PAGE_READWRITE, 0, 0, NULL) && GetLastError() == ERROR_ACCESS_DENIED);
	CloseHandle(other);
	other = open_file(L"mapped", GENERIC_WRITE, OPEN_EXISTING, 0);
	SetLastError(0);
	CHECK(!CreateFileMappingW(other, NULL, PAGE_READONLY, 0, 0, NULL) && GetLastError() == ERROR_ACCESS_DENIED);
	CloseHandle(other);
done:
	CloseHandle(file);
	/* Dokan's mirror has marked its own file by now, although that attempt has failed */
	CHECK(DeleteFileW(path(L"mapped")) || dokan);
	free(data);
	free(back);
}

static void test_program(void)
{
	STARTUPINFOW si = { .cb = sizeof(si) };
	PROCESS_INFORMATION pi;
	WCHAR command[MAX_PATH];
	HMODULE module;
	DWORD code = 0;

	CHECK(CopyFileW(self, path(L"program.exe"), FALSE));
	swprintf(command, MAX_PATH, L"\"%ls\" child", path(L"program.exe"));
	if (CreateProcessW(NULL, command, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, base, &si, &pi)) {
		/* it's in use */
		SetLastError(0);
		CHECK(!DeleteFileW(path(L"program.exe")) && GetLastError() == ERROR_ACCESS_DENIED);
		if (!dokan) {
			SetLastError(0);
			CHECK(open_file(L"program.exe", GENERIC_WRITE, OPEN_EXISTING, 0) == INVALID_HANDLE_VALUE &&
			      GetLastError() == ERROR_SHARING_VIOLATION);
		}
		ResumeThread(pi.hThread);
		CHECK(!WaitForSingleObject(pi.hProcess, 30000));
		CHECK(GetExitCodeProcess(pi.hProcess, &code) && code == 42, "exit code %#lx", code);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	} else {
		CHECK(0, "%ls doesn't start", command);
	}

	/* not a library of the system: that one may be loaded already */
	CHECK(CopyFileW(self, path(L"library.dll"), FALSE));
	module = LoadLibraryW(path(L"library.dll"));
	CHECK(module != NULL);
	if (module) {
		CHECK(module != GetModuleHandleW(NULL) && !memcmp(module, "MZ", 2));
		command[0] = 0;
		GetModuleFileNameW(module, command, MAX_PATH);
		CHECK(!lstrcmpiW(command, path(L"library.dll")), "%ls", command);
		FreeLibrary(module);
	}
	CHECK(DeleteFileW(path(L"library.dll")));
	CHECK(DeleteFileW(path(L"program.exe")) || dokan);
}

static void test_security(void)
{
	char buffer[1024];
	SECURITY_DESCRIPTOR *sd = (SECURITY_DESCRIPTOR *)buffer;
	DWORD size = 0;
	PSID owner = NULL;
	BOOL defaulted;

	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
	HANDLE file;

	/* Dokan's example has no security descriptor for files that are created without one */
	if (dokan)
		CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;FA;;;WD)", SDDL_REVISION_1,
									   &sa.lpSecurityDescriptor, NULL));
	file = CreateFileW(path(L"secured"), GENERIC_WRITE, 0, &sa, CREATE_NEW, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	CloseHandle(file);
	CHECK(GetFileSecurityW(path(L"secured"), OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, sd,
			       sizeof(buffer), &size));
	CHECK(IsValidSecurityDescriptor(sd));
	CHECK(GetSecurityDescriptorOwner(sd, &owner, &defaulted) && owner && IsValidSid(owner));
	if (dokan) {
		ACL *acl = NULL;
		ACCESS_ALLOWED_ACE *ace = NULL;
		BOOL present = FALSE;

		CHECK(GetSecurityDescriptorDacl(sd, &present, &acl, &defaulted) && present && acl);
		CHECK(acl && acl->AceCount == 1 && GetAce(acl, 0, (void **)&ace) &&
		      ace->Mask == FILE_ALL_ACCESS && IsWellKnownSid(&ace->SidStart, WinWorldSid));
		LocalFree(sa.lpSecurityDescriptor);
	}
	CHECK(SetFileSecurityW(path(L"secured"), DACL_SECURITY_INFORMATION, sd));
	CHECK(DeleteFileW(path(L"secured")));
}

struct thread_info {
	int index;
	int errors;
	const char *what;  /* the first one */
	DWORD code;
};

static void thread_check(struct thread_info *info, BOOL ok, const char *what)
{
	if (!ok && !info->errors++) {
		info->what = what;
		info->code = GetLastError();
	}
}

static unsigned __stdcall busy_thread(void *arg)
{
	struct thread_info *info = arg;
	BYTE data[5000], back[5000];
	WCHAR name[32];
	int i;

	for (i = 0; i < 60; i++) {
		DWORD size = 1 + (i * 811 + info->index * 77) % sizeof(data);

		swprintf(name, ARRAYSIZE(name), L"thread%d-%d", info->index, i % 5);
		fill(data, size, i + info->index);
		thread_check(info, write_file(name, data, size), "writing");
		thread_check(info, read_file(name, back, sizeof(back)) == size, "reading");
		thread_check(info, !memcmp(data, back, size), "comparing");
		if (i % 5 == 4)
			thread_check(info, DeleteFileW(path(name)), "deleting");
	}
	for (i = 0; i < 4; i++) {
		swprintf(name, ARRAYSIZE(name), L"thread%d-%d", info->index, i);
		thread_check(info, DeleteFileW(path(name)), "deleting at the end");
	}
	return 0;
}

static void test_threads(void)
{
	struct thread_info info[8] = { 0 };
	HANDLE threads[8];
	int i;

	for (i = 0; i < 8; i++) {
		info[i].index = i;
		threads[i] = (HANDLE)_beginthreadex(NULL, 0, busy_thread, &info[i], 0, NULL);
	}
	CHECK(!WaitForMultipleObjects(8, threads, TRUE, 120000));
	for (i = 0; i < 8; i++) {
		CHECK(!info[i].errors, "thread %d: %d errors, first one while %s, error %lu", i, info[i].errors, info[i].what,
		      info[i].code);
		CloseHandle(threads[i]);
	}
}

/* the names of single tests can follow the drive */
static BOOL is_wanted(int argc, WCHAR **argv, const WCHAR *name)
{
	int i;

	for (i = 2; i < argc; i++)
		if (!lstrcmpW(argv[i], name))
			return TRUE;
	return argc <= 2;
}

int wmain(int argc, WCHAR **argv)
{
	WCHAR temp[MAX_PATH];

	if (argc > 1 && !wcscmp(argv[1], L"child"))
		return 42;

	GetModuleFileNameW(NULL, self, MAX_PATH);
	if (argc > 1) {
		lstrcpynW(root, argv[1], MAX_PATH - 1);
		if (root[lstrlenW(root) - 1] != '\\')
			lstrcatW(root, L"\\");
	} else {
		GetTempPathW(MAX_PATH, temp);
		GetVolumePathNameW(temp, root, MAX_PATH);
	}
	swprintf(base, MAX_PATH, L"%lsfsdrive%lx%lx", argc > 1 ? root : temp, GetCurrentProcessId(), GetTickCount());
	if (!CreateDirectoryW(base, NULL)) {
		printf("cannot create %ls, error %lu\n", base, GetLastError());
		return 125;
	}
	lstrcatW(base, L"\\");

	CreateDirectoryW(path(L"Case"), NULL);
	case_sensitive = GetFileAttributesW(path(L"case")) == INVALID_FILE_ATTRIBUTES;
	RemoveDirectoryW(path(L"Case"));
	GetVolumeInformationW(root, temp, MAX_PATH, NULL, NULL, NULL, NULL, 0);
	dokan = !_wcsnicmp(temp, L"dokan", 5);

#define RUN_IF(fn) if (is_wanted(argc, argv, L## #fn)) RUN(fn)
	RUN_IF(test_volume);
	RUN_IF(test_create);
	RUN_IF(test_read_write);
	RUN_IF(test_overlapped);
	RUN_IF(test_attributes);
	RUN_IF(test_mount_points);
	RUN_IF(test_directories);
	RUN_IF(test_rename);
	RUN_IF(test_links);
	RUN_IF(test_symbolic_links);
	RUN_IF(test_sparse);
	RUN_IF(test_locks);
	RUN_IF(test_changes);
	RUN_IF(test_mapping);
	RUN_IF(test_mapping_changes);
	RUN_IF(test_security);
	RUN_IF(test_program);
	RUN_IF(test_threads);

	base[lstrlenW(base) - 1] = 0;
	CHECK(RemoveDirectoryW(base));
	return finish("fsdrive");
}
