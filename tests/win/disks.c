// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Disks that a kernel driver provides, testdisk.sys: format them with every
 * file system, and let fsdrive.exe look at what comes out.
 *
 * usage: disks.exe [megabytes] [file system...]
 *        disks.exe [megabytes] [--load <file>] --run <command> [--save <file>]
 *
 * The second one is for file systems of other drivers: %1 in the command is
 * the drive. The disk can start with an image, and be kept after the command.
 */
#include "wintest.h"
#include <stddef.h>
#include <winioctl.h>
#include <winsvc.h>
#include <sddl.h>
#include "packed.h"

typedef BOOLEAN (WINAPI *callback_fn)(ULONG type, ULONG size, void *data);
enum { PERCENT, REPORT, BAD_FS = 3, BAD_MEDIA = 5, WRITE_PROTECTED = 7, CANT_LOCK, FINISHED = 11, BAD_LABEL, TOO_SMALL_CLUSTER = 16,
	TOO_BIG_CLUSTER, TOO_SMALL };

typedef struct {
	ULONG lines;
	char *output;
} text_message;

static void (WINAPI *pFormatEx)(WCHAR *, MEDIA_TYPE, WCHAR *, WCHAR *, BOOLEAN, ULONG, callback_fn);
static BOOL (WINAPI *pSetLabel)(WCHAR *, WCHAR *);
static void (WINAPI *pChkdsk)(WCHAR *, WCHAR *, BOOLEAN, BOOLEAN, BOOLEAN, BOOLEAN, void *, void *, callback_fn);
static BOOLEAN (WINAPI *pQueryAvailableFileSystemFormat)(ULONG, WCHAR *, UCHAR *, UCHAR *, BOOLEAN *);

static const char *only[8];
static int only_count;
static ULONG megabytes = 64;
static char self[MAX_PATH], directory[MAX_PATH];
static WCHAR root[] = L"?:\\", drive[] = L"?:", raw_name[] = L"\\\\.\\?:";
static SC_HANDLE service;

static int start_driver(void)
{
	char path[MAX_PATH + 32];
	SC_HANDLE manager;
	SERVICE_STATUS status;
	HKEY key;

	sprintf(path, "%stestdisk%d.sys", directory, (int)sizeof(void *) * 8);
	CHECK((manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS)) != NULL);
	if (!manager)
		return 0;
	/* left over from a run that crashed */
	if ((service = OpenServiceA(manager, "lswdisk", SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, "lswdisk", "lswdisk", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	if (!service)
		return 0;
	if (!RegOpenKeyA(HKEY_LOCAL_MACHINE, "System\\CurrentControlSet\\Services\\lswdisk", &key)) {
		RegSetValueExA(key, "Megabytes", 0, REG_DWORD, (BYTE *)&megabytes, sizeof(megabytes));
		RegCloseKey(key);
	}
	if (!StartServiceA(service, 0, NULL)) {
		CHECK(0, "%s", path);
		return 0;
	}
	return 1;
}

static int choose_letter(void)
{
	DWORD used = GetLogicalDrives();
	int i;

	for (i = 'R'; i > 'C' && (used & (1 << (i - 'A'))); i--)
		;
	if (i == 'C')
		return 0;
	root[0] = drive[0] = raw_name[4] = i;
	return DefineDosDeviceW(DDD_RAW_TARGET_PATH, drive, L"\\Device\\LswDisk");
}

static HANDLE open_raw(DWORD access)
{
	return CreateFileW(raw_name, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static BOOL control(HANDLE file, DWORD code, void *in, DWORD in_size, void *out, DWORD size)
{
	DWORD done;

	return DeviceIoControl(file, code, in, in_size, out, size, &done, NULL);
}

static const char *answer;	/* what run() types, or NULL */

static int run(char *command, char *output, DWORD size)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	HANDLE read, write;
	DWORD done, pos = 0, code = ~0u;
	char ignored[256];

	CreatePipe(&read, &write, &sa, 0);
	SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	if (answer) {
		HANDLE input;

		CreatePipe(&si.hStdInput, &input, &sa, 0);
		SetHandleInformation(input, HANDLE_FLAG_INHERIT, 0);
		CHECK(WriteFile(input, answer, strlen(answer), &done, NULL));
		CloseHandle(input);
	}
	si.hStdOutput = si.hStdError = write;
	if (!CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		CHECK(0, "%s", command);
		CloseHandle(read);
		CloseHandle(write);
		return -1;
	}
	CloseHandle(write);
	if (answer)
		CloseHandle(si.hStdInput);
	while (pos < size - 1 && ReadFile(read, output + pos, size - 1 - pos, &done, NULL) && done)
		pos += done;
	output[pos] = 0;
	while (ReadFile(read, ignored, sizeof(ignored), &done, NULL) && done)
		;
	CloseHandle(read);
	WaitForSingleObject(pi.hProcess, INFINITE);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	return code;
}

static int format(const char *args, char *output, DWORD size)
{
	char command[256], system[MAX_PATH];

	GetSystemDirectoryA(system, sizeof(system));
	sprintf(command, "%s\\format.com %lc: %s", system, drive[0], args);
	return run(command, output, size);
}

static ULONG packets, last_percent, finished, success;
static ULONG report[2];

static BOOLEAN WINAPI callback(ULONG type, ULONG size, void *data)
{
	packets |= 1u << type;
	if (type == PERCENT) {
		ULONG percent = *(ULONG *)data;

		CHECK(percent <= 100 && (last_percent == ~0u || percent >= last_percent), "%lu after %lu", percent, last_percent);
		last_percent = percent;
	}
	if (type == REPORT)
		memcpy(report, data, sizeof(report));
	if (type == FINISHED) {
		finished++;
		success = *(BOOLEAN *)data;
	}
	return TRUE;
}

static ULONG format_packets(const WCHAR *fs, const WCHAR *label, BOOLEAN quick, ULONG cluster)
{
	packets = finished = 0;
	last_percent = ~0u;
	success = 2;
	memset(report, 0, sizeof(report));
	pFormatEx(root, FixedMedia, (WCHAR *)fs, (WCHAR *)label, quick, cluster, callback);
	CHECK(finished == 1, "%lu", finished);
	return packets & ~(1u << FINISHED | 1u << PERCENT | 1u << REPORT);
}

static void test_raw(void)
{
	static UCHAR data[4096], copy[4096];
	WCHAR name[64];
	GET_LENGTH_INFORMATION length;
	DISK_GEOMETRY geometry;
	DWORD done, i;
	HANDLE file;
	BOOL ret;

	CHECK(GetDriveTypeW(root) == DRIVE_FIXED, "%u", GetDriveTypeW(root));
	SetLastError(0);
	ret = GetVolumeInformationW(root, NULL, 0, NULL, NULL, NULL, name, 64);
	CHECK(!ret && GetLastError() == ERROR_UNRECOGNIZED_VOLUME);

	file = open_raw(GENERIC_READ | GENERIC_WRITE);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(control(file, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length, sizeof(length)));
	CHECK(length.Length.QuadPart == (LONGLONG)megabytes << 20, "%lld", length.Length.QuadPart);
	CHECK(control(file, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &geometry, sizeof(geometry)));
	CHECK(geometry.BytesPerSector == 512, "%lu", geometry.BytesPerSector);
	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 7;
	CHECK(WriteFile(file, data, sizeof(data), &done, NULL) && done == sizeof(data), "%lu", done);
	CHECK(SetFilePointer(file, 512, NULL, FILE_BEGIN) == 512);
	CHECK(ReadFile(file, copy, 512, &done, NULL) && done == 512, "%lu", done);
	CHECK(!memcmp(copy, data + 512, 512));
	/* only whole sectors */
	CHECK(!ReadFile(file, copy, 100, &done, NULL) && GetLastError() == ERROR_INVALID_PARAMETER);
	/* the end */
	CHECK(SetFilePointerEx(file, length.Length, NULL, FILE_BEGIN));
	ret = ReadFile(file, copy, 512, &done, NULL);
	CHECK((!ret || !done), "%d %lu", ret, done);
	memset(data, 0, sizeof(data));
	SetFilePointer(file, 0, NULL, FILE_BEGIN);
	CHECK(WriteFile(file, data, sizeof(data), &done, NULL));
	CloseHandle(file);
}

static void test_refusals(void)
{
	static const WCHAR *names[] = { L"FAT", L"FAT32", L"EXFAT", L"NTFS" };
	unsigned int i, j, found = 0;
	WCHAR name[64], label[32];
	UCHAR major, minor;
	BOOLEAN latest;
	ULONG ret;

	for (i = 0; pQueryAvailableFileSystemFormat(i, name, &major, &minor, &latest); i++) {
		for (j = 0; j < 4; j++)
			if (!wcsicmp(name, names[j]))
				found |= 1u << j;
	}
	CHECK(found == 15, "%#x", found);

	ret = format_packets(L"nosuchfs", L"", TRUE, 0);
	CHECK(ret == 1u << BAD_FS && !success, "%#lx %lu", ret, success);
	ret = format_packets(L"FAT32", L"", TRUE, 65536);
	CHECK(ret == 1u << TOO_BIG_CLUSTER && !success, "%#lx %lu", ret, success);
	ret = format_packets(L"FAT32", L"much too long", TRUE, 0);
	CHECK(ret == 1u << BAD_LABEL && !success, "%#lx %lu", ret, success);
	/* nothing has changed */
	CHECK(!GetVolumeInformationW(root, label, 32, NULL, NULL, NULL, name, 64) && GetLastError() == ERROR_UNRECOGNIZED_VOLUME);
}

static void test_format(const char *fs, const char *args, const char *cluster)
{
	char output[4096], command[MAX_PATH + 64], *line;
	WCHAR name[64], label[32];
	ULARGE_INTEGER total, available;
	DWORD serial, serial2, component, flags;
	LONG before = failures;
	int ret, low = 0, high = 0, percent = 0;

	sprintf(command, "/fs:%s /v:My%s %s %s /y", fs, fs, args, cluster);
	ret = format(command, output, sizeof(output));
	CHECK(!ret, "%s: %d\n%s", fs, ret, output);
	CHECK(strstr(output, "Format complete.") != NULL, "%s", output);
	line = strstr(output, "percent");
	CHECK(line != NULL, "%s", output);
	while (line) {
		percent++;
		line = strstr(line + 1, "percent");
	}
	CHECK(strstr(args, "/q") ? percent == 1 : percent > 20, "%s %d", args, percent);
	if (ret)
		goto done;

	serial = 0;
	CHECK(GetVolumeInformationW(root, label, 32, &serial, &component, &flags, name, 64));
	sprintf(command, "%ls", name);
	CHECK(!stricmp(command, fs), "%s, not %s", command, fs);
	sprintf(command, "%ls", label + 2);
	CHECK(!stricmp(command, fs), "label %ls", label);
	CHECK(component == 255, "%lu", component);
	line = strstr(output, "Serial Number is ");
	CHECK(line && sscanf(line, "Serial Number is %x-%x", &high, &low) == 2 && MAKELONG(low, high) == (LONG)serial,
	      "%lx: %x-%x", serial, high, low);
	CHECK(GetDiskFreeSpaceExW(root, &available, &total, NULL));
	CHECK(total.QuadPart <= (ULONGLONG)megabytes << 20 && total.QuadPart > (ULONGLONG)(megabytes - megabytes / 16 - 1) << 20,
	      "%llu", total.QuadPart);
	CHECK(available.QuadPart <= total.QuadPart && available.QuadPart > total.QuadPart - (stricmp(fs, "ntfs") ? 1000000 : 5000000),
	      "%llu", available.QuadPart);

	sprintf(command, "\"%sfsdrive%d.exe\" %lc:\\", directory, (int)sizeof(void *) * 8, drive[0]);
	ret = run(command, output, sizeof(output));
	CHECK(!ret, "%s: %d\n%s", fs, ret, output);
	if ((line = strstr(output, " checks")) && !ret) {
		while (line > output && line[-1] >= '0' && line[-1] <= '9')
			line--;
		checks += atoi(line);
	}

	/* a different one each time */
	sprintf(command, "/fs:%s /v: /q %s /y", fs, cluster);
	CHECK(!format(command, output, sizeof(output)), "%s", output);
	CHECK(GetVolumeInformationW(root, label, 32, &serial2, NULL, NULL, NULL, 0));
	CHECK(serial2 != serial, "%lx", serial);
	CHECK(!label[0], "%ls", label);
	wcscpy(name, L"other");
	CHECK(pSetLabel(root, name));
	CHECK(GetVolumeInformationW(root, label, 32, NULL, NULL, NULL, NULL, 0) && !wcsicmp(label, L"other"), "%ls", label);
done:
	printf("%-4s format %s %s %s\n", before == failures ? "ok" : "FAIL", fs, args, cluster);
	fflush(stdout);
}

/* the files are really gone, or really not */
static void test_contents(void)
{
	static char pattern[65536], data[65536];
	ULONG i, j, found[2] = { 0 }, ret;
	WCHAR name[] = L"?:\\file.bin";
	DWORD done;
	HANDLE file;

	name[0] = drive[0];
	for (i = 0; i < sizeof(pattern); i++)
		pattern[i] = "LSW test disk\n"[i % 14];
	for (i = 0; i < 2; i++) {
		ret = format_packets(L"FAT", L"", TRUE, 0);
		CHECK(!ret && success == 1, "%#lx %lu", ret, success);
		CHECK(last_percent == 100, "%lu", last_percent);
		CHECK((packets & (1u << REPORT)) && report[0] / 1024 == megabytes && report[1] && report[1] < report[0], "%lu %lu",
		      report[0], report[1]);
		file = CreateFileW(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
		CHECK(file != INVALID_HANDLE_VALUE);
		for (j = 0; j < 100; j++)
			WriteFile(file, pattern, sizeof(pattern), &done, NULL);
		CloseHandle(file);
		CHECK(!format_packets(L"exFAT", L"", !i, 0) && success == 1, "%lu", success);
		file = open_raw(GENERIC_READ);
		CHECK(control(file, FSCTL_ALLOW_EXTENDED_DASD_IO, NULL, 0, NULL, 0));
		while (ReadFile(file, data, sizeof(data), &done, NULL) && done)
			for (j = 0; j < done; j += 512) {
				char *start = memchr(data + j, 'L', 14);

				if (start && !memcmp(start, "LSW test disk", 13))
					found[i]++;
			}
		CloseHandle(file);
	}
	CHECK(found[0] > 1000, "%lu", found[0]);
	CHECK(!found[1], "%lu", found[1]);
}

/* somebody uses the disk */
static void test_busy(void)
{
	WCHAR name[] = L"?:\\open.txt";
	char output[4096], data[16];
	HANDLE file, raw;
	DWORD done;
	ULONG ret;

	name[0] = drive[0];
	CHECK(!format_packets(L"FAT32", L"", TRUE, 0) || !format_packets(L"FAT", L"", TRUE, 0));
	file = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(WriteFile(file, "hello", 5, &done, NULL) && done == 5);
	FlushFileBuffers(file);
	ret = format_packets(L"FAT", L"", TRUE, 0);
	CHECK(ret == 1u << CANT_LOCK && !success, "%#lx %lu", ret, success);
	CHECK(SetFilePointer(file, 0, NULL, FILE_BEGIN) == 0);
	CHECK(ReadFile(file, data, sizeof(data), &done, NULL) && done == 5 && !memcmp(data, "hello", 5), "%lu", done);

	ret = format("/fs:fat /q /y", output, sizeof(output));
	CHECK(ret == 4, "%lu %s", ret, output);
	ret = format("/fs:fat /q /y /x", output, sizeof(output));
	CHECK(!ret, "%lu %s", ret, output);
	SetFilePointer(file, 0, NULL, FILE_BEGIN);
	CHECK(!ReadFile(file, data, sizeof(data), &done, NULL), "%lu", done);
	CloseHandle(file);
	CHECK(GetFileAttributesW(name) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND);

	/* the program that has locked it can still use it, others can't */
	raw = open_raw(GENERIC_READ | GENERIC_WRITE);
	CHECK(control(raw, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0));
	file = CreateFileW(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(ReadFile(raw, output, 512, &done, NULL) && (UCHAR)output[510] == 0x55);
	CHECK(control(raw, FSCTL_UNLOCK_VOLUME, NULL, 0, NULL, 0));
	CHECK(!control(raw, FSCTL_UNLOCK_VOLUME, NULL, 0, NULL, 0) && GetLastError() == ERROR_NOT_LOCKED);
	CloseHandle(raw);
	file = CreateFileW(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	CloseHandle(file);

	ret = format("/nosuchoption", output, sizeof(output));
	CHECK(ret == 1, "%lu %s", ret, output);
	ret = format("/fs:nosuchfs /q /y", output, sizeof(output));
	CHECK(ret == 4, "%lu %s", ret, output);
}

#define IOCTL_SET_READ_ONLY CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* everything is on the disk, not only in memory, and a disk may be write protected */
static void test_mount(void)
{
	WCHAR name[] = L"?:\\dir\\kept.txt", dir[] = L"?:\\dir";
	char data[16] = { 0 };
	ULONG read_only, ret;
	DWORD done, flags = 0;
	HANDLE file, raw;

	name[0] = dir[0] = drive[0];
	CHECK(CreateDirectoryW(dir, NULL));
	file = CreateFileW(name, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
	CHECK(WriteFile(file, "kept", 4, &done, NULL));
	CloseHandle(file);
	raw = open_raw(GENERIC_READ | GENERIC_WRITE);
	read_only = 1;
	CHECK(control(raw, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0));
	CHECK(control(raw, IOCTL_SET_READ_ONLY, &read_only, sizeof(read_only), NULL, 0));
	CHECK(control(raw, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0));
	CHECK(control(raw, FSCTL_UNLOCK_VOLUME, NULL, 0, NULL, 0));
	CloseHandle(raw);

	file = CreateFileW(name, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(ReadFile(file, data, sizeof(data), &done, NULL) && done == 4 && !strcmp(data, "kept"), "%lu %s", done, data);
	CloseHandle(file);
	CHECK(GetVolumeInformationW(root, NULL, 0, NULL, NULL, &flags, NULL, 0) && (flags & FILE_READ_ONLY_VOLUME), "%#lx", flags);
	file = CreateFileW(name, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_WRITE_PROTECT);
	CHECK(!DeleteFileW(name) && GetLastError() == ERROR_WRITE_PROTECT);
	CHECK(!RemoveDirectoryW(dir));
	ret = format_packets(L"FAT", L"", TRUE, 0);
	CHECK(ret == 1u << WRITE_PROTECTED && !success, "%#lx %lu", ret, success);

	raw = open_raw(GENERIC_READ);
	read_only = 0;
	CHECK(control(raw, IOCTL_SET_READ_ONLY, &read_only, sizeof(read_only), NULL, 0));
	CHECK(control(raw, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0));
	CloseHandle(raw);
	CHECK(DeleteFileW(name));
}

static void remount(void)
{
	HANDLE raw = open_raw(GENERIC_READ | GENERIC_WRITE);

	CHECK(control(raw, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0));
	CHECK(control(raw, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0));
	CloseHandle(raw);
}

#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
#define IOCTL_SET_ERRORS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
enum { NO_ERRORS, READ_ERRORS, WRITE_ERRORS, ALL_ERRORS };
static ULONG write_delay, overlaps;

/* some of the requests that the disk gets from now on fail; returns how many have failed before */
static ULONG set_errors(HANDLE disk, int what, LONG after, LONG count)
{
	struct { ULONG reads, writes; LONG after, count; ULONG delay; } errors =
		{ what & READ_ERRORS, what & WRITE_ERRORS, after, count, write_delay };
	struct { ULONG failed, overlaps; } results = { ~0u };

	CHECK(control(disk, IOCTL_SET_ERRORS, &errors, sizeof(errors), &results, sizeof(results)));
	overlaps += results.overlaps;
	return results.failed;
}

static ULONG is_dirty(void)
{
	HANDLE raw = open_raw(GENERIC_READ);
	ULONG flags = ~0u;

	CHECK(control(raw, FSCTL_IS_VOLUME_DIRTY, NULL, 0, &flags, sizeof(flags)), "%lu", GetLastError());
	CloseHandle(raw);
	return flags;
}

/* what isn't on the disk yet is lost */
static void dismount(void)
{
	HANDLE raw = open_raw(GENERIC_READ | GENERIC_WRITE);

	CHECK(control(raw, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0));
	CloseHandle(raw);
}

static const WCHAR *error_name(const char *name)
{
	static WCHAR buffers[4][MAX_PATH];
	static int next;
	WCHAR *buffer = buffers[next++ % 4];

	swprintf(buffer, MAX_PATH, L"%ls\\%hs", drive, name);
	return buffer;
}

static void error_data(char *data, DWORD size, int seed)
{
	DWORD i;

	for (i = 0; i < size; i++)
		data[i] = i * 7 + i / 256 + seed;
}

static BOOL write_file(const char *name, int seed, DWORD size, DWORD flags)
{
	HANDLE file = CreateFileW(error_name(name), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, flags, NULL);
	static char data[0x20000];
	DWORD done, error;
	BOOL ret;

	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	error_data(data, size, seed);
	ret = WriteFile(file, data, size, &done, NULL);
	error = GetLastError();
	CHECK(!ret || done == size, "%lu", done);
	CloseHandle(file);
	SetLastError(error);
	return ret;
}

/* 0 if there is no such file, -1 if it has other contents */
static int check_file(const char *name, int seed, DWORD size)
{
	HANDLE file = CreateFileW(error_name(name), GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
	static char data[0x20000], expected[0x20000];
	DWORD done;
	int ret;

	if (file == INVALID_HANDLE_VALUE)
		return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : -1;
	error_data(expected, size, seed);
	ret = ReadFile(file, data, sizeof(data), &done, NULL) && done == size && !memcmp(data, expected, size) ? 1 : -1;
	CloseHandle(file);
	return ret;
}

/* a disk that doesn't work, for a while or for good */
static void test_errors(void)
{
	static char data[0x10000];
	HANDLE disk = open_raw(0), file, raw;
	ULONG i, count, bad = 0, wrong = 0;
	DWORD done, error;
	char name[64];
	BOOL ret;

	CHECK(!set_errors(disk, NO_ERRORS, 0, 0));
	CHECK(!is_dirty());

	/* the program gets to know that its data isn't on the disk, and it isn't lost */
	file = CreateFileW(error_name("write.bin"), GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	error_data(data, sizeof(data), 1);
	CHECK(WriteFile(file, data, 1000, &done, NULL) && done == 1000);
	CHECK(FlushFileBuffers(file));
	set_errors(disk, WRITE_ERRORS, 0, 0x7fffffff);
	ret = WriteFile(file, data + 1000, 20000, &done, NULL);
	CHECK(ret || GetLastError() == ERROR_IO_DEVICE, "%lu", GetLastError());
	CHECK(!FlushFileBuffers(file) && GetLastError() == ERROR_IO_DEVICE, "%lu", GetLastError());
	CHECK(!FlushFileBuffers(file) && GetLastError() == ERROR_IO_DEVICE, "%lu", GetLastError());
	SetLastError(0);
	raw = CreateFileW(error_name("new.bin"), GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
	CHECK(raw == INVALID_HANDLE_VALUE && GetLastError() == ERROR_IO_DEVICE, "%lu", GetLastError());
	SetFilePointer(file, 0, NULL, FILE_BEGIN);
	CHECK(ReadFile(file, data, 1000, &done, NULL) && done == 1000);
	CHECK(set_errors(disk, NO_ERRORS, 0, 0) > 0);
	if (!ret) {
		SetFilePointer(file, 1000, NULL, FILE_BEGIN);
		CHECK(WriteFile(file, data + 1000, 20000, &done, NULL) && done == 20000);
	}
	CHECK(FlushFileBuffers(file));
	CloseHandle(file);
	CHECK(write_file("new.bin", 2, 5000, 0));
	remount();
	CHECK(!is_dirty());
	CHECK(check_file("write.bin", 1, 21000) == 1);
	CHECK(check_file("new.bin", 2, 5000) == 1);

	/* programs that want everything to be written at once */
	CHECK(write_file("through.bin", 3, 3000, FILE_FLAG_WRITE_THROUGH));
	set_errors(disk, WRITE_ERRORS, 0, 0x7fffffff);
	CHECK(!write_file("through2.bin", 3, 3000, FILE_FLAG_WRITE_THROUGH) && GetLastError() == ERROR_IO_DEVICE, "%lu", GetLastError());
	raw = open_raw(GENERIC_READ | GENERIC_WRITE);
	CHECK(!control(raw, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0), "%lu", GetLastError());
	CHECK(!FlushFileBuffers(raw));
	set_errors(disk, NO_ERRORS, 0, 0);
	CHECK(FlushFileBuffers(raw));
	CHECK(control(raw, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0), "%lu", GetLastError());
	CHECK(control(raw, FSCTL_UNLOCK_VOLUME, NULL, 0, NULL, 0));
	CloseHandle(raw);
	CHECK(check_file("through.bin", 3, 3000) == 1);

	/* reading */
	CHECK(write_file("read.bin", 4, 0x20000, 0));
	remount();
	file = CreateFileW(error_name("read.bin"), GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	set_errors(disk, READ_ERRORS, 0, 0x7fffffff);
	SetFilePointer(file, 0x10000, NULL, FILE_BEGIN);
	CHECK(!ReadFile(file, data, sizeof(data), &done, NULL) && GetLastError() == ERROR_IO_DEVICE, "%lu %lu", GetLastError(), done);
	set_errors(disk, NO_ERRORS, 0, 0);
	CHECK(SetFilePointer(file, 0, NULL, FILE_CURRENT) == 0x10000);
	CHECK(ReadFile(file, data, sizeof(data), &done, NULL) && done == sizeof(data), "%lu %lu", GetLastError(), done);
	CloseHandle(file);

	/* errors somewhere while a lot is changed */
	for (i = 0; i < 60; i++) {
		BOOL made, wrote, renamed, deleted;

		remount();
		GetFileAttributesW(error_name("write.bin"));
		set_errors(disk, 1 + i % 3, i / 3, 1 + i % 4 * i % 4);
		sprintf(name, "dir%lu", i);
		made = CreateDirectoryW(error_name(name), NULL);
		sprintf(name, "file %lu with a long name", i);
		wrote = write_file(name, i, 9000 + i * 1000, i % 5 ? 0 : FILE_FLAG_WRITE_THROUGH);
		error = GetLastError();
		CHECK(wrote || error == ERROR_IO_DEVICE, "%lu: %lu", i, error);
		renamed = i && MoveFileW(error_name("moved 0"), error_name("moved 1"));
		if (i && !renamed)
			CHECK(GetLastError() == ERROR_IO_DEVICE, "%lu: %lu", i, GetLastError());
		CHECK(CopyFileW(error_name("through.bin"), error_name("copy"), FALSE) || GetLastError() == ERROR_IO_DEVICE,
		      "%lu: %lu", i, GetLastError());
		deleted = DeleteFileW(error_name("copy"));
		bad += set_errors(disk, NO_ERRORS, 0, 0);

		raw = open_raw(GENERIC_READ | GENERIC_WRITE);
		CHECK(FlushFileBuffers(raw), "%lu: %lu", i, GetLastError());
		CloseHandle(raw);
		remount();
		CHECK(!is_dirty(), "%lu", i);
		sprintf(name, "dir%lu", i);
		wrong += made != (GetFileAttributesW(error_name(name)) != INVALID_FILE_ATTRIBUTES);
		sprintf(name, "file %lu with a long name", i);
		if (wrote)
			wrong += check_file(name, i, 9000 + i * 1000) != 1;
		if (i)
			wrong += check_file(renamed ? "moved 1" : "moved 0", 77, 7000) != 1 || check_file(renamed ? "moved 0" : "moved 1", 77, 7000);
		if (deleted)
			wrong += check_file("copy", 0, 0) != 0;
		DeleteFileW(error_name("moved 1"));
		CHECK(write_file("moved 0", 77, 7000, 0), "%lu: %lu", i, GetLastError());
	}
	CHECK(bad > 40, "%lu", bad);
	CHECK(!wrong, "%lu", wrong);

	/* a disk that disappears while it is changed leaves a volume that has to be checked... */
	remount();
	CHECK(write_file("last.bin", 9, 3000, FILE_FLAG_WRITE_THROUGH));
	set_errors(disk, WRITE_ERRORS, 0, 0x7fffffff);
	dismount();
	count = set_errors(disk, NO_ERRORS, 0, 0);
	CHECK(count > 0);
	CHECK(is_dirty() == VOLUME_IS_DIRTY);
	CHECK(check_file("last.bin", 9, 3000) == 1);
	CHECK(write_file("last2.bin", 9, 3000, 0));
	remount();
	CHECK(is_dirty() == VOLUME_IS_DIRTY);
	CHECK(check_file("last2.bin", 9, 3000) == 1);
	CloseHandle(disk);
}

/* ... but not if nothing has happened for a while */
static void test_idle(void)
{
	HANDLE disk = open_raw(0);

	CHECK(!is_dirty());
	CHECK(write_file("idle.bin", 9, 3000, 0));
	Sleep(4000);
	set_errors(disk, WRITE_ERRORS, 0, 0x7fffffff);
	dismount();
	CHECK(!set_errors(disk, NO_ERRORS, 0, 0));
	CHECK(!is_dirty());
	CHECK(check_file("idle.bin", 9, 3000) == 1);
	CloseHandle(disk);
}

/* A program doesn't wait until its files are closed.  What the same thread does then has to wait, as
 * the locks of a file system know their owners by the thread. */
static void test_slow_disk(void)
{
	HANDLE disk = open_raw(0), files[8], others[8];
	char name[32];
	int i;

	overlaps = 0;
	for (i = 0; i < 8; i++) {
		sprintf(name, "slow%d", i);
		files[i] = CreateFileW(error_name(name), GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_FLAG_WRITE_THROUGH, NULL);
		CHECK(files[i] != INVALID_HANDLE_VALUE);
		sprintf(name, "other%d", i);
		others[i] = CreateFileW(error_name(name), GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
		CHECK(others[i] != INVALID_HANDLE_VALUE);
	}
	write_delay = 10;
	set_errors(disk, NO_ERRORS, 0, 0);
	for (i = 0; i < 8; i++) {
		static char data[3000];
		DWORD done;

		error_data(data, sizeof(data), i);
		CHECK(WriteFile(others[i], data, sizeof(data), &done, NULL) && done == sizeof(data));
		CloseHandle(others[i]);
		CHECK(WriteFile(files[i], data, sizeof(data), &done, NULL) && done == sizeof(data));
	}
	write_delay = 0;
	set_errors(disk, NO_ERRORS, 0, 0);
	CHECK(!overlaps, "%lu", overlaps);
	for (i = 0; i < 8; i++)
		CloseHandle(files[i]);
	remount();
	for (i = 0; i < 8; i++) {
		sprintf(name, "slow%d", i);
		CHECK(check_file(name, i, 3000) == 1, "%d", i);
		sprintf(name, "other%d", i);
		CHECK(check_file(name, i, 3000) == 1, "%d", i);
	}
	CloseHandle(disk);
}

static ULONGLONG le(const UCHAR *ptr, int size)
{
	ULONGLONG value = 0;

	while (size--)
		value = value << 8 | ptr[size];
	return value;
}

static BOOL raw_io(HANDLE raw, ULONGLONG pos, void *data, DWORD size, BOOL write)
{
	LARGE_INTEGER offset = { .QuadPart = pos };
	DWORD done;

	return SetFilePointerEx(raw, offset, NULL, FILE_BEGIN) &&
	       (write ? WriteFile(raw, data, size, &done, NULL) : ReadFile(raw, data, size, &done, NULL)) && done == size;
}

/* to see whether anything was changed */
static ULONGLONG disk_sum(void)
{
	HANDLE raw = open_raw(GENERIC_READ | GENERIC_WRITE);
	static ULONGLONG data[0x20000 / 8];
	ULONGLONG sum = 0, pos;
	int i;

	CHECK(control(raw, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0));
	for (pos = 0; pos < (ULONGLONG)megabytes << 20; pos += sizeof(data)) {
		if (!raw_io(raw, pos, data, sizeof(data), FALSE)) {
			CHECK(0, "%#llx", pos);
			break;
		}
		for (i = 0; i < ARRAYSIZE(data); i++)
			sum = (sum << 7 | sum >> 57) + data[i];
	}
	CloseHandle(raw);
	return sum;
}

/* the first cluster of the unnamed stream of one of the first files of NTFS, whose record this reads */
static ULONGLONG ntfs_data(HANDLE raw, const UCHAR *boot, ULONG number, UCHAR record[1024], ULONGLONG *pos)
{
	ULONG cluster = le(boot + 11, 2) * boot[13], offset;

	*pos = le(boot + 0x30, 8) * cluster + number * 1024;
	CHECK(raw_io(raw, *pos, record, 1024, FALSE) && !memcmp(record, "FILE", 4));
	for (offset = le(record + 20, 2); offset < 1000 && le(record + offset, 4) != 0x80; offset += le(record + offset + 4, 4))
		;
	if (offset >= 1000 || !record[offset + 8])
		return 0;
	offset += le(record + offset + 32, 2);
	return le(record + offset + 1 + (record[offset] & 15), record[offset] >> 4) * cluster;
}

/* Damage that can be repaired: something is used that belongs to nothing, what is there twice is different, and
 * the volume is marked. Returns the size of the clusters. */
static ULONG damage(void)
{
	static UCHAR boot[512], data[0x10000], record[1024];
	HANDLE raw = open_raw(GENERIC_READ | GENERIC_WRITE);
	ULONG cluster, count, size, i, last, bits;
	ULONGLONG table, heap, pos;

	CHECK(control(raw, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0));
	CHECK(raw_io(raw, 0, boot, sizeof(boot), FALSE));
	if (!memcmp(boot + 3, "NTFS", 4)) {
		cluster = 512 * boot[13];
		count = le(boot + 0x28, 8) / boot[13];
		heap = ntfs_data(raw, boot, 6, record, &pos);
		CHECK(heap != 0);
		/* used, but by nothing */
		pos = heap + (count - 9) / 8 / 512 * 512;
		CHECK(raw_io(raw, pos, data, 512, FALSE));
		data[(count - 9) / 8 % 512] |= 1 << (count - 9) % 8;
		CHECK(raw_io(raw, pos, data, 512, TRUE));
		/* the first records again */
		pos = le(boot + 0x38, 8) * cluster + 1024;
		CHECK(raw_io(raw, pos, data, 1024, FALSE) && !memcmp(data, "FILE", 4));
		data[200] ^= 0xff;
		CHECK(raw_io(raw, pos, data, 1024, TRUE));
		/* the boot sector again */
		pos = le(boot + 0x28, 8) * 512;
		CHECK(raw_io(raw, pos, data, 512, FALSE) && !memcmp(data, boot, 512));
		data[0x100] ^= 1;
		CHECK(raw_io(raw, pos, data, 512, TRUE));
		/* the mark */
		ntfs_data(raw, boot, 3, record, &pos);
		for (i = le(record + 20, 2); i < 1000 && le(record + i, 4) != 0x70; i += le(record + i + 4, 4))
			;
		CHECK(i < 1000);
		record[i + le(record + i + 20, 2) + 10] |= 1;
		CHECK(raw_io(raw, pos, record, 1024, TRUE));
	} else if (!memcmp(boot + 3, "EXFAT", 5)) {
		cluster = 512 << boot[109];
		count = le(boot + 92, 4);
		heap = le(boot + 88, 4) * 512;
		CHECK(raw_io(raw, heap + (le(boot + 96, 4) - 2) * cluster, data, 4096, FALSE));
		for (i = 0; i < 4096 && data[i] != 0x81; i += 32)
			;
		CHECK(i < 4096);
		pos = heap + (le(data + i + 20, 4) - 2) * cluster + (count - 1) / 8 / 512 * 512;
		CHECK(raw_io(raw, pos, data, 512, FALSE));
		CHECK(!(data[(count - 1) / 8 % 512] >> (count - 1) % 8 & 1));
		data[(count - 1) / 8 % 512] |= 1 << (count - 1) % 8;
		CHECK(raw_io(raw, pos, data, 512, TRUE));
		error_data((char *)data, cluster, 77);
		CHECK(raw_io(raw, heap + (ULONGLONG)(count - 1) * cluster, data, cluster, TRUE));
		CHECK(raw_io(raw, 12 * 512, data, 512, FALSE) && !memcmp(data, boot, 100));
		data[72] ^= 1;
		CHECK(raw_io(raw, 12 * 512, data, 512, TRUE));
		boot[106] |= 2;
		CHECK(raw_io(raw, 0, boot, 512, TRUE));
	} else {
		cluster = 512 * boot[13];
		table = le(boot + 14, 2) * 512;
		size = (le(boot + 22, 2) ? le(boot + 22, 2) : le(boot + 36, 4)) * 512;
		bits = le(boot + 22, 2) ? 16 : 32;
		heap = table + 2 * size + (le(boot + 17, 2) * 32 + 511) / 512 * 512;
		count = ((le(boot + 19, 2) ? le(boot + 19, 2) : le(boot + 32, 4)) - heap / 512) / boot[13];
		/* the end of a chain that has no beginning */
		last = count + 1;
		pos = last * (bits / 8) / 512 * 512;
		CHECK(raw_io(raw, table + pos, data, 512, FALSE) && !le(data + last * (bits / 8) % 512, bits / 8));
		memset(data + last * (bits / 8) % 512, 0xff, bits / 8);
		if (bits == 32)
			data[last * 4 % 512 + 3] = 0x0f;
		CHECK(raw_io(raw, table + pos, data, 512, TRUE));
		/* only the first table is right */
		data[last * (bits / 8) % 512] ^= 0x55;
		CHECK(raw_io(raw, table + size + pos, data, 512, TRUE));
		error_data((char *)data, cluster, 77);
		CHECK(raw_io(raw, heap + (ULONGLONG)(count - 1) * cluster, data, cluster, TRUE));
		boot[bits == 32 ? 65 : 37] |= 1;
		CHECK(raw_io(raw, 0, boot, 512, TRUE));
	}
	CHECK(control(raw, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0));
	CloseHandle(raw);
	return cluster;
}

static int tool(const char *name, const char *args, char *output, DWORD size)
{
	char command[512], system[MAX_PATH];

	GetSystemDirectoryA(system, sizeof(system));
	sprintf(command, "%s\\%s.exe %s", system, name, args);
	return run(command, output, size);
}

/* chkdsk with the drive of the test */
static int chkdsk(const char *args, char *output, DWORD size)
{
	char line[256];

	sprintf(line, "%lc: %s", drive[0], args);
	return tool("chkdsk", line, output, size);
}

static ULONG texts;

static BOOLEAN WINAPI check_callback(ULONG type, ULONG size, void *data)
{
	if (type == 14) {
		text_message *message = data;

		CHECK(size == sizeof(*message) && message->output[0], "%lu", size);
		texts++;
	}
	return callback(type, size, data);
}

static ULONG check_packets(WCHAR *volume, BOOLEAN fix, BOOLEAN only_dirty)
{
	WCHAR fs[] = L"FAT";	/* this may be wrong */

	packets = finished = texts = 0;
	last_percent = ~0u;
	success = 2;
	pChkdsk(volume, fs, fix, FALSE, only_dirty, FALSE, NULL, NULL, check_callback);
	CHECK(finished == 1, "%lu", finished);
	return packets & ~(1u << FINISHED | 1u << PERCENT | 1u << 14);
}

static BOOL check_files(void)
{
	char name[32];
	int i;

	for (i = 0; i < 40; i++) {
		sprintf(name, "checked\\file %d.bin", i);
		if (check_file(name, i, i * 1500) != 1) {
			printf("%s is wrong\n", name);
			return FALSE;
		}
	}
	return TRUE;
}

static void test_check(void)
{
	static char output[65536];
	ULONGLONG sum;
	HANDLE file, disk;
	ULONG ret, cluster;
	char name[40];
	WCHAR fs[16];
	int i;

	CHECK(GetVolumeInformationW(root, NULL, 0, NULL, NULL, NULL, fs, ARRAYSIZE(fs)));
	CHECK(CreateDirectoryW(error_name("checked"), NULL));
	for (i = 0; i < 40; i++) {
		sprintf(name, "checked\\file %d.bin", i);
		CHECK(write_file(name, i, i * 1500, 0));
	}

	/* nothing is wrong, and nothing changes; other programs may use the volume */
	file = CreateFileW(error_name("checked\\file 7.bin"), GENERIC_READ, SHARE_ALL, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	ret = chkdsk("", output, sizeof(output));
	CHECK(!ret && strstr(output, "found no problems") && strstr(output, "read-only mode"), "%lu %s", ret, output);
	sprintf(name, "is %ls.", fs);
	CHECK(strstr(output, name) != NULL, "%s", output);
	/* they may not when it is to be repaired */
	answer = "n\n";
	ret = chkdsk("/f", output, sizeof(output));
	CHECK(ret == 3 && strstr(output, "in use"), "%lu %s", ret, output);
	CHECK(GetFileSize(file, NULL) == 7 * 1500);
	CHECK(check_packets(root, TRUE, FALSE) == 1u << CANT_LOCK && !success && !texts, "%#lx %lu", packets, success);
	answer = "y\n";
	ret = chkdsk("/f", output, sizeof(output));
	CHECK(!ret && strstr(output, "found no problems"), "%lu %s", ret, output);
	CHECK(!ReadFile(file, name, 1, &ret, NULL));
	CloseHandle(file);
	answer = NULL;
	CHECK(check_files());
	ret = chkdsk("/x", output, sizeof(output));
	CHECK(!ret && strstr(output, "found no problems"), "%lu %s", ret, output);
	ret = chkdsk("/r /v", output, sizeof(output));
	CHECK(!ret && strstr(output, "all sectors"), "%lu %s", ret, output);
	ret = chkdsk("/c", output, sizeof(output));
	CHECK(!ret && strstr(output, "not marked"), "%lu %s", ret, output);
	ret = chkdsk("/nosuchoption", output, sizeof(output));
	CHECK(ret == 3, "%lu %s", ret, output);
	sum = disk_sum();
	ret = chkdsk("", output, sizeof(output));
	CHECK(!ret, "%lu %s", ret, output);
	CHECK(disk_sum() == sum);

	cluster = damage();
	CHECK(is_dirty() == VOLUME_IS_DIRTY);
	CHECK(check_files());
	sum = disk_sum();
	ret = chkdsk("", output, sizeof(output));
	CHECK(ret == 3 && strstr(output, "Run CHKDSK with the /F") && strstr(output, "marked as damaged"), "%lu %s", ret, output);
	CHECK(!check_packets(root, FALSE, TRUE) && success == 0 && texts > 5, "%#lx %lu %lu", packets, success, texts);
	CHECK(disk_sum() == sum);
	CHECK(is_dirty() == VOLUME_IS_DIRTY);

	/* the disk doesn't take what is repaired */
	disk = open_raw(0);
	set_errors(disk, WRITE_ERRORS, 0, 0x7fffffff);
	ret = chkdsk("/f", output, sizeof(output));
	CHECK(ret == 3, "%lu %s", ret, output);
	CHECK(set_errors(disk, NO_ERRORS, 0, 0) > 0);
	CloseHandle(disk);
	CHECK(is_dirty() == VOLUME_IS_DIRTY);

	ret = chkdsk("/f", output, sizeof(output));
	CHECK(ret == 1 && strstr(output, "made corrections"), "%lu %s", ret, output);
	CHECK(!is_dirty());
	CHECK(check_files());
	ret = chkdsk("", output, sizeof(output));
	CHECK(!ret, "%lu %s", ret, output);
	if (wcscmp(fs, L"NTFS"))
		CHECK(check_file("FOUND.000\\FILE0000.CHK", 77, cluster) == 1);
	CHECK(!check_packets(root, TRUE, FALSE) && success == 1 && texts > 5, "%#lx %lu %lu", packets, success, texts);

	/* a disk that can't be read */
	disk = open_raw(0);
	dismount();
	CHECK(check_files());
	set_errors(disk, READ_ERRORS, 0, 0x7fffffff);
	ret = chkdsk("/r", output, sizeof(output));
	CHECK(ret == 3, "%lu %s", ret, output);
	set_errors(disk, NO_ERRORS, 0, 0);
	CloseHandle(disk);
	ret = chkdsk("/f", output, sizeof(output));
	CHECK(ret == 0 || ret == 1, "%lu %s", ret, output);
	CHECK(check_files());
}

/* where the clusters of an attribute are, or 0 */
static ULONGLONG ntfs_clusters(const UCHAR *record, ULONG type, ULONGLONG cluster)
{
	ULONGLONG first = 0, vcn = 0, count;
	const UCHAR *run;
	ULONG offset;

	for (offset = le(record + 20, 2); offset < 1000 && le(record + offset, 4) != type; offset += le(record + offset + 4, 4))
		;
	if (offset >= 1000 || !record[offset + 8])
		return 0;
	for (run = record + offset + le(record + offset + 32, 2); *run; run += 1 + (*run & 15) + (*run >> 4)) {
		count = le(run + 1, *run & 15);
		first += le(run + 1 + (*run & 15), *run >> 4);
		if (run[(*run & 15) + (*run >> 4)] & 0x80)
			first -= 1ull << (*run >> 4) * 8;
		if (cluster - vcn < count)
			return first + cluster - vcn;
		vcn += count;
	}
	return 0;
}

/* read the record of a file of NTFS */
static ULONGLONG ntfs_record(HANDLE raw, const UCHAR *boot, ULONGLONG number, UCHAR record[1024])
{
	ULONGLONG cluster = le(boot + 11, 2) * boot[13], pos = le(boot + 0x30, 8) * cluster;

	CHECK(raw_io(raw, pos, record, 1024, FALSE) && !memcmp(record, "FILE", 4));
	pos = ntfs_clusters(record, 0x80, number * 1024 / cluster) * cluster + number * 1024 % cluster;
	CHECK(raw_io(raw, pos, record, 1024, FALSE) && !memcmp(record, "FILE", 4), "%#llx", number);
	return pos;
}

static ULONGLONG file_number(const char *name)
{
	HANDLE file = CreateFileW(error_name(name), 0, SHARE_ALL, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	BY_HANDLE_FILE_INFORMATION info = {0};

	CHECK(file != INVALID_HANDLE_VALUE && GetFileInformationByHandle(file, &info), "%s", name);
	CloseHandle(file);
	return (ULONGLONG)(info.nFileIndexHigh & 0xffff) << 32 | info.nFileIndexLow;
}

/* the number of files with the right contents and of entries */
static ULONG count_files(ULONG count, ULONG *entries)
{
	WIN32_FIND_DATAW data;
	ULONG i, found = 0;
	char name[64];
	HANDLE find;

	for (i = 0; i < count; i++) {
		sprintf(name, "folders\\many\\a longer name for file %lu.bin", i);
		if (check_file(name, i, i * 7) == 1)
			found++;
	}
	*entries = 0;
	find = FindFirstFileW(error_name("folders\\many\\*"), &data);
	if (find == INVALID_HANDLE_VALUE)
		return found;
	do {
		*entries += data.cFileName[0] != '.';
	} while (FindNextFileW(find, &data));
	FindClose(find);
	return found;
}

/* the entries of folders are made again from the files */
static void test_check_folders(void)
{
	static char output[65536];
	static UCHAR boot[512], record[1024], empty[4096];
	ULONGLONG many, gone, sum, pos;
	ULONG i, ret, entries, count = 400;
	char name[64];
	WCHAR fs[16];
	HANDLE raw;

	CHECK(GetVolumeInformationW(root, NULL, 0, NULL, NULL, NULL, fs, ARRAYSIZE(fs)));
	if (wcscmp(fs, L"NTFS"))
		return;
	CHECK(CreateDirectoryW(error_name("folders"), NULL));
	CHECK(CreateDirectoryW(error_name("folders\\many"), NULL));
	CHECK(CreateDirectoryW(error_name("folders\\gone"), NULL));
	for (i = 0; i < count; i++) {
		sprintf(name, "folders\\many\\a longer name for file %lu.bin", i);
		CHECK(write_file(name, i, i * 7, 0));
	}
	CHECK(write_file("folders\\gone\\child.bin", 99, 12345, 0));
	CHECK(count_files(count, &entries) == count && entries == count, "%lu", entries);
	many = file_number("folders\\many");
	gone = file_number("folders\\gone");

	/* a part of one index is overwritten, and one folder has never been written */
	raw = open_raw(GENERIC_READ | GENERIC_WRITE);
	CHECK(control(raw, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0));
	CHECK(raw_io(raw, 0, boot, sizeof(boot), FALSE));
	ntfs_record(raw, boot, many, record);
	pos = ntfs_clusters(record, 0xa0, 0) * le(boot + 11, 2) * boot[13];
	CHECK(pos != 0);
	CHECK(raw_io(raw, pos, empty, sizeof(empty), TRUE));
	pos = ntfs_record(raw, boot, gone, record);
	CHECK(record[0x16] == 3);
	record[0x16] = 0;
	CHECK(raw_io(raw, pos, record, sizeof(record), TRUE));
	CHECK(control(raw, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0));
	CloseHandle(raw);

	ret = count_files(count, &entries);
	CHECK(ret < count, "%lu", ret);
	sum = disk_sum();
	ret = chkdsk("", output, sizeof(output));
	CHECK(ret == 3 && strstr(output, "Run CHKDSK with the /F") && strstr(output, "$I30"), "%lu %s", ret, output);
	CHECK(disk_sum() == sum);

	ret = chkdsk("/f", output, sizeof(output));
	CHECK(ret == 1 && strstr(output, "made corrections") && strstr(output, "FOUND.000"), "%lu %s", ret, output);
	CHECK(!is_dirty());
	ret = count_files(count, &entries);
	CHECK(ret == count && entries == count, "%lu %lu", ret, entries);
	CHECK(GetFileAttributesW(error_name("folders\\gone")) == INVALID_FILE_ATTRIBUTES);
	CHECK(check_file("FOUND.000\\FILE0000.CHK", 99, 12345) == 1);
	ret = chkdsk("", output, sizeof(output));
	CHECK(!ret, "%lu %s", ret, output);

	/* the folder can be used as before */
	for (i = 0; i < count; i += 2) {
		sprintf(name, "folders\\many\\a longer name for file %lu.bin", i);
		CHECK(DeleteFileW(error_name(name)), "%lu", GetLastError());
	}
	for (i = 0; i < count; i += 2) {
		sprintf(name, "folders\\many\\a longer name for file %lu.bin", i);
		CHECK(write_file(name, i, i * 7, 0));
	}
	CHECK(CreateDirectoryW(error_name("folders\\gone"), NULL));
	CHECK(count_files(count, &entries) == count && entries == count, "%lu", entries);
	ret = chkdsk("/f", output, sizeof(output));
	CHECK(!ret, "%lu %s", ret, output);
}

/* directories of the Unix system are none of its business, not even without /f */
static void test_unix_drives(void)
{
	static char output[65536];
	WCHAR label[32], label2[32], volume[] = L"C:\\";
	ULONG ret;

	CHECK(GetVolumeInformationW(volume, label, 32, NULL, NULL, NULL, NULL, 0));
	answer = "y\ny\n";
	ret = tool("chkdsk", "c:", output, sizeof(output));
	CHECK(ret == 3 && strstr(output, "belong"), "%lu %s", ret, output);
	ret = tool("chkdsk", "c: /f /x", output, sizeof(output));
	CHECK(ret == 3 && strstr(output, "belong"), "%lu %s", ret, output);
	/* the drive of the current directory; that may be a block device that can't be opened */
	ret = tool("chkdsk", "", output, sizeof(output));
	CHECK(ret == 3 && (strstr(output, "belong") || strstr(output, "Access Denied")), "%lu %s", ret, output);
	CHECK(check_packets(volume, TRUE, FALSE) == 1u << BAD_MEDIA && !success, "%#lx %lu", packets, success);
	/* but they have labels, in a file */
	ret = tool("label", "c:lswtest", output, sizeof(output));
	CHECK(!ret, "%lu %s", ret, output);
	CHECK(GetVolumeInformationW(volume, label2, 32, NULL, NULL, NULL, NULL, 0));
	CHECK(!wcscmp(label2, L"lswtest"), "%ls", label2);
	answer = "lsw two\n";
	ret = tool("label", "c:", output, sizeof(output));
	CHECK(!ret, "%lu %s", ret, output);
	answer = NULL;
	CHECK(GetVolumeInformationW(volume, label2, 32, NULL, NULL, NULL, NULL, 0));
	CHECK(!wcscmp(label2, L"lsw two"), "%ls", label2);
	CHECK(SetVolumeLabelW(volume, label));
	ret = tool("chkdsk", "b:", output, sizeof(output));
	CHECK(ret == 3 && strstr(output, "not valid"), "%lu %s", ret, output);
	ret = tool("label", "b:x", output, sizeof(output));
	CHECK(ret == 1 && strstr(output, "cannot find the drive"), "%lu %s", ret, output);
}

static const WCHAR *get_label(void)
{
	static WCHAR label[64];

	wcscpy(label, L"?");
	CHECK(GetVolumeInformationW(root, label, 64, NULL, NULL, NULL, NULL, 0));
	return label;
}

static void test_label(void)
{
	static char output[65536];
	char line[128], serial_text[16];
	DWORD serial;
	WCHAR fs[16];
	ULONG ret;
	BOOL fat;

	CHECK(GetVolumeInformationW(root, NULL, 0, &serial, NULL, NULL, fs, ARRAYSIZE(fs)));
	fat = !wcsncmp(fs, L"FAT", 3);
	sprintf(line, "%lc:first", drive[0]);
	ret = tool("label", line, output, sizeof(output));
	CHECK(!ret && !wcsicmp(get_label(), L"first"), "%lu %s %ls", ret, output, get_label());
	sprintf(line, "%lc: two words", drive[0]);
	ret = tool("label", line, output, sizeof(output));
	CHECK(!ret && !wcsicmp(get_label(), L"two words"), "%lu %s %ls", ret, output, get_label());
	sprintf(line, "/mp %lc: third", drive[0]);
	ret = tool("label", line, output, sizeof(output));
	CHECK(!ret && !wcsicmp(get_label(), L"third"), "%lu %s %ls", ret, output, get_label());
	remount();
	CHECK(!wcsicmp(get_label(), L"third"), "%ls", get_label());

	sprintf(line, "%lc:", drive[0]);
	answer = "fourth\n";
	ret = tool("label", line, output, sizeof(output));
	CHECK(!ret && !wcsicmp(get_label(), L"fourth"), "%lu %s %ls", ret, output, get_label());
	sprintf(serial_text, "%04X-%04X", HIWORD(serial), LOWORD(serial));
	CHECK(strstr(output, serial_text) && strstr(output, fat ? "THIRD" : "third"), "%s", output);
	answer = "\nn\n";
	ret = tool("label", line, output, sizeof(output));
	CHECK(!ret && !wcsicmp(get_label(), L"fourth"), "%lu %s %ls", ret, output, get_label());
	answer = "\ny\n";
	ret = tool("label", line, output, sizeof(output));
	CHECK(!ret && !*get_label(), "%lu %s %ls", ret, output, get_label());
	answer = NULL;
	sprintf(line, "%lc:%s", drive[0], "a name of more than thirty-two characters");
	ret = tool("label", line, output, sizeof(output));
	CHECK(ret == 1 && !*get_label(), "%lu %s %ls", ret, output, get_label());
	if (fat) {
		sprintf(line, "%lc:a*b", drive[0]);
		ret = tool("label", line, output, sizeof(output));
		CHECK(ret == 1 && !*get_label(), "%lu %s %ls", ret, output, get_label());
	}
	ret = tool("label", "/?", output, sizeof(output));
	CHECK(!ret && strstr(output, "LABEL"), "%lu %s", ret, output);
}

#define FILES 2000

static void many_name(WCHAR *name, unsigned int i)
{
	swprintf(name, MAX_PATH, L"%ls\\d%u\\%.*ls %u.txt", drive, i % 7, 1 + i * 13 % 150,
	         L"a long name that is used to make the directories larger than they would be otherwise, so there are some levels of them, "
	         L"and what is in them has to be moved from here to there", i);
}

/* directories with a lot of files, which are still right when the disk has been read again */
static void test_many(void)
{
	static char data[5000], copy[5000];
	unsigned int i, j, count, missing = 0, wrong = 0;
	WCHAR name[MAX_PATH], other[MAX_PATH];
	WIN32_FIND_DATAW find;
	DWORD done, size;
	HANDLE file;

	for (i = 0; i < 7; i++) {
		swprintf(name, MAX_PATH, L"%ls\\d%u", drive, i);
		CHECK(CreateDirectoryW(name, NULL));
	}
	for (i = 0; i < FILES; i++) {
		many_name(name, i);
		for (j = 0; j < sizeof(data); j++)
			data[j] = i + j / 3;
		file = CreateFileW(name, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
		size = i * 37 % sizeof(data);
		if (file == INVALID_HANDLE_VALUE || !WriteFile(file, data, size, &done, NULL) || done != size)
			wrong++;
		CloseHandle(file);
	}
	CHECK(!wrong, "%u", wrong);
	/* some are removed, and some get other names */
	for (i = 0; i < FILES; i++) {
		many_name(name, i);
		if (i % 3 == 1)
			missing += !DeleteFileW(name);
		if (i % 3 == 2) {
			many_name(other, i + FILES);
			missing += !MoveFileW(name, other);
		}
	}
	CHECK(!missing, "%u", missing);

	remount();
	for (i = wrong = missing = 0; i < FILES; i++) {
		many_name(name, i);
		if (i % 3 && GetFileAttributesW(name) != INVALID_FILE_ATTRIBUTES)
			wrong++;
		if (i % 3 == 1)
			continue;
		if (i % 3 == 2)
			many_name(name, i + FILES);
		for (j = 0; j < sizeof(data); j++)
			data[j] = i + j / 3;
		file = CreateFileW(name, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
		if (file == INVALID_HANDLE_VALUE)
			missing++;
		else if (!ReadFile(file, copy, sizeof(copy), &done, NULL) || done != i * 37 % sizeof(data) || memcmp(copy, data, done))
			wrong++;
		CloseHandle(file);
	}
	CHECK(!missing && !wrong, "%u missing, %u wrong", missing, wrong);
	for (i = count = 0; i < 7; i++) {
		swprintf(name, MAX_PATH, L"%ls\\d%u\\*", drive, i);
		file = FindFirstFileW(name, &find);
		CHECK(file != INVALID_HANDLE_VALUE);
		do {
			if (find.cFileName[0] == '.')
				continue;
			count++;
			swprintf(other, MAX_PATH, L"%ls\\d%u\\%ls", drive, i, find.cFileName);
			missing += !DeleteFileW(other);
		} while (FindNextFileW(file, &find));
		FindClose(file);
		name[lstrlenW(name) - 2] = 0;
		CHECK(RemoveDirectoryW(name), "%ls", name);
	}
	CHECK(count == (FILES + 2) / 3 + FILES / 3 && !missing, "%u files, %u not removed", count, missing);
}

/*
 * What only NTFS has.
 */

typedef struct {
	ULONG NextEntryOffset;
	UCHAR Flags;
	UCHAR EaNameLength;
	USHORT EaValueLength;
	CHAR EaName[1];
} EA;

typedef struct {
	ULONG NextEntryOffset;
	UCHAR EaNameLength;
	CHAR EaName[1];
} EA_NAME;

enum { FileEa = 7, FileRename = 10, FileFullEa = 15 };

#define FILE_NEED_EA 0x80
#define ST_BUFFER_OVERFLOW ((NTSTATUS)0x80000005)
#define ST_NO_MORE_EAS ((NTSTATUS)0x80000012)
#define ST_INVALID_EA_NAME ((NTSTATUS)0x80000013)
#define ST_BUFFER_TOO_SMALL ((NTSTATUS)0xC0000023)
#define ST_COLLISION ((NTSTATUS)0xC0000035)
#define ST_NONEXISTENT_EA ((NTSTATUS)0xC0000051)
#define ST_NO_EAS ((NTSTATUS)0xC0000052)
#define ST_ACCESS_DENIED ((NTSTATUS)0xC0000022)

static NTSTATUS (NTAPI *pNtQueryInformationFile)(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, ULONG);
static NTSTATUS (NTAPI *pNtSetInformationFile)(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, ULONG);
static NTSTATUS (NTAPI *pNtQueryEaFile)(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, BOOLEAN, void *, ULONG, ULONG *, BOOLEAN);
static NTSTATUS (NTAPI *pNtSetEaFile)(HANDLE, IO_STATUS_BLOCK *, void *, ULONG);
static NTSTATUS (NTAPI *pNtCreateFile)(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *, IO_STATUS_BLOCK *, LARGE_INTEGER *,
				       ULONG, ULONG, ULONG, ULONG, void *, ULONG);

static void load_ntdll(void)
{
	HMODULE ntdll = GetModuleHandleA("ntdll.dll");

	pNtQueryInformationFile = (void *)GetProcAddress(ntdll, "NtQueryInformationFile");
	pNtSetInformationFile = (void *)GetProcAddress(ntdll, "NtSetInformationFile");
	pNtQueryEaFile = (void *)GetProcAddress(ntdll, "NtQueryEaFile");
	pNtSetEaFile = (void *)GetProcAddress(ntdll, "NtSetEaFile");
	pNtCreateFile = (void *)GetProcAddress(ntdll, "NtCreateFile");
}

/* a path on the disk; there are four of them at a time */
static WCHAR *path(const WCHAR *name)
{
	static WCHAR buffers[4][MAX_PATH];
	static unsigned int next;
	WCHAR *ret = buffers[next++ % 4];

	swprintf(ret, MAX_PATH, L"%ls\\%ls", drive, name);
	return ret;
}


static HANDLE open_file(const WCHAR *name, DWORD access, DWORD share, DWORD creation)
{
	return CreateFileW(path(name), access, share, NULL, creation, FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static BOOL put(const WCHAR *name, const void *data, DWORD size)
{
	HANDLE file = open_file(name, GENERIC_WRITE, 0, CREATE_ALWAYS);
	DWORD done;
	BOOL ret;

	ret = file != INVALID_HANDLE_VALUE && WriteFile(file, data, size, &done, NULL) && done == size;
	CloseHandle(file);
	return ret;
}

static BOOL has(const WCHAR *name, const void *data, DWORD size)
{
	HANDLE file = open_file(name, GENERIC_READ, SHARE_ALL, OPEN_EXISTING);
	char *copy = malloc(size + 1);
	DWORD done = 0;
	BOOL ret;

	ret = file != INVALID_HANDLE_VALUE && ReadFile(file, copy, size + 1, &done, NULL) && done == size && !memcmp(data, copy, size);
	CloseHandle(file);
	free(copy);
	return ret;
}

static BOOL exists(const WCHAR *name)
{
	return GetFileAttributesW(path(name)) != INVALID_FILE_ATTRIBUTES;
}

/* the names and sizes of all streams */
static const char *streams(const WCHAR *name)
{
	static char list[2048];
	WIN32_FIND_STREAM_DATA data;
	HANDLE find = FindFirstStreamW(path(name), FindStreamInfoStandard, &data, 0);
	int pos = 0;

	list[0] = 0;
	if (find == INVALID_HANDLE_VALUE)
		return GetLastError() == ERROR_HANDLE_EOF ? "" : "?";
	do
		pos += sprintf(list + pos, "%ls=%lld ", data.cStreamName, data.StreamSize.QuadPart);
	while (FindNextStreamW(find, &data));
	CHECK(GetLastError() == ERROR_HANDLE_EOF);
	FindClose(find);
	return list;
}

#define CHECK_STREAMS(name, want) do { \
	const char *got_ = streams(name); \
	CHECK(!strcmp(got_, want), "%s", got_); \
} while (0)

static NTSTATUS rename_stream(const WCHAR *name, const WCHAR *new_name, BOOL replace)
{
	char buffer[256];
	FILE_RENAME_INFO *info = (FILE_RENAME_INFO *)buffer;
	HANDLE file = open_file(name, DELETE | SYNCHRONIZE, SHARE_ALL, OPEN_EXISTING);
	IO_STATUS_BLOCK io;
	NTSTATUS status;

	memset(buffer, 0, sizeof(buffer));
	info->ReplaceIfExists = replace;
	info->FileNameLength = lstrlenW(new_name) * sizeof(WCHAR);
	memcpy(info->FileName, new_name, info->FileNameLength);
	status = pNtSetInformationFile(file, &io, info, sizeof(buffer), FileRename);
	CloseHandle(file);
	return status;
}

static void test_streams(void)
{
	static char large[300000];
	BY_HANDLE_FILE_INFORMATION info, info2;
	WIN32_FIND_DATAW find;
	HANDLE file, file2;
	DWORD flags = 0;
	unsigned int i;

	for (i = 0; i < sizeof(large); i++)
		large[i] = i * 3 + i / 1000;
	CHECK(GetVolumeInformationW(root, NULL, 0, NULL, NULL, &flags, NULL, 0) && (flags & FILE_NAMED_STREAMS), "%#lx", flags);

	CHECK(put(L"file", "contents", 8));
	CHECK_STREAMS(L"file", "::$DATA=8 ");
	CHECK(put(L"file:one", "stream", 6));
	CHECK(put(L"file:Two:$DATA", large, sizeof(large)));
	CHECK(has(L"file", "contents", 8) && has(L"file::$DATA", "contents", 8));
	CHECK(has(L"file:ONE", "stream", 6) && has(L"file:one:$data", "stream", 6));
	CHECK(has(L"file:two", large, sizeof(large)));
	CHECK_STREAMS(L"file", "::$DATA=8 :one:$DATA=6 :Two:$DATA=300000 ");
	SetLastError(0);
	file = open_file(L"file:three", GENERIC_READ, SHARE_ALL, OPEN_EXISTING);
	CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND);
	file = open_file(L"file:one", GENERIC_READ, SHARE_ALL, CREATE_NEW);
	CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_EXISTS);
	file = open_file(L"file:one:$BITMAP", GENERIC_READ, SHARE_ALL, CREATE_NEW);
	CHECK(file == INVALID_HANDLE_VALUE);
	file = open_file(L"file:o:n:e", GENERIC_READ, SHARE_ALL, CREATE_NEW);
	CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_INVALID_NAME);

	/* a file is created together with a stream, and a directory may have some */
	CHECK(put(L"empty:only", "x", 1));
	CHECK(has(L"empty", "", 0));
	CHECK_STREAMS(L"empty", "::$DATA=0 :only:$DATA=1 ");
	CHECK(CreateDirectoryW(path(L"dir"), NULL));
	CHECK_STREAMS(L"dir", "");
	CHECK(put(L"dir:note", "directory", 9));
	CHECK_STREAMS(L"dir", ":note:$DATA=9 ");
	CHECK(put(L"dir::$INDEX_ALLOCATION\\inside", "inside", 6) && has(L"dir\\inside", "inside", 6));
	file = open_file(L"dir::$DATA", GENERIC_READ, SHARE_ALL, OPEN_EXISTING);
	CHECK(file == INVALID_HANDLE_VALUE);
	CHECK(put(L":root", "root", 4) && has(L":root", "root", 4));
	CHECK(DeleteFileW(path(L":root")));
	CHECK(!RemoveDirectoryW(path(L"dir:note")) && GetFileAttributesW(path(L"dir")) == FILE_ATTRIBUTE_DIRECTORY);

	/* the file is the same one, with another size */
	file = open_file(L"file", GENERIC_READ, SHARE_ALL, OPEN_EXISTING);
	file2 = open_file(L"file:one", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
	CHECK(GetFileInformationByHandle(file, &info) && GetFileInformationByHandle(file2, &info2));
	CHECK(info.nFileIndexLow == info2.nFileIndexLow && info.nFileIndexHigh == info2.nFileIndexHigh);
	CHECK(info.nFileSizeLow == 8 && info2.nFileSizeLow == 6, "%lu %lu", info.nFileSizeLow, info2.nFileSizeLow);
	CHECK(SetFilePointer(file2, 3, NULL, FILE_BEGIN) == 3 && SetEndOfFile(file2));
	CHECK(GetFileSize(file, NULL) == 8 && GetFileSize(file2, NULL) == 3);
	/* each stream is shared on its own, but the file can't disappear */
	CHECK(!DeleteFileW(path(L"file")) && GetLastError() == ERROR_SHARING_VIOLATION);
	CHECK(DeleteFileW(path(L"file:two")));
	CloseHandle(file2);
	CloseHandle(file);
	CHECK_STREAMS(L"file", "::$DATA=8 :one:$DATA=3 ");

	/* nothing of that is in the directory */
	file = FindFirstFileW(path(L"file*"), &find);
	CHECK(file != INVALID_HANDLE_VALUE && !wcscmp(find.cFileName, L"file") && find.nFileSizeLow == 8, "%ls %lu", find.cFileName, find.nFileSizeLow);
	CHECK(!FindNextFileW(file, &find));
	FindClose(file);

	CHECK(put(L"file:other", "", 0) && put(L"file:third", "3", 1));
	CHECK(rename_stream(L"file:one", L":other", FALSE) == ST_COLLISION);
	CHECK(rename_stream(L"file:one", L":third", TRUE) < 0);
	CHECK(!rename_stream(L"file:one", L":Other", TRUE));
	CHECK_STREAMS(L"file", "::$DATA=8 :Other:$DATA=3 :third:$DATA=1 ");
	CHECK(!rename_stream(L"file:other", L":zz:$DATA", FALSE));
	CHECK(MoveFileW(path(L"file"), path(L"dir\\moved")));
	remount();
	CHECK_STREAMS(L"dir\\moved", "::$DATA=8 :third:$DATA=1 :zz:$DATA=3 ");
	CHECK(has(L"dir\\moved:zz", "str", 3) && has(L"dir:note", "directory", 9) && has(L"empty:only", "x", 1));

	/* links lead to the streams of their targets */
	CHECK(CreateSymbolicLinkW(path(L"link"), L"dir\\moved", 0) && CreateSymbolicLinkW(path(L"dirlink"), L"dir", SYMBOLIC_LINK_FLAG_DIRECTORY));
	CHECK(has(L"link:zz", "str", 3) && has(L"dirlink\\moved:third", "3", 1) && has(L"dirlink:note", "directory", 9));
	CHECK_STREAMS(L"link", "::$DATA=8 :third:$DATA=1 :zz:$DATA=3 ");
	CHECK(DeleteFileW(path(L"link")) && RemoveDirectoryW(path(L"dirlink")));

	/* new contents of a file remove its streams */
	CHECK(put(L"dir\\moved", "new", 3));
	CHECK_STREAMS(L"dir\\moved", "::$DATA=3 ");
	/* removed as soon as nobody has the stream open */
	CHECK(put(L"dir\\moved:last", large, 5000));
	file = open_file(L"dir\\moved:last", GENERIC_READ, SHARE_ALL, OPEN_EXISTING);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(DeleteFileW(path(L"dir\\moved")));
	CHECK(ReadFile(file, large, 100, &flags, NULL) && flags == 100);
	CloseHandle(file);
	CHECK(!exists(L"dir\\moved"));

	CHECK(DeleteFileW(path(L"empty")) && DeleteFileW(path(L"dir\\inside")) && RemoveDirectoryW(path(L"dir")));
}

static HANDLE open_id(HANDLE hint, FILE_ID_TYPE type, const void *id, DWORD access)
{
	FILE_ID_DESCRIPTOR desc = { sizeof(desc), type };

	memcpy(&desc.ObjectId, id, type == FileIdType ? 8 : 16);
	return OpenFileById(hint, &desc, access, SHARE_ALL, NULL, FILE_FLAG_BACKUP_SEMANTICS);
}

static BOOL is_path(HANDLE file, const WCHAR *want)
{
	char buffer[600] = { 0 };
	FILE_NAME_INFO *info = (FILE_NAME_INFO *)buffer;

	return GetFileInformationByHandleEx(file, FileNameInfo, info, sizeof(buffer)) &&
	       info->FileNameLength == lstrlenW(want) * sizeof(WCHAR) && !memcmp(info->FileName, want, info->FileNameLength);
}

static void test_ids(void)
{
	FILE_OBJECTID_BUFFER id, id2;
	NTFS_VOLUME_DATA_BUFFER ntfs;
	BY_HANDLE_FILE_INFORMATION info;
	ULONGLONG number[2] = { 0 }, other[2] = { 0 };
	ULARGE_INTEGER total;
	WCHAR name[MAX_PATH];
	HANDLE file, volume, find;
	DWORD len, flags = 0, serial;
	int i, found = 0;

	CHECK(CreateDirectoryW(path(L"a"), NULL) && CreateDirectoryW(path(L"b"), NULL) && put(L"a\\file", "numbered", 8));
	CHECK(CreateHardLinkW(path(L"b\\link"), path(L"a\\file"), NULL) && CreateHardLinkW(path(L"top"), path(L"a\\file"), NULL));
	file = open_file(L"a\\file", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	CHECK(GetFileInformationByHandle(file, &info) && info.nNumberOfLinks == 3, "%lu", info.nNumberOfLinks);
	number[0] = info.nFileIndexLow | (ULONGLONG)info.nFileIndexHigh << 32;

	/* all names */
	for (i = 0; i < 2; i++) {
		len = 3;
		find = FindFirstFileNameW(path(i ? L"top" : L"b\\link"), 0, &len, name);
		CHECK(find == INVALID_HANDLE_VALUE && GetLastError() == ERROR_MORE_DATA && len > 3 && len < 9, "%lu", len);
		len = MAX_PATH;
		find = FindFirstFileNameW(path(i ? L"top" : L"b\\link"), 0, &len, name);
		CHECK(find != INVALID_HANDLE_VALUE);
		do {
			CHECK((int)len == lstrlenW(name) + 1, "%lu %ls", len, name);
			found |= !wcscmp(name, L"\\a\\file") ? 1 : !wcscmp(name, L"\\b\\link") ? 2 : !wcscmp(name, L"\\top") ? 4 : 8;
			len = MAX_PATH;
		} while (FindNextFileNameW(find, &len, name));
		CHECK(GetLastError() == ERROR_HANDLE_EOF);
		CHECK(FindClose(find));
		CHECK(found == 7, "%x", found);
	}
	CloseHandle(file);

	/* the volume, or a file on it, says where to look */
	CHECK(GetVolumeInformationW(root, NULL, 0, &serial, NULL, &flags, NULL, 0) &&
	      (flags & FILE_SUPPORTS_OPEN_BY_FILE_ID) && (flags & FILE_SUPPORTS_OBJECT_IDS), "%#lx", flags);
	remount();
	for (i = 0; i < 3; i++) {
		volume = i ? open_file(i == 1 ? L"" : L"b", FILE_READ_ATTRIBUTES, SHARE_ALL, OPEN_EXISTING) : open_raw(GENERIC_READ);
		file = open_id(volume, i ? FileIdType : ExtendedFileIdType, number, GENERIC_READ);
		CHECK(file != INVALID_HANDLE_VALUE, "%d", i);
		CHECK(ReadFile(file, name, 16, &len, NULL) && len == 8 && !memcmp(name, "numbered", 8));
		CloseHandle(file);
		other[0] = number[0] + (1ull << 48);
		file = open_id(volume, FileIdType, other, GENERIC_READ);
		CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_INVALID_PARAMETER);
		CloseHandle(volume);
	}
	/* directories have numbers, too */
	volume = open_file(L"a", FILE_READ_ATTRIBUTES, SHARE_ALL, OPEN_EXISTING);
	CHECK(GetFileInformationByHandle(volume, &info));
	other[0] = info.nFileIndexLow | (ULONGLONG)info.nFileIndexHigh << 32;
	CloseHandle(volume);
	volume = open_file(L"", FILE_READ_ATTRIBUTES, SHARE_ALL, OPEN_EXISTING);
	file = open_id(volume, FileIdType, other, GENERIC_READ);
	CHECK(file != INVALID_HANDLE_VALUE && is_path(file, L"\\a"));
	CloseHandle(file);
	CHECK(GetFileInformationByHandle(volume, &info));
	other[0] = info.nFileIndexLow | (ULONGLONG)info.nFileIndexHigh << 32;
	file = open_id(volume, FileIdType, other, GENERIC_READ);
	CHECK(file != INVALID_HANDLE_VALUE && is_path(file, L"\\"));
	CloseHandle(file);

	/* object ids */
	file = open_file(L"top", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	memset(&id, 0, sizeof(id));
	CHECK(!control(file, FSCTL_GET_OBJECT_ID, NULL, 0, &id, sizeof(id)) && GetLastError() == ERROR_FILE_NOT_FOUND);
	CHECK(control(file, FSCTL_CREATE_OR_GET_OBJECT_ID, NULL, 0, &id, sizeof(id)));
	CHECK(control(file, FSCTL_CREATE_OR_GET_OBJECT_ID, NULL, 0, &id2, sizeof(id2)) && !memcmp(&id, &id2, sizeof(id)));
	CHECK(!memcmp(id.ObjectId, id.BirthObjectId, 16));
	CloseHandle(file);
	file = open_id(volume, ObjectIdType, id.ObjectId, GENERIC_READ | GENERIC_WRITE);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(GetFileInformationByHandle(file, &info) && (info.nFileIndexLow | (ULONGLONG)info.nFileIndexHigh << 32) == number[0]);
	CloseHandle(file);
	CloseHandle(volume);
	remount();
	file = open_file(L"top", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	CHECK(control(file, FSCTL_GET_OBJECT_ID, NULL, 0, &id2, sizeof(id2)) && !memcmp(&id, &id2, sizeof(id)));
	/* what isn't the id itself belongs to whoever may write */
	memset(id.BirthVolumeId, 7, 16);
	CHECK(control(file, FSCTL_SET_OBJECT_ID_EXTENDED, id.BirthVolumeId, 48, NULL, 0));
	CHECK(control(file, FSCTL_GET_OBJECT_ID, NULL, 0, &id2, sizeof(id2)) && !memcmp(&id, &id2, sizeof(id)));
	CloseHandle(file);
	file = open_file(L"top", GENERIC_READ, SHARE_ALL, OPEN_EXISTING);
	CHECK(!control(file, FSCTL_SET_OBJECT_ID_EXTENDED, id.BirthVolumeId, 48, NULL, 0) && GetLastError() == ERROR_ACCESS_DENIED);
	CloseHandle(file);
	file = open_file(L"top", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	CHECK(control(file, FSCTL_DELETE_OBJECT_ID, NULL, 0, NULL, 0));
	CHECK(control(file, FSCTL_DELETE_OBJECT_ID, NULL, 0, NULL, 0));
	CHECK(!control(file, FSCTL_GET_OBJECT_ID, NULL, 0, &id2, sizeof(id2)));
	CloseHandle(file);
	volume = open_file(L"b", FILE_READ_ATTRIBUTES, SHARE_ALL, OPEN_EXISTING);
	file = open_id(volume, ObjectIdType, id.ObjectId, GENERIC_READ);
	CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND);

	memset(&ntfs, 0, sizeof(ntfs));
	CHECK(control(volume, FSCTL_GET_NTFS_VOLUME_DATA, NULL, 0, &ntfs, sizeof(ntfs)));
	CloseHandle(volume);
	CHECK(GetDiskFreeSpaceExW(root, NULL, &total, NULL));
	CHECK(ntfs.TotalClusters.QuadPart * ntfs.BytesPerCluster == (LONGLONG)total.QuadPart, "%lld", ntfs.TotalClusters.QuadPart);
	CHECK((DWORD)ntfs.VolumeSerialNumber.QuadPart == serial, "%llx %lx", ntfs.VolumeSerialNumber.QuadPart, serial);
	CHECK(ntfs.BytesPerFileRecordSegment == 1024 && ntfs.BytesPerSector == 512 && ntfs.MftStartLcn.QuadPart > 0 &&
	      ntfs.MftValidDataLength.QuadPart >= 24 * 1024);

	CHECK(DeleteFileW(path(L"a\\file")) && DeleteFileW(path(L"b\\link")) && DeleteFileW(path(L"top")));
	CHECK(RemoveDirectoryW(path(L"a")) && RemoveDirectoryW(path(L"b")));
}

static ULONG add_ea(char *list, ULONG pos, const char *name, const void *value, USHORT size, UCHAR flags)
{
	EA *ea, *last = NULL;
	ULONG i;

	for (i = 0; i < pos; i += last->NextEntryOffset) {
		last = (EA *)(list + i);
		if (!last->NextEntryOffset) {
			pos = (pos + 3) & ~3;
			last->NextEntryOffset = pos - i;
			break;
		}
	}
	ea = (EA *)(list + pos);
	ea->NextEntryOffset = 0;
	ea->Flags = flags;
	ea->EaNameLength = strlen(name);
	ea->EaValueLength = size;
	strcpy(ea->EaName, name);
	memcpy(ea->EaName + ea->EaNameLength + 1, value, size);
	return pos + offsetof(EA, EaName) + ea->EaNameLength + 1 + size;
}

/* NAME=size and so on */
static const char *list_eas(const char *list)
{
	static char out[512];
	int pos = 0;
	EA *ea;

	for (out[0] = 0;; list += ea->NextEntryOffset) {
		ea = (EA *)list;
		pos += sprintf(out + pos, "%s=%u%s ", ea->EaName, ea->EaValueLength, ea->Flags ? "!" : "");
		if (!ea->NextEntryOffset)
			return out;
	}
}

static void test_eas(void)
{
	static char list[70000], out[70000], big[60000];
	UNICODE_STRING nt_name;
	OBJECT_ATTRIBUTES attr;
	WCHAR name[64];
	IO_STATUS_BLOCK io;
	ULONG size, index, ea_size = 0;
	NTSTATUS status;
	HANDLE file;
	EA_NAME *want = (EA_NAME *)list;
	WIN32_FIND_DATAW find;

	memset(big, 'b', sizeof(big));
	CHECK(put(L"file", "contents", 8));
	file = open_file(L"file", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	status = pNtQueryEaFile(file, &io, out, sizeof(out), FALSE, NULL, 0, NULL, TRUE);
	CHECK(status == ST_NO_EAS, "%lx", status);
	CHECK(!pNtQueryInformationFile(file, &io, &ea_size, sizeof(ea_size), FileEa) && !ea_size, "%lu", ea_size);

	size = add_ea(list, 0, "first", "1", 1, 0);
	size = add_ea(list, size, "Second", big, 1000, 0);
	size = add_ea(list, size, "third", "333", 3, 0);
	status = pNtSetEaFile(file, &io, list, size);
	CHECK(!status, "%lx", status);
	status = pNtQueryEaFile(file, &io, out, sizeof(out), FALSE, NULL, 0, NULL, TRUE);
	CHECK(!status && !strcmp(list_eas(out), "FIRST=1 SECOND=1000 THIRD=3 "), "%lx %s", status, list_eas(out));
	CHECK(!pNtQueryInformationFile(file, &io, &ea_size, sizeof(ea_size), FileEa) && ea_size == 4 + 5 + 5 + 1 + 5 + 6 + 1000 + 5 + 5 + 3,
	      "%lu", ea_size);
	/* one after the other */
	status = pNtQueryEaFile(file, &io, out, sizeof(out), TRUE, NULL, 0, NULL, TRUE);
	CHECK(!status && !strcmp(list_eas(out), "FIRST=1 "), "%lx %s", status, list_eas(out));
	status = pNtQueryEaFile(file, &io, out, 100, TRUE, NULL, 0, NULL, FALSE);
	CHECK(status == ST_BUFFER_TOO_SMALL || status == ST_BUFFER_OVERFLOW, "%lx", status);
	status = pNtQueryEaFile(file, &io, out, sizeof(out), FALSE, NULL, 0, NULL, FALSE);
	CHECK(!status && !strcmp(list_eas(out), "SECOND=1000 THIRD=3 "), "%lx %s", status, list_eas(out));
	status = pNtQueryEaFile(file, &io, out, sizeof(out), FALSE, NULL, 0, NULL, FALSE);
	CHECK(status == ST_NO_MORE_EAS, "%lx", status);
	index = 3;
	status = pNtQueryEaFile(file, &io, out, sizeof(out), FALSE, NULL, 0, &index, FALSE);
	CHECK(!status && !strcmp(list_eas(out), "THIRD=3 "), "%lx %s", status, list_eas(out));
	index = 4;
	status = pNtQueryEaFile(file, &io, out, sizeof(out), FALSE, NULL, 0, &index, FALSE);
	CHECK(status == ST_NONEXISTENT_EA, "%lx", status);
	/* by name */
	memset(list, 0, 64);
	want->NextEntryOffset = 12;
	want->EaNameLength = 5;
	strcpy(want->EaName, "third");
	want = (EA_NAME *)(list + 12);
	want->EaNameLength = 4;
	strcpy(want->EaName, "none");
	status = pNtQueryEaFile(file, &io, out, sizeof(out), FALSE, list, 12 + 5 + 5, NULL, TRUE);
	CHECK(!status && !strcmp(list_eas(out), "THIRD=3 NONE=0 "), "%lx %s", status, list_eas(out));

	/* an empty one removes it */
	size = add_ea(list, 0, "SECOND", "", 0, 0);
	size = add_ea(list, size, "first", "abc", 3, 0);
	CHECK(!(status = pNtSetEaFile(file, &io, list, size)), "%lx", status);
	size = add_ea(list, 0, "bad*name", "1", 1, 0);
	status = pNtSetEaFile(file, &io, list, size);
	CHECK(status == ST_INVALID_EA_NAME, "%lx", status);
	size = add_ea(list, 0, "large", big, 50000, 0);
	CHECK(!(status = pNtSetEaFile(file, &io, list, size)), "%lx", status);
	size = add_ea(list, 0, "toomuch", big, 20000, 0);
	CHECK((status = pNtSetEaFile(file, &io, list, size)) < 0, "%lx", status);
	CloseHandle(file);
	remount();
	file = open_file(L"file", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	status = pNtQueryEaFile(file, &io, out, sizeof(out), FALSE, NULL, 0, NULL, TRUE);
	CHECK(!status && !strcmp(list_eas(out), "THIRD=3 FIRST=3 LARGE=50000 "), "%lx %s", status, list_eas(out));
	CloseHandle(file);
	CHECK(has(L"file", "contents", 8));
	CHECK(put(L"file", "again", 5));
	file = open_file(L"file", GENERIC_READ, SHARE_ALL, OPEN_EXISTING);
	status = pNtQueryEaFile(file, &io, out, sizeof(out), FALSE, NULL, 0, NULL, TRUE);
	CHECK(status == ST_NO_EAS, "%lx", status);
	CloseHandle(file);
	CHECK(DeleteFileW(path(L"file")));

	/* a new file may start with some, and others must not open it without knowing them */
	swprintf(name, 64, L"\\??\\%ls\\new", drive);
	nt_name.Buffer = name;
	nt_name.Length = nt_name.MaximumLength = lstrlenW(name) * sizeof(WCHAR);
	InitializeObjectAttributes(&attr, &nt_name, OBJ_CASE_INSENSITIVE, 0, NULL);
	size = add_ea(list, 0, "needed", "abc", 3, FILE_NEED_EA);
	status = pNtCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &attr, &io, NULL, 0, SHARE_ALL, FILE_CREATE,
			       FILE_SYNCHRONOUS_IO_NONALERT, list, size);
	CHECK(!status && io.Information == FILE_CREATED, "%lx %lu", status, (ULONG)io.Information);
	status = pNtQueryEaFile(file, &io, out, sizeof(out), FALSE, NULL, 0, NULL, TRUE);
	CHECK(!status && !strcmp(list_eas(out), "NEEDED=3! "), "%lx %s", status, list_eas(out));
	CloseHandle(file);
	status = pNtCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &attr, &io, NULL, 0, SHARE_ALL, FILE_OPEN,
			       FILE_SYNCHRONOUS_IO_NONALERT | FILE_NO_EA_KNOWLEDGE, NULL, 0);
	CHECK(status == ST_ACCESS_DENIED, "%lx", status);
	file = FindFirstFileW(path(L"new"), &find);
	CHECK(file != INVALID_HANDLE_VALUE);
	FindClose(file);
	CHECK(DeleteFileW(path(L"new")));
}

/* a security descriptor as text */
static const char *get_sd(const WCHAR *name, SECURITY_INFORMATION info)
{
	static char buffer[2][1024];
	static unsigned int next;
	char *text, *ret = buffer[next++ % 2], sd[1024];
	DWORD size;

	if (!GetFileSecurityW(path(name), info, sd, sizeof(sd), &size) ||
	    !ConvertSecurityDescriptorToStringSecurityDescriptorA(sd, SDDL_REVISION_1, info, &text, NULL)) {
		sprintf(ret, "error %lu", GetLastError());
		return ret;
	}
	lstrcpynA(ret, text, sizeof(buffer[0]));
	LocalFree(text);
	return ret;
}

static BOOL set_sd(const WCHAR *name, SECURITY_INFORMATION info, const char *text)
{
	PSECURITY_DESCRIPTOR sd;
	BOOL ret;

	if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(text, SDDL_REVISION_1, &sd, NULL))
		return FALSE;
	ret = SetFileSecurityW(path(name), info, sd);
	LocalFree(sd);
	return ret;
}

static BOOL set_dacl(const WCHAR *name, const char *text)
{
	return set_sd(name, DACL_SECURITY_INFORMATION, text);
}

#define CHECK_SD(name, info, want) do { \
	const char *got_ = get_sd(name, info); \
	CHECK(!strcmp(got_, want), "%s, not %s", got_, want); \
} while (0)

/* the error of opening a file */
static DWORD try_open(const WCHAR *name, DWORD access, DWORD flags)
{
	HANDLE file = CreateFileW(path(name), access, SHARE_ALL, NULL, OPEN_EXISTING, flags, NULL);

	if (file == INVALID_HANDLE_VALUE)
		return GetLastError();
	CloseHandle(file);
	return 0;
}

static DWORD try_create(const WCHAR *name, DWORD creation)
{
	HANDLE file = CreateFileW(path(name), GENERIC_WRITE, SHARE_ALL, NULL, creation, 0, NULL);

	if (file == INVALID_HANDLE_VALUE)
		return GetLastError();
	CloseHandle(file);
	return 0;
}

static BOOL set_privilege(const char *name, BOOL enable)
{
	TOKEN_PRIVILEGES privileges = { 1, {{{ 0 }, enable ? SE_PRIVILEGE_ENABLED : 0 }} };
	HANDLE token;
	BOOL ret;

	OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token);
	ret = LookupPrivilegeValueA(NULL, name, &privileges.Privileges[0].Luid) &&
		AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL) && !GetLastError();
	CloseHandle(token);
	return ret;
}

#define ROOT_DACL "D:(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;0x1301bf;;;AU)(A;OICI;0x1200a9;;;BU)"
#define DIR_DACL "D:AI(A;OICIID;FA;;;BA)(A;OICIID;FA;;;SY)(A;OICIID;0x1301bf;;;AU)(A;OICIID;0x1200a9;;;BU)"
#define FILE_DACL "D:AI(A;ID;FA;;;BA)(A;ID;FA;;;SY)(A;ID;0x1301bf;;;AU)(A;ID;0x1200a9;;;BU)"

/* whom the descriptors belong to, and what they allow */
static void test_descriptors(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa) };
	DWORD flags = 0, size, needed;
	char buffer[256], owner[300], sd[1024];
	BOOL defaulted;
	HANDLE file, token;
	PSID sid = NULL;

	CHECK(GetVolumeInformationW(root, NULL, 0, NULL, NULL, &flags, NULL, 0) && (flags & FILE_PERSISTENT_ACLS), "%#lx", flags);
	CHECK_SD(L"", OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, "O:BAG:SY" ROOT_DACL);

	/* new files inherit */
	CHECK(put(L"file", "contents", 8));
	CHECK_SD(L"file", DACL_SECURITY_INFORMATION, FILE_DACL);
	CHECK(CreateDirectoryW(path(L"dir"), NULL));
	CHECK_SD(L"dir", DACL_SECURITY_INFORMATION, DIR_DACL);
	CHECK(put(L"dir\\file", "contents", 8));
	CHECK_SD(L"dir\\file", DACL_SECURITY_INFORMATION, FILE_DACL);
	OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token);
	CHECK(GetTokenInformation(token, TokenOwner, buffer, sizeof(buffer), &size));
	CHECK(GetFileSecurityW(path(L"file"), OWNER_SECURITY_INFORMATION, sd, sizeof(sd), &size));
	CHECK(GetSecurityDescriptorOwner(sd, &sid, &defaulted) && sid && EqualSid(sid, ((TOKEN_OWNER *)buffer)->Owner));
	CloseHandle(token);
	strcpy(owner, get_sd(L"file", OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION));

	/* the size */
	size = 0;
	CHECK(!GetFileSecurityW(path(L"file"), DACL_SECURITY_INFORMATION, NULL, 0, &size) &&
	      GetLastError() == ERROR_INSUFFICIENT_BUFFER && size > 60 && size < sizeof(sd), "%lu %lu", GetLastError(), size);
	CHECK(!GetFileSecurityW(path(L"file"), DACL_SECURITY_INFORMATION, sd, size - 1, &needed) &&
	      GetLastError() == ERROR_INSUFFICIENT_BUFFER && needed == size, "%lu %lu", GetLastError(), needed);
	CHECK(GetFileSecurityW(path(L"file"), DACL_SECURITY_INFORMATION, sd, size, &needed));

	/* or have their own */
	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorA("D:P(A;;FA;;;WD)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL));
	file = CreateFileW(path(L"own"), GENERIC_WRITE, 0, &sa, CREATE_NEW, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	CloseHandle(file);
	CHECK_SD(L"own", DACL_SECURITY_INFORMATION, "D:PAI(A;;FA;;;WD)");
	CHECK(CreateDirectoryW(path(L"own dir"), &sa));
	CHECK_SD(L"own dir", DACL_SECURITY_INFORMATION, "D:PAI(A;;FA;;;WD)");
	file = CreateFileW(path(L"own"), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	CloseHandle(file);
	CHECK_SD(L"own", DACL_SECURITY_INFORMATION, "D:PAI(A;;FA;;;WD)");
	LocalFree(sa.lpSecurityDescriptor);

	/* change a part */
	SetFileAttributesW(path(L"file"), FILE_ATTRIBUTE_NORMAL);
	CHECK(set_dacl(L"file", "D:P(A;;FA;;;WD)(A;;FR;;;BU)"));
	CHECK_SD(L"file", DACL_SECURITY_INFORMATION, "D:P(A;;FA;;;WD)(A;;FR;;;BU)");
	CHECK_SD(L"file", OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION, owner);
	CHECK(GetFileAttributesW(path(L"file")) == FILE_ATTRIBUTE_ARCHIVE, "%#lx", GetFileAttributesW(path(L"file")));
	CHECK(set_sd(L"file", OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION, "O:BAG:BU"), "%lu", GetLastError());
	CHECK_SD(L"file", OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
		 "O:BAG:BUD:P(A;;FA;;;WD)(A;;FR;;;BU)");
	CHECK_SD(L"dir\\file", DACL_SECURITY_INFORMATION, FILE_DACL);

	/* streams have none, renaming and links keep it */
	CHECK(put(L"file:one", "stream", 6));
	CHECK_SD(L"file:one", DACL_SECURITY_INFORMATION, "D:P(A;;FA;;;WD)(A;;FR;;;BU)");
	CHECK(set_dacl(L"file:one", "D:P(A;;FA;;;WD)(A;;FW;;;BU)"));
	CHECK_SD(L"file", DACL_SECURITY_INFORMATION, "D:P(A;;FA;;;WD)(A;;FW;;;BU)");
	CHECK(MoveFileW(path(L"file"), path(L"dir\\moved")));
	CHECK(CreateHardLinkW(path(L"link"), path(L"dir\\moved"), NULL));
	CHECK_SD(L"link", DACL_SECURITY_INFORMATION, "D:P(A;;FA;;;WD)(A;;FW;;;BU)");

	remount();
	CHECK_SD(L"dir\\moved", OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
		 "O:BAG:BUD:P(A;;FA;;;WD)(A;;FW;;;BU)");
	CHECK_SD(L"dir\\file", DACL_SECURITY_INFORMATION, FILE_DACL);
	CHECK_SD(L"own dir", DACL_SECURITY_INFORMATION, "D:PAI(A;;FA;;;WD)");
	CHECK_SD(L"", DACL_SECURITY_INFORMATION, ROOT_DACL);
	CHECK(DeleteFileW(path(L"link")) && DeleteFileW(path(L"dir\\moved")) && DeleteFileW(path(L"dir\\file")));
	CHECK(DeleteFileW(path(L"own")) && RemoveDirectoryW(path(L"own dir")) && RemoveDirectoryW(path(L"dir")));
}

/* so many that they don't fit into one part of $Secure */
static void test_many_descriptors(void)
{
	static char text[24000];
	static union { SECURITY_DESCRIPTOR sd; char data[0x10000]; } sd;
	PSECURITY_DESCRIPTOR want;
	unsigned int i, j, bad = 0;
	WCHAR name[32];
	DWORD size;
	int pos;

	for (j = 0; j < 2; j++) {
		for (i = 0; i < 60; i++) {
			unsigned int k;

			wsprintfW(name, L"many%u", i);
			pos = sprintf(text, "D:P(A;;FA;;;WD)");
			for (k = 0; k < 250; k++)
				pos += sprintf(text + pos, "(A;;FR;;;S-1-5-21-%u-%u-%u-%u)", i, k, i * k, i + k);
			if (!j && !put(name, "x", 1))
				bad++;
			if (!j && !set_dacl(name, text))
				bad++;
			ConvertStringSecurityDescriptorToSecurityDescriptorA(text, SDDL_REVISION_1, &want, NULL);
			if (!GetFileSecurityW(path(name), DACL_SECURITY_INFORMATION, &sd, sizeof(sd), &size)) {
				bad++;
			} else {
				ACL *acl = NULL, *want_acl = NULL;
				BOOL present, defaulted;

				GetSecurityDescriptorDacl(&sd, &present, &acl, &defaulted);
				GetSecurityDescriptorDacl(want, &present, &want_acl, &defaulted);
				if (!acl || acl->AclSize != want_acl->AclSize || memcmp(acl, want_acl, acl->AclSize))
					bad++;
			}
			LocalFree(want);
		}
		CHECK(!bad, "%u of round %u", bad, j);
		if (!j)
			remount();
	}
	for (i = 0; i < 60; i++) {
		wsprintfW(name, L"many%u", i);
		CHECK(DeleteFileW(path(name)));
	}
}

/* what programs may do */
static void test_access(void)
{
	SID_IDENTIFIER_AUTHORITY nt = { SECURITY_NT_AUTHORITY };
	SID_AND_ATTRIBUTES admins = { 0 };
	HANDLE file, token, restricted = NULL, thread = NULL;
	char buffer[16];
	DWORD done;

	CHECK(put(L"file", "contents", 8));
	CHECK(CreateDirectoryW(path(L"dir"), NULL));

	/* some access rights are refused */
	CHECK(set_dacl(L"file", "D:P(D;;0x1;;;WD)(A;;FA;;;WD)"));
	CHECK(try_open(L"file", GENERIC_READ, 0) == ERROR_ACCESS_DENIED);
	CHECK(try_open(L"file", GENERIC_READ | GENERIC_WRITE, 0) == ERROR_ACCESS_DENIED);
	CHECK(try_open(L"file", GENERIC_ALL, 0) == ERROR_ACCESS_DENIED);
	CHECK(!try_open(L"file", GENERIC_WRITE, 0));
	CHECK(!try_open(L"file", FILE_READ_ATTRIBUTES, 0));
	CHECK(try_open(L"file:stream", GENERIC_READ, 0) == ERROR_FILE_NOT_FOUND);
	CHECK(put(L"file:stream", "one", 3));
	CHECK(try_open(L"file:stream", GENERIC_READ, 0) == ERROR_ACCESS_DENIED);

	/* what is possible */
	file = CreateFileW(path(L"file"), MAXIMUM_ALLOWED, SHARE_ALL, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	SetLastError(0);
	CHECK(!ReadFile(file, buffer, 4, &done, NULL) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
	CHECK(WriteFile(file, "CON", 3, &done, NULL) && done == 3);
	CHECK(GetFileSize(file, NULL) == 8);
	CloseHandle(file);
	CHECK(try_open(L"file", MAXIMUM_ALLOWED | GENERIC_READ, 0) == ERROR_ACCESS_DENIED);
	CHECK(set_dacl(L"file", "D:P(A;;0x120089;;;WD)"));
	CHECK(has(L"file", "CONtents", 8));
	CHECK(try_open(L"file", GENERIC_WRITE, 0) == ERROR_ACCESS_DENIED);
	CHECK(try_create(L"file", CREATE_ALWAYS) == ERROR_ACCESS_DENIED);
	CHECK(try_create(L"file", TRUNCATE_EXISTING) == ERROR_ACCESS_DENIED);
	CHECK(try_create(L"file:other", CREATE_NEW) == ERROR_ACCESS_DENIED);
	CHECK(!SetFileAttributesW(path(L"file"), FILE_ATTRIBUTE_HIDDEN) && GetLastError() == ERROR_ACCESS_DENIED);
	file = CreateFileW(path(L"file"), MAXIMUM_ALLOWED, SHARE_ALL, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	CHECK(ReadFile(file, buffer, 4, &done, NULL) && done == 4);
	SetLastError(0);
	CHECK(!WriteFile(file, "CON", 3, &done, NULL) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
	CloseHandle(file);

	/* the owner can always change it */
	CHECK(set_dacl(L"file", "D:P"));
	CHECK_SD(L"file", DACL_SECURITY_INFORMATION, "D:P");
	CHECK(try_open(L"file", GENERIC_READ, 0) == ERROR_ACCESS_DENIED);
	CHECK(try_open(L"file", SYNCHRONIZE, 0) == ERROR_ACCESS_DENIED);
	CHECK(exists(L"file"));

	/* the privileges for backups */
	CHECK(try_open(L"file", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS) == ERROR_ACCESS_DENIED);
	CHECK(set_privilege("SeBackupPrivilege", TRUE));
	CHECK(!try_open(L"file", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS));
	CHECK(try_open(L"file", GENERIC_READ, 0) == ERROR_ACCESS_DENIED);
	CHECK(try_open(L"file", GENERIC_WRITE, FILE_FLAG_BACKUP_SEMANTICS) == ERROR_ACCESS_DENIED);
	CHECK(set_privilege("SeBackupPrivilege", FALSE));
	CHECK(set_privilege("SeRestorePrivilege", TRUE));
	CHECK(!try_open(L"file", GENERIC_WRITE, FILE_FLAG_BACKUP_SEMANTICS));
	CHECK(try_open(L"file", GENERIC_WRITE, 0) == ERROR_ACCESS_DENIED);
	CHECK(set_privilege("SeRestorePrivilege", FALSE));

	/* audits need another one */
	CHECK(try_open(L"dir", ACCESS_SYSTEM_SECURITY, FILE_FLAG_BACKUP_SEMANTICS) == ERROR_PRIVILEGE_NOT_HELD, "%lu", GetLastError());
	CHECK(set_privilege("SeSecurityPrivilege", TRUE));
	CHECK(set_sd(L"dir", SACL_SECURITY_INFORMATION, "S:(AU;OICIFA;FA;;;WD)"), "%lu", GetLastError());
	CHECK_SD(L"dir", SACL_SECURITY_INFORMATION, "S:(AU;OICIFA;FA;;;WD)");
	CHECK_SD(L"dir", DACL_SECURITY_INFORMATION, DIR_DACL);
	CHECK(set_privilege("SeSecurityPrivilege", FALSE));

	/* delete a file, because of the file or of the directory */
	CHECK(put(L"dir\\one", "1", 1) && put(L"dir\\two", "2", 1) && put(L"dir\\three", "3", 1) && put(L"dir\\four", "4", 1));
	CHECK(set_dacl(L"dir\\one", "D:P(D;;SD;;;WD)(A;;FA;;;WD)"));
	CHECK(set_dacl(L"dir\\two", "D:P(D;;SD;;;WD)(A;;FA;;;WD)"));
	CHECK(DeleteFileW(path(L"dir\\one")));
	CHECK(set_dacl(L"dir", "D:P(D;;0x40;;;WD)(A;;FA;;;WD)"));
	CHECK(!DeleteFileW(path(L"dir\\two")) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
	CHECK(!MoveFileW(path(L"dir\\two"), path(L"dir\\new")) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
	CHECK(DeleteFileW(path(L"dir\\three")));
	CHECK(!MoveFileExW(path(L"dir\\four"), path(L"dir\\two"), MOVEFILE_REPLACE_EXISTING) &&
	      GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
	CHECK(has(L"dir\\two", "2", 1) && has(L"dir\\four", "4", 1));
	CHECK(set_dacl(L"dir\\two", "D:P(A;;FA;;;WD)"));
	CHECK(MoveFileExW(path(L"dir\\four"), path(L"dir\\two"), MOVEFILE_REPLACE_EXISTING));
	CHECK(has(L"dir\\two", "4", 1) && !exists(L"dir\\four"));

	/* new files and directories */
	CHECK(set_dacl(L"dir", "D:P(D;;0x2;;;WD)(A;;FA;;;WD)"));
	CHECK(try_create(L"dir\\new", CREATE_NEW) == ERROR_ACCESS_DENIED);
	CHECK(!try_create(L"dir\\two", CREATE_ALWAYS));
	CHECK(CreateDirectoryW(path(L"dir\\sub"), NULL));
	CHECK(!MoveFileW(path(L"file"), path(L"dir\\file")) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
	CHECK(set_dacl(L"dir", "D:P(D;;0x4;;;WD)(A;;FA;;;WD)"));
	CHECK(!try_create(L"dir\\new", CREATE_NEW));
	CHECK(!CreateDirectoryW(path(L"dir\\sub2"), NULL) && GetLastError() == ERROR_ACCESS_DENIED);

	/* one can go through a directory that can't be listed */
	CHECK(set_dacl(L"dir", "D:P(D;;0x21;;;WD)(A;;FA;;;WD)"));
	file = FindFirstFileW(path(L"dir\\*"), &(WIN32_FIND_DATAW){0});
	CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
	CHECK(!try_open(L"dir\\two", GENERIC_READ, 0));

	/* somebody who isn't an administrator */
	CHECK(AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins.Sid));
	OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &token);
	CHECK(CreateRestrictedToken(token, DISABLE_MAX_PRIVILEGE, 1, &admins, 0, NULL, 0, NULL, &restricted), "%lu", GetLastError());
	CHECK(DuplicateTokenEx(restricted, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenImpersonation, &thread));
	CHECK(!set_sd(L"file", OWNER_SECURITY_INFORMATION, "O:BA") && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(set_privilege("SeTakeOwnershipPrivilege", TRUE));
	CHECK(set_sd(L"file", OWNER_SECURITY_INFORMATION, "O:BA"), "%lu", GetLastError());
	CHECK(set_privilege("SeTakeOwnershipPrivilege", FALSE));
	CHECK_SD(L"file", OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, "O:BAD:P");
	CHECK(set_dacl(L"file", "D:P(A;;FA;;;BA)(A;;0x120089;;;BU)"));
	CHECK(set_dacl(L"dir\\new", "D:P(A;;FA;;;BA)") && set_dacl(L"dir", "D:P(A;;FA;;;BA)"));
	CHECK(!try_open(L"file", GENERIC_ALL, 0));
	CHECK(SetThreadToken(NULL, thread), "%lu", GetLastError());
	CHECK(try_open(L"file", GENERIC_WRITE, 0) == ERROR_ACCESS_DENIED);
	CHECK(try_open(L"file", GENERIC_ALL, 0) == ERROR_ACCESS_DENIED);
	CHECK(!set_dacl(L"file", "D:P(A;;FA;;;WD)") && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(try_create(L"dir\\by user", CREATE_NEW) == ERROR_ACCESS_DENIED);
	CHECK(!DeleteFileW(path(L"dir\\new")) && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(!try_create(L"by user", CREATE_NEW));
	CHECK(SetThreadToken(NULL, NULL));
	CHECK(!try_open(L"file", GENERIC_ALL, 0));
	CloseHandle(thread);
	CloseHandle(restricted);
	CloseHandle(token);
	FreeSid(admins.Sid);

	remount();
	CHECK(set_dacl(L"file", "D:P(D;;0x1;;;WD)(A;;FA;;;WD)"));
	remount();
	CHECK(try_open(L"file", GENERIC_READ, 0) == ERROR_ACCESS_DENIED && !try_open(L"file", GENERIC_WRITE, 0));
	CHECK(DeleteFileW(path(L"by user")) && DeleteFileW(path(L"file")));
	CHECK(DeleteFileW(path(L"dir\\two")) && DeleteFileW(path(L"dir\\new")));
	CHECK(RemoveDirectoryW(path(L"dir\\sub")) && RemoveDirectoryW(path(L"dir")));
}

/* let another program use the disk */
#ifndef FSCTL_GET_EXTERNAL_BACKING
#define FSCTL_GET_EXTERNAL_BACKING CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 196, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define FSCTL_DELETE_EXTERNAL_BACKING CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 197, METHOD_BUFFERED, FILE_SPECIAL_ACCESS)
#endif
#ifndef ERROR_OBJECT_NOT_EXTERNALLY_BACKED
#define ERROR_OBJECT_NOT_EXTERNALLY_BACKED 342
#endif

static HRESULT (WINAPI *pWofIsExternalFile)(const WCHAR *, BOOL *, ULONG *, void *, ULONG *);

/* what the files in packed.h contain */
static void packed_contents(char *data, DWORD size)
{
	char line[80];
	DWORD pos = 0, i, len;

	for (i = 0; pos < size; i++) {
		int values[] = { i * 1000, -(int)i, -1 };

		len = sprintf(line, "line %lu of a file that takes less space\r\n", i / 5 * i % 1000);
		if (i % 16 == 5) {	/* like calls in programs */
			for (DWORD k = 0; k < 3; k++) {
				line[len++] = (char)0xe8;
				memcpy(line + len, &values[k], k == 2 ? 3 : 4);
				len += k == 2 ? 3 : 4;
			}
		}
		if (len > size - pos)
			len = size - pos;
		memcpy(data + pos, line, len);
		pos += len;
	}
}

static DWORD decode(const char *text, BYTE *data)
{
	static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	DWORD bits = 0, count = 0, size = 0;

	for (; *text && *text != '='; text++) {
		bits = bits << 6 | (strchr(digits, *text) - digits);
		if ((count += 6) >= 8)
			data[size++] = bits >> (count -= 8);
	}
	return size;
}

/*
 * Only Windows can create such files, so this creates something that looks nearly the same:
 * a sparse file with nothing in it, a stream, and a reparse point. fake_packed() does the rest.
 */
static void make_packed(const WCHAR *name, DWORD provider, DWORD algorithm, DWORD size, const void *data, DWORD data_size)
{
	struct {
		DWORD tag;
		WORD size, reserved;
		DWORD version, provider, file_version, algorithm, flags;
	} reparse = { 0x80000018, 20, 0, 1, provider, 1, algorithm, 0 };
	WCHAR stream[64];
	HANDLE file = open_file(name, GENERIC_READ | GENERIC_WRITE, 0, CREATE_NEW);

	CHECK(file != INVALID_HANDLE_VALUE, "%ls", name);
	CHECK(control(file, FSCTL_SET_SPARSE, NULL, 0, NULL, 0));
	CHECK(SetFilePointer(file, size, NULL, FILE_BEGIN) == size && SetEndOfFile(file));
	swprintf(stream, 64, L"%ls:WofCompressedDatX", name);
	CHECK(put(stream, data, data_size));
	CHECK(control(file, FSCTL_SET_REPARSE_POINT, &reparse, sizeof(reparse), NULL, 0), "%lu", GetLastError());
	CloseHandle(file);
}

static void fake_packed(void)
{
	static const WCHAR old_name[] = L"WofCompressedDatX", new_name[] = L"WofCompressedData";
	static const DWORD old_tag = 0x80000018, new_tag = 0x80000017;
	BYTE *data = malloc(0x100000);
	HANDLE raw = open_raw(GENERIC_READ | GENERIC_WRITE);
	LARGE_INTEGER pos = { .QuadPart = 0 };
	DWORD size, done, i, k, names = 0, tags = 0;

	CHECK(control(raw, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0));
	while (ReadFile(raw, data, 0x100000, &size, NULL) && size) {
		BOOL changed = FALSE;

		for (i = 0; i < size; i += 512) {
			if (memcmp(data + i, "FILE", 4) && memcmp(data + i, "INDX", 4))
				continue;
			for (k = i + 48; k < i + (data[i] == 'F' ? 1024 : 4096) && k + sizeof(old_name) < size; k++) {
				if (!memcmp(data + k, old_name, sizeof(old_name) - 2)) {
					memcpy(data + k, new_name, sizeof(new_name) - 2);
					names++;
				} else if (!memcmp(data + k, &old_tag, 4)) {
					memcpy(data + k, &new_tag, 4);
					tags++;
				} else {
					continue;
				}
				changed = TRUE;
			}
		}
		if (changed) {
			CHECK(SetFilePointerEx(raw, pos, NULL, FILE_BEGIN));
			CHECK(WriteFile(raw, data, size, &done, NULL) && done == size, "%lu", GetLastError());
		}
		pos.QuadPart += size;
	}
	CHECK(names && tags >= 4 * names, "%lu %lu", names, tags);
	CHECK(control(raw, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0));
	CloseHandle(raw);
	free(data);
}

/* the algorithm, or -1 */
static int packed_with(const WCHAR *name)
{
	HANDLE file = open_file(name, GENERIC_READ, SHARE_ALL, OPEN_EXISTING);
	DWORD info[5] = { 0 }, done = 0;

	CHECK(file != INVALID_HANDLE_VALUE, "%ls %lu", name, GetLastError());
	if (!DeviceIoControl(file, FSCTL_GET_EXTERNAL_BACKING, NULL, 0, info, sizeof(info), &done, NULL)) {
		CHECK(GetLastError() == ERROR_OBJECT_NOT_EXTERNALLY_BACKED, "%lu", GetLastError());
		CloseHandle(file);
		return -1;
	}
	CHECK(done == sizeof(info) && info[0] == 1 && info[1] == 2 && info[2] == 1 && !info[4], "%lu", done);
	CloseHandle(file);
	return info[3];
}

static void test_packed(void)
{
	BYTE *data = malloc(0x10000), *contents = malloc(0x20000), *copy = malloc(0x20000), *program;
	DWORD i, k, size, done, chunk, count, table, high, info[2], program_size;
	char output[256], line[MAX_PATH];
	WCHAR name[32], stream[64];
	ULONG provider, length;
	WIN32_FIND_DATAW find;
	LARGE_INTEGER pos;
	HANDLE file, map;
	BOOL external;
	void *view;

	pWofIsExternalFile = (void *)GetProcAddress(LoadLibraryA("wofutil.dll"), "WofIsExternalFile");
	CHECK(pWofIsExternalFile != NULL);

	for (i = 0; i < 4; i++) {
		size = decode(packed_files[i].data, data);
		CHECK(size == packed_files[i].packed, "%lu", size);
		swprintf(name, 32, L"packed%lu", i);
		make_packed(name, 2, packed_files[i].algorithm, packed_files[i].size, data, size);
	}
	/* the first part isn't compressed, the last one is damaged */
	size = decode(packed_files[0].data, data);
	packed_contents((char *)contents, packed_files[0].size);
	memcpy(copy, data, 8);
	*(DWORD *)copy += 0x1000 - *(DWORD *)data;
	*(DWORD *)(copy + 4) += 0x1000 - *(DWORD *)data;
	memcpy(copy + 8, contents, 0x1000);
	memcpy(copy + 0x1008, data + 8 + *(DWORD *)data, size - 8 - *(DWORD *)data);
	done = size + 0x1000 - *(DWORD *)data;
	make_packed(L"stored", 2, 0, packed_files[0].size, copy, done);
	memset(copy + 8 + *(DWORD *)(copy + 4), 0x11, 256);
	make_packed(L"damaged", 2, 0, packed_files[0].size, copy, done);
	make_packed(L"wim", 1, 0, packed_files[0].size, copy, done);
	/* a program; nothing of it is really compressed, except for the zeros at its end */
	file = CreateFileA(self, GENERIC_READ, SHARE_ALL, NULL, OPEN_EXISTING, 0, NULL);
	program_size = GetFileSize(file, NULL);
	chunk = 0x2000;
	count = (program_size + chunk - 1) / chunk;
	table = (count - 1) * sizeof(DWORD);
	program = malloc(table + program_size);
	for (i = 1; i < count; i++)
		((DWORD *)program)[i - 1] = i * chunk;
	CHECK(ReadFile(file, program + table, program_size, &done, NULL) && done == program_size);
	CloseHandle(file);
	make_packed(L"packed.exe", 2, 2, program_size, program, table + program_size);
	fake_packed();

	for (i = 0; i < 5; i++) {
		swprintf(name, 32, i < 4 ? L"packed%lu" : L"stored", i);
		k = i % 4;
		size = packed_files[k].size;
		packed_contents((char *)contents, size);
		CHECK(packed_with(name) == packed_files[k].algorithm, "%ls", name);
		CHECK(has(name, contents, size), "%ls", name);

		/* nobody sees how it is stored */
		CHECK(GetFileAttributesW(path(name)) == FILE_ATTRIBUTE_ARCHIVE, "%#lx", GetFileAttributesW(path(name)));
		file = FindFirstFileW(path(name), &find);
		CHECK(file != INVALID_HANDLE_VALUE && find.dwFileAttributes == FILE_ATTRIBUTE_ARCHIVE && find.nFileSizeLow == size,
		      "%#lx %lu", find.dwFileAttributes, find.nFileSizeLow);
		FindClose(file);
		sprintf(line, "::$DATA=%lu ", size);
		CHECK_STREAMS(name, line);
		swprintf(stream, 64, L"%ls:WofCompressedData", name);
		CHECK(!has(stream, data, 0) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
		CHECK(!put(stream, data, 1) && GetLastError() == ERROR_ACCESS_DENIED, "%lu", GetLastError());
		SetLastError(0);
		done = GetCompressedFileSizeW(path(name), &high);
		CHECK(done && done < size && !high, "%lu", done);

		file = open_file(name, GENERIC_READ, SHARE_ALL, OPEN_EXISTING);
		CHECK(!control(file, FSCTL_GET_REPARSE_POINT, NULL, 0, copy, 0x4000) && GetLastError() == ERROR_NOT_A_REPARSE_POINT,
		      "%lu", GetLastError());
		for (k = 0; k < 40; k++) {
			pos.QuadPart = k * 7919 % size;
			high = 1 + k * k * 11 % (size - pos.QuadPart);
			SetFilePointerEx(file, pos, NULL, FILE_BEGIN);
			CHECK(ReadFile(file, copy, high, &done, NULL) && done == high && !memcmp(copy, contents + pos.QuadPart, high),
			      "%ls: %lu at %lld", name, high, pos.QuadPart);
		}
		map = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
		view = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
		CHECK(view && !memcmp(view, contents, size));
		UnmapViewOfFile(view);
		CloseHandle(map);
		CloseHandle(file);

		external = 2;
		provider = 7;
		length = sizeof(info);
		CHECK(!pWofIsExternalFile(path(name), &external, &provider, info, &length));
		CHECK(external == TRUE && provider == 2 && length == sizeof(info) && info[0] == packed_files[i % 4].algorithm && !info[1],
		      "%d %lu %lu %lu", external, provider, length, info[0]);
		length = 1;
		CHECK(!pWofIsExternalFile(path(name), NULL, NULL, info, &length) && length == sizeof(info), "%lu", length);
	}

	/* what can't be read */
	CHECK(packed_with(L"damaged") == 0);
	size = packed_files[0].size;
	packed_contents((char *)contents, size);
	file = open_file(L"damaged", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	CHECK(ReadFile(file, copy, 0x1000, &done, NULL) && done == 0x1000 && !memcmp(copy, contents, done), "%lu", GetLastError());
	pos.QuadPart = 0x2000;
	SetFilePointerEx(file, pos, NULL, FILE_BEGIN);
	CHECK(!ReadFile(file, copy, 100, &done, NULL) && GetLastError() == ERROR_FILE_CORRUPT, "%lu", GetLastError());
	CHECK(!control(file, FSCTL_DELETE_EXTERNAL_BACKING, NULL, 0, NULL, 0) && GetLastError() == ERROR_FILE_CORRUPT, "%lu", GetLastError());
	CloseHandle(file);
	CHECK(packed_with(L"damaged") == 0);
	CHECK(put(L"damaged", "new", 3) && has(L"damaged", "new", 3) && packed_with(L"damaged") == -1);
	file = open_file(L"wim", GENERIC_READ, SHARE_ALL, OPEN_EXISTING);
	CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_CANT_ACCESS_FILE, "%lu", GetLastError());

	/* programs */
	CHECK(packed_with(L"packed.exe") == 2);
	sprintf(line, "%lc:\\packed.exe --hello", drive[0]);
	CHECK(run(line, output, sizeof(output)) == 5 && !strncmp(output, "hello", 5), "%s", output);
	CHECK(packed_with(L"packed.exe") == 2);

	/* whoever changes something gets a normal file */
	CHECK(put(L"normal", "abc", 3) && packed_with(L"normal") == -1);
	external = 2;
	provider = length = 7;
	CHECK(!pWofIsExternalFile(path(L"normal"), &external, &provider, NULL, &length) && !external && !provider);
	CHECK(pWofIsExternalFile(path(L"nothing"), &external, NULL, NULL, NULL) == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
	file = open_file(L"normal", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	CHECK(!control(file, FSCTL_DELETE_EXTERNAL_BACKING, NULL, 0, NULL, 0) && GetLastError() == ERROR_OBJECT_NOT_EXTERNALLY_BACKED);
	CloseHandle(file);

	CHECK(SetFileAttributesW(path(L"packed0"), FILE_ATTRIBUTE_READONLY) && packed_with(L"packed0") == 0);
	CHECK(SetFileAttributesW(path(L"packed0"), FILE_ATTRIBUTE_NORMAL) && packed_with(L"packed0") == 0);
	CHECK(put(L"packed0:more", "stream", 6) && packed_with(L"packed0") == 0);
	CHECK(CopyFileW(path(L"packed0"), path(L"copy"), TRUE) && packed_with(L"copy") == -1);
	CHECK(has(L"copy", contents, size));
	CHECK(MoveFileW(path(L"packed0"), path(L"moved")) && packed_with(L"moved") == 0);
	file = open_file(L"moved", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	CHECK(ReadFile(file, copy, 6000, &done, NULL) && done == 6000);
	CHECK(WriteFile(file, "changed", 7, &done, NULL) && done == 7);
	CloseHandle(file);
	memcpy(contents + 6000, "changed", 7);
	CHECK(packed_with(L"moved") == -1 && has(L"moved", contents, size));
	sprintf(line, "::$DATA=%lu :more:$DATA=6 ", size);
	CHECK_STREAMS(L"moved", line);
	CHECK(GetFileAttributesW(path(L"moved")) == FILE_ATTRIBUTE_ARCHIVE, "%#lx", GetFileAttributesW(path(L"moved")));
	CHECK(GetCompressedFileSizeW(path(L"moved"), NULL) >= size);

	size = packed_files[1].size;
	packed_contents((char *)contents, size);
	file = open_file(L"packed1", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	CHECK(control(file, FSCTL_DELETE_EXTERNAL_BACKING, NULL, 0, NULL, 0), "%lu", GetLastError());
	CloseHandle(file);
	CHECK(packed_with(L"packed1") == -1 && has(L"packed1", contents, size));

	packed_contents((char *)contents, packed_files[2].size);
	file = open_file(L"packed2", GENERIC_READ | GENERIC_WRITE, SHARE_ALL, OPEN_EXISTING);
	CHECK(SetFilePointer(file, 9000, NULL, FILE_BEGIN) == 9000 && SetEndOfFile(file));
	CloseHandle(file);
	CHECK(packed_with(L"packed2") == -1 && has(L"packed2", contents, 9000));
	CHECK(put(L"packed3", "", 0) && packed_with(L"packed3") == -1 && has(L"packed3", "", 0));
	CHECK_STREAMS(L"packed3", "::$DATA=0 ");
	CHECK(DeleteFileW(path(L"stored")) && !exists(L"stored"));

	remount();
	CHECK(has(L"packed1", contents, 0) == FALSE && has(L"packed2", contents, 9000) && has(L"packed3", "", 0));
	packed_contents((char *)contents, size);
	CHECK(packed_with(L"packed1") == -1 && has(L"packed1", contents, size));
	CHECK(packed_with(L"packed.exe") == 2 && has(L"packed.exe", program + table, program_size));
	free(program);
	free(copy);
	free(contents);
	free(data);
}

static int run_command(const char *load, const char *command, const char *save)
{
	static char output[65536], line[2048];
	const char *var = strstr(command, "%1");
	char *buffer = VirtualAlloc(NULL, 0x100000, MEM_COMMIT, PAGE_READWRITE);
	HANDLE disk, file;
	DWORD done, size;
	ULONGLONG total = 0;
	int ret;

	if (load) {
		disk = open_raw(GENERIC_READ | GENERIC_WRITE);
		file = CreateFileA(load, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(disk != INVALID_HANDLE_VALUE && file != INVALID_HANDLE_VALUE, "%s", load);
		CHECK(control(disk, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0));
		while (ReadFile(file, buffer, 0x100000, &size, NULL) && size)
			CHECK(WriteFile(disk, buffer, size, &done, NULL) && done == size);
		CHECK(control(disk, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0));
		CloseHandle(file);
		CloseHandle(disk);
	}
	if (var)
		snprintf(line, sizeof(line), "%.*s%lc:%s", (int)(var - command), command, drive[0], var + 2);
	else
		snprintf(line, sizeof(line), "%s", command);
	ret = run(line, output, sizeof(output));
	printf("%s", output);
	CHECK(!ret, "%s ends with %d", line, ret);

	disk = open_raw(GENERIC_READ | GENERIC_WRITE);
	CHECK(disk != INVALID_HANDLE_VALUE);
	CHECK(control(disk, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0));
	CHECK(control(disk, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0));
	if (save) {
		file = CreateFileA(save, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
		CHECK(file != INVALID_HANDLE_VALUE, "%s", save);
		/* most file systems want nothing to do with it anymore */
		if (!ReadFile(disk, buffer, 0x1000, &size, NULL)) {
			CloseHandle(disk);
			disk = open_raw(GENERIC_READ);
			CHECK(control(disk, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0));
		}
		/* WinBtrfs doesn't move the position of the file */
		for (; total < (ULONGLONG)megabytes << 20; total += size) {
			OVERLAPPED ov = { .Offset = (DWORD)total, .OffsetHigh = total >> 32 };

			if (!ReadFile(disk, buffer, 0x100000, &size, &ov) || !size)
				break;
			CHECK(WriteFile(file, buffer, size, &done, NULL) && done == size);
		}
		CloseHandle(file);
		CHECK(total == (ULONGLONG)megabytes << 20, "%llu bytes", total);
	}
	CloseHandle(disk);
	return ret;
}

static int wanted_fs(const char *fs)
{
	int i;

	for (i = 0; i < only_count; i++)
		if (!stricmp(only[i], fs))
			return 1;
	return !only_count;
}

int main(int argc, char **argv)
{
	HMODULE fmifs = LoadLibraryA("fmifs.dll");
	const char *load = NULL, *command = NULL, *save = NULL;
	SERVICE_STATUS status;
	int i;

	if (argc == 2 && !strcmp(argv[1], "--hello")) {	/* for test_packed() */
		printf("hello\n");
		return 5;
	}
	GetModuleFileNameA(NULL, self, sizeof(self));
	strcpy(directory, self);
	strrchr(directory, '\\')[1] = 0;
	for (i = 1; i < argc; i++) {
		if (atoi(argv[i]))
			megabytes = atoi(argv[i]);
		else if (!strcmp(argv[i], "--load") && i + 1 < argc)
			load = argv[++i];
		else if (!strcmp(argv[i], "--run") && i + 1 < argc)
			command = argv[++i];
		else if (!strcmp(argv[i], "--save") && i + 1 < argc)
			save = argv[++i];
		else if (only_count < 8)
			only[only_count++] = argv[i];
	}
	CHECK(fmifs != NULL);
	pFormatEx = (void *)GetProcAddress(fmifs, "FormatEx");
	pSetLabel = (void *)GetProcAddress(fmifs, "SetLabel");
	pChkdsk = (void *)GetProcAddress(fmifs, "Chkdsk");
	pQueryAvailableFileSystemFormat = (void *)GetProcAddress(fmifs, "QueryAvailableFileSystemFormat");
	if (!pFormatEx || !pSetLabel || !pQueryAvailableFileSystemFormat || !start_driver())
		return finish("disks") + 1;
	CHECK(choose_letter());
	load_ntdll();

	if (command) {
		run_command(load, command, save);
		goto done;
	}
	RUN(test_raw);
	RUN(test_refusals);
	RUN(test_unix_drives);
	if (wanted_fs("fat"))
		test_format("FAT", "", "/a:4096");
	if (wanted_fs("fat32"))
		test_format("FAT32", "/q", "/a:512");
	if (wanted_fs("exfat"))
		test_format("exFAT", "/q", "");
	if (wanted_fs("ntfs"))
		test_format("NTFS", "/q", "/a:1024");
	if (!only_count) {
		RUN(test_contents);
		RUN(test_busy);
		RUN(test_mount);
		RUN(test_many);
		CHECK(!format_packets(L"NTFS", L"Test", TRUE, 0) && success == 1);
		RUN(test_mount);
		RUN(test_many);
	}
	for (i = 0; i < 4; i++) {
		static const WCHAR *names[] = { L"FAT", L"FAT32", L"exFAT", L"NTFS" };
		char name[8];

		sprintf(name, "%ls", names[i]);
		if (!wanted_fs(name) || format_packets(names[i], L"", TRUE, 0))
			continue;	/* the disk has the wrong size for it */
		RUN(test_label);
		RUN(test_check);
		RUN(test_check_folders);
		RUN(test_idle);
		RUN(test_slow_disk);
		RUN(test_errors);
	}
	if (wanted_fs("ntfs")) {
		CHECK(!format_packets(L"NTFS", L"Test", TRUE, 0) && success == 1);
		RUN(test_streams);
		RUN(test_ids);
		RUN(test_eas);
		RUN(test_descriptors);
		RUN(test_many_descriptors);
		RUN(test_access);
		CHECK(!format_packets(L"NTFS", L"Test", TRUE, 0) && success == 1);
		RUN(test_packed);
	}
done:
	CHECK(DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE, drive, L"\\Device\\LswDisk"));
	CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status));
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	return finish("disks");
}
