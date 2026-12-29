/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Native registry functions: flags and times of keys, aligned and multiple values, notifications. */
#include "wintest.h"
#include <winreg.h>
#include <sddl.h>
#include <stddef.h>
#include <wchar.h>

#define ROOT L"Software\\lsw-regnt"
#define STATUS_CLEANUP    ((NTSTATUS)0x0000010b)
#define STATUS_ENUM_DIR   ((NTSTATUS)0x0000010c)
#define STATUS_IS_PENDING ((NTSTATUS)0x00000103)
#define STATUS_OVERFLOW   ((NTSTATUS)0x80000005)
#define STATUS_MISMATCH   ((NTSTATUS)0xc0000004)
#define STATUS_BAD_PARAM  ((NTSTATUS)0xc000000d)
#define STATUS_DENIED     ((NTSTATUS)0xc0000022)
#define STATUS_TOO_SMALL  ((NTSTATUS)0xc0000023)
#define STATUS_NOT_FOUND  ((NTSTATUS)0xc0000034)

#ifndef REG_NOTIFY_THREAD_AGNOSTIC
#define REG_NOTIFY_THREAD_AGNOSTIC 0x10000000
#endif

enum { FLAGS_INFO = 5, VIRTUALIZATION_INFO = 6, TAGS_INFO = 7 };       /* NtQueryKey */
enum { SET_TIME, SET_WOW64_FLAGS, SET_CONTROL_FLAGS };                 /* NtSetInformationKey */
enum { VALUE_FULL = 1, VALUE_PARTIAL, VALUE_FULL64, VALUE_PARTIAL64 }; /* NtQueryValueKey */

struct flags_info {
	ULONG wow64, key, control;
};

struct full_value {
	ULONG index, type, offset, len, name_len;
	WCHAR name[1];
};

struct aligned_value {
	ULONG type, len;
	BYTE data[1];
};

struct value_entry {
	UNICODE_STRING *name;
	ULONG len, offset, type;
};

typedef void (NTAPI *APC)(void *, IO_STATUS_BLOCK *, ULONG);

NTSTATUS NTAPI NtQueryKey(HANDLE, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtQueryValueKey(HANDLE, UNICODE_STRING *, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtEnumerateValueKey(HANDLE, ULONG, int, void *, ULONG, ULONG *);
static NTSTATUS (NTAPI *pNtSetInformationKey)(HANDLE, int, void *, ULONG);
static NTSTATUS (NTAPI *pNtQueryMultipleValueKey)(HANDLE, struct value_entry *, ULONG, void *, ULONG *, ULONG *);
static NTSTATUS (NTAPI *pNtNotifyChangeKey)(HANDLE, HANDLE, APC, void *, IO_STATUS_BLOCK *, ULONG, BOOLEAN,
					    void *, ULONG, BOOLEAN);
static NTSTATUS (NTAPI *pNtNotifyChangeMultipleKeys)(HANDLE, ULONG, OBJECT_ATTRIBUTES *, HANDLE, APC, void *,
						     IO_STATUS_BLOCK *, ULONG, BOOLEAN, void *, ULONG, BOOLEAN);

static HKEY root;

static UNICODE_STRING str(const WCHAR *s)
{
	UNICODE_STRING ret = { wcslen(s) * 2, wcslen(s) * 2 + 2, (WCHAR *)s };
	return ret;
}

static HKEY create(HKEY parent, const WCHAR *name, DWORD options)
{
	HKEY key = NULL;
	LONG ret = RegCreateKeyExW(parent, name, 0, NULL, options, KEY_ALL_ACCESS, NULL, &key, NULL);

	CHECK(!ret, "%ls: %ld", name, ret);
	return key;
}

static struct flags_info get_flags(HKEY key)
{
	struct flags_info info = { ~0u, ~0u, ~0u };
	ULONG size = 0;
	NTSTATUS ret = NtQueryKey(key, FLAGS_INFO, &info, sizeof(info), &size);

	CHECK(!ret && size == sizeof(info), "%#lx %lu", ret, size);
	return info;
}

static ULONGLONG get_time(HKEY key)
{
	ULARGE_INTEGER ret;
	FILETIME time;

	CHECK(!RegQueryInfoKeyW(key, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &time));
	ret.LowPart = time.dwLowDateTime;
	ret.HighPart = time.dwHighDateTime;
	return ret.QuadPart;
}

static void test_flags(void)
{
	HKEY key = create(root, L"flags", 0), sub, deep, read_only;
	struct flags_info info = get_flags(key);
	ULONG value, size;
	NTSTATUS ret;

	CHECK(!info.wow64 && !info.key && !info.control, "%lx %lx %lx", info.wow64, info.key, info.control);
	ret = NtQueryKey(key, FLAGS_INFO, &info, 4, &size);
	CHECK(ret == STATUS_TOO_SMALL && size == sizeof(info), "%#lx %lu", ret, size);
	value = ~0u;
	ret = NtQueryKey(key, VIRTUALIZATION_INFO, &value, sizeof(value), &size);
	CHECK(!ret && !value && size == 4, "%#lx %lx %lu", ret, value, size);
	value = ~0u;
	ret = NtQueryKey(key, TAGS_INFO, &value, sizeof(value), &size);
	CHECK(!ret && !value && size == 4, "%#lx %lx %lu", ret, value, size);

	value = 2;	/* REG_KEY_DONT_VIRTUALIZE */
	ret = pNtSetInformationKey(key, SET_CONTROL_FLAGS, &value, sizeof(value));
	CHECK(!ret, "%#lx", ret);
	info = get_flags(key);
	CHECK(!info.wow64 && !info.key && info.control == 2, "%lx %lx %lx", info.wow64, info.key, info.control);
	sub = create(key, L"plain", 0);
	CHECK(!get_flags(sub).control, "%lx", get_flags(sub).control);
	RegCloseKey(sub);

	value = 1;
	ret = pNtSetInformationKey(key, SET_WOW64_FLAGS, &value, sizeof(value));
	CHECK(!ret, "%#lx", ret);
	value = 2 | 4 | 8;	/* REG_KEY_RECURSE_FLAG: for new subkeys, too */
	ret = pNtSetInformationKey(key, SET_CONTROL_FLAGS, &value, sizeof(value));
	CHECK(!ret, "%#lx", ret);
	info = get_flags(key);
	CHECK(info.wow64 == 1 && info.control == 14, "%lx %lx", info.wow64, info.control);
	sub = create(key, L"sub", 0);
	deep = create(sub, L"deep", 0);
	CHECK(get_flags(sub).control == 14, "%lx", get_flags(sub).control);
	CHECK(get_flags(deep).control == 14 && !get_flags(deep).wow64, "%lx", get_flags(deep).control);
	RegCloseKey(deep);
	RegCloseKey(sub);

	ret = pNtSetInformationKey(key, SET_CONTROL_FLAGS, &value, 2);
	CHECK(ret == STATUS_MISMATCH, "%#lx", ret);
	ret = pNtSetInformationKey(key, 1000, &value, sizeof(value));
	CHECK(ret == STATUS_BAD_PARAM, "%#lx", ret);
	CHECK(!RegOpenKeyExW(key, NULL, 0, KEY_READ, &read_only));
	ret = pNtSetInformationKey(read_only, SET_CONTROL_FLAGS, &value, sizeof(value));
	CHECK(ret == STATUS_DENIED, "%#lx", ret);
	RegCloseKey(read_only);

	sub = create(root, L"volatile", REG_OPTION_VOLATILE);
	CHECK(get_flags(sub).key == 1, "%lx", get_flags(sub).key);
	RegCloseKey(sub);
	sub = create(root, L"link", REG_OPTION_CREATE_LINK | REG_OPTION_VOLATILE);
	CHECK(get_flags(sub).key == 3, "%lx", get_flags(sub).key);
	RegDeleteKeyW(sub, L"");
	RegCloseKey(sub);
	RegCloseKey(key);
}

static void test_time(void)
{
	HKEY key = create(root, L"time", 0);
	ULONGLONG time = 0x1d0123456789abcULL;
	NTSTATUS ret;

	CHECK(get_time(key) > time);
	ret = pNtSetInformationKey(key, SET_TIME, &time, sizeof(time));
	CHECK(!ret, "%#lx", ret);
	CHECK(get_time(key) == time, "%llx", get_time(key));
	CHECK(pNtSetInformationKey(key, SET_TIME, &time, 4) == STATUS_MISMATCH);
	CHECK(!RegSetValueExW(key, L"x", 0, REG_SZ, NULL, 0));
	CHECK(get_time(key) > time, "%llx", get_time(key));
	CHECK(!pNtSetInformationKey(key, SET_TIME, &time, sizeof(time)));
	RegCloseKey(key);
}

static SECURITY_DESCRIPTOR *get_security(HKEY key)
{
	static BYTE buffer[1024];
	DWORD size = sizeof(buffer);

	CHECK(!RegGetKeySecurity(key, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, buffer, &size));
	return (SECURITY_DESCRIPTOR *)buffer;
}

static HKEY create_secured(HKEY parent, const WCHAR *name, const char *sddl)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa) };
	HKEY key = NULL;

	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, 1, &sa.lpSecurityDescriptor, NULL), "%s", sddl);
	CHECK(!RegCreateKeyExW(parent, name, 0, NULL, 0, KEY_ALL_ACCESS, &sa, &key, NULL), "%s", sddl);
	LocalFree(sa.lpSecurityDescriptor);
	return key;
}

/* the entries as "type flags mask SID", with OWNER for the owner of the key */
static const char *get_dacl(HKEY key)
{
	static char ret[1024];
	SECURITY_DESCRIPTOR *sd = get_security(key);
	BOOL present, defaulted;
	PSID owner;
	ACL *dacl = NULL;
	DWORD i;

	ret[0] = 0;
	CHECK(GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present && dacl);
	CHECK(GetSecurityDescriptorOwner(sd, &owner, &defaulted));
	for (i = 0; dacl && i < dacl->AceCount; i++) {
		ACCESS_ALLOWED_ACE *ace;
		char *sid;

		CHECK(GetAce(dacl, i, (void **)&ace));
		CHECK(ConvertSidToStringSidA(&ace->SidStart, &sid));
		snprintf(ret + strlen(ret), sizeof(ret) - strlen(ret), "%s%c %x %lx %s", i ? "; " : "",
			 ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE ? 'A' : 'D', ace->Header.AceFlags, ace->Mask,
			 EqualSid(&ace->SidStart, owner) && strcmp(sid, "S-1-5-32-544") ? "OWNER" : sid);
		LocalFree(sid);
	}
	return ret;
}

static void check_dacl(int line, HKEY key, const char *expected)
{
	const char *dacl = get_dacl(key);

	CHECK(!strcmp(dacl, expected), "line %d: got \"%s\", expected \"%s\"", line, dacl, expected);
}

/* inherited from the key of test_security(): what's effective, and what is only for the next ones */
#define INHERITED "A 12 f003f S-1-5-32-544; A 12 20019 S-1-5-32-545; "
#define INHERITED_WORLD "A 10 20019 S-1-1-0; "
#define INHERITED_ONLY "A 19 20019 S-1-5-11"

static void test_security(void)
{
	static const char parent_sddl[] =
		"D:(A;CI;KA;;;BA)(A;CI;KR;;;BU)(A;;KR;;;SY)(A;CINP;KR;;;WD)(A;OI;KR;;;AU)";
	HKEY key = create_secured(root, L"security", parent_sddl), sub, deep, other;
	SECURITY_DESCRIPTOR *sd;
	SECURITY_DESCRIPTOR_CONTROL control;
	DWORD revision;
	LONG ret;

	sub = create(key, L"sub", 0);
	check_dacl(__LINE__, sub, INHERITED INHERITED_WORLD INHERITED_ONLY);
	deep = create(sub, L"deep", 0);
	check_dacl(__LINE__, deep, INHERITED INHERITED_ONLY);
	RegCloseKey(deep);
	RegCloseKey(sub);
	/* the direct parent counts, not the key that the path starts at */
	sub = create(root, L"security\\path", 0);
	check_dacl(__LINE__, sub, INHERITED INHERITED_WORLD INHERITED_ONLY);
	RegCloseKey(sub);

	/* entries of the creator come first */
	sub = create_secured(key, L"explicit", "D:(A;;KR;;;SY)(A;;KA;;;BA)");
	check_dacl(__LINE__, sub, "A 0 20019 S-1-5-18; A 0 f003f S-1-5-32-544; " INHERITED INHERITED_WORLD INHERITED_ONLY);
	RegCloseKey(sub);
	sub = create_secured(key, L"protected", "D:P(A;;KA;;;BA)");
	check_dacl(__LINE__, sub, "A 0 f003f S-1-5-32-544");
	sd = get_security(sub);
	CHECK(GetSecurityDescriptorControl(sd, &control, &revision) && (control & SE_DACL_PROTECTED), "%x", control);
	RegCloseKey(sub);

	/* entries with generic information are split */
	other = create_secured(root, L"creator", "D:(A;CI;KA;;;BA)(A;CIIO;GA;;;CO)(A;CI;GR;;;BU)");
	sub = create(other, L"sub", 0);
	check_dacl(__LINE__, sub, "A 12 f003f S-1-5-32-544; A 10 f003f OWNER; A 1a 10000000 S-1-3-0; "
		   "A 10 20019 S-1-5-32-545; A 1a 80000000 S-1-5-32-545");
	RegCloseKey(sub);
	RegCloseKey(other);

	/* and it has an effect */
	other = create_secured(root, L"denied", "D:(D;CI;0x2;;;WD)(A;CI;KA;;;BA)");
	sub = create(other, L"sub", 0);
	RegCloseKey(sub);
	ret = RegOpenKeyExW(other, L"sub", 0, KEY_SET_VALUE, &sub);
	CHECK(ret == ERROR_ACCESS_DENIED, "%ld", ret);
	ret = RegOpenKeyExW(other, L"sub", 0, KEY_READ, &sub);
	CHECK(!ret, "%ld", ret);
	RegCloseKey(sub);
	RegCloseKey(other);

	/* nothing changes for keys below one with the default security */
	sub = create(root, L"default", 0);
	deep = create(sub, L"sub", 0);
	CHECK(!strstr(get_dacl(deep), "A 1"), "%s", get_dacl(deep));
	RegCloseKey(deep);
	RegCloseKey(sub);
	RegCloseKey(key);
}

static BOOL set_privilege(const WCHAR *name, BOOL enable)
{
	TOKEN_PRIVILEGES priv = { 1 };
	HANDLE token;
	BOOL ret;

	OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token);
	LookupPrivilegeValueW(NULL, name, &priv.Privileges[0].Luid);
	priv.Privileges[0].Attributes = enable ? SE_PRIVILEGE_ENABLED : 0;
	SetLastError(0);
	ret = AdjustTokenPrivileges(token, FALSE, &priv, 0, NULL, NULL) && !GetLastError();
	CloseHandle(token);
	return ret;
}

/* privileges in place of rights */
static void test_backup(void)
{
	HKEY key = create_secured(root, L"backup", "D:(A;;0x60000;;;WD)"), sub;	/* only to change the security */
	const DWORD options[] = { 0, REG_OPTION_BACKUP_RESTORE };
	SECURITY_DESCRIPTOR *sd;
	DWORD value = 1, size, disp;
	LONG ret;

	RegSetValueExW(key, L"a", 0, REG_DWORD, (BYTE *)&value, sizeof(value));
	for (int priv = 0; priv < 4; priv++) {
		CHECK(set_privilege(L"SeBackupPrivilege", priv & 1));
		CHECK(set_privilege(L"SeRestorePrivilege", priv & 2));
		for (int i = 0; i < 4; i++) {
			BOOL allowed = priv && (i & 1);

			sub = NULL;
			if (i & 2)
				ret = RegOpenKeyExW(root, L"backup", options[i & 1], KEY_ENUMERATE_SUB_KEYS, &sub);
			else
				ret = RegCreateKeyExW(root, L"backup", 0, NULL, options[i & 1], KEY_ENUMERATE_SUB_KEYS, NULL, &sub, &disp);
			CHECK(ret == (allowed ? 0 : ERROR_ACCESS_DENIED), "%d %d: %ld", priv, i, ret);
			if (ret)
				continue;
			size = sizeof(value);
			ret = RegQueryValueExW(sub, L"a", NULL, NULL, (BYTE *)&value, &size);
			CHECK(ret == ((priv & 1) ? 0 : ERROR_ACCESS_DENIED), "%d %d: %ld", priv, i, ret);
			ret = RegSetValueExW(sub, L"a", 0, REG_DWORD, (BYTE *)&value, sizeof(value));
			CHECK(ret == ((priv & 2) ? 0 : ERROR_ACCESS_DENIED), "%d %d: %ld", priv, i, ret);
			RegCloseKey(sub);
		}
	}
	set_privilege(L"SeBackupPrivilege", FALSE);
	set_privilege(L"SeRestorePrivilege", FALSE);
	ConvertStringSecurityDescriptorToSecurityDescriptorA("D:(A;;KA;;;WD)", 1, (void **)&sd, NULL);
	ret = RegOpenKeyExW(root, L"backup", 0, WRITE_DAC, &sub);
	CHECK(!ret, "%ld", ret);
	CHECK(!RegSetKeySecurity(sub, DACL_SECURITY_INFORMATION, sd));
	LocalFree(sd);
	RegCloseKey(sub);
	RegCloseKey(key);
}

/* whether flags and times survive is checked by a second run with the argument "check" */
static int check_saved(void)
{
	HKEY key;

	CHECK(!RegOpenKeyExW(HKEY_CURRENT_USER, ROOT L"\\flags", 0, KEY_ALL_ACCESS, &key));
	CHECK(get_flags(key).control == 14 && get_flags(key).wow64 == 1, "%lx", get_flags(key).control);
	RegCloseKey(key);
	CHECK(!RegOpenKeyExW(HKEY_CURRENT_USER, ROOT L"\\flags\\sub\\deep", 0, KEY_ALL_ACCESS, &key));
	CHECK(get_flags(key).control == 14 && !get_flags(key).wow64, "%lx", get_flags(key).control);
	RegCloseKey(key);
	CHECK(!RegOpenKeyExW(HKEY_CURRENT_USER, ROOT L"\\flags\\plain", 0, KEY_ALL_ACCESS, &key));
	CHECK(!get_flags(key).control, "%lx", get_flags(key).control);
	RegCloseKey(key);
	CHECK(!RegOpenKeyExW(HKEY_CURRENT_USER, ROOT L"\\time", 0, KEY_ALL_ACCESS, &key));
	CHECK(get_time(key) == 0x1d0123456789abcULL, "%llx", get_time(key));
	RegCloseKey(key);
	CHECK(!RegOpenKeyExW(HKEY_CURRENT_USER, ROOT L"\\security\\sub", 0, KEY_ALL_ACCESS, &key));
	check_dacl(__LINE__, key, INHERITED INHERITED_WORLD INHERITED_ONLY);
	RegCloseKey(key);
	RegDeleteTreeW(HKEY_CURRENT_USER, ROOT);
	return finish("regnt check");
}

static void test_aligned(void)
{
	static const WCHAR *const names[] = { L"", L"a", L"ab", L"abc", L"abcd", L"abcdefghi" };
	HKEY key = create(root, L"aligned", 0);
	BYTE __attribute__((aligned(8))) buffer[256], plain[256];
	struct full_value *full = (void *)buffer;
	struct aligned_value *partial = (void *)buffer;
	ULONG i, len, size, full_size, off;
	NTSTATUS ret;

	for (i = 0; i < ARRAYSIZE(names); i++) {
		UNICODE_STRING name = str(names[i]);
		BYTE data[16];

		for (len = 0; len < sizeof(data); len++)
			data[len] = i * 16 + len + 1;
		len = 3 + i;
		CHECK(!RegSetValueExW(key, names[i], 0, REG_BINARY, data, len));
		off = (offsetof(struct full_value, name) + name.Length + 7) & ~7;

		for (int enumerate = 0; enumerate < 2; enumerate++) {
			memset(buffer, 0xcc, sizeof(buffer));
			ret = enumerate ? NtEnumerateValueKey(key, i, VALUE_FULL64, buffer, sizeof(buffer), &full_size)
					: NtQueryValueKey(key, &name, VALUE_FULL64, buffer, sizeof(buffer), &full_size);
			CHECK(!ret && full_size == off + len, "%lu %d: %#lx %lu", i, enumerate, ret, full_size);
			CHECK(full->type == REG_BINARY && full->offset == off && full->len == len &&
			      full->name_len == name.Length, "%lu %d: %lu %lu %lu %lu", i, enumerate, full->type,
			      full->offset, full->len, full->name_len);
			CHECK(!memcmp(full->name, names[i], name.Length) && !memcmp(buffer + off, data, len),
			      "%lu %d", i, enumerate);
			CHECK(buffer[off + len] == 0xcc);
			memcpy(plain, buffer, sizeof(plain));

			/* parts of it */
			for (size = offsetof(struct full_value, name); size < full_size; size++) {
				ULONG needed;

				memset(buffer, 0xcc, sizeof(buffer));
				ret = enumerate ? NtEnumerateValueKey(key, i, VALUE_FULL64, buffer, size, &needed)
						: NtQueryValueKey(key, &name, VALUE_FULL64, buffer, size, &needed);
				CHECK(ret == STATUS_OVERFLOW && needed == full_size, "%lu %d %lu: %#lx %lu", i,
				      enumerate, size, ret, needed);
				CHECK(buffer[size] == 0xcc, "%lu %d %lu", i, enumerate, size);
				CHECK(size <= off || !memcmp(buffer + off, plain + off, size - off), "%lu %d %lu", i,
				      enumerate, size);
			}

			memset(buffer, 0xcc, sizeof(buffer));
			ret = enumerate ? NtEnumerateValueKey(key, i, VALUE_PARTIAL64, buffer, sizeof(buffer), &size)
					: NtQueryValueKey(key, &name, VALUE_PARTIAL64, buffer, sizeof(buffer), &size);
			CHECK(!ret && size == offsetof(struct aligned_value, data) + len, "%#lx %lu", ret, size);
			CHECK(partial->type == REG_BINARY && partial->len == len && !memcmp(partial->data, data, len));

			for (int class = VALUE_FULL64; class <= VALUE_PARTIAL64; class++) {
				ret = enumerate ? NtEnumerateValueKey(key, i, class, buffer + 4, 200, &size)
						: NtQueryValueKey(key, &name, class, buffer + 4, 200, &size);
				CHECK(!ret, "%#lx", ret);	/* programs may do that, drivers may not */
			}
		}
	}
	RegCloseKey(key);
}

static void test_multiple(void)
{
	HKEY key = create(root, L"multiple", 0);
	UNICODE_STRING names[4] = { str(L"one"), str(L""), str(L"three"), str(L"missing") };
	struct value_entry entries[4];
	BYTE big[1000], buffer[1200];
	ULONG i, size, needed;
	VALENTW val[3];
	NTSTATUS ret;

	for (i = 0; i < sizeof(big); i++)
		big[i] = i * 7;
	CHECK(!RegSetValueExW(key, L"one", 0, REG_BINARY, (const BYTE *)"12345", 5));
	CHECK(!RegSetValueExW(key, L"", 0, REG_BINARY, big, sizeof(big)));
	CHECK(!RegSetValueExW(key, L"three", 0, REG_DWORD, (const BYTE *)"abcd", 4));
	memset(entries, 0xcc, sizeof(entries));
	for (i = 0; i < 4; i++)
		entries[i].name = &names[i];

	size = sizeof(buffer);
	ret = pNtQueryMultipleValueKey(key, entries, 3, buffer, &size, &needed);
	CHECK(!ret && size == 1012 && needed == 1012, "%#lx %lu %lu", ret, size, needed);
	CHECK(entries[0].type == REG_BINARY && entries[0].len == 5 && !entries[0].offset, "%lu %lu %lu",
	      entries[0].type, entries[0].len, entries[0].offset);
	CHECK(entries[1].type == REG_BINARY && entries[1].len == 1000 && entries[1].offset == 8, "%lu %lu %lu",
	      entries[1].type, entries[1].len, entries[1].offset);
	CHECK(entries[2].type == REG_DWORD && entries[2].len == 4 && entries[2].offset == 1008, "%lu %lu %lu",
	      entries[2].type, entries[2].len, entries[2].offset);
	CHECK(!memcmp(buffer, "12345", 5) && !memcmp(buffer + 8, big, 1000) && !memcmp(buffer + 1008, "abcd", 4));

	size = 100;
	ret = pNtQueryMultipleValueKey(key, entries, 3, buffer, &size, &needed);
	CHECK(ret == STATUS_OVERFLOW && size <= 100 && needed == 1012, "%#lx %lu %lu", ret, size, needed);
	size = 0;
	ret = pNtQueryMultipleValueKey(key, entries, 3, NULL, &size, &needed);
	CHECK(ret == STATUS_OVERFLOW && !size && needed == 1012, "%#lx %lu %lu", ret, size, needed);
	size = sizeof(buffer);
	ret = pNtQueryMultipleValueKey(key, entries, 4, buffer, &size, &needed);
	CHECK(ret == STATUS_NOT_FOUND, "%#lx", ret);

	val[0].ve_valuename = (WCHAR *)L"one";
	val[1].ve_valuename = (WCHAR *)L"";
	val[2].ve_valuename = (WCHAR *)L"three";
	size = sizeof(buffer);
	CHECK(!RegQueryMultipleValuesW(key, val, 3, (WCHAR *)buffer, &size));
	CHECK(val[1].ve_valuelen == 1000 && !memcmp((void *)val[1].ve_valueptr, big, 1000));
	RegCloseKey(key);
}

static int apc_calls;
static NTSTATUS apc_status;

static void NTAPI change_apc(void *context, IO_STATUS_BLOCK *io, ULONG reserved)
{
	CHECK(context == &apc_calls, "%p", context);
	apc_status = io->Status;
	apc_calls++;
}

static DWORD WINAPI notify_thread(void *arg)
{
	HANDLE *handles = arg;
	static IO_STATUS_BLOCK io;
	DWORD filter = REG_NOTIFY_CHANGE_NAME;
	LONG ret;

	if (handles[2])
		filter |= REG_NOTIFY_THREAD_AGNOSTIC;
	if (handles[3]) {
		ret = pNtNotifyChangeKey(handles[0], handles[1], NULL, NULL, &io, filter, FALSE, NULL, 0, TRUE);
		CHECK(ret == STATUS_IS_PENDING, "%#lx", ret);
	} else {
		ret = RegNotifyChangeKeyValue(handles[0], FALSE, filter, handles[1], TRUE);
		CHECK(!ret, "%ld", ret);
	}
	CHECK(WaitForSingleObject(handles[1], 20) == WAIT_TIMEOUT);
	return 0;
}

static DWORD WINAPI change_thread(void *arg)
{
	Sleep(100);
	CHECK(!RegSetValueExW(arg, L"later", 0, REG_DWORD, (const BYTE *)&(DWORD){ GetTickCount() }, 4));
	return 0;
}

static void test_notify(void)
{
	static IO_STATUS_BLOCK io;	/* it's written to later */
	HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL), thread;
	HKEY key = create(root, L"notify", 0), watched, sub;
	NTSTATUS ret;
	DWORD i, wait;

	/* status block and event */
	CHECK(!RegOpenKeyExW(key, NULL, 0, KEY_READ, &watched));
	io.Status = 0xdeadbeef;
	ret = pNtNotifyChangeKey(watched, event, NULL, NULL, &io, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
				 FALSE, NULL, 0, TRUE);
	CHECK(ret == STATUS_IS_PENDING, "%#lx", ret);
	CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
	CHECK(!RegSetValueExW(key, L"x", 0, REG_SZ, (const BYTE *)L"x", 4));
	CHECK(!WaitForSingleObject(event, 1000));
	CHECK(io.Status == STATUS_ENUM_DIR, "%#lx", io.Status);

	/* an APC */
	io.Status = 0xdeadbeef;
	ret = pNtNotifyChangeKey(watched, NULL, change_apc, &apc_calls, &io, REG_NOTIFY_CHANGE_LAST_SET, FALSE, NULL, 0,
				 TRUE);
	CHECK(ret == STATUS_IS_PENDING, "%#lx", ret);
	CHECK(!SleepEx(0, TRUE) && !apc_calls);
	CHECK(!RegSetValueExW(key, L"x", 0, REG_SZ, (const BYTE *)L"y", 4));
	CHECK(!apc_calls, "%d", apc_calls);
	CHECK(SleepEx(1000, TRUE) == WAIT_IO_COMPLETION);
	CHECK(apc_calls == 1 && apc_status == STATUS_ENUM_DIR, "%d %#lx", apc_calls, apc_status);
	CHECK(!RegSetValueExW(key, L"x", 0, REG_SZ, (const BYTE *)L"z", 4));
	CHECK(!SleepEx(20, TRUE) && apc_calls == 1);

	/* closing the key */
	ret = pNtNotifyChangeKey(watched, event, change_apc, &apc_calls, &io, REG_NOTIFY_CHANGE_LAST_SET, FALSE, NULL, 0,
				 TRUE);
	CHECK(ret == STATUS_IS_PENDING, "%#lx", ret);
	RegCloseKey(watched);
	CHECK(SleepEx(1000, TRUE) == WAIT_IO_COMPLETION);
	CHECK(apc_calls == 2 && apc_status == STATUS_CLEANUP, "%d %#lx", apc_calls, apc_status);
	CHECK(!WaitForSingleObject(event, 0));

	/* waiting for it */
	thread = CreateThread(NULL, 0, change_thread, key, 0, NULL);
	ret = pNtNotifyChangeKey(key, NULL, NULL, NULL, &io, REG_NOTIFY_CHANGE_LAST_SET, FALSE, NULL, 0, FALSE);
	CHECK(ret >= 0 && ret != STATUS_IS_PENDING, "%#lx", ret);
	WaitForSingleObject(thread, INFINITE);
	CloseHandle(thread);

	/* the end of the thread */
	for (i = 0; i < 4; i++) {
		HANDLE handles[4] = { NULL, event, (HANDLE)(ULONG_PTR)(i & 1), (HANDLE)(ULONG_PTR)(i & 2) };

		CHECK(!RegOpenKeyExW(key, NULL, 0, KEY_READ, &watched));
		handles[0] = watched;
		thread = CreateThread(NULL, 0, notify_thread, handles, 0, NULL);
		CHECK(!WaitForSingleObject(thread, 5000));
		CloseHandle(thread);
		wait = WaitForSingleObject(event, 50);
		CHECK(wait == (i & 1 ? WAIT_TIMEOUT : WAIT_OBJECT_0), "%lu: %lu", i, wait);
		sub = create(key, L"sub", 0);
		RegCloseKey(sub);
		wait = WaitForSingleObject(event, i & 1 ? 1000 : 20);
		CHECK(wait == (i & 1 ? WAIT_OBJECT_0 : WAIT_TIMEOUT), "%lu: %lu", i, wait);
		CHECK(!RegDeleteKeyW(key, L"sub"));
		RegCloseKey(watched);
	}

	CHECK(RegNotifyChangeKeyValue(key, FALSE, REG_NOTIFY_CHANGE_NAME, NULL, TRUE) == ERROR_INVALID_PARAMETER);
	ret = pNtNotifyChangeKey(key, event, NULL, NULL, &io, REG_NOTIFY_CHANGE_NAME, FALSE, &io, sizeof(io), TRUE);
	CHECK(ret == STATUS_BAD_PARAM, "%#lx", ret);
	CHECK(!RegOpenKeyExW(key, NULL, 0, KEY_QUERY_VALUE, &watched));
	ret = pNtNotifyChangeKey(watched, event, NULL, NULL, &io, REG_NOTIFY_CHANGE_NAME, FALSE, NULL, 0, TRUE);
	CHECK(ret == STATUS_DENIED, "%#lx", ret);
	RegCloseKey(watched);
	RegCloseKey(key);
	CloseHandle(event);
}

static void test_two_keys(void)
{
	static const WCHAR second_name[] = L"\\Registry\\Machine\\Software\\lsw-regnt";
	static IO_STATUS_BLOCK io;
	HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
	UNICODE_STRING name = str(second_name);
	OBJECT_ATTRIBUTES attr = { .Length = sizeof(attr), .ObjectName = &name, .Attributes = OBJ_CASE_INSENSITIVE };
	HKEY key = create(root, L"first", 0), second = create(HKEY_LOCAL_MACHINE, ROOT, 0), watched, sub;
	NTSTATUS ret;
	DWORD i;

	for (i = 0; i < 2; i++) {
		IO_STATUS_BLOCK *ptr = i ? &io : NULL;

		CHECK(!RegOpenKeyExW(key, NULL, 0, KEY_READ, &watched));
		ret = pNtNotifyChangeMultipleKeys(watched, 1, &attr, event, NULL, NULL, ptr, REG_NOTIFY_CHANGE_NAME, TRUE,
						  NULL, 0, TRUE);
		CHECK(ret == STATUS_IS_PENDING, "%#lx", ret);
		CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
		sub = create(second, L"a", 0);
		CHECK(!WaitForSingleObject(event, 1000));
		CHECK(!i || io.Status == STATUS_ENUM_DIR, "%#lx", io.Status);
		RegCloseKey(sub);

		/* it goes on with both of them */
		ret = pNtNotifyChangeKey(watched, event, NULL, NULL, ptr, REG_NOTIFY_CHANGE_NAME, TRUE, NULL, 0, TRUE);
		CHECK(ret == STATUS_IS_PENDING, "%#lx", ret);
		sub = create(key, L"b", 0);
		CHECK(!WaitForSingleObject(event, 1000));
		RegCloseKey(sub);
		CHECK(!RegDeleteKeyW(second, L"a"));
		CHECK(WaitForSingleObject(event, 20) == WAIT_TIMEOUT);
		ret = pNtNotifyChangeKey(watched, event, NULL, NULL, ptr, REG_NOTIFY_CHANGE_NAME, TRUE, NULL, 0, TRUE);
		CHECK(ret == STATUS_IS_PENDING, "%#lx", ret);
		RegCloseKey(create(second, L"a", 0));
		CHECK(!WaitForSingleObject(event, 1000));
		CHECK(!RegDeleteKeyW(second, L"a"));
		CHECK(!RegDeleteKeyW(key, L"b"));

		ret = pNtNotifyChangeKey(watched, event, NULL, NULL, ptr, REG_NOTIFY_CHANGE_NAME, TRUE, NULL, 0, TRUE);
		CHECK(ret == STATUS_IS_PENDING, "%#lx", ret);
		RegCloseKey(watched);
		CHECK(!WaitForSingleObject(event, 1000));
		CHECK(!i || io.Status == STATUS_CLEANUP, "%#lx", io.Status);
		RegCloseKey(create(second, L"a", 0));
		CHECK(!RegDeleteKeyW(second, L"a"));
		CHECK(WaitForSingleObject(event, 20) == WAIT_TIMEOUT);
	}
	ret = pNtNotifyChangeMultipleKeys(key, 2, &attr, event, NULL, NULL, &io, REG_NOTIFY_CHANGE_NAME, TRUE, NULL, 0, TRUE);
	CHECK(ret == STATUS_BAD_PARAM, "%#lx", ret);
	name = str(L"\\Registry\\Machine\\Software\\lsw-missing");
	ret = pNtNotifyChangeMultipleKeys(key, 1, &attr, event, NULL, NULL, &io, REG_NOTIFY_CHANGE_NAME, TRUE, NULL, 0, TRUE);
	CHECK(ret == STATUS_NOT_FOUND, "%#lx", ret);

	RegCloseKey(second);
	RegDeleteTreeW(HKEY_LOCAL_MACHINE, ROOT);
	RegCloseKey(key);
	CloseHandle(event);
}

static DWORD WINAPI open_roots(void *arg)
{
	HKEY key;

	for (int i = 0; i < 100; i++) {
		CHECK(!RegOpenKeyExW(HKEY_CURRENT_USER, L"Software", 0, KEY_READ, &key));
		RegCloseKey(key);
		CHECK(!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software", 0, KEY_READ, &key));
		RegCloseKey(key);
	}
	return 0;
}

/* for the rest of the process every use of a predefined key opens and closes it */
static void test_cache(void)
{
	LSTATUS (WINAPI *pRegDisablePredefinedCacheEx)(void) =
		(void *)GetProcAddress(GetModuleHandleW(L"advapi32.dll"), "RegDisablePredefinedCacheEx");
	DWORD before, after;
	HANDLE thread;

	CHECK(pRegDisablePredefinedCacheEx != NULL);
	if (!pRegDisablePredefinedCacheEx)
		return;
	open_roots(NULL);
	CHECK(!pRegDisablePredefinedCacheEx());
	GetProcessHandleCount(GetCurrentProcess(), &before);
	open_roots(NULL);
	for (int i = 0; i < 20; i++) {
		thread = CreateThread(NULL, 0, open_roots, NULL, 0, NULL);
		WaitForSingleObject(thread, 10000);
		CloseHandle(thread);
	}
	GetProcessHandleCount(GetCurrentProcess(), &after);
	CHECK(after <= before + 5, "%lu handles, then %lu", before, after);
}

int main(int argc, char **argv)
{
	HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");

	if (argc > 1 && !strcmp(argv[1], "check"))
		return check_saved();

	pNtSetInformationKey = (void *)GetProcAddress(ntdll, "NtSetInformationKey");
	pNtQueryMultipleValueKey = (void *)GetProcAddress(ntdll, "NtQueryMultipleValueKey");
	pNtNotifyChangeKey = (void *)GetProcAddress(ntdll, "NtNotifyChangeKey");
	pNtNotifyChangeMultipleKeys = (void *)GetProcAddress(ntdll, "NtNotifyChangeMultipleKeys");
	RegDeleteTreeW(HKEY_CURRENT_USER, ROOT);
	RegDeleteTreeW(HKEY_LOCAL_MACHINE, ROOT);
	CHECK(RegOpenKeyExW(HKEY_CURRENT_USER, ROOT, 0, KEY_READ, &root) == ERROR_FILE_NOT_FOUND, "keys are left");
	root = create(HKEY_CURRENT_USER, ROOT, 0);

	RUN(test_flags);
	RUN(test_time);
	RUN(test_security);
	RUN(test_backup);
	RUN(test_aligned);
	RUN(test_multiple);
	RUN(test_notify);
	RUN(test_two_keys);
	RUN(test_cache);

	RegCloseKey(root);
	if (!getenv("LSW_KEEP_KEYS"))
		RegDeleteTreeW(HKEY_CURRENT_USER, ROOT);
	return finish("regnt");
}
