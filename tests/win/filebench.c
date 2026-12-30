// SPDX-License-Identifier: LGPL-2.1-or-later
/* What build systems, version control and interpreters do all day: start programs, look for files, list
 * directories and read many small files.
 *	filebench [-n files] [-r rounds] [-m megabytes] [test...]
 * The time is the best of the rounds, for one operation. */
#include "wintest.h"
#include <wchar.h>

static int files = 1000, rounds = 5, megabytes;
static const char *const *only;
static int only_count;
static WCHAR dir[MAX_PATH], self[MAX_PATH];

static WCHAR *file_name(int i, WCHAR *path)
{
	swprintf(path, MAX_PATH, L"%ls\\d%02d\\source file %d.c", dir, i % 20, i);
	return path;
}

static WCHAR *missing_name(int i, WCHAR *path)
{
	swprintf(path, MAX_PATH, L"%ls\\d%02d\\missing%d.h", dir, i % 20, i);
	return path;
}

static void run(const char *name, void (*func)(int), int count)
{
	double best = 1e9, t;
	int i, r;

	for (i = 0; i < only_count; i++)
		if (strstr(name, only[i]))
			break;
	if (only_count && i == only_count)
		return;
	for (r = 0; r < rounds; r++) {
		t = seconds();
		for (i = 0; i < count; i++)
			func(i);
		t = (seconds() - t) / count;
		if (t < best)
			best = t;
	}
	printf("%-52s %10.1f us\n", name, best * 1e6);
	fflush(stdout);
}

static void fail(const char *what)
{
	printf("%s failed: %lu\n", what, GetLastError());
	exit(1);
}

static void start(const WCHAR *args)
{
	STARTUPINFOW si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	WCHAR cmd[MAX_PATH + 32];

	swprintf(cmd, MAX_PATH + 32, L"\"%ls\" %ls", self, args);
	if (!CreateProcessW(self, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi))
		fail("CreateProcess");
	WaitForSingleObject(pi.hProcess, INFINITE);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
}

static void start_program(int i) { start(L"-quit"); }

static void start_cmd(int i)
{
	STARTUPINFOW si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	WCHAR cmd[] = L"cmd.exe /c exit";

	if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi))
		fail("CreateProcess");
	WaitForSingleObject(pi.hProcess, INFINITE);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
}

static void create_file(int i)
{
	static const char text[3000] = "int x;\n";
	WCHAR path[MAX_PATH];
	HANDLE f;
	DWORD n;

	f = CreateFileW(file_name(i, path), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		fail("CreateFile");
	WriteFile(f, text, sizeof(text), &n, NULL);
	CloseHandle(f);
}

static void attributes(int i)
{
	WIN32_FILE_ATTRIBUTE_DATA data;
	WCHAR path[MAX_PATH];

	if (!GetFileAttributesExW(file_name(i, path), GetFileExInfoStandard, &data))
		fail("GetFileAttributesEx");
}

static void missing(int i)
{
	WCHAR path[MAX_PATH];

	if (GetFileAttributesW(missing_name(i, path)) != INVALID_FILE_ATTRIBUTES)
		fail("GetFileAttributes for a missing file");
}

static void open_missing(int i)
{
	WCHAR path[MAX_PATH];

	if (CreateFileW(missing_name(i, path), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL)
	    != INVALID_HANDLE_VALUE)
		fail("CreateFile for a missing file");
}

/* stat() of the C runtimes, Python and Node */
static void stat_file(int i)
{
	BY_HANDLE_FILE_INFORMATION info;
	WCHAR path[MAX_PATH];
	HANDLE f;

	f = CreateFileW(file_name(i, path), FILE_READ_ATTRIBUTES,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
			FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (f == INVALID_HANDLE_VALUE)
		fail("CreateFile");
	GetFileType(f);
	if (!GetFileInformationByHandle(f, &info))
		fail("GetFileInformationByHandle");
	CloseHandle(f);
}

static void open_file(int i)
{
	WCHAR path[MAX_PATH];
	HANDLE f;

	f = CreateFileW(file_name(i, path), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		fail("CreateFile");
	CloseHandle(f);
}

static void read_file(int i)
{
	WCHAR path[MAX_PATH];
	LARGE_INTEGER size;
	char buf[4096];
	HANDLE f;
	DWORD n;

	f = CreateFileW(file_name(i, path), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		fail("CreateFile");
	GetFileSizeEx(f, &size);
	while (ReadFile(f, buf, sizeof(buf), &n, NULL) && n)
		;
	CloseHandle(f);
}

static void map_file(int i)
{
	WCHAR path[MAX_PATH];
	HANDLE f, map;
	void *p;

	f = CreateFileW(file_name(i, path), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	map = CreateFileMappingW(f, NULL, PAGE_READONLY, 0, 0, NULL);
	p = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
	if (!p || memcmp(p, "int x;", 6))
		fail("MapViewOfFile");
	UnmapViewOfFile(p);
	CloseHandle(map);
	CloseHandle(f);
}

/* the case of the name is another one, like with many #include lines */
static void open_upper(int i)
{
	WCHAR path[MAX_PATH];
	HANDLE f;

	CharUpperW(wcsrchr(file_name(i, path), '\\'));
	f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		fail("CreateFile");
	CloseHandle(f);
}

static BOOL (WINAPI *get_info_by_name)(const WCHAR *, int, void *, DWORD);

/* what new versions of Python and Node do */
static void stat_by_name(int i)
{
	WCHAR path[MAX_PATH];
	LONGLONG info[13];	/* FILE_STAT_BASIC_INFORMATION */

	if (!get_info_by_name(file_name(i, path), 3 /* FileStatBasicByNameInfo */, info, sizeof(info)))
		fail("GetFileInformationByName");
}

/* one directory, of 20 */
static void list_dir(int i)
{
	WIN32_FIND_DATAW data;
	WCHAR path[MAX_PATH];
	HANDLE find;
	int n = 0;

	swprintf(path, MAX_PATH, L"%ls\\d%02d\\*", dir, i % 20);
	find = FindFirstFileExW(path, FindExInfoBasic, &data, FindExSearchNameMatch, NULL,
				FIND_FIRST_EX_LARGE_FETCH);
	if (find == INVALID_HANDLE_VALUE)
		fail("FindFirstFileEx");
	do
		n++;
	while (FindNextFileW(find, &data));
	FindClose(find);
	if (n != files / 20 + 2)
		fail("listing");
}

static void find_file(int i)
{
	WIN32_FIND_DATAW data;
	WCHAR path[MAX_PATH];
	HANDLE find = FindFirstFileW(file_name(i, path), &data);

	if (find == INVALID_HANDLE_VALUE)
		fail("FindFirstFile");
	FindClose(find);
}

static void write_replace(int i)
{
	WCHAR path[MAX_PATH], tmp[MAX_PATH];
	HANDLE f;
	DWORD n;

	swprintf(tmp, MAX_PATH, L"%ls\\d%02d\\index.lock", dir, i % 20);
	f = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		fail("CreateFile");
	WriteFile(f, "int x;\n", 7, &n, NULL);
	CloseHandle(f);
	if (!MoveFileExW(tmp, file_name(i, path), MOVEFILE_REPLACE_EXISTING))
		fail("MoveFileEx");
}

static void create_and_delete(int i)
{
	WCHAR path[MAX_PATH];
	HANDLE f;

	swprintf(path, MAX_PATH, L"%ls\\d%02d\\temporary", dir, i % 20);
	f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		fail("CreateFile");
	CloseHandle(f);
	if (!DeleteFileW(path))
		fail("DeleteFile");
}

int main(int argc, char **argv)
{
	WCHAR path[MAX_PATH];
	int i;

	if (argc > 1 && !strcmp(argv[1], "-quit"))
		return 0;
	for (i = 1; i + 1 < argc && argv[i][0] == '-'; i += 2) {
		if (argv[i][1] == 'n')
			files = (atoi(argv[i + 1]) + 19) / 20 * 20;
		else if (argv[i][1] == 'r')
			rounds = atoi(argv[i + 1]);
		else if (argv[i][1] == 'm')
			megabytes = atoi(argv[i + 1]);
	}
	only = (const char *const *)argv + i;
	only_count = argc - i;

	GetModuleFileNameW(NULL, self, MAX_PATH);
	GetTempPathW(MAX_PATH, path);
	swprintf(dir, MAX_PATH, L"%lslsw filebench %lu", path, GetCurrentProcessId());
	if (!CreateDirectoryW(dir, NULL))
		fail("CreateDirectory");
	for (i = 0; i < 20; i++) {
		swprintf(path, MAX_PATH, L"%ls\\d%02d", dir, i);
		CreateDirectoryW(path, NULL);
	}
	for (i = 0; i < files; i++)
		create_file(i);
	/* most of the directories that programs read weren't changed a moment ago */
	Sleep(5000);

	printf("%d-bit, %d files\n", (int)sizeof(void *) * 8, files);
	run("start a program", start_program, 20);
	run("start cmd /c exit", start_cmd, 10);
	if (megabytes) {
		size_t j, size = (size_t)megabytes << 20;
		char *p = VirtualAlloc(NULL, size, MEM_COMMIT, PAGE_READWRITE), name[64];

		if (!p)
			fail("VirtualAlloc");
		for (j = 0; j < size; j += 4096)
			p[j] = 1;
		sprintf(name, "start a program with %d MB in use", megabytes);
		run(name, start_program, 20);
		VirtualFree(p, 0, MEM_RELEASE);
	}
	run("attributes of a file", attributes, files);
	run("attributes of a missing file", missing, files);
	run("open a missing file", open_missing, files);
	run("open and close a file", open_file, files);
	run("open a file by its name in capitals", open_upper, files);
	run("stat: open, information, close", stat_file, files);
	get_info_by_name = (void *)GetProcAddress(GetModuleHandleW(L"kernelbase"), "GetFileInformationByName");
	if (get_info_by_name)
		run("stat by name", stat_by_name, files);
	run("read a small file", read_file, files);
	run("map a small file", map_file, files);
	run("find a file by its name", find_file, files);
	run("list a directory", list_dir, 20);
	run("write a file again", create_file, files);
	run("write a new file and rename it over another", write_replace, files);
	run("create and delete a file", create_and_delete, files);

	for (i = 0; i < files; i++)
		DeleteFileW(file_name(i, path));
	for (i = 0; i < 20; i++) {
		swprintf(path, MAX_PATH, L"%ls\\d%02d", dir, i);
		RemoveDirectoryW(path);
	}
	RemoveDirectoryW(dir);
	return 0;
}
