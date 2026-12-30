// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Load a file system minifilter, testflt.sys, and check from outside what it
 * does with files.
 *
 *	filter.exe [32|64]
 *	filter.exe time
 *	filter.exe run <program> [arguments]
 *
 * The last one runs a program while the filter looks at everything that it does with its temporary files.
 * The second one tells how long opening and reading takes, without a filter and with one that looks at everything.
 * The first runs the tests,
 * with the 32-bit or the 64-bit driver.  Which one of them can do what: 32-bit drivers see only
 * how 64-bit programs open files.
 */
#include "wintest.h"
#include <stddef.h>
#include <winioctl.h>
#include <winsvc.h>
#include <fltuser.h>
#include "testflt.h"

#define FILTER L"lswflt"

static char self[MAX_PATH], dir[MAX_PATH];
static WCHAR dir_w[MAX_PATH], drive[] = L"C:";
static HANDLE port;
static int see_everything;	/* the filter can reach the memory of this program */
static struct entry entries[300];
static DWORD entry_count;

/* the scanner's part in the program */
static LONG questions;
static WCHAR last_question[60];

static const char *file(const char *name)
{
	static char paths[8][MAX_PATH];
	static LONG next;
	char *path = paths[InterlockedIncrement(&next) & 7];

	sprintf(path, "%s\\%s", dir, name);
	return path;
}

static HANDLE open_file(const char *name, DWORD access, DWORD disposition, DWORD flags)
{
	return CreateFileA(file(name), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
			   disposition, flags, NULL);
}

static void write_file(const char *name, const void *data, DWORD size)
{
	HANDLE handle = open_file(name, GENERIC_WRITE, CREATE_ALWAYS, 0);
	DWORD n = 0;

	CHECK(handle != INVALID_HANDLE_VALUE, "%s", name);
	CHECK(WriteFile(handle, data, size, &n, NULL) && n == size, "%s", name);
	CloseHandle(handle);
}

static DWORD read_file(const char *name, void *data, DWORD size)
{
	HANDLE handle = open_file(name, GENERIC_READ, OPEN_EXISTING, 0);
	DWORD n = 0;

	CHECK(handle != INVALID_HANDLE_VALUE, "%s", name);
	memset(data, 0xcc, size);
	CHECK(ReadFile(handle, data, size, &n, NULL), "%s", name);
	CloseHandle(handle);
	return n;
}

static DWORD watched, param;

static HRESULT command(ULONG code, void *out, DWORD out_size, DWORD *size)
{
	struct command cmd = { code, watched, param };
	DWORD n;

	wcscpy(cmd.path, L"\\??\\");
	wcscat(cmd.path, dir_w);
	return FilterSendMessage(port, &cmd, sizeof(cmd), out, out_size, size ? size : &n);
}

static void clear_log(void)
{
	CHECK(command(CMD_LOG, entries, sizeof(entries), NULL) == S_OK);
}

static void get_log(void)
{
	DWORD size = 0;

	CHECK(command(CMD_LOG, entries, sizeof(entries), &size) == S_OK);
	entry_count = size / sizeof(entries[0]);
	CHECK(entry_count * sizeof(entries[0]) == size);
}

static struct entry *find_nth(int major, int post, const WCHAR *name, int nth)
{
	DWORD i;

	for (i = 0; i < entry_count; i++) {
		if (entries[i].major != major || entries[i].post != post || entries[i].instance)
			continue;
		if (name && wcsicmp(entries[i].name, name))
			continue;
		if (!nth--)
			return &entries[i];
	}
	return NULL;
}

static struct entry *find(int major, int post, const WCHAR *name)
{
	return find_nth(major, post, name, 0);
}

/* the driver hears about a closed file a little later */
static struct entry *wait_for(int major, const WCHAR *name)
{
	struct entry *entry;
	DWORD size, i;

	for (i = 0; !(entry = find(major, 0, name)) && i < 200 && entry_count < sizeof(entries) / sizeof(entries[0]); i++) {
		Sleep(10);
		size = 0;
		if (command(CMD_LOG, entries + entry_count, sizeof(entries) - entry_count * sizeof(entries[0]), &size))
			break;
		entry_count += size / sizeof(entries[0]);
	}
	return entry;
}

static void print_log(void)
{
	DWORD i;

	for (i = 0; i < entry_count; i++) {
		struct entry *e = &entries[i];

		printf("  %2lu: %s %02x.%x instance %d %-14ls %-14ls flags %lx status %lx info %llx access %lx offset %llx length %lx\n",
		       i, e->post ? "post" : "pre ", e->major, e->minor, e->instance, e->name, e->target, e->flags, e->status,
		       e->information, e->access, e->offset, e->length);
	}
}

/* IRP_MJ_* */
enum { CREATE = 0, CLOSE = 2, READ = 3, WRITE = 4, QUERY_INFO = 5, SET_INFO = 6, FLUSH = 9, DIR = 12, FSCTL = 13, LOCK = 17,
       CLEANUP = 18 };
#define NOTIFY 2	/* IRP_MN_NOTIFY_CHANGE_DIRECTORY */

static void delete_service(SC_HANDLE manager)
{
	SC_HANDLE service = OpenServiceA(manager, "lswflt", SERVICE_ALL_ACCESS);
	SERVICE_STATUS status;

	if (!service)
		return;
	ControlService(service, SERVICE_CONTROL_STOP, &status);
	DeleteService(service);
	CloseServiceHandle(service);
}

static int install(int driver_bits)
{
	static const char key_name[] = "System\\CurrentControlSet\\Services\\lswflt\\Instances";
	char path[MAX_PATH];
	SC_HANDLE manager, service;
	DWORD flags = 0;
	HKEY key, sub;

	strcpy(path, self);
	sprintf(strrchr(path, '\\') + 1, "testflt%d.sys", driver_bits);
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	CHECK(manager != NULL);
	/* left over from a run that crashed */
	FilterUnload(FILTER);
	delete_service(manager);
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, key_name);
	service = CreateServiceA(manager, "lswflt", "lswflt", SERVICE_ALL_ACCESS, SERVICE_FILE_SYSTEM_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, "FSFilter Activity Monitor", NULL,
				 "FltMgr\0", NULL, NULL);
	CHECK(service != NULL);
	CloseServiceHandle(service);
	CloseServiceHandle(manager);

	/* no altitude, no filter */
	CHECK(FilterLoad(FILTER) != S_OK);

	CHECK(!RegCreateKeyExA(HKEY_LOCAL_MACHINE, key_name, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, NULL));
	CHECK(!RegSetValueExA(key, "DefaultInstance", 0, REG_SZ, (BYTE *)"first", 6));
	CHECK(!RegCreateKeyExA(key, "first", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sub, NULL));
	CHECK(!RegSetValueExW(sub, L"Altitude", 0, REG_SZ, (BYTE *)FLT_ALTITUDE, sizeof(FLT_ALTITUDE)));
	CHECK(!RegSetValueExA(sub, "Flags", 0, REG_DWORD, (BYTE *)&flags, sizeof(flags)));
	RegCloseKey(sub);
	RegCloseKey(key);
	return service != NULL;
}

static void test_load(void)
{
	struct connect connect = { CONNECT_MAGIC, GetCurrentProcessId() };
	HANDLE second;
	HRESULT hr;

	CHECK(FilterLoad(L"lswnosuchfilter") == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
	hr = FilterConnectCommunicationPort(FLT_PORT_NAME, 0, &connect, sizeof(connect), NULL, &port);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), "%lx", hr);

	hr = FilterLoad(FILTER);
	CHECK(hr == S_OK, "%lx", hr);
	if (hr)
		return;
	hr = FilterLoad(FILTER);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_SERVICE_ALREADY_RUNNING) || hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), "%lx", hr);

	/* refused by the filter */
	connect.magic++;
	hr = FilterConnectCommunicationPort(FLT_PORT_NAME, 0, &connect, sizeof(connect), NULL, &second);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER), "%lx", hr);
	connect.magic--;
	hr = FilterConnectCommunicationPort(FLT_PORT_NAME, 0, &connect, sizeof(connect), NULL, &port);
	CHECK(hr == S_OK, "%lx", hr);
	/* only one connection is allowed */
	hr = FilterConnectCommunicationPort(FLT_PORT_NAME, 0, &connect, sizeof(connect), NULL, &second);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_CONNECTION_COUNT_LIMIT), "%lx", hr);
}

static void test_messages(void)
{
	struct counts counts;
	DWORD size = 0;
	HRESULT hr;

	memset(&counts, 0xcc, sizeof(counts));
	CHECK(command(CMD_COUNTS, &counts, sizeof(counts), &size) == S_OK);
	CHECK(size == sizeof(counts));
	CHECK(counts.setups >= 1 && counts.setups < 27, "%lu", counts.setups);
	CHECK(!counts.teardowns && !counts.disconnects);
	hr = command(CMD_REFUSE, NULL, 0, &size);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED), "%lx", hr);
	hr = command(CMD_COUNTS, &counts, 4, &size);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER), "%lx", hr);
}

/* what tools like fltmc.exe use */
static void test_information(void)
{
	BYTE buffer[2048];
	FILTER_FULL_INFORMATION *full = (void *)buffer;
	FILTER_VOLUME_BASIC_INFORMATION *volume = (void *)buffer;
	INSTANCE_FULL_INFORMATION *instance = (void *)buffer;
	WCHAR name[100], volume_name[100] = L"";
	HANDLE handle;
	DWORD size;
	HRESULT hr;
	int found = 0;

	hr = FilterFindFirst(FilterFullInformation, buffer, sizeof(buffer), &size, &handle);
	CHECK(hr == S_OK, "%lx", hr);
	while (hr == S_OK) {
		if (full->FilterNameLength == wcslen(FILTER) * sizeof(WCHAR) &&
		    !memcmp(full->FilterNameBuffer, FILTER, full->FilterNameLength)) {
			found++;
			CHECK(full->NumberOfInstances >= 1);
		}
		hr = FilterFindNext(handle, FilterFullInformation, buffer, sizeof(buffer), &size);
	}
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_NO_MORE_ITEMS), "%lx", hr);
	CHECK(FilterFindClose(handle) == S_OK);
	CHECK(found == 1);

	found = 0;
	hr = FilterVolumeFindFirst(FilterVolumeBasicInformation, buffer, sizeof(buffer), &size, &handle);
	CHECK(hr == S_OK, "%lx", hr);
	while (hr == S_OK) {
		volume->FilterVolumeName[volume->FilterVolumeNameLength / sizeof(WCHAR)] = 0;
		if (FilterGetDosName(volume->FilterVolumeName, name, 100) == S_OK && !wcsicmp(name, drive)) {
			found++;
			wcscpy(volume_name, volume->FilterVolumeName);
		}
		hr = FilterVolumeFindNext(handle, FilterVolumeBasicInformation, buffer, sizeof(buffer), &size);
	}
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_NO_MORE_ITEMS), "%lx", hr);
	FilterVolumeFindClose(handle);
	CHECK(found == 1);

	found = 0;
	hr = FilterInstanceFindFirst(FILTER, InstanceFullInformation, buffer, sizeof(buffer), &size, &handle);
	CHECK(hr == S_OK, "%lx", hr);
	while (hr == S_OK) {
		const BYTE *altitude = buffer + instance->AltitudeBufferOffset;

		CHECK(instance->AltitudeLength == wcslen(FLT_ALTITUDE) * sizeof(WCHAR) &&
		      !memcmp(altitude, FLT_ALTITUDE, instance->AltitudeLength));
		CHECK(!memcmp(buffer + instance->InstanceNameBufferOffset, L"first", 10));
		if (instance->VolumeNameLength == wcslen(volume_name) * sizeof(WCHAR) &&
		    !memcmp(buffer + instance->VolumeNameBufferOffset, volume_name, instance->VolumeNameLength))
			found++;
		hr = FilterInstanceFindNext(handle, InstanceFullInformation, buffer, sizeof(buffer), &size);
	}
	FilterInstanceFindClose(handle);
	CHECK(found == 1);
}

static void test_kernel_io(void)
{
	clear_log();
	CHECK(command(CMD_KERNEL_IO, NULL, 0, NULL) == S_OK);
}

/* what the filter sees of ordinary work with a file */
static void test_operations(void)
{
	OVERLAPPED ov = { 0 };
	struct entry *e, *f;
	HANDLE handle, second;
	UCHAR in[5] = { 0, 1, 2, 3, 0xff }, out[5];
	char buffer[100];
	DWORD n = 0;

	clear_log();
	handle = open_file("plain.txt", GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS, 0);
	CHECK(handle != INVALID_HANDLE_VALUE);
	CHECK(WriteFile(handle, "0123456789", 10, &n, NULL) && n == 10);
	CHECK(SetFilePointer(handle, 3, NULL, FILE_BEGIN) == 3);
	CHECK(ReadFile(handle, buffer, sizeof(buffer), &n, NULL) && n == 7 && !memcmp(buffer, "3456789", 7));
	ov.Offset = 20;
	CHECK(LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK, 0, 30, 0, &ov));
	CHECK(UnlockFileEx(handle, 0, 30, 0, &ov));
	CHECK(FlushFileBuffers(handle));
	if (see_everything) {
		CHECK(DeviceIoControl(handle, FSCTL_LSW_INVERT, in, sizeof(in), out, sizeof(out), &n, NULL) && n == sizeof(out));
		CHECK(out[0] == 0xff && out[1] == 0xfe && out[4] == 0);
	}
	CHECK(!DeviceIoControl(handle, FSCTL_LSW_INVERT, in, sizeof(in), out, 4, &n, NULL));
	CHECK(GetFileSize(handle, NULL) == 10);
	CHECK(CloseHandle(handle));
	get_log();

	if (see_everything) {
		CHECK((e = find(WRITE, 0, L"plain.txt")) && e->offset == 0 && e->length == 10);
		CHECK((e = find(WRITE, 1, NULL)) && e->status == 0 && e->information == 10);
		CHECK((e = find(READ, 0, L"plain.txt")) && e->offset == 3 && e->length == 100);
		CHECK((e = find(READ, 1, NULL)) && e->status == 0 && e->information == 7);
		CHECK((e = find(LOCK, 0, L"plain.txt")) && e->offset == 20 && e->length == 30 && e->access == 1);
		CHECK((e = find(FLUSH, 0, L"plain.txt")) != NULL);
		CHECK((e = find(FSCTL, 0, L"plain.txt")) && e->access == FSCTL_LSW_INVERT && e->length == 5);
		CHECK((e = find(QUERY_INFO, 0, L"plain.txt")) && e->access == 5 /* FileStandardInformation */);
	}
	CHECK((e = find(CREATE, 0, L"plain.txt")) != NULL);
	if (e) {
		CHECK((e->access & (FILE_READ_DATA | FILE_WRITE_DATA)) == (FILE_READ_DATA | FILE_WRITE_DATA) ||
		      (e->access & (GENERIC_READ | GENERIC_WRITE)) == (GENERIC_READ | GENERIC_WRITE), "%lx", e->access);
		CHECK(e->length >> 24 == 5 /* FILE_OVERWRITE_IF */, "%lx", e->length);
	}
	CHECK((e = find(CREATE, 1, NULL)) && e->status == 0 && e->information == 2 /* FILE_CREATED */);
	CHECK((e = wait_for(CLEANUP, L"plain.txt")) != NULL);
	CHECK((f = wait_for(CLOSE, L"plain.txt")) != NULL && f > e);

	/* no cleanup as long as there's another handle */
	handle = open_file("plain.txt", GENERIC_READ, OPEN_EXISTING, 0);
	CHECK(DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &second, 0, FALSE, DUPLICATE_SAME_ACCESS));
	clear_log();
	CloseHandle(handle);
	Sleep(100);
	get_log();
	CHECK(!find(CLEANUP, 0, L"plain.txt"));
	CloseHandle(second);
	CHECK(wait_for(CLEANUP, L"plain.txt") != NULL);

	/* a file that isn't there */
	clear_log();
	CHECK(open_file("nothing.txt", GENERIC_READ, OPEN_EXISTING, 0) == INVALID_HANDLE_VALUE &&
	      GetLastError() == ERROR_FILE_NOT_FOUND);
	get_log();
	CHECK(find(CREATE, 0, L"nothing.txt") != NULL);
	CHECK((e = find(CREATE, 1, NULL)) && e->status == 0xc0000034, "%lx", e ? e->status : 0);
}

/* all the ways to say which file it is */
static void test_names(void)
{
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING str;
	IO_STATUS_BLOCK io;
	HANDLE root, handle;
	char old[MAX_PATH];
	NTSTATUS status;

	CreateDirectoryA(file("sub"), NULL);
	write_file("sub\\inner.txt", "inner", 5);
	root = CreateFileA(dir, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
			   FILE_FLAG_BACKUP_SEMANTICS, NULL);
	CHECK(root != INVALID_HANDLE_VALUE);

	clear_log();
	RtlInitUnicodeString(&str, L"sub\\inner.txt");
	InitializeObjectAttributes(&attr, &str, OBJ_CASE_INSENSITIVE, root, NULL);
	status = NtOpenFile(&handle, GENERIC_READ | SYNCHRONIZE, &attr, &io, FILE_SHARE_READ, 0x20 /* FILE_SYNCHRONOUS_IO_NONALERT */);
	CHECK(!status, "%lx", status);
	CloseHandle(handle);
	get_log();
	CHECK(find(CREATE, 0, L"sub\\inner.txt") != NULL);

	RtlInitUnicodeString(&str, L"deny.txt");
	status = NtOpenFile(&handle, GENERIC_READ | SYNCHRONIZE, &attr, &io, FILE_SHARE_READ, 0x20);
	CHECK(status == 0xc0000022 /* STATUS_ACCESS_DENIED */, "%lx", status);
	RtlInitUnicodeString(&str, L"redirect.txt");
	status = NtOpenFile(&handle, GENERIC_READ | SYNCHRONIZE, &attr, &io, FILE_SHARE_READ, 0x20);
	CHECK(status == 0xc0000034 /* STATUS_OBJECT_NAME_NOT_FOUND */, "%lx", status);
	CloseHandle(root);

	GetCurrentDirectoryA(sizeof(old), old);
	CHECK(SetCurrentDirectoryA(dir));
	clear_log();
	handle = CreateFileA("SUB/../sub/Inner.txt", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(handle != INVALID_HANDLE_VALUE);
	CloseHandle(handle);
	get_log();
	CHECK(find(CREATE, 0, L"sub\\inner.txt") != NULL);
	SetCurrentDirectoryA(old);
	CHECK(DeleteFileA(file("sub\\inner.txt")));
	CHECK(RemoveDirectoryA(file("sub")));
}

static void test_refuse(void)
{
	char command_line[MAX_PATH];
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	HANDLE handle;

	CHECK(open_file("deny.txt", GENERIC_WRITE, CREATE_ALWAYS, 0) == INVALID_HANDLE_VALUE &&
	      GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(GetFileAttributesA(file("deny.txt")) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_ACCESS_DENIED);

	/* closed again after it has been opened */
	CHECK(open_file("fail.txt", GENERIC_WRITE, CREATE_ALWAYS, 0) == INVALID_HANDLE_VALUE &&
	      GetLastError() == ERROR_ACCESS_DENIED);

	CHECK(CopyFileA(self, file("noexec.exe"), FALSE));
	strcpy(command_line, file("noexec.exe"));
	CHECK(!CreateProcessA(command_line, NULL, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi) &&
	      GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(!LoadLibraryA(command_line) && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(DeleteFileA(file("noexec.exe")));

	if (!see_everything)
		return;
	write_file("nomap.txt", "text", 4);
	handle = open_file("nomap.txt", GENERIC_READ, OPEN_EXISTING, 0);
	CHECK(handle != INVALID_HANDLE_VALUE);
	CHECK(!CreateFileMappingA(handle, NULL, PAGE_READONLY, 0, 0, NULL) && GetLastError() == ERROR_ACCESS_DENIED);
	CloseHandle(handle);
	CHECK(DeleteFileA(file("nomap.txt")));
	write_file("map.txt", "text", 4);
	handle = open_file("map.txt", GENERIC_READ, OPEN_EXISTING, 0);
	{
		HANDLE mapping = CreateFileMappingA(handle, NULL, PAGE_READONLY, 0, 0, NULL);
		const char *view;

		CHECK(mapping != NULL);
		view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
		CHECK(view && !memcmp(view, "text", 4));
		UnmapViewOfFile(view);
		CloseHandle(mapping);
	}
	CloseHandle(handle);
	CHECK(DeleteFileA(file("map.txt")));
}

static void test_redirect(void)
{
	char buffer[20];

	write_file("target.txt", "target", 6);
	CHECK(read_file("redirect.txt", buffer, sizeof(buffer)) == 6 && !memcmp(buffer, "target", 6));
	write_file("Redirect too.txt", "changed", 7);
	CHECK(read_file("target.txt", buffer, sizeof(buffer)) == 7 && !memcmp(buffer, "changed", 7));
	CHECK(GetFileAttributesA(file("redirect")) != INVALID_FILE_ATTRIBUTES);
	/* the target of a rename */
	write_file("plain.txt", "renamed", 7);
	CHECK(MoveFileExA(file("plain.txt"), file("redirect"), MOVEFILE_REPLACE_EXISTING));
	CHECK(GetFileAttributesA(file("plain.txt")) == INVALID_FILE_ATTRIBUTES);
	CHECK(read_file("target.txt", buffer, sizeof(buffer)) == 7 && !memcmp(buffer, "renamed", 7));
	CHECK(DeleteFileA(file("redirect.txt")));
	CHECK(GetFileAttributesA(file("target.txt")) == INVALID_FILE_ATTRIBUTES);
}

/* pages that aren't next to each other */
static void test_scattered_buffers(void)
{
	FILE_SEGMENT_ELEMENT segments[4] = { 0 };
	OVERLAPPED ov = { 0 };
	HANDLE handle, port;
	UCHAR *mem, *raw;
	OVERLAPPED *ptr;
	ULONG_PTR key;
	DWORD i, n;
	int bad;

	mem = VirtualAlloc(NULL, 16 * 4096, MEM_COMMIT, PAGE_READWRITE);
	raw = mem + 8 * 4096;
	for (i = 0; i < 3 * 4096; i++)
		mem[i] = i / 4096 + i;
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	handle = open_file("xor3.dat", GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING);
	for (i = 0; i < 3; i++)
		segments[i].Buffer = PtrToPtr64(mem + (2 - i) * 4096);
	n = 0;
	CHECK(WriteFileGather(handle, segments, 3 * 4096, NULL, &ov) || GetLastError() == ERROR_IO_PENDING);
	CHECK(GetOverlappedResult(handle, &ov, &n, TRUE) && n == 3 * 4096);
	CHECK(WaitForSingleObject(ov.hEvent, 0) == WAIT_OBJECT_0);

	/* and back, in another order and with a completion port */
	port = CreateIoCompletionPort(handle, NULL, 5, 1);
	for (i = 0; i < 3; i++)
		segments[i].Buffer = PtrToPtr64(mem + (4 + (i + 1) % 3) * 4096);
	CHECK(ReadFileScatter(handle, segments, 3 * 4096, NULL, &ov) || GetLastError() == ERROR_IO_PENDING);
	n = 0;
	CHECK(GetQueuedCompletionStatus(port, &n, &key, &ptr, 10000) && n == 3 * 4096 && key == 5 && ptr == &ov);
	for (i = bad = 0; i < 3; i++)
		bad += !!memcmp(mem + (4 + (i + 1) % 3) * 4096, mem + (2 - i) * 4096, 4096);
	CHECK(!bad, "%d pages", bad);
	CloseHandle(port);
	CloseHandle(handle);

	CHECK(CreateHardLinkA(file("raw.dat"), file("xor3.dat"), NULL));
	CHECK(read_file("raw.dat", raw, 3 * 4096) == 3 * 4096);
	for (i = bad = 0; i < 4096; i++)
		bad += raw[i] != (mem[2 * 4096 + i] ^ XOR_KEY);
	CHECK(!bad, "%d bytes", bad);
	CHECK(DeleteFileA(file("xor3.dat")) && DeleteFileA(file("raw.dat")));
	CloseHandle(ov.hEvent);
	VirtualFree(mem, 0, MEM_RELEASE);
}

/* the filter works with other buffers than the program */
static void test_swapped_buffers(void)
{
	static UCHAR data[100000], buffer[100000];
	LARGE_INTEGER offset;
	OVERLAPPED ov = { 0 }, *ptr;
	HANDLE handle, iocp;
	ULONG_PTR key;
	DWORD i, n;
	int bad;

	if (!see_everything)
		return;
	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 13 + (i >> 8);
	write_file("xor.dat", data, sizeof(data));
	CHECK(read_file("xor.dat", buffer, sizeof(buffer)) == sizeof(buffer));
	CHECK(!memcmp(data, buffer, sizeof(data)));

	/* what is on the disk */
	CHECK(CreateHardLinkA(file("raw.dat"), file("xor.dat"), NULL));
	CHECK(read_file("raw.dat", buffer, sizeof(buffer)) == sizeof(buffer));
	for (i = bad = 0; i < sizeof(data); i++)
		bad += buffer[i] != (data[i] ^ XOR_KEY);
	CHECK(!bad, "%d bytes", bad);

	/* the end of the file, and what is left alone after it */
	handle = open_file("xor.dat", GENERIC_READ, OPEN_EXISTING, 0);
	SetFilePointer(handle, sizeof(data) - 10, NULL, FILE_BEGIN);
	memset(buffer, 0xee, 100);
	CHECK(ReadFile(handle, buffer, 100, &n, NULL) && n == 10);
	CHECK(!memcmp(buffer, data + sizeof(data) - 10, 10) && buffer[10] == 0xee && buffer[99] == 0xee);
	CHECK(ReadFile(handle, buffer, 100, &n, NULL) && n == 0);
	CHECK(SetFilePointer(handle, 0, NULL, FILE_CURRENT) == sizeof(data));
	CloseHandle(handle);

	/* asynchronously, with a completion port */
	handle = open_file("xor.dat", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
	iocp = CreateIoCompletionPort(handle, NULL, 77, 1);
	CHECK(iocp != NULL);
	for (i = 0; i < 50; i++) {
		memset(buffer, 0, 1000);
		offset.QuadPart = i * 1777;
		ov.Offset = offset.LowPart;
		SetLastError(0);
		CHECK(ReadFile(handle, buffer, 1000, NULL, &ov) || GetLastError() == ERROR_IO_PENDING);
		n = 0;
		CHECK(GetQueuedCompletionStatus(iocp, &n, &key, &ptr, 10000) && n == 1000 && key == 77 && ptr == &ov);
		CHECK(!memcmp(buffer, data + offset.LowPart, 1000), "at %lu", offset.LowPart);
	}
	ov.Offset = 5;
	CHECK(WriteFile(handle, "secret", 6, NULL, &ov) || GetLastError() == ERROR_IO_PENDING);
	CHECK(GetQueuedCompletionStatus(iocp, &n, &key, &ptr, 10000) && n == 6);
	CloseHandle(iocp);
	CloseHandle(handle);
	CHECK(read_file("xor.dat", buffer, 20) == 20 && !memcmp(buffer + 5, "secret", 6) && buffer[11] == data[11]);
	CHECK(read_file("raw.dat", buffer, 20) == 20 && buffer[5] == ('s' ^ XOR_KEY));
	CHECK(DeleteFileA(file("xor.dat")) && DeleteFileA(file("raw.dat")));
	test_scattered_buffers();
}

/* reads that the filter answers, changes or holds back */
static void test_reads(void)
{
	static const char * const held[] = { "pend.txt", "worker.txt", "late.txt" };
	struct counts before, after;
	OVERLAPPED ov = { 0 };
	UCHAR buffer[5000];
	HANDLE handle;
	DWORD i, n;
	double start;
	int bad;

	if (!see_everything)
		return;
	/* the file on the disk is empty */
	handle = open_file("virtual.txt", GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS, 0);
	CHECK(ReadFile(handle, buffer, sizeof(buffer), &n, NULL) && n == VIRTUAL_SIZE, "%lu", n);
	for (i = bad = 0; i < n; i++)
		bad += buffer[i] != VIRTUAL_BYTE(i);
	CHECK(!bad);
	CHECK(!WriteFile(handle, buffer, 10, &n, NULL) && GetLastError() == ERROR_WRITE_PROTECT);
	CloseHandle(handle);
	CHECK(DeleteFileA(file("virtual.txt")));

	write_file("short.txt", "0123456789", 10);
	CHECK(read_file("short.txt", buffer, 8) == 4 && !memcmp(buffer, "0123\xcc", 5));
	CHECK(DeleteFileA(file("short.txt")));

	for (i = 0; i < ARRAYSIZE(held); i++) {
		write_file(held[i], "0123456789", 10);
		start = seconds();
		n = read_file(held[i], buffer, 5);
		CHECK(n == 5 && buffer[1] == (i ? VIRTUAL_BYTE(1) : '1'), "%lu bytes", n);
		CHECK(seconds() - start > 0.04, "%f", seconds() - start);

		handle = open_file(held[i], GENERIC_READ, OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
		ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		memset(buffer, 0, 5);
		CHECK(ReadFile(handle, buffer, 5, NULL, &ov) || GetLastError() == ERROR_IO_PENDING);
		CHECK(GetOverlappedResult(handle, &ov, &n, TRUE) && n == 5);
		CHECK(buffer[1] == (i ? VIRTUAL_BYTE(1) : '1'));
		CloseHandle(ov.hEvent);
		CloseHandle(handle);
		if (i == 2) {
			/* there is no such memory */
			handle = open_file(held[i], GENERIC_READ, OPEN_EXISTING, 0);
			SetLastError(0);
			CHECK(!ReadFile(handle, (void *)0x10, 5, &n, NULL) &&
			      (GetLastError() == ERROR_NOACCESS || GetLastError() == ERROR_INVALID_USER_BUFFER),
			      "%lu", GetLastError());
			CloseHandle(handle);
		}
		CHECK(DeleteFileA(file(held[i])));
	}

	command(CMD_COUNTS, &before, sizeof(before), NULL);
	write_file("sync.txt", "0123456789", 10);
	CHECK(read_file("sync.txt", buffer, 5) == 5 && !memcmp(buffer, "01234", 5));
	command(CMD_COUNTS, &after, sizeof(after), NULL);
	CHECK(after.synchronized == before.synchronized + 2, "%lu", after.synchronized - before.synchronized);
	CHECK(DeleteFileA(file("sync.txt")));

	write_file("size.txt", "12", 2);
	handle = open_file("size.txt", GENERIC_READ, OPEN_EXISTING, 0);
	{
		LARGE_INTEGER size;

		CHECK(GetFileSizeEx(handle, &size) && size.QuadPart == FAKE_SIZE, "%lld", size.QuadPart);
	}
	CloseHandle(handle);
	CHECK(DeleteFileA(file("size.txt")));
}

static void test_rename(void)
{
	static const struct {
		const char *old, *new;
		DWORD error;
	} tests[] = {
		{ "keep.txt", "other.txt", ERROR_ACCESS_DENIED },
		{ "plain.txt", "notarget.txt", ERROR_ACCESS_DENIED },
		{ "plain.txt", "moved.txt", 0 },
	};
	struct entry *e;
	HANDLE handle;
	DWORD i, first = see_everything ? 0 : 1;

	write_file("keep.txt", "keep", 4);
	write_file("plain.txt", "plain", 5);
	for (i = first; i < ARRAYSIZE(tests); i++) {
		clear_log();
		SetLastError(0);
		CHECK(MoveFileA(file(tests[i].old), file(tests[i].new)) == !tests[i].error && GetLastError() == tests[i].error,
		      "%s", tests[i].old);
		get_log();
		CHECK((GetFileAttributesA(file(tests[i].old)) == INVALID_FILE_ATTRIBUTES) == !tests[i].error);
		CHECK((GetFileAttributesA(file(tests[i].new)) == INVALID_FILE_ATTRIBUTES) == !!tests[i].error);
	}
	/* the target is opened before the file is renamed */
	for (i = 0; i < entry_count; i++)
		if (entries[i].major == CREATE && !wcsicmp(entries[i].target, L"moved.txt"))
			break;
	CHECK(i < entry_count && (entries[i].flags & 4 /* SL_OPEN_TARGET_DIRECTORY */));
	if (see_everything) {
		CHECK((e = find(SET_INFO, 0, L"plain.txt")) && !wcsicmp(e->target, L"moved.txt") && e > &entries[i]);
		CHECK((e = find(SET_INFO, 1, NULL)) && e->status == 0);
		/* the handle that was used has the new name */
		CHECK(wait_for(CLEANUP, L"moved.txt") != NULL);
	}

	clear_log();
	CHECK(CreateHardLinkA(file("link.txt"), file("moved.txt"), NULL));
	get_log();
	if (see_everything)
		CHECK((e = find(SET_INFO, 0, L"moved.txt")) && !wcsicmp(e->target, L"link.txt"));
	CHECK(!CreateHardLinkA(file("notarget.lnk"), file("moved.txt"), NULL) && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(DeleteFileA(file("link.txt")) && DeleteFileA(file("moved.txt")));

	if (see_everything)
		CHECK(!DeleteFileA(file("keep.txt")) && GetLastError() == ERROR_ACCESS_DENIED);
	handle = open_file("keep.txt", DELETE, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE);
	CHECK(handle == INVALID_HANDLE_VALUE);
	CHECK(GetFileAttributesA(file("keep.txt")) != INVALID_FILE_ATTRIBUTES);
}

static int in_list(const char *pattern, const char *name, int *count)
{
	WIN32_FIND_DATAA data;
	HANDLE handle = FindFirstFileA(file(pattern), &data);
	int ret = 0;

	*count = 0;
	if (handle == INVALID_HANDLE_VALUE)
		return 0;
	do {
		if (!stricmp(data.cFileName, name))
			ret = 1;
		++*count;
	} while (FindNextFileA(handle, &data));
	FindClose(handle);
	return ret;
}

static void test_hidden_files(void)
{
	char name[30];
	int i, count;

	if (!see_everything)
		return;
	CreateDirectoryA(file("list"), NULL);
	write_file("list\\a.txt", "a", 1);
	write_file("list\\hidden.txt", "a", 1);
	write_file("list\\z.txt", "a", 1);
	CHECK(in_list("list\\*", "a.txt", &count));
	CHECK(count == 4, "%d", count);
	CHECK(!in_list("list\\*", "hidden.txt", &count));
	CHECK(!in_list("list\\hidden.txt", "hidden.txt", &count) && !count);
	CHECK(in_list("list\\z*", "z.txt", &count) && count == 1);
	CHECK(GetFileAttributesA(file("list\\hidden.txt")) != INVALID_FILE_ATTRIBUTES);
	/* more than one buffer full */
	for (i = 0; i < 200; i++) {
		sprintf(name, "list\\hidden%d", i);
		write_file(name, "", 0);
		sprintf(name, "list\\shown%d", i);
		write_file(name, "", 0);
	}
	CHECK(!in_list("list\\*", "hidden0", &count) && !in_list("list\\*", "hidden199", &count));
	CHECK(count == 204, "%d", count);
	CHECK(!in_list("list\\hidden*", "", &count) && !count);
	for (i = 0; i < 200; i++) {
		sprintf(name, "list\\hidden%d", i);
		DeleteFileA(file(name));
		sprintf(name, "list\\shown%d", i);
		DeleteFileA(file(name));
	}
	DeleteFileA(file("list\\a.txt"));
	DeleteFileA(file("list\\z.txt"));
	CHECK(!RemoveDirectoryA(file("list")) && GetLastError() == ERROR_DIR_NOT_EMPTY);
	DeleteFileA(file("list\\hidden.txt"));
	CHECK(RemoveDirectoryA(file("list")));
}

/* a virus scanner's thread */
static DWORD WINAPI scanner(void *arg)
{
	struct {
		FILTER_MESSAGE_HEADER header;
		struct question question;
	} message;
	struct {
		FILTER_REPLY_HEADER header;
		struct answer answer;
	} reply;
	HRESULT hr;

	while ((hr = FilterGetMessage(port, &message.header, sizeof(message), NULL)) == S_OK) {
		InterlockedIncrement(&questions);
		wcscpy(last_question, message.question.name);
		reply.header.MessageId = message.header.MessageId;
		reply.header.Status = 0;
		reply.answer.good = !strstr((char *)message.question.data, "virus");
		if (message.header.ReplyLength != sizeof(FILTER_REPLY_HEADER) + sizeof(struct answer))
			CHECK(!"ReplyLength", "%lu", message.header.ReplyLength);
		hr = FilterReplyMessage(port, &reply.header, sizeof(FILTER_REPLY_HEADER) + sizeof(struct answer));
		CHECK(hr == S_OK, "%lx", hr);
	}
	return hr;
}

static HANDLE scanner_threads[2];

static void test_scan(void)
{
	char buffer[20];
	HANDLE handle;
	int i;

	for (i = 0; i < 2; i++)
		scanner_threads[i] = CreateThread(NULL, 0, scanner, NULL, 0, NULL);
	write_file("scan good.txt", "all is well", 11);
	CHECK(questions == 1, "%ld", questions);
	CHECK(read_file("scan good.txt", buffer, sizeof(buffer)) == 11);
	CHECK(questions == 2, "%ld", questions);
	CHECK(!wcsicmp(last_question, L"scan good.txt"), "%ls", last_question);
	write_file("scan bad.txt", "a virus", 7);
	CHECK(open_file("scan bad.txt", GENERIC_READ, OPEN_EXISTING, 0) == INVALID_HANDLE_VALUE &&
	      GetLastError() == ERROR_VIRUS_INFECTED);
	CHECK(open_file("scan bad.txt", GENERIC_READ, OPEN_EXISTING, 0) == INVALID_HANDLE_VALUE);
	/* renamed, it can be opened */
	handle = open_file("scan good.txt", DELETE, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE);
	CHECK(handle != INVALID_HANDLE_VALUE);
	CloseHandle(handle);
	CHECK(GetFileAttributesA(file("scan good.txt")) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND);
}

static void get_counts(struct counts *counts)
{
	DWORD size = 0;

	memset(counts, 0, sizeof(*counts));
	CHECK(command(CMD_COUNTS, counts, sizeof(*counts), &size) == S_OK && size == sizeof(*counts), "%lu", size);
}

/* The filter keeps track of the locks, the file system never hears about them. */
struct waiter {
	HANDLE file, thread;
	DWORD id, error;
	int read;
};

static DWORD WINAPI wait_thread(void *arg)
{
	struct waiter *waiter = arg;
	OVERLAPPED ov = { 0 };
	char buffer[10];
	DWORD n;

	waiter->error = 0;
	if (waiter->read ? !ReadFile(waiter->file, buffer, sizeof(buffer), &n, NULL)
			 : !LockFileEx(waiter->file, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov))
		waiter->error = GetLastError();
	return 0;
}

static void start_waiter(struct waiter *waiter, HANDLE file, int read)
{
	waiter->file = file;
	waiter->read = read;
	waiter->thread = CreateThread(NULL, 0, wait_thread, waiter, 0, &waiter->id);
	CHECK(WaitForSingleObject(waiter->thread, 700) == WAIT_TIMEOUT);
}

static void end_waiter(struct waiter *waiter, DWORD error)
{
	CHECK(WaitForSingleObject(waiter->thread, 30000) == WAIT_OBJECT_0);
	CloseHandle(waiter->thread);
	CHECK(waiter->error == error, "%lu", waiter->error);
}

static void cancel_waiter(struct waiter *waiter)
{
	CHECK(CancelSynchronousIo(waiter->thread), "%lu", GetLastError());
	end_waiter(waiter, ERROR_OPERATION_ABORTED);
}

struct watch {
	HANDLE dir;
	OVERLAPPED ov;
	DWORD buffer[256];
	DWORD size, error;
};
static DWORD WINAPI sync_watch_thread(void *arg);

/* another process waits and is killed */
#define WAITER_EVENT "LswTestFilterWaiter"

static void kill_waiter(const char *name)
{
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	char cmd[2 * MAX_PATH + 30];
	HANDLE event = CreateEventA(NULL, FALSE, FALSE, WAITER_EVENT);

	sprintf(cmd, "\"%s\" wait \"%s\"", self, file(name));
	CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi));
	watched = pi.dwProcessId;
	clear_log();
	ResumeThread(pi.hThread);
	CHECK(WaitForSingleObject(event, 60000) == WAIT_OBJECT_0);
	CloseHandle(event);
	CHECK(WaitForSingleObject(pi.hProcess, 2000) == WAIT_TIMEOUT);
	CHECK(TerminateProcess(pi.hProcess, 5));
	CHECK(WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
}

static int wait_for_file(const char *name)
{
	HANDLE event = OpenEventA(EVENT_MODIFY_STATE, FALSE, WAITER_EVENT);
	struct waiter waiter;
	struct watch w;

	if (strstr(name, "\\watch")) {
		w.dir = CreateFileA(name, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
				    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
		SetEvent(event);
		sync_watch_thread(&w);
		return 1;
	}
	waiter.file = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
				  OPEN_EXISTING, 0, NULL);
	waiter.read = !strstr(name, "locks");
	SetEvent(event);
	wait_thread(&waiter);
	return 1;
}

static int wait_count(const ULONG *count, struct counts *counts, ULONG expected)
{
	int i;

	for (i = 0; i < 100; i++) {
		get_counts(counts);
		if (*count >= expected)
			break;
		Sleep(100);
	}
	return *count == expected;
}

static void test_locks(void)
{
	OVERLAPPED ov = { 0 };
	struct counts before, now;
	struct waiter waiter;
	char buffer[40];
	HANDLE a, b;
	DWORD n;

	get_counts(&before);
	write_file("locks.txt", "0123456789abcdefghij", 20);
	a = open_file("locks.txt", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0);
	b = open_file("locks.txt", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0);
	CHECK(a != INVALID_HANDLE_VALUE && b != INVALID_HANDLE_VALUE);

	CHECK(LockFile(a, 0, 0, 10, 0));
	CHECK(!LockFile(b, 5, 0, 10, 0) && GetLastError() == ERROR_LOCK_VIOLATION);
	CHECK(!ReadFile(b, buffer, 20, &n, NULL) && GetLastError() == ERROR_LOCK_VIOLATION);
	CHECK(!WriteFile(b, "x", 1, &n, NULL) && GetLastError() == ERROR_LOCK_VIOLATION);
	CHECK(ReadFile(a, buffer, 20, &n, NULL) && n == 20);
	SetFilePointer(b, 10, NULL, FILE_BEGIN);
	CHECK(ReadFile(b, buffer, 10, &n, NULL) && n == 10 && buffer[0] == 'a');
	CHECK(!UnlockFile(b, 0, 0, 10, 0) && GetLastError() == ERROR_NOT_LOCKED);
	CHECK(!UnlockFile(a, 0, 0, 5, 0) && GetLastError() == ERROR_NOT_LOCKED);

	/* somebody gets the lock when it is free */
	start_waiter(&waiter, b, 0);
	CHECK(UnlockFile(a, 0, 0, 10, 0));
	end_waiter(&waiter, 0);
	CHECK(!LockFile(a, 0, 0, 10, 0) && GetLastError() == ERROR_LOCK_VIOLATION);
	get_counts(&now);
	CHECK(now.locks - before.locks == 3, "%lu", now.locks - before.locks);	/* two locks, and one that is gone */
	CHECK(now.unlocks - before.unlocks == 1, "%lu", now.unlocks - before.unlocks);

	/* or doesn't want it any more */
	start_waiter(&waiter, a, 0);
	cancel_waiter(&waiter);
	CHECK(wait_count(&now.canceled, &now, before.canceled + 1), "%lu", now.canceled - before.canceled);
	kill_waiter("locks.txt");
	CHECK(wait_count(&now.canceled, &now, before.canceled + 2), "%lu", now.canceled - before.canceled);

	/* the locks of a file are gone when it is closed */
	start_waiter(&waiter, a, 0);
	CloseHandle(b);
	end_waiter(&waiter, 0);
	get_counts(&now);
	CHECK(now.unlocks - before.unlocks == 2, "%lu", now.unlocks - before.unlocks);

	/* two that can share it */
	CHECK(UnlockFileEx(a, 0, 10, 0, &ov));
	b = open_file("locks.txt", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0);
	CHECK(LockFileEx(a, LOCKFILE_FAIL_IMMEDIATELY, 0, 10, 0, &ov));
	CHECK(LockFileEx(b, LOCKFILE_FAIL_IMMEDIATELY, 0, 10, 0, &ov));
	CHECK(!LockFileEx(b, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov));
	CHECK(ReadFile(b, buffer, 5, &n, NULL) && n == 5);
	SetFilePointer(b, 0, NULL, FILE_BEGIN);
	CHECK(!WriteFile(b, "x", 1, &n, NULL) && GetLastError() == ERROR_LOCK_VIOLATION);
	CloseHandle(b);
	CloseHandle(a);
	get_counts(&now);
	CHECK(now.unlocks - before.unlocks == 5, "%lu", now.unlocks - before.unlocks);
	CHECK(DeleteFileA(file("locks.txt")));
}

/* reads that never end by themselves */
static void test_cancel(void)
{
	struct counts before, now;
	struct waiter waiter, others[3];
	HANDLE handle;
	int i;

	get_counts(&before);
	write_file("wait.txt", "0123456789", 10);
	handle = open_file("wait.txt", GENERIC_READ, OPEN_EXISTING, 0);
	start_waiter(&waiter, handle, 1);
	cancel_waiter(&waiter);
	CloseHandle(handle);
	kill_waiter("wait.txt");
	CHECK(wait_count(&now.canceled, &now, before.canceled + 2), "%lu", now.canceled - before.canceled);
	CHECK(DeleteFileA(file("wait.txt")));

	/* the filter has them in a queue */
	write_file("queue.txt", "0123456789", 10);
	for (i = 0; i < 3; i++)
		start_waiter(&others[i], open_file("queue.txt", GENERIC_READ, OPEN_EXISTING, 0), 1);
	cancel_waiter(&others[1]);
	kill_waiter("queue.txt");
	CHECK(wait_count(&now.canceled, &now, before.canceled + 4), "%lu", now.canceled - before.canceled);
	CHECK(now.queued - before.queued == 4, "%lu", now.queued - before.queued);
	CHECK(command(CMD_RELEASE, NULL, 0, NULL) == S_OK);
	end_waiter(&others[0], 0);
	end_waiter(&others[2], 0);
	for (i = 0; i < 3; i++)
		CloseHandle(others[i].file);
	CHECK(DeleteFileA(file("queue.txt")));
}

/* Overlapped requests for a lock that somebody else has: the program goes on until it gets the lock. */
static void test_lock_requests(const char *name, int kept_by_filter)
{
	OVERLAPPED ov = { 0 }, ov2 = { 0 };
	struct entry *e;
	HANDLE a, b;
	DWORD n = 0;
	WCHAR name_w[60];
	double start;

	MultiByteToWideChar(CP_ACP, 0, name, -1, name_w, ARRAYSIZE(name_w));
	write_file(name, "0123456789abcdefghij", 20);
	a = open_file(name, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
	b = open_file(name, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
	CHECK(a != INVALID_HANDLE_VALUE && b != INVALID_HANDLE_VALUE);
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	ov2.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);

	CHECK(LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov) || GetLastError() == ERROR_IO_PENDING);
	CHECK(GetOverlappedResult(a, &ov, &n, TRUE));
	clear_log();
	start = seconds();
	CHECK(!LockFileEx(b, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov2) && GetLastError() == ERROR_IO_PENDING);
	CHECK(seconds() - start < 5, "%.1f", seconds() - start);
	CHECK(WaitForSingleObject(ov2.hEvent, 300) == WAIT_TIMEOUT);
	CHECK(!GetOverlappedResult(b, &ov2, &n, FALSE) && GetLastError() == ERROR_IO_INCOMPLETE);
	get_log();
	CHECK((e = find(LOCK, 0, name_w)) && e->offset == 0 && e->length == 10 && e->access == 1);
	CHECK(!find(LOCK, 1, NULL));

	/* other requests go on */
	CHECK(LockFileEx(b, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 5, 0, &(OVERLAPPED){ .Offset = 10 }) ||
	      GetLastError() == ERROR_IO_PENDING);

	CHECK(UnlockFileEx(a, 0, 10, 0, &ov));
	CHECK(WaitForSingleObject(ov2.hEvent, 10000) == WAIT_OBJECT_0);
	CHECK(GetOverlappedResult(b, &ov2, &n, FALSE), "%lu", GetLastError());
	CHECK(!LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 10, 0, &ov) &&
	      GetLastError() == ERROR_LOCK_VIOLATION);
	if (!kept_by_filter) {
		get_log();
		CHECK((e = find(LOCK, 1, NULL)) && e->status == 0, "%lx", e ? e->status : ~0);
	}

	/* cancelled */
	clear_log();
	ResetEvent(ov.hEvent);
	CHECK(!LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov) && GetLastError() == ERROR_IO_PENDING);
	CHECK(WaitForSingleObject(ov.hEvent, 100) == WAIT_TIMEOUT);
	CHECK(CancelIoEx(a, &ov), "%lu", GetLastError());
	CHECK(WaitForSingleObject(ov.hEvent, 10000) == WAIT_OBJECT_0);
	CHECK(!GetOverlappedResult(a, &ov, &n, FALSE) && GetLastError() == ERROR_OPERATION_ABORTED, "%lu", GetLastError());
	if (!kept_by_filter) {
		get_log();
		CHECK((e = find(LOCK, 1, NULL)) && e->status == 0xc0000120 /* STATUS_CANCELLED */, "%lx", e ? e->status : ~0);
	}
	CHECK(!CancelIoEx(a, &ov) && GetLastError() == ERROR_NOT_FOUND);

	/* the owner closes the file */
	ResetEvent(ov.hEvent);
	CHECK(!LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov) && GetLastError() == ERROR_IO_PENDING);
	CloseHandle(b);
	CHECK(WaitForSingleObject(ov.hEvent, 10000) == WAIT_OBJECT_0);
	CHECK(GetOverlappedResult(a, &ov, &n, FALSE), "%lu", GetLastError());
	CloseHandle(a);
	CloseHandle(ov.hEvent);
	CloseHandle(ov2.hEvent);
	CHECK(DeleteFileA(file(name)));
	clear_log();
}

static void test_waiting_locks(void)
{
	test_lock_requests("plain lock.txt", 0);
	test_lock_requests("locks.txt", 1);
}

/* programs that want to know what changes in a directory */
static void open_watch(struct watch *w, const char *name, DWORD flags)
{
	memset(w, 0, sizeof(*w));
	w->dir = open_file(name, FILE_LIST_DIRECTORY, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | flags);
	CHECK(w->dir != INVALID_HANDLE_VALUE, "%s", name);
	w->ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
}

static void close_watch(struct watch *w)
{
	CloseHandle(w->dir);
	CloseHandle(w->ov.hEvent);
}

static BOOL start_watch(struct watch *w, BOOL tree, DWORD filter)
{
	ResetEvent(w->ov.hEvent);
	memset(w->buffer, 0xcc, sizeof(w->buffer));
	return ReadDirectoryChangesW(w->dir, w->buffer, sizeof(w->buffer), tree, filter, NULL, &w->ov, NULL);
}

static int is_quiet(struct watch *w)
{
	return WaitForSingleObject(w->ov.hEvent, 300) == WAIT_TIMEOUT;
}

/* the result, as an error code */
static DWORD get_result(struct watch *w)
{
	w->size = 0;
	if (WaitForSingleObject(w->ov.hEvent, 10000))
		return ERROR_TIMEOUT;
	return GetOverlappedResult(w->dir, &w->ov, &w->size, FALSE) ? 0 : GetLastError();
}

static int is_change(const DWORD *buffer, DWORD size, DWORD action, const WCHAR *name)
{
	const FILE_NOTIFY_INFORMATION *info = (const FILE_NOTIFY_INFORMATION *)buffer;

	return size >= offsetof(FILE_NOTIFY_INFORMATION, FileName) + wcslen(name) * 2 && info->Action == action &&
	       info->FileNameLength == wcslen(name) * 2 && !memcmp(info->FileName, name, info->FileNameLength);
}

static struct entry *find_notify(int post)
{
	DWORD i;

	for (i = 0; i < entry_count; i++)
		if (entries[i].major == DIR && entries[i].minor == NOTIFY && entries[i].post == post && !entries[i].instance)
			return &entries[i];
	return NULL;
}

/* the filter hears about the end of a request that the program has seen already */
static struct entry *wait_for_notify(void)
{
	struct entry *e;
	DWORD i, size;

	get_log();
	for (i = 0; !(e = find_notify(1)) && i < 1000; i++) {
		Sleep(10);
		size = 0;
		if (command(CMD_LOG, entries + entry_count, sizeof(entries) - entry_count * sizeof(entries[0]), &size))
			break;
		entry_count += size / sizeof(entries[0]);
	}
	return e;
}

static DWORD WINAPI start_watch_thread(void *arg)
{
	return start_watch(arg, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
}

static DWORD WINAPI sync_watch_thread(void *arg)
{
	struct watch *w = arg;

	w->error = ReadDirectoryChangesW(w->dir, w->buffer, sizeof(w->buffer), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME,
					 &w->size, NULL, NULL) ? 0 : GetLastError();
	return 0;
}

static DWORD done_error = ~0, done_size;
static void WINAPI watch_done(DWORD error, DWORD size, OVERLAPPED *ov)
{
	done_error = error;
	done_size = size;
}

static void test_notifications(void)
{
	const DWORD names = FILE_NOTIFY_CHANGE_FILE_NAME;
	HANDLE find_change, iocp, thread;
	struct counts before, now;
	struct watch w, w2;
	OVERLAPPED *ov;
	struct entry *e;
	ULONG_PTR key;
	DWORD n;

	CHECK(CreateDirectoryA(file("watch"), NULL));
	open_watch(&w, "watch", FILE_FLAG_OVERLAPPED);
	clear_log();
	CHECK(start_watch(&w, TRUE, names), "%lu", GetLastError());
	CHECK(is_quiet(&w));
	get_log();
	CHECK((e = find_notify(0)) && e->access == names && e->length == sizeof(w.buffer) && (e->flags & 1 /* SL_WATCH_TREE */) &&
	      !wcsicmp(e->name, L"watch"));
	CHECK(!find_notify(1));
	write_file("watch\\new.txt", "new", 3);
	CHECK(get_result(&w) == 0 && is_change(w.buffer, w.size, FILE_ACTION_ADDED, L"new.txt"), "%lu", w.size);
	CHECK((e = wait_for_notify()) && e->status == 0 && e->information == w.size, "%lx", e ? e->status : ~0);

	/* it has happened before the next request */
	CHECK(DeleteFileA(file("watch\\new.txt")));
	clear_log();
	CHECK(start_watch(&w, TRUE, names));
	CHECK(get_result(&w) == 0 && is_change(w.buffer, w.size, FILE_ACTION_REMOVED, L"new.txt"), "%lu", w.size);
	CHECK((e = wait_for_notify()) && e->status == 0, "%lx", e ? e->status : ~0);

	/* cancelled */
	clear_log();
	CHECK(start_watch(&w, FALSE, names));
	CHECK(is_quiet(&w));
	CHECK(CancelIoEx(w.dir, &w.ov), "%lu", GetLastError());
	CHECK(get_result(&w) == ERROR_OPERATION_ABORTED, "%lu", GetLastError());
	CHECK((e = wait_for_notify()) && e->status == 0xc0000120 && !(e->flags & 1), "%lx", e ? e->status : ~0);

	/* CancelIo() and the end of the thread are the same */
	clear_log();
	CHECK(start_watch(&w, FALSE, names));
	CHECK(CancelIo(w.dir));
	CHECK(get_result(&w) == ERROR_OPERATION_ABORTED, "%lu", GetLastError());
	thread = CreateThread(NULL, 0, start_watch_thread, &w, 0, NULL);
	CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
	CloseHandle(thread);
	CHECK(get_result(&w) == ERROR_OPERATION_ABORTED, "%lu", GetLastError());

	/* the directory is closed */
	clear_log();
	CHECK(start_watch(&w, FALSE, names));
	CHECK(is_quiet(&w));
	CloseHandle(w.dir);
	CHECK(WaitForSingleObject(w.ov.hEvent, 10000) == WAIT_OBJECT_0 && w.ov.Internal == 0x10b /* STATUS_NOTIFY_CLEANUP */,
	      "%lx", (DWORD)w.ov.Internal);
	CHECK((e = wait_for_notify()) && e->status == 0x10b, "%lx", e ? e->status : ~0);
	CloseHandle(w.ov.hEvent);

	/* two that watch the same directory, one of them with a completion port */
	open_watch(&w, "watch", FILE_FLAG_OVERLAPPED);
	open_watch(&w2, "watch", FILE_FLAG_OVERLAPPED);
	iocp = CreateIoCompletionPort(w2.dir, NULL, 77, 0);
	CHECK(iocp != NULL);
	CHECK(start_watch(&w, FALSE, names) && start_watch(&w2, FALSE, names));
	CHECK(!GetQueuedCompletionStatus(iocp, &n, &key, &ov, 300) && !ov);
	write_file("watch\\both.txt", "", 0);
	CHECK(get_result(&w) == 0 && is_change(w.buffer, w.size, FILE_ACTION_ADDED, L"both.txt"));
	CHECK(GetQueuedCompletionStatus(iocp, &n, &key, &ov, 10000) && key == 77 && ov == &w2.ov &&
	      is_change(w2.buffer, n, FILE_ACTION_ADDED, L"both.txt"));
	close_watch(&w2);
	CloseHandle(iocp);

	/* with a completion routine */
	CHECK(ReadDirectoryChangesW(w.dir, w.buffer, sizeof(w.buffer), FALSE, names, NULL, &w.ov, watch_done));
	CHECK(!SleepEx(200, TRUE) && done_error == ~0);
	CHECK(DeleteFileA(file("watch\\both.txt")));
	CHECK(SleepEx(10000, TRUE) == WAIT_IO_COMPLETION && !done_error &&
	      is_change(w.buffer, done_size, FILE_ACTION_REMOVED, L"both.txt"), "%lu", done_error);
	close_watch(&w);

	/* a thread that waits */
	open_watch(&w, "watch", 0);
	thread = CreateThread(NULL, 0, sync_watch_thread, &w, 0, NULL);
	CHECK(WaitForSingleObject(thread, 300) == WAIT_TIMEOUT);
	write_file("watch\\sync.txt", "", 0);
	CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
	CloseHandle(thread);
	CHECK(!w.error && is_change(w.buffer, w.size, FILE_ACTION_ADDED, L"sync.txt"), "%lu", w.error);
	thread = CreateThread(NULL, 0, sync_watch_thread, &w, 0, NULL);
	CHECK(WaitForSingleObject(thread, 300) == WAIT_TIMEOUT);
	CHECK(CancelSynchronousIo(thread), "%lu", GetLastError());
	CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0 && w.error == ERROR_OPERATION_ABORTED, "%lu", w.error);
	CloseHandle(thread);
	close_watch(&w);

	/* without details */
	find_change = FindFirstChangeNotificationA(file("watch"), FALSE, names);
	CHECK(find_change != INVALID_HANDLE_VALUE);
	CHECK(WaitForSingleObject(find_change, 200) == WAIT_TIMEOUT);
	CHECK(DeleteFileA(file("watch\\sync.txt")));
	CHECK(WaitForSingleObject(find_change, 10000) == WAIT_OBJECT_0);
	CHECK(FindNextChangeNotification(find_change));
	CHECK(WaitForSingleObject(find_change, 200) == WAIT_TIMEOUT);
	CHECK(FindCloseChangeNotification(find_change));

	/* the program is killed */
	kill_waiter("watch");
	CHECK((e = wait_for_notify()) && (e->status == 0xc0000120 || e->status == 0x10b), "%lx", e ? e->status : ~0);
	watched = 0;
	CHECK(RemoveDirectoryA(file("watch")));

	/* the filter wants to know about directories only */
	CHECK(CreateDirectoryA(file("short"), NULL));
	open_watch(&w, "short", FILE_FLAG_OVERLAPPED);
	CHECK(start_watch(&w, FALSE, names));
	write_file("short\\file.txt", "", 0);
	CHECK(is_quiet(&w));
	CHECK(CreateDirectoryA(file("short\\dir"), NULL));
	CHECK(get_result(&w) == 0 && is_change(w.buffer, w.size, FILE_ACTION_ADDED, L"dir"), "%lu", w.size);
	close_watch(&w);
	CHECK(DeleteFileA(file("short\\file.txt")) && RemoveDirectoryA(file("short\\dir")) && RemoveDirectoryA(file("short")));

	/* the filter makes something up */
	CHECK(CreateDirectoryA(file("virtual"), NULL));
	open_watch(&w, "virtual", FILE_FLAG_OVERLAPPED);
	CHECK(start_watch(&w, FALSE, names));
	CHECK(get_result(&w) == 0 && is_change(w.buffer, w.size, FILE_ACTION_ADDED, VIRTUAL_CHANGE), "%lu", w.size);
	close_watch(&w);
	CHECK(RemoveDirectoryA(file("virtual")));

	/* the filter keeps the request for a while */
	get_counts(&before);
	CHECK(CreateDirectoryA(file("queue"), NULL));
	open_watch(&w, "queue", FILE_FLAG_OVERLAPPED);
	CHECK(start_watch(&w, FALSE, names));
	CHECK(is_quiet(&w));
	CHECK(CancelIoEx(w.dir, &w.ov), "%lu", GetLastError());
	CHECK(get_result(&w) == ERROR_OPERATION_ABORTED, "%lu", GetLastError());
	CHECK(wait_count(&now.canceled, &now, before.canceled + 1), "%lu", now.canceled - before.canceled);
	CHECK(start_watch(&w, FALSE, names));
	CHECK(is_quiet(&w));
	CHECK(command(CMD_RELEASE, NULL, 0, NULL) == S_OK);
	CHECK(is_quiet(&w));
	write_file("queue\\queued.txt", "", 0);
	CHECK(get_result(&w) == 0 && is_change(w.buffer, w.size, FILE_ACTION_ADDED, L"queued.txt"), "%lu", w.size);
	get_counts(&now);
	CHECK(now.queued == before.queued + 2, "%lu", now.queued - before.queued);
	/* or until the file is closed */
	CHECK(start_watch(&w, FALSE, names));
	CloseHandle(w.dir);
	CHECK(WaitForSingleObject(w.ov.hEvent, 10000) == WAIT_OBJECT_0, "%lx", (DWORD)w.ov.Internal);
	CHECK(wait_count(&now.canceled, &now, before.canceled + 2), "%lu", now.canceled - before.canceled);
	CloseHandle(w.ov.hEvent);
	CHECK(DeleteFileA(file("queue\\queued.txt")) && RemoveDirectoryA(file("queue")));
	clear_log();
}

/* many requests that end in all possible ways at about the same time */
static DWORD WINAPI notify_thread(void *arg)
{
	int i, nr = (INT_PTR)arg;
	char name[30], new[40];
	struct watch w;
	DWORD error;

	sprintf(name, "watch%d", nr);
	CHECK(CreateDirectoryA(file(name), NULL));
	for (i = 0; i < 60; i++) {
		sprintf(new, "%s\\%d", name, i);
		open_watch(&w, name, FILE_FLAG_OVERLAPPED);
		CHECK(start_watch(&w, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME));
		switch ((i + nr) % 4) {
		case 0:
			write_file(new, "", 0);
			CHECK(get_result(&w) == 0 && w.size);
			break;
		case 1:
			CancelIoEx(w.dir, &w.ov);
			CHECK((error = get_result(&w)) == ERROR_OPERATION_ABORTED, "%lu", error);
			break;
		case 2:
			write_file(new, "", 0);
			CancelIoEx(w.dir, &w.ov);
			error = get_result(&w);
			CHECK(!error || error == ERROR_OPERATION_ABORTED, "%lu", error);
			break;
		case 3:
			CloseHandle(w.dir);
			CHECK(WaitForSingleObject(w.ov.hEvent, 10000) == WAIT_OBJECT_0);
			CloseHandle(w.ov.hEvent);
			continue;
		}
		close_watch(&w);
		DeleteFileA(file(new));
	}
	CHECK(RemoveDirectoryA(file(name)));
	return 0;
}

static void test_notify_threads(void)
{
	HANDLE threads[6];
	int i;

	for (i = 0; i < ARRAYSIZE(threads); i++)
		threads[i] = CreateThread(NULL, 0, notify_thread, (void *)(INT_PTR)i, 0, NULL);
	CHECK(WaitForMultipleObjects(ARRAYSIZE(threads), threads, TRUE, 120000) == WAIT_OBJECT_0);
	for (i = 0; i < ARRAYSIZE(threads); i++)
		CloseHandle(threads[i]);
	clear_log();
}

static DWORD WINAPI close_thread(void *arg)
{
	Sleep(20);
	CloseHandle(arg);
	Sleep(500);
	return 0;
}

/* a thread waits for the directory itself when another one closes it, like in FindCloseChangeNotification() */
static void test_wait_for_closed_directory(void)
{
	HANDLE handles[2];
	DWORD status;
	int i;

	CHECK(CreateDirectoryA(file("closed"), NULL));
	for (i = 0; i < 5; i++) {
		handles[0] = FindFirstChangeNotificationA(file("closed"), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
		CHECK(handles[0] != INVALID_HANDLE_VALUE);
		CHECK(WaitForSingleObject(handles[0], 0) == WAIT_TIMEOUT);
		handles[1] = CreateThread(NULL, 0, close_thread, handles[0], 0, NULL);
		SetLastError(0);
		status = WaitForMultipleObjects(2, handles, FALSE, 10000);
		CHECK(status == WAIT_OBJECT_0, "%ld", status);
		CHECK(WaitForSingleObject(handles[1], 10000) == WAIT_OBJECT_0);
		CloseHandle(handles[1]);
	}
	CHECK(RemoveDirectoryA(file("closed")));
	clear_log();
}

/* How often has an instance seen this for a file that a driver works with? */
static int count_entries(int instance, int major, const WCHAR *name, int generated)
{
	DWORD i;
	int count = 0;

	for (i = 0; i < entry_count; i++)
		if (entries[i].instance == instance && entries[i].major == major && !entries[i].post &&
		    entries[i].generated == generated && !wcsicmp(entries[i].name, name))
			count++;
	return count;
}

/* the filter works with a file itself */
static void test_generated_io(void)
{
	static const struct {
		int major, count;
	} ops[] = {
		{ CREATE, 1 }, { WRITE, 1 }, { READ, 4 }, { QUERY_INFO, 1 }, { FLUSH, 1 }, { FSCTL, 1 }, { SET_INFO, 1 },
		{ CLEANUP, 1 }, { CLOSE, 1 },
	};
	int i, j, instance, first = -1, last = -1;
	char buffer[20];
	HRESULT hr;

	write_file("target.txt", "target", 6);
	write_file("below.txt", "not this one", 12);
	write_file("late.txt", "0123456789", 10);
	hr = FilterAttachAtAltitude(FILTER, drive, FLT_SECOND_ALTITUDE, L"second", 0, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(DeleteFileA(file("target.txt")));
	write_file("target.txt", "target", 6);

	/* for the first instance, the second one and none */
	for (i = 0; i < 3; i++) {
		clear_log();
		param = i;
		CHECK(command(CMD_GENERATED, NULL, 0, NULL) == S_OK);
		param = 0;
		get_log();
		for (instance = 0; instance < 2; instance++) {
			for (j = 0; j < ARRAYSIZE(ops); j++) {
				/* The file is opened without an instance in the last case, but the rest is done for the first
				 * one that there is, and closing it is seen by all that have seen that it was opened. */
				int all = ops[j].major == CREATE || ops[j].major == CLEANUP || ops[j].major == CLOSE;
				int expected = i == 0 ? instance == 1 : i == 1 ? 0 : all ? 1 : -1;
				int n = count_entries(instance, ops[j].major, L"generated.txt", all && ops[j].major != CREATE ? 0 : 1);

				/* these two may come without a program or a mark */
				if (ops[j].major == CLEANUP || ops[j].major == CLOSE)
					n += count_entries(instance, ops[j].major, L"generated.txt", 1);
				if (expected >= 0)
					CHECK(n == expected * ops[j].count, "case %d, instance %d, operation %d: %d", i, instance,
					      ops[j].major, n);
			}
		}
	}

	/* a file that is read by the first instance before the program gets it */
	write_file("scan twice.txt", "nothing", 7);
	clear_log();
	CHECK(read_file("scan twice.txt", buffer, sizeof(buffer)) == 7);
	get_log();
	for (i = 0; i < entry_count; i++) {
		if (entries[i].major == READ && entries[i].instance == 1 && entries[i].generated && first < 0)
			first = i;
		if (entries[i].major == CREATE && entries[i].instance == 1 && entries[i].post && last < 0)
			last = i;
	}
	CHECK(last >= 0 && first > last, "%d, %d", first, last);
	CHECK(count_entries(0, READ, L"scan twice.txt", 1) == 0);
	CHECK(count_entries(1, READ, L"scan twice.txt", 1) == 1);
	if (see_everything)
		CHECK(count_entries(0, READ, L"scan twice.txt", 0) >= 1);

	/* programs are sent to the other file, too */
	CHECK(read_file("below.txt", buffer, sizeof(buffer)) == 6 && !memcmp(buffer, "target", 6));
	hr = FilterDetach(FILTER, drive, L"second");
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(read_file("below.txt", buffer, sizeof(buffer)) == 12);
	CHECK(DeleteFileA(file("below.txt")) && DeleteFileA(file("target.txt")) && DeleteFileA(file("scan twice.txt")));
	CHECK(DeleteFileA(file("late.txt")));
	clear_log();
}

/* requests that haven't ended when the filter goes away */
static void test_drain(void)
{
	OVERLAPPED ov = { 0 }, ov2 = { 0 };
	struct counts before, now;
	struct watch w, queued;
	HANDLE a, b;
	double start;
	HRESULT hr;
	DWORD n;

	CHECK(CreateDirectoryA(file("watch"), NULL) && CreateDirectoryA(file("queue"), NULL));
	open_watch(&w, "watch", FILE_FLAG_OVERLAPPED);
	open_watch(&queued, "queue", FILE_FLAG_OVERLAPPED);
	write_file("wants a lock.txt", "", 0);
	a = open_file("wants a lock.txt", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
	b = open_file("wants a lock.txt", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	ov2.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	get_counts(&before);
	CHECK(LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov) || GetLastError() == ERROR_IO_PENDING);
	CHECK(!LockFileEx(b, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov2) && GetLastError() == ERROR_IO_PENDING);
	CHECK(start_watch(&w, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME));
	CHECK(start_watch(&queued, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME));
	CHECK(is_quiet(&w) && is_quiet(&queued));

	start = seconds();
	hr = FilterDetach(FILTER, drive, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(seconds() - start < 5, "%.1f", seconds() - start);
	get_counts(&now);
	CHECK(now.drained >= before.drained + 2, "%lu", now.drained - before.drained);
	CHECK(is_quiet(&w) && is_quiet(&queued));

	/* the program doesn't notice it */
	write_file("watch\\new.txt", "", 0);
	CHECK(get_result(&w) == 0 && is_change(w.buffer, w.size, FILE_ACTION_ADDED, L"new.txt"), "%lu", w.size);
	write_file("queue\\new.txt", "", 0);
	CHECK(get_result(&queued) == 0 && is_change(queued.buffer, queued.size, FILE_ACTION_ADDED, L"new.txt"), "%lu", queued.size);
	CHECK(WaitForSingleObject(ov2.hEvent, 100) == WAIT_TIMEOUT);
	CHECK(UnlockFileEx(a, 0, 10, 0, &ov));
	CHECK(WaitForSingleObject(ov2.hEvent, 10000) == WAIT_OBJECT_0 && GetOverlappedResult(b, &ov2, &n, FALSE));
	close_watch(&w);
	close_watch(&queued);
	CloseHandle(a);
	CloseHandle(b);
	CloseHandle(ov.hEvent);
	CloseHandle(ov2.hEvent);
	hr = FilterAttach(FILTER, drive, NULL, 0, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(DeleteFileA(file("wants a lock.txt")));
	CHECK(DeleteFileA(file("watch\\new.txt")) && RemoveDirectoryA(file("watch")));
	CHECK(DeleteFileA(file("queue\\new.txt")) && RemoveDirectoryA(file("queue")));
	clear_log();
}

/* The same for a filter that has put buffers of its own into the requests.  It has to stay until they aren't used
 * any more: detaching it waits for the end. */
struct held_io {
	int write;
	char data[100];
	DWORD size, error;
};

static DWORD WINAPI held_io_thread(void *arg)
{
	struct held_io *io = arg;
	HANDLE handle = open_file(io->write ? "swapped write.txt" : "swapped read.txt", GENERIC_READ | GENERIC_WRITE,
				  OPEN_EXISTING, 0);

	if (io->write ? !WriteFile(handle, io->data, sizeof(io->data), &io->size, NULL)
		      : !ReadFile(handle, io->data, sizeof(io->data), &io->size, NULL))
		io->error = GetLastError();
	CloseHandle(handle);
	return 0;
}

static void detach_first(void)
{
	double start = seconds();
	HRESULT hr = FilterDetach(FILTER, drive, L"first");

	CHECK(hr == S_OK, "%lx", hr);
	CHECK(seconds() - start < 20, "%.1f", seconds() - start);
}

static void test_drain_swapped(void)
{
	struct held_io reads = { 0 }, writes = { 1 };
	struct counts before, now;
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	char data[100], buffer[100], cmd[2 * MAX_PATH + 30];
	HANDLE threads[2];
	struct watch w;
	HRESULT hr;
	int i;

	for (i = 0; i < sizeof(data); i++)
		data[i] = i;
	get_counts(&before);
	write_file("swapped read.txt", data, sizeof(data));
	write_file("swapped write.txt", "", 0);
	CHECK(CreateDirectoryA(file("swapped dir"), NULL));
	open_watch(&w, "swapped dir", FILE_FLAG_OVERLAPPED);
	CHECK(start_watch(&w, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME));
	CHECK(is_quiet(&w));
	write_file("swapped dir\\new.txt", "", 0);
	CHECK(get_result(&w) == 0 && is_change(w.buffer, w.size, FILE_ACTION_ADDED, L"new.txt"), "%lu", w.size);
	CHECK(wait_count(&now.swapped_back, &now, before.swapped + 2) && now.swapped == before.swapped + 2, "%lu, %lu",
	      now.swapped - before.swapped, now.swapped_back - before.swapped);
	CHECK(start_watch(&w, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME));

	hr = FilterAttachAtAltitude(FILTER, drive, FLT_SECOND_ALTITUDE, L"second", 0, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	memcpy(writes.data, data, sizeof(data));
	threads[0] = CreateThread(NULL, 0, held_io_thread, &reads, 0, NULL);
	threads[1] = CreateThread(NULL, 0, held_io_thread, &writes, 0, NULL);
	CHECK(wait_count(&now.held, &now, before.held + 2), "%lu", now.held - before.held);
	detach_first();
	get_counts(&now);
	CHECK(now.swapped == before.swapped + 5 && now.swapped_back == before.swapped + 5, "%lu, %lu",
	      now.swapped - before.swapped, now.swapped_back - before.swapped);
	CHECK(WaitForMultipleObjects(2, threads, TRUE, 30000) == WAIT_OBJECT_0);
	CloseHandle(threads[0]);
	CloseHandle(threads[1]);
	CHECK(!reads.error && reads.size == sizeof(data) && !memcmp(reads.data, data, sizeof(data)), "%lu, %lu", reads.error, reads.size);
	CHECK(!writes.error && writes.size == sizeof(data), "%lu, %lu", writes.error, writes.size);

	/* this could take forever, so the program has to look for itself what has changed; then it goes on without the filter */
	CHECK(get_result(&w) == 0 && w.size == 0, "%lu, %lu", GetLastError(), w.size);
	CHECK(start_watch(&w, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME));
	CHECK(DeleteFileA(file("swapped dir\\new.txt")));
	CHECK(get_result(&w) == 0 && is_change(w.buffer, w.size, FILE_ACTION_REMOVED, L"new.txt"), "%lu", w.size);
	close_watch(&w);
	CHECK(RemoveDirectoryA(file("swapped dir")));

	hr = FilterDetach(FILTER, drive, L"second");
	CHECK(hr == S_OK, "%lx", hr);
	/* what is on the disk */
	CHECK(read_file("swapped write.txt", buffer, sizeof(buffer)) == sizeof(buffer));
	for (i = 0; i < sizeof(buffer) && buffer[i] == (data[i] ^ XOR_KEY); i++) ;
	CHECK(i == sizeof(buffer), "%d", i);
	hr = FilterAttach(FILTER, drive, NULL, 0, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(read_file("swapped write.txt", buffer, sizeof(buffer)) == sizeof(buffer) && !memcmp(buffer, data, sizeof(data)));

	/* the program is killed while the second instance takes its time */
	hr = FilterAttachAtAltitude(FILTER, drive, FLT_SECOND_ALTITUDE, L"second", 0, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	get_counts(&before);
	sprintf(cmd, "\"%s\" wait \"%s\"", self, file("swapped read.txt"));
	CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi));
	watched = pi.dwProcessId;
	clear_log();
	ResumeThread(pi.hThread);
	CHECK(wait_count(&now.held, &now, before.held + 1), "%lu", now.held - before.held);
	CHECK(TerminateProcess(pi.hProcess, 5));
	CHECK(WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	detach_first();
	get_counts(&now);
	CHECK(now.swapped == before.swapped + 1 && now.swapped_back == before.swapped_back + 1, "%lu, %lu",
	      now.swapped - before.swapped, now.swapped_back - before.swapped_back);
	hr = FilterDetach(FILTER, drive, L"second");
	CHECK(hr == S_OK, "%lx", hr);

	CHECK(DeleteFileA(file("swapped read.txt")) && DeleteFileA(file("swapped write.txt")));
	hr = FilterAttach(FILTER, drive, NULL, 0, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	clear_log();
}

/* the filter comes and goes while threads work with files whose contents it changes */
static volatile LONG stop_busy, busy_rounds;

static DWORD WINAPI changing_thread(void *arg)
{
	int i, nr = (INT_PTR)arg, round;
	char name[30];
	BYTE data[300];
	HANDLE handle;
	DWORD n;

	for (round = 0; !stop_busy; round++) {
		sprintf(name, "xor changing%d", nr);
		memset(data, nr + round, sizeof(data));
		handle = open_file(name, GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS, 0);
		CHECK(handle != INVALID_HANDLE_VALUE, "%lu", GetLastError());
		CHECK(WriteFile(handle, data, sizeof(data), &n, NULL) && n == sizeof(data), "%lu", GetLastError());
		SetFilePointer(handle, 0, NULL, FILE_BEGIN);
		memset(data, 0xcc, sizeof(data));
		CHECK(ReadFile(handle, data, sizeof(data), &n, NULL) && n == sizeof(data), "%lu", GetLastError());
		/* the filter may have been there for only one of the two, but then for all of it */
		CHECK(data[0] == (BYTE)(nr + round) || data[0] == (BYTE)((nr + round) ^ XOR_KEY), "%x, %x", data[0], (BYTE)(nr + round));
		for (i = 1; i < sizeof(data) && data[i] == data[0]; i++) ;
		CHECK(i == sizeof(data), "%d: %x, %x", i, data[0], data[i]);
		CloseHandle(handle);
		CHECK(DeleteFileA(file(name)), "%lu", GetLastError());
		InterlockedIncrement(&busy_rounds);
	}
	return 0;
}

static void test_busy_detach(void)
{
	struct counts counts;
	HANDLE threads[4];
	HRESULT hr;
	double start;
	LONG rounds;
	int i;

	stop_busy = busy_rounds = 0;
	for (i = 0; i < ARRAYSIZE(threads); i++)
		threads[i] = CreateThread(NULL, 0, changing_thread, (void *)(INT_PTR)(i * 16), 0, NULL);
	for (i = 0; i < 30; i++) {
		/* on a slow machine, too, something has to happen in between */
		for (rounds = busy_rounds, start = seconds(); busy_rounds < rounds + 8 && seconds() - start < 60;)
			Sleep(1);
		hr = FilterDetach(FILTER, drive, NULL);
		CHECK(hr == S_OK, "%lx", hr);
		Sleep(i % 4);
		hr = FilterAttach(FILTER, drive, NULL, 0, NULL);
		CHECK(hr == S_OK, "%lx", hr);
	}
	InterlockedExchange(&stop_busy, 1);
	CHECK(WaitForMultipleObjects(ARRAYSIZE(threads), threads, TRUE, 120000) == WAIT_OBJECT_0);
	for (i = 0; i < ARRAYSIZE(threads); i++)
		CloseHandle(threads[i]);
	get_counts(&counts);
	CHECK(wait_count(&counts.swapped_back, &counts, counts.swapped), "%lu, %lu", counts.swapped, counts.swapped_back);
	clear_log();
}

/* a handle that isn't a file is no directory */
static void test_other_handles(void)
{
	static NTSTATUS without_filter;
	typedef NTSTATUS (WINAPI *create_file_fn)(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *, IO_STATUS_BLOCK *, LARGE_INTEGER *,
						  ULONG, ULONG, ULONG, ULONG, void *, ULONG);
	create_file_fn create_file = (create_file_fn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtCreateFile");
	UNICODE_STRING name = { 10, 12, (WCHAR *)L"a.txt" };
	HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL), handle = NULL;
	OBJECT_ATTRIBUTES attr;
	IO_STATUS_BLOCK io;
	NTSTATUS status;

	InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE, event, NULL);
	status = create_file(&handle, GENERIC_READ | SYNCHRONIZE, &attr, &io, NULL, 0, 7, FILE_OPEN, 0, NULL, 0);
	/* the first time it is called before the filter is loaded */
	if (!without_filter)
		without_filter = status;
	CHECK(status < 0 && status == without_filter, "%lx, %lx", status, without_filter);
	CHECK(!FlushFileBuffers(event) && GetLastError() == ERROR_INVALID_HANDLE, "%lu", GetLastError());
	CHECK(!LockFile(event, 0, 0, 1, 0) && GetLastError() == ERROR_INVALID_HANDLE, "%lu", GetLastError());
	CloseHandle(event);
}

static DWORD WINAPI busy_thread(void *arg)
{
	char name[30], buffer[200], data[200];
	int i, nr = (INT_PTR)arg;
	HANDLE handle;
	DWORD n;

	for (i = 0; i < 100; i++) {
		sprintf(name, "%s%d-%d", i & 1 ? "xor" : "busy", nr, i);
		memset(data, i + nr, sizeof(data));
		handle = open_file(name, GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS, 0);
		CHECK(WriteFile(handle, data, sizeof(data), &n, NULL) && n == sizeof(data));
		SetFilePointer(handle, 0, NULL, FILE_BEGIN);
		CHECK(ReadFile(handle, buffer, sizeof(buffer), &n, NULL) && n == sizeof(data) && !memcmp(buffer, data, n));
		CloseHandle(handle);
		CHECK(DeleteFileA(file(name)));
	}
	return 0;
}

static void test_threads(void)
{
	HANDLE threads[8];
	int i;

	for (i = 0; i < ARRAYSIZE(threads); i++)
		threads[i] = CreateThread(NULL, 0, busy_thread, (void *)(INT_PTR)i, 0, NULL);
	/* everything after this depends on it, and a kernel for tests can be very slow */
	CHECK(WaitForMultipleObjects(ARRAYSIZE(threads), threads, TRUE, 1200000) == WAIT_OBJECT_0);
	for (i = 0; i < ARRAYSIZE(threads); i++)
		CloseHandle(threads[i]);
	clear_log();
}

/* opens two files, and reads one while the other thread closes the second one */
static DWORD CALLBACK slow_read_thread(void *arg)
{
	HANDLE *files = arg;
	char path[MAX_PATH], data[SLOW_SIZE];
	DWORD n;
	int i;

	sprintf(path, "%s\\slow.txt", dir);
	for (i = 0; i < 2; i++) {
		files[i] = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(files[i] != INVALID_HANDLE_VALUE);
	}
	SetEvent(files[2]);
	CHECK(ReadFile(files[0], data, sizeof(data), &n, NULL));
	return 0;
}

/* a program doesn't wait until its files are closed, but it doesn't do anything else on them before that */
static void test_slow_close(void)
{
	struct counts before, after;
	HANDLE files[6], file, thread, shared[3];
	char path[MAX_PATH], data[16] = "";
	DWORD n;
	int i;

	sprintf(path, "%s\\slow.txt", dir);
	file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	for (i = 0; i < ARRAYSIZE(files); i++) {
		files[i] = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(files[i] != INVALID_HANDLE_VALUE);
	}
	CHECK(command(CMD_COUNTS, &before, sizeof(before), NULL) == S_OK);
	CloseHandle(files[0]);
	CHECK(DeviceIoControl(file, FSCTL_LSW_INVERT, data, 4, data, 4, &n, NULL) && n == 4 && data[0] == (char)0xff);
	CloseHandle(files[1]);
	CHECK(WriteFile(file, "test", 4, &n, NULL) && n == 4);
	CloseHandle(files[2]);
	SetFilePointer(file, 0, NULL, FILE_BEGIN);
	CHECK(ReadFile(file, data, 4, &n, NULL) && n == 4 && !memcmp(data, "test", 4));
	CloseHandle(files[3]);
	CHECK(FlushFileBuffers(file));
	CloseHandle(files[4]);
	CHECK(GetFileSize(file, NULL) == 4);
	CloseHandle(files[5]);
	CHECK(SetFilePointer(file, 2, NULL, FILE_BEGIN) == 2 && SetEndOfFile(file));
	CHECK(command(CMD_COUNTS, &after, sizeof(after), NULL) == S_OK);
	CHECK(after.slow_closes == before.slow_closes + 6, "%lu", after.slow_closes - before.slow_closes);
	CHECK(after.slow_requests >= before.slow_requests + 6, "%lu", after.slow_requests - before.slow_requests);
	CHECK(after.reentered == before.reentered, "%lu", after.reentered - before.reentered);

	/* several files, one after the other */
	before = after;
	for (i = 0; i < 3; i++) {
		files[i] = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(files[i] != INVALID_HANDLE_VALUE);
	}
	for (i = 0; i < 3; i++)
		CloseHandle(files[i]);
	CHECK(FlushFileBuffers(file));
	CHECK(command(CMD_COUNTS, &after, sizeof(after), NULL) == S_OK);
	CHECK(after.slow_closes == before.slow_closes + 3, "%lu", after.slow_closes - before.slow_closes);
	CHECK(after.reentered == before.reentered, "%lu", after.reentered - before.reentered);

	/* while the thread that has opened it reads something else */
	before = after;
	shared[2] = CreateEventA(NULL, FALSE, FALSE, NULL);
	thread = CreateThread(NULL, 0, slow_read_thread, shared, 0, NULL);
	CHECK(WaitForSingleObject(shared[2], 10000) == WAIT_OBJECT_0);
	Sleep(50);
	CloseHandle(shared[1]);
	CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
	CloseHandle(thread);
	CloseHandle(shared[0]);
	CloseHandle(shared[2]);
	for (i = 0; i < 100; i++) {
		CHECK(command(CMD_COUNTS, &after, sizeof(after), NULL) == S_OK);
		if (after.slow_closes == before.slow_closes + 2)
			break;
		Sleep(20);
	}
	CHECK(i < 100, "%lu", after.slow_closes - before.slow_closes);
	CHECK(after.slow_reads == before.slow_reads + 1, "%lu", after.slow_reads - before.slow_reads);
	CHECK(after.reentered == before.reentered, "%lu", after.reentered - before.reentered);
	CloseHandle(file);
	CHECK(DeleteFileA(path));
	clear_log();
}

/* another instance of the filter below the first one */
static void test_instances(void)
{
	WCHAR name[100] = L"";
	struct counts before, after, ecp;
	DWORD i, order[4], n = 0;
	char buffer[20];
	HRESULT hr;

	command(CMD_COUNTS, &before, sizeof(before), NULL);
	hr = FilterAttachAtAltitude(FILTER, drive, FLT_SECOND_ALTITUDE, L"second", sizeof(name), name);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(!wcscmp(name, L"second"), "%ls", name);
	hr = FilterAttachAtAltitude(FILTER, drive, FLT_SECOND_ALTITUDE, L"third", 0, NULL);
	CHECK(hr != S_OK);

	clear_log();
	CloseHandle(open_file("order.txt", GENERIC_WRITE, CREATE_ALWAYS, 0));
	get_log();
	for (i = 0; i < entry_count; i++)
		if (entries[i].major == CREATE && n < 4)
			order[n++] = entries[i].instance * 10 + entries[i].post;
	CHECK(n == 4 && order[0] == 0 && order[1] == 10 && order[2] == 11 && order[3] == 1, "%lu: %lu %lu %lu %lu",
	      n, order[0], order[1], order[2], order[3]);

	/* one of them tells the other something about a new file */
	get_counts(&ecp);
	write_file("ecp.txt", "12345", 5);
	CHECK(read_file("ecp.txt", buffer, sizeof(buffer)) == 5);
	get_counts(&after);
	CHECK(after.ecps == ecp.ecps + 2, "%lu", after.ecps - ecp.ecps);
	CHECK(after.acknowledged == ecp.acknowledged + 2, "%lu", after.acknowledged - ecp.acknowledged);
	CHECK(after.ecp_cleanups == ecp.ecp_cleanups + 2, "%lu", after.ecp_cleanups - ecp.ecp_cleanups);
	CHECK(DeleteFileA(file("ecp.txt")));

	hr = FilterDetach(FILTER, drive, L"second");
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(FilterDetach(FILTER, drive, L"second") != S_OK);
	command(CMD_COUNTS, &after, sizeof(after), NULL);
	CHECK(after.setups == before.setups + 1);
	CHECK(after.teardown_starts == before.teardown_starts + 1 && after.teardowns == before.teardowns + 1);
	CHECK(after.cleanups[0] == before.cleanups[0] + 1);
	clear_log();
	CloseHandle(open_file("order.txt", GENERIC_WRITE, CREATE_ALWAYS, 0));
	get_log();
	for (i = n = 0; i < entry_count; i++)
		n += entries[i].instance;
	CHECK(entry_count && !n);
	CHECK(DeleteFileA(file("order.txt")));
}

static void test_detach(void)
{
	struct counts counts;
	HANDLE handle;
	HRESULT hr;
	DWORD size;

	command(CMD_COUNTS, &counts, sizeof(counts), NULL);
	/* every file is closed */
	CHECK(counts.contexts[1] && counts.contexts[2]);
	CHECK(counts.contexts[1] == counts.cleanups[1], "%lu, %lu", counts.contexts[1], counts.cleanups[1]);
	CHECK(counts.contexts[2] == counts.cleanups[2], "%lu, %lu", counts.contexts[2], counts.cleanups[2]);

	/* one of them is open when the filter goes away */
	handle = open_file("plain.txt", GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS, 0);
	hr = FilterDetach(FILTER, drive, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	command(CMD_COUNTS, &counts, sizeof(counts), NULL);
	CHECK(counts.contexts[1] == counts.cleanups[1], "%lu, %lu", counts.contexts[1], counts.cleanups[1]);
	CHECK(counts.contexts[2] == counts.cleanups[2], "%lu, %lu", counts.contexts[2], counts.cleanups[2]);
	CHECK(WriteFile(handle, "data", 4, &size, NULL) && size == 4);
	CloseHandle(handle);
	write_file("deny.txt", "now it works", 12);

	hr = FilterAttach(FILTER, drive, NULL, 0, NULL);
	CHECK(hr == S_OK, "%lx", hr);
}

static void test_report(void)
{
	static struct report report;
	DWORD size = 0;

	CHECK(command(CMD_REPORT, &report, sizeof(report), &size) == S_OK && size == sizeof(report));
	checks += report.checks;
	failures += report.failures;
	if (report.failures)
		printf("testflt.c:\n%s", report.text);
	CHECK(report.checks > 40);
}

static void test_unload(void)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	char buffer[20];
	DWORD n, code;
	HRESULT hr;

	hr = FilterUnload(FILTER);
	CHECK(hr == S_OK, "%lx", hr);
	/* the scanner notices it */
	CHECK(WaitForMultipleObjects(2, scanner_threads, TRUE, 10000) == WAIT_OBJECT_0);
	CHECK(GetExitCodeThread(scanner_threads[0], &code) && code == HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE), "%lx", code);
	hr = command(CMD_REFUSE, NULL, 0, &n);
	CHECK(hr != S_OK && hr != HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED), "%lx", hr);
	CloseHandle(port);
	CHECK(FilterUnload(FILTER) != S_OK);

	CHECK(read_file("deny.txt", buffer, sizeof(buffer)) == 12);
	CHECK(MoveFileA(file("keep.txt"), file("notarget.txt")));
	CHECK(DeleteFileA(file("notarget.txt")));

	/* once more, and with open files */
	hr = FilterLoad(FILTER);
	CHECK(hr == S_OK, "%lx", hr);
	hr = FilterUnload(FILTER);
	CHECK(hr == S_OK, "%lx", hr);
	delete_service(manager);
	CloseServiceHandle(manager);
	CHECK(FilterLoad(FILTER) != S_OK);
}

static void delete_dir(const char *path)
{
	WIN32_FIND_DATAA data;
	char name[MAX_PATH];
	HANDLE handle;

	sprintf(name, "%s\\*", path);
	handle = FindFirstFileA(name, &data);
	if (handle != INVALID_HANDLE_VALUE) {
		do {
			sprintf(name, "%s\\%s", path, data.cFileName);
			if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
				DeleteFileA(name);
			else if (data.cFileName[0] != '.')
				delete_dir(name);
		} while (FindNextFileA(handle, &data));
		FindClose(handle);
	}
	RemoveDirectoryA(path);
}

static void print_times(const char *what)
{
	char path[MAX_PATH], data[4096] = "";
	double start, times[3];
	HANDLE file;
	DWORD n;
	int i;

	sprintf(path, "%s\\time.txt", dir);
	file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK(WriteFile(file, data, sizeof(data), &n, NULL));
	start = seconds();
	for (i = 0; i < 20000; i++)
		ReadFile(file, data, 0, &n, NULL);
	times[0] = seconds() - start;
	start = seconds();
	for (i = 0; i < 20000; i++) {
		SetFilePointer(file, 0, NULL, FILE_BEGIN);
		ReadFile(file, data, sizeof(data), &n, NULL);
	}
	times[1] = seconds() - start;
	CHECK(n == sizeof(data));
	CloseHandle(file);
	start = seconds();
	for (i = 0; i < 5000; i++) {
		file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		CloseHandle(file);
	}
	times[2] = seconds() - start;
	CHECK(DeleteFileA(path));
	printf("%s: read nothing %.2f us, read 4 KB %.2f us, open and close %.2f us\n", what, times[0] / 20000 * 1e6,
	       times[1] / 20000 * 1e6, times[2] / 5000 * 1e6);
	fflush(stdout);
}

static int run_times(void)
{
	CHECK(CreateDirectoryA(dir, NULL));
	print_times("no filter loaded yet");
	CHECK(FilterLoad(FILTER) == S_OK);
	print_times("with filter");
	CHECK(FilterUnload(FILTER) == S_OK);
	print_times("filter unloaded");
	delete_dir(dir);
	delete_service(OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS));
	return finish("filter");
}

static int run_program(void)
{
	PROCESS_INFORMATION pi;
	STARTUPINFOA si = { sizeof(si) };
	char *cmd = strstr(GetCommandLineA(), " run ");
	DWORD code = 1;

	CHECK(CreateDirectoryA(dir, NULL));
	RUN(test_load);
	if (port && cmd) {
		SetEnvironmentVariableA("TEMP", dir);
		SetEnvironmentVariableA("TMP", dir);
		CHECK(CreateProcessA(NULL, cmd + 5, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi));
		watched = pi.dwProcessId;
		clear_log();
		ResumeThread(pi.hThread);
		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &code);
		get_log();
		CHECK(entry_count != 0);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
		printf("exit code %lu\n", code);
		RUN(test_report);
		CloseHandle(port);
		CHECK(FilterUnload(FILTER) == S_OK);
	}
	delete_dir(dir);
	delete_service(OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS));
	return finish("filter");
}

int main(int argc, char **argv)
{
	HANDLE token;
	TOKEN_PRIVILEGES privilege = { 1 };
	int bits = sizeof(void *) * 8, driver_bits = argc > 1 && atoi(argv[1]) ? atoi(argv[1]) : bits;
	int repeat = argc > 2 ? atoi(argv[2]) : 0;	/* only what many threads do, so many times */

	if (argc > 2 && !strcmp(argv[1], "wait"))
		return wait_for_file(argv[2]);

	/* The copy that a filter doesn't let start, see test_refuse(): it must not run all of this again if it starts. */
	GetModuleFileNameA(NULL, self, sizeof(self));
	if (strstr(self, "noexec.exe"))
		return 1;

	see_everything = driver_bits >= bits;

	/* needed to load filters */
	OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token);
	LookupPrivilegeValueA(NULL, "SeLoadDriverPrivilege", &privilege.Privileges[0].Luid);
	privilege.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
	AdjustTokenPrivileges(token, FALSE, &privilege, 0, NULL, NULL);

	GetWindowsDirectoryA(dir, sizeof(dir));
	drive[0] = dir[0];
	strcpy(dir + 3, "lswflt");
	MultiByteToWideChar(CP_ACP, 0, dir, -1, dir_w, MAX_PATH);

	if (install(driver_bits)) {
		/* also what is left over from a run that crashed */
		delete_dir(dir);
		if (argc > 1 && !strcmp(argv[1], "time"))
			return run_times();
		if (argc > 2 && !strcmp(argv[1], "run"))
			return run_program();
		CHECK(CreateDirectoryA(dir, NULL));
		RUN(test_other_handles);
		RUN(test_load);
		if (port && repeat) {
			while (repeat--) {
				if (see_everything && repeat % 5 == 4)
					RUN(test_cancel);
				RUN(test_threads);
			}
			CHECK(FilterUnload(FILTER) == S_OK);
		} else if (port) {
			RUN(test_messages);
			RUN(test_information);
			RUN(test_kernel_io);
			RUN(test_operations);
			if (getenv("VERBOSE"))
				print_log();
			RUN(test_names);
			RUN(test_refuse);
			RUN(test_redirect);
			RUN(test_swapped_buffers);
			RUN(test_reads);
			RUN(test_rename);
			RUN(test_hidden_files);
			RUN(test_scan);
			if (see_everything) {
				RUN(test_locks);
				RUN(test_cancel);
				RUN(test_waiting_locks);
				RUN(test_notifications);
				RUN(test_notify_threads);
				RUN(test_wait_for_closed_directory);
			}
			RUN(test_threads);
			RUN(test_other_handles);
			if (see_everything)
				RUN(test_slow_close);
			RUN(test_instances);
			RUN(test_generated_io);
			if (see_everything) {
				RUN(test_drain);
				RUN(test_drain_swapped);
			}
			RUN(test_busy_detach);
			RUN(test_detach);
			RUN(test_report);
			RUN(test_unload);
		}
	}
	delete_dir(dir);
	CHECK(GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES);
	return finish("filter");
}
