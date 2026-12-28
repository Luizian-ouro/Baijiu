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
#include <winioctl.h>
#include <winsvc.h>

typedef BOOLEAN (WINAPI *callback_fn)(ULONG type, ULONG size, void *data);
enum { PERCENT, REPORT, BAD_FS = 3, WRITE_PROTECTED = 7, CANT_LOCK, FINISHED = 11, BAD_LABEL, TOO_SMALL_CLUSTER = 16,
	TOO_BIG_CLUSTER, TOO_SMALL };

static void (WINAPI *pFormatEx)(WCHAR *, MEDIA_TYPE, WCHAR *, WCHAR *, BOOLEAN, ULONG, callback_fn);
static BOOL (WINAPI *pSetLabel)(WCHAR *, WCHAR *);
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
	si.hStdOutput = si.hStdError = write;
	if (!CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		CHECK(0, "%s", command);
		CloseHandle(read);
		CloseHandle(write);
		return -1;
	}
	CloseHandle(write);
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

/* let another program use the disk */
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

static int wanted(const char *fs)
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
	pQueryAvailableFileSystemFormat = (void *)GetProcAddress(fmifs, "QueryAvailableFileSystemFormat");
	if (!pFormatEx || !pSetLabel || !pQueryAvailableFileSystemFormat || !start_driver())
		return finish("disks") + 1;
	CHECK(choose_letter());

	if (command) {
		run_command(load, command, save);
		goto done;
	}
	RUN(test_raw);
	RUN(test_refusals);
	if (wanted("fat"))
		test_format("FAT", "", "/a:4096");
	if (wanted("fat32"))
		test_format("FAT32", "/q", "/a:512");
	if (wanted("exfat"))
		test_format("exFAT", "/q", "");
	if (wanted("ntfs"))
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
done:
	CHECK(DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE, drive, L"\\Device\\LswDisk"));
	CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status));
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	return finish("disks");
}
