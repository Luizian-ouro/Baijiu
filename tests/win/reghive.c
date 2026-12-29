/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Files with parts of the registry: saving, loading, private hives, restoring, replacing. */
#include "wintest.h"
#include <winreg.h>
#include <aclapi.h>
#include <sddl.h>
#include <wchar.h>

#define ROOT L"Software\\lsw-reghive"
#define BACKUP L"SeBackupPrivilege"
#define RESTORE L"SeRestorePrivilege"
#define NOT_A_HIVE ((NTSTATUS)0xc000015c)
#define CANNOT_DELETE ((NTSTATUS)0xc0000121)
#define DENIED ((NTSTATUS)0xc0000022)
#define PENDING ((NTSTATUS)0x00000103)

#ifndef REG_FORCE_UNLOAD
#define REG_FORCE_UNLOAD 1
#endif
#ifndef REG_PROCESS_APPKEY
#define REG_PROCESS_APPKEY 1
#endif
#ifndef REG_APP_HIVE
#define REG_APP_HIVE 0x10
#endif
#ifndef REG_LOAD_HIVE_OPEN_HANDLE
#define REG_LOAD_HIVE_OPEN_HANDLE 0x800
#endif

struct name_info {
	ULONG len;
	WCHAR name[1024];
};

NTSTATUS NTAPI NtQueryKey(HANDLE, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtOpenKey(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *);
NTSTATUS NTAPI NtFlushKey(HANDLE);
NTSTATUS NTAPI NtUnloadKey(OBJECT_ATTRIBUTES *);
static NTSTATUS (NTAPI *pNtUnloadKey2)(OBJECT_ATTRIBUTES *, ULONG);
static NTSTATUS (NTAPI *pNtUnloadKeyEx)(OBJECT_ATTRIBUTES *, HANDLE);
static NTSTATUS (NTAPI *pNtLoadKeyEx)(OBJECT_ATTRIBUTES *, OBJECT_ATTRIBUTES *, ULONG, HANDLE, HANDLE,
				      ACCESS_MASK, HANDLE *, IO_STATUS_BLOCK *);
static BOOLEAN (NTAPI *pRtlDosPathNameToNtPathName_U)(const WCHAR *, UNICODE_STRING *, WCHAR **, void *);

static HKEY root;
static WCHAR dir[MAX_PATH];
static char self[MAX_PATH];

static WCHAR *path(const WCHAR *name)
{
	static WCHAR buffers[4][MAX_PATH];
	static int next;
	WCHAR *ret = buffers[next++ % 4];

	swprintf(ret, MAX_PATH, L"%ls\\%ls", dir, name);
	return ret;
}

static void set_privilege(const WCHAR *name, BOOL enable)
{
	TOKEN_PRIVILEGES info = { 1 };
	HANDLE token;

	CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token));
	CHECK(LookupPrivilegeValueW(NULL, name, &info.Privileges[0].Luid));
	info.Privileges[0].Attributes = enable ? SE_PRIVILEGE_ENABLED : 0;
	CHECK(AdjustTokenPrivileges(token, FALSE, &info, 0, NULL, NULL));
	CHECK(GetLastError() == 0, "%lu", GetLastError());
	CloseHandle(token);
}

static UNICODE_STRING str(const WCHAR *s)
{
	UNICODE_STRING ret = { wcslen(s) * 2, wcslen(s) * 2 + 2, (WCHAR *)s };
	return ret;
}

static NTSTATUS unload(const WCHAR *name, ULONG flags, HANDLE event)
{
	UNICODE_STRING s = str(name);
	OBJECT_ATTRIBUTES attr = { .Length = sizeof(attr), .ObjectName = &s, .Attributes = OBJ_CASE_INSENSITIVE };

	if (event)
		return pNtUnloadKeyEx(&attr, event);
	return flags ? pNtUnloadKey2(&attr, flags) : NtUnloadKey(&attr);
}

static BYTE *read_whole(const WCHAR *name, DWORD *size)
{
	HANDLE file = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
				  OPEN_EXISTING, 0, NULL);
	BYTE *data;

	*size = 0;
	if (file == INVALID_HANDLE_VALUE)
		return NULL;
	*size = GetFileSize(file, NULL);
	data = malloc(*size + 1);
	if (!ReadFile(file, data, *size, size, NULL))
		*size = 0;
	CloseHandle(file);
	return data;
}

static BOOL write_whole(const WCHAR *name, const void *data, DWORD size)
{
	HANDLE file = CreateFileW(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	DWORD done = 0;

	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	WriteFile(file, data, size, &done, NULL);
	CloseHandle(file);
	return done == size;
}

/* the last handle of a private hive unloads it, which may take a moment */
static void wait_unloaded(const WCHAR *name)
{
	HANDLE file;
	int i;

	for (i = 0; i < 500; i++) {
		file = CreateFileW(name, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
		if (file != INVALID_HANDLE_VALUE) {
			CloseHandle(file);
			return;
		}
		Sleep(10);
	}
	CHECK(0, "%ls is still in use", name);
}

static void set_dword(HKEY key, const WCHAR *name, DWORD value)
{
	LONG ret = RegSetValueExW(key, name, 0, REG_DWORD, (BYTE *)&value, sizeof(value));
	CHECK(!ret, "%ld", ret);
}

static DWORD get_dword(HKEY key, const WCHAR *sub, const WCHAR *name)
{
	DWORD value = ~0u, size = sizeof(value);

	return RegGetValueW(key, sub, name, RRF_RT_REG_DWORD, NULL, &value, &size) ? ~0u : value;
}

/* compare everything in two keys */

static int differences;

static void differ(const WCHAR *where, const WCHAR *what)
{
	if (differences++ < 10)
		printf("  %ls: %ls\n", where, what);
}

static void compare_keys(HKEY a, HKEY b, const WCHAR *where, BOOL security)
{
	static BYTE data[2][2 << 20];
	WCHAR name[2][300], class[2][64], sub[1024];
	DWORD i, len[2], type[2], size[2], subkeys[2], values[2], sd_size[2];
	FILETIME times[2];
	HKEY keys[2] = { a, b }, subs[2];
	LONG ret[2];
	int n;

	for (n = 0; n < 2; n++) {
		len[n] = ARRAYSIZE(class[n]);
		class[n][0] = 0;
		ret[n] = RegQueryInfoKeyW(keys[n], class[n], &len[n], NULL, &subkeys[n], NULL, NULL, &values[n],
					  NULL, NULL, &sd_size[n], &times[n]);
		CHECK(!ret[n], "%ld", ret[n]);
	}
	if (wcscmp(class[0], class[1]))
		differ(where, L"class");
	if (subkeys[0] != subkeys[1])
		differ(where, L"number of keys");
	if (values[0] != values[1])
		differ(where, L"number of values");
	if (wcslen(where) && CompareFileTime(&times[0], &times[1]))
		differ(where, L"time");
	if (security) {
		static BYTE sd[2][4096];
		const DWORD info = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;

		for (n = 0; n < 2; n++) {
			size[n] = sizeof(sd[n]);
			ret[n] = RegGetKeySecurity(keys[n], info, sd[n], &size[n]);
			CHECK(!ret[n], "%ld", ret[n]);
		}
		if (size[0] != size[1] || memcmp(sd[0], sd[1], size[0]))
			differ(where, L"security");
	}
	for (i = 0; ; i++) {
		for (n = 0; n < 2; n++) {
			len[n] = ARRAYSIZE(name[n]);
			size[n] = sizeof(data[n]);
			ret[n] = RegEnumValueW(keys[n], i, name[n], &len[n], NULL, &type[n], data[n], &size[n]);
		}
		if (ret[0] != ret[1])
			differ(where, L"values");
		if (ret[0] || ret[1])
			break;
		if (len[0] != len[1] || wcscmp(name[0], name[1]) || type[0] != type[1] || size[0] != size[1] ||
		    memcmp(data[0], data[1], size[0]))
			differ(where, name[0]);
	}
	for (i = 0; ; i++) {
		for (n = 0; n < 2; n++) {
			len[n] = ARRAYSIZE(name[n]);
			ret[n] = RegEnumKeyExW(keys[n], i, name[n], &len[n], NULL, NULL, NULL, NULL);
		}
		if (ret[0] || ret[1]) {
			if (ret[0] != ret[1])
				differ(where, L"keys");
			break;
		}
		if (wcscmp(name[0], name[1]))
			differ(where, name[0]);
		swprintf(sub, ARRAYSIZE(sub), L"%ls\\%.100ls", where, name[0]);
		for (n = 0; n < 2; n++)
			ret[n] = RegOpenKeyExW(keys[n], name[n], REG_OPTION_OPEN_LINK, KEY_READ, &subs[n]);
		if (ret[0] || ret[1]) {
			differ(sub, L"can't open");
			continue;
		}
		compare_keys(subs[0], subs[1], sub, security);
		RegCloseKey(subs[0]);
		RegCloseKey(subs[1]);
	}
}

static int compare(HKEY a, HKEY b, BOOL security)
{
	differences = 0;
	compare_keys(a, b, L"", security);
	return differences;
}

/* a key with everything that there is */
static void fill_key(HKEY key)
{
	static const DWORD sizes[] = { 0, 1, 2, 3, 4, 5, 7, 8, 100, 4000, 4096, 16343, 16344, 16345, 32688, 32689,
				       70000, 1 << 20 };
	static const WCHAR *names[] = { L"\u00e4\u00f6\u00fc", L"\u65e5\u672c\u8a9e", L"a b", L"with/slash", L"[x]",
					L"\u20ac uro", L"UPPER", L"\u00ff", L"%s" };
	SECURITY_ATTRIBUTES sa = { sizeof(sa) };
	BYTE *data = malloc(1 << 20);
	WCHAR name[300];
	HKEY sub, sub2;
	DWORD i;
	LONG ret;

	for (i = 0; i < 1 << 20; i++)
		data[i] = i * 7 + (i >> 8);
	CHECK(!RegSetValueExW(key, NULL, 0, REG_SZ, (BYTE *)L"default", 16));
	for (i = 0; i < ARRAYSIZE(sizes); i++) {
		swprintf(name, ARRAYSIZE(name), L"size %lu", sizes[i]);
		CHECK(!RegSetValueExW(key, name, 0, REG_BINARY, data, sizes[i]));
	}
	for (i = 0; i <= 12; i++) {
		swprintf(name, ARRAYSIZE(name), L"type %lu", i);
		CHECK(!RegSetValueExW(key, name, 0, i, data, i * 4));
	}
	CHECK(!RegSetValueExW(key, L"odd type", 0, 0xdeadbeef, data, 9));
	for (i = 0; i < ARRAYSIZE(names); i++) {
		CHECK(!RegSetValueExW(key, names[i], 0, REG_SZ, (const BYTE *)names[i], wcslen(names[i]) * 2 + 2));
		CHECK(!RegCreateKeyW(key, names[i], &sub));
		set_dword(sub, names[i], i);
		RegCloseKey(sub);
	}
	wmemset(name, 'n', 255);
	name[255] = 0;
	CHECK(!RegCreateKeyW(key, name, &sub));
	CHECK(!RegSetValueExW(sub, name, 0, REG_EXPAND_SZ, (BYTE *)L"%PATH%", 14));
	RegCloseKey(sub);
	CHECK(!RegCreateKeyExW(key, L"class", 0, (WCHAR *)L"the class", 0, KEY_ALL_ACCESS, NULL, &sub, NULL));
	RegCloseKey(sub);
	CHECK(!RegCreateKeyExW(key, L"link", 0, NULL, REG_OPTION_CREATE_LINK, KEY_ALL_ACCESS, NULL, &sub, NULL));
	/* never let it point to anything that matters, it could get deleted by mistake */
	CHECK(!RegSetValueExW(sub, L"SymbolicLinkValue", 0, REG_LINK, (BYTE *)L"\\Registry\\Machine\\lsw-target", 56));
	RegCloseKey(sub);

	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAG:SYD:P(A;CI;KA;;;WD)(A;;KR;;;BU)", 1,
								    &sa.lpSecurityDescriptor, NULL));
	CHECK(!RegCreateKeyExW(key, L"secure", 0, NULL, 0, KEY_ALL_ACCESS, &sa, &sub, NULL));
	for (i = 0; i < 5; i++) {
		swprintf(name, ARRAYSIZE(name), L"same %lu", i);
		CHECK(!RegCreateKeyExW(sub, name, 0, NULL, 0, KEY_ALL_ACCESS, &sa, &sub2, NULL));
		RegCloseKey(sub2);
	}
	LocalFree(sa.lpSecurityDescriptor);
	{
		PSECURITY_DESCRIPTOR sd;
		WCHAR *text = NULL;

		CHECK(!GetSecurityInfo(sub, SE_REGISTRY_KEY, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
				       DACL_SECURITY_INFORMATION, NULL, NULL, NULL, NULL, &sd));
		CHECK(ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, 1, OWNER_SECURITY_INFORMATION |
				       GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &text, NULL));
		CHECK(text && !wcscmp(text, L"O:BAG:SYD:P(A;CI;KA;;;WD)(A;;KR;;;BU)"), "%ls", text);
		LocalFree(text);
		LocalFree(sd);
	}
	RegCloseKey(sub);

	/* lists of keys have several levels when they are long */
	CHECK(!RegCreateKeyW(key, L"many", &sub));
	for (i = 0; i < 3000; i++) {
		swprintf(name, ARRAYSIZE(name), i % 3 ? L"key %lu" : L"Another Key %lu", i);
		ret = RegCreateKeyW(sub, name, &sub2);
		if (ret)
			break;
		RegCloseKey(sub2);
		RegSetValueExW(sub, name, 0, REG_DWORD, (BYTE *)&i, 4);
	}
	CHECK(i == 3000);
	RegCloseKey(sub);

	CHECK(!RegCreateKeyExW(key, L"deep", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sub, NULL));
	for (i = 0; i < 100; i++) {
		CHECK(!RegCreateKeyW(sub, L"d", &sub2));
		RegCloseKey(sub);
		sub = sub2;
	}
	RegCloseKey(sub);
	free(data);
}

static void test_save(void)
{
	static const DWORD formats[] = { REG_STANDARD_FORMAT, REG_LATEST_FORMAT, REG_NO_COMPRESSION };
	HKEY key, loaded, sub;
	DWORD i, size;
	BYTE *data;
	LONG ret;

	CHECK(!RegCreateKeyW(root, L"save", &key));
	fill_key(key);
	CHECK(!RegCreateKeyExW(key, L"volatile", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &sub, NULL));
	RegCloseKey(sub);

	for (i = 0; i < ARRAYSIZE(formats); i++) {
		const WCHAR *file = path(i ? i > 1 ? L"nocomp" : L"latest" : L"standard");

		ret = RegSaveKeyExW(key, file, NULL, formats[i]);
		CHECK(!ret, "%ld", ret);
		CHECK(RegSaveKeyExW(key, file, NULL, formats[i]) == ERROR_ALREADY_EXISTS);
		data = read_whole(file, &size);
		CHECK(size > 4096 && !(size & 4095), "%lu", size);
		CHECK(!memcmp(data, "regf", 4) && !memcmp(data + 4096, "hbin", 4));
		CHECK(*(DWORD *)(data + 20) == 1 && *(DWORD *)(data + 24) == (i ? 5 : 3), "%lu", *(DWORD *)(data + 24));
		CHECK(*(DWORD *)(data + 40) + 4096 == size);
		CHECK(*(DWORD *)(data + 4) == *(DWORD *)(data + 8));
		free(data);

		ret = RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", file);
		CHECK(!ret, "%ld", ret);
		CHECK(!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"lsw-hive", 0, KEY_READ, &loaded));
		CHECK(RegOpenKeyExW(loaded, L"volatile", 0, KEY_READ, &sub) == ERROR_FILE_NOT_FOUND);
		if (i == 0)
			CHECK(!RegDeleteKeyW(key, L"volatile"));
		CHECK(!compare(key, loaded, TRUE), "%d", differences);
		CHECK(CreateFileW(file, GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE &&
		      GetLastError() == ERROR_SHARING_VIOLATION);
		CHECK(RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive") != 0);
		RegCloseKey(loaded);
		ret = RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive");
		CHECK(!ret, "%ld", ret);
		CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"lsw-hive", 0, KEY_READ, &loaded) == ERROR_FILE_NOT_FOUND);
	}
	CHECK(RegSaveKeyExW(key, path(L"none"), NULL, 0) == ERROR_INVALID_PARAMETER);
	CHECK(RegSaveKeyExW(key, path(L"none"), NULL, REG_STANDARD_FORMAT | REG_LATEST_FORMAT) == ERROR_INVALID_PARAMETER);
	CHECK(GetFileAttributesW(path(L"none")) == INVALID_FILE_ATTRIBUTES);
	CHECK(!RegSaveKeyW(key, path(L"plain"), NULL));
	data = read_whole(path(L"plain"), &size);
	CHECK(size > 4096 && *(DWORD *)(data + 24) == 3);
	free(data);

	set_privilege(BACKUP, FALSE);
	CHECK(RegSaveKeyW(key, path(L"none"), NULL) == ERROR_PRIVILEGE_NOT_HELD);
	CHECK(GetFileAttributesW(path(L"none")) == INVALID_FILE_ATTRIBUTES);
	set_privilege(BACKUP, TRUE);
	set_privilege(RESTORE, FALSE);
	CHECK(RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"plain")) == ERROR_PRIVILEGE_NOT_HELD);
	set_privilege(RESTORE, TRUE);
	RegCloseKey(key);
}

static void test_load(void)
{
	static const WCHAR name[] = L"\\Registry\\Machine\\lsw-hive";
	HKEY key, sub, other;
	NTSTATUS status;
	HANDLE event;
	DWORD size;
	BYTE *data;
	LONG ret;

	/* new files are created */
	ret = RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"new"));
	CHECK(!ret, "%ld", ret);
	CHECK(GetFileAttributesW(path(L"new")) != INVALID_FILE_ATTRIBUTES);
	CHECK(RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"new2")) != 0);
	CHECK(RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive2", path(L"new")) == ERROR_SHARING_VIOLATION);
	CHECK(!RegCreateKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive\\a\\b\\c", &key));
	set_dword(key, L"value", 1);
	CHECK(unload(name, 0, NULL) == CANNOT_DELETE);
	CHECK(unload(L"\\Registry\\Machine\\lsw-hive\\a", 0, NULL) != 0);
	CHECK(RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"lsw-hive\\a\\b\\c") == 0);
	CHECK(RegDeleteKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive") != 0);
	RegCloseKey(key);
	CHECK(!RegCreateKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive\\a\\b\\c", &key));
	set_dword(key, L"value", 2);

	/* NtFlushKey() writes the file */
	status = NtFlushKey(key);
	CHECK(!status, "%lx", status);
	RegCloseKey(key);
	status = unload(name, 0, NULL);
	CHECK(!status, "%lx", status);
	CHECK(!RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"new")));
	CHECK(get_dword(HKEY_LOCAL_MACHINE, L"lsw-hive\\a\\b\\c", L"value") == 2);

	/* unloading by force */
	CHECK(!RegOpenKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive\\a", &key));
	CHECK(!RegOpenKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive\\a", &other));
	set_dword(key, L"forced", 3);
	status = unload(name, REG_FORCE_UNLOAD, NULL);
	CHECK(!status, "%lx", status);
	CHECK(RegOpenKeyW(key, L"b", &sub) == ERROR_KEY_DELETED);
	CHECK(RegSetValueExW(key, L"x", 0, REG_SZ, NULL, 0) == ERROR_KEY_DELETED);
	RegCloseKey(key);
	RegCloseKey(other);

	/* unloading when the last handle is closed */
	CHECK(!RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"new")));
	CHECK(get_dword(HKEY_LOCAL_MACHINE, L"lsw-hive\\a", L"forced") == 3);
	CHECK(!RegOpenKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive\\a", &key));
	CHECK(!RegOpenKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive\\a\\b", &sub));
	event = CreateEventW(NULL, TRUE, FALSE, NULL);
	status = unload(name, 0, event);
	CHECK(status == PENDING, "%lx", status);
	RegCloseKey(key);
	CHECK(WaitForSingleObject(event, 50) == WAIT_TIMEOUT);
	set_dword(sub, L"late", 4);
	RegCloseKey(sub);
	CHECK(WaitForSingleObject(event, 2000) == WAIT_OBJECT_0);
	CHECK(RegOpenKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", &key) == ERROR_FILE_NOT_FOUND);
	CloseHandle(event);
	CHECK(!RegLoadKeyW(HKEY_USERS, L"lsw-hive", path(L"new")));
	CHECK(get_dword(HKEY_USERS, L"lsw-hive\\a\\b", L"late") == 4);
	CHECK(!RegUnLoadKeyW(HKEY_USERS, L"lsw-hive"));

	/* not hives */
	CHECK(unload(L"\\Registry\\Machine\\Software", 0, NULL) != 0);
	CHECK(unload(L"\\Registry\\Machine", REG_FORCE_UNLOAD, NULL) == DENIED);
	CHECK(RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive") == ERROR_FILE_NOT_FOUND);
	CHECK(write_whole(path(L"text"), "this is no hive, but it's a file that has a lot of contents", 59));
	ret = RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"text"));
	CHECK(ret == ERROR_NOT_REGISTRY_FILE || ret == ERROR_BADDB, "%ld", ret);
	CHECK(RegOpenKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", &key) == ERROR_FILE_NOT_FOUND);
	data = read_whole(path(L"text"), &size);
	CHECK(size == 59 && !memcmp(data, "this is no hive", 15));
	free(data);
	CHECK(RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", L"") == ERROR_INVALID_PARAMETER);
	CHECK(RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"no\\such\\dir")) == ERROR_PATH_NOT_FOUND);

	/* files that can't be written */
	SetFileAttributesW(path(L"new"), FILE_ATTRIBUTE_READONLY);
	ret = RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"new"));
	if (!ret) {
		CHECK(get_dword(HKEY_LOCAL_MACHINE, L"lsw-hive\\a\\b", L"late") == 4);
		CHECK(!RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive"));
	}
	SetFileAttributesW(path(L"new"), FILE_ATTRIBUTE_NORMAL);

	/* text files of earlier versions */
	{
		static const char text[] = "WINE REGISTRY Version 2\n;; All keys relative to \\\\Machine\\\\x\n\n"
			"[sub\\\\key] 1700000000\n#time=1da12345678900\n@=\"default\"\n\"num\"=dword:00000007\n";

		CHECK(write_whole(path(L"wine"), text, sizeof(text) - 1));
		ret = RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"wine"));
		CHECK(!ret, "%ld", ret);
		if (!ret) {
			CHECK(get_dword(HKEY_LOCAL_MACHINE, L"lsw-hive\\sub\\key", L"num") == 7);
			CHECK(!RegCreateKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive\\sub2", &key));
			RegCloseKey(key);
			CHECK(!RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive"));
			CHECK(!RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"wine")));
			CHECK(get_dword(HKEY_LOCAL_MACHINE, L"lsw-hive\\sub\\key", L"num") == 7);
			CHECK(!RegOpenKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive\\sub2", &key));
			RegCloseKey(key);
			CHECK(!RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive"));
		}
	}

	/* the handle of a hive that has just been loaded */
	{
		UNICODE_STRING key_name = str(name), file_name;
		OBJECT_ATTRIBUTES key_attr = { .Length = sizeof(key_attr), .ObjectName = &key_name, .Attributes = OBJ_CASE_INSENSITIVE };
		OBJECT_ATTRIBUTES file_attr = { .Length = sizeof(file_attr), .ObjectName = &file_name, .Attributes = OBJ_CASE_INSENSITIVE };
		HANDLE handle = NULL;

		CHECK(pRtlDosPathNameToNtPathName_U(path(L"new"), &file_name, NULL, NULL));
		status = pNtLoadKeyEx(&key_attr, &file_attr, REG_LOAD_HIVE_OPEN_HANDLE, NULL, NULL, KEY_READ, &handle, NULL);
		CHECK(!status && handle, "%lx", status);
		if (!status) {
			CHECK(get_dword(handle, L"a\\b", L"late") == 4);
			CHECK(RegSetValueExW(handle, L"x", 0, REG_SZ, NULL, 0) == ERROR_ACCESS_DENIED);
			RegCloseKey(handle);
			CHECK(!RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive"));
		}
	}
}

static HANDLE start_child(const char *mode, const WCHAR *file)
{
	PROCESS_INFORMATION process = { 0 };
	STARTUPINFOA startup = { sizeof(startup) };
	char cmd[2 * MAX_PATH + 100];

	sprintf(cmd, "\"%s\" %s \"%ls\"", self, mode, file);
	CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process));
	CloseHandle(process.hThread);
	return process.hProcess;
}

static DWORD end_child(HANDLE process)
{
	DWORD code = ~0u;

	CHECK(WaitForSingleObject(process, 60000) == WAIT_OBJECT_0);
	GetExitCodeProcess(process, &code);
	CloseHandle(process);
	return code;
}

static int child_app(const WCHAR *file)
{
	HKEY key;

	if (RegLoadAppKeyW(file, &key, KEY_ALL_ACCESS, 0, 0))
		return 1;
	if (get_dword(key, L"sub", L"value") != 5)
		return 2;
	set_dword(key, L"from child", 6);
	/* without closing the key */
	return 0;
}

static void test_app(void)
{
	const WCHAR *file = wcsdup(path(L"app"));
	struct name_info info;
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name;
	HKEY key, key2, sub;
	NTSTATUS status;
	HANDLE handle;
	ULONG size;
	LONG ret;

	set_privilege(BACKUP, FALSE);
	set_privilege(RESTORE, FALSE);

	key = NULL;
	ret = RegLoadAppKeyW(file, &key, KEY_ALL_ACCESS, 0, 0);
	CHECK(!ret && key, "%ld", ret);
	CHECK(!RegCreateKeyW(key, L"sub", &sub));
	set_dword(sub, L"value", 5);

	/* there's no way to it by name */
	memset(&info, 0, sizeof(info));
	status = NtQueryKey(key, 3, &info, sizeof(info) - 2, &size);
	CHECK(!status && !wcsnicmp(info.name, L"\\REGISTRY\\A\\", 12), "%lx %ls", status, info.name);
	name = str(info.name);
	InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
	status = NtOpenKey(&handle, KEY_READ, &attr);
	CHECK(status == DENIED, "%lx", status);
	info.name[11] = 0;
	name = str(info.name);
	status = NtOpenKey(&handle, KEY_READ, &attr);
	CHECK(status == DENIED, "%lx", status);

	/* others get the same hive */
	ret = RegLoadAppKeyW(file, &key2, KEY_READ, 0, 0);
	CHECK(!ret, "%ld", ret);
	CHECK(get_dword(key2, L"sub", L"value") == 5);
	CHECK(RegSetValueExW(key2, L"x", 0, REG_SZ, NULL, 0) == ERROR_ACCESS_DENIED);
	set_dword(key, L"both", 7);
	CHECK(get_dword(key2, NULL, L"both") == 7);
	RegCloseKey(key2);
	CHECK(RegLoadAppKeyW(file, &key2, KEY_READ, REG_PROCESS_APPKEY, 0) != 0);
	CHECK(end_child(start_child("app", file)) == 0);
	CHECK(get_dword(key, NULL, L"from child") == 6);

	/* it lives as long as there is any handle */
	RegCloseKey(key);
	CHECK(get_dword(sub, NULL, L"value") == 5);
	set_dword(sub, L"last", 8);
	ret = RegLoadAppKeyW(file, &key, KEY_READ, 0, 0);
	CHECK(!ret && get_dword(key, L"sub", L"last") == 8, "%ld", ret);
	RegCloseKey(sub);
	RegCloseKey(key);
	wait_unloaded(file);

	/* only for one */
	ret = RegLoadAppKeyW(file, &key, KEY_ALL_ACCESS, REG_PROCESS_APPKEY, 0);
	CHECK(!ret && get_dword(key, L"sub", L"last") == 8, "%ld", ret);
	CHECK(get_dword(key, NULL, L"from child") == 6);
	ret = RegLoadAppKeyW(file, &key2, KEY_READ, 0, 0);
	CHECK(ret == ERROR_SHARING_VIOLATION, "%ld", ret);
	CHECK(end_child(start_child("app", file)) == 1);
	RegCloseKey(key);
	wait_unloaded(file);

	/* the process may end without closing it */
	CHECK(end_child(start_child("app", file)) == 0);
	wait_unloaded(file);

	CHECK(RegLoadAppKeyW(file, &key, KEY_READ, 0, 1) == ERROR_INVALID_PARAMETER);
	CHECK(RegLoadAppKeyW(NULL, &key, KEY_READ, 0, 0) == ERROR_INVALID_PARAMETER);

	set_privilege(BACKUP, TRUE);
	set_privilege(RESTORE, TRUE);
}

static void test_restore(void)
{
	HKEY key, copy, sub, value_key;
	DWORD size, i;
	BYTE *data;
	LONG ret;

	CHECK(!RegOpenKeyW(root, L"save", &key));
	CHECK(!RegCreateKeyW(root, L"restore", &copy));
	set_dword(copy, L"old", 1);
	CHECK(!RegCreateKeyW(copy, L"old\\older", &sub));

	CHECK(RegRestoreKeyW(copy, path(L"missing"), 0) == ERROR_FILE_NOT_FOUND);
	CHECK(RegRestoreKeyW(copy, L"", 0) == ERROR_INVALID_PARAMETER);
	ret = RegRestoreKeyW(copy, path(L"text"), REG_FORCE_RESTORE);
	CHECK(ret == ERROR_NOT_REGISTRY_FILE || ret == ERROR_BADDB, "%ld", ret);
	CHECK(RegRestoreKeyW(copy, path(L"latest"), 0) != 0);
	CHECK(RegRestoreKeyW(copy, path(L"latest"), REG_WHOLE_HIVE_VOLATILE) != 0);
	CHECK(get_dword(copy, NULL, L"old") == 1);

	/* a damaged file */
	data = read_whole(path(L"latest"), &size);
	memset(data + 0x1030, 0xcc, 0x800);
	CHECK(write_whole(path(L"damaged"), data, size));
	free(data);
	ret = RegRestoreKeyW(copy, path(L"damaged"), REG_FORCE_RESTORE);
	CHECK(ret != 0, "%ld", ret);
	CHECK(get_dword(copy, NULL, L"old") == 1);

	ret = RegRestoreKeyW(copy, path(L"latest"), REG_FORCE_RESTORE);
	CHECK(!ret, "%ld", ret);
	CHECK(RegSetValueExW(sub, L"x", 0, REG_SZ, NULL, 0) == ERROR_KEY_DELETED);
	RegCloseKey(sub);
	CHECK(!compare(key, copy, TRUE), "%d", differences);

	set_dword(copy, L"old", 1);
	ret = RegRestoreKeyW(copy, path(L"standard"), 0);
	CHECK(!ret, "%ld", ret);
	CHECK(!compare(key, copy, TRUE), "%d", differences);

	/* into the root of a hive, and what's written of it */
	CHECK(!RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"new")));
	CHECK(!RegOpenKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", &value_key));
	ret = RegRestoreKeyW(value_key, path(L"nocomp"), 0);
	CHECK(!ret, "%ld", ret);
	RegCloseKey(value_key);
	CHECK(!RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive"));
	for (i = 0; i < 2; i++) {
		CHECK(!RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"new")));
		CHECK(!RegOpenKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", &value_key));
		CHECK(!compare(key, value_key, TRUE), "%d", differences);
		set_dword(value_key, L"more", 1);  /* so that it's written once more */
		CHECK(!RegDeleteValueW(value_key, L"more"));
		RegCloseKey(value_key);
		CHECK(!RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive"));
	}
	RegCloseKey(copy);
	RegCloseKey(key);
}

/* what a link points to isn't deleted together with the link */
static void test_links(void)
{
	static const WCHAR target[] = L"\\Registry\\Machine\\lsw-target";
	HKEY key, sub;

	CHECK(!RegCreateKeyW(HKEY_LOCAL_MACHINE, L"lsw-target\\sub", &key));
	set_dword(key, L"value", 9);
	RegCloseKey(key);
	CHECK(!RegCreateKeyW(root, L"links", &key));
	CHECK(!RegCreateKeyExW(key, L"link", 0, NULL, REG_OPTION_CREATE_LINK, KEY_ALL_ACCESS, NULL, &sub, NULL));
	CHECK(!RegSetValueExW(sub, L"SymbolicLinkValue", 0, REG_LINK, (BYTE *)target, sizeof(target) - 2));
	RegCloseKey(sub);
	CHECK(get_dword(key, L"link\\sub", L"value") == 9);
	RegCloseKey(key);
	CHECK(!RegDeleteTreeW(root, L"links"));
	CHECK(RegOpenKeyW(root, L"links", &key) == ERROR_FILE_NOT_FOUND);
	CHECK(get_dword(HKEY_LOCAL_MACHINE, L"lsw-target\\sub", L"value") == 9);
	CHECK(!RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"lsw-target"));
}

static void test_replace(void)
{
	HKEY key;
	LONG ret;

	CHECK(!RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"current")));
	CHECK(!RegCreateKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive\\sub", &key));
	set_dword(key, L"version", 1);
	RegCloseKey(key);
	CHECK(!RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive2", path(L"next")));
	CHECK(!RegCreateKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive2\\sub", &key));
	set_dword(key, L"version", 2);
	RegCloseKey(key);
	CHECK(RegReplaceKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"next"), path(L"old")) == ERROR_SHARING_VIOLATION);
	CHECK(!RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive2"));

	CHECK(RegReplaceKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"text"), path(L"old")) != 0);
	CHECK(GetFileAttributesW(path(L"old")) == INVALID_FILE_ATTRIBUTES);
	CHECK(RegReplaceKeyW(HKEY_LOCAL_MACHINE, L"Software", path(L"next"), path(L"old")) != 0);
	CHECK(GetFileAttributesW(path(L"old")) == INVALID_FILE_ATTRIBUTES);

	ret = RegReplaceKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"next"), path(L"old"));
	CHECK(!ret, "%ld", ret);
	CHECK(GetFileAttributesW(path(L"next")) == INVALID_FILE_ATTRIBUTES);
	/* the new contents are for the next time */
	CHECK(get_dword(HKEY_LOCAL_MACHINE, L"lsw-hive\\sub", L"version") == 1);
	CHECK(!RegOpenKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive\\sub", &key));
	set_dword(key, L"later", 1);
	RegCloseKey(key);
	CHECK(!RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive"));
	CHECK(!RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"current")));
	CHECK(get_dword(HKEY_LOCAL_MACHINE, L"lsw-hive\\sub", L"version") == 2);
	CHECK(!RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive"));
	CHECK(!RegLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive", path(L"old")));
	CHECK(get_dword(HKEY_LOCAL_MACHINE, L"lsw-hive\\sub", L"version") == 1);
	CHECK(get_dword(HKEY_LOCAL_MACHINE, L"lsw-hive\\sub", L"later") == 1);
	CHECK(!RegUnLoadKeyW(HKEY_LOCAL_MACHINE, L"lsw-hive"));
}

/* damaged files may fail to load, but mustn't do any harm */
static void test_damaged(void)
{
	DWORD size, i, j, loaded = 0;
	BYTE *orig, *data;
	HKEY key, sub;
	LONG ret;

	CHECK(!RegCreateKeyW(root, L"small", &key));
	for (i = 0; i < 20; i++) {
		WCHAR name[20];

		swprintf(name, ARRAYSIZE(name), L"key %lu", i);
		CHECK(!RegCreateKeyExW(key, name, 0, (WCHAR *)L"class", 0, KEY_ALL_ACCESS, NULL, &sub, NULL));
		set_dword(sub, name, i);
		CHECK(!RegSetValueExW(sub, L"text", 0, REG_SZ, (BYTE *)L"some more text", 30));
		RegCloseKey(sub);
	}
	CHECK(!RegSaveKeyExW(key, path(L"small"), NULL, REG_LATEST_FORMAT));
	RegCloseKey(key);
	orig = read_whole(path(L"small"), &size);
	data = malloc(size);
	srand(1);
	for (i = 0; i < 1500; i++) {
		DWORD count = 1 + rand() % 8, len = size;

		memcpy(data, orig, size);
		for (j = 0; j < count; j++) {
			DWORD pos = i % 5 ? 4096 + rand() % 3500 : rand() % 512;

			if (i % 3)
				data[pos] = rand();
			else
				*(DWORD *)(data + (pos & ~3)) = rand() % 4 ? rand() % 5000 : ~0u << (rand() % 32);
		}
		if (i % 5) {  /* it would be too simple otherwise */
			DWORD sum = 0;

			for (j = 0; j < 508; j += 4)
				sum ^= *(DWORD *)(data + j);
			*(DWORD *)(data + 508) = sum == ~0u ? ~1u : sum ? sum : 1;
		}
		if (!(i % 7))
			len = rand() % size;
		CHECK(write_whole(path(L"fuzz"), data, len));
		ret = RegLoadAppKeyW(path(L"fuzz"), &key, KEY_READ, 0, 0);
		if (ret)
			continue;
		loaded++;
		for (j = 0; j < 30; j++) {
			WCHAR name[300];
			DWORD name_len = ARRAYSIZE(name);

			RegEnumKeyExW(key, j, name, &name_len, NULL, NULL, NULL, NULL);
		}
		RegCloseKey(key);
	}
	printf("  %lu of %lu damaged files loaded\n", loaded, i);
	free(orig);
	free(data);
}

static void delete_files(void)
{
	WIN32_FIND_DATAW data;
	HANDLE find = FindFirstFileW(path(L"*"), &data);

	if (find == INVALID_HANDLE_VALUE)
		return;
	do {
		DeleteFileW(path(data.cFileName));
	} while (FindNextFileW(find, &data));
	FindClose(find);
}

/* print the contents of a file, for comparisons with other programs */
static void dump_key(HKEY key, const WCHAR *where)
{
	static BYTE data[8 << 20];
	static WCHAR name[16384];
	WCHAR sub[2048];
	DWORD i, j, len, type, size;
	HKEY child;

	for (i = 0; ; i++) {
		len = ARRAYSIZE(name);
		size = sizeof(data);
		if (RegEnumValueW(key, i, name, &len, NULL, &type, data, &size))
			break;
		printf("V ");
		for (j = 0; where[j]; j++)
			printf("%04x", where[j]);
		printf(" ");
		for (j = 0; j < len; j++)
			printf("%04x", name[j]);
		printf(" %lx %lu ", type, size);
		for (j = 0; j < size; j++)
			printf("%02x", data[j]);
		printf("\n");
	}
	for (i = 0; ; i++) {
		FILETIME time;

		len = ARRAYSIZE(name);
		if (RegEnumKeyExW(key, i, name, &len, NULL, NULL, NULL, &time))
			break;
		swprintf(sub, ARRAYSIZE(sub), L"%ls\\%ls", where, name);
		printf("K ");
		for (j = 0; sub[j]; j++)
			printf("%04x", sub[j]);
		printf(" %08lx%08lx\n", time.dwHighDateTime, time.dwLowDateTime);
		if (RegOpenKeyExW(key, name, REG_OPTION_OPEN_LINK, KEY_READ, &child)) {
			printf("can't open\n");
			continue;
		}
		dump_key(child, sub);
		RegCloseKey(child);
	}
}

int main(int argc, char **argv)
{
	HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	WCHAR arg[MAX_PATH];
	HKEY key;

	GetModuleFileNameA(NULL, self, sizeof(self));
	if (argc > 2) {
		MultiByteToWideChar(CP_ACP, 0, argv[2], -1, arg, ARRAYSIZE(arg));
		if (!strcmp(argv[1], "app"))
			return child_app(arg);
		if (!strcmp(argv[1], "dump")) {
			LONG ret = RegLoadAppKeyW(arg, &key, KEY_READ, 0, 0);

			if (ret) {
				printf("error %ld\n", ret);
				return 1;
			}
			dump_key(key, L"");
			return 0;
		}
	}

	pNtUnloadKey2 = (void *)GetProcAddress(ntdll, "NtUnloadKey2");
	pNtUnloadKeyEx = (void *)GetProcAddress(ntdll, "NtUnloadKeyEx");
	pNtLoadKeyEx = (void *)GetProcAddress(ntdll, "NtLoadKeyEx");
	pRtlDosPathNameToNtPathName_U = (void *)GetProcAddress(ntdll, "RtlDosPathNameToNtPathName_U");

	GetTempPathW(ARRAYSIZE(dir), dir);
	wcscat(dir, L"lsw-reghive");
	CreateDirectoryW(dir, NULL);
	delete_files();
	RegDeleteTreeW(HKEY_CURRENT_USER, ROOT);
	CHECK(!RegCreateKeyW(HKEY_CURRENT_USER, ROOT, &root));
	set_privilege(BACKUP, TRUE);
	set_privilege(RESTORE, TRUE);

	RUN(test_save);
	RUN(test_load);
	RUN(test_app);
	RUN(test_restore);
	RUN(test_replace);
	RUN(test_links);
	RUN(test_damaged);

	RegCloseKey(root);
	RegDeleteTreeW(HKEY_CURRENT_USER, ROOT);
	if (!getenv("LSW_KEEP_FILES")) {
		delete_files();
		RemoveDirectoryW(dir);
	}
	return finish("reghive");
}
