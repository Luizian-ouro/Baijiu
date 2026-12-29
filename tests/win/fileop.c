/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* One operation on a file, for commands.py.  The exit code is the error.
 *
 * usage: fileop <operation> <path> [<path>]
 */
#include <winsock2.h>
#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include <stdio.h>

static int shell_operation(UINT function, const WCHAR *from, const WCHAR *to)
{
	static WCHAR source[4096], dest[4096];  /* with two zeros at the end */
	SHFILEOPSTRUCTW op = { 0 };

	wcsncpy(source, from, ARRAYSIZE(source) - 2);
	if (to)
		wcsncpy(dest, to, ARRAYSIZE(dest) - 2);
	op.wFunc = function;
	op.pFrom = source;
	op.pTo = dest;
	op.fFlags = FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_NOCONFIRMMKDIR;
	return SHFileOperationW(&op);
}

static int open_file(const WCHAR *path, DWORD access, DWORD flags)
{
	HANDLE file = CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, flags, NULL);

	if (file == INVALID_HANDLE_VALUE)
		return GetLastError();
	CloseHandle(file);
	return 0;
}

struct link {
	DWORD tag;
	WORD length, reserved;
	WORD target_offset, target_length, print_offset, print_length;
	DWORD flags;
	WCHAR path[8192];
};

/* what the handle of a link tells about it */
static int read_link(const WCHAR *path)
{
	static struct link link;
	HANDLE file = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
				  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	FILE_ATTRIBUTE_TAG_INFO info = { 0 };
	DWORD size, small, ret = 0;

	if (file == INVALID_HANDLE_VALUE)
		return GetLastError();
	if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &info, sizeof(info)))
		ret = GetLastError();
	else if (!DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, NULL, 0, &link, sizeof(link), &size, NULL))
		ret = GetLastError();
	else if (size != 8 + link.length || link.tag != info.ReparseTag || link.tag != IO_REPARSE_TAG_SYMLINK)
		ret = 1000;
	else if (DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, NULL, 0, &link, 8, &small, NULL) ||
		 GetLastError() != ERROR_MORE_DATA || small != 8)
		ret = 1001;
	else if (DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, NULL, 0, &link, 7, &small, NULL) ||
		 GetLastError() != ERROR_INSUFFICIENT_BUFFER)
		ret = 1002;
	else
		printf("%lx %lx %.*ls|%.*ls\n", info.FileAttributes, link.flags, link.target_length / 2, link.path + link.target_offset / 2,
		       link.print_length / 2, link.path + link.print_offset / 2);
	CloseHandle(file);
	return ret;
}

int main(void)
{
	int argc;
	WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	const WCHAR *op = argc > 1 ? argv[1] : L"", *path = argc > 2 ? argv[2] : L"", *to = argc > 3 ? argv[3] : NULL;
	WIN32_FIND_DATAW data;
	HANDLE file;
	int ret;

	if (!wcscmp(op, L"delete"))
		return DeleteFileW(path) ? 0 : GetLastError();
	if (!wcscmp(op, L"rmdir"))
		return RemoveDirectoryW(path) ? 0 : GetLastError();
	if (!wcscmp(op, L"move"))
		return MoveFileExW(path, to, MOVEFILE_REPLACE_EXISTING) ? 0 : GetLastError();
	if (!wcscmp(op, L"onclose"))
		return open_file(path, DELETE, FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT);
	if (!wcscmp(op, L"onclose-target"))
		return open_file(path, DELETE, FILE_FLAG_DELETE_ON_CLOSE);
	if (!wcscmp(op, L"readlink"))
		return read_link(path);
	/* while another handle doesn't allow deletion of the file */
	if (!wcscmp(op, L"delete-open")) {
		file = CreateFileW(to, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		if (file == INVALID_HANDLE_VALUE)
			return GetLastError();
		ret = DeleteFileW(path) ? 0 : GetLastError();
		CloseHandle(file);
		return ret;
	}
	/* what programs do to learn about the file system that a file is on */
	if (!wcscmp(op, L"volume")) {
		WCHAR root[MAX_PATH], label[MAX_PATH], fs[32];
		DWORD serial = 0, name_len, flags;

		if (!GetVolumePathNameW(path, root, MAX_PATH) ||
		    !GetVolumeInformationW(root, label, MAX_PATH, &serial, &name_len, &flags, fs, 32))
			return GetLastError();
		printf("%ls %ls %s\n", root, fs, serial ? "serial" : "no serial");
		return 0;
	}
	if (!wcscmp(op, L"attributes")) {
		file = FindFirstFileW(path, &data);
		if (file == INVALID_HANDLE_VALUE)
			return GetLastError();
		FindClose(file);
		printf("%lx %lx\n", data.dwFileAttributes, data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ? data.dwReserved0 : 0);
		return 0;
	}
	if (!wcscmp(op, L"shdelete"))
		return shell_operation(FO_DELETE, path, NULL);
	if (!wcscmp(op, L"shcopy"))
		return shell_operation(FO_COPY, path, to);
	if (!wcscmp(op, L"shmove"))
		return shell_operation(FO_MOVE, path, to);
	/* no file: a port that commands can find, until the input ends */
	if (!wcscmp(op, L"listen")) {
		struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = inet_addr("127.0.0.1") };
		int len = sizeof(addr);
		WSADATA wsa;
		SOCKET s;

		WSAStartup(MAKEWORD(2, 2), &wsa);
		s = socket(AF_INET, SOCK_STREAM, 0);
		if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) || listen(s, 1) || getsockname(s, (struct sockaddr *)&addr, &len))
			return WSAGetLastError();
		printf("%d %lu\n", ntohs(addr.sin_port), GetCurrentProcessId());
		fflush(stdout);
		while (getchar() != EOF)
			;
		return 0;
	}
	fprintf(stderr, "unknown operation %ls\n", op);
	return 255;
}
