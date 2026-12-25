// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver that watches the registry and changes what happens there, as
 * security software does, for registry.c to look at from outside.  It uses
 * documented interfaces only.
 */
#include <ntifs.h>
#include "testreg.h"

#define TAG 'rwsl'
#define MAX_ENTRIES 500

typedef NTSTATUS (NTAPI *get_id_ex_fn)(LARGE_INTEGER *, void *, ULONG_PTR *, const UNICODE_STRING **, ULONG);
typedef void (NTAPI *release_id_ex_fn)(const UNICODE_STRING *);
typedef void *(NTAPI *get_type_fn)(void *);
typedef NTSTATUS (NTAPI *rename_key_fn)(HANDLE, UNICODE_STRING *);

/* mingw declares them as imported pointers to pointers, which is one level too many */
#define key_type   ((POBJECT_TYPE)CmKeyObjectType)
#define event_type ((POBJECT_TYPE)ExEventObjectType)

struct callback {
	int low;
	int registered;
	LONG busy;
	LARGE_INTEGER cookie;
};

struct context {
	ULONG magic;
	struct callback *callback;
	void *key;
};
#define CONTEXT_MAGIC 0x6c737763

/* an operation between the two calls for it */
struct call {
	ULONG magic;
	int class;
	struct callback *callback;
	void *key;
	struct entry entry;
	UNICODE_STRING name;
	WCHAR buffer[300];
};
#define CALL_MAGIC 0x6c737764

static DEVICE_OBJECT *device;
static UNICODE_STRING device_name, link_name;
static struct callback callbacks[2] = { { .low = 0 }, { .low = 1 } };
static get_id_ex_fn get_id_ex;
static release_id_ex_fn release_id_ex;
static get_type_fn get_type;
static rename_key_fn rename_key;
static HANDLE client_pid;
static struct report *report;
static struct counts counts;
static KSPIN_LOCK lock;
static struct entry *entries;
static ULONG entry_count;

static void *routine(const WCHAR *name)
{
	UNICODE_STRING str;

	RtlInitUnicodeString(&str, name);
	return MmGetSystemRoutineAddress(&str);
}

static void check(int ok, int line, const char *what)
{
	char *p = report->text, *end = p + sizeof(report->text) - 1;

	InterlockedIncrement((LONG *)&report->checks);
	if (ok)
		return;
	InterlockedIncrement((LONG *)&report->failures);
	while (*p)
		p++;
	if (p + strlen(what) + 13 > end)
		return;
	*p++ = '0' + line / 1000 % 10;
	*p++ = '0' + line / 100 % 10;
	*p++ = '0' + line / 10 % 10;
	*p++ = '0' + line % 10;
	*p++ = ':';
	*p++ = ' ';
	while (*what)
		*p++ = *what++;
	*p++ = '\n';
	*p = 0;
}
#define CHECK(cond) check(!!(cond), __LINE__, #cond)

static int is_name(const UNICODE_STRING *name, const WCHAR *str)
{
	UNICODE_STRING other;

	RtlInitUnicodeString(&other, str);
	return name && RtlEqualUnicodeString(name, &other, TRUE);
}

static int has_prefix(const UNICODE_STRING *name, const WCHAR *str)
{
	UNICODE_STRING prefix;

	RtlInitUnicodeString(&prefix, str);
	return RtlPrefixUnicodeString(&prefix, name, TRUE);
}

/* what is behind the last backslash */
static UNICODE_STRING last_part(const UNICODE_STRING *path)
{
	UNICODE_STRING ret = *path;
	USHORT i = path->Length / sizeof(WCHAR);

	while (i && path->Buffer[i - 1] != '\\')
		i--;
	ret.Buffer += i;
	ret.Length -= i * sizeof(WCHAR);
	ret.MaximumLength = ret.Length;
	return ret;
}

static void copy_name(WCHAR *dst, const UNICODE_STRING *src, USHORT skip)
{
	USHORT i, len = src ? src->Length / sizeof(WCHAR) : 0;

	for (i = 0; i + skip < len && i < 39; i++)
		dst[i] = src->Buffer[i + skip];
	dst[i] = 0;
}

static void append(UNICODE_STRING *str, const UNICODE_STRING *other)
{
	CHECK(RtlAppendUnicodeStringToString(str, other) == STATUS_SUCCESS);
}

static void append_key_name(struct callback *callback, void *key, UNICODE_STRING *str)
{
	const UNICODE_STRING *name;
	ULONG_PTR id = 0;

	/* deleted keys don't have to have one */
	if (!NT_SUCCESS(get_id_ex(&callback->cookie, key, &id, &name, 0)))
		return;
	CHECK(id != 0);
	append(str, name);
	release_id_ex(name);
}

/* leave only what is behind REG_ROOT; FALSE if the key is somewhere else */
static int strip_root(UNICODE_STRING *name)
{
	USHORT skip = sizeof(REG_ROOT) - sizeof(WCHAR);

	if (has_prefix(name, REG_HIVES REG_HIVE))
		skip = sizeof(REG_HIVES) - 2 * sizeof(WCHAR);
	else if (!has_prefix(name, REG_ROOT))
		return 0;
	if (name->Length > skip)
		skip += sizeof(WCHAR);
	name->Length -= skip;
	name->MaximumLength -= skip;
	name->Buffer += skip / sizeof(WCHAR);
	return 1;
}

static void add_entry(const struct entry *entry)
{
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	counts.operations++;
	if (entry_count < MAX_ENTRIES)
		entries[entry_count++] = *entry;
	KeReleaseSpinLock(&lock, irql);
}

static NTSTATUS open_by_name(HANDLE root, const WCHAR *str, HANDLE *key)
{
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name;

	RtlInitUnicodeString(&name, str);
	InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, root, NULL);
	return ZwOpenKey(key, KEY_ALL_ACCESS, &attr);
}

/* give the program the key "real" */
static NTSTATUS replace_key(REG_CREATE_KEY_INFORMATION_V1 *create, void **object)
{
	HANDLE key;
	NTSTATUS status;

	status = open_by_name(NULL, REG_ROOT L"\\real", &key);
	CHECK(NT_SUCCESS(status));
	if (!NT_SUCCESS(status))
		return status;
	status = ObReferenceObjectByHandle(key, 0, create->ObjectType, KernelMode, object, NULL);
	CHECK(NT_SUCCESS(status));
	ZwClose(key);
	*create->ResultObject = *object;
	create->GrantedAccess = create->DesiredAccess;
	if (create->Disposition)
		*create->Disposition = REG_OPENED_EXISTING_KEY;
	return status;
}

static void attach_context(struct callback *callback, void *key)
{
	struct context *context = ExAllocatePoolWithTag(NonPagedPool, sizeof(*context), TAG);
	void *old = &old;

	context->magic = CONTEXT_MAGIC;
	context->callback = callback;
	context->key = key;
	CHECK(CmSetCallbackObjectContext(key, &callback->cookie, context, &old) == STATUS_SUCCESS);
	CHECK(old == NULL);
	InterlockedIncrement((LONG *)&counts.contexts[callback->low]);
}

static void check_context(struct callback *callback, struct context *context, void *key)
{
	CHECK(context->magic == CONTEXT_MAGIC);
	CHECK(context->callback == callback);
	CHECK(context->key == key);
}

static NTSTATUS double_value(REG_SET_VALUE_KEY_INFORMATION *info)
{
	HANDLE key;
	NTSTATUS status;
	ULONG value;

	CHECK(info->DataSize == sizeof(value));
	value = *(ULONG *)info->Data * 2;
	status = ObOpenObjectByPointer(info->Object, OBJ_KERNEL_HANDLE, NULL, KEY_SET_VALUE, key_type, KernelMode, &key);
	CHECK(NT_SUCCESS(status));
	if (!NT_SUCCESS(status))
		return status;
	status = ZwSetValueKey(key, info->ValueName, 0, info->Type, &value, sizeof(value));
	CHECK(NT_SUCCESS(status));
	ZwClose(key);
	return NT_SUCCESS(status) ? STATUS_CALLBACK_BYPASS : status;
}

static NTSTATUS virtual_value(REG_QUERY_VALUE_KEY_INFORMATION *info)
{
	KEY_VALUE_PARTIAL_INFORMATION *value = info->KeyValueInformation;
	ULONG size = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data[sizeof(ULONG)]);

	if (info->KeyValueInformationClass != KeyValuePartialInformation)
		return STATUS_NOT_SUPPORTED;
	*info->ResultLength = size;
	if (info->Length < size)
		return STATUS_BUFFER_TOO_SMALL;
	value->TitleIndex = 0;
	value->Type = REG_DWORD;
	value->DataLength = sizeof(ULONG);
	*(ULONG *)value->Data = VIRTUAL_VALUE;
	return STATUS_CALLBACK_BYPASS;
}

/* before an operation */
static NTSTATUS change_before(struct callback *callback, int class, void *arg, const UNICODE_STRING *key)
{
	REG_CREATE_KEY_INFORMATION_V1 *create = arg;
	REG_SET_VALUE_KEY_INFORMATION *set = arg;
	REG_DELETE_VALUE_KEY_INFORMATION *delete = arg;
	REG_QUERY_VALUE_KEY_INFORMATION *query = arg;
	LARGE_INTEGER delay = { .QuadPart = -500000 };
	void *object;

	if (callback->low)
		return is_name(key, L"lowdeny") ? STATUS_ACCESS_DENIED : STATUS_SUCCESS;

	switch (class) {
	case RegNtPreCreateKeyEx:
	case RegNtPreOpenKeyEx:
		if (is_name(key, L"deny"))
			return STATUS_ACCESS_DENIED;
		if (is_name(key, L"bypass"))
			return NT_SUCCESS(replace_key(create, &object)) ? STATUS_CALLBACK_BYPASS : STATUS_SUCCESS;
		break;
	case RegNtPreDeleteKey:
	case RegNtPreRenameKey:
		if (is_name(key, L"keep"))
			return STATUS_CANNOT_DELETE;
		break;
	case RegNtPreSetValueKey:
		if (is_name(set->ValueName, L"readonly"))
			return STATUS_MEDIA_WRITE_PROTECTED;
		if (is_name(set->ValueName, L"swallow"))
			return STATUS_CALLBACK_BYPASS;
		if (is_name(set->ValueName, L"doubled"))
			return double_value(set);
		break;
	case RegNtPreDeleteValueKey:
		if (is_name(delete->ValueName, L"keep"))
			return STATUS_CANNOT_DELETE;
		break;
	case RegNtPreQueryValueKey:
		if (is_name(query->ValueName, L"virtual"))
			return virtual_value(query);
		if (is_name(key, L"slow"))
			KeDelayExecutionThread(KernelMode, FALSE, &delay);
		break;
	}
	return STATUS_SUCCESS;
}

static NTSTATUS change_after(int class, REG_POST_OPERATION_INFORMATION *post, const UNICODE_STRING *key)
{
	REG_CREATE_KEY_INFORMATION_V1 *create = post->PreInformation;
	REG_SET_VALUE_KEY_INFORMATION *set = post->PreInformation;
	REG_QUERY_VALUE_KEY_INFORMATION *query = post->PreInformation;
	ULONG i;

	switch (class) {
	case RegNtPostCreateKeyEx:
	case RegNtPostOpenKeyEx:
		if (is_name(key, L"missing") && post->Status == STATUS_OBJECT_NAME_NOT_FOUND) {
			CHECK(post->Object == NULL);
			if (!NT_SUCCESS(replace_key(create, &post->Object)))
				break;
			post->ReturnStatus = STATUS_SUCCESS;
			return STATUS_CALLBACK_BYPASS;
		}
		if (is_name(key, L"postfail") && NT_SUCCESS(post->Status)) {
			CHECK(*create->ResultObject == post->Object);
			ObDereferenceObject(post->Object);
			post->Object = NULL;
			*create->ResultObject = NULL;
			post->ReturnStatus = POSTFAIL_STATUS;
			return STATUS_CALLBACK_BYPASS;
		}
		break;
	case RegNtPostSetValueKey:
		if (is_name(set->ValueName, L"postfail")) {
			post->ReturnStatus = POSTFAIL_STATUS;
			return STATUS_CALLBACK_BYPASS;
		}
		break;
	case RegNtPostQueryValueKey:
		if (is_name(query->ValueName, L"changed") && NT_SUCCESS(post->Status) &&
		    query->KeyValueInformationClass == KeyValuePartialInformation) {
			KEY_VALUE_PARTIAL_INFORMATION *value = query->KeyValueInformation;

			for (i = 0; i < value->DataLength; i++)
				value->Data[i] ^= 0xff;
		}
		break;
	}
	return STATUS_SUCCESS;
}

/* where the context of an operation goes */
static void **call_context(int class, void *arg)
{
	switch (class) {
	case RegNtPreDeleteKey:		return &((REG_DELETE_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreSetValueKey:	return &((REG_SET_VALUE_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreDeleteValueKey:	return &((REG_DELETE_VALUE_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreSetInformationKey:	return &((REG_SET_INFORMATION_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreRenameKey:		return &((REG_RENAME_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreEnumerateKey:	return &((REG_ENUMERATE_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreEnumerateValueKey:	return &((REG_ENUMERATE_VALUE_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreQueryKey:		return &((REG_QUERY_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreQueryValueKey:	return &((REG_QUERY_VALUE_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreKeyHandleClose:	return &((REG_KEY_HANDLE_CLOSE_INFORMATION *)arg)->CallContext;
	case RegNtPreCreateKeyEx:
	case RegNtPreOpenKeyEx:		return &((REG_CREATE_KEY_INFORMATION_V1 *)arg)->CallContext;
	case RegNtPreFlushKey:		return &((REG_FLUSH_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreLoadKey:		return &((REG_LOAD_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreUnLoadKey:		return &((REG_UNLOAD_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreSaveKey:		return &((REG_SAVE_KEY_INFORMATION *)arg)->CallContext;
	case RegNtPreQueryKeySecurity:	return &((REG_QUERY_KEY_SECURITY_INFORMATION *)arg)->CallContext;
	case RegNtPreSetKeySecurity:	return &((REG_SET_KEY_SECURITY_INFORMATION *)arg)->CallContext;
	}
	return NULL;
}

static void fill_entry(struct entry *entry, int class, void *arg)
{
	REG_SET_VALUE_KEY_INFORMATION *set = arg;
	REG_ENUMERATE_KEY_INFORMATION *enum_key = arg;
	REG_ENUMERATE_VALUE_KEY_INFORMATION *enum_value = arg;
	REG_QUERY_KEY_INFORMATION *query = arg;
	REG_QUERY_VALUE_KEY_INFORMATION *query_value = arg;
	REG_CREATE_KEY_INFORMATION_V1 *create = arg;

	switch (class) {
	case RegNtPreSetValueKey:
		copy_name(entry->name, set->ValueName, 0);
		entry->type = set->Type;
		entry->size = set->DataSize;
		break;
	case RegNtPreDeleteValueKey:
		copy_name(entry->name, ((REG_DELETE_VALUE_KEY_INFORMATION *)arg)->ValueName, 0);
		break;
	case RegNtPreRenameKey:
		copy_name(entry->name, ((REG_RENAME_KEY_INFORMATION *)arg)->NewName, 0);
		break;
	case RegNtPreSetInformationKey:
		entry->type = ((REG_SET_INFORMATION_KEY_INFORMATION *)arg)->KeySetInformationClass;
		entry->size = ((REG_SET_INFORMATION_KEY_INFORMATION *)arg)->KeySetInformationLength;
		break;
	case RegNtPreEnumerateKey:
		entry->type = enum_key->KeyInformationClass;
		entry->index = enum_key->Index;
		entry->size = enum_key->Length;
		break;
	case RegNtPreEnumerateValueKey:
		entry->type = enum_value->KeyValueInformationClass;
		entry->index = enum_value->Index;
		entry->size = enum_value->Length;
		break;
	case RegNtPreQueryKey:
		entry->type = query->KeyInformationClass;
		entry->size = query->Length;
		break;
	case RegNtPreQueryValueKey:
		copy_name(entry->name, query_value->ValueName, 0);
		entry->type = query_value->KeyValueInformationClass;
		entry->size = query_value->Length;
		break;
	case RegNtPreCreateKeyEx:
	case RegNtPreOpenKeyEx:
		entry->access = create->DesiredAccess;
		entry->type = create->Options;
		entry->index = create->Attributes;
		copy_name(entry->name, create->Class, 0);
		break;
	case RegNtPreLoadKey:
		copy_name(entry->name, ((REG_LOAD_KEY_INFORMATION *)arg)->KeyName, 0);
		CHECK(((REG_LOAD_KEY_INFORMATION *)arg)->SourceFile->Length);
		break;
	case RegNtPreQueryKeySecurity:
		entry->type = *((REG_QUERY_KEY_SECURITY_INFORMATION *)arg)->SecurityInformation;
		break;
	case RegNtPreSetKeySecurity:
		entry->type = *((REG_SET_KEY_SECURITY_INFORMATION *)arg)->SecurityInformation;
		CHECK(RtlValidSecurityDescriptor(((REG_SET_KEY_SECURITY_INFORMATION *)arg)->SecurityDescriptor));
		break;
	}
}

/* the name of a key that is about to be created or opened */
static void append_new_name(struct callback *callback, REG_CREATE_KEY_INFORMATION_V1 *create, UNICODE_STRING *str)
{
	const UNICODE_STRING *name = create->CompleteName;

	CHECK(create->Version == 1);
	CHECK(create->ObjectType == key_type);
	CHECK(create->RootObject != NULL);
	if (name->Length && name->Buffer[0] == '\\') {
		/* the rest of an absolute name begins after that of the root object */
		CHECK(name->Length == create->RemainingName->Length + 10 * sizeof(WCHAR) ||
		      name->Length <= 10 * sizeof(WCHAR));
	} else {
		CHECK(name->Length == create->RemainingName->Length);
		append_key_name(callback, create->RootObject, str);
		if (str->Length && name->Length)
			RtlAppendUnicodeToString(str, L"\\");
	}
	append(str, name);
}

/* the class of an operation before it is done */
static int pre_class(int class)
{
	if (class >= RegNtPostDeleteKey && class <= RegNtPostQueryMultipleValueKey)
		return class - RegNtPostDeleteKey;
	switch (class) {
	case RegNtPostKeyHandleClose:	return RegNtPreKeyHandleClose;
	case RegNtPostCreateKeyEx:
	case RegNtPostOpenKeyEx:
	case RegNtPostFlushKey:
	case RegNtPostLoadKey:
	case RegNtPostUnLoadKey:
	case RegNtPostQueryKeySecurity:
	case RegNtPostSetKeySecurity:
	case RegNtPostSaveKey:		return class - 1;
	}
	return class;
}

static int is_create(int class)
{
	return class == RegNtPreCreateKeyEx || class == RegNtPreOpenKeyEx;
}

static NTSTATUS before(struct callback *callback, int class, void *info)
{
	void **contexts = call_context(class, info);
	struct call *call;
	UNICODE_STRING last;
	NTSTATUS status;

	if (!contexts || !(call = ExAllocatePoolWithTag(NonPagedPool, sizeof(*call), TAG)))
		return STATUS_SUCCESS;
	RtlZeroMemory(call, sizeof(*call));
	call->magic = CALL_MAGIC;
	call->class = class;
	call->callback = callback;
	call->name.Buffer = call->buffer;
	call->name.MaximumLength = sizeof(call->buffer);
	if (is_create(class)) {
		call->key = ((REG_CREATE_KEY_INFORMATION_V1 *)info)->RootObject;
		append_new_name(callback, info, &call->name);
	} else {
		call->key = *(void **)info;
		append_key_name(callback, call->key, &call->name);
		if (class == RegNtPreLoadKey) {	/* that's where it is going to be */
			RtlAppendUnicodeToString(&call->name, L"\\");
			append(&call->name, ((REG_LOAD_KEY_INFORMATION *)info)->KeyName);
		}
	}
	if (!strip_root(&call->name)) {
		ExFreePoolWithTag(call, TAG);
		return STATUS_SUCCESS;
	}
	call->entry.class = class;
	call->entry.low = callback->low;
	call->entry.other = PsGetCurrentProcessId() != client_pid;
	copy_name(call->entry.key, &call->name, 0);
	fill_entry(&call->entry, class, info);
	if (contexts[1]) {
		check_context(callback, contexts[1], call->key);
		call->entry.context = 1;
	}
	add_entry(&call->entry);

	last = last_part(&call->name);
	status = change_before(callback, class, info, &last);
	if (!NT_SUCCESS(status)) {
		ExFreePoolWithTag(call, TAG);
		return status;
	}
	CHECK(contexts[0] == NULL);
	contexts[0] = call;
	InterlockedIncrement((LONG *)&counts.calls);
	return STATUS_SUCCESS;
}

static NTSTATUS after(struct callback *callback, int class, REG_POST_OPERATION_INFORMATION *post)
{
	struct call *call = post->CallContext;
	int pre = pre_class(class);
	REG_CREATE_KEY_INFORMATION_V1 *create = is_create(pre) ? post->PreInformation : NULL;
	UNICODE_STRING last;
	NTSTATUS status;

	if (!call)	/* somewhere else in the registry */
		return STATUS_SUCCESS;
	CHECK(call->magic == CALL_MAGIC && call->class == pre && call->callback == callback);
	CHECK(call == *call_context(pre, post->PreInformation));
	CHECK(call->key == (create ? create->RootObject : *(void **)post->PreInformation));
	if (!create)
		CHECK(post->Object == call->key);

	call->entry.class = class;
	call->entry.status = post->Status;
	call->entry.context = 0;
	if (create && create->Disposition)
		call->entry.disposition = *create->Disposition;
	if (post->ObjectContext) {
		check_context(callback, post->ObjectContext, post->Object);
		call->entry.context = 1;
	}
	add_entry(&call->entry);

	last = last_part(&call->name);
	status = callback->low ? STATUS_SUCCESS : change_after(class, post, &last);
	if (create && !status && NT_SUCCESS(post->Status) && has_prefix(&last, L"ctx") && !post->ObjectContext)
		attach_context(callback, post->Object);
	call->magic = 0;
	ExFreePoolWithTag(call, TAG);
	InterlockedDecrement((LONG *)&counts.calls);
	return status;
}

static NTSTATUS NTAPI registry_callback(void *context, void *arg1, void *arg2)
{
	struct callback *callback = context;
	int class = (ULONG_PTR)arg1;
	REG_CALLBACK_CONTEXT_CLEANUP_INFORMATION *cleanup = arg2;
	NTSTATUS status;

	InterlockedIncrement(&callback->busy);
	CHECK(KeGetCurrentIrql() == PASSIVE_LEVEL);
	if (class == RegNtCallbackObjectContextCleanup) {
		check_context(callback, cleanup->ObjectContext, cleanup->Object);
		((struct context *)cleanup->ObjectContext)->magic = 0;
		ExFreePoolWithTag(cleanup->ObjectContext, TAG);
		InterlockedIncrement((LONG *)&counts.cleanups[callback->low]);
		status = STATUS_NOT_SUPPORTED;	/* nobody cares */
	} else if (class == pre_class(class)) {
		status = before(callback, class, arg2);
	} else {
		status = after(callback, class, arg2);
	}
	InterlockedDecrement(&callback->busy);
	return status;
}

/* ---- the driver uses the registry itself ---- */

static void test_kernel_objects(HANDLE key, HANDLE other)
{
	OBJECT_NAME_INFORMATION *info;
	UNICODE_STRING expected;
	const UNICODE_STRING *name = NULL;
	ULONG_PTR id = 0, id2 = 0;
	void *object, *object2, *again;
	HANDLE same, opened;
	ULONG size = 0;
	NTSTATUS status;

	CHECK(ObReferenceObjectByHandle(key, KEY_READ, key_type, KernelMode, &object, NULL) == STATUS_SUCCESS);
	CHECK(ObReferenceObjectByHandle(key, KEY_READ, NULL, KernelMode, &again, NULL) == STATUS_SUCCESS);
	CHECK(object == again);
	ObDereferenceObject(again);
	CHECK(ObReferenceObjectByHandle(key, KEY_READ, event_type, KernelMode, &again, NULL) ==
	      STATUS_OBJECT_TYPE_MISMATCH);
	CHECK(get_type(object) == key_type);

	/* every handle has an object, but the number is that of the key */
	CHECK(open_by_name(key, L"", &same) == STATUS_SUCCESS);
	CHECK(ObReferenceObjectByHandle(same, 0, key_type, KernelMode, &object2, NULL) == STATUS_SUCCESS);
	CHECK(object2 != object);
	CHECK(CmCallbackGetKeyObjectID(&callbacks[0].cookie, object, &id, &name) == STATUS_SUCCESS);
	RtlInitUnicodeString(&expected, REG_ROOT L"\\real");
	CHECK(name && RtlEqualUnicodeString(name, &expected, TRUE));
	CHECK(CmCallbackGetKeyObjectID(&callbacks[0].cookie, object2, &id2, NULL) == STATUS_SUCCESS);
	CHECK(id && id == id2);
	ObDereferenceObject(object2);
	CHECK(ObReferenceObjectByHandle(other, 0, key_type, KernelMode, &object2, NULL) == STATUS_SUCCESS);
	CHECK(CmCallbackGetKeyObjectID(&callbacks[0].cookie, object2, &id2, NULL) == STATUS_SUCCESS);
	CHECK(id != id2);
	ObDereferenceObject(object2);

	status = ObQueryNameString(object, NULL, 0, &size);
	CHECK(status == STATUS_INFO_LENGTH_MISMATCH);
	CHECK(size == sizeof(*info) + expected.Length + sizeof(WCHAR));
	if ((info = ExAllocatePoolWithTag(PagedPool, size, TAG))) {
		CHECK(ObQueryNameString(object, info, size, &size) == STATUS_SUCCESS);
		CHECK(RtlEqualUnicodeString(&info->Name, &expected, TRUE));
		ExFreePoolWithTag(info, TAG);
	}

	/* the object stays when the handle is closed */
	CHECK(ZwClose(key) == STATUS_SUCCESS);
	CHECK(ObOpenObjectByPointer(object, OBJ_KERNEL_HANDLE, NULL, KEY_READ, key_type, KernelMode, &opened) ==
	      STATUS_SUCCESS);
	size = 0;
	CHECK(ZwQueryKey(opened, KeyNameInformation, NULL, 0, &size) == STATUS_BUFFER_TOO_SMALL && size);
	ZwClose(opened);
	CHECK(ZwClose(same) == STATUS_SUCCESS);
	ObDereferenceObject(object);
}

static void test_kernel_values(HANDLE key)
{
	UCHAR buffer[64];
	KEY_VALUE_PARTIAL_INFORMATION *value = (void *)buffer;
	UNICODE_STRING name;
	ULONG data = 21, size;

	RtlInitUnicodeString(&name, L"readonly");
	CHECK(ZwSetValueKey(key, &name, 0, REG_DWORD, &data, sizeof(data)) == STATUS_MEDIA_WRITE_PROTECTED);
	RtlInitUnicodeString(&name, L"doubled");
	CHECK(ZwSetValueKey(key, &name, 0, REG_DWORD, &data, sizeof(data)) == STATUS_SUCCESS);
	CHECK(ZwQueryValueKey(key, &name, KeyValuePartialInformation, value, sizeof(buffer), &size) == STATUS_SUCCESS);
	CHECK(value->Type == REG_DWORD && *(ULONG *)value->Data == 42);
	CHECK(ZwDeleteValueKey(key, &name) == STATUS_SUCCESS);
	CHECK(ZwDeleteValueKey(key, &name) == STATUS_OBJECT_NAME_NOT_FOUND);
	RtlInitUnicodeString(&name, L"virtual");
	CHECK(ZwQueryValueKey(key, &name, KeyValuePartialInformation, value, sizeof(buffer), &size) == STATUS_SUCCESS);
	CHECK(*(ULONG *)value->Data == VIRTUAL_VALUE);
	RtlInitUnicodeString(&name, L"postfail");
	CHECK(ZwSetValueKey(key, &name, 0, REG_DWORD, &data, sizeof(data)) == POSTFAIL_STATUS);
	CHECK(ZwDeleteValueKey(key, &name) == STATUS_SUCCESS);
	RtlInitUnicodeString(&name, L"keep");
	CHECK(ZwDeleteValueKey(key, &name) == STATUS_CANNOT_DELETE);
	CHECK(ZwFlushKey(key) == STATUS_SUCCESS);
	CHECK(ZwEnumerateKey(key, 1000, KeyBasicInformation, buffer, sizeof(buffer), &size) == STATUS_NO_MORE_ENTRIES);
	CHECK(ZwEnumerateValueKey(key, 1000, KeyValueBasicInformation, buffer, sizeof(buffer), &size) == STATUS_NO_MORE_ENTRIES);
}

static void test_kernel(void)
{
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name;
	LARGE_INTEGER cookie = { .QuadPart = 1 };
	HANDLE key, other;
	ULONG major = 0, minor = 0, disposition = 0;

	CmGetCallbackVersion(&major, &minor);
	CHECK(major == 2 || (major == 1 && minor == 1));

	/* no two callbacks at the same place */
	RtlInitUnicodeString(&name, L"0385100.50");
	CHECK(CmRegisterCallbackEx(registry_callback, &name, device->DriverObject, NULL, &cookie, NULL) ==
	      STATUS_FLT_INSTANCE_ALTITUDE_COLLISION);
	CHECK(CmUnRegisterCallback(cookie) == STATUS_INVALID_PARAMETER);

	CHECK(open_by_name(NULL, REG_ROOT L"\\real", &key) == STATUS_SUCCESS);
	CHECK(open_by_name(NULL, REG_ROOT L"\\deny", &other) == STATUS_ACCESS_DENIED);
	CHECK(open_by_name(NULL, REG_ROOT L"\\nothing", &other) == STATUS_OBJECT_NAME_NOT_FOUND);
	CHECK(open_by_name(NULL, REG_ROOT L"\\postfail", &other) == POSTFAIL_STATUS);
	test_kernel_values(key);

	RtlInitUnicodeString(&name, REG_ROOT L"\\ctxkernel");
	InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	CHECK(ZwCreateKey(&other, KEY_ALL_ACCESS, &attr, 0, NULL, REG_OPTION_VOLATILE, &disposition) == STATUS_SUCCESS);
	CHECK(disposition == REG_CREATED_NEW_KEY);
	test_kernel_objects(key, other);
	RtlInitUnicodeString(&name, L"renamed");
	CHECK(rename_key(other, &name) == STATUS_SUCCESS);
	CHECK(ZwDeleteKey(other) == STATUS_SUCCESS);
	CHECK(ZwClose(other) == STATUS_SUCCESS);

	/* a driver can do anything, unless it asks for what the program can do */
	RtlInitUnicodeString(&name, REG_ROOT L"\\guarded");
	InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_FORCE_ACCESS_CHECK, NULL, NULL);
	CHECK(ZwOpenKey(&other, KEY_SET_VALUE, &attr) == STATUS_ACCESS_DENIED);
	attr.Attributes &= ~OBJ_FORCE_ACCESS_CHECK;
	CHECK(ZwOpenKey(&other, KEY_SET_VALUE, &attr) == STATUS_SUCCESS);
	ZwClose(other);
}

/* ---- requests ---- */

static NTSTATUS register_callback(ULONG index)
{
	UNICODE_STRING altitude;
	NTSTATUS status;

	if (index > 1 || callbacks[index].registered)
		return STATUS_INVALID_PARAMETER;
	RtlInitUnicodeString(&altitude, index ? REG_LOW_ALTITUDE : REG_HIGH_ALTITUDE);
	status = CmRegisterCallbackEx(registry_callback, &altitude, device->DriverObject, &callbacks[index],
				      &callbacks[index].cookie, NULL);
	callbacks[index].registered = NT_SUCCESS(status);
	return status;
}

static NTSTATUS unregister_callback(ULONG index)
{
	NTSTATUS status;

	if (index > 1 || !callbacks[index].registered)
		return STATUS_INVALID_PARAMETER;
	callbacks[index].registered = 0;
	status = CmUnRegisterCallback(callbacks[index].cookie);
	/* it isn't used any more, and has got back all that it had attached to keys */
	CHECK(callbacks[index].busy == 0);
	CHECK(counts.contexts[index] == counts.cleanups[index]);
	return status;
}

static NTSTATUS NTAPI create_close(DEVICE_OBJECT *dev, IRP *irp)
{
	if (IoGetCurrentIrpStackLocation(irp)->MajorFunction == IRP_MJ_CREATE)
		client_pid = PsGetCurrentProcessId();
	irp->IoStatus.Status = STATUS_SUCCESS;
	irp->IoStatus.Information = 0;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI ioctl(DEVICE_OBJECT *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out = stack->Parameters.DeviceIoControl.OutputBufferLength, size = 0;
	void *buffer = irp->AssociatedIrp.SystemBuffer;
	NTSTATUS status = STATUS_SUCCESS;
	KIRQL irql;

	switch (stack->Parameters.DeviceIoControl.IoControlCode) {
	case IOCTL_REGISTER:
		status = in == sizeof(ULONG) ? register_callback(*(ULONG *)buffer) : STATUS_INVALID_PARAMETER;
		break;
	case IOCTL_UNREGISTER:
		status = in == sizeof(ULONG) ? unregister_callback(*(ULONG *)buffer) : STATUS_INVALID_PARAMETER;
		break;
	case IOCTL_LOG:
		KeAcquireSpinLock(&lock, &irql);
		size = min(entry_count * sizeof(struct entry), out);
		RtlCopyMemory(buffer, entries, size);
		entry_count = 0;
		KeReleaseSpinLock(&lock, irql);
		break;
	case IOCTL_REPORT:
		size = min(out, sizeof(*report));
		RtlCopyMemory(buffer, report, size);
		break;
	case IOCTL_COUNTS:
		size = min(out, sizeof(counts));
		RtlCopyMemory(buffer, &counts, size);
		break;
	case IOCTL_KERNEL:
		test_kernel();
		break;
	default:
		status = STATUS_INVALID_DEVICE_REQUEST;
	}
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = size;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	ULONG i;

	for (i = 0; i < 2; i++)
		if (callbacks[i].registered)
			unregister_callback(i);
	IoDeleteSymbolicLink(&link_name);
	IoDeleteDevice(device);
	ExFreePoolWithTag(entries, TAG);
	ExFreePoolWithTag(report, TAG);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NTSTATUS status;

	get_id_ex = routine(L"CmCallbackGetKeyObjectIDEx");
	release_id_ex = routine(L"CmCallbackReleaseKeyObjectIDEx");
	get_type = routine(L"ObGetObjectType");
	rename_key = routine(L"ZwRenameKey");
	if (!get_id_ex || !release_id_ex || !get_type || !rename_key)
		return STATUS_PROCEDURE_NOT_FOUND;

	KeInitializeSpinLock(&lock);
	entries = ExAllocatePoolWithTag(NonPagedPool, MAX_ENTRIES * sizeof(*entries), TAG);
	report = ExAllocatePoolWithTag(NonPagedPool, sizeof(*report), TAG);
	if (!entries || !report)
		return STATUS_INSUFFICIENT_RESOURCES;
	RtlZeroMemory(report, sizeof(*report));

	RtlInitUnicodeString(&device_name, L"\\Device\\LswReg");
	RtlInitUnicodeString(&link_name, L"\\??\\LswReg");
	status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &device);
	if (!NT_SUCCESS(status))
		return status;
	status = IoCreateSymbolicLink(&link_name, &device_name);
	if (!NT_SUCCESS(status)) {
		IoDeleteDevice(device);
		return status;
	}
	driver->MajorFunction[IRP_MJ_CREATE] = create_close;
	driver->MajorFunction[IRP_MJ_CLOSE] = create_close;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ioctl;
	driver->DriverUnload = unload;
	return STATUS_SUCCESS;
}
