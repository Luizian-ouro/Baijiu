/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Registry: what one program changes, others have to see at once and in one piece. */
#include "wintest.h"
#include <winreg.h>
#include <wchar.h>

#define ROOT L"Software\\lsw-regstore"
#define KEY_GONE ((NTSTATUS)0xc000017c)
#define BAD_HANDLE ((NTSTATUS)0xc0000008)
#define DENIED ((NTSTATUS)0xc0000022)

struct value_info {
	ULONG title, type, len;
	BYTE data[4096];
};

struct value_full {
	ULONG title, type, offset, len, name_len;
	WCHAR name[2100];
};

struct key_node {
	LARGE_INTEGER time;
	ULONG title, class_offset, class_len, name_len;
	WCHAR name[512];
};

NTSTATUS NTAPI NtQueryValueKey(HANDLE, UNICODE_STRING *, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtEnumerateValueKey(HANDLE, ULONG, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtEnumerateKey(HANDLE, ULONG, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtQueryKey(HANDLE, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtSetValueKey(HANDLE, UNICODE_STRING *, ULONG, ULONG, const void *, ULONG);
NTSTATUS NTAPI NtDeleteValueKey(HANDLE, UNICODE_STRING *);

static HKEY root;
static char self[MAX_PATH];
static LONG stop;

static UNICODE_STRING str(const WCHAR *s)
{
	UNICODE_STRING ret = { wcslen(s) * 2, wcslen(s) * 2 + 2, (WCHAR *)s };
	return ret;
}

static HANDLE start_child(const char *args)
{
	PROCESS_INFORMATION process = { 0 };
	STARTUPINFOA startup = { sizeof(startup) };
	char cmd[MAX_PATH + 100];

	sprintf(cmd, "\"%s\" %s", self, args);
	CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process));
	CloseHandle(process.hThread);
	return process.hProcess;
}

static void end_child(HANDLE process)
{
	DWORD code = ~0u;

	CHECK(WaitForSingleObject(process, 60000) == WAIT_OBJECT_0);
	CHECK(GetExitCodeProcess(process, &code) && !code, "%lu", code);
	CloseHandle(process);
}

static DWORD get_dword(HKEY key, const WCHAR *name)
{
	DWORD value = ~0u, size = sizeof(value);

	return RegQueryValueExW(key, name, NULL, NULL, (BYTE *)&value, &size) ? ~0u : value;
}

static void set_dword(HKEY key, const WCHAR *name, DWORD value)
{
	LONG ret = RegSetValueExW(key, name, 0, REG_DWORD, (BYTE *)&value, sizeof(value));
	CHECK(!ret, "%ld", ret);
}

/* two programs count together */

#define ROUNDS 3000

static HANDLE turns[2];

static int count(int who)
{
	int i, errors = 0;
	HKEY key;

	if (RegCreateKeyExW(HKEY_CURRENT_USER, ROOT L"\\count", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, NULL))
		return 1;
	for (i = who; i < ROUNDS; i += 2) {
		if (WaitForSingleObject(turns[who], 10000))
			return 2;
		if (get_dword(key, L"n") != i)
			errors++;
		set_dword(key, L"n", i + 1);
		SetEvent(turns[!who]);
	}
	RegCloseKey(key);
	return errors ? 3 : 0;
}

static void test_count(void)
{
	HANDLE process;
	HKEY key;

	CHECK(!RegCreateKeyW(root, L"count", &key));
	set_dword(key, L"n", 0);
	process = start_child("count");
	SetEvent(turns[0]);
	CHECK(count(0) == 0);
	end_child(process);
	CHECK(get_dword(key, L"n") == ROUNDS);
	RegCloseKey(key);
}

/* nobody may see half of a change */

static NTSTATUS check_data(HKEY key)
{
	UNICODE_STRING name = str(L"data");
	struct value_info info;
	NTSTATUS status;
	ULONG size, i;

	status = NtQueryValueKey(key, &name, 2, &info, sizeof(info), &size);
	if (status)
		return status;
	if (info.type != REG_BINARY || info.len != size - 12)
		return 1;
	for (i = 0; i < info.len; i++)
		if (info.data[i] != (BYTE)info.len)
			return 2;
	return 0;
}

/* the name of a value ends with its data */
static NTSTATUS check_values(HKEY key)
{
	struct value_full info;
	NTSTATUS status;
	ULONG i, size;

	for (i = 0; !(status = NtEnumerateValueKey(key, i, 1, &info, sizeof(info), &size)); i++) {
		if (info.name_len == 8 && !memcmp(info.name, L"data", 8))
			continue;
		if (info.name_len < 8 || info.type != REG_BINARY || info.len > info.name_len)
			return 3;
		if (memcmp(&info.name[(info.name_len - info.len) / 2], (BYTE *)&info + info.offset, info.len))
			return 4;
	}
	return status == (NTSTATUS)0x8000001a ? 0 : status;
}

/* the class of a key is its name */
static NTSTATUS check_keys(HKEY key)
{
	struct key_node info;
	NTSTATUS status;
	ULONG i, size;

	for (i = 0; !(status = NtEnumerateKey(key, i, 1, &info, sizeof(info), &size)); i++) {
		/* a key is there for a moment before it gets its class */
		if (info.class_len && (info.class_len != info.name_len ||
				       memcmp((BYTE *)&info + info.class_offset, info.name, info.name_len)))
			return 5;
	}
	return status == (NTSTATUS)0x8000001a ? 0 : status;
}

static DWORD CALLBACK reader(void *arg)
{
	NTSTATUS status = 0;
	DWORD n;
	HKEY key;

	if (RegOpenKeyExW(HKEY_CURRENT_USER, ROOT L"\\torn", 0, KEY_READ, &key))
		return 0;
	for (n = 1; !stop; n++) {
		if ((status = check_data(key)) || (status = check_values(key)) || (status = check_keys(key)))
			break;
	}
	RegCloseKey(key);
	CHECK(!status, "%lx after %lu", status, n);
	return n;
}

static DWORD CALLBACK writer(void *arg)
{
	DWORD n, seed = (DWORD_PTR)arg;
	WCHAR name[64];
	BYTE data[4000];
	HKEY key, sub;

	if (RegOpenKeyExW(HKEY_CURRENT_USER, ROOT L"\\torn", 0, KEY_ALL_ACCESS, &key))
		return 0;
	for (n = 1; !stop; n++) {
		DWORD num = (seed = seed * 214013 + 2531011) >> 16, size = num % 3900 + 1;

		memset(data, size, size);
		CHECK(!RegSetValueExW(key, L"data", 0, REG_BINARY, data, size));
		swprintf(name, 64, L"value-%.*ls%u", num % 30, L"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", num % 50);
		if (num & 0x400)
			RegDeleteValueW(key, name);
		else
			CHECK(!RegSetValueExW(key, name, 0, REG_BINARY, (BYTE *)&name[4], (wcslen(name) - 4) * 2));
		swprintf(name, 64, L"key-%.*ls%u", num % 30, L"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", num % 20);
		if (num & 0x200)
			RegDeleteKeyW(key, name);
		else if (!RegCreateKeyExW(key, name, 0, name, 0, KEY_READ, NULL, &sub, NULL))
			RegCloseKey(sub);
	}
	RegCloseKey(key);
	return n;
}

static void test_torn(void)
{
	HANDLE threads[6], processes[2];
	DWORD i, code;
	HKEY key;

	CHECK(!RegCreateKeyW(root, L"torn", &key));
	CHECK(!RegSetValueExW(key, L"data", 0, REG_BINARY, (BYTE *)"\x01", 1));
	stop = 0;
	for (i = 0; i < 2; i++)
		processes[i] = start_child(i ? "write" : "read");
	for (i = 0; i < 6; i++)
		threads[i] = CreateThread(NULL, 0, i < 4 ? reader : writer, (void *)(DWORD_PTR)i, 0, NULL);
	Sleep(3000);
	stop = 1;
	CHECK(WaitForMultipleObjects(6, threads, TRUE, 30000) == WAIT_OBJECT_0);
	for (i = 0; i < 6; i++) {
		CHECK(GetExitCodeThread(threads[i], &code) && code > 20, "%lu: %lu", i, code);
		CloseHandle(threads[i]);
	}
	for (i = 0; i < 2; i++)
		end_child(processes[i]);
	RegCloseKey(key);
}

/* the same handles stand for one key and then for another one */

static HANDLE shared_handle;

static DWORD CALLBACK reopen(void *arg)
{
	DWORD n, id = (DWORD_PTR)arg;
	HANDLE dup;
	WCHAR name[20];
	HKEY key;

	swprintf(name, 20, L"id%lu", id);
	for (n = 1; !stop; n++) {
		if (RegOpenKeyExW(root, name, 0, n & 1 ? KEY_READ : KEY_ALL_ACCESS, &key))
			return 0;
		CHECK(get_dword(key, L"id") == id);
		if (n & 2) {
			CHECK(DuplicateHandle(GetCurrentProcess(), key, GetCurrentProcess(), &dup, KEY_NOTIFY, FALSE,
					      DUPLICATE_CLOSE_SOURCE));
			CHECK(RegQueryValueExW(dup, L"id", NULL, NULL, NULL, NULL) == ERROR_ACCESS_DENIED);
			key = dup;
		}
		if (n & 4)
			InterlockedExchangePointer(&shared_handle, key);
		RegCloseKey(key);
	}
	return n;
}

/* read a key that others close */
static DWORD CALLBACK read_shared(void *arg)
{
	UNICODE_STRING name = str(L"id");
	struct value_info info;
	NTSTATUS status;
	ULONG size, n;

	for (n = 1; !stop; n++) {
		status = NtQueryValueKey(shared_handle, &name, 2, &info, sizeof(info), &size);
		if (!status) {
			CHECK(info.type == REG_DWORD && info.len == 4 && *(DWORD *)info.data < 4);
			if (info.type != REG_DWORD || info.len != 4)
				break;
		} else {
			CHECK(status == BAD_HANDLE || status == DENIED || status == (NTSTATUS)0xc0000024 /* type */ ||
			      status == (NTSTATUS)0xc0000034, "%lx", status);
		}
	}
	return n;
}

static void test_handles(void)
{
	WCHAR name[20], data[30];
	HANDLE threads[5];
	DWORD i, code;
	HKEY key;

	for (i = 0; i < 4; i++) {
		swprintf(name, 20, L"id%lu", i);
		CHECK(!RegCreateKeyW(root, name, &key));
		set_dword(key, L"id", i);
		RegCloseKey(key);
	}
	stop = 0;
	set_dword(root, L"id", 0);
	shared_handle = root;
	for (i = 0; i < 5; i++)
		threads[i] = CreateThread(NULL, 0, i < 4 ? reopen : read_shared, (void *)(DWORD_PTR)i, 0, NULL);
	Sleep(1500);
	stop = 1;
	CHECK(WaitForMultipleObjects(5, threads, TRUE, 30000) == WAIT_OBJECT_0);
	for (i = 0; i < 5; i++) {
		CHECK(GetExitCodeThread(threads[i], &code) && code > 20, "%lu", code);
		CloseHandle(threads[i]);
	}
	CHECK(RegQueryValueExW(key, L"id", NULL, NULL, NULL, NULL) == ERROR_INVALID_HANDLE);
	/* a key in place of an event and the other way round */
	for (i = 0; i < 20; i++) {
		HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
		DWORD size = sizeof(data);

		CHECK(RegQueryValueExW(event, L"id", NULL, NULL, (BYTE *)data, &size) == ERROR_INVALID_HANDLE);
		CloseHandle(event);
		CHECK(!RegOpenKeyExW(root, L"id3", 0, KEY_READ, &key));
		CHECK(get_dword(key, L"id") == 3);
		RegCloseKey(key);
	}
}

/* keys that aren't there, until they are */

static void test_missing(void)
{
	static const WCHAR *names[] = {
		ROOT L"\\new\\key", ROOT L"\\new", ROOT L"\\\\new", ROOT L"\\nEw\\\\kEy\\",
	};
	static const REGSAM views[] = { 0, KEY_WOW64_64KEY, KEY_WOW64_32KEY };
	WCHAR name[300];
	HKEY key, key2;
	DWORD i, j;
	LONG ret;

	for (i = 0; i < 3; i++) {
		for (j = 0; j < 4; j++)
			CHECK(RegOpenKeyExW(HKEY_CURRENT_USER, names[j], 0, KEY_READ | views[i], &key) == ERROR_FILE_NOT_FOUND, "%lu", j);
		CHECK(!RegCreateKeyExW(HKEY_CURRENT_USER, names[0], 0, NULL, 0, KEY_READ | views[i], NULL, &key, NULL));
		RegCloseKey(key);
		for (j = 0; j < 4; j++) {
			ret = RegOpenKeyExW(HKEY_CURRENT_USER, names[j], 0, KEY_READ | views[i], &key);
			CHECK(!ret, "%lu: %ld", j, ret);
			RegCloseKey(key);
		}
		CHECK(!RegDeleteTreeW(root, L"new"));
	}

	/* both views of the machine's software */
	CHECK(!RegCreateKeyExW(HKEY_LOCAL_MACHINE, ROOT, 0, NULL, 0, KEY_ALL_ACCESS | KEY_WOW64_32KEY, NULL, &key, NULL));
	CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, ROOT, 0, KEY_READ | KEY_WOW64_64KEY, &key2) == ERROR_FILE_NOT_FOUND);
	CHECK(!RegOpenKeyExW(HKEY_LOCAL_MACHINE, ROOT, 0, KEY_READ | KEY_WOW64_32KEY, &key2));
	RegCloseKey(key2);
	CHECK(!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Wow6432Node\\lsw-regstore", 0, KEY_READ, &key2));
	RegCloseKey(key2);
	ret = RegOpenKeyExW(HKEY_LOCAL_MACHINE, ROOT, 0, KEY_READ, &key2);
	CHECK(ret == (sizeof(void *) == 8 ? ERROR_FILE_NOT_FOUND : 0), "%ld", ret);
	if (!ret)
		RegCloseKey(key2);
	CHECK(!RegDeleteKeyW(key, L""));
	CHECK(RegQueryInfoKeyW(key, NULL, NULL, NULL, &i, NULL, NULL, NULL, NULL, NULL, NULL, NULL) == ERROR_KEY_DELETED);
	CHECK(RegOpenKeyExW(key, L"x", 0, KEY_READ, &key2) == ERROR_KEY_DELETED);
	RegCloseKey(key);
	CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Wow6432Node\\lsw-regstore", 0, KEY_READ, &key2) == ERROR_FILE_NOT_FOUND);

	/* classes are the same in both views, except for some */
	for (i = 0; i < 3; i++) {
		CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Classes\\.lsw-no", 0, KEY_READ | views[i], &key) == ERROR_FILE_NOT_FOUND);
		CHECK(!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Classes\\.txt", 0, KEY_READ | views[i], &key));
		RegCloseKey(key);
		CHECK(RegOpenKeyExW(HKEY_CLASSES_ROOT, L"CLSID\\{lsw-no}\\x", 0, KEY_READ | views[i], &key) == ERROR_FILE_NOT_FOUND);
	}

	/* through a link */
	CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Services\\lsw-no", 0, KEY_READ, &key) == ERROR_FILE_NOT_FOUND);
	CHECK(!RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"System\\ControlSet001\\Services\\lsw-no", 0, NULL, REG_OPTION_VOLATILE,
			       KEY_ALL_ACCESS, NULL, &key, NULL));
	CHECK(!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Services\\lsw-no", 0, KEY_READ, &key2));
	RegCloseKey(key2);
	CHECK(!RegDeleteKeyW(key, L""));
	RegCloseKey(key);

	wmemset(name, 'a', 299);
	name[256] = 0;
	ret = RegOpenKeyExW(root, name, 0, KEY_READ, &key);
	CHECK(ret == ERROR_FILE_NOT_FOUND, "%ld", ret);
	name[256] = 'a';
	name[257] = 0;
	ret = RegOpenKeyExW(root, name, 0, KEY_READ, &key);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%ld", ret);
}

/* RegQueryInfoKey */

static void check_info(HKEY key, int line, DWORD subkeys, DWORD subkey_len, DWORD class_len, DWORD values,
		       DWORD value_len, DWORD data_len)
{
	DWORD info[6], pass;

	/* what the first call finds out has to be right in the second one too */
	for (pass = 0; pass < 2; pass++) {
		CHECK(!RegQueryInfoKeyW(key, NULL, NULL, NULL, &info[0], &info[1], &info[2], &info[3], &info[4], &info[5], NULL, NULL));
		CHECK(info[0] == subkeys && info[1] == subkey_len && info[2] == class_len && info[3] == values &&
		      info[4] == value_len && info[5] == data_len, "line %d: %lu %lu %lu %lu %lu %lu", line,
		      info[0], info[1], info[2], info[3], info[4], info[5]);
	}
}

static void test_info(void)
{
	FILETIME time, time2;
	HKEY key, sub;
	BYTE data[100] = { 0 };

	CHECK(!RegCreateKeyW(root, L"info", &key));
	check_info(key, __LINE__, 0, 0, 0, 0, 0, 0);
	CHECK(!RegSetValueExW(key, L"longest name", 0, REG_BINARY, data, 5));
	CHECK(!RegSetValueExW(key, L"longest", 0, REG_BINARY, data, 100));
	CHECK(!RegSetValueExW(key, L"long", 0, REG_BINARY, data, 50));
	check_info(key, __LINE__, 0, 0, 0, 3, 12, 100);
	CHECK(!RegSetValueExW(key, L"longest", 0, REG_BINARY, data, 0));
	check_info(key, __LINE__, 0, 0, 0, 3, 12, 50);
	CHECK(!RegDeleteValueW(key, L"longest name"));
	check_info(key, __LINE__, 0, 0, 0, 2, 7, 50);
	CHECK(!RegDeleteValueW(key, L"longest"));
	CHECK(!RegDeleteValueW(key, L"LONG"));
	check_info(key, __LINE__, 0, 0, 0, 0, 0, 0);
	CHECK(!RegCreateKeyExW(key, L"subkey", 0, L"with a class", 0, KEY_ALL_ACCESS, NULL, &sub, NULL));
	RegCloseKey(sub);
	CHECK(!RegCreateKeyExW(key, L"another subkey", 0, L"class", 0, KEY_ALL_ACCESS, NULL, &sub, NULL));
	check_info(key, __LINE__, 2, 14, 12, 0, 0, 0);
	CHECK(!RegDeleteKeyW(key, L"subkey"));
	check_info(key, __LINE__, 1, 14, 5, 0, 0, 0);
	CHECK(!RegQueryInfoKeyW(key, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &time));
	Sleep(20);
	CHECK(!RegSetValueExW(sub, L"x", 0, REG_BINARY, data, 5));
	CHECK(!RegQueryInfoKeyW(key, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &time2));
	CHECK(!CompareFileTime(&time, &time2));
	CHECK(!RegSetValueExW(key, L"x", 0, REG_BINARY, data, 5));
	CHECK(!RegQueryInfoKeyW(key, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &time2));
	CHECK(CompareFileTime(&time, &time2) < 0);
	Sleep(20);
	/* it's the same already */
	CHECK(!RegSetValueExW(key, L"X", 0, REG_BINARY, data, 5));
	CHECK(!RegQueryInfoKeyW(key, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &time));
	CHECK(!CompareFileTime(&time, &time2));
	RegCloseKey(sub);
	RegCloseKey(key);
}

static void test_names(void)
{
	static const WCHAR *names[] = {
		L"", L"!", L"a", L"AB", L"ab c", L"b", L"\x00e4", L"\x00d6", L"\x0142", L"\x0416", L"\x3042", L"\xff21",
	};
	WCHAR name[100];
	DWORD i, len;
	HKEY key, sub;

	CHECK(!RegCreateKeyW(root, L"names", &key));
	for (i = 0; i < 12; i++)
		set_dword(key, names[(i * 7) % 12], (i * 7) % 12);
	for (i = 0; i < 12; i++)
		CHECK(get_dword(key, names[i]) == i, "%lu", i);
	CHECK(get_dword(key, L"Ab") == 3);
	CHECK(get_dword(key, L"\x00c4") == 6);
	CHECK(get_dword(key, L"\x00f6") == 7);
	CHECK(get_dword(key, L"\x0141") == 8);
	CHECK(get_dword(key, L"\x0436") == 9);
	CHECK(get_dword(key, L"\xff41") == 11);
	CHECK(get_dword(key, L"abc") == ~0u);
	for (i = 0; i < 12; i++) {
		len = 100;
		CHECK(!RegEnumValueW(key, i, name, &len, NULL, NULL, NULL, NULL));
	}
	len = 100;
	CHECK(RegEnumValueW(key, i, name, &len, NULL, NULL, NULL, NULL) == ERROR_NO_MORE_ITEMS);
	CHECK(RegEnumValueW(key, ~0u, name, &len, NULL, NULL, NULL, NULL) == ERROR_NO_MORE_ITEMS);

	/* values are in the order that they were created in, also when others are removed */
	CHECK(!RegDeleteValueW(key, names[7]));
	CHECK(!RegDeleteValueW(key, names[0]));
	set_dword(key, names[7], 7);
	set_dword(key, names[1], 1);
	set_dword(key, names[0], 0);
	for (i = 0; i < 12; i++) {
		DWORD value, size = sizeof(value), expect = i < 10 ? ((i + 2) * 7) % 12 : i == 10 ? 7 : 0;

		len = 100;
		CHECK(!RegEnumValueW(key, i, name, &len, NULL, NULL, (BYTE *)&value, &size));
		CHECK(value == expect && !wcscmp(name, names[value]), "%lu: %lu, not %lu", i, value, expect);
	}
	/* keys are sorted by their names in upper case */
	CHECK(!RegCreateKeyW(key, L"a_b", &sub) && !RegCloseKey(sub));
	CHECK(!RegCreateKeyW(key, L"aBb", &sub) && !RegCloseKey(sub));
	CHECK(!RegCreateKeyW(key, L"A2", &sub) && !RegCloseKey(sub));
	CHECK(!RegEnumKeyW(key, 0, name, 100) && !wcscmp(name, L"A2"));
	CHECK(!RegEnumKeyW(key, 1, name, 100) && !wcscmp(name, L"aBb"));
	CHECK(!RegEnumKeyW(key, 2, name, 100) && !wcscmp(name, L"a_b"));
	RegCloseKey(key);
}

/* big values, whose memory is given back */
static void test_big(void)
{
	DWORD i, size, len, type;
	BYTE *data = malloc(0x400000), *ret = malloc(0x400000);
	HKEY key;

	CHECK(!RegCreateKeyExW(root, L"big", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &key, NULL));
	for (i = 0; i < 0x400000; i++)
		data[i] = i * 7 + (i >> 8);
	for (i = 0; i < 40; i++) {
		size = i & 1 ? 0x400000 >> (i % 11) : i;
		CHECK(!RegSetValueExW(key, L"big", 0, 0x12345 + i, data + 0x400000 - size, size));
		len = 0x400000;
		CHECK(!RegQueryValueExW(key, L"big", NULL, &type, ret, &len) && len == size && type == 0x12345 + i);
		CHECK(!memcmp(data + 0x400000 - size, ret, size));
	}
	CHECK(!RegDeleteKeyW(key, L""));
	RegCloseKey(key);
	free(data);
	free(ret);
}

int main(int argc, char **argv)
{
	turns[0] = CreateEventA(NULL, FALSE, FALSE, "lsw-regstore-0");
	turns[1] = CreateEventA(NULL, FALSE, FALSE, "lsw-regstore-1");
	if (argc > 1 && !strcmp(argv[1], "count"))
		return count(1);
	if (argc > 1) {
		HANDLE thread = CreateThread(NULL, 0, !strcmp(argv[1], "read") ? reader : writer, (void *)77, 0, NULL);

		Sleep(2500);
		stop = 1;
		WaitForSingleObject(thread, 30000);
		return failures;
	}
	GetModuleFileNameA(NULL, self, sizeof(self));
	RegDeleteTreeW(HKEY_CURRENT_USER, ROOT);
	CHECK(!RegCreateKeyW(HKEY_CURRENT_USER, ROOT, &root));
	RUN(test_count);
	RUN(test_torn);
	RUN(test_handles);
	RUN(test_missing);
	RUN(test_info);
	RUN(test_names);
	RUN(test_big);
	RegCloseKey(root);
	CHECK(!RegDeleteTreeW(HKEY_CURRENT_USER, ROOT));
	return finish("regstore");
}
