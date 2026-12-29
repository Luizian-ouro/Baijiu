// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * HKEY_CLASSES_ROOT shows what is registered for everybody, HKEY_LOCAL_MACHINE\Software\Classes,
 * together with what is registered for the user, HKEY_CURRENT_USER\Software\Classes: for the
 * functions of the registry, for COM and for the shell.
 *
 *	hkcr.exe			the tests
 *	hkcr.exe child			look at the handles that come from standard input
 *	hkcr.exe run <file> <args>	write the arguments to a file, for the shell
 *	hkcr.exe -Embedding		a COM server
 *
 * testdll32.dll and testdll64.dll have to be in the same directory, for a class.
 */
#define COBJMACROS
#include "wintest.h"
#include <initguid.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <oleauto.h>
#include <comcat.h>
#include <sddl.h>
#include <ktmw32.h>

#define CLASSES "Software\\Classes\\"
#define NAME "LswTestClass"
#define CLSID_STR "{6e1d8a52-0c1f-4a7e-9d0b-51c3f1a7e201}"
#define SERVER_STR "{6e1d8a52-0c1f-4a7e-9d0b-51c3f1a7e202}"
#define LIBRARY_STR "{6e1d8a52-0c1f-4a7e-9d0b-51c3f1a7e203}"
#define IFACE_STR "{6e1d8a52-0c1f-4a7e-9d0b-51c3f1a7e204}"
#define CATEGORY_STR "{6e1d8a52-0c1f-4a7e-9d0b-51c3f1a7e205}"
#define ALIAS_STR "{6e1d8a52-0c1f-4a7e-9d0b-51c3f1a7e206}"
DEFINE_GUID(CLSID_Test, 0x6e1d8a52, 0x0c1f, 0x4a7e, 0x9d, 0x0b, 0x51, 0xc3, 0xf1, 0xa7, 0xe2, 0x01);
DEFINE_GUID(CLSID_Server, 0x6e1d8a52, 0x0c1f, 0x4a7e, 0x9d, 0x0b, 0x51, 0xc3, 0xf1, 0xa7, 0xe2, 0x02);
DEFINE_GUID(LIBID_Test, 0x6e1d8a52, 0x0c1f, 0x4a7e, 0x9d, 0x0b, 0x51, 0xc3, 0xf1, 0xa7, 0xe2, 0x03);
DEFINE_GUID(IID_Test, 0x6e1d8a52, 0x0c1f, 0x4a7e, 0x9d, 0x0b, 0x51, 0xc3, 0xf1, 0xa7, 0xe2, 0x04);
DEFINE_GUID(CATID_Test, 0x6e1d8a52, 0x0c1f, 0x4a7e, 0x9d, 0x0b, 0x51, 0xc3, 0xf1, 0xa7, 0xe2, 0x05);
DEFINE_GUID(CLSID_Alias, 0x6e1d8a52, 0x0c1f, 0x4a7e, 0x9d, 0x0b, 0x51, 0xc3, 0xf1, 0xa7, 0xe2, 0x06);
DEFINE_GUID(CLSID_Dispatch, 0x00020420, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46);

typedef struct { LARGE_INTEGER time; ULONG title, name_len; WCHAR name[128]; } KEY_BASIC;	/* class 0 */
typedef struct { ULONG title, type, size; UCHAR data[256]; } PARTIAL_INFO;	/* class 2 */

NTSTATUS NTAPI NtQueryKey(HANDLE, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtEnumerateKey(HANDLE, ULONG, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtQueryValueKey(HANDLE, UNICODE_STRING *, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtCreateToken(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *, TOKEN_TYPE, LUID *, LARGE_INTEGER *,
			     TOKEN_USER *, TOKEN_GROUPS *, TOKEN_PRIVILEGES *, TOKEN_OWNER *, TOKEN_PRIMARY_GROUP *,
			     TOKEN_DEFAULT_DACL *, TOKEN_SOURCE *);
HRESULT WINAPI RegisterTypeLibForUser(ITypeLib *, OLECHAR *, OLECHAR *);
HRESULT WINAPI UnRegisterTypeLibForUser(REFGUID, WORD, WORD, LCID, SYSKIND);

static char self[MAX_PATH], directory[MAX_PATH];

/* ---- what the tests put into the registry ---- */

/* user and machine are the roots of both parts */
static HKEY user, machine;

static void set_value(HKEY root, const char *key, const char *name, const char *data)
{
	HKEY hkey;
	LONG res = RegCreateKeyExA(root, key, 0, NULL, 0, KEY_SET_VALUE, NULL, &hkey, NULL);

	CHECK(!res, "%s: %ld", key, res);
	if (res)
		return;
	res = RegSetValueExA(hkey, name, 0, REG_SZ, (const BYTE *)data, strlen(data) + 1);
	CHECK(!res, "%s %s: %ld", key, name ? name : "", res);
	RegCloseKey(hkey);
}

/* "-" if there is no such value and "" without the key */
static const char *get_value(HKEY root, const char *key, const char *name)
{
	static char buffers[4][400];
	static int next;
	char *buffer = buffers[next++ % 4];
	DWORD size = sizeof(buffers[0]);
	HKEY hkey;

	buffer[0] = 0;
	if (RegOpenKeyExA(root, key, 0, KEY_QUERY_VALUE, &hkey))
		return buffer;
	if (RegQueryValueExA(hkey, name, NULL, NULL, (BYTE *)buffer, &size))
		strcpy(buffer, "-");
	RegCloseKey(hkey);
	return buffer;
}

#define CHECK_VALUE(root, key, name, want) do { \
	const char *key_ = key, *name_ = name, *value_ = get_value(root, key_, name_); \
	CHECK(!strcmp(value_, want), "%s %s is [%s], not [%s]", key_ ? key_ : "", name_ ? name_ : "", value_, want); \
} while (0)

static BOOL has_key(HKEY root, const char *key)
{
	HKEY hkey;

	if (RegOpenKeyExA(root, key, 0, KEY_READ, &hkey))
		return FALSE;
	RegCloseKey(hkey);
	return TRUE;
}

/* the name of a key as the kernel knows it */
static const char *key_name(HANDLE key)
{
	static char name[600];
	struct { ULONG len; WCHAR name[500]; } info = { 0 };
	ULONG size;
	NTSTATUS status = NtQueryKey(key, 3, &info, sizeof(info) - sizeof(WCHAR), &size);

	if (status)
		sprintf(name, "status %lx", status);
	else
		sprintf(name, "%ls", info.name);
	return name;
}

static BOOL ends_with(const char *str, const char *end)
{
	size_t a = strlen(str), b = strlen(end);

	return a >= b && !_stricmp(str + a - b, end);
}

static BOOL in_user(HKEY key)
{
	return !_strnicmp(key_name(key), "\\REGISTRY\\USER\\", 15);
}

static BOOL in_machine(HKEY key)
{
	return !_strnicmp(key_name(key), "\\REGISTRY\\MACHINE\\", 18);
}

/* the name is the same for 32-bit and 64-bit programs */
static void delete_tree(HKEY root, const char *name)
{
	const char *leaf = strrchr(name, '\\');
	char parent[100];
	HKEY key;

	sprintf(parent, "%.*s", leaf ? (int)(leaf - name) : 0, name);
	if (RegOpenKeyExA(root, parent, 0, KEY_ALL_ACCESS | KEY_WOW64_64KEY, &key))
		return;
	RegDeleteTreeA(key, leaf ? leaf + 1 : name);
	RegCloseKey(key);
}

static void cleanup(void)
{
	static const char * const names[] = {
		NAME, NAME "2", ".lsw-class", "lsw-class", "LswTest.File", "LswTest.Object", "LswTest.Server",
		"CLSID\\" CLSID_STR, "CLSID\\" SERVER_STR, "CLSID\\" ALIAS_STR, "Interface\\" IFACE_STR,
		"TypeLib\\" LIBRARY_STR, "Component Categories\\" CATEGORY_STR,
		"Wow6432Node\\CLSID\\" CLSID_STR, "Wow6432Node\\CLSID\\" SERVER_STR,
		"Wow6432Node\\CLSID\\" ALIAS_STR, "Wow6432Node\\Interface\\" IFACE_STR
	};
	size_t i;

	for (i = 0; i < ARRAYSIZE(names); i++) {
		delete_tree(user, names[i]);
		delete_tree(machine, names[i]);
	}
}

/* ---- the registry ---- */

static void test_values(void)
{
	char data[20];
	DWORD size;
	HKEY key;
	LONG res;

	/* only for the user */
	set_value(user, NAME, "where", "user");
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "where", "user");

	/* the user's value has priority, and the others of both are there */
	set_value(machine, NAME, "where", "machine");
	set_value(machine, NAME, "machine only", "m");
	set_value(user, NAME, "user only", "u");
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "where", "user");
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "machine only", "m");
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "user only", "u");
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "neither", "-");

	/* values go to the user's key if there is one */
	set_value(HKEY_CLASSES_ROOT, NAME, "where", "new");
	set_value(HKEY_CLASSES_ROOT, NAME, "machine only", "new");
	CHECK_VALUE(user, NAME, "where", "new");
	CHECK_VALUE(machine, NAME, "where", "machine");
	CHECK_VALUE(user, NAME, "machine only", "new");
	CHECK_VALUE(machine, NAME, "machine only", "m");

	/* deleting one shows what is behind it */
	res = RegOpenKeyExA(HKEY_CLASSES_ROOT, NAME, 0, KEY_ALL_ACCESS, &key);
	CHECK(!res, "%ld", res);
	res = RegDeleteValueA(key, "where");
	CHECK(!res, "%ld", res);
	CHECK_VALUE(user, NAME, "where", "-");
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "where", "machine");

	/* other functions for values */
	size = sizeof(data);
	res = RegGetValueA(HKEY_CLASSES_ROOT, NAME, "where", RRF_RT_REG_SZ, NULL, data, &size);
	CHECK(!res && !strcmp(data, "machine"), "%ld %s", res, data);
	res = RegSetKeyValueA(HKEY_CLASSES_ROOT, NAME, "set", REG_SZ, "x", 2);
	CHECK(!res, "%ld", res);
	CHECK_VALUE(user, NAME, "set", "x");
	res = RegDeleteKeyValueA(HKEY_CLASSES_ROOT, NAME, "set");
	CHECK(!res, "%ld", res);
	CHECK_VALUE(user, NAME, "set", "-");
	size = sizeof(data);
	res = RegQueryValueExA(key, "where", NULL, NULL, NULL, &size);
	CHECK(!res && size == 8, "%ld %lu", res, size);
	size = 3;
	res = RegQueryValueExA(key, "where", NULL, NULL, (BYTE *)data, &size);
	CHECK(res == ERROR_MORE_DATA && size == 8, "%ld %lu", res, size);
	RegCloseKey(key);

	/* without the user's key they go to the machine's */
	RegDeleteTreeA(user, NAME);
	set_value(HKEY_CLASSES_ROOT, NAME, "where", "again");
	CHECK_VALUE(machine, NAME, "where", "again");
	CHECK(!has_key(user, NAME));
	cleanup();
}

static void test_keys(void)
{
	HKEY key, sub, copy;
	DWORD disposition;
	LONG res;

	/* new keys are for everybody */
	res = RegCreateKeyExA(HKEY_CLASSES_ROOT, NAME "\\a\\b", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, &disposition);
	CHECK(!res && disposition == REG_CREATED_NEW_KEY, "%ld %lu", res, disposition);
	CHECK(in_machine(key) && ends_with(key_name(key), "\\" NAME "\\a\\b"), "%s", key_name(key));
	RegCloseKey(key);
	CHECK(has_key(machine, NAME "\\a\\b"));
	CHECK(!has_key(user, NAME));

	/* but there are those of the user */
	RegCreateKeyA(user, NAME "\\u\\v", &key);
	RegCloseKey(key);
	res = RegCreateKeyExA(HKEY_CLASSES_ROOT, NAME "\\u\\v", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, &disposition);
	CHECK(!res && disposition == REG_OPENED_EXISTING_KEY, "%ld %lu", res, disposition);
	CHECK(in_user(key), "%s", key_name(key));
	CHECK(!has_key(machine, NAME "\\u"));

	/* below a key that only the user has */
	res = RegCreateKeyExA(key, "w", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sub, &disposition);
	CHECK(!res && disposition == REG_CREATED_NEW_KEY, "%ld %lu", res, disposition);
	CHECK(in_machine(sub), "%s", key_name(sub));
	RegCloseKey(sub);
	RegCloseKey(key);
	CHECK(has_key(HKEY_CLASSES_ROOT, NAME "\\u\\v\\w"));

	/* a key of one part leads to the subkeys of the other one */
	set_value(user, NAME, NULL, "user");
	res = RegOpenKeyExA(HKEY_CLASSES_ROOT, NAME, 0, KEY_ALL_ACCESS, &key);
	CHECK(!res && in_user(key), "%ld %s", res, key_name(key));
	res = RegOpenKeyExA(key, "a\\b", 0, KEY_READ, &sub);
	CHECK(!res && in_machine(sub), "%ld", res);
	RegCloseKey(sub);
	res = RegOpenKeyExA(key, "c", 0, KEY_READ, &sub);
	CHECK(res == ERROR_FILE_NOT_FOUND, "%ld", res);
	RegCloseKey(key);

	/* the first call deletes the user's key and the second one the other */
	set_value(user, NAME "\\both", NULL, "user");
	set_value(machine, NAME "\\both", NULL, "machine");
	res = RegDeleteKeyA(HKEY_CLASSES_ROOT, NAME "\\both");
	CHECK(!res && !has_key(user, NAME "\\both") && has_key(machine, NAME "\\both"), "%ld", res);
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME "\\both", NULL, "machine");
	res = RegDeleteKeyA(HKEY_CLASSES_ROOT, NAME "\\both");
	CHECK(!res && !has_key(machine, NAME "\\both"), "%ld", res);
	res = RegDeleteKeyA(HKEY_CLASSES_ROOT, NAME "\\both");
	CHECK(res == ERROR_FILE_NOT_FOUND, "%ld", res);

	/* copying takes the subkeys and values of both */
	set_value(machine, NAME, "value", "machine");
	res = RegOpenKeyExA(HKEY_CLASSES_ROOT, NAME, 0, KEY_READ, &key);
	CHECK(!res, "%ld", res);
	RegCreateKeyA(HKEY_CURRENT_USER, "Software\\" NAME, &copy);
	res = RegCopyTreeA(key, NULL, copy);
	CHECK(!res, "%ld", res);
	CHECK(has_key(copy, "a\\b") && has_key(copy, "u\\v\\w"));
	CHECK_VALUE(copy, "", NULL, "user");
	CHECK_VALUE(copy, "", "value", "machine");
	RegCloseKey(copy);
	RegCloseKey(key);
	RegDeleteTreeA(HKEY_CURRENT_USER, "Software\\" NAME);

	/* deleting trees until there is nothing left */
	res = RegDeleteTreeA(HKEY_CLASSES_ROOT, NAME);
	CHECK(!res && !has_key(user, NAME) && has_key(HKEY_CLASSES_ROOT, NAME), "%ld", res);
	res = RegDeleteTreeA(HKEY_CLASSES_ROOT, NAME);
	CHECK(!res && !has_key(HKEY_CLASSES_ROOT, NAME), "%ld", res);
	res = RegDeleteTreeA(HKEY_CLASSES_ROOT, NAME);
	CHECK(res == ERROR_FILE_NOT_FOUND, "%ld", res);
	cleanup();
}

#define COUNT 60

/* the user has the first two thirds and the machine the last two */
static int item_index(const char *name)
{
	return !strncmp(name, "item", 4) ? atoi(name + 4) : -1;
}

static void test_enumerate(void)
{
	char name[40], data[40], seen[COUNT];
	DWORD i, k, subkeys, max_subkey, values, max_value, max_data, len, size;
	HKEY key, sub;
	LONG res;

	for (i = 0; i < COUNT; i++) {
		sprintf(name, NAME "\\item%02lu", i);
		if (i < COUNT * 2 / 3) {
			set_value(user, name, NULL, "user");
			set_value(user, NAME, name + strlen(NAME) + 1, "user");
		}
		if (i >= COUNT / 3) {
			set_value(machine, name, NULL, "machine");
			set_value(machine, NAME, name + strlen(NAME) + 1, "machine");
		}
	}
	res = RegOpenKeyExA(HKEY_CLASSES_ROOT, NAME, 0, KEY_ALL_ACCESS, &key);
	CHECK(!res, "%ld", res);
	res = RegQueryInfoKeyA(key, NULL, NULL, NULL, &subkeys, &max_subkey, NULL, &values, &max_value, &max_data,
			       NULL, NULL);
	CHECK(!res && subkeys == COUNT && values == COUNT, "%ld %lu %lu", res, subkeys, values);
	CHECK(max_subkey == 6 && max_value == 6 && max_data >= 8, "%lu %lu %lu", max_subkey, max_value, max_data);

	/* forward, backward and in no order */
	for (k = 0; k < 3; k++) {
		memset(seen, 0, sizeof(seen));
		for (i = 0; i < COUNT; i++) {
			DWORD index = k == 0 ? i : k == 1 ? COUNT - 1 - i : i * 37 % COUNT;
			int item;

			len = sizeof(name);
			res = RegEnumKeyExA(key, index, name, &len, NULL, NULL, NULL, NULL);
			item = item_index(name);
			CHECK(!res && item >= 0 && !seen[item], "%lu %lu: %ld %s", k, index, res, name);
			if (!res && item >= 0)
				seen[item]++;

			len = sizeof(name);
			size = sizeof(data);
			res = RegEnumValueA(key, index, name, &len, NULL, NULL, (BYTE *)data, &size);
			item = item_index(name);
			CHECK(!res && item >= 0 && seen[item] <= 2, "%lu %lu: %ld %s", k, index, res, name);
			if (!res && item >= 0)
				CHECK(!strcmp(data, item < COUNT * 2 / 3 ? "user" : "machine"), "%s %s", name, data);
		}
	}
	len = sizeof(name);
	res = RegEnumKeyExA(key, COUNT, name, &len, NULL, NULL, NULL, NULL);
	CHECK(res == ERROR_NO_MORE_ITEMS, "%ld", res);
	len = sizeof(name);
	res = RegEnumValueA(key, COUNT, name, &len, NULL, NULL, NULL, NULL);
	CHECK(res == ERROR_NO_MORE_ITEMS, "%ld", res);
	len = 3;
	res = RegEnumKeyExA(key, 0, name, &len, NULL, NULL, NULL, NULL);
	CHECK(res == ERROR_MORE_DATA, "%ld", res);

	/* a key that comes in between is there the next time */
	for (i = 0; i < COUNT / 2; i++) {
		len = sizeof(name);
		RegEnumKeyExA(key, i, name, &len, NULL, NULL, NULL, NULL);
	}
	set_value(machine, NAME "\\zz", NULL, "new");
	len = sizeof(name);
	res = RegEnumKeyExA(key, COUNT, name, &len, NULL, NULL, NULL, NULL);
	CHECK(!res && !strcmp(name, "zz"), "%ld %s", res, name);
	RegDeleteKeyA(machine, NAME "\\zz");

	/* as programs delete everything: always the first one */
	for (i = 0; i < 3 * COUNT; i++) {
		len = sizeof(name);
		if (RegEnumKeyExA(key, 0, name, &len, NULL, NULL, NULL, NULL))
			break;
		res = RegDeleteKeyA(key, name);
		CHECK(!res, "%s: %ld", name, res);
	}
	CHECK(i == COUNT / 3 * 4, "%lu", i);
	for (i = 0; i < 3 * COUNT; i++) {
		len = sizeof(name);
		if (RegEnumValueA(key, 0, name, &len, NULL, NULL, NULL, NULL))
			break;
		if (RegDeleteValueA(key, name))
			break;
	}
	CHECK(i >= COUNT * 2 / 3, "%lu", i);
	RegCloseKey(key);

	/* the root itself */
	RegCreateKeyA(user, NAME "2", &sub);
	RegCloseKey(sub);
	res = RegQueryInfoKeyA(HKEY_CLASSES_ROOT, NULL, NULL, NULL, &subkeys, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
	CHECK(!res, "%ld", res);
	for (i = k = 0;; i++) {
		char root_name[256];

		len = sizeof(root_name);
		res = RegEnumKeyExA(HKEY_CLASSES_ROOT, i, root_name, &len, NULL, NULL, NULL, NULL);
		if (res)
			break;
		k += !_strnicmp(root_name, NAME, strlen(NAME)) || !_stricmp(root_name, "CLSID");
	}
	CHECK(res == ERROR_NO_MORE_ITEMS && i == subkeys, "%ld %lu %lu", res, i, subkeys);
	CHECK(k == 3, "%lu", k);
	cleanup();
}

/* what the kernel's functions see behind a handle */
static void check_handle(HANDLE key, const char *data)
{
	UNICODE_STRING name;
	PARTIAL_INFO value;
	KEY_BASIC basic;
	NTSTATUS status;
	ULONG size;

	CHECK(ends_with(key_name(key), "\\Software\\Classes\\" NAME), "%s", key_name(key));
	RtlInitUnicodeString(&name, L"where");
	status = NtQueryValueKey(key, &name, 2, &value, sizeof(value), &size);
	CHECK(!status && !strcmp(data, "user") == (value.size == 10), "%lx %lu", status, value.size);
	status = NtEnumerateKey(key, 0, 0, &basic, sizeof(basic), &size);
	CHECK(!status && basic.name_len == 6, "%lx %lu", status, basic.name_len);
	status = NtEnumerateKey(key, 1, 0, &basic, sizeof(basic), &size);
	CHECK(status == (NTSTATUS)0x8000001a, "%lx", status);
}

static int child(void)
{
	char line[50];
	int count;

	for (count = 0; fgets(line, sizeof(line), stdin); count++) {
		HKEY key = (HKEY)(ULONG_PTR)strtoul(line, NULL, 16);

		check_handle(key, "user");
		CHECK_VALUE(key, NULL, "where", "user");
		CHECK(!RegCloseKey(key));
	}
	CHECK(count == 2, "%d", count);
	return finish("hkcr child");
}

static void test_handles(void)
{
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	char command[MAX_PATH + 20];
	HANDLE copy, read, write;
	DWORD code = ~0u, written;
	HKEY key, sub;
	LONG res;

	set_value(user, NAME, "where", "user");
	set_value(machine, NAME, "where", "machine");
	RegCreateKeyA(user, NAME "\\one", &key);
	RegCloseKey(key);
	RegCreateKeyA(machine, NAME "\\two", &key);
	RegCloseKey(key);

	/* it is a handle of one of the keys, for all functions */
	res = RegOpenKeyExA(HKEY_CLASSES_ROOT, NAME, 0, KEY_READ, &key);
	CHECK(!res, "%ld", res);
	check_handle(key, "user");
	CHECK(DuplicateHandle(GetCurrentProcess(), key, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS));
	check_handle(copy, "user");
	res = RegOpenKeyExA(copy, "one", 0, KEY_READ, &sub);
	CHECK(!res, "%ld", res);
	RegCloseKey(sub);
	CHECK(!RegCloseKey(copy));
	CHECK(RegCloseKey(copy) == ERROR_INVALID_HANDLE);

	/* another process gets it by inheritance and as a copy */
	CHECK(SetHandleInformation(key, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));
	CreatePipe(&read, &write, NULL, 0);
	SetHandleInformation(read, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = read;
	si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
	si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
	sprintf(command, "\"%s\" child", self);
	if (CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		CloseHandle(read);
		CHECK(DuplicateHandle(GetCurrentProcess(), key, pi.hProcess, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS));
		sprintf(command, "%lx\n%lx\n", (ULONG)(ULONG_PTR)key, (ULONG)(ULONG_PTR)copy);
		WriteFile(write, command, strlen(command), &written, NULL);
		CloseHandle(write);
		WaitForSingleObject(pi.hProcess, 30000);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	}
	CHECK(!code, "%lu", code);

	/* closing it with the kernel's function, so that something else gets this handle */
	CHECK(!NtClose(key));
	res = RegOpenKeyExA(machine, NAME, 0, KEY_READ, &sub);
	CHECK(!res && in_machine(sub), "%ld", res);
	CHECK_VALUE(sub, NULL, "where", "machine");
	RegCloseKey(sub);
	cleanup();
}

/* 32-bit programs have their own CLSID and Interface, for the user too */
static void test_wow64(void)
{
	static const char clsid[] = "CLSID\\" CLSID_STR;
	const REGSAM flags[] = { KEY_WOW64_64KEY, KEY_WOW64_32KEY };
	const BOOL is_64bit = sizeof(void *) == 8;
	HKEY key, part;
	LONG res;
	int i, k;

	for (i = 0; i < 2; i++) {
		for (k = 0; k < 2; k++) {
			HKEY root = k ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
			char data[20];

			res = RegCreateKeyExA(root, CLASSES "CLSID\\" CLSID_STR, 0, NULL, 0, KEY_ALL_ACCESS | flags[i],
					      NULL, &key, NULL);
			CHECK(!res, "%ld", res);
			CHECK(ends_with(key_name(key), i ? "\\Classes\\Wow6432Node\\CLSID\\" CLSID_STR
							 : "\\Classes\\CLSID\\" CLSID_STR), "%s", key_name(key));
			sprintf(data, "%s %d", k ? "machine" : "user", i ? 32 : 64);
			RegSetValueExA(key, k ? "machine" : "user", 0, REG_SZ, (BYTE *)data, strlen(data) + 1);
			RegSetValueExA(key, NULL, 0, REG_SZ, (BYTE *)data, strlen(data) + 1);
			RegCloseKey(key);
		}
	}
	for (i = 0; i < 2; i++) {
		res = RegOpenKeyExA(HKEY_CLASSES_ROOT, clsid, 0, KEY_READ | flags[i], &key);
		CHECK(!res && in_user(key), "%ld", res);
		CHECK_VALUE(key, NULL, NULL, i ? "user 32" : "user 64");
		CHECK_VALUE(key, NULL, "machine", i ? "machine 32" : "machine 64");
		RegCloseKey(key);
	}
	CHECK_VALUE(HKEY_CLASSES_ROOT, clsid, NULL, is_64bit ? "user 64" : "user 32");
	CHECK_VALUE(HKEY_CLASSES_ROOT, clsid, "machine", is_64bit ? "machine 64" : "machine 32");
	CHECK_VALUE(HKEY_CLASSES_ROOT, "Wow6432Node\\CLSID\\" CLSID_STR, "machine", "machine 32");
	CHECK_VALUE(HKEY_CLASSES_ROOT, "Wow6432Node\\CLSID\\" CLSID_STR, "user", "user 32");

	/* only the user's class for the other kind of programs is there */
	RegOpenKeyExA(HKEY_CURRENT_USER, CLASSES "CLSID", 0, KEY_ALL_ACCESS | flags[!is_64bit], &part);
	RegDeleteTreeA(part, CLSID_STR);
	RegCloseKey(part);
	CHECK_VALUE(HKEY_CLASSES_ROOT, clsid, NULL, is_64bit ? "machine 64" : "machine 32");
	RegOpenKeyExA(HKEY_LOCAL_MACHINE, CLASSES "CLSID", 0, KEY_ALL_ACCESS | flags[!is_64bit], &part);
	RegDeleteTreeA(part, CLSID_STR);
	RegCloseKey(part);
	CHECK(!has_key(HKEY_CLASSES_ROOT, clsid));

	/* everything else is the same for both */
	set_value(user, NAME, NULL, "shared");
	for (i = 0; i < 2; i++) {
		res = RegOpenKeyExA(HKEY_CLASSES_ROOT, NAME, 0, KEY_READ | flags[i], &key);
		CHECK(!res, "%ld", res);
		CHECK_VALUE(key, NULL, NULL, "shared");
		RegCloseKey(key);
	}
	cleanup();
}

static BOOL changed(HANDLE event)
{
	return !WaitForSingleObject(event, 500);
}

/* whether the kernel's function can watch two keys */
static BOOL can_watch_two(void)
{
	HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name;
	IO_STATUS_BLOCK io;
	HKEY one, two;
	BOOL ret;

	RegCreateKeyA(user, NAME, &one);
	RegCreateKeyA(machine, NAME, &two);
	RtlInitUnicodeString(&name, L"");
	InitializeObjectAttributes(&attr, &name, 0, two, NULL);
	ret = NtNotifyChangeMultipleKeys(one, 1, &attr, event, NULL, NULL, &io, REG_NOTIFY_CHANGE_LAST_SET, FALSE,
					 NULL, 0, TRUE) >= 0;
	set_value(machine, NAME, "x", "y");
	ret = ret && changed(event);
	RegCloseKey(one);
	RegCloseKey(two);
	CloseHandle(event);
	cleanup();
	return ret;
}

static void test_notify(void)
{
	HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
	BOOL both = can_watch_two();
	HKEY key;
	LONG res;
	int i;

	if (!both)
		printf("SKIP changes of the machine's part, NtNotifyChangeMultipleKeys watches one key\n");
	for (i = 0; i < 2; i++) {
		HKEY part = i ? machine : user;

		set_value(user, NAME, NULL, "user");
		set_value(machine, NAME, NULL, "machine");
		res = RegOpenKeyExA(HKEY_CLASSES_ROOT, NAME, 0, KEY_READ, &key);
		CHECK(!res, "%ld", res);
		res = RegNotifyChangeKeyValue(key, TRUE, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, event, TRUE);
		CHECK(!res, "%ld", res);
		CHECK(!changed(event));
		if (!i || both) {
			set_value(part, NAME, NULL, "new");
			CHECK(changed(event), "%d", i);
			res = RegNotifyChangeKeyValue(key, TRUE, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
						      event, TRUE);
			CHECK(!res, "%ld", res);
			set_value(part, NAME "\\sub", NULL, "new");
			CHECK(changed(event), "%d", i);
		}
		RegCloseKey(key);
		cleanup();
	}

	/* a key that only the machine has */
	set_value(machine, NAME, NULL, "machine");
	RegOpenKeyExA(HKEY_CLASSES_ROOT, NAME, 0, KEY_READ, &key);
	ResetEvent(event);
	res = RegNotifyChangeKeyValue(key, FALSE, REG_NOTIFY_CHANGE_LAST_SET, event, TRUE);
	CHECK(!res, "%ld", res);
	set_value(machine, NAME, NULL, "new");
	CHECK(changed(event));
	RegCloseKey(key);
	CloseHandle(event);
	cleanup();
}

/* a token for another user, of which the registry has a key */
static HANDLE create_token(PSID sid)
{
	SID_IDENTIFIER_AUTHORITY world = { SECURITY_WORLD_SID_AUTHORITY };
	SECURITY_QUALITY_OF_SERVICE qos = { sizeof(qos), SecurityImpersonation };
	OBJECT_ATTRIBUTES attr = { .Length = sizeof(attr), .SecurityQualityOfService = &qos };
	TOKEN_SOURCE source = { "hkcr" };
	LARGE_INTEGER expire = { .QuadPart = 0x7fffffffffffffff };
	LUID auth = SYSTEM_LUID;
	TOKEN_PRIMARY_GROUP group;
	TOKEN_DEFAULT_DACL dacl;
	TOKEN_PRIVILEGES privileges = { 0 };
	TOKEN_GROUPS groups = { 1 };
	TOKEN_OWNER owner = { sid };
	TOKEN_USER token_user = { { sid } };
	HANDLE token = NULL;
	NTSTATUS status;
	BYTE acl[100];

	AllocateAndInitializeSid(&world, 1, 0, 0, 0, 0, 0, 0, 0, 0, &group.PrimaryGroup);
	groups.Groups[0].Sid = group.PrimaryGroup;
	groups.Groups[0].Attributes = SE_GROUP_ENABLED;
	dacl.DefaultDacl = (ACL *)acl;
	InitializeAcl(dacl.DefaultDacl, sizeof(acl), ACL_REVISION);
	AddAccessAllowedAce(dacl.DefaultDacl, ACL_REVISION, GENERIC_ALL, group.PrimaryGroup);
	status = NtCreateToken(&token, TOKEN_ALL_ACCESS, &attr, TokenImpersonation, &auth, &expire, &token_user, &groups,
			       &privileges, &owner, &group, &dacl, &source);
	CHECK(!status, "%lx", status);
	FreeSid(group.PrimaryGroup);
	return token;
}

static void test_token(void)
{
	static const char sid_name[] = "S-1-5-21-1-2-3-4567";
	HKEY root, key, hive, other;
	DWORD i, len, count, disposition;
	HANDLE token;
	char name[256];
	PSID sid;
	LONG res;

	set_value(machine, NAME, "machine", "m");
	set_value(user, NAME, "user", "u");

	CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
	res = RegOpenUserClassesRoot(token, 0, KEY_READ, &root);
	CHECK(!res, "%ld", res);
	CHECK_VALUE(root, NAME, "machine", "m");
	CHECK_VALUE(root, NAME, "user", "u");
	CHECK(!RegCloseKey(root));
	res = RegOpenUserClassesRoot(token, 1, KEY_READ, &root);
	CHECK(res == ERROR_INVALID_PARAMETER, "%ld", res);
	CloseHandle(token);
	res = RegOpenUserClassesRoot((HANDLE)0xdead0, 0, KEY_READ, &root);
	CHECK(res == ERROR_INVALID_HANDLE, "%ld", res);

	/* another user, first without a profile */
	ConvertStringSidToSidA(sid_name, &sid);
	token = create_token(sid);
	LocalFree(sid);
	res = RegOpenUserClassesRoot(token, 0, KEY_READ, &root);
	CHECK(res == ERROR_FILE_NOT_FOUND, "%ld", res);
	res = RegCreateKeyExA(HKEY_USERS, sid_name, 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &hive, NULL);
	CHECK(!res, "%ld", res);
	res = RegOpenUserClassesRoot(token, 0, KEY_ALL_ACCESS, &root);
	CHECK(!res, "%ld", res);
	CHECK_VALUE(root, NAME, "machine", "m");
	res = RegCreateKeyExA(hive, "Software\\Classes", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &other, NULL);
	CHECK(!res, "%ld", res);
	res = RegCreateKeyExA(other, NAME "\\sub", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &key, NULL);
	CHECK(!res, "%ld", res);
	RegCloseKey(key);
	set_value(other, NAME, "other", "o");
	CHECK_VALUE(root, NAME, "machine", "m");
	CHECK_VALUE(root, NAME, "other", "o");
	CHECK_VALUE(root, NAME, "user", "-");
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "other", "-");
	for (i = count = 0; len = sizeof(name), !RegEnumKeyExA(root, i, name, &len, NULL, NULL, NULL, NULL); i++)
		count += !_stricmp(name, NAME);
	CHECK(count == 1, "%lu", count);

	/* keys from there belong to this user */
	res = RegOpenKeyExA(root, NAME, 0, KEY_ALL_ACCESS, &key);
	CHECK(!res && strstr(key_name(key), sid_name), "%ld %s", res, key_name(key));
	CHECK_VALUE(key, NULL, "machine", "m");
	CHECK_VALUE(key, NULL, "other", "o");
	set_value(key, NULL, "new", "n");
	CHECK_VALUE(other, NAME, "new", "n");
	CHECK(has_key(key, "sub"));
	RegCloseKey(key);
	res = RegCreateKeyExA(root, NAME "\\sub", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, &disposition);
	CHECK(!res && disposition == REG_OPENED_EXISTING_KEY && strstr(key_name(key), sid_name), "%ld", res);
	RegCloseKey(key);

	/* HKEY_CLASSES_ROOT stays that of the process */
	CHECK(ImpersonateLoggedOnUser(token));
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "other", "-");
	CHECK(RevertToSelf());
	RegCloseKey(root);
	RegCloseKey(other);
	RegDeleteTreeA(hive, NULL);
	RegCloseKey(hive);
	RegDeleteKeyA(HKEY_USERS, sid_name);
	CloseHandle(token);

	/* a handle with the same value doesn't belong to the other user any more */
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "user", "u");
	cleanup();
}

static void test_override(void)
{
	HKEY key, sub;
	CLSID clsid;
	HRESULT hr;
	LONG res;

	set_value(machine, NAME, NULL, "machine");
	set_value(user, "LswTest.Object\\CLSID", NULL, CLSID_STR);
	RegCreateKeyA(HKEY_CURRENT_USER, "Software\\" NAME, &key);
	res = RegOverridePredefKey(HKEY_CLASSES_ROOT, key);
	CHECK(!res, "%ld", res);
	/* this is how installers catch what a DLL registers */
	CHECK(!has_key(HKEY_CLASSES_ROOT, NAME));
	set_value(HKEY_CLASSES_ROOT, "caught\\sub", NULL, "x");
	res = RegOpenKeyExA(HKEY_CLASSES_ROOT, "caught", 0, KEY_READ, &sub);
	CHECK(!res && ends_with(key_name(sub), "\\Software\\" NAME "\\caught"), "%ld", res);
	RegCloseKey(sub);
	/* COM doesn't look there */
	hr = CLSIDFromProgID(L"LswTest.Object", &clsid);
	CHECK(hr == S_OK && IsEqualGUID(&clsid, &CLSID_Test), "%lx", hr);
	res = RegOverridePredefKey(HKEY_CLASSES_ROOT, NULL);
	CHECK(!res, "%ld", res);
	CHECK_VALUE(key, "caught\\sub", NULL, "x");
	CHECK(!has_key(HKEY_CLASSES_ROOT, "caught"));
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, NULL, "machine");
	RegCloseKey(key);
	RegDeleteTreeA(HKEY_CURRENT_USER, "Software\\" NAME);

	/* the classes of the user instead of those of everybody, for programs that register themselves */
	res = RegOverridePredefKey(HKEY_CLASSES_ROOT, user);
	CHECK(!res, "%ld", res);
	set_value(HKEY_CLASSES_ROOT, NAME "2", NULL, "user");
	RegOverridePredefKey(HKEY_CLASSES_ROOT, NULL);
	CHECK(has_key(user, NAME "2") && !has_key(machine, NAME "2"));
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME "2", NULL, "user");
	cleanup();
}

/* ---- COM ---- */

struct object {
	IPersist IPersist_iface;
	CLSID clsid;
};

static LONG server_locks;
static DWORD server_thread;

static HRESULT WINAPI persist_QueryInterface(IPersist *iface, REFIID riid, void **out)
{
	*out = NULL;
	if (!IsEqualGUID(riid, &IID_IUnknown) && !IsEqualGUID(riid, &IID_IPersist))
		return E_NOINTERFACE;
	*out = iface;
	IPersist_AddRef(iface);
	return S_OK;
}

static ULONG WINAPI persist_AddRef(IPersist *iface)
{
	return InterlockedIncrement(&server_locks) + 1;
}

static ULONG WINAPI persist_Release(IPersist *iface)
{
	LONG locks = InterlockedDecrement(&server_locks);

	if (!locks)
		PostThreadMessageA(server_thread, WM_QUIT, 0, 0);
	return locks + 1;
}

static HRESULT WINAPI persist_GetClassID(IPersist *iface, CLSID *clsid)
{
	*clsid = CONTAINING_RECORD(iface, struct object, IPersist_iface)->clsid;
	return S_OK;
}

static IPersistVtbl persist_vtbl = {
	persist_QueryInterface, persist_AddRef, persist_Release, persist_GetClassID
};

static struct object server_object = { { &persist_vtbl } };

static HRESULT WINAPI factory_QueryInterface(IClassFactory *iface, REFIID riid, void **out)
{
	*out = NULL;
	if (!IsEqualGUID(riid, &IID_IUnknown) && !IsEqualGUID(riid, &IID_IClassFactory))
		return E_NOINTERFACE;
	*out = iface;
	return S_OK;
}

static ULONG WINAPI factory_AddRef(IClassFactory *iface)
{
	return 2;
}

static ULONG WINAPI factory_Release(IClassFactory *iface)
{
	return 1;
}

static HRESULT WINAPI factory_CreateInstance(IClassFactory *iface, IUnknown *outer, REFIID riid, void **out)
{
	return IPersist_QueryInterface(&server_object.IPersist_iface, riid, out);
}

static HRESULT WINAPI factory_LockServer(IClassFactory *iface, BOOL lock)
{
	return S_OK;
}

static IClassFactoryVtbl factory_vtbl = {
	factory_QueryInterface, factory_AddRef, factory_Release, factory_CreateInstance, factory_LockServer
};
static IClassFactory factory = { &factory_vtbl };

static int server(void)
{
	DWORD cookie;
	MSG msg;

	server_thread = GetCurrentThreadId();
	server_object.clsid = CLSID_Server;
	CoInitialize(NULL);
	CoRegisterClassObject(&CLSID_Server, (IUnknown *)&factory, CLSCTX_LOCAL_SERVER, REGCLS_MULTIPLEUSE, &cookie);
	SetTimer(NULL, 0, 30000, NULL);
	while (GetMessageA(&msg, NULL, 0, 0) > 0 && msg.message != WM_TIMER)
		DispatchMessageA(&msg);
	CoRevokeClassObject(cookie);
	CoUninitialize();
	return 0;
}

static void check_object(REFCLSID create, DWORD context, REFCLSID want)
{
	IPersist *persist = NULL;
	CLSID clsid = { 0 };
	HRESULT hr = CoCreateInstance(create, NULL, context, &IID_IPersist, (void **)&persist);

	CHECK(hr == S_OK, "%lx", hr);
	if (hr)
		return;
	hr = IPersist_GetClassID(persist, &clsid);
	CHECK(hr == S_OK && IsEqualGUID(&clsid, want), "%lx %08lx", hr, clsid.Data1);
	IPersist_Release(persist);
}

static void test_com(void)
{
	char path[MAX_PATH + 20];
	ICatInformation *info;
	ICatRegister *categories;
	IClassFactory *class_factory;
	IEnumGUID *enumerator;
	CATEGORYINFO category = { CATID_Test, 0x409, L"LSW test" };
	WCHAR *progid, *description;
	CLSID clsid;
	CATID catid = CATID_Test;
	HRESULT hr;

	/* nothing is there before */
	hr = CLSIDFromProgID(L"LswTest.Object", &clsid);
	CHECK(hr == CO_E_CLASSSTRING, "%lx", hr);
	hr = CoGetClassObject(&CLSID_Test, CLSCTX_INPROC_SERVER, NULL, &IID_IClassFactory, (void **)&class_factory);
	CHECK(hr == REGDB_E_CLASSNOTREG, "%lx", hr);

	/* a class in a DLL */
	sprintf(path, "%s\\testdll%d.dll", directory, (int)sizeof(void *) * 8);
	set_value(HKEY_CURRENT_USER, CLASSES "LswTest.Object\\CLSID", NULL, CLSID_STR);
	set_value(HKEY_CURRENT_USER, CLASSES "CLSID\\" CLSID_STR, NULL, "LSW test object");
	set_value(HKEY_CURRENT_USER, CLASSES "CLSID\\" CLSID_STR "\\ProgID", NULL, "LswTest.Object");
	set_value(HKEY_CURRENT_USER, CLASSES "CLSID\\" CLSID_STR "\\InprocServer32", NULL, path);
	set_value(HKEY_CURRENT_USER, CLASSES "CLSID\\" CLSID_STR "\\InprocServer32", "ThreadingModel", "Both");
	hr = CLSIDFromProgID(L"LswTest.Object", &clsid);
	CHECK(hr == S_OK && IsEqualGUID(&clsid, &CLSID_Test), "%lx", hr);
	hr = ProgIDFromCLSID(&CLSID_Test, &progid);
	CHECK(hr == S_OK, "%lx", hr);
	if (hr == S_OK) {
		CHECK(!wcscmp(progid, L"LswTest.Object"), "%ls", progid);
		CoTaskMemFree(progid);
	}
	hr = CoGetClassObject(&CLSID_Test, CLSCTX_INPROC_SERVER, NULL, &IID_IClassFactory, (void **)&class_factory);
	CHECK(hr == S_OK, "%lx", hr);
	if (hr == S_OK)
		IClassFactory_Release(class_factory);
	check_object(&CLSID_Test, CLSCTX_INPROC_SERVER, &CLSID_Test);
	hr = OleRegGetUserType(&CLSID_Test, USERCLASSTYPE_FULL, &progid);
	CHECK(hr == S_OK, "%lx", hr);
	if (hr == S_OK) {
		CHECK(!wcscmp(progid, L"LSW test object"), "%ls", progid);
		CoTaskMemFree(progid);
	}

	/* one that has priority over the machine's, whose DLL doesn't exist */
	set_value(HKEY_LOCAL_MACHINE, CLASSES "CLSID\\" CLSID_STR "\\InprocServer32", NULL, "C:\\missing.dll");
	CoFreeUnusedLibrariesEx(0, 0);
	check_object(&CLSID_Test, CLSCTX_INPROC_SERVER, &CLSID_Test);

	/* a class that is another one */
	set_value(HKEY_CURRENT_USER, CLASSES "CLSID\\" ALIAS_STR "\\TreatAs", NULL, CLSID_STR);
	hr = CoGetTreatAsClass(&CLSID_Alias, &clsid);
	CHECK(hr == S_OK && IsEqualGUID(&clsid, &CLSID_Test), "%lx", hr);
	check_object(&CLSID_Alias, CLSCTX_INPROC_SERVER, &CLSID_Test);

	/* a class in a program */
	sprintf(path, "\"%s\"", self);
	set_value(HKEY_CURRENT_USER, CLASSES "CLSID\\" SERVER_STR "\\LocalServer32", NULL, path);
	check_object(&CLSID_Server, CLSCTX_LOCAL_SERVER, &CLSID_Server);

	/* what marshals an interface */
	hr = CoGetPSClsid(&IID_Test, &clsid);
	CHECK(hr == REGDB_E_IIDNOTREG, "%lx", hr);
	set_value(HKEY_CURRENT_USER, CLASSES "Interface\\" IFACE_STR "\\ProxyStubClsid32", NULL, CLSID_STR);
	hr = CoGetPSClsid(&IID_Test, &clsid);
	CHECK(hr == S_OK && IsEqualGUID(&clsid, &CLSID_Test), "%lx", hr);

	/* categories */
	set_value(HKEY_CURRENT_USER, CLASSES "Component Categories\\" CATEGORY_STR, "409", "LSW test");
	set_value(HKEY_CURRENT_USER, CLASSES "CLSID\\" CLSID_STR "\\Implemented Categories\\" CATEGORY_STR, NULL, "");
	hr = CoCreateInstance(&CLSID_StdComponentCategoriesMgr, NULL, CLSCTX_INPROC_SERVER, &IID_ICatInformation,
			      (void **)&info);
	CHECK(hr == S_OK, "%lx", hr);
	if (hr == S_OK) {
		ULONG count = 0;

		hr = ICatInformation_GetCategoryDesc(info, &catid, 0x409, &description);
		CHECK(hr == S_OK && !wcscmp(description, L"LSW test"), "%lx", hr);
		if (hr == S_OK)
			CoTaskMemFree(description);
		hr = ICatInformation_EnumClassesOfCategories(info, 1, &catid, 0, NULL, &enumerator);
		CHECK(hr == S_OK, "%lx", hr);
		hr = IEnumGUID_Next(enumerator, 1, &clsid, &count);
		CHECK(hr == S_OK && count == 1 && IsEqualGUID(&clsid, &CLSID_Test), "%lx %lu", hr, count);
		IEnumGUID_Release(enumerator);
		hr = ICatInformation_QueryInterface(info, &IID_ICatRegister, (void **)&categories);
		CHECK(hr == S_OK, "%lx", hr);
		hr = ICatRegister_RegisterCategories(categories, 1, &category);
		CHECK(hr == S_OK, "%lx", hr);
		hr = ICatRegister_UnRegisterCategories(categories, 1, &catid);
		CHECK(hr == S_OK, "%lx", hr);
		ICatRegister_Release(categories);
		ICatInformation_Release(info);
	}
	cleanup();
	hr = CLSIDFromProgID(L"LswTest.Object", &clsid);
	CHECK(hr == CO_E_CLASSSTRING, "%lx", hr);
}

static void test_typelib(void)
{
	WCHAR path[MAX_PATH], where[MAX_PATH] = L"";
	const SYSKIND kind = sizeof(void *) == 8 ? SYS_WIN64 : SYS_WIN32;
	const char *library = "TypeLib\\" LIBRARY_STR "\\1.0\\0";
	const char *iface = "Interface\\" IFACE_STR "\\TypeLib";
	ICreateTypeLib2 *create = NULL;
	ICreateTypeInfo *type;
	ITypeLib *lib = NULL;
	BSTR str = NULL;
	CLSID clsid;
	HRESULT hr;

	GetTempPathW(ARRAYSIZE(path) - 20, path);
	wcscat(path, L"hkcr-test.tlb");
	hr = CreateTypeLib2(kind, path, &create);
	CHECK(hr == S_OK, "%lx", hr);
	ICreateTypeLib2_SetGuid(create, &LIBID_Test);
	ICreateTypeLib2_SetVersion(create, 1, 0);
	ICreateTypeLib2_SetName(create, L"LswTest");
	hr = ICreateTypeLib2_CreateTypeInfo(create, L"ITest", TKIND_DISPATCH, &type);
	CHECK(hr == S_OK, "%lx", hr);
	ICreateTypeInfo_SetGuid(type, &IID_Test);
	ICreateTypeInfo_LayOut(type);
	ICreateTypeInfo_Release(type);
	hr = ICreateTypeLib2_SaveAllChanges(create);
	CHECK(hr == S_OK, "%lx", hr);
	ICreateTypeLib2_Release(create);

	hr = LoadTypeLibEx(path, REGKIND_NONE, &lib);
	CHECK(hr == S_OK, "%lx", hr);
	if (hr)
		return;
	hr = RegisterTypeLibForUser(lib, path, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	ITypeLib_Release(lib);
	CHECK(has_key(user, library) && !has_key(machine, library));
	CHECK(has_key(HKEY_CLASSES_ROOT, iface));
	hr = CoGetPSClsid(&IID_Test, &clsid);
	CHECK(hr == S_OK && IsEqualGUID(&clsid, &CLSID_Dispatch), "%lx", hr);
	hr = QueryPathOfRegTypeLib(&LIBID_Test, 1, 0, 0, &str);
	CHECK(hr == S_OK && !_wcsicmp(str, path), "%lx", hr);
	SysFreeString(str);
	hr = LoadRegTypeLib(&LIBID_Test, 1, 0, 0, &lib);
	CHECK(hr == S_OK, "%lx", hr);
	if (hr == S_OK)
		ITypeLib_Release(lib);
	hr = UnRegisterTypeLibForUser(&LIBID_Test, 1, 0, 0, kind);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(!has_key(user, "TypeLib\\" LIBRARY_STR));
	hr = LoadRegTypeLib(&LIBID_Test, 1, 0, 0, &lib);
	CHECK(hr == TYPE_E_LIBNOTREGISTERED, "%lx", hr);

	/* the function that registers it for everybody still does */
	hr = LoadTypeLibEx(path, REGKIND_REGISTER, &lib);
	CHECK(hr == S_OK, "%lx", hr);
	if (hr == S_OK)
		ITypeLib_Release(lib);
	CHECK(!has_key(user, library) && has_key(machine, library));
	hr = UnRegisterTypeLib(&LIBID_Test, 1, 0, 0, kind);
	CHECK(hr == S_OK && !has_key(machine, library), "%lx", hr);
	wcscpy(where, path);
	DeleteFileW(where);
	cleanup();
}

/* ---- the shell ---- */

static char output[MAX_PATH], document[MAX_PATH];

/* wait for the arguments that "run" writes */
static const char *read_output(void)
{
	static char text[600];
	int i;

	for (i = 0; i < 200; i++) {
		HANDLE file = CreateFileA(output, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		DWORD size = 0;

		if (file != INVALID_HANDLE_VALUE) {
			ReadFile(file, text, sizeof(text) - 1, &size, NULL);
			CloseHandle(file);
			text[size] = 0;
			if (size && text[size - 1] == '\n') {
				text[size - 1] = 0;
				DeleteFileA(output);
				return text;
			}
		}
		Sleep(50);
	}
	return "(nothing)";
}

static int run(int argc, char **argv)
{
	FILE *file = fopen(argv[2], "wb");
	int i;

	if (!file)
		return 1;
	for (i = 3; i < argc; i++)
		fprintf(file, "[%s]", argv[i]);
	fprintf(file, "\n");
	return fclose(file);
}

static HRESULT invoke_verb(const char *path, const char *verb)
{
	CMINVOKECOMMANDINFO info = { sizeof(info) };
	WCHAR wide[MAX_PATH];
	IShellFolder *folder;
	IContextMenu *menu;
	LPITEMIDLIST pidl;
	LPCITEMIDLIST last;
	char text[80];
	HRESULT hr;
	HMENU popup;
	int i, found = 0;

	MultiByteToWideChar(CP_ACP, 0, path, -1, wide, ARRAYSIZE(wide));
	hr = SHParseDisplayName(wide, NULL, &pidl, 0, NULL);
	if (hr)
		return hr;
	hr = SHBindToParent(pidl, &IID_IShellFolder, (void **)&folder, &last);
	if (!hr) {
		hr = IShellFolder_GetUIObjectOf(folder, NULL, 1, &last, &IID_IContextMenu, NULL, (void **)&menu);
		if (!hr) {
			popup = CreatePopupMenu();
			IContextMenu_QueryContextMenu(menu, popup, 0, 1, 0x7fff, CMF_NORMAL);
			for (i = 0; i < GetMenuItemCount(popup); i++) {
				if (GetMenuStringA(popup, i, text, sizeof(text), MF_BYPOSITION) &&
				    strstr(text, "LSW test"))
					found++;
			}
			CHECK(found == 1, "%d", found);
			info.lpVerb = verb;
			info.nShow = SW_HIDE;
			hr = IContextMenu_InvokeCommand(menu, &info);
			DestroyMenu(popup);
			IContextMenu_Release(menu);
		}
		IShellFolder_Release(folder);
	}
	CoTaskMemFree(pidl);
	return hr;
}

static BOOL execute(const char *file, const char *verb)
{
	SHELLEXECUTEINFOA info = { sizeof(info) };

	info.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
	info.lpVerb = verb;
	info.lpFile = file;
	info.nShow = SW_HIDE;
	return ShellExecuteExA(&info);
}

static void register_file_type(void)
{
	char command[3 * MAX_PATH];

	set_value(HKEY_CURRENT_USER, CLASSES ".lsw-class", NULL, "LswTest.File");
	set_value(HKEY_CURRENT_USER, CLASSES ".lsw-class", "Content Type", "application/x-lsw-class");
	set_value(HKEY_CURRENT_USER, CLASSES "LswTest.File", NULL, "LSW test file");
	sprintf(command, "\"%s\" run \"%s\" open \"%%1\"", self, output);
	set_value(HKEY_CURRENT_USER, CLASSES "LswTest.File\\shell\\open\\command", NULL, command);
	set_value(HKEY_CURRENT_USER, CLASSES "LswTest.File\\shell\\lswverb", NULL, "LSW test verb");
	sprintf(command, "\"%s\" run \"%s\" verb \"%%1\"", self, output);
	set_value(HKEY_CURRENT_USER, CLASSES "LswTest.File\\shell\\lswverb\\command", NULL, command);
	/* a protocol */
	set_value(HKEY_CURRENT_USER, CLASSES "lsw-class", NULL, "URL:LSW test");
	set_value(HKEY_CURRENT_USER, CLASSES "lsw-class", "URL Protocol", "");
	sprintf(command, "\"%s\" run \"%s\" url \"%%1\"", self, output);
	set_value(HKEY_CURRENT_USER, CLASSES "lsw-class\\shell\\open\\command", NULL, command);
}

static void test_shell(void)
{
	char text[3 * MAX_PATH], want[MAX_PATH + 40];
	SHFILEINFOA info = { 0 };
	HANDLE file;
	DWORD len;
	HRESULT hr;

	file = CreateFileA(document, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	CloseHandle(file);
	register_file_type();
	SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);

	len = sizeof(text);
	hr = AssocQueryStringA(0, ASSOCSTR_EXECUTABLE, ".lsw-class", NULL, text, &len);
	CHECK(hr == S_OK && !_stricmp(text, self), "%lx %s", hr, text);
	len = sizeof(text);
	hr = AssocQueryStringA(0, ASSOCSTR_FRIENDLYDOCNAME, ".lsw-class", NULL, text, &len);
	CHECK(hr == S_OK && !strcmp(text, "LSW test file"), "%lx %s", hr, text);
	len = sizeof(text);
	hr = AssocQueryStringA(0, ASSOCSTR_CONTENTTYPE, ".lsw-class", NULL, text, &len);
	CHECK(hr == S_OK && !strcmp(text, "application/x-lsw-class"), "%lx %s", hr, text);
	CHECK(SHGetFileInfoA(document, 0, &info, sizeof(info), SHGFI_TYPENAME));
	CHECK(!strcmp(info.szTypeName, "LSW test file"), "%s", info.szTypeName);
	CHECK((INT_PTR)FindExecutableA(document, NULL, text) > 32 && !_stricmp(text, self), "%s", text);

	CHECK(execute(document, NULL));
	sprintf(want, "[open][%s]", document);
	strcpy(text, read_output());
	CHECK(!_stricmp(text, want), "%s", text);
	CHECK(execute(document, "lswverb"));
	sprintf(want, "[verb][%s]", document);
	strcpy(text, read_output());
	CHECK(!_stricmp(text, want), "%s", text);
	hr = invoke_verb(document, "lswverb");
	CHECK(hr == S_OK, "%lx", hr);
	strcpy(text, read_output());
	CHECK(!_stricmp(text, want), "%s", text);

	CHECK(execute("lsw-class:some/thing?x=1", NULL));
	strcpy(text, read_output());
	CHECK(!strncmp(text, "[url][lsw-class:some/thing?x=1", 30), "%s", text);

	/* for the user it is another program than for everybody */
	sprintf(want, "\"%s\" run \"%s\" machine \"%%1\"", self, output);
	set_value(machine, ".lsw-class", NULL, "LswTest.File");
	set_value(machine, "LswTest.File\\shell\\open\\command", NULL, want);
	CHECK(execute(document, "open"));
	strcpy(text, read_output());
	CHECK(!strncmp(text, "[open]", 6), "%s", text);
	RegDeleteTreeA(user, "LswTest.File");
	RegDeleteTreeA(user, ".lsw-class");
	CHECK(execute(document, "open"));
	strcpy(text, read_output());
	CHECK(!strncmp(text, "[machine]", 9), "%s", text);
	DeleteFileA(document);
	cleanup();
}

/* the output of a program */
static const char *command_output(const char *format, ...)
{
	static char text[10000];
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	HANDLE read, write;
	char command[600];
	DWORD size, len = 0;
	va_list args;

	va_start(args, format);
	vsprintf(command, format, args);
	va_end(args);
	CreatePipe(&read, &write, NULL, 0);
	SetHandleInformation(write, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdOutput = si.hStdError = write;
	if (!CreateProcessA(NULL, command, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
		CloseHandle(read);
		CloseHandle(write);
		return "(not started)";
	}
	CloseHandle(write);
	while (len < sizeof(text) - 1 && ReadFile(read, text + len, sizeof(text) - 1 - len, &size, NULL) && size)
		len += size;
	text[len] = 0;
	WaitForSingleObject(pi.hProcess, 30000);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	CloseHandle(read);
	return text;
}

static void test_commands(void)
{
	const char *text;

	register_file_type();
	text = command_output("cmd /c assoc .lsw-class");
	CHECK(strstr(text, ".lsw-class=LswTest.File"), "%s", text);
	text = command_output("cmd /c ftype LswTest.File");
	CHECK(strstr(text, "LswTest.File=") && strstr(text, " open \"%1\""), "%s", text);
	text = command_output("reg query HKCR\\LswTest.File\\shell");
	CHECK(strstr(text, "\\shell\\open") && strstr(text, "\\shell\\lswverb"), "%s", text);
	text = command_output("reg delete HKCR\\LswTest.File /f");
	CHECK(!has_key(user, "LswTest.File"), "%s", text);
	/* assoc writes for everybody, but here it finds the user's */
	command_output("cmd /c assoc .lsw-class=other");
	CHECK_VALUE(HKEY_CLASSES_ROOT, ".lsw-class", NULL, "other");
	cleanup();
}

static void test_transaction(void)
{
	HANDLE tx = CreateTransaction(NULL, NULL, 0, 0, 0, 0, NULL);
	char data[20];
	DWORD size;
	HKEY key;
	LONG res;

	CHECK(tx != INVALID_HANDLE_VALUE);
	set_value(user, NAME, "where", "user");
	set_value(machine, NAME, "machine only", "m");

	/* the user's key, with what the machine's has */
	res = RegOpenKeyTransactedA(HKEY_CLASSES_ROOT, NAME, 0, KEY_ALL_ACCESS, &key, tx, NULL);
	CHECK(!res && in_user(key), "%ld", res);
	res = RegSetValueExA(key, "where", 0, REG_SZ, (const BYTE *)"tx", 3);
	CHECK(!res, "%ld", res);
	size = sizeof(data);
	res = RegQueryValueExA(key, "where", NULL, NULL, (BYTE *)data, &size);
	CHECK(!res && !strcmp(data, "tx"), "%ld %s", res, data);
	size = sizeof(data);
	res = RegQueryValueExA(key, "machine only", NULL, NULL, (BYTE *)data, &size);
	CHECK(!res && !strcmp(data, "m"), "%ld %s", res, data);
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "where", "user");
	RegCloseKey(key);

	/* a new one is the machine's, and only there for the transaction */
	res = RegCreateKeyTransactedA(HKEY_CLASSES_ROOT, NAME "2", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, NULL, tx, NULL);
	CHECK(!res && in_machine(key), "%ld", res);
	res = RegSetValueExA(key, "where", 0, REG_SZ, (const BYTE *)"tx", 3);
	CHECK(!res, "%ld", res);
	RegCloseKey(key);
	CHECK(!has_key(HKEY_CLASSES_ROOT, NAME "2"));

	CHECK(CommitTransaction(tx));
	CloseHandle(tx);
	CHECK_VALUE(user, NAME, "where", "tx");
	CHECK_VALUE(machine, NAME, "where", "-");
	CHECK_VALUE(machine, NAME "2", "where", "tx");
	cleanup();
}

/* has to be the last one, there is no way back */
static void test_uncached(void)
{
	HKEY key;
	LONG res;

	set_value(user, NAME, "where", "user");
	set_value(machine, NAME, "where", "machine");
	set_value(machine, NAME, "machine only", "m");
	res = RegDisablePredefinedCacheEx();
	CHECK(!res, "%ld", res);
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "where", "user");
	CHECK_VALUE(HKEY_CLASSES_ROOT, NAME, "machine only", "m");
	set_value(HKEY_CLASSES_ROOT, NAME "2", "where", "machine");
	CHECK_VALUE(machine, NAME "2", "where", "machine");
	res = RegOpenKeyExA(HKEY_CLASSES_ROOT, NAME, 0, KEY_READ, &key);
	CHECK(!res && in_user(key), "%ld", res);
	CHECK_VALUE(key, NULL, "machine only", "m");
	RegCloseKey(key);
	cleanup();
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1 && !strcmp(argv[1], "child"))
		return child();
	if (argc > 3 && !strcmp(argv[1], "run"))
		return run(argc, argv);
	if (argc > 1 && (!_stricmp(argv[1], "-Embedding") || !_stricmp(argv[1], "/Embedding")))
		return server();

	GetModuleFileNameA(NULL, self, sizeof(self));
	strcpy(directory, self);
	*strrchr(directory, '\\') = 0;
	GetTempPathA(sizeof(output) - 20, output);
	strcpy(document, output);
	strcat(output, "hkcr-output.txt");
	strcat(document, "hkcr test.lsw-class");
	DeleteFileA(output);
	CoInitialize(NULL);
	if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Classes", 0, NULL, 0, KEY_ALL_ACCESS | KEY_WOW64_64KEY, NULL,
			    &user, NULL) ||
	    RegCreateKeyExA(HKEY_LOCAL_MACHINE, "Software\\Classes", 0, NULL, 0, KEY_ALL_ACCESS | KEY_WOW64_64KEY, NULL,
			    &machine, NULL)) {
		printf("cannot open the classes\n");
		return 1;
	}
	cleanup();

	RUN(test_values);
	RUN(test_keys);
	RUN(test_enumerate);
	RUN(test_handles);
	RUN(test_wow64);
	RUN(test_notify);
	RUN(test_token);
	RUN(test_override);
	RUN(test_com);
	RUN(test_typelib);
	RUN(test_shell);
	RUN(test_commands);
	RUN(test_transaction);
	RUN(test_uncached);

	cleanup();
	CoUninitialize();
	return finish("hkcr");
}
