/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* offreg.dll: files with parts of the registry, without the registry. */
#include "wintest.h"
#include <winreg.h>
#include <sddl.h>
#include <wchar.h>

typedef void *ORHKEY;

#define FUNCTIONS \
	F(ORCloseHive, (ORHKEY)) \
	F(ORCloseKey, (ORHKEY)) \
	F(ORCreateHive, (ORHKEY *)) \
	F(ORCreateKey, (ORHKEY, const WCHAR *, WCHAR *, DWORD, PSECURITY_DESCRIPTOR, ORHKEY *, DWORD *)) \
	F(ORDeleteKey, (ORHKEY, const WCHAR *)) \
	F(ORDeleteValue, (ORHKEY, const WCHAR *)) \
	F(OREnumKey, (ORHKEY, DWORD, WCHAR *, DWORD *, WCHAR *, DWORD *, FILETIME *)) \
	F(OREnumValue, (ORHKEY, DWORD, WCHAR *, DWORD *, DWORD *, BYTE *, DWORD *)) \
	F(ORGetKeySecurity, (ORHKEY, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR, DWORD *)) \
	F(ORGetValue, (ORHKEY, const WCHAR *, const WCHAR *, DWORD *, void *, DWORD *)) \
	F(ORGetVersion, (DWORD *, DWORD *)) \
	F(ORGetVirtualFlags, (ORHKEY, DWORD *)) \
	F(OROpenHive, (const WCHAR *, ORHKEY *)) \
	F(OROpenKey, (ORHKEY, const WCHAR *, ORHKEY *)) \
	F(ORQueryInfoKey, (ORHKEY, WCHAR *, DWORD *, DWORD *, DWORD *, DWORD *, DWORD *, DWORD *, DWORD *, \
			   DWORD *, FILETIME *)) \
	F(ORSaveHive, (ORHKEY, const WCHAR *, DWORD, DWORD)) \
	F(ORSetKeySecurity, (ORHKEY, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR)) \
	F(ORSetValue, (ORHKEY, const WCHAR *, DWORD, const BYTE *, DWORD)) \
	F(ORSetVirtualFlags, (ORHKEY, DWORD)) \
	F(OROpenHiveByHandle, (HANDLE, ORHKEY *)) \
	F(ORRenameKey, (ORHKEY, const WCHAR *))

#define F(name, args) static DWORD (WINAPI *p##name) args;
FUNCTIONS
#undef F

static WCHAR dir[MAX_PATH];

static WCHAR *path(const WCHAR *name)
{
	static WCHAR buffers[4][MAX_PATH];
	static int next;
	WCHAR *ret = buffers[next++ % 4];

	swprintf(ret, MAX_PATH, L"%ls\\%ls", dir, name);
	return ret;
}

static DWORD get_dword(ORHKEY key, const WCHAR *sub, const WCHAR *name)
{
	DWORD value = 0xdeadbeef, size = sizeof(value), type = 0, ret;

	ret = pORGetValue(key, sub, name, &type, &value, &size);
	return !ret && type == REG_DWORD ? value : 0xdeadbeef;
}

static void set_dword(ORHKEY key, const WCHAR *name, DWORD value)
{
	DWORD ret = pORSetValue(key, name, REG_DWORD, (BYTE *)&value, sizeof(value));
	CHECK(!ret, "%lu", ret);
}

static WCHAR *get_sddl(ORHKEY key)
{
	const SECURITY_INFORMATION info = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
					  DACL_SECURITY_INFORMATION;
	static WCHAR ret[1024];
	DWORD size = 0, err;
	WCHAR *text = NULL;
	void *sd;

	ret[0] = 0;
	err = pORGetKeySecurity(key, info, NULL, &size);
	CHECK((!err || err == ERROR_INSUFFICIENT_BUFFER) && size, "%lu %lu", err, size);
	sd = malloc(size);
	size--;
	CHECK((err = pORGetKeySecurity(key, info, sd, &size)) == ERROR_INSUFFICIENT_BUFFER, "%lu", err);
	CHECK(!(err = pORGetKeySecurity(key, info, sd, &size)), "%lu", err);
	if (ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, 1, info, &text, NULL))
		lstrcpynW(ret, text, ARRAYSIZE(ret));
	LocalFree(text);
	free(sd);
	return ret;
}

static void test_keys(void)
{
	DWORD ret, disp, len, class_len, count, max_key, max_class, values, max_value, max_data, sd_len, i;
	WCHAR name[300], class[300], last[300];
	ORHKEY hive = NULL, key, key2, sub;
	FILETIME time;

	CHECK(!(ret = pORCreateHive(&hive)), "%lu", ret);
	CHECK(hive != NULL);

	CHECK(!(ret = pORCreateKey(hive, L"Software\\Vendor\\Product", (WCHAR *)L"Kind", 0, NULL, &key, &disp)), "%lu", ret);
	CHECK(disp == REG_CREATED_NEW_KEY, "%lu", disp);
	CHECK(!(ret = pORCreateKey(hive, L"SOFTWARE\\vendor\\product", NULL, 0, NULL, &key2, &disp)), "%lu", ret);
	CHECK(disp == REG_OPENED_EXISTING_KEY, "%lu", disp);
	CHECK(!(ret = pORCloseKey(key2)), "%lu", ret);

	/* not the root key, not by any name */
	CHECK((ret = pORCreateKey(hive, L"", NULL, 0, NULL, &key2, NULL)) == ERROR_INVALID_PARAMETER, "%lu", ret);
	CHECK((ret = pOROpenKey(hive, NULL, &key2)) == ERROR_INVALID_PARAMETER, "%lu", ret);
	CHECK((ret = pORCreateKey(hive, NULL, NULL, 0, NULL, &key2, NULL)) == ERROR_INVALID_PARAMETER, "%lu", ret);
	CHECK((ret = pOROpenKey(hive, L"Software\\Nobody", &key2)) == ERROR_FILE_NOT_FOUND, "%lu", ret);
	CHECK((ret = pORDeleteKey(hive, NULL)) == ERROR_INVALID_PARAMETER, "%lu", ret);
	CHECK((ret = pORCreateKey(hive, L"volatile", NULL, REG_OPTION_VOLATILE, NULL, &key2, NULL)) ==
	      ERROR_INVALID_PARAMETER, "%lu", ret);

	/* without a name it's the same handle once more */
	CHECK(!(ret = pOROpenKey(key, NULL, &key2)), "%lu", ret);
	CHECK(key2 == key, "%p %p", key2, key);
	CHECK(!(ret = pORCloseKey(key2)), "%lu", ret);

	/* they can be enumerated, each one once */
	for (i = 0; i < 1000; i++) {
		swprintf(name, 300, L"Key %u", (i * 377) % 1000);
		CHECK(!(ret = pORCreateKey(key, name, i == 7 ? (WCHAR *)L"seven" : NULL, 0, NULL, &sub, &disp)), "%lu", ret);
		CHECK(disp == REG_CREATED_NEW_KEY, "%lu", disp);
		set_dword(sub, L"number", (i * 377) % 1000);
		pORCloseKey(sub);
	}
	last[0] = 0;
	for (i = 0;; i++) {
		len = ARRAYSIZE(name);
		class_len = ARRAYSIZE(class);
		if ((ret = pOREnumKey(key, i, name, &len, class, &class_len, &time)))
			break;
		CHECK(len == wcslen(name) && class_len == wcslen(class), "%lu %lu", len, class_len);
		CHECK(time.dwHighDateTime > 0x01d00000, "%lx", time.dwHighDateTime);
		CHECK(_wcsicmp(name, last), "%ls twice", name);
		CHECK(get_dword(key, name, L"number") == (DWORD)_wtoi(name + 4), "%ls", name);
		wcscpy(last, name);
	}
	CHECK(ret == ERROR_NO_MORE_ITEMS && i == 1000, "%lu %lu", ret, i);
	len = 3;
	CHECK((ret = pOREnumKey(key, 0, name, &len, NULL, NULL, NULL)) == ERROR_MORE_DATA, "%lu", ret);

	set_dword(key, L"a value", 1);
	CHECK(!(ret = pORSetValue(key, L"longer value", REG_SZ, (BYTE *)L"some text", 20)), "%lu", ret);
	class_len = ARRAYSIZE(class);
	ret = pORQueryInfoKey(key, class, &class_len, &count, &max_key, &max_class, &values, &max_value, &max_data,
			      &sd_len, &time);
	CHECK(!ret, "%lu", ret);
	CHECK(!wcscmp(class, L"Kind") && class_len == 4, "%ls %lu", class, class_len);
	CHECK(count == 1000 && max_key == 7 && max_class == 5, "%lu %lu %lu", count, max_key, max_class);
	CHECK(values == 2 && max_value == 12 && max_data == 20 && sd_len > 20, "%lu %lu %lu %lu", values, max_value,
	      max_data, sd_len);
	class_len = 4;
	ret = pORQueryInfoKey(key, class, &class_len, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
	CHECK(ret == ERROR_MORE_DATA && class_len == 4, "%lu %lu", ret, class_len);
	CHECK((ret = pORQueryInfoKey(key, class, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL)) ==
	      ERROR_INVALID_PARAMETER, "%lu", ret);

	/* deleting */
	CHECK((ret = pORDeleteKey(hive, L"Software\\Vendor\\Product")) == ERROR_KEY_HAS_CHILDREN, "%lu", ret);
	CHECK((ret = pORDeleteKey(key, L"nothing")) == ERROR_FILE_NOT_FOUND, "%lu", ret);
	CHECK(!(ret = pOROpenKey(key, L"Key 5", &sub)), "%lu", ret);
	CHECK(!(ret = pORDeleteKey(key, L"KEY 5")), "%lu", ret);
	CHECK((ret = pORSetValue(sub, L"x", REG_DWORD, (BYTE *)&i, 4)) == ERROR_KEY_DELETED, "%lu", ret);
	CHECK((ret = pOROpenKey(sub, L"", &key2)) == ERROR_KEY_DELETED, "%lu", ret);
	CHECK((ret = pOROpenKey(key, L"Key 5", &key2)) == ERROR_FILE_NOT_FOUND, "%lu", ret);
	CHECK(!(ret = pORCloseKey(sub)), "%lu", ret);
	CHECK(!(ret = pOROpenKey(key, L"Key 6", &sub)), "%lu", ret);
	CHECK(!(ret = pORDeleteKey(sub, NULL)), "%lu", ret);
	CHECK(!(ret = pORCloseKey(sub)), "%lu", ret);
	CHECK(!pORQueryInfoKey(key, NULL, NULL, &count, NULL, NULL, NULL, NULL, NULL, NULL, NULL) && count == 998, "%lu", count);

	if (pORRenameKey) {
		CHECK(!(ret = pOROpenKey(key, L"Key 7", &sub)), "%lu", ret);
		CHECK((ret = pORRenameKey(sub, L"Key 8")) != 0);
		CHECK(!(ret = pORRenameKey(sub, L"Another name")), "%lu", ret);
		CHECK(get_dword(key, L"another name", L"number") == 7);
		CHECK((ret = pOROpenKey(key, L"Key 7", &key2)) == ERROR_FILE_NOT_FOUND, "%lu", ret);
		pORCloseKey(sub);
	}

	/* everything goes with the hive, also with open handles */
	CHECK(!(ret = pORCloseHive(hive)), "%lu", ret);
}

static void test_values(void)
{
	static const WCHAR unterminated[] = { 'a','b','c' };
	DWORD ret, type, size, len, i;
	BYTE data[64], *big, *copy;
	ORHKEY hive, key;
	WCHAR name[300];

	CHECK(!pORCreateHive(&hive));
	CHECK(!pORCreateKey(hive, L"values", NULL, 0, NULL, &key, NULL));

	CHECK((ret = pORGetValue(key, NULL, NULL, NULL, NULL, NULL)) == ERROR_FILE_NOT_FOUND, "%lu", ret);
	CHECK(!(ret = pORSetValue(key, NULL, REG_SZ, (BYTE *)L"default", 16)), "%lu", ret);
	size = sizeof(data);
	CHECK(!(ret = pORGetValue(hive, L"values", L"", &type, data, &size)), "%lu", ret);
	CHECK(type == REG_SZ && size == 16 && !memcmp(data, L"default", 16), "%lu %lu", type, size);
	size = 0;
	CHECK(!(ret = pORGetValue(key, NULL, L"", NULL, NULL, &size)) && size == 16, "%lu %lu", ret, size);
	size = 15;
	CHECK((ret = pORGetValue(key, NULL, L"", NULL, data, &size)) == ERROR_MORE_DATA && size == 16, "%lu %lu", ret, size);
	CHECK((ret = pORGetValue(key, NULL, L"", NULL, data, NULL)) == ERROR_INVALID_PARAMETER, "%lu", ret);

	/* strings get their terminators */
	CHECK(!pORSetValue(key, L"text", REG_SZ, (BYTE *)unterminated, 6));
	memset(data, 0xcc, sizeof(data));
	size = sizeof(data);
	CHECK(!(ret = pORGetValue(key, NULL, L"TEXT", &type, data, &size)) && size == 8, "%lu %lu", ret, size);
	CHECK(!memcmp(data, L"abc", 8) && data[8] == 0xcc);
	size = 6;
	CHECK((ret = pORGetValue(key, NULL, L"text", &type, data, &size)) == ERROR_MORE_DATA && size == 8, "%lu %lu", ret, size);
	size = sizeof(data);
	len = ARRAYSIZE(name);
	CHECK(!(ret = pOREnumValue(key, 1, name, &len, &type, data, &size)), "%lu", ret);
	CHECK(!wcscmp(name, L"text") && len == 4 && type == REG_SZ && size == 6, "%ls %lu %lu %lu", name, len, type, size);
	len = 4;
	CHECK((ret = pOREnumValue(key, 1, name, &len, NULL, NULL, NULL)) == ERROR_MORE_DATA, "%lu", ret);
	len = ARRAYSIZE(name);
	CHECK((ret = pOREnumValue(key, 2, name, &len, NULL, NULL, NULL)) == ERROR_NO_MORE_ITEMS, "%lu", ret);

	/* no data, replaced data, a lot of data */
	CHECK(!(ret = pORSetValue(key, L"empty", REG_BINARY, NULL, 0)), "%lu", ret);
	size = sizeof(data);
	CHECK(!(ret = pORGetValue(key, NULL, L"empty", &type, data, &size)) && !size && type == REG_BINARY, "%lu %lu", ret, size);
	CHECK((ret = pORSetValue(key, L"empty", REG_BINARY, NULL, 4)) == ERROR_INVALID_PARAMETER, "%lu", ret);
	big = malloc(300000);
	copy = malloc(300000);
	for (i = 0; i < 300000; i++)
		big[i] = i * 7 + (i >> 8);
	CHECK(!(ret = pORSetValue(key, L"empty", REG_BINARY, big, 300000)), "%lu", ret);
	size = 300000;
	CHECK(!(ret = pORGetValue(key, NULL, L"empty", &type, copy, &size)) && size == 300000, "%lu %lu", ret, size);
	CHECK(!memcmp(big, copy, 300000));
	free(big);
	free(copy);

	CHECK(!(ret = pORDeleteValue(key, L"Text")), "%lu", ret);
	CHECK((ret = pORDeleteValue(key, L"text")) == ERROR_FILE_NOT_FOUND, "%lu", ret);
	CHECK(!(ret = pORDeleteValue(key, NULL)), "%lu", ret);
	len = ARRAYSIZE(name);
	CHECK(!pOREnumValue(key, 0, name, &len, NULL, NULL, NULL) && !wcscmp(name, L"empty"), "%ls", name);
	CHECK(!pORCloseHive(hive));
}

static void test_security(void)
{
	PSECURITY_DESCRIPTOR sd;
	ORHKEY hive, key, sub;
	DWORD ret, flags;
	WCHAR *text;

	CHECK(!pORCreateHive(&hive));
	text = get_sddl(hive);
	CHECK(!wcsncmp(text, L"O:", 2) && wcsstr(text, L"D:"), "%ls", text);

	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(
	      L"O:SYG:BAD:(A;CI;KA;;;SY)(A;;KA;;;BA)(A;CIIO;KR;;;BU)", 1, &sd, NULL));
	CHECK(!(ret = pORCreateKey(hive, L"secure", NULL, 0, sd, &key, NULL)), "%lu", ret);
	LocalFree(sd);
	text = get_sddl(key);
	CHECK(!wcscmp(text, L"O:SYG:BAD:(A;CI;KA;;;SY)(A;;KA;;;BA)(A;CIIO;KR;;;BU)"), "%ls", text);

	/* what's inheritable is inherited, and applies there */
	CHECK(!(ret = pORCreateKey(key, L"sub", NULL, 0, NULL, &sub, NULL)), "%lu", ret);
	text = get_sddl(sub);
	CHECK(wcsstr(text, L"KA;;;SY)") && wcsstr(text, L"KR;;;BU)") && !wcsstr(text, L";;;BA)") && !wcsstr(text, L"IO"),
	      "%ls", text);

	/* changing one part leaves the others alone, and the keys that shared the descriptor */
	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;KR;;;WD)", 1, &sd, NULL));
	CHECK(!(ret = pORSetKeySecurity(key, DACL_SECURITY_INFORMATION, sd)), "%lu", ret);
	LocalFree(sd);
	text = get_sddl(key);
	CHECK(!wcscmp(text, L"O:SYG:BAD:(A;;KR;;;WD)"), "%ls", text);
	text = get_sddl(sub);
	CHECK(wcsstr(text, L"KA;;;SY)") != NULL, "%ls", text);

	flags = 0xcc;
	CHECK(!(ret = pORGetVirtualFlags(key, &flags)) && !flags, "%lu %lx", ret, flags);
	CHECK(!(ret = pORSetVirtualFlags(key, 6)), "%lu", ret);
	CHECK(!(ret = pORGetVirtualFlags(key, &flags)) && flags == 6, "%lu %lx", ret, flags);

	CHECK(!(ret = pORSaveHive(hive, path(L"secure"), 6, 1)), "%lu", ret);
	CHECK(!pORCloseHive(hive));
	CHECK(!(ret = pOROpenHive(path(L"secure"), &hive)), "%lu", ret);
	CHECK(!(ret = pOROpenKey(hive, L"secure", &key)), "%lu", ret);
	text = get_sddl(key);
	CHECK(!wcscmp(text, L"O:SYG:BAD:(A;;KR;;;WD)"), "%ls", text);
	CHECK(!(ret = pORGetVirtualFlags(key, &flags)) && flags == 6, "%lu %lx", ret, flags);
	CHECK(!pORCloseHive(hive));
}

/* files that go from here to the registry, and back */
static void test_files(void)
{
	static const WCHAR odd[] = L"\x0436\x043e \xd83d\xde00";
	DWORD ret, size, i, count, value;
	ORHKEY hive, key;
	BYTE data[40000];
	HKEY app, sub;
	HANDLE file;
	WCHAR name[64];

	for (i = 0; i < sizeof(data); i++)
		data[i] = i ^ (i >> 7);
	CHECK(!pORCreateHive(&hive));
	set_dword(hive, L"in the root", 1);
	CHECK(!pORCreateKey(hive, L"first\\second", (WCHAR *)L"class", 0, NULL, &key, NULL));
	CHECK(!pORSetValue(key, L"big", REG_BINARY, data, sizeof(data)));
	CHECK(!pORSetValue(key, odd, REG_SZ, (BYTE *)odd, sizeof(odd)));
	CHECK(!pORCreateKey(hive, odd, NULL, 0, NULL, &key, NULL));
	for (i = 0; i < 3000; i++) {
		swprintf(name, 64, L"%u", i);
		CHECK(!pORCreateKey(key, name, NULL, 0, NULL, &key, NULL) || i >= 400);
		if (i == 400)
			break;
	}
	CHECK(!pOROpenKey(hive, odd, &key));
	CHECK(!(ret = pORSaveHive(hive, path(L"made"), 6, 1)), "%lu", ret);
	CHECK((ret = pORSaveHive(hive, path(L"made"), 6, 1)) == ERROR_FILE_EXISTS, "%lu", ret);
	CHECK((ret = pORSaveHive(key, path(L"key"), 6, 1)) == ERROR_INVALID_PARAMETER, "%lu", ret);
	CHECK((ret = pORSaveHive(hive, path(L"old"), 4, 0)) == ERROR_INVALID_PARAMETER, "%lu", ret);
	CHECK(GetFileAttributesW(path(L"old")) == INVALID_FILE_ATTRIBUTES);
	CHECK(!pORCloseHive(hive));

	CHECK(!(ret = RegLoadAppKeyW(path(L"made"), &app, KEY_ALL_ACCESS, 0, 0)), "%lu", ret);
	size = 4;
	CHECK(!RegGetValueW(app, NULL, L"in the root", RRF_RT_REG_DWORD, NULL, &value, &size) && value == 1);
	CHECK(!(ret = RegOpenKeyExW(app, L"first\\second", 0, KEY_ALL_ACCESS, &sub)), "%lu", ret);
	size = sizeof(name);
	CHECK(!RegGetValueW(sub, NULL, odd, RRF_RT_REG_SZ, NULL, name, &size) && !wcscmp(name, odd));
	{
		BYTE *copy = malloc(sizeof(data));
		size = sizeof(data);
		CHECK(!RegQueryValueExW(sub, L"big", NULL, NULL, copy, &size) && size == sizeof(data));
		CHECK(!memcmp(copy, data, sizeof(data)));
		free(copy);
	}
	RegCloseKey(sub);
	CHECK(!(ret = RegOpenKeyExW(app, odd, 0, KEY_ALL_ACCESS, &sub)), "%lu", ret);
	CHECK(!RegOpenKeyExW(sub, L"0\\1\\2\\3\\4\\5\\6", 0, KEY_READ, &app));
	CHECK(!RegQueryInfoKeyW(app, NULL, NULL, NULL, &count, NULL, NULL, NULL, NULL, NULL, NULL, NULL) && count == 1);

	/* and back */
	value = 77;
	CHECK(!RegSetValueExW(sub, L"new", 0, REG_DWORD, (BYTE *)&value, 4));
	CHECK(!RegFlushKey(sub));
	{
		HKEY copy;
		HANDLE token;
		TOKEN_PRIVILEGES info = { 1 };

		CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token));
		CHECK(LookupPrivilegeValueW(NULL, L"SeBackupPrivilege", &info.Privileges[0].Luid));
		info.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
		CHECK(AdjustTokenPrivileges(token, FALSE, &info, 0, NULL, NULL));
		CloseHandle(token);
		CHECK(!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Services", 0, KEY_READ, &copy));
		CHECK(!(ret = RegSaveKeyExW(copy, path(L"services"), NULL, REG_LATEST_FORMAT)), "%lu", ret);
		CHECK(!RegQueryInfoKeyW(copy, NULL, NULL, NULL, &count, NULL, NULL, NULL, NULL, NULL, NULL, NULL));
		CHECK(!(ret = pOROpenHive(path(L"services"), &hive)), "%lu", ret);
		CHECK(!pORQueryInfoKey(hive, NULL, NULL, &i, NULL, NULL, NULL, NULL, NULL, NULL, NULL));
		CHECK(i && i <= count, "%lu %lu", i, count);
		for (i = 0;; i++) {
			WCHAR service[256];
			DWORD len = ARRAYSIZE(service), start, start2;

			if (pOREnumKey(hive, i, service, &len, NULL, NULL, NULL))
				break;
			size = 4;
			start = get_dword(hive, service, L"Start");
			if (RegGetValueW(copy, service, L"Start", RRF_RT_REG_DWORD, NULL, &start2, &size))
				start2 = 0xdeadbeef;
			CHECK(start == start2, "%ls: %lx %lx", service, start, start2);
		}
		CHECK(!pORCloseHive(hive));
		RegCloseKey(copy);
	}

	/* what isn't one */
	CHECK((ret = pOROpenHive(path(L"nothing"), &hive)) == ERROR_FILE_NOT_FOUND && !hive, "%lu", ret);
	file = CreateFileW(path(L"empty"), GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK((ret = pOROpenHiveByHandle(file, &hive)) == ERROR_BADDB && !hive, "%lu", ret);
	CHECK(WriteFile(file, data, 8192, &size, NULL));
	CHECK((ret = pOROpenHiveByHandle(file, &hive)) == ERROR_NOT_REGISTRY_FILE && !hive, "%lu", ret);
	CloseHandle(file);
	CHECK((ret = pOROpenHive(dir, &hive)) != 0 && !hive);
}

static void test_damaged(void)
{
	DWORD size = 0, i, j, opened = 0, len;
	ORHKEY hive, key;
	BYTE *data, *copy;
	WCHAR name[300];
	HANDLE file;

	CHECK(!pORCreateHive(&hive));
	for (i = 0; i < 30; i++) {
		swprintf(name, 300, L"one\\%u", i);
		CHECK(!pORCreateKey(hive, name, NULL, 0, NULL, &key, NULL));
		CHECK(!pORSetValue(key, L"name", REG_SZ, (BYTE *)name, wcslen(name) * 2 + 2));
	}
	CHECK(!pORSaveHive(hive, path(L"good"), 6, 1));
	CHECK(!pORCloseHive(hive));
	file = CreateFileW(path(L"good"), GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
	size = GetFileSize(file, NULL);
	data = malloc(size);
	copy = malloc(size);
	CHECK(ReadFile(file, data, size, &size, NULL) && size >= 8192, "%lu", size);
	CloseHandle(file);

	srand(1);
	file = CreateFileW(path(L"bad"), GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	for (i = 0; i < 2000; i++) {
		memcpy(copy, data, size);
		for (j = rand() % 6 + 1; j; j--)
			copy[4096 + rand() % (size - 4096)] = rand() & 1 ? rand() : 0xff;
		SetFilePointer(file, 0, NULL, FILE_BEGIN);
		WriteFile(file, copy, size, &len, NULL);
		if (pOROpenHiveByHandle(file, &hive)) {
			CHECK(!hive);
			continue;
		}
		opened++;
		if (!pOROpenKey(hive, L"one", &key)) {
			for (j = 0; len = ARRAYSIZE(name), !pOREnumKey(key, j, name, &len, NULL, NULL, NULL); j++)
				;
			CHECK(!pORSetValue(key, L"x", REG_SZ, (BYTE *)L"y", 4));
			pORCloseKey(key);
		}
		CHECK(!pORCloseHive(hive));
	}
	CloseHandle(file);
	printf("  %lu of %lu damaged files opened\n", opened, i);
	free(data);
	free(copy);
}

static void remove_files(void)
{
	WIN32_FIND_DATAW data;
	HANDLE find = FindFirstFileW(path(L"*"), &data);

	if (find == INVALID_HANDLE_VALUE)
		return;
	do
		if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			DeleteFileW(path(data.cFileName));
	while (FindNextFileW(find, &data));
	FindClose(find);
	RemoveDirectoryW(dir);
}

int main(void)
{
	HMODULE module = LoadLibraryA("offreg.dll");
	DWORD major = 0, minor = 99;

	CHECK(module != NULL);
	if (!module)
		return finish("offreg");
#define F(name, args) p##name = (void *)GetProcAddress(module, #name); CHECK(p##name != NULL, #name);
	FUNCTIONS
#undef F
	pORGetVersion(&major, &minor);
	CHECK(major == 1, "%lu.%lu", major, minor);

	GetTempPathW(MAX_PATH - 20, dir);
	wcscat(dir, L"lsw-offreg");
	remove_files();
	CreateDirectoryW(dir, NULL);

	RUN(test_keys);
	RUN(test_values);
	RUN(test_security);
	RUN(test_files);
	RUN(test_damaged);
	remove_files();
	return finish("offreg");
}
