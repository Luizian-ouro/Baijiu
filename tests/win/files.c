/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Files on normal drives: what programs expect beyond what Wine does (fsdrive.c has the basics) */
#include "wintest.h"
#include <winioctl.h>
#include <stddef.h>

static WCHAR dir[MAX_PATH], self[MAX_PATH];

static const WCHAR *path(const WCHAR *name)
{
	static WCHAR buffers[4][MAX_PATH * 2];
	static int n;
	WCHAR *ret = buffers[n++ % 4];

	swprintf(ret, MAX_PATH * 2, L"%ls\\%ls", dir, name);
	return ret;
}

static HANDLE create(const WCHAR *name, DWORD flags)
{
	return CreateFileW(path(name), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE |
			   FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, flags, NULL);
}

static HANDLE start_child(const WCHAR *args)
{
	STARTUPINFOW si = { .cb = sizeof(si) };
	PROCESS_INFORMATION pi;
	WCHAR cmd[MAX_PATH * 3];

	swprintf(cmd, ARRAYSIZE(cmd), L"\"%ls\" %ls", self, args);
	if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
		return NULL;
	CloseHandle(pi.hThread);
	return pi.hProcess;
}

static IO_STATUS_BLOCK *apc_io;

static void NTAPI lock_apc(void *context, IO_STATUS_BLOCK *io, ULONG reserved)
{
	(void)reserved;
	if (context == lock_apc)
		apc_io = io;
}

#define PENDING(x) (SetLastError(0), !(x) && GetLastError() == ERROR_IO_PENDING)

static void test_lock_waits(void)
{
	OVERLAPPED ov[4] = {{0}}, *result;
	HANDLE a, b, c, port, process, event;
	NTSTATUS (NTAPI *lock)(HANDLE, HANDLE, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *, LARGE_INTEGER *,
			       LARGE_INTEGER *, ULONG *, BOOLEAN, BOOLEAN) =
		(void *)GetProcAddress(GetModuleHandleW(L"ntdll"), "NtLockFile");
	LARGE_INTEGER offset = { .QuadPart = 0 }, count = { .QuadPart = 10 };
	WCHAR args[MAX_PATH * 2];
	IO_STATUS_BLOCK io;
	NTSTATUS status;
	ULONG_PTR key;
	DWORD size;
	int i;

	for (i = 0; i < 4; i++)
		ov[i].hEvent = CreateEventW(NULL, TRUE, TRUE, NULL);
	a = create(L"locks", FILE_FLAG_OVERLAPPED);
	b = create(L"locks", FILE_FLAG_OVERLAPPED);
	c = create(L"locks", FILE_FLAG_OVERLAPPED);

	/* without a conflict it's done at once */
	CHECK(LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov[0]));
	CHECK(WaitForSingleObject(ov[0].hEvent, 0) == WAIT_OBJECT_0);

	/* shared ones all get the lock when the exclusive one goes, the exclusive one behind them has to wait */
	CHECK(PENDING(LockFileEx(b, 0, 0, 5, 0, &ov[1])));
	CHECK(PENDING(LockFileEx(c, 0, 0, 5, 0, &ov[2])));
	CHECK(PENDING(LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 5, 0, &ov[3])));
	CHECK(WaitForSingleObject(ov[1].hEvent, 50) == WAIT_TIMEOUT);
	SetLastError(0);
	CHECK(!GetOverlappedResult(b, &ov[1], &size, FALSE) && GetLastError() == ERROR_IO_INCOMPLETE);
	CHECK(UnlockFileEx(a, 0, 10, 0, &ov[0]));
	CHECK(WaitForSingleObject(ov[1].hEvent, 5000) == WAIT_OBJECT_0);
	CHECK(WaitForSingleObject(ov[2].hEvent, 5000) == WAIT_OBJECT_0);
	CHECK(GetOverlappedResult(b, &ov[1], &size, FALSE) && !size);
	CHECK(GetOverlappedResult(c, &ov[2], &size, FALSE) && !size);
	CHECK(WaitForSingleObject(ov[3].hEvent, 50) == WAIT_TIMEOUT);
	CHECK(UnlockFileEx(b, 0, 5, 0, &ov[1]));
	CHECK(WaitForSingleObject(ov[3].hEvent, 50) == WAIT_TIMEOUT);
	CloseHandle(c);	/* that unlocks as well */
	CHECK(WaitForSingleObject(ov[3].hEvent, 5000) == WAIT_OBJECT_0);
	CHECK(GetOverlappedResult(a, &ov[3], &size, FALSE));
	SetLastError(0);
	CHECK(!LockFileEx(b, LOCKFILE_FAIL_IMMEDIATELY, 0, 5, 0, &ov[1]) && GetLastError() == ERROR_LOCK_VIOLATION);

	/* cancel */
	CHECK(PENDING(LockFileEx(b, LOCKFILE_EXCLUSIVE_LOCK, 0, 5, 0, &ov[1])));
	CHECK(PENDING(LockFileEx(b, LOCKFILE_EXCLUSIVE_LOCK, 0, 5, 0, &ov[2])));
	CHECK(CancelIoEx(b, &ov[1]));
	SetLastError(0);
	CHECK(!GetOverlappedResult(b, &ov[1], &size, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED);
	CHECK(WaitForSingleObject(ov[2].hEvent, 0) == WAIT_TIMEOUT);
	CHECK(UnlockFileEx(a, 0, 5, 0, &ov[3]));
	CHECK(GetOverlappedResult(b, &ov[2], &size, TRUE));
	CHECK(UnlockFileEx(b, 0, 5, 0, &ov[2]));
	SetLastError(0);
	CHECK(!UnlockFileEx(b, 0, 5, 0, &ov[2]) && GetLastError() == ERROR_NOT_LOCKED);

	/* closing the file with a wait in progress */
	CHECK(LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov[0]));
	CHECK(PENDING(LockFileEx(b, LOCKFILE_EXCLUSIVE_LOCK, 0, 5, 0, &ov[1])));
	CloseHandle(b);
	CHECK(WaitForSingleObject(ov[1].hEvent, 5000) == WAIT_OBJECT_0);
	CHECK(UnlockFileEx(a, 0, 10, 0, &ov[0]));
	CHECK(LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov[0]));

	/* completion port */
	b = create(L"locks", FILE_FLAG_OVERLAPPED);
	port = CreateIoCompletionPort(b, NULL, 123, 0);
	CHECK(port != NULL);
	CHECK(PENDING(LockFileEx(b, LOCKFILE_EXCLUSIVE_LOCK, 0, 5, 0, &ov[1])));
	CHECK(!GetQueuedCompletionStatus(port, &size, &key, &result, 20) && !result);
	CHECK(UnlockFileEx(a, 0, 10, 0, &ov[0]));
	CHECK(GetQueuedCompletionStatus(port, &size, &key, &result, 5000));
	CHECK(result == &ov[1] && key == 123 && !size, "%p %d %ld", result, (int)key, size);
	CloseHandle(b);
	CloseHandle(port);

	/* APC */
	b = create(L"locks", FILE_FLAG_OVERLAPPED);
	CHECK(LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov[0]));
	event = CreateEventW(NULL, TRUE, FALSE, NULL);
	status = lock(b, event, lock_apc, lock_apc, &io, &offset, &count, NULL, FALSE, TRUE);
	CHECK(status == STATUS_PENDING, "%lx", status);
	CHECK(SleepEx(20, TRUE) == 0);
	CHECK(UnlockFileEx(a, 0, 10, 0, &ov[0]));
	CHECK(SleepEx(5000, TRUE) == WAIT_IO_COMPLETION);
	CHECK(apc_io == &io);
	CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
	CHECK(!io.Status && !io.Information);
	CloseHandle(event);
	CloseHandle(b);

	/* another process has the lock and dies */
	swprintf(args, ARRAYSIZE(args), L"lock \"%ls\"", path(L"locks"));
	ResetEvent(ov[0].hEvent);
	event = CreateEventW(NULL, TRUE, FALSE, L"lsw_files_locked");
	process = start_child(args);
	CHECK(process != NULL);
	CHECK(WaitForSingleObject(event, 60000) == WAIT_OBJECT_0);
	CHECK(PENDING(LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov[0])));
	CHECK(WaitForSingleObject(ov[0].hEvent, 50) == WAIT_TIMEOUT);
	TerminateProcess(process, 0);
	CHECK(WaitForSingleObject(ov[0].hEvent, 5000) == WAIT_OBJECT_0);
	CHECK(GetOverlappedResult(a, &ov[0], &size, FALSE));
	CloseHandle(process);

	/* and one that dies while it's waiting */
	ResetEvent(event);
	swprintf(args, ARRAYSIZE(args), L"wait \"%ls\"", path(L"locks"));
	process = start_child(args);
	CHECK(WaitForSingleObject(event, 60000) == WAIT_OBJECT_0);
	TerminateProcess(process, 0);
	CHECK(WaitForSingleObject(process, 5000) == WAIT_OBJECT_0);
	CHECK(UnlockFileEx(a, 0, 10, 0, &ov[0]));
	CHECK(LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov[0]));
	CloseHandle(process);
	CloseHandle(event);

	CloseHandle(a);
	for (i = 0; i < 4; i++)
		CloseHandle(ov[i].hEvent);
	CHECK(DeleteFileW(path(L"locks")));
}

static int child(int argc, WCHAR **argv)
{
	OVERLAPPED ov = {0};
	HANDLE file, event;

	if (argc < 3)
		return 1;
	file = CreateFileW(argv[2], GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE |
			   FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	event = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"lsw_files_locked");
	LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov);
	SetEvent(event);
	Sleep(60000);
	return 0;
}

/* the drives also have names with GUIDs */
static void test_volume_names(void)
{
	WCHAR volume[60], name[MAX_PATH * 2], final[MAX_PATH * 2], root[4] = { dir[0], ':', '\\', 0 }, *file;
	BY_HANDLE_FILE_INFORMATION info1, info2;
	WIN32_FIND_DATAW data;
	HANDLE handle, find;
	DWORD len;

	CloseHandle(create(L"volume.txt", 0));
	CHECK(GetVolumeNameForVolumeMountPointW(root, volume, ARRAYSIZE(volume)));
	swprintf(name, ARRAYSIZE(name), L"%ls%ls", volume, path(L"volume.txt") + 3);
	CHECK(GetFileAttributesW(name) != INVALID_FILE_ATTRIBUTES, "%ls", name);
	handle = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(handle != INVALID_HANDLE_VALUE);
	CHECK(GetFileInformationByHandle(handle, &info1));
	len = GetFinalPathNameByHandleW(handle, final, ARRAYSIZE(final), VOLUME_NAME_GUID);
	CHECK(len && len < ARRAYSIZE(final) && !wcsnicmp(final, volume, wcslen(volume)), "%ls", final);
	CloseHandle(handle);
	handle = create(L"volume.txt", 0);
	CHECK(GetFileInformationByHandle(handle, &info2));
	CHECK(info1.nFileIndexLow == info2.nFileIndexLow && info1.nFileIndexHigh == info2.nFileIndexHigh);
	CloseHandle(handle);

	/* new ones, with the name in another case */
	file = wcsrchr(name, '\\') + 1;
	wcscpy(file, L"volume2.txt");
	CharUpperBuffW(name + 4, 6);
	handle = CreateFileW(name, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
	CHECK(handle != INVALID_HANDLE_VALUE);
	CloseHandle(handle);
	CHECK(GetFileAttributesW(path(L"volume2.txt")) != INVALID_FILE_ATTRIBUTES);
	wcscpy(file, L"volume*");
	find = FindFirstFileW(name, &data);
	CHECK(find != INVALID_HANDLE_VALUE);
	CHECK(FindNextFileW(find, &data));
	CHECK(!FindNextFileW(find, &data) && GetLastError() == ERROR_NO_MORE_FILES);
	FindClose(find);
	wcscpy(file, L"missing");
	SetLastError(0);
	CHECK(GetFileAttributesW(name) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND);
	wcscpy(file, L"volume2.txt");
	CHECK(DeleteFileW(name));

	/* the drive mounted in a folder */
	CHECK(CreateDirectoryW(path(L"mounted"), NULL));
	swprintf(name, ARRAYSIZE(name), L"%ls\\", path(L"mounted"));
	CHECK(SetVolumeMountPointW(name, volume));
	CHECK(GetFileAttributesW(path(L"mounted")) & FILE_ATTRIBUTE_REPARSE_POINT);
	wcscat(name, path(L"volume.txt") + 3);
	CHECK(GetFileAttributesW(name) != INVALID_FILE_ATTRIBUTES);
	handle = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(handle != INVALID_HANDLE_VALUE);
	CloseHandle(handle);
	swprintf(name, ARRAYSIZE(name), L"%ls\\", path(L"mounted"));
	CHECK(DeleteVolumeMountPointW(name));
	CHECK(GetFileAttributesW(path(L"volume.txt")) != INVALID_FILE_ATTRIBUTES);
	CHECK(RemoveDirectoryW(path(L"mounted")));
	CHECK(DeleteFileW(path(L"volume.txt")));

	/* a volume that doesn't exist */
	SetLastError(0);
	handle = CreateFileW(L"\\\\?\\Volume{12345678-1234-1234-1234-123456789012}\\x", GENERIC_READ, 0, NULL,
			     OPEN_EXISTING, 0, NULL);
	CHECK(handle == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PATH_NOT_FOUND);
}

static void test_find(void)
{
	WIN32_FIND_DATAW data;
	HANDLE find;
	int count;

	/* *.* means everything */
	CloseHandle(create(L"noext", 0));
	find = FindFirstFileW(path(L"*.*"), &data);
	CHECK(find != INVALID_HANDLE_VALUE);
	for (count = 1; FindNextFileW(find, &data); count++)
		;
	CHECK(count == 3, "%d", count);

	/* the search doesn't keep anyone from deleting the directory's files */
	CHECK(DeleteFileW(path(L"noext")));
	FindClose(find);

	/* nor the directory itself */
	CHECK(CreateDirectoryW(path(L"sub"), NULL));
	find = FindFirstFileW(path(L"sub\\*"), &data);
	CHECK(find != INVALID_HANDLE_VALUE);
	CHECK(RemoveDirectoryW(path(L"sub")));
	FindClose(find);
	CHECK(GetFileAttributesW(path(L"sub")) == INVALID_FILE_ATTRIBUTES);
}

static void test_attributes(void)
{
	FILETIME time = { 0, 0x01d00000 }, time2;
	HANDLE a, b;
	DWORD size;

	CloseHandle(create(L"attr", 0));
	CHECK(SetFileAttributesW(path(L"attr"), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_READONLY));
	SetLastError(0);
	a = CreateFileW(path(L"attr"), GENERIC_WRITE, 7, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(a == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
	a = CreateFileW(path(L"attr"), FILE_WRITE_ATTRIBUTES, 7, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(a != INVALID_HANDLE_VALUE);
	/* changing the time leaves the attributes alone */
	CHECK(SetFileTime(a, NULL, NULL, &time));
	CloseHandle(a);
	CHECK((GetFileAttributesW(path(L"attr")) & 0x27) == 3 ||
	      (GetFileAttributesW(path(L"attr")) & 0x27) == 0x23, "%lx", GetFileAttributesW(path(L"attr")));
	a = CreateFileW(path(L"attr"), GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(GetFileTime(a, NULL, NULL, &time2) && !CompareFileTime(&time, &time2));
	CloseHandle(a);
	CHECK(SetFileAttributesW(path(L"attr"), FILE_ATTRIBUTE_NORMAL));

	/* handles know the new name after a rename through another one */
	a = create(L"attr", 0);
	b = create(L"attr", 0);
	{
		WCHAR name[MAX_PATH * 2];
		struct { FILE_RENAME_INFO info; WCHAR more[MAX_PATH]; } rename = {0};

		wcscpy(rename.info.FileName, path(L"attr2"));
		rename.info.FileNameLength = wcslen(rename.info.FileName) * sizeof(WCHAR);
		CHECK(SetFileInformationByHandle(a, FileRenameInfo, &rename, sizeof(rename)));
		size = GetFinalPathNameByHandleW(b, name, ARRAYSIZE(name), 0);
		CHECK(size && size < ARRAYSIZE(name) && !wcscmp(wcsrchr(name, '\\'), L"\\attr2"), "%ls", name);
	}
	CloseHandle(a);
	CloseHandle(b);
	CHECK(DeleteFileW(path(L"attr2")));
}

/* files with holes */
static void test_sparse(void)
{
	FILE_ALLOCATED_RANGE_BUFFER query, ranges[4];
	FILE_ZERO_DATA_INFORMATION zero;
	static char buffer[0x10000];
	LARGE_INTEGER size, pos;
	DWORD flags = 0, count, i, sum = 0;
	WCHAR root[4] = { dir[0], ':', '\\', 0 };
	HANDLE file;
	BOOL ret;

	CHECK(GetVolumeInformationW(root, NULL, 0, NULL, NULL, &flags, NULL, 0), "error %lu", GetLastError());
	CHECK(flags & FILE_SUPPORTS_SPARSE_FILES, "no sparse files: %#lx", flags);
	CHECK(flags & FILE_SUPPORTS_REPARSE_POINTS, "no links: %#lx", flags);
	CHECK(flags & FILE_UNICODE_ON_DISK, "no Unicode: %#lx", flags);

	file = create(L"sparse.bin", FILE_FLAG_DELETE_ON_CLOSE);
	CHECK(file != INVALID_HANDLE_VALUE, "error %lu", GetLastError());
	CHECK(DeviceIoControl(file, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &count, NULL), "error %lu", GetLastError());

	/* an empty file has no ranges */
	query.FileOffset.QuadPart = 0;
	query.Length.QuadPart = 0x1000000;
	count = 0xdead;
	ret = DeviceIoControl(file, FSCTL_QUERY_ALLOCATED_RANGES, &query, sizeof(query), ranges, sizeof(ranges), &count, NULL);
	CHECK(ret && !count, "ret %d error %lu, %lu bytes", ret, GetLastError(), count);

	/* two parts with data: 0-64K and 1M-1M+64K, the file ends at 4 MB */
	memset(buffer, 0x55, sizeof(buffer));
	WriteFile(file, buffer, sizeof(buffer), &count, NULL);
	pos.QuadPart = 0x100000;
	SetFilePointerEx(file, pos, NULL, FILE_BEGIN);
	WriteFile(file, buffer, sizeof(buffer), &count, NULL);
	size.QuadPart = 0x400000;
	SetFilePointerEx(file, size, NULL, FILE_BEGIN);
	CHECK(SetEndOfFile(file), "error %lu", GetLastError());

	pos.QuadPart = 0x1234;
	SetFilePointerEx(file, pos, NULL, FILE_BEGIN);
	ret = DeviceIoControl(file, FSCTL_QUERY_ALLOCATED_RANGES, &query, sizeof(query), ranges, sizeof(ranges), &count, NULL);
	CHECK(ret, "error %lu", GetLastError());
	CHECK(count == 2 * sizeof(*ranges), "%lu bytes", count);
	CHECK(!ranges[0].FileOffset.QuadPart && ranges[0].Length.QuadPart == 0x10000, "range %#llx + %#llx",
	      ranges[0].FileOffset.QuadPart, ranges[0].Length.QuadPart);
	CHECK(ranges[1].FileOffset.QuadPart == 0x100000 && ranges[1].Length.QuadPart == 0x10000, "range %#llx + %#llx",
	      ranges[1].FileOffset.QuadPart, ranges[1].Length.QuadPart);
	pos.QuadPart = 0;
	SetFilePointerEx(file, pos, &pos, FILE_CURRENT);
	CHECK(pos.QuadPart == 0x1234, "the file position moved to %#llx", pos.QuadPart);

	/* not enough room, and only a part of the file */
	SetLastError(0);
	ret = DeviceIoControl(file, FSCTL_QUERY_ALLOCATED_RANGES, &query, sizeof(query), ranges, sizeof(*ranges), &count, NULL);
	CHECK(!ret && GetLastError() == ERROR_MORE_DATA && count == sizeof(*ranges), "ret %d error %lu, %lu bytes",
	      ret, GetLastError(), count);
	query.FileOffset.QuadPart = 0x8000;
	query.Length.QuadPart = 0x10000;
	ret = DeviceIoControl(file, FSCTL_QUERY_ALLOCATED_RANGES, &query, sizeof(query), ranges, sizeof(ranges), &count, NULL);
	CHECK(ret && count == sizeof(*ranges) && ranges[0].FileOffset.QuadPart == 0x8000 &&
	      ranges[0].Length.QuadPart == 0x8000, "ret %d error %lu, %lu bytes, range %#llx + %#llx", ret, GetLastError(),
	      count, ranges[0].FileOffset.QuadPart, ranges[0].Length.QuadPart);
	query.FileOffset.QuadPart = -1;
	SetLastError(0);
	ret = DeviceIoControl(file, FSCTL_QUERY_ALLOCATED_RANGES, &query, sizeof(query), ranges, sizeof(ranges), &count, NULL);
	CHECK(!ret && GetLastError() == ERROR_INVALID_PARAMETER, "ret %d error %lu", ret, GetLastError());

	/* zeros in the middle of the data, and beyond the end of the file */
	zero.FileOffset.QuadPart = 0x101000;
	zero.BeyondFinalZero.QuadPart = 0x10f000;
	CHECK(DeviceIoControl(file, FSCTL_SET_ZERO_DATA, &zero, sizeof(zero), NULL, 0, &count, NULL), "error %lu", GetLastError());
	pos.QuadPart = 0x100000;
	SetFilePointerEx(file, pos, NULL, FILE_BEGIN);
	CHECK(ReadFile(file, buffer, sizeof(buffer), &count, NULL) && count == sizeof(buffer), "error %lu", GetLastError());
	for (i = 0; i < sizeof(buffer); i++)
		sum += buffer[i];
	CHECK(sum == 0x2000 * 0x55 && !buffer[0x1000] && !buffer[0xefff] && buffer[0xfff] == 0x55 && buffer[0xf000] == 0x55,
	      "sum %#lx", sum);
	zero.FileOffset.QuadPart = 0x3f0000;
	zero.BeyondFinalZero.QuadPart = 0x500000;
	CHECK(DeviceIoControl(file, FSCTL_SET_ZERO_DATA, &zero, sizeof(zero), NULL, 0, &count, NULL), "error %lu", GetLastError());
	CHECK(GetFileSizeEx(file, &size) && size.QuadPart == 0x400000, "the size changed to %#llx", size.QuadPart);
	zero.BeyondFinalZero.QuadPart = 0;
	SetLastError(0);
	ret = DeviceIoControl(file, FSCTL_SET_ZERO_DATA, &zero, sizeof(zero), NULL, 0, &count, NULL);
	CHECK(!ret && GetLastError() == ERROR_INVALID_PARAMETER, "ret %d error %lu", ret, GetLastError());
	CloseHandle(file);
}

int wmain(int argc, WCHAR **argv)
{
	WCHAR temp[MAX_PATH];

	if (argc > 1)
		return child(argc, argv);
	GetModuleFileNameW(NULL, self, MAX_PATH);
	GetTempPathW(MAX_PATH, temp);
	GetLongPathNameW(temp, temp, MAX_PATH);
	swprintf(dir, MAX_PATH, L"%lslsw files %lu", temp, GetCurrentProcessId());
	CHECK(CreateDirectoryW(dir, NULL));
	RUN(test_lock_waits);
	RUN(test_volume_names);
	RUN(test_find);
	RUN(test_attributes);
	RUN(test_sparse);
	CHECK(RemoveDirectoryW(dir));
	return finish("files");
}
