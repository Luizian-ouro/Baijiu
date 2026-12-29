/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Registry transactions: isolated until the commit, gone after a rollback. */
#include "wintest.h"
#include <winreg.h>
#include <ktmw32.h>
#include <sddl.h>
#include <wchar.h>

#define ROOT L"Software\\lsw-regtx"
#define STATUS_BAD_PARAM     ((NTSTATUS)0xc000000d)
#define STATUS_NO_NAME       ((NTSTATUS)0xc0000034)
#define STATUS_NO_ACCESS     ((NTSTATUS)0xc0000022)
#define STATUS_WAS_ABORTED   ((NTSTATUS)0xc0190015)
#define STATUS_WAS_COMMITTED ((NTSTATUS)0xc0190016)

static NTSTATUS (NTAPI *pNtCreateRegistryTransaction)(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *, ULONG);
static NTSTATUS (NTAPI *pNtOpenRegistryTransaction)(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *);
static NTSTATUS (NTAPI *pNtCommitRegistryTransaction)(HANDLE, ULONG);
static NTSTATUS (NTAPI *pNtRollbackRegistryTransaction)(HANDLE, ULONG);
static LONG (WINAPI *pRegRenameKey)(HKEY, const WCHAR *, const WCHAR *);

static HKEY root;
static char self[MAX_PATH];

static HANDLE begin(void)
{
	HANDLE tx = CreateTransaction(NULL, NULL, 0, 0, 0, 0, NULL);

	CHECK(tx != INVALID_HANDLE_VALUE);
	return tx;
}

static LONG create_tx(HANDLE tx, HKEY parent, const WCHAR *name, HKEY *key)
{
	*key = NULL;
	return RegCreateKeyTransactedW(parent, name, 0, NULL, 0, KEY_ALL_ACCESS, NULL, key, NULL, tx, NULL);
}

static LONG open_tx(HANDLE tx, HKEY parent, const WCHAR *name, HKEY *key)
{
	*key = NULL;
	return RegOpenKeyTransactedW(parent, name, 0, KEY_ALL_ACCESS, key, tx, NULL);
}

static LONG delete_tx(HANDLE tx, HKEY parent, const WCHAR *name)
{
	return RegDeleteKeyTransactedW(parent, name, 0, 0, tx, NULL);
}

static HKEY create(HKEY parent, const WCHAR *name)
{
	HKEY key = NULL;
	LONG ret = RegCreateKeyExW(parent, name, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, NULL);

	CHECK(!ret, "%ls: %ld", name, ret);
	return key;
}

static BOOL exists(HKEY parent, const WCHAR *name)
{
	HKEY key;

	if (RegOpenKeyExW(parent, name, 0, KEY_READ, &key))
		return FALSE;
	RegCloseKey(key);
	return TRUE;
}

static BOOL exists_tx(HANDLE tx, HKEY parent, const WCHAR *name)
{
	HKEY key;

	if (open_tx(tx, parent, name, &key))
		return FALSE;
	RegCloseKey(key);
	return TRUE;
}

static LONG set(HKEY key, const WCHAR *name, DWORD data)
{
	return RegSetValueExW(key, name, 0, REG_DWORD, (BYTE *)&data, sizeof(data));
}

/* -1 if there is no such value */
static LONG get(HKEY key, const WCHAR *name)
{
	DWORD data = 0, size = sizeof(data);
	LONG ret = RegQueryValueExW(key, name, NULL, NULL, (BYTE *)&data, &size);

	return ret == ERROR_FILE_NOT_FOUND ? -1 : ret ? -ret : (LONG)data;
}

static DWORD subkeys(HKEY key)
{
	DWORD count = ~0u;

	RegQueryInfoKeyW(key, NULL, NULL, NULL, &count, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
	return count;
}

static void test_create(void)
{
	HKEY key, sub, other, parent;
	WCHAR class[20];
	DWORD disp, len;
	HANDLE tx;
	LONG ret;

	for (int commit = 0; commit < 2; commit++) {
		tx = begin();
		ret = RegCreateKeyTransactedW(root, L"new", 0, (WCHAR *)L"Class", 0, KEY_ALL_ACCESS, NULL, &key, &disp, tx, NULL);
		CHECK(!ret && disp == REG_CREATED_NEW_KEY, "%ld %lu", ret, disp);
		CHECK(!set(key, L"one", 1));
		CHECK(!set(key, L"", 2));
		CHECK(get(key, L"one") == 1 && get(key, NULL) == 2);
		CHECK(!exists(root, L"new"), "visible before the commit");
		CHECK(subkeys(root) == 0, "%lu", subkeys(root));
		CHECK(exists_tx(tx, root, L"new") && exists_tx(tx, root, L"NEW"));

		ret = RegCreateKeyTransactedA(root, "new", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &other, &disp, tx, NULL);
		CHECK(!ret && disp == REG_OPENED_EXISTING_KEY, "%ld %lu", ret, disp);
		CHECK(get(other, L"one") == 1, "%ld", get(other, L"one"));
		CHECK(!set(other, L"one", 3) && get(key, L"one") == 3);
		RegCloseKey(other);

		/* all the missing keys of a path */
		ret = create_tx(tx, key, L"a\\b\\c", &sub);
		CHECK(!ret, "%ld", ret);
		CHECK(!set(sub, L"deep", 4));
		RegCloseKey(sub);
		CHECK(!create_tx(tx, root, L"x\\y", &sub));
		RegCloseKey(sub);
		CHECK(exists_tx(tx, root, L"new\\a\\b\\c") && exists_tx(tx, root, L"x"));
		CHECK(subkeys(key) == 1, "%lu", subkeys(key));

		/* the parent as the transaction sees it */
		ret = RegOpenKeyTransactedA(root, "", 0, KEY_READ, &parent, tx, NULL);
		CHECK(!ret, "%ld", ret);
		CHECK(subkeys(parent) == 2, "%lu", subkeys(parent));
		len = ARRAYSIZE(class);
		ret = RegEnumKeyExW(parent, 0, class, &len, NULL, NULL, NULL, NULL);
		CHECK(!ret && !wcscmp(class, L"new"), "%ld %ls", ret, class);
		len = ARRAYSIZE(class);
		ret = RegEnumKeyExW(root, 0, class, &len, NULL, NULL, NULL, NULL);
		CHECK(ret == ERROR_NO_MORE_ITEMS, "%ld", ret);

		CHECK(commit ? CommitTransaction(tx) : RollbackTransaction(tx));
		CHECK(exists(root, L"new") == commit && exists(root, L"x\\y") == commit);
		CHECK(subkeys(root) == (commit ? 2 : 0), "%lu", subkeys(root));

		/* the handles are of no use any more */
		len = 0;
		ret = RegQueryValueExW(key, L"one", NULL, NULL, NULL, &len);
		CHECK(ret == ERROR_TRANSACTION_NOT_ACTIVE, "%ld", ret);
		ret = set(key, L"one", 5);
		CHECK(ret == ERROR_TRANSACTION_NOT_ACTIVE, "%ld", ret);
		ret = RegQueryInfoKeyW(parent, NULL, NULL, NULL, &len, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
		CHECK(ret == ERROR_TRANSACTION_NOT_ACTIVE, "%ld", ret);
		ret = open_tx(tx, root, L"new", &other);
		CHECK(ret == ERROR_TRANSACTION_NOT_ACTIVE, "%ld", ret);
		RegCloseKey(parent);
		RegCloseKey(key);

		SetLastError(0);
		CHECK(!CommitTransaction(tx));
		CHECK(GetLastError() == (commit ? ERROR_TRANSACTION_ALREADY_COMMITTED : ERROR_TRANSACTION_ALREADY_ABORTED));
		SetLastError(0);
		CHECK(!RollbackTransaction(tx));
		CHECK(GetLastError() == (commit ? ERROR_TRANSACTION_ALREADY_COMMITTED : ERROR_TRANSACTION_ALREADY_ABORTED));
		CloseHandle(tx);
	}

	key = create(root, L"new");
	CHECK(get(key, L"one") == 3 && get(key, NULL) == 2, "%ld %ld", get(key, L"one"), get(key, NULL));
	len = ARRAYSIZE(class);
	ret = RegQueryInfoKeyW(key, class, &len, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
	CHECK(!ret && !wcscmp(class, L"Class"), "%ld %ls", ret, class);
	sub = create(key, L"a\\b\\c");
	CHECK(get(sub, L"deep") == 4, "%ld", get(sub, L"deep"));
	RegCloseKey(sub);
	RegCloseKey(key);
	CHECK(!RegDeleteTreeW(root, NULL));
}

static void test_change(void)
{
	HKEY key = create(root, L"key"), view;
	FILETIME before, after;
	HANDLE tx;
	LONG ret;

	RegCloseKey(create(key, L"sub"));
	set(key, L"a", 1);
	set(key, L"b", 2);
	for (int commit = 0; commit < 2; commit++) {
		RegQueryInfoKeyW(key, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &before);
		Sleep(20);
		tx = begin();
		ret = open_tx(tx, root, L"key", &view);
		CHECK(!ret, "%ld", ret);
		CHECK(get(view, L"a") == 1 && get(view, L"b") == 2 && subkeys(view) == 1);
		CHECK(!set(view, L"a", 10) && !set(view, L"c", 30));
		CHECK(!RegDeleteValueW(view, L"b"));
		ret = RegDeleteValueW(view, L"none");
		CHECK(ret == ERROR_FILE_NOT_FOUND, "%ld", ret);
		CHECK(get(view, L"a") == 10 && get(view, L"b") == -1 && get(view, L"c") == 30);
		CHECK(get(key, L"a") == 1 && get(key, L"b") == 2 && get(key, L"c") == -1, "not isolated");
		RegQueryInfoKeyW(key, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &after);
		CHECK(!CompareFileTime(&before, &after));
		CHECK(commit ? CommitTransaction(tx) : RollbackTransaction(tx));
		if (commit)
			CHECK(get(key, L"a") == 10 && get(key, L"b") == -1 && get(key, L"c") == 30);
		else
			CHECK(get(key, L"a") == 1 && get(key, L"b") == 2 && get(key, L"c") == -1);
		RegQueryInfoKeyW(key, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &after);
		CHECK(CompareFileTime(&before, &after) == (commit ? -1 : 0));
		CHECK(exists(key, L"sub"));
		RegCloseKey(view);
		CloseHandle(tx);
	}
	RegCloseKey(key);
	CHECK(!RegDeleteTreeW(root, NULL));
}

static void test_delete(void)
{
	HKEY key, view, sub;
	HANDLE tx;
	LONG ret;

	for (int commit = 0; commit < 2; commit++) {
		key = create(root, L"key");
		set(key, L"a", 1);
		RegCloseKey(create(key, L"sub\\leaf"));
		RegCloseKey(create(key, L"sub2"));
		tx = begin();
		ret = delete_tx(tx, root, L"key");
		CHECK(ret == ERROR_ACCESS_DENIED, "%ld", ret);
		ret = delete_tx(tx, key, L"none");
		CHECK(ret == ERROR_FILE_NOT_FOUND, "%ld", ret);
		ret = RegDeleteKeyTransactedA(key, "sub2", 0, 0, tx, NULL);
		CHECK(!ret, "%ld", ret);
		CHECK(!exists_tx(tx, key, L"sub2") && exists(key, L"sub2"));
		ret = delete_tx(tx, key, L"sub2");
		CHECK(ret == ERROR_FILE_NOT_FOUND, "%ld", ret);

		/* all of it, then a new key with the same name */
		ret = open_tx(tx, root, L"key", &view);
		CHECK(!ret, "%ld", ret);
		CHECK(subkeys(view) == 1 && subkeys(key) == 2, "%lu %lu", subkeys(view), subkeys(key));
		ret = RegDeleteTreeW(view, NULL);
		CHECK(!ret, "%ld", ret);
		CHECK(subkeys(view) == 0 && get(view, L"a") == -1);
		CHECK(subkeys(key) == 2 && get(key, L"a") == 1 && exists(key, L"sub\\leaf"));
		ret = delete_tx(tx, root, L"key");
		CHECK(!ret, "%ld", ret);
		CHECK(!exists_tx(tx, root, L"key") && exists(root, L"key"));
		ret = set(view, L"x", 1);
		CHECK(ret == ERROR_KEY_DELETED, "%ld", ret);
		RegCloseKey(view);
		if (commit) {
			CHECK(!create_tx(tx, root, L"key", &view));
			CHECK(subkeys(view) == 0 && get(view, L"a") == -1);
			CHECK(!set(view, L"new", 2));
			CHECK(!create_tx(tx, view, L"sub", &sub));
			CHECK(!set(sub, L"new", 3));
			RegCloseKey(sub);
			RegCloseKey(view);
			CHECK(get(key, L"new") == -1 && get(key, L"a") == 1);
		}
		CHECK(commit ? CommitTransaction(tx) : RollbackTransaction(tx));
		CloseHandle(tx);
		if (commit) {
			ret = set(key, L"x", 1);
			CHECK(ret == ERROR_KEY_DELETED, "%ld", ret);
			RegCloseKey(key);
			key = create(root, L"key");
			CHECK(get(key, L"new") == 2 && get(key, L"a") == -1);
			CHECK(subkeys(key) == 1 && !exists(key, L"sub\\leaf"), "%lu", subkeys(key));
		} else {
			CHECK(subkeys(key) == 2 && get(key, L"a") == 1 && exists(key, L"sub\\leaf"));
		}
		RegCloseKey(key);
	}

	tx = begin();
	CHECK(!delete_tx(tx, root, L"key\\sub") && !delete_tx(tx, root, L"key"));
	CHECK(CommitTransaction(tx));
	CloseHandle(tx);
	CHECK(!exists(root, L"key") && !subkeys(root));
}

/* what ends a transaction besides the functions for this */
static void test_end(void)
{
	STARTUPINFOA si = { .cb = sizeof(si) };
	PROCESS_INFORMATION pi;
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	HANDLE tx, tx2, event;
	char cmd[MAX_PATH + 40];
	HKEY key;
	LONG ret;

	tx = begin();
	CHECK(!create_tx(tx, root, L"new", &key));
	CHECK(DuplicateHandle(GetCurrentProcess(), tx, GetCurrentProcess(), &tx2, 0, FALSE, DUPLICATE_SAME_ACCESS));
	CloseHandle(tx);
	CHECK(!set(key, L"a", 1));
	CloseHandle(tx2);
	ret = set(key, L"a", 1);
	CHECK(ret == ERROR_TRANSACTION_NOT_ACTIVE, "%ld", ret);
	RegCloseKey(key);
	CHECK(!exists(root, L"new"));

	tx = CreateTransaction(NULL, NULL, 0, 0, 0, 100, NULL);
	CHECK(!create_tx(tx, root, L"new", &key));
	CHECK(!set(key, L"a", 1));
	Sleep(300);
	ret = set(key, L"a", 1);
	CHECK(ret == ERROR_TRANSACTION_NOT_ACTIVE, "%ld", ret);
	SetLastError(0);
	CHECK(!CommitTransaction(tx) && GetLastError() == ERROR_TRANSACTION_ALREADY_ABORTED);
	RegCloseKey(key);
	CloseHandle(tx);
	CHECK(!exists(root, L"new"));

	/* another process that is ended */
	event = CreateEventA(&sa, TRUE, FALSE, NULL);
	sprintf(cmd, "\"%s\" child %lu", self, HandleToUlong(event));
	CHECK(CreateProcessA(self, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi));
	CHECK(!WaitForSingleObject(event, 30000));
	CHECK(!exists(root, L"child"));
	TerminateProcess(pi.hProcess, 0);
	WaitForSingleObject(pi.hProcess, 10000);
	CHECK(!exists(root, L"child"));
	key = create(root, L"child");
	CHECK(!set(key, L"a", 1));
	RegCloseKey(key);
	RegDeleteKeyW(root, L"child");
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	CloseHandle(event);
}

static int child(HANDLE event)
{
	HANDLE tx = begin();
	HKEY key;

	CHECK(!RegOpenKeyExW(HKEY_CURRENT_USER, ROOT, 0, KEY_ALL_ACCESS, &root));
	CHECK(!create_tx(tx, root, L"child", &key));
	CHECK(!set(key, L"a", 1));
	SetEvent(event);
	Sleep(30000);
	return failures;
}

static void test_conflicts(void)
{
	HKEY key = create(root, L"key"), one, two, sub, sub2;
	HANDLE tx1, tx2;
	LONG ret;

	RegCloseKey(create(key, L"sub"));
	set(key, L"a", 1);

	/* two transactions */
	tx1 = begin();
	tx2 = begin();
	CHECK(!open_tx(tx1, root, L"key", &one) && !open_tx(tx2, root, L"key", &two));
	CHECK(!set(one, L"a", 2));
	CHECK(get(two, L"a") == 1, "%ld", get(two, L"a"));
	ret = set(two, L"a", 3);
	CHECK(ret == ERROR_TRANSACTIONAL_CONFLICT, "%ld", ret);
	ret = delete_tx(tx2, root, L"key\\sub");
	CHECK(!ret, "%ld", ret);
	CHECK(!create_tx(tx1, one, L"new", &sub));
	ret = create_tx(tx2, two, L"new", &sub2);
	CHECK(ret == ERROR_TRANSACTIONAL_CONFLICT, "%ld", ret);
	RegCloseKey(sub);
	/* different subkeys don't matter */
	ret = create_tx(tx2, two, L"new2", &sub2);
	CHECK(!ret, "%ld", ret);
	RegCloseKey(sub2);
	CHECK(CommitTransaction(tx1));
	CHECK(get(two, L"a") == 2, "%ld", get(two, L"a"));
	CHECK(exists_tx(tx2, two, L"new") && subkeys(two) == 2, "%lu", subkeys(two));
	CHECK(CommitTransaction(tx2));
	CHECK(get(key, L"a") == 2 && exists(key, L"new") && exists(key, L"new2") && !exists(key, L"sub"));
	RegCloseKey(one);
	RegCloseKey(two);
	CloseHandle(tx1);
	CloseHandle(tx2);

	/* a change without a transaction to what one has changed rolls that back */
	tx1 = begin();
	CHECK(!open_tx(tx1, root, L"key", &one));
	CHECK(!set(one, L"a", 5));
	CHECK(!set(key, L"b", 6));
	SetLastError(0);
	CHECK(!CommitTransaction(tx1) && GetLastError() == ERROR_TRANSACTION_ALREADY_ABORTED);
	CHECK(get(key, L"a") == 2 && get(key, L"b") == 6);
	RegCloseKey(one);
	CloseHandle(tx1);

	/* but not to what it has only read */
	tx1 = begin();
	CHECK(!open_tx(tx1, root, L"key", &one));
	CHECK(get(one, L"b") == 6 && subkeys(one) == 2);
	CHECK(!create_tx(tx1, one, L"mine", &sub));
	CHECK(!set(sub, L"x", 1));
	CHECK(!set(key, L"b", 7));
	RegCloseKey(create(key, L"other"));
	CHECK(!RegDeleteKeyW(key, L"new2"));
	CHECK(get(one, L"b") == 7, "%ld", get(one, L"b"));
	CHECK(subkeys(one) == 3 && exists_tx(tx1, one, L"other") && exists_tx(tx1, one, L"mine") &&
	      !exists_tx(tx1, one, L"new2"), "%lu", subkeys(one));
	CHECK(CommitTransaction(tx1));
	CHECK(subkeys(key) == 3 && exists(key, L"other") && exists(key, L"mine"), "%lu", subkeys(key));
	RegCloseKey(sub);
	RegCloseKey(one);
	CloseHandle(tx1);

	/* a key that both create, and one that is deleted */
	tx1 = begin();
	CHECK(!create_tx(tx1, root, L"both", &one));
	two = create(root, L"both");
	CHECK(!set(two, L"a", 1));
	SetLastError(0);
	CHECK(!CommitTransaction(tx1) && GetLastError() == ERROR_TRANSACTION_ALREADY_ABORTED);
	CHECK(get(two, L"a") == 1);
	RegCloseKey(one);
	CloseHandle(tx1);
	tx1 = begin();
	CHECK(!open_tx(tx1, root, L"both", &one));
	CHECK(!set(one, L"a", 2));
	CHECK(!RegDeleteKeyW(root, L"both"));
	SetLastError(0);
	CHECK(!CommitTransaction(tx1) && GetLastError() == ERROR_TRANSACTION_ALREADY_ABORTED);
	CHECK(!exists(root, L"both"));
	RegCloseKey(one);
	RegCloseKey(two);
	CloseHandle(tx1);

	RegCloseKey(key);
	CHECK(!RegDeleteTreeW(root, NULL));
}

/* only what is opened with the transaction belongs to it */
static void test_relative(void)
{
	HKEY key = create(root, L"key"), view, sub;
	HANDLE tx = begin(), tx2 = begin();
	LONG ret;

	RegCloseKey(create(key, L"sub"));
	CHECK(!open_tx(tx, root, L"key", &view));
	CHECK(!RegCreateKeyExW(view, L"plain", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sub, NULL));
	CHECK(!set(sub, L"a", 1));
	RegCloseKey(sub);
	CHECK(exists(key, L"plain"), "not a normal key");
	CHECK(exists(view, L"sub") && exists(view, L"plain"));
	CHECK(!RegDeleteKeyW(view, L"plain"));
	CHECK(!exists(key, L"plain"));

	CHECK(!create_tx(tx, view, L"new", &sub));
	CHECK(!exists(view, L"new"));
	ret = RegOpenKeyExW(sub, L"x", 0, KEY_READ, &key);
	CHECK(ret == ERROR_FILE_NOT_FOUND, "%ld", ret);
	RegCloseKey(sub);
	CHECK(!exists_tx(tx2, view, L"new") && exists_tx(tx2, view, L"sub"));

	/* bad parameters */
	ret = RegOpenKeyTransactedW(root, L"key", 0, KEY_READ, &sub, NULL, NULL);
	CHECK(ret == ERROR_INVALID_HANDLE, "%ld", ret);
	ret = RegOpenKeyTransactedW(root, L"key", 0, KEY_READ, &sub, GetCurrentProcess(), NULL);
	CHECK(ret == ERROR_INVALID_HANDLE, "%ld", ret);
	ret = RegOpenKeyTransactedW(root, L"key", 0, KEY_READ, &sub, tx, &ret);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%ld", ret);
	ret = delete_tx(tx, root, NULL);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%ld", ret);
	RegCloseKey(view);
	CloseHandle(tx);
	CloseHandle(tx2);
	CHECK(!RegDeleteTreeW(root, NULL));
}

static BOOL same_sd(HKEY key, SECURITY_DESCRIPTOR *sd)
{
	char buffer[1024], *a, *b;
	DWORD len = sizeof(buffer);
	BOOL ret;

	if (RegGetKeySecurity(key, DACL_SECURITY_INFORMATION, buffer, &len))
		return FALSE;
	ConvertSecurityDescriptorToStringSecurityDescriptorA(buffer, 1, DACL_SECURITY_INFORMATION, &a, NULL);
	ConvertSecurityDescriptorToStringSecurityDescriptorA(sd, 1, DACL_SECURITY_INFORMATION, &b, NULL);
	ret = !strcmp(a, b);
	LocalFree(a);
	LocalFree(b);
	return ret;
}

static void test_other_operations(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa) };
	WCHAR path[MAX_PATH], name[MAX_PATH];
	HKEY key = create(root, L"key"), view, sub;
	HANDLE tx, event = CreateEventW(NULL, FALSE, FALSE, NULL);
	DWORD type, size;
	LONG ret;

	/* a notification comes with the commit */
	CHECK(!RegNotifyChangeKeyValue(root, TRUE, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, event, TRUE));
	tx = begin();
	CHECK(!open_tx(tx, root, L"key", &view));
	CHECK(!set(view, L"a", 1));
	CHECK(!create_tx(tx, view, L"sub", &sub));
	CHECK(WaitForSingleObject(event, 50) == WAIT_TIMEOUT);
	RegCloseKey(sub);
	RegCloseKey(view);
	CHECK(CommitTransaction(tx));
	CHECK(!WaitForSingleObject(event, 1000));
	CloseHandle(tx);

	/* security */
	ConvertStringSecurityDescriptorToSecurityDescriptorA("D:P(A;;KA;;;BA)(A;;KA;;;SY)(A;;KR;;;WD)", 1,
							     &sa.lpSecurityDescriptor, NULL);
	tx = begin();
	ret = RegCreateKeyTransactedW(root, L"secure", 0, NULL, 0, KEY_ALL_ACCESS, &sa, &sub, NULL, tx, NULL);
	CHECK(!ret, "%ld", ret);
	CHECK(same_sd(sub, sa.lpSecurityDescriptor));
	RegCloseKey(sub);
	CHECK(!open_tx(tx, root, L"key", &view));
	ret = RegSetKeySecurity(view, DACL_SECURITY_INFORMATION, sa.lpSecurityDescriptor);
	CHECK(!ret, "%ld", ret);
	CHECK(same_sd(view, sa.lpSecurityDescriptor) && !same_sd(key, sa.lpSecurityDescriptor));
	RegCloseKey(view);
	CHECK(CommitTransaction(tx));
	CloseHandle(tx);
	CHECK(same_sd(key, sa.lpSecurityDescriptor));
	CHECK(!RegOpenKeyExW(root, L"secure", 0, KEY_READ, &sub));
	CHECK(same_sd(sub, sa.lpSecurityDescriptor));
	RegCloseKey(sub);
	LocalFree(sa.lpSecurityDescriptor);

	/* volatile keys and links */
	tx = begin();
	ret = RegCreateKeyTransactedW(root, L"volatile", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &sub, NULL, tx, NULL);
	CHECK(!ret, "%ld", ret);
	ret = create_tx(tx, sub, L"not", &view);
	CHECK(ret == ERROR_CHILD_MUST_BE_VOLATILE, "%ld", ret);
	RegCloseKey(sub);
	ret = RegCreateKeyTransactedW(root, L"link", 0, NULL, REG_OPTION_VOLATILE | REG_OPTION_CREATE_LINK,
				      KEY_ALL_ACCESS, NULL, &sub, NULL, tx, NULL);
	CHECK(!ret, "%ld", ret);
	GetWindowsDirectoryW(path, MAX_PATH);	/* only to have a string */
	size = sizeof(path);
	{
		struct { UNICODE_STRING str; WCHAR buffer[MAX_PATH]; } info;
		NTSTATUS (NTAPI *pNtQueryObject)(HANDLE, int, void *, ULONG, ULONG *) =
			(void *)GetProcAddress(GetModuleHandleA("ntdll"), "NtQueryObject");

		CHECK(!pNtQueryObject(key, 1, &info, sizeof(info), &size));
		wcscpy(path, info.str.Buffer);
	}
	size = wcslen(path) * sizeof(WCHAR);
	ret = RegSetValueExW(sub, L"SymbolicLinkValue", 0, REG_LINK, (BYTE *)path, size);
	CHECK(!ret, "%ld", ret);
	RegCloseKey(sub);
	ret = open_tx(tx, root, L"link", &sub);
	CHECK(!ret, "%ld", ret);
	CHECK(get(sub, L"a") == 1, "%ld", get(sub, L"a"));
	CHECK(!set(sub, L"through", 1) && get(key, L"through") == -1);
	RegCloseKey(sub);
	CHECK(CommitTransaction(tx));
	CloseHandle(tx);
	CHECK(get(key, L"through") == 1);
	CHECK(!RegOpenKeyExW(root, L"link", 0, KEY_READ, &sub));
	CHECK(get(sub, L"a") == 1, "%ld", get(sub, L"a"));
	RegCloseKey(sub);
	ret = RegOpenKeyExW(root, L"link", REG_OPTION_OPEN_LINK, KEY_ALL_ACCESS, &sub);
	CHECK(!ret, "%ld", ret);
	size = sizeof(name);
	ret = RegQueryValueExW(sub, L"SymbolicLinkValue", NULL, &type, (BYTE *)name, &size);
	CHECK(!ret && type == REG_LINK && size == wcslen(path) * sizeof(WCHAR), "%ld", ret);
	RegCloseKey(sub);

	/* not possible in a transaction, but nothing else may happen */
	tx = begin();
	CHECK(!open_tx(tx, root, L"key", &view));
	if (pRegRenameKey) {
		ret = pRegRenameKey(view, NULL, L"renamed");
		CHECK(ret, "renamed");
	}
	CHECK(exists(root, L"key") && !exists(root, L"renamed"));
	CHECK(!RegFlushKey(view));
	RegCloseKey(view);
	CloseHandle(tx);

	RegCloseKey(key);
	CloseHandle(event);
	CHECK(!RegDeleteTreeW(root, NULL));
}

/* the 32-bit view */
static void test_wow64(void)
{
	static const WCHAR path[] = L"Software\\lsw-regtx";
	HANDLE tx = begin();
	BOOL wow64 = FALSE;
	HKEY key;
	LONG ret;

	if (sizeof(void *) == 4 && (!IsWow64Process(GetCurrentProcess(), &wow64) || !wow64)) {
		CloseHandle(tx);
		return;
	}
	RegDeleteTreeW(HKEY_LOCAL_MACHINE, path);
	ret = RegCreateKeyTransactedW(HKEY_LOCAL_MACHINE, path, 0, NULL, 0, KEY_ALL_ACCESS | KEY_WOW64_32KEY, NULL, &key, NULL, tx, NULL);
	CHECK(!ret, "%ld", ret);
	CHECK(!set(key, L"bits", 32));
	RegCloseKey(key);
	ret = RegCreateKeyTransactedW(HKEY_LOCAL_MACHINE, path, 0, NULL, 0, KEY_ALL_ACCESS | KEY_WOW64_64KEY, NULL, &key, NULL, tx, NULL);
	CHECK(!ret, "%ld", ret);
	CHECK(get(key, L"bits") == -1, "%ld", get(key, L"bits"));
	CHECK(!set(key, L"bits", 64));
	RegCloseKey(key);
	for (int commit = 0; commit < 2; commit++) {
		for (int bits = 32; bits <= 64; bits += 32) {
			DWORD flag = bits == 32 ? KEY_WOW64_32KEY : KEY_WOW64_64KEY;

			ret = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ | flag, &key);
			CHECK(ret == (commit ? 0 : ERROR_FILE_NOT_FOUND), "%d: %ld", bits, ret);
			if (!ret) {
				CHECK(get(key, L"bits") == bits, "%d: %ld", bits, get(key, L"bits"));
				RegCloseKey(key);
			}
			if (commit)
				continue;
			ret = RegOpenKeyTransactedW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ | flag, &key, tx, NULL);
			CHECK(!ret && get(key, L"bits") == bits, "%d: %ld %ld", bits, ret, get(key, L"bits"));
			RegCloseKey(key);
		}
		if (!commit)
			CHECK(CommitTransaction(tx));
	}
	CloseHandle(tx);
	tx = begin();
	CHECK(!RegDeleteKeyTransactedW(HKEY_LOCAL_MACHINE, path, KEY_WOW64_32KEY, 0, tx, NULL));
	CHECK(!RegDeleteKeyTransactedW(HKEY_LOCAL_MACHINE, path, KEY_WOW64_64KEY, 0, tx, NULL));
	CHECK(CommitTransaction(tx));
	CloseHandle(tx);
	CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ | KEY_WOW64_32KEY, &key) == ERROR_FILE_NOT_FOUND);
	CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ | KEY_WOW64_64KEY, &key) == ERROR_FILE_NOT_FOUND);
}

static void test_objects(void)
{
	UNICODE_STRING name;
	OBJECT_ATTRIBUTES attr = { .Length = sizeof(attr), .ObjectName = &name, .Attributes = OBJ_CASE_INSENSITIVE };
	DWORD outcome, level, flags, timeout;
	WCHAR desc[MAX_TRANSACTION_DESCRIPTION_LENGTH];
	GUID id = { 0 }, id2 = { 0 };
	HANDLE tx, tx2, query;
	NTSTATUS status;
	HKEY key;

	tx = CreateTransaction(NULL, NULL, 0, 0, 0, 60000, (WCHAR *)L"A description");
	CHECK(tx != INVALID_HANDLE_VALUE);
	CHECK(GetTransactionId(tx, &id));
	tx2 = begin();
	CHECK(GetTransactionId(tx2, &id2));
	CHECK(memcmp(&id, &id2, sizeof(id)) && id.Data1 | id.Data2 | id.Data3);
	CHECK(GetTransactionInformation(tx, &outcome, &level, &flags, &timeout, sizeof(desc), desc));
	CHECK(outcome == TransactionOutcomeUndetermined && timeout == 60000 && !wcscmp(desc, L"A description"),
	      "%lu %lu %ls", outcome, timeout, desc);
	CHECK(GetTransactionInformation(tx2, &outcome, NULL, NULL, &timeout, 0, NULL));
	CHECK(outcome == TransactionOutcomeUndetermined, "%lu", outcome);
	CHECK(CommitTransaction(tx) && RollbackTransaction(tx2));
	CHECK(GetTransactionInformation(tx, &outcome, NULL, NULL, NULL, 0, NULL) && outcome == TransactionOutcomeCommitted);
	CHECK(GetTransactionInformation(tx2, &outcome, NULL, NULL, NULL, 0, NULL) && outcome == TransactionOutcomeAborted);
	CloseHandle(tx2);
	CloseHandle(tx);
	SetLastError(0);
	CHECK(!CommitTransaction(GetCurrentProcess()) && GetLastError() == ERROR_INVALID_HANDLE);

	if (!pNtCreateRegistryTransaction)
		return;
	RtlInitUnicodeString(&name, L"\\BaseNamedObjects\\lsw-regtx");
	status = pNtCreateRegistryTransaction(&tx, TRANSACTION_ALL_ACCESS, &attr, 0);
	CHECK(!status, "%#lx", status);
	status = pNtOpenRegistryTransaction(&tx2, TRANSACTION_ALL_ACCESS, &attr);
	CHECK(!status, "%#lx", status);
	CHECK(GetTransactionId(tx, &id) && GetTransactionId(tx2, &id2) && !memcmp(&id, &id2, sizeof(id)));
	status = pNtOpenRegistryTransaction(&query, TRANSACTION_QUERY_INFORMATION, &attr);
	CHECK(!status, "%#lx", status);
	status = pNtCommitRegistryTransaction(query, 0);
	CHECK(status == STATUS_NO_ACCESS, "%#lx", status);
	CloseHandle(query);
	CHECK(!create_tx(tx, root, L"new", &key));
	RegCloseKey(key);
	CHECK(exists_tx(tx2, root, L"new"));
	status = pNtCommitRegistryTransaction(tx2, 1);
	CHECK(status == STATUS_BAD_PARAM, "%#lx", status);
	status = pNtCommitRegistryTransaction(tx2, 0);
	CHECK(!status, "%#lx", status);
	CHECK(exists(root, L"new"));
	status = pNtRollbackRegistryTransaction(tx, 0);
	CHECK(status == STATUS_WAS_COMMITTED, "%#lx", status);
	CloseHandle(tx);
	CloseHandle(tx2);
	status = pNtOpenRegistryTransaction(&tx2, TRANSACTION_ALL_ACCESS, &attr);
	CHECK(status == STATUS_NO_NAME, "%#lx", status);

	status = pNtCreateRegistryTransaction(&tx, TRANSACTION_ALL_ACCESS, NULL, 0);
	CHECK(!status, "%#lx", status);
	CHECK(!delete_tx(tx, root, L"new"));
	status = pNtRollbackRegistryTransaction(tx, 0);
	CHECK(!status, "%#lx", status);
	status = pNtCommitRegistryTransaction(tx, 0);
	CHECK(status == STATUS_WAS_ABORTED, "%#lx", status);
	CloseHandle(tx);
	CHECK(exists(root, L"new") && !RegDeleteKeyW(root, L"new"));
}

/* Random changes, in a transaction to one tree and without one to another: both have to look the same then. */
#define DUMP_SIZE 200000

static LONG open_any(HANDLE tx, HKEY parent, const WCHAR *name, HKEY *key)
{
	return tx ? open_tx(tx, parent, name, key) : RegOpenKeyExW(parent, name, 0, KEY_ALL_ACCESS, key);
}

static size_t dump(HANDLE tx, HKEY key, WCHAR *buffer, size_t pos)
{
	DWORD len, type, data, size;
	WCHAR name[40];
	HKEY sub;
	LONG ret;

	for (DWORD i = 0; pos < DUMP_SIZE - 200; i++) {
		len = ARRAYSIZE(name);
		data = 0;
		size = sizeof(data);
		ret = RegEnumValueW(key, i, name, &len, NULL, &type, (BYTE *)&data, &size);
		if (ret)
			break;
		pos += swprintf(buffer + pos, 100, L"%ls=%lu:%lu,", name, type, data);
	}
	CHECK(ret == ERROR_NO_MORE_ITEMS, "%ld", ret);
	for (DWORD i = 0; pos < DUMP_SIZE - 200; i++) {
		len = ARRAYSIZE(name);
		ret = RegEnumKeyExW(key, i, name, &len, NULL, NULL, NULL, NULL);
		if (ret)
			break;
		pos += swprintf(buffer + pos, 100, L"%ls{", name);
		ret = open_any(tx, key, name, &sub);
		CHECK(!ret, "%ls: %ld", name, ret);
		if (!ret)
			pos = dump(tx, sub, buffer, pos);
		RegCloseKey(sub);
		wcscpy(buffer + pos++, L"}");
	}
	buffer[pos] = 0;
	return pos;
}

static LONG change(HANDLE tx, HKEY key, int op, const WCHAR *path, const WCHAR *value, DWORD data)
{
	HKEY sub;
	LONG ret;

	switch (op) {
	case 0: case 1: case 2:
		if (tx)
			ret = create_tx(tx, key, path, &sub);
		else
			ret = RegCreateKeyExW(key, path, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sub, NULL);
		if (!ret && op)
			ret = set(sub, value, data);
		break;
	case 3:
		return tx ? delete_tx(tx, key, path) : RegDeleteKeyW(key, path);
	case 4:
		ret = open_any(tx, key, path, &sub);
		if (!ret)
			ret = RegDeleteTreeW(sub, NULL);
		break;
	default:
		ret = open_any(tx, key, path, &sub);
		if (!ret)
			ret = op == 5 ? RegDeleteValueW(sub, value) : set(sub, value, data);
		break;
	}
	if (sub)
		RegCloseKey(sub);
	return ret;
}

static void test_random(void)
{
	WCHAR *before = malloc(DUMP_SIZE * 2), *a = malloc(DUMP_SIZE * 2), *b = malloc(DUMP_SIZE * 2);
	HKEY one = create(root, L"one"), two = create(root, L"two"), view;
	unsigned int seed = getenv("LSW_SEED") ? atoi(getenv("LSW_SEED")) : GetTickCount();
	LONG ret, ret2, start = failures;

	srand(seed);
	for (int round = 0; round < 60 && failures == start; round++) {
		HANDLE tx = begin();
		BOOL commit = rand() % 3;

		dump(NULL, one, before, 0);
		dump(NULL, two, b, 0);
		CHECK(!wcscmp(before, b), "round %d", round);
		CHECK(!open_tx(tx, root, L"one", &view));
		for (int i = 0; i < 60; i++) {
			WCHAR path[100], value[10];
			int op = rand() % 8, len = 0, depth = 1 + rand() % 3;
			DWORD data = rand();

			while (depth--)
				len += swprintf(path + len, 20, L"%lsk%d", len ? L"\\" : L"", rand() % 5);
			swprintf(value, 10, L"v%d", rand() % 4);
			ret = change(tx, rand() % 2 ? view : one, op, path, value, data);
			ret2 = change(NULL, commit ? two : one, commit ? op : -1, commit ? path : L"none", value, data);
			if (!commit)
				ret2 = ret;
			CHECK(ret == ret2, "%d.%d: op %d %ls %ls: %ld %ld", round, i, op, path, value, ret, ret2);
			if (i % 10 == 9) {
				dump(tx, view, a, 0);
				if (commit) {
					dump(NULL, two, b, 0);
					CHECK(!wcscmp(a, b), "round %d.%d:\n%ls\n%ls", round, i, a, b);
				}
				dump(NULL, one, a, 0);
				CHECK(!wcscmp(a, before), "round %d.%d: visible", round, i);
			}
		}
		CHECK(commit ? CommitTransaction(tx) : RollbackTransaction(tx));
		dump(NULL, one, a, 0);
		dump(NULL, two, b, 0);
		CHECK(!wcscmp(a, b), "round %d:\n%ls\n%ls", round, a, b);
		RegCloseKey(view);
		CloseHandle(tx);
	}
	if (failures != start)
		printf("LSW_SEED=%u\n", seed);
	RegCloseKey(one);
	RegCloseKey(two);
	CHECK(!RegDeleteTreeW(root, NULL));
	free(before);
	free(a);
	free(b);
}

/* Two transactions and changes without one in the same tree: a commit works completely or not at all. */
static void test_random_shared(void)
{
	WCHAR *before = malloc(DUMP_SIZE * 2), *a = malloc(DUMP_SIZE * 2), *b = malloc(DUMP_SIZE * 2);
	HKEY one = create(root, L"one"), two = create(root, L"two"), views[2];
	unsigned int seed = getenv("LSW_SEED") ? atoi(getenv("LSW_SEED")) : GetTickCount();
	int commits = 0, aborts = 0;
	LONG ret, start = failures;
	HANDLE txs[2];

	srand(seed);
	for (int round = 0; round < 150 && failures == start; round++) {
		for (int i = 0; i < 2; i++) {
			txs[i] = begin();
			CHECK(!open_tx(txs[i], root, L"one", &views[i]));
		}
		for (int i = 0; i < 30; i++) {
			WCHAR path[100], value[10];
			int who = rand() % 8, op = rand() % 8, len = 0, depth = 1 + rand() % 3;
			DWORD data = rand();

			while (depth--)
				len += swprintf(path + len, 20, L"%lsk%d", len ? L"\\" : L"", rand() % 8);
			swprintf(value, 10, L"v%d", rand() % 4);
			if (who) {
				change(txs[who % 2], one, op, path, value, data);
			} else if (rand() % 3 == 0) {
				ret = change(NULL, one, op, path, value, data);
				CHECK(ret == change(NULL, two, op, path, value, data), "%d.%d: %ld", round, i, ret);
			}
		}
		dump(NULL, one, a, 0);
		dump(NULL, two, b, 0);
		CHECK(!wcscmp(a, b), "round %d:\n%ls\n%ls", round, a, b);
		for (int i = 0; i < 2; i++) {
			DWORD outcome = 0;

			CHECK(GetTransactionInformation(txs[i], &outcome, NULL, NULL, NULL, 0, NULL));
			if (outcome == TransactionOutcomeUndetermined)
				dump(txs[i], views[i], before, 0);
			else
				wcscpy(before, a);
			ret = CommitTransaction(txs[i]);
			CHECK(ret == (outcome == TransactionOutcomeUndetermined), "%lu", outcome);
			ret ? commits++ : aborts++;
			dump(NULL, one, a, 0);
			CHECK(!wcscmp(a, before), "round %d, %d (%ld):\n%ls\n%ls", round, i, ret, a, before);
			RegCloseKey(views[i]);
			CloseHandle(txs[i]);
		}
		CHECK(!RegDeleteTreeW(two, NULL) && !RegCopyTreeW(one, NULL, two));
	}
	CHECK(commits && aborts, "%d %d", commits, aborts);
	printf("     %d commits, %d rolled back by other changes\n", commits, aborts);
	if (failures != start)
		printf("LSW_SEED=%u\n", seed);
	RegCloseKey(one);
	RegCloseKey(two);
	CHECK(!RegDeleteTreeW(root, NULL));
	free(before);
	free(a);
	free(b);
}

static void test_many(void)
{
	enum { COUNT = 3000 };
	HKEY key = create(root, L"many"), view, sub;
	HANDLE tx = begin();
	double start;
	WCHAR name[20];

	for (int i = 0; i < COUNT; i++) {
		swprintf(name, 20, L"old%d", i);
		RegCloseKey(create(key, name));
	}
	start = seconds();
	CHECK(!open_tx(tx, root, L"many", &view));
	for (int i = 0; i < COUNT; i++) {
		swprintf(name, 20, L"new%d", i);
		if (create_tx(tx, view, name, &sub) || set(sub, L"value", i))
			CHECK(0, "%ls", name);
		RegCloseKey(sub);
		swprintf(name, 20, L"old%d", i);
		if (delete_tx(tx, view, name))
			CHECK(0, "%ls", name);
	}
	CHECK(subkeys(view) == COUNT && subkeys(key) == COUNT && exists(key, L"old7") && !exists(key, L"new7"));
	RegCloseKey(view);
	printf("     %d keys created and %d deleted: %.1f ms", COUNT, COUNT, (seconds() - start) * 1000);
	start = seconds();
	CHECK(CommitTransaction(tx));
	printf(", commit %.1f ms\n", (seconds() - start) * 1000);
	CloseHandle(tx);
	CHECK(subkeys(key) == COUNT && !exists(key, L"old7") && exists(key, L"new7"));
	RegCloseKey(key);
	CHECK(!RegDeleteTreeW(root, NULL));
}

int main(int argc, char **argv)
{
	HMODULE ntdll = GetModuleHandleA("ntdll");

	GetModuleFileNameA(NULL, self, sizeof(self));
	if (argc > 2 && !strcmp(argv[1], "child"))
		return child(UlongToHandle(strtoul(argv[2], NULL, 0)));

	pNtCreateRegistryTransaction = (void *)GetProcAddress(ntdll, "NtCreateRegistryTransaction");
	pNtOpenRegistryTransaction = (void *)GetProcAddress(ntdll, "NtOpenRegistryTransaction");
	pNtCommitRegistryTransaction = (void *)GetProcAddress(ntdll, "NtCommitRegistryTransaction");
	pNtRollbackRegistryTransaction = (void *)GetProcAddress(ntdll, "NtRollbackRegistryTransaction");
	pRegRenameKey = (void *)GetProcAddress(GetModuleHandleA("advapi32"), "RegRenameKey");
	RegDeleteTreeW(HKEY_CURRENT_USER, ROOT);
	root = create(HKEY_CURRENT_USER, ROOT);

	RUN(test_create);
	RUN(test_change);
	RUN(test_delete);
	RUN(test_end);
	RUN(test_conflicts);
	RUN(test_relative);
	RUN(test_other_operations);
	RUN(test_wow64);
	RUN(test_objects);
	RUN(test_random);
	RUN(test_random_shared);
	RUN(test_many);

	RegCloseKey(root);
	RegDeleteTreeW(HKEY_CURRENT_USER, ROOT);
	return finish("regtx");
}
