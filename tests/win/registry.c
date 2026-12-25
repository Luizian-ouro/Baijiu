// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Load a driver with registry callbacks, testreg.sys, and check from outside
 * what it does with the registry.
 *
 *	registry.exe [32|64]
 *
 * with the 32-bit or the 64-bit driver.  A 32-bit driver cannot see operations of 64-bit programs
 * with buffers beyond 4 GB, so most of them are in low memory here.
 */
#include "wintest.h"
#include <winioctl.h>
#include <winsvc.h>
#include <sddl.h>
#include "testreg.h"

/* REG_NOTIFY_CLASS, before the operation; see post() */
enum {
	DELETE_KEY = 0, SET_VALUE = 1, DELETE_VALUE = 2, SET_INFO = 3, RENAME = 4, ENUM_KEY = 5, ENUM_VALUE = 6,
	QUERY_KEY = 7, QUERY_VALUE = 8, CLOSE = 14, CREATE = 26, OPEN = 28, FLUSH = 30, LOAD = 32, UNLOAD = 34,
	QUERY_SECURITY = 36, SET_SECURITY = 38, SAVE = 43
};

/* what winternl.h doesn't have */
typedef struct { ULONG title, type, size; UCHAR data[256]; } PARTIAL_INFO;	/* class 2 */
typedef struct { LARGE_INTEGER time; ULONG title, name_len; WCHAR name[128]; } KEY_BASIC;	/* class 0 */
typedef struct { ULONG title, type, name_len; WCHAR name[128]; } VALUE_BASIC;	/* class 0 */

NTSTATUS NTAPI NtCreateKey(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *, ULONG, UNICODE_STRING *, ULONG, ULONG *);
NTSTATUS NTAPI NtOpenKey(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *);
NTSTATUS NTAPI NtDeleteKey(HANDLE);
NTSTATUS NTAPI NtRenameKey(HANDLE, UNICODE_STRING *);
NTSTATUS NTAPI NtFlushKey(HANDLE);
NTSTATUS NTAPI NtQueryKey(HANDLE, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtEnumerateKey(HANDLE, ULONG, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtSetValueKey(HANDLE, UNICODE_STRING *, ULONG, ULONG, void *, ULONG);
NTSTATUS NTAPI NtQueryValueKey(HANDLE, UNICODE_STRING *, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtEnumerateValueKey(HANDLE, ULONG, int, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtDeleteValueKey(HANDLE, UNICODE_STRING *);
NTSTATUS NTAPI NtQuerySecurityObject(HANDLE, SECURITY_INFORMATION, void *, ULONG, ULONG *);
NTSTATUS NTAPI NtSetSecurityObject(HANDLE, SECURITY_INFORMATION, void *);

#define DENIED		((NTSTATUS)0xc0000022)
#define NOT_FOUND	((NTSTATUS)0xc0000034)
#define NO_MORE		((NTSTATUS)0x8000001a)
#define CANNOT_DELETE	((NTSTATUS)0xc0000121)
#define PROTECTED	((NTSTATUS)0xc00000a2)
#define KEY_DELETED	((NTSTATUS)0xc000017c)
#define TOO_SMALL	((NTSTATUS)0xc0000023)

static char self[MAX_PATH];
static HANDLE device, root;
static int see_everything;	/* the driver can reach all memory of this program */
static struct entry entries[500];
static ULONG entry_count, position;

/* for the results of queries, where a 32-bit driver can reach it */
static struct low {
	ULONG size;
	union {
		PARTIAL_INFO partial;
		KEY_BASIC key;
		VALUE_BASIC value;
		UCHAR bytes[1024];
	};
} *low, *high;	/* and where it cannot */

/* ---- the driver ---- */

static DWORD control(DWORD code, const void *in, DWORD in_size, void *out, DWORD out_size)
{
	DWORD size = 0;

	if (!DeviceIoControl(device, code, (void *)in, in_size, out, out_size, &size, NULL))
		return ~0u;
	return size;
}

static BOOL set_callback(ULONG index, BOOL on)
{
	return control(on ? IOCTL_REGISTER : IOCTL_UNREGISTER, &index, sizeof(index), NULL, 0) != ~0u;
}

static struct counts get_counts(void)
{
	struct counts counts = { { 0 } };

	CHECK(control(IOCTL_COUNTS, NULL, 0, &counts, sizeof(counts)) == sizeof(counts));
	return counts;
}

/* the entries since the last time */
static void get_log(void)
{
	DWORD size = control(IOCTL_LOG, NULL, 0, entries, sizeof(entries));

	CHECK(size != ~0u);
	entry_count = size == ~0u ? 0 : size / sizeof(entries[0]);
	position = 0;
}

static void print_log(void)
{
	ULONG i;

	for (i = 0; i < entry_count; i++) {
		struct entry *e = &entries[i];

		printf("  %3lu: %-4s %2u key %ls name %ls status %lx context %d other %d access %lx type %lx size %lx index %lx disposition %lx\n",
		       i, e->low ? "low" : "high", e->class, e->key, e->name, e->status, e->context, e->other,
		       e->access, e->type, e->size, e->index, e->disposition);
	}
}

static int post(int class)
{
	return class < 10 ? class + 15 : class == CLOSE ? 25 : class + 1;
}

/* the next entry has to be this one */
static struct entry *expect_one(int line, int low_one, int class, const WCHAR *key, const WCHAR *name, NTSTATUS status)
{
	static struct entry none;
	struct entry *e = &entries[position];

	if (position >= entry_count) {
		CHECK(0, "line %d: no entry %lu, expected %d for %ls", line, position, class, key);
		return &none;
	}
	CHECK(e->low == low_one && e->class == class && !lstrcmpiW(e->key, key) && !lstrcmpW(e->name, name) &&
	      e->status == status && !e->other,
	      "line %d: entry %lu is low %d class %d key %ls name %ls status %lx, expected low %d class %d key %ls name %ls status %lx",
	      line, position, e->low, e->class, e->key, e->name, e->status, low_one, class, key, name, status);
	position++;
	return e;
}

/* an operation that both callbacks see, before and after; returns the first of the four entries */
static struct entry *expect(int line, int class, const WCHAR *key, const WCHAR *name, NTSTATUS status)
{
	struct entry *ret = expect_one(line, 0, class, key, name, 0);

	expect_one(line, 1, class, key, name, 0);
	expect_one(line, 1, post(class), key, name, status);
	expect_one(line, 0, post(class), key, name, status);
	return ret;
}
#define EXPECT(...) expect(__LINE__, __VA_ARGS__)
#define EXPECT_ONE(...) expect_one(__LINE__, __VA_ARGS__)
#define EXPECT_END() CHECK(position == entry_count, "%lu of %lu", position, entry_count)

/* ---- the registry ---- */

static UNICODE_STRING *str(const WCHAR *text)
{
	static __thread UNICODE_STRING strings[4];
	static __thread int next;
	UNICODE_STRING *ret = &strings[next++ & 3];

	RtlInitUnicodeString(ret, text);
	return ret;
}

static NTSTATUS create(HANDLE *key, HANDLE dir, const WCHAR *name, const WCHAR *class, void *sd, ULONG *disposition)
{
	OBJECT_ATTRIBUTES attr;

	InitializeObjectAttributes(&attr, str(name), OBJ_CASE_INSENSITIVE, dir, sd);
	return NtCreateKey(key, KEY_ALL_ACCESS, &attr, 0, class ? str(class) : NULL, REG_OPTION_VOLATILE, disposition);
}

static NTSTATUS open(HANDLE *key, HANDLE dir, const WCHAR *name, ACCESS_MASK access)
{
	OBJECT_ATTRIBUTES attr;

	InitializeObjectAttributes(&attr, str(name), OBJ_CASE_INSENSITIVE, dir, NULL);
	return NtOpenKey(key, access, &attr);
}

static NTSTATUS set_number(HANDLE key, const WCHAR *name, ULONG value)
{
	return NtSetValueKey(key, str(name), 0, REG_DWORD, &value, sizeof(value));
}

static NTSTATUS query(HANDLE key, const WCHAR *name)
{
	memset(low, 0xcc, sizeof(*low));
	return NtQueryValueKey(key, str(name), 2, &low->partial, sizeof(low->partial), &low->size);
}

/* a number, or 0xdead0000 + the last digits of the status */
static ULONG get_number(HANDLE key, const WCHAR *name, struct low *buffer)
{
	struct low local;
	NTSTATUS status;

	if (!buffer)
		buffer = &local;
	status = NtQueryValueKey(key, str(name), 2, &buffer->partial, sizeof(buffer->partial), &buffer->size);
	if (status)
		return 0xdead0000 + (status & 0xffff);
	if (buffer->partial.type != REG_DWORD || buffer->partial.size != 4)
		return 0xdeadbeef;
	return *(ULONG *)buffer->partial.data;
}

/* the name of the key behind a handle, after REG_ROOT */
static const WCHAR *key_name(HANDLE key)
{
	static WCHAR buffer[300];
	UNICODE_STRING *name = (UNICODE_STRING *)buffer;
	size_t skip = wcslen(REG_ROOT);
	NTSTATUS status;

	memset(buffer, 0, sizeof(buffer));
	status = NtQueryObject(key, 1 /* ObjectNameInformation */, buffer, sizeof(buffer) - sizeof(WCHAR), NULL);
	if (status || name->Length < skip * sizeof(WCHAR))
		return L"?";
	name->Buffer[name->Length / sizeof(WCHAR)] = 0;
	if (!name->Buffer[skip])
		return L"";
	return name->Buffer + skip + 1;
}

/* ---- tests ---- */

static void delete_service(SC_HANDLE manager)
{
	SC_HANDLE service = OpenServiceA(manager, "lswreg", SERVICE_ALL_ACCESS);
	SERVICE_STATUS status;

	if (!service)
		return;
	ControlService(service, SERVICE_CONTROL_STOP, &status);
	DeleteService(service);
	CloseServiceHandle(service);
}

static int load(int driver_bits)
{
	char path[MAX_PATH];
	SC_HANDLE manager, service;

	strcpy(path, self);
	sprintf(strrchr(path, '\\') + 1, "testreg%d.sys", driver_bits);
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	CHECK(manager != NULL);
	delete_service(manager);	/* left over from a run that crashed */
	service = CreateServiceA(manager, "lswreg", "lswreg", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	CHECK(StartServiceA(service, 0, NULL));
	device = CreateFileA("\\\\.\\LswReg", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(device != INVALID_HANDLE_VALUE);
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	return device != INVALID_HANDLE_VALUE;
}

static void test_registration(void)
{
	HANDLE key;
	ULONG disposition;

	/* the driver is there, but has no callbacks yet */
	CHECK(create(&root, NULL, REG_ROOT, NULL, NULL, &disposition) == 0);
	CHECK(create(&key, root, L"real", NULL, NULL, NULL) == 0);
	CHECK(set_number(key, L"id", 4711) == 0);
	CHECK(NtClose(key) == 0);
	get_log();
	CHECK(entry_count == 0, "%lu", entry_count);

	CHECK(!set_callback(0, FALSE));
	CHECK(set_callback(1, TRUE));
	CHECK(open(&key, root, L"real", KEY_READ) == 0);
	get_log();
	EXPECT_ONE(1, OPEN, L"real", L"", 0);
	EXPECT_ONE(1, post(OPEN), L"real", L"", 0);
	EXPECT_END();

	CHECK(set_callback(0, TRUE));
	CHECK(!set_callback(0, TRUE));
	CHECK(NtClose(key) == 0);
	get_log();
	EXPECT(CLOSE, L"real", L"", 0);
	EXPECT_END();
}

static void test_operations(void)
{
	struct entry *e;
	HANDLE key, sub;
	ULONG disposition = 0, value = 77;
	SECURITY_DESCRIPTOR sd;
	NTSTATUS status;

	CHECK(create(&key, NULL, REG_ROOT L"\\Ops", L"klass", NULL, &disposition) == 0 && disposition == REG_CREATED_NEW_KEY);
	CHECK(create(&sub, key, L"sub", NULL, NULL, &disposition) == 0 && disposition == REG_CREATED_NEW_KEY);
	CHECK(NtClose(sub) == 0);
	CHECK(create(&sub, key, L"sub", NULL, NULL, &disposition) == 0 && disposition == REG_OPENED_EXISTING_KEY);
	CHECK(NtClose(sub) == 0);
	CHECK(open(&sub, key, L"nosuch", KEY_READ) == NOT_FOUND);
	CHECK(open(&sub, key, L"sub", KEY_READ | DELETE) == 0);
	get_log();
	e = EXPECT(CREATE, L"ops", L"klass", 0);
	CHECK(e[0].access == KEY_ALL_ACCESS && e[0].type == REG_OPTION_VOLATILE && e[0].index == OBJ_CASE_INSENSITIVE);
	CHECK(e[0].disposition == 0 && e[2].disposition == REG_CREATED_NEW_KEY && e[3].disposition == REG_CREATED_NEW_KEY);
	e = EXPECT(CREATE, L"ops\\sub", L"", 0);
	CHECK(e[3].disposition == REG_CREATED_NEW_KEY);
	EXPECT(CLOSE, L"ops\\sub", L"", 0);
	e = EXPECT(CREATE, L"ops\\sub", L"", 0);
	CHECK(e[3].disposition == REG_OPENED_EXISTING_KEY);
	EXPECT(CLOSE, L"ops\\sub", L"", 0);
	EXPECT(OPEN, L"ops\\nosuch", L"", NOT_FOUND);
	e = EXPECT(OPEN, L"ops\\sub", L"", 0);
	CHECK(e->access == (KEY_READ | DELETE));
	EXPECT_END();

	/* values */
	CHECK(NtSetValueKey(key, str(L"Number"), 0, REG_DWORD, &value, 4) == 0);
	CHECK(NtSetValueKey(key, str(L""), 0, REG_SZ, (void *)L"default", 16) == 0);
	CHECK(query(key, L"number") == 0 && low->partial.size == 4 && *(ULONG *)low->partial.data == 77);
	CHECK(query(key, L"nosuch") == NOT_FOUND);
	status = NtQueryValueKey(key, str(L"number"), 2, NULL, 0, &low->size);
	CHECK(status == TOO_SMALL && low->size == 16, "%lx %lu", status, low->size);
	CHECK(NtEnumerateValueKey(key, 0, 0, &low->value, sizeof(low->value), &low->size) == 0);
	CHECK(NtEnumerateValueKey(key, 9, 0, &low->value, sizeof(low->value), &low->size) == NO_MORE);
	CHECK(NtDeleteValueKey(key, str(L"Number")) == 0);
	CHECK(NtDeleteValueKey(key, str(L"Number")) == NOT_FOUND);
	get_log();
	e = EXPECT(SET_VALUE, L"ops", L"Number", 0);
	CHECK(e->type == REG_DWORD && e->size == 4);
	e = EXPECT(SET_VALUE, L"ops", L"", 0);
	CHECK(e->type == REG_SZ && e->size == 16);
	e = EXPECT(QUERY_VALUE, L"ops", L"number", 0);
	CHECK(e->type == 2 && e->size == sizeof(low->partial));
	EXPECT(QUERY_VALUE, L"ops", L"nosuch", NOT_FOUND);
	EXPECT(QUERY_VALUE, L"ops", L"number", TOO_SMALL);
	e = EXPECT(ENUM_VALUE, L"ops", L"", 0);
	CHECK(e->type == 0 && e->size == sizeof(low->value) && e->index == 0);
	e = EXPECT(ENUM_VALUE, L"ops", L"", NO_MORE);
	CHECK(e->index == 9);
	EXPECT(DELETE_VALUE, L"ops", L"Number", 0);
	EXPECT(DELETE_VALUE, L"ops", L"Number", NOT_FOUND);
	EXPECT_END();

	/* keys */
	CHECK(NtEnumerateKey(key, 0, 0, &low->key, sizeof(low->key), &low->size) == 0);
	CHECK(low->key.name_len == 6 && !memcmp(low->key.name, L"sub", 6));
	CHECK(NtEnumerateKey(key, 1, 0, &low->key, sizeof(low->key), &low->size) == NO_MORE);
	CHECK(NtQueryKey(key, 0, &low->key, sizeof(low->key), &low->size) == 0);
	CHECK(NtFlushKey(key) == 0);
	CHECK(NtSetInformationKey(key, 0 /* KeyWriteTimeInformation */, &low->key.time, 8) == 0);
	InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
	SetSecurityDescriptorDacl(&sd, TRUE, NULL, FALSE);
	CHECK(NtSetSecurityObject(key, DACL_SECURITY_INFORMATION, &sd) == 0);
	CHECK(NtQuerySecurityObject(key, DACL_SECURITY_INFORMATION, low->bytes, sizeof(low->bytes), &low->size) == 0);
	get_log();
	e = EXPECT(ENUM_KEY, L"ops", L"", 0);
	CHECK(e->type == 0 && e->size == sizeof(low->key) && e->index == 0);
	EXPECT(ENUM_KEY, L"ops", L"", NO_MORE);
	e = EXPECT(QUERY_KEY, L"ops", L"", 0);
	CHECK(e->type == 0 && e->size == sizeof(low->key));
	EXPECT(FLUSH, L"ops", L"", 0);
	e = EXPECT(SET_INFO, L"ops", L"", 0);
	CHECK(e->type == 0 && e->size == 8);
	e = EXPECT(SET_SECURITY, L"ops", L"", 0);
	CHECK(e->type == DACL_SECURITY_INFORMATION);
	e = EXPECT(QUERY_SECURITY, L"ops", L"", 0);
	CHECK(e->type == DACL_SECURITY_INFORMATION);
	EXPECT_END();

	CHECK(NtRenameKey(sub, str(L"bus")) != 0);	/* not opened for this */
	NtClose(sub);
	CHECK(open(&sub, key, L"sub", KEY_ALL_ACCESS) == 0);
	get_log();
	status = NtRenameKey(sub, str(L"bus"));
	CHECK(status == 0, "%lx", status);
	CHECK(!lstrcmpiW(key_name(sub), L"ops\\bus"), "%ls", key_name(sub));
	CHECK(NtDeleteKey(sub) == 0);
	CHECK(query(sub, L"x") == KEY_DELETED);
	CHECK(NtClose(sub) == 0);
	get_log();
	EXPECT(RENAME, L"ops\\sub", L"bus", 0);
	EXPECT(DELETE_KEY, L"ops\\bus", L"", 0);
	position = entry_count;		/* whether deleted keys have a name isn't said anywhere */
	EXPECT_END();

	CHECK(NtDeleteKey(key) == 0);
	NtClose(key);

	/* handles of other kinds are none of their business */
	get_log();
	key = CreateEventA(NULL, FALSE, FALSE, NULL);
	CHECK(NtClose(key) == 0);
	CHECK(NtClose((HANDLE)0xdeadbee0) != 0);
	get_log();
	EXPECT_END();
}

/* through the functions that programs use */
static void test_win32(void)
{
	char buffer[100];
	DWORD size = sizeof(buffer), type, disposition;
	struct entry *e;
	HKEY key;

	CHECK(!RegCreateKeyExA(HKEY_LOCAL_MACHINE, "System\\lswreg\\first\\second", 0, NULL, REG_OPTION_VOLATILE,
			       KEY_ALL_ACCESS, NULL, &key, &disposition));
	CHECK(disposition == REG_CREATED_NEW_KEY);
	CHECK(!RegSetValueExA(key, "text", 0, REG_SZ, (BYTE *)"hello", 6));
	CHECK(!RegQueryValueExA(key, "text", NULL, &type, (BYTE *)buffer, &size) && !strcmp(buffer, "hello"));
	CHECK(!RegCloseKey(key));
	CHECK(!RegDeleteKeyA(HKEY_LOCAL_MACHINE, "System\\lswreg\\first\\second"));
	CHECK(RegDeleteKeyA(HKEY_LOCAL_MACHINE, "System\\lswreg\\first\\second") == ERROR_FILE_NOT_FOUND);
	CHECK(!RegDeleteTreeA(HKEY_LOCAL_MACHINE, "System\\lswreg\\first"));
	get_log();
	/* how many attempts it takes to create keys on the way isn't defined */
	while (position < entry_count && entries[position].class != SET_VALUE)
		position++;
	e = EXPECT(SET_VALUE, L"first\\second", L"text", 0);
	CHECK(e->type == REG_SZ && e->size == 12);
	/* it depends on where the stack is whether a 32-bit driver sees this */
	if (see_everything || entries[position].class == QUERY_VALUE)
		EXPECT(QUERY_VALUE, L"first\\second", L"text", 0);
	EXPECT(CLOSE, L"first\\second", L"", 0);
	EXPECT(OPEN, L"first\\second", L"", 0);
	EXPECT(DELETE_KEY, L"first\\second", L"", 0);
}

static void test_refusal(void)
{
	HANDLE key;

	/* what the first one refuses, the second one never sees */
	CHECK(create(&key, root, L"deny", NULL, NULL, NULL) == DENIED && !key);
	CHECK(open(&key, NULL, REG_ROOT L"\\deny", KEY_READ) == DENIED && !key);
	get_log();
	EXPECT_ONE(0, CREATE, L"deny", L"", 0);
	EXPECT_ONE(0, OPEN, L"deny", L"", 0);
	EXPECT_END();
	/* but the other way round the first one is told */
	CHECK(create(&key, root, L"lowdeny", NULL, NULL, NULL) == DENIED && !key);
	get_log();
	EXPECT_ONE(0, CREATE, L"lowdeny", L"", 0);
	EXPECT_ONE(1, CREATE, L"lowdeny", L"", 0);
	EXPECT_ONE(0, post(CREATE), L"lowdeny", L"", DENIED);
	EXPECT_END();

	/* the key is created, but the program doesn't get it */
	CHECK(create(&key, root, L"postfail", NULL, NULL, NULL) == POSTFAIL_STATUS && !key);
	CHECK(open(&key, root, L"postfail", KEY_READ) == POSTFAIL_STATUS && !key);
	get_log();
	EXPECT(CREATE, L"postfail", L"", 0);
	EXPECT(OPEN, L"postfail", L"", 0);
	EXPECT_END();

	CHECK(create(&key, root, L"keep", NULL, NULL, NULL) == 0);
	CHECK(NtDeleteKey(key) == CANNOT_DELETE);
	CHECK(NtRenameKey(key, str(L"gone")) == CANNOT_DELETE);
	NtClose(key);
	CHECK(open(&key, root, L"keep", KEY_READ) == 0);
	NtClose(key);
	get_log();
}

static void test_other_keys(void)
{
	static const WCHAR * const names[] = { L"bypass", L"missing" };
	ULONG i, disposition;
	HANDLE key;

	for (i = 0; i < 2; i++) {
		/* the program asks for one key and gets another */
		CHECK(open(&key, root, names[i], KEY_READ) == 0);
		CHECK(!lstrcmpiW(key_name(key), L"real"), "%ls", key_name(key));
		CHECK(get_number(key, L"id", high) == 4711);
		/* with the access that it wants, and no more */
		CHECK(set_number(key, L"id", 1) == DENIED);
		CHECK(NtClose(key) == 0);
		CHECK(NtClose(key) != 0);
	}
	get_log();
	EXPECT_ONE(0, OPEN, L"bypass", L"", 0);
	/* what the first callback does itself goes to the second only */
	EXPECT_ONE(1, OPEN, L"real", L"", 0);
	EXPECT_ONE(1, post(OPEN), L"real", L"", 0);
	EXPECT_ONE(1, CLOSE, L"real", L"", 0);
	EXPECT_ONE(1, post(CLOSE), L"real", L"", 0);
	if (see_everything)
		EXPECT(QUERY_VALUE, L"real", L"id", 0);

	disposition = 0;
	CHECK(create(&key, root, L"bypass", NULL, NULL, &disposition) == 0 && disposition == REG_OPENED_EXISTING_KEY);
	CHECK(!lstrcmpiW(key_name(key), L"real"), "%ls", key_name(key));
	CHECK(set_number(key, L"id", 4711) == 0);
	CHECK(NtClose(key) == 0);
	/* none of them has been created */
	CHECK(open(&key, root, L"real\\bypass", KEY_READ) == 0);	/* what comes before the last part is not checked */
	NtClose(key);
	get_log();
}

static void test_values(void)
{
	static ULONG large[0x5000];
	BYTE *big;
	HANDLE key;
	ULONG i;

	CHECK(open(&key, root, L"real", KEY_ALL_ACCESS) == 0);
	CHECK(set_number(key, L"readonly", 1) == PROTECTED);
	CHECK(query(key, L"readonly") == NOT_FOUND);
	CHECK(set_number(key, L"swallow", 1) == 0);
	CHECK(query(key, L"swallow") == NOT_FOUND);
	get_log();
	EXPECT(OPEN, L"real", L"", 0);
	EXPECT_ONE(0, SET_VALUE, L"real", L"readonly", 0);
	EXPECT(QUERY_VALUE, L"real", L"readonly", NOT_FOUND);
	EXPECT_ONE(0, SET_VALUE, L"real", L"swallow", 0);
	EXPECT(QUERY_VALUE, L"real", L"swallow", NOT_FOUND);
	EXPECT_END();

	CHECK(set_number(key, L"doubled", 21) == 0);
	CHECK(query(key, L"doubled") == 0 && *(ULONG *)low->partial.data == 42);
	get_log();
	EXPECT_ONE(0, SET_VALUE, L"real", L"doubled", 0);
	EXPECT_ONE(1, SET_VALUE, L"real", L"doubled", 0);
	EXPECT_ONE(1, post(SET_VALUE), L"real", L"doubled", 0);
	EXPECT_ONE(1, CLOSE, L"real", L"", 0);
	EXPECT_ONE(1, post(CLOSE), L"real", L"", 0);
	EXPECT(QUERY_VALUE, L"real", L"doubled", 0);
	EXPECT_END();

	CHECK(query(key, L"virtual") == 0 && low->size == 16 && low->partial.type == REG_DWORD &&
	      *(ULONG *)low->partial.data == VIRTUAL_VALUE);
	CHECK(NtQueryValueKey(key, str(L"virtual"), 2, &low->partial, 8, &low->size) == TOO_SMALL && low->size == 16);
	CHECK(set_number(key, L"changed", 0x01020304) == 0);
	CHECK(query(key, L"changed") == 0 && *(ULONG *)low->partial.data == 0xfefdfcfb);
	if (see_everything) {
		CHECK(get_number(key, L"virtual", high) == VIRTUAL_VALUE);
		CHECK(get_number(key, L"changed", high) == 0xfefdfcfb);
	} else {
		/* nothing is changed that the driver cannot reach */
		CHECK(get_number(key, L"virtual", high) == 0xdead0034);
		CHECK(get_number(key, L"changed", high) == 0x01020304);
	}
	CHECK(set_number(key, L"postfail", 5) == POSTFAIL_STATUS);
	CHECK(query(key, L"postfail") == 0 && *(ULONG *)low->partial.data == 5);
	CHECK(set_number(key, L"keep", 5) == 0);
	CHECK(NtDeleteValueKey(key, str(L"keep")) == CANNOT_DELETE);
	CHECK(query(key, L"keep") == 0);

	/* a large one */
	for (i = 0; i < ARRAYSIZE(large); i++)
		large[i] = i;
	get_log();
	CHECK(NtSetValueKey(key, str(L"large"), 0, REG_BINARY, large, sizeof(large)) == 0);
	get_log();
	CHECK(EXPECT(SET_VALUE, L"real", L"large", 0)->size == sizeof(large));
	big = malloc(sizeof(large) + 12);
	CHECK(NtQueryValueKey(key, str(L"large"), 2, big, sizeof(large) + 12, &i) == 0 && i == sizeof(large) + 12);
	CHECK(!memcmp(big + 12, large, sizeof(large)));
	free(big);
	CHECK(NtDeleteValueKey(key, str(L"large")) == 0);
	NtClose(key);
	get_log();
}

/* pointers that lead nowhere are the program's problem, not the driver's */
static void test_bad_pointers(void)
{
	UNICODE_STRING name = { 20, 20, (WCHAR *)0x1230 };
	OBJECT_ATTRIBUTES attr;
	NTSTATUS status;
	HANDLE key, other;

	CHECK(open(&key, root, L"real", KEY_ALL_ACCESS) == 0);
	InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE, root, NULL);
	status = NtOpenKey(&other, KEY_READ, &attr);
	CHECK(status == (NTSTATUS)0xc0000005, "%lx", status);
	status = NtQueryValueKey(key, str(L"id"), 2, (void *)0x1230, 100, &low->size);
	CHECK(status == (NTSTATUS)0xc0000005, "%lx", status);
	status = NtSetValueKey(key, str(L"bad"), 0, REG_BINARY, (void *)0x1230, 100);
	CHECK(status == (NTSTATUS)0xc0000005, "%lx", status);
	CHECK(open(&other, (HANDLE)0xdeadbee0, L"real", KEY_READ) == (NTSTATUS)0xc0000008);
	CHECK(query((HANDLE)0xdeadbee0, L"id") == (NTSTATUS)0xc0000008);
	CHECK(query(key, L"id") == 0);
	NtClose(key);
	get_log();
}

static void wait_for_cleanups(struct counts *counts)
{
	int i;

	for (i = 0; i < 200; i++) {
		*counts = get_counts();
		if (counts->contexts[0] == counts->cleanups[0] && counts->contexts[1] == counts->cleanups[1])
			break;
		Sleep(50);
	}
}

static void test_contexts(void)
{
	struct counts before = get_counts(), now;
	PROCESS_INFORMATION process;
	STARTUPINFOA startup = { sizeof(startup) };
	char cmd[MAX_PATH + 20];
	HANDLE keys[40], thread;
	struct entry *e;
	DWORD code;
	int i;

	CHECK(create(&keys[0], root, L"ctx", NULL, NULL, NULL) == 0);
	CHECK(open(&keys[1], root, L"ctx", KEY_READ) == 0);
	CHECK(query(keys[0], L"nosuch") == NOT_FOUND);
	now = get_counts();
	CHECK(now.contexts[0] == before.contexts[0] + 2 && now.contexts[1] == before.contexts[1] + 2);
	CHECK(now.cleanups[0] == before.cleanups[0] && now.cleanups[1] == before.cleanups[1]);
	CHECK(NtClose(keys[1]) == 0);
	now = get_counts();
	CHECK(now.cleanups[0] == before.cleanups[0] + 1 && now.cleanups[1] == before.cleanups[1] + 1);
	get_log();
	e = EXPECT(CREATE, L"ctx", L"", 0);
	CHECK(!e[0].context && !e[2].context);
	EXPECT(OPEN, L"ctx", L"", 0);
	e = EXPECT(QUERY_VALUE, L"ctx", L"nosuch", NOT_FOUND);
	CHECK(e[0].context && e[1].context && e[2].context && e[3].context);
	e = EXPECT(CLOSE, L"ctx", L"", 0);
	CHECK(e[0].context && e[1].context);
	EXPECT_END();
	CHECK(NtClose(keys[0]) == 0);

	/* many of them, and handles that are used again */
	for (i = 0; i < 40; i++)
		CHECK(open(&keys[i], root, L"ctx", KEY_READ) == 0);
	for (i = 0; i < 40; i++)
		CHECK(NtClose(keys[i]) == 0);
	CHECK(open(&keys[0], root, L"real", KEY_READ) == 0);
	get_log();
	CHECK(query(keys[0], L"id") == 0);
	get_log();
	CHECK(!EXPECT(QUERY_VALUE, L"real", L"id", 0)->context);
	NtClose(keys[0]);
	now = get_counts();
	CHECK(now.contexts[0] == before.contexts[0] + 42 && now.cleanups[0] == now.contexts[0]);
	CHECK(now.contexts[1] == before.contexts[1] + 42 && now.cleanups[1] == now.contexts[1]);

	/* another program closes its handles when it ends, however it does that */
	get_log();
	for (i = 0; i < 2; i++) {
		sprintf(cmd, "\"%s\" child %d", self, i);
		CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process));
		CHECK(WaitForSingleObject(process.hProcess, 60000) == WAIT_OBJECT_0);
		CHECK(GetExitCodeProcess(process.hProcess, &code) && code == 33 + i, "%lu", code);
		thread = process.hThread;
		CloseHandle(thread);
		CloseHandle(process.hProcess);
	}
	wait_for_cleanups(&now);
	CHECK(now.contexts[0] == before.contexts[0] + 46, "%lu", now.contexts[0] - before.contexts[0]);
	CHECK(now.cleanups[0] == now.contexts[0] && now.cleanups[1] == now.contexts[1]);
	get_log();
	CHECK(entry_count > 0 && entries[0].other);
	CHECK(now.calls == 0, "%lu", now.calls);
}

static int child(int how)
{
	HANDLE keys[2];

	if (open(&keys[0], NULL, REG_ROOT L"\\ctx", KEY_READ) || open(&keys[1], NULL, REG_ROOT L"\\ctx", KEY_READ))
		return 1;
	if (how)
		TerminateProcess(GetCurrentProcess(), 34);
	return 33;
}

static void test_hives(void)
{
	char dir[MAX_PATH], file[MAX_PATH + 20];
	TOKEN_PRIVILEGES privilege = { 1 };
	HANDLE token, handle;
	HKEY key;
	DWORD n;
	LONG err;

	OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token);
	privilege.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
	LookupPrivilegeValueA(NULL, "SeBackupPrivilege", &privilege.Privileges[0].Luid);
	AdjustTokenPrivileges(token, FALSE, &privilege, 0, NULL, NULL);
	LookupPrivilegeValueA(NULL, "SeRestorePrivilege", &privilege.Privileges[0].Luid);
	AdjustTokenPrivileges(token, FALSE, &privilege, 0, NULL, NULL);
	CloseHandle(token);

	GetTempPathA(sizeof(dir), dir);
	sprintf(file, "%slswreg.hiv", dir);
	DeleteFileA(file);
	CHECK(open((HANDLE *)&key, root, L"real", KEY_ALL_ACCESS) == 0);
	get_log();
	err = RegSaveKeyA(key, file, NULL);
	CHECK(!err, "%ld", err);
	get_log();
	EXPECT(SAVE, L"real", L"", 0);
	EXPECT_END();
	RegCloseKey(key);
	get_log();

	err = RegLoadKeyA(HKEY_LOCAL_MACHINE, "lswreghive", file);
	CHECK(!err, "%ld", err);
	CHECK(open((HANDLE *)&key, NULL, REG_HIVES REG_HIVE, KEY_READ) == 0);
	CHECK(query(key, L"id") == 0 && *(ULONG *)low->partial.data == 4711);
	RegCloseKey(key);
	err = RegUnLoadKeyA(HKEY_LOCAL_MACHINE, "lswreghive");
	CHECK(!err, "%ld", err);
	get_log();
	EXPECT(LOAD, REG_HIVE, REG_HIVE, 0);
	EXPECT(OPEN, REG_HIVE, L"", 0);
	EXPECT(QUERY_VALUE, REG_HIVE, L"id", 0);
	EXPECT(CLOSE, REG_HIVE, L"", 0);
	EXPECT(UNLOAD, REG_HIVE, L"", 0);
	EXPECT_END();
	CHECK(DeleteFileA(file));

	/* nothing is left of one that cannot be loaded */
	handle = CreateFileA(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	CHECK(WriteFile(handle, "something else", 14, &n, NULL));
	CloseHandle(handle);
	CHECK(RegLoadKeyA(HKEY_LOCAL_MACHINE, "lswreghive", file) != 0);
	CHECK(open((HANDLE *)&key, NULL, REG_HIVES REG_HIVE, KEY_READ) == NOT_FOUND);
	CHECK(DeleteFileA(file));
	get_log();
}

static volatile LONG stop;

static DWORD WINAPI worker(void *arg)
{
	ULONG number = (ULONG_PTR)arg, i, value;
	WCHAR name[20];
	HANDLE key;

	for (i = 1; !stop || i < 20; i++) {
		wsprintfW(name, L"ctxthread%lu", number + i % 3 * 10);
		if (create(&key, root, name, NULL, NULL, NULL)) {
			CHECK(0, "%ls", name);
			break;
		}
		CHECK(set_number(key, L"doubled", i) == 0);
		value = get_number(key, L"doubled", NULL);
		CHECK(value == i || value == 2 * i, "%lu: %lx", i, value);
		CHECK(NtDeleteValueKey(key, str(L"doubled")) == 0);
		CHECK(NtClose(key) == 0);
	}
	return i;
}

static DWORD WINAPI slow_worker(void *arg)
{
	HANDLE key;
	DWORD ret = 0;

	CHECK(create(&key, root, L"slow", NULL, NULL, NULL) == 0);
	SetEvent(arg);
	while (!stop) {
		CHECK(query(key, L"nosuch") == NOT_FOUND);
		ret++;
	}
	CHECK(NtDeleteKey(key) == 0);
	NtClose(key);
	return ret;
}

static void test_threads(void)
{
	HANDLE threads[5], event = CreateEventA(NULL, FALSE, FALSE, NULL);
	struct counts counts;
	DWORD i, code, total = 0;

	stop = 0;
	for (i = 0; i < 4; i++)
		threads[i] = CreateThread(NULL, 0, worker, (void *)(ULONG_PTR)i, 0, NULL);
	threads[4] = CreateThread(NULL, 0, slow_worker, event, 0, NULL);
	CHECK(WaitForSingleObject(event, 30000) == WAIT_OBJECT_0);
	Sleep(300);
	stop = 1;
	CHECK(WaitForMultipleObjects(5, threads, TRUE, 60000) == WAIT_OBJECT_0);
	for (i = 0; i < 5; i++) {
		CHECK(GetExitCodeThread(threads[i], &code) && code > 0);
		total += code;
		CloseHandle(threads[i]);
	}
	counts = get_counts();
	CHECK(counts.calls == 0, "%lu", counts.calls);
	CHECK(counts.contexts[0] == counts.cleanups[0] && counts.contexts[1] == counts.cleanups[1]);

	/* callbacks come and go while they are needed */
	stop = 0;
	for (i = 0; i < 4; i++)
		threads[i] = CreateThread(NULL, 0, worker, (void *)(ULONG_PTR)i, 0, NULL);
	threads[4] = CreateThread(NULL, 0, slow_worker, event, 0, NULL);
	CHECK(WaitForSingleObject(event, 30000) == WAIT_OBJECT_0);
	for (i = 0; i < 20; i++) {
		CHECK(set_callback(i & 1, FALSE));
		Sleep(i);
		CHECK(set_callback(i & 1, TRUE));
	}
	stop = 1;
	CHECK(WaitForMultipleObjects(5, threads, TRUE, 60000) == WAIT_OBJECT_0);
	for (i = 0; i < 5; i++)
		CloseHandle(threads[i]);
	CloseHandle(event);
	get_log();
}

static void test_kernel(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa) };
	HANDLE key, other;
	ULONG code;

	/* everybody can read this key and delete it, but nothing else */
	CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorA("D:P(A;;KRSD;;;WD)", SDDL_REVISION_1,
								    &sa.lpSecurityDescriptor, NULL));
	CHECK(create(&key, root, L"guarded", NULL, sa.lpSecurityDescriptor, NULL) == 0);
	LocalFree(sa.lpSecurityDescriptor);
	CHECK(open(&other, root, L"guarded", KEY_SET_VALUE) == DENIED);
	CHECK(open(&other, root, L"guarded", KEY_READ) == 0);
	NtClose(other);

	code = control(IOCTL_KERNEL, NULL, 0, NULL, 0);
	CHECK(code == 0, "%lx", code);
	CHECK(NtDeleteKey(key) == 0);
	NtClose(key);
	get_log();
}

static void test_report(void)
{
	static struct report report;

	CHECK(control(IOCTL_REPORT, NULL, 0, &report, sizeof(report)) == sizeof(report));
	checks += report.checks;
	failures += report.failures;
	if (report.failures)
		printf("testreg.c:\n%s", report.text);
	CHECK(report.checks > 100);
}

static void test_end(void)
{
	HANDLE key;
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);

	CHECK(set_callback(0, FALSE));
	CHECK(set_callback(1, FALSE));
	get_log();
	/* nobody changes anything any more */
	CHECK(open(&key, root, L"bypass", KEY_READ) == NOT_FOUND);
	CHECK(open(&key, root, L"missing", KEY_READ) == NOT_FOUND);
	CHECK(open(&key, root, L"postfail", KEY_ALL_ACCESS) == 0);
	NtClose(key);
	CHECK(create(&key, root, L"deny", NULL, NULL, NULL) == 0);
	CHECK(set_number(key, L"readonly", 1) == 0);
	NtClose(key);
	get_log();
	EXPECT_END();

	/* the driver takes its callbacks with it */
	CHECK(set_callback(0, TRUE));
	CHECK(open(&key, root, L"deny", KEY_READ) == DENIED);
	CloseHandle(device);
	delete_service(manager);
	CloseServiceHandle(manager);
	CHECK(open(&key, root, L"deny", KEY_READ) == 0);
	NtClose(key);
	CHECK(!RegDeleteTreeW((HKEY)root, NULL));
	CHECK(NtDeleteKey(root) == 0);
	NtClose(root);
	CHECK(open(&key, NULL, REG_ROOT, KEY_READ) == NOT_FOUND);
}

int main(int argc, char **argv)
{
	int bits = sizeof(void *) * 8, driver_bits = argc > 1 ? atoi(argv[1]) : bits;
	char *address;

	if (argc > 2 && !strcmp(argv[1], "child"))
		return child(atoi(argv[2]));

	see_everything = driver_bits >= bits;
	for (address = (char *)0x20000000; !low && address < (char *)0x70000000; address += 0x1000000)
		low = VirtualAlloc(address, sizeof(*low), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	CHECK(low != NULL);
	if (!see_everything) {
		high = VirtualAlloc(NULL, sizeof(*high), MEM_RESERVE | MEM_COMMIT | MEM_TOP_DOWN, PAGE_READWRITE);
		CHECK((ULONG64)(ULONG_PTR)high >> 32);
	}

	GetModuleFileNameA(NULL, self, sizeof(self));
	/* left over from a run that crashed */
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, "System\\lswreg");
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, "lswreghive");
	if (low && load(driver_bits)) {
		RUN(test_registration);
		RUN(test_operations);
		if (getenv("VERBOSE"))
			print_log();
		RUN(test_win32);
		RUN(test_refusal);
		RUN(test_other_keys);
		RUN(test_values);
		RUN(test_bad_pointers);
		RUN(test_contexts);
		RUN(test_hives);
		RUN(test_threads);
		RUN(test_kernel);
		RUN(test_report);
		RUN(test_end);
	}
	return finish("registry");
}
