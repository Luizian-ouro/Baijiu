// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A file system minifilter that does what the ones in security software,
 * encryption and backup programs do, for filter.c to look at from outside.
 * It uses documented interfaces only.
 */
#include <ntifs.h>
#define __WINE_ALLOC_SIZE(...)
#define PFS_FILTER_SECTION_SYNC_OUTPUT void *
#ifndef QoCFileStatInformation
/* not in MinGW's ntifs.h */
#define QoCFileStatInformation	0x00000001
#define QoCFileEaInformation	0x00000004
typedef struct _QUERY_ON_CREATE_FILE_STAT_INFORMATION {
	LARGE_INTEGER FileId, CreationTime, LastAccessTime, LastWriteTime, ChangeTime, AllocationSize, EndOfFile;
	ULONG FileAttributes, ReparseTag, NumberOfLinks;
} QUERY_ON_CREATE_FILE_STAT_INFORMATION;
typedef struct _OPEN_REPARSE_LIST_ENTRY OPEN_REPARSE_LIST_ENTRY;
#endif
#include <fltkernel.h>
#include "testflt.h"

#ifndef FLT_PORT_ALL_ACCESS
#define FLT_PORT_ALL_ACCESS (0x0001 | STANDARD_RIGHTS_ALL)
#endif

#define TAG 'fwsl'
#define MAX_ENTRIES 300

typedef NTSTATUS (NTAPI *replace_name_fn)(PFILE_OBJECT, const WCHAR *, USHORT);

struct instance_context {
	ULONG number;
};

struct stream_context {
	LONG opens;
};

struct handle_context {
	enum behaviour behaviour;
};

/* for the callback after a read or write */
struct swap {
	UCHAR *buffer;
	MDL *mdl;
};

static const WCHAR * const names[] = { BEHAVIOURS };
static PFLT_FILTER filter;
static PFLT_PORT server_port, client_port;
static HANDLE client_pid;
static ULONG watched;
static replace_name_fn replace_name;
static struct report *report;
static struct counts counts;
static LONG instances;

static KSPIN_LOCK lock;
static ERESOURCE slow_lock;
static struct entry *entries;
static ULONG entry_count;

static FILE_LOCK *locks;
static FLT_CALLBACK_DATA_QUEUE queue;
static LIST_ENTRY queued;
static KSPIN_LOCK queue_lock;
static KEVENT never;

/* {3b0e8f52-5a3c-4c0e-9d5e-2f1a7c6b9e01} */
static const GUID ecp_type = { 0x3b0e8f52, 0x5a3c, 0x4c0e, { 0x9d, 0x5e, 0x2f, 0x1a, 0x7c, 0x6b, 0x9e, 0x01 } };

static void check(int ok, int line, const char *what)
{
	char *p = report->text, *end = p + sizeof(report->text) - 1;

	report->checks++;
	if (ok)
		return;
	report->failures++;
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

static WCHAR lower(WCHAR c)
{
	return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

/* does a string start with this? */
static int starts_with(const WCHAR *str, ULONG len, const WCHAR *prefix)
{
	ULONG i;

	for (i = 0; prefix[i]; i++)
		if (i >= len || lower(str[i]) != prefix[i])
			return 0;
	return 1;
}

/* the part after FLT_DIR, or NULL if it isn't in such a directory */
static const WCHAR *in_dir(const UNICODE_STRING *path, ULONG *len)
{
	const ULONG dir_len = sizeof(FLT_DIR) / sizeof(WCHAR) - 1;
	ULONG i;

	*len = path->Length / sizeof(WCHAR);
	for (i = 0; i < *len; i++) {
		if (starts_with(path->Buffer + i, *len - i, FLT_DIR)) {
			*len -= i + dir_len;
			return path->Buffer + i + dir_len;
		}
	}
	return NULL;
}

static enum behaviour behaviour_of(const UNICODE_STRING *final)
{
	int i;

	for (i = 1; i < B_COUNT; i++)
		if (starts_with(final->Buffer, final->Length / sizeof(WCHAR), names[i]))
			return i;
	return B_NONE;
}

static void copy_name(WCHAR *dst, const UNICODE_STRING *path)
{
	ULONG len;
	const WCHAR *name = in_dir(path, &len);

	if (!name) {
		name = path->Buffer;
		len = path->Length / sizeof(WCHAR);
	}
	if (len > 59)
		len = 59;
	memcpy(dst, name, len * sizeof(WCHAR));
	dst[len] = 0;
}

static ULONG instance_number(const FLT_RELATED_OBJECTS *objs)
{
	struct instance_context *context;
	ULONG ret = 0xff;

	if (!FltGetInstanceContext(objs->Instance, (PFLT_CONTEXT *)&context)) {
		ret = context->number;
		FltReleaseContext(context);
	}
	return ret;
}

static void log_op(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs, int post,
		   const UNICODE_STRING *path, const UNICODE_STRING *target)
{
	const FLT_IO_PARAMETER_BLOCK *iopb = data->Iopb;
	const FLT_PARAMETERS *params = &iopb->Parameters;
	struct entry entry;
	KIRQL irql;

	memset(&entry, 0, sizeof(entry));
	entry.major = iopb->MajorFunction;
	entry.minor = iopb->MinorFunction;
	entry.post = post;
	entry.instance = instance_number(objs);
	entry.flags = iopb->OperationFlags;
	entry.status = data->IoStatus.Status;
	entry.information = data->IoStatus.Information;
	entry.generated = !!(data->Flags & FLTFL_CALLBACK_DATA_GENERATED_IO);
	switch (iopb->MajorFunction) {
	case IRP_MJ_CREATE:
		entry.access = params->Create.SecurityContext->DesiredAccess;
		entry.length = params->Create.Options;
		break;
	case IRP_MJ_READ:
	case IRP_MJ_WRITE:
		entry.length = params->Read.Length;
		entry.offset = params->Read.ByteOffset.QuadPart;
		break;
	case IRP_MJ_QUERY_INFORMATION:
	case IRP_MJ_SET_INFORMATION:
		entry.length = params->QueryFileInformation.Length;
		entry.access = params->QueryFileInformation.FileInformationClass;
		break;
	case IRP_MJ_LOCK_CONTROL:
		entry.length = params->LockControl.Length->QuadPart;
		entry.offset = params->LockControl.ByteOffset.QuadPart;
		entry.access = params->LockControl.ExclusiveLock;
		break;
	case IRP_MJ_FILE_SYSTEM_CONTROL:
		entry.access = params->FileSystemControl.Common.FsControlCode;
		entry.length = params->FileSystemControl.Common.InputBufferLength;
		break;
	case IRP_MJ_DIRECTORY_CONTROL:
		if (iopb->MinorFunction == IRP_MN_NOTIFY_CHANGE_DIRECTORY) {
			entry.length = params->DirectoryControl.NotifyDirectory.Length;
			entry.access = params->DirectoryControl.NotifyDirectory.CompletionFilter;
		} else {
			entry.length = params->DirectoryControl.QueryDirectory.Length;
			entry.access = params->DirectoryControl.QueryDirectory.FileInformationClass;
		}
		break;
	}
	if (path)
		copy_name(entry.name, path);
	if (target)
		copy_name(entry.target, target);

	KeAcquireSpinLock(&lock, &irql);
	if (entry_count < MAX_ENTRIES)
		entries[entry_count++] = entry;
	KeReleaseSpinLock(&lock, irql);
}

/* Is it a file of the test?  The name has to be released then. */
static FLT_FILE_NAME_INFORMATION *get_name(FLT_CALLBACK_DATA *data)
{
	ULONG pid = FltGetRequestorProcessId(data);
	FLT_FILE_NAME_INFORMATION *name;
	ULONG len;

	if (pid != HandleToULong(client_pid) && (pid != watched || !pid))
		return NULL;
	if (FltGetFileNameInformation(data, FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT, &name))
		return NULL;
	if (!in_dir(&name->Name, &len) || FltParseFileNameInformation(name)) {
		FltReleaseFileNameInformation(name);
		return NULL;
	}
	return name;
}

static enum behaviour get_behaviour(const FLT_RELATED_OBJECTS *objs)
{
	struct handle_context *context;
	enum behaviour ret = B_NONE;

	if (!FltGetStreamHandleContext(objs->Instance, objs->FileObject, (PFLT_CONTEXT *)&context)) {
		ret = context->behaviour;
		FltReleaseContext(context);
	}
	return ret;
}

/* a resource knows its owner by the thread, so a thread must not do two things at the same time */
static void check_reentered(const FLT_RELATED_OBJECTS *objs)
{
	if (get_behaviour(objs) != B_SLOW)
		return;
	InterlockedIncrement((LONG *)&counts.slow_requests);
	if (ExIsResourceAcquiredExclusiveLite(&slow_lock))
		InterlockedIncrement((LONG *)&counts.reentered);
}

static void take_time(LONG *count)
{
	LARGE_INTEGER time = { .QuadPart = -100 * 10000 };

	KeEnterCriticalRegion();
	ExAcquireResourceExclusiveLite(&slow_lock, TRUE);
	KeDelayExecutionThread(KernelMode, FALSE, &time);
	ExReleaseResourceLite(&slow_lock);
	KeLeaveCriticalRegion();
	InterlockedIncrement(count);
}

static FLT_PREOP_CALLBACK_STATUS complete(FLT_CALLBACK_DATA *data, NTSTATUS status, ULONG_PTR info)
{
	data->IoStatus.Status = status;
	data->IoStatus.Information = info;
	return FLT_PREOP_COMPLETE;
}

/* the file is another one */
static FLT_PREOP_CALLBACK_STATUS redirect(FLT_CALLBACK_DATA *data, const FLT_FILE_NAME_INFORMATION *info)
{
	static const WCHAR target[] = L"target.txt";
	ULONG len = info->Name.Length - info->FinalComponent.Length;
	NTSTATUS status;
	WCHAR *name;

	name = ExAllocatePoolWithTag(PagedPool, len + sizeof(target), TAG);
	if (!name)
		return complete(data, STATUS_INSUFFICIENT_RESOURCES, 0);
	memcpy(name, info->Name.Buffer, len);
	memcpy(name + len / sizeof(WCHAR), target, sizeof(target));
	status = replace_name(data->Iopb->TargetFileObject, name, len + sizeof(target) - sizeof(WCHAR));
	ExFreePoolWithTag(name, TAG);
	return complete(data, status ? status : STATUS_REPARSE, 0 /* IO_REPARSE */);
}

static void NTAPI ecp_cleanup(void *context, const GUID *type)
{
	CHECK(!memcmp(type, &ecp_type, sizeof(*type)));
	CHECK(*(ULONG *)context == ECP_VALUE);
	InterlockedIncrement((LONG *)&counts.ecp_cleanups);
}

/* the upper instance has something to say to the lower one */
static void add_ecp(FLT_CALLBACK_DATA *data)
{
	ECP_LIST *list = NULL;
	ULONG *value = NULL, size = 0;
	void *found;

	CHECK(!FltGetEcpListFromCallbackData(filter, data, &list) && !list);
	CHECK(!FltAllocateExtraCreateParameterList(filter, 0, &list) && list);
	CHECK(!FltAllocateExtraCreateParameter(filter, &ecp_type, sizeof(*value), 0,
					       (PFSRTL_EXTRA_CREATE_PARAMETER_CLEANUP_CALLBACK)ecp_cleanup, TAG, (void **)&value));
	if (!list || !value)
		return;
	*value = ECP_VALUE;
	CHECK(!FltInsertExtraCreateParameter(filter, list, value));
	CHECK(FltInsertExtraCreateParameter(filter, list, value) != STATUS_SUCCESS);
	CHECK(!FltFindExtraCreateParameter(filter, list, &ecp_type, &found, &size) && found == value && size == 4);
	CHECK(!FltIsEcpAcknowledged(filter, value) && !FltIsEcpFromUserMode(filter, value));
	CHECK(!FltSetEcpListIntoCallbackData(filter, data, list));
	CHECK(!FltRequestFileInfoOnCreateCompletion(filter, data, QoCFileStatInformation));
}

static void check_ecp(FLT_CALLBACK_DATA *data, int post)
{
	QUERY_ON_CREATE_FILE_STAT_INFORMATION *info;
	FILE_STANDARD_INFORMATION std;
	ECP_LIST *list = NULL;
	ULONG *value, size, *next;
	GUID type;

	CHECK(!FltGetEcpListFromCallbackData(filter, data, &list) && list);
	if (!list)
		return;
	CHECK(!FltGetNextExtraCreateParameter(filter, list, NULL, &type, (void **)&value, &size));
	CHECK(*value == ECP_VALUE && size == 4 && !memcmp(&type, &ecp_type, sizeof(type)));
	CHECK(FltGetNextExtraCreateParameter(filter, list, value, &type, (void **)&next, &size) == STATUS_NOT_FOUND);
	if (!post) {
		FltAcknowledgeEcp(filter, value);
		InterlockedIncrement((LONG *)&counts.ecps);
		return;
	}
	if (FltIsEcpAcknowledged(filter, value))
		InterlockedIncrement((LONG *)&counts.acknowledged);
	if (!NT_SUCCESS(data->IoStatus.Status))
		return;
	CHECK(!FltRetrieveFileInfoOnCreateCompletionEx(filter, data, QoCFileStatInformation, &size, (void **)&info));
	CHECK(size == sizeof(*info));
	CHECK(!FltQueryInformationFile(data->Iopb->TargetInstance, data->Iopb->TargetFileObject, &std, sizeof(std),
				       FileStandardInformation, NULL));
	CHECK(info && info->EndOfFile.QuadPart == std.EndOfFile.QuadPart && info->NumberOfLinks == 1);
	CHECK(FltRetrieveFileInfoOnCreateCompletion(filter, data, QoCFileEaInformation, &size) == NULL && !size);
}

static FLT_PREOP_CALLBACK_STATUS NTAPI pre_create(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs,
						  void **context)
{
	UCHAR target = data->Iopb->OperationFlags & SL_OPEN_TARGET_DIRECTORY;
	FLT_PREOP_CALLBACK_STATUS ret = FLT_PREOP_SUCCESS_WITH_CALLBACK;
	ULONG access = data->Iopb->Parameters.Create.SecurityContext->DesiredAccess;
	FLT_FILE_NAME_INFORMATION *name, *dir;
	enum behaviour behaviour;

	/* with this flag, the name is that of the directory that will be opened */
	data->Iopb->OperationFlags &= ~SL_OPEN_TARGET_DIRECTORY;
	name = get_name(data);
	data->Iopb->OperationFlags |= target;
	if (!name)
		return FLT_PREOP_SUCCESS_NO_CALLBACK;

	if (target) {
		log_op(data, objs, 0, NULL, &name->Name);
		if (!FltGetFileNameInformation(data, FLT_FILE_NAME_OPENED | FLT_FILE_NAME_QUERY_DEFAULT, &dir)) {
			CHECK(dir->Name.Length < name->Name.Length);
			CHECK(starts_with(name->Name.Buffer, name->Name.Length / sizeof(WCHAR), L"\\device\\"));
			CHECK(!memcmp(dir->Name.Buffer, name->Name.Buffer, dir->Name.Length));
			FltReleaseFileNameInformation(dir);
		} else {
			CHECK(!"FltGetFileNameInformation");
		}
		if (behaviour_of(&name->FinalComponent) == B_NOTARGET)
			ret = complete(data, STATUS_ACCESS_DENIED, 0);
		else if (behaviour_of(&name->FinalComponent) == B_REDIRECT)
			ret = redirect(data, name);
		FltReleaseFileNameInformation(name);
		*context = NULL;
		return ret;
	}

	log_op(data, objs, 0, &name->Name, NULL);
	behaviour = behaviour_of(&name->FinalComponent);
	if (instance_number(objs) != 0) {
		/* the second instance only watches */
		if (behaviour == B_ECP)
			check_ecp(data, 0);
		if (behaviour != B_BELOW && behaviour != B_LATE && behaviour != B_SWAPPED)
			behaviour = B_NONE;
	} else if (behaviour == B_BELOW) {
		behaviour = B_NONE;
	}
	switch (behaviour) {
	case B_DENY:
		ret = complete(data, STATUS_ACCESS_DENIED, 0);
		break;
	case B_NOEXEC:
		if (access & (FILE_EXECUTE | GENERIC_EXECUTE))
			ret = complete(data, STATUS_ACCESS_DENIED, 0);
		break;
	case B_REDIRECT:
	case B_BELOW:
		ret = redirect(data, name);
		break;
	case B_KEEP:
		if (data->Iopb->Parameters.Create.Options & FILE_DELETE_ON_CLOSE)
			ret = complete(data, STATUS_CANNOT_DELETE, 0);
		break;
	case B_ECP:
		add_ecp(data);
		break;
	default:
		break;
	}
	FltReleaseFileNameInformation(name);
	*context = (void *)(ULONG_PTR)behaviour;
	return ret;
}

/* let the program have a look at the file */
static int is_good(const FLT_RELATED_OBJECTS *objs, const UNICODE_STRING *path)
{
	struct question *question;
	struct answer answer = { 0 };
	ULONG size = 0, answer_size = sizeof(answer);
	LARGE_INTEGER offset, timeout;
	NTSTATUS status;
	int ret = 0;

	question = ExAllocatePoolWithTag(NonPagedPool, sizeof(*question), TAG);
	if (!question)
		return 0;
	memset(question, 0, sizeof(*question));
	copy_name(question->name, path);
	offset.QuadPart = 0;
	status = FltReadFile(objs->Instance, objs->FileObject, &offset, sizeof(question->data), question->data,
			     FLTFL_IO_OPERATION_DO_NOT_UPDATE_BYTE_OFFSET, &size, NULL, NULL);
	CHECK(!status || status == STATUS_END_OF_FILE);
	question->length = size;
	timeout.QuadPart = -30 * 10000000LL;
	status = FltSendMessage(filter, &client_port, question, sizeof(*question), &answer, &answer_size, &timeout);
	CHECK(!status);
	CHECK(answer_size == sizeof(answer));
	if (!status)
		ret = answer.good;
	ExFreePoolWithTag(question, TAG);
	return ret;
}

static FLT_POSTOP_CALLBACK_STATUS NTAPI post_create(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs,
						    void *completion, FLT_POST_OPERATION_FLAGS flags)
{
	enum behaviour behaviour = (ULONG_PTR)completion;
	FLT_FILE_NAME_INFORMATION *name;
	struct handle_context *handle;
	struct stream_context *stream, *old;
	NTSTATUS status, deleting = STATUS_SUCCESS;
	BOOLEAN dir;

	if (flags & FLTFL_POST_OPERATION_DRAINING)
		return FLT_POSTOP_FINISHED_PROCESSING;
	name = get_name(data);
	log_op(data, objs, 1, name ? &name->Name : NULL, NULL);
	if (behaviour == B_ECP)
		check_ecp(data, 1);

	if (!NT_SUCCESS(data->IoStatus.Status) || data->IoStatus.Status == STATUS_REPARSE)
		goto done;
	if (data->Iopb->OperationFlags & SL_OPEN_TARGET_DIRECTORY) {
		CHECK(!FltIsDirectory(objs->FileObject, objs->Instance, &dir) && dir);
		CHECK(data->IoStatus.Information == FILE_EXISTS || data->IoStatus.Information == FILE_DOES_NOT_EXIST);
		goto done;
	}
	CHECK(name != NULL);

	if (!FltAllocateContext(filter, FLT_STREAMHANDLE_CONTEXT, sizeof(*handle), PagedPool, (PFLT_CONTEXT *)&handle)) {
		handle->behaviour = behaviour;
		status = FltSetStreamHandleContext(objs->Instance, objs->FileObject, FLT_SET_CONTEXT_KEEP_IF_EXISTS, handle, NULL);
		if (status == STATUS_FLT_DELETING_OBJECT)
			deleting = status;	/* the test detaches it at the same time */
		CHECK(status == deleting);
		if (!status)
			InterlockedIncrement((LONG *)&counts.contexts[2]);
		else
			InterlockedDecrement((LONG *)&counts.cleanups[2]);
		FltReleaseContext(handle);
	}

	if (!FltAllocateContext(filter, FLT_STREAM_CONTEXT, sizeof(*stream), PagedPool, (PFLT_CONTEXT *)&stream)) {
		stream->opens = 1;
		old = NULL;
		status = FltSetStreamContext(objs->Instance, objs->FileObject, FLT_SET_CONTEXT_KEEP_IF_EXISTS, stream,
					     (PFLT_CONTEXT *)&old);
		if (!status) {
			InterlockedIncrement((LONG *)&counts.contexts[1]);
		} else {
			CHECK(status == STATUS_FLT_DELETING_OBJECT || (status == STATUS_FLT_CONTEXT_ALREADY_DEFINED && old));
			InterlockedDecrement((LONG *)&counts.cleanups[1]);
			if (old) {
				InterlockedIncrement(&old->opens);
				FltReleaseContext(old);
			}
		}
		FltReleaseContext(stream);
	}

	if (behaviour == B_FAIL || (behaviour == B_SCAN && !is_good(objs, &name->Name))) {
		FltCancelFileOpen(objs->Instance, objs->FileObject);
		data->IoStatus.Status = behaviour == B_FAIL ? STATUS_ACCESS_DENIED : STATUS_VIRUS_INFECTED;
		data->IoStatus.Information = 0;
	}
done:
	if (name)
		FltReleaseFileNameInformation(name);
	return FLT_POSTOP_FINISHED_PROCESSING;
}

static void xor(UCHAR *dst, const UCHAR *src, ULONG_PTR size)
{
	while (size--)
		*dst++ = *src++ ^ XOR_KEY;
}

/* the memory of the program, which is available in every process */
static UCHAR *map_buffer(FLT_CALLBACK_DATA *data)
{
	MDL **mdl, *found;

	if (FltDecodeParameters(data, &mdl, NULL, NULL, NULL))
		return NULL;
	if (!*mdl && FltLockUserBuffer(data))
		return NULL;
	found = *mdl;
	return found ? MmGetSystemAddressForMdlSafe(found, NormalPagePriority) : NULL;
}

/* the operation is to work with another buffer */
static struct swap *swap_buffer(FLT_CALLBACK_DATA *data, UCHAR *old)
{
	struct swap *swap;
	void **buffer;
	MDL **mdl;
	ULONG *size, len;

	if (FltDecodeParameters(data, &mdl, &buffer, &size, NULL))
		return NULL;
	len = *size;
	if (!(swap = ExAllocatePoolWithTag(NonPagedPool, sizeof(*swap), TAG)))
		return NULL;
	swap->buffer = ExAllocatePoolWithTag(NonPagedPool, len, TAG);
	swap->mdl = swap->buffer ? IoAllocateMdl(swap->buffer, len, FALSE, FALSE, NULL) : NULL;
	if (!swap->mdl) {
		if (swap->buffer)
			ExFreePoolWithTag(swap->buffer, TAG);
		ExFreePoolWithTag(swap, TAG);
		return NULL;
	}
	MmBuildMdlForNonPagedPool(swap->mdl);
	if (data->Iopb->MajorFunction == IRP_MJ_WRITE)
		xor(swap->buffer, old, len);
	*buffer = swap->buffer;
	*mdl = swap->mdl;
	FltSetCallbackDataDirty(data);
	InterlockedIncrement((LONG *)&counts.swapped);
	return swap;
}

/* the operation is over, and nobody uses the buffer any more */
static void free_swap(struct swap *swap)
{
	/* whoever still writes to it can be seen in what the next one finds there */
	memset(swap->buffer, 0xdd, MmGetMdlByteCount(swap->mdl));
	ExFreePoolWithTag(swap->buffer, TAG);
	ExFreePoolWithTag(swap, TAG);
	InterlockedIncrement((LONG *)&counts.swapped_back);
}

/* the second instance takes its time */
static void hold(void)
{
	LARGE_INTEGER time = { .QuadPart = -HELD_TIME * 10000 };

	InterlockedIncrement((LONG *)&counts.held);
	KeDelayExecutionThread(KernelMode, FALSE, &time);
}

static void fill_virtual(FLT_CALLBACK_DATA *data, UCHAR *buffer)
{
	ULONGLONG offset = data->Iopb->Parameters.Read.ByteOffset.QuadPart;
	ULONG len = data->Iopb->Parameters.Read.Length, i;

	if (offset >= VIRTUAL_SIZE) {
		complete(data, STATUS_END_OF_FILE, 0);
		return;
	}
	if (len > VIRTUAL_SIZE - offset)
		len = VIRTUAL_SIZE - offset;
	for (i = 0; i < len; i++)
		buffer[i] = VIRTUAL_BYTE(offset + i);
	complete(data, STATUS_SUCCESS, len);
}

static void NTAPI work_item(PFLT_DEFERRED_IO_WORKITEM item, FLT_CALLBACK_DATA *data, void *context)
{
	LARGE_INTEGER time;
	UCHAR *buffer = context;

	time.QuadPart = -500000;	/* 50 ms */
	KeDelayExecutionThread(KernelMode, FALSE, &time);
	if (buffer) {
		fill_virtual(data, buffer);
		FltCompletePendedPreOperation(data, FLT_PREOP_COMPLETE, NULL);
	} else {
		FltCompletePendedPreOperation(data, FLT_PREOP_SUCCESS_NO_CALLBACK, NULL);
	}
	FltFreeDeferredIoWorkItem(item);
}

/* This thread doesn't belong to the program. */
static void NTAPI late_work_item(PFLT_DEFERRED_IO_WORKITEM item, FLT_CALLBACK_DATA *data, void *context)
{
	LARGE_INTEGER time = { .QuadPart = -500000 };	/* 50 ms */
	UCHAR *buffer = NULL;
	NTSTATUS status;

	KeDelayExecutionThread(KernelMode, FALSE, &time);
	status = FltLockUserBuffer(data);
	if (!status)
		buffer = map_buffer(data);
	if (buffer)
		fill_virtual(data, buffer);
	else
		complete(data, status ? status : STATUS_INSUFFICIENT_RESOURCES, 0);
	FltCompletePendedPreOperation(data, FLT_PREOP_COMPLETE, NULL);
	FltFreeDeferredIoWorkItem(item);
}

/* a queue of reads */
static NTSTATUS NTAPI queue_insert(FLT_CALLBACK_DATA_QUEUE *q, FLT_CALLBACK_DATA *data, void *context)
{
	CHECK(q == &queue && context == &queued);
	InsertTailList(&queued, &data->QueueLinks);
	InterlockedIncrement((LONG *)&counts.queued);
	return STATUS_SUCCESS;
}

static void NTAPI queue_remove(FLT_CALLBACK_DATA_QUEUE *q, FLT_CALLBACK_DATA *data)
{
	RemoveEntryList(&data->QueueLinks);
}

static FLT_CALLBACK_DATA *NTAPI queue_peek(FLT_CALLBACK_DATA_QUEUE *q, FLT_CALLBACK_DATA *data, void *context)
{
	LIST_ENTRY *next = data ? data->QueueLinks.Flink : queued.Flink;

	return next == &queued ? NULL : CONTAINING_RECORD(next, FLT_CALLBACK_DATA, QueueLinks);
}

static void NTAPI queue_acquire(FLT_CALLBACK_DATA_QUEUE *q, KIRQL *irql)
{
	KeAcquireSpinLock(&queue_lock, irql);
}

static void NTAPI queue_release(FLT_CALLBACK_DATA_QUEUE *q, KIRQL irql)
{
	KeReleaseSpinLock(&queue_lock, irql);
}

static void NTAPI queue_canceled(FLT_CALLBACK_DATA_QUEUE *q, FLT_CALLBACK_DATA *data)
{
	CHECK(FltIsIoCanceled(data));
	InterlockedIncrement((LONG *)&counts.canceled);
	data->IoStatus.Status = STATUS_CANCELLED;
	data->IoStatus.Information = 0;
	FltCompletePendedPreOperation(data, FLT_PREOP_COMPLETE, NULL);
}

static void release_queue(void)
{
	FLT_CALLBACK_DATA *data;

	while ((data = FltCbdqRemoveNextIo(&queue, NULL)))
		FltCompletePendedPreOperation(data, FLT_PREOP_SUCCESS_NO_CALLBACK, NULL);
}

/* locks that the file system doesn't know about */
static NTSTATUS NTAPI lock_done(void *context, FLT_CALLBACK_DATA *data)
{
	CHECK(context == &locks);
	CHECK(data->Iopb->MajorFunction == IRP_MJ_LOCK_CONTROL);
	if (!data->IoStatus.Status)
		InterlockedIncrement((LONG *)&counts.locks);
	else if (data->IoStatus.Status == STATUS_CANCELLED)
		InterlockedIncrement((LONG *)&counts.canceled);
	return data->IoStatus.Status;
}

static void NTAPI unlocked(void *context, FILE_LOCK_INFO *info)
{
	CHECK(context == &locks);
	CHECK(info->Length.QuadPart == 10 || info->Length.QuadPart == 5);
	InterlockedIncrement((LONG *)&counts.unlocks);
}

static FLT_PREOP_CALLBACK_STATUS NTAPI pre_io(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs, void **context)
{
	FLT_FILE_NAME_INFORMATION *name = get_name(data);
	enum behaviour behaviour = get_behaviour(objs);
	int is_read = data->Iopb->MajorFunction == IRP_MJ_READ;
	PFLT_DEFERRED_IO_WORKITEM item;
	UCHAR *buffer;

	*context = NULL;
	if (!name)
		return FLT_PREOP_SUCCESS_NO_CALLBACK;
	log_op(data, objs, 0, &name->Name, NULL);
	FltReleaseFileNameInformation(name);
	check_reentered(objs);
	if (!data->Iopb->Parameters.Read.Length)
		return FLT_PREOP_SUCCESS_NO_CALLBACK;

	switch (behaviour) {
	case B_SWAPPED:
		if (instance_number(objs)) {
			hold();
			break;
		}
		/* fall through */
	case B_XOR:
		buffer = map_buffer(data);
		CHECK(buffer != NULL);
		if (buffer && (*context = swap_buffer(data, buffer)))
			return FLT_PREOP_SUCCESS_WITH_CALLBACK;
		return complete(data, STATUS_INSUFFICIENT_RESOURCES, 0);
	case B_VIRTUAL:
		if (!is_read)
			return complete(data, STATUS_MEDIA_WRITE_PROTECTED, 0);
		buffer = map_buffer(data);
		CHECK(buffer != NULL);
		if (buffer)
			fill_virtual(data, buffer);
		return FLT_PREOP_COMPLETE;
	case B_PEND:
	case B_WORKER:
	case B_LATE:
		if (!is_read)
			break;
		buffer = NULL;
		if (behaviour == B_WORKER) {
			buffer = map_buffer(data);
			CHECK(buffer != NULL);
		}
		item = FltAllocateDeferredIoWorkItem();
		CHECK(item != NULL);
		if (FltQueueDeferredIoWorkItem(item, data, behaviour == B_LATE ? late_work_item : work_item,
					       DelayedWorkQueue, buffer)) {
			CHECK(!"FltQueueDeferredIoWorkItem");
			FltFreeDeferredIoWorkItem(item);
			break;
		}
		return FLT_PREOP_PENDING;
	case B_LOCKS:
		if (!(is_read ? FltCheckLockForReadAccess(locks, data) : FltCheckLockForWriteAccess(locks, data)))
			return complete(data, STATUS_FILE_LOCK_CONFLICT, 0);
		break;
	case B_SLOW:
		if (is_read && data->Iopb->Parameters.Read.Length == SLOW_SIZE)
			take_time((LONG *)&counts.slow_reads);
		break;
	case B_WAIT:
		if (!is_read)
			break;
		CHECK(!FltIsIoCanceled(data));
		{
			NTSTATUS status = FltCancellableWaitForSingleObject(&never, NULL, data);

			CHECK(status == STATUS_CANCELLED || status == STATUS_THREAD_IS_TERMINATING);
			CHECK(FltIsIoCanceled(data) || status == STATUS_THREAD_IS_TERMINATING);
		}
		InterlockedIncrement((LONG *)&counts.canceled);
		return complete(data, STATUS_CANCELLED, 0);
	case B_QUEUE:
		if (!is_read)
			break;
		CHECK(!FltCbdqInsertIo(&queue, data, NULL, &queued));
		return FLT_PREOP_PENDING;
	case B_SYNC:
		*context = KeGetCurrentThread();
		return FLT_PREOP_SYNCHRONIZE;
	case B_SHORT:
		if (is_read && data->Iopb->Parameters.Read.Length > 1) {
			data->Iopb->Parameters.Read.Length /= 2;
			FltSetCallbackDataDirty(data);
		}
		break;
	default:
		break;
	}
	return FLT_PREOP_SUCCESS_WITH_CALLBACK;
}

static FLT_POSTOP_CALLBACK_STATUS NTAPI post_io_safe(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs,
						     void *completion, FLT_POST_OPERATION_FLAGS flags)
{
	struct swap *swap = completion;
	UCHAR *buffer;

	/* never for an operation with another buffer */
	CHECK(!(flags & FLTFL_POST_OPERATION_DRAINING) && !(data->Flags & FLTFL_CALLBACK_DATA_DRAINING_IO));
	if (data->Iopb->MajorFunction == IRP_MJ_READ && NT_SUCCESS(data->IoStatus.Status)) {
		/* these are the program's own parameters again */
		CHECK(data->Iopb->Parameters.Read.ReadBuffer != swap->buffer);
		buffer = map_buffer(data);
		CHECK(buffer != NULL);
		if (buffer)
			xor(buffer, swap->buffer, data->IoStatus.Information);
	}
	free_swap(swap);
	return FLT_POSTOP_FINISHED_PROCESSING;
}

static FLT_POSTOP_CALLBACK_STATUS NTAPI post_io(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs,
						void *completion, FLT_POST_OPERATION_FLAGS flags)
{
	FLT_POSTOP_CALLBACK_STATUS ret = FLT_POSTOP_FINISHED_PROCESSING;
	enum behaviour behaviour = get_behaviour(objs);

	log_op(data, objs, 1, NULL, NULL);
	if (behaviour == B_SYNC && completion) {
		if (completion == KeGetCurrentThread())
			InterlockedIncrement((LONG *)&counts.synchronized);
	} else if (completion) {
		if (!FltDoCompletionProcessingWhenSafe(data, objs, completion, flags, post_io_safe, &ret))
			CHECK(!"FltDoCompletionProcessingWhenSafe");
	}
	return ret;
}

static FLT_PREOP_CALLBACK_STATUS NTAPI pre_set_info(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs, void **context)
{
	ULONG class = data->Iopb->Parameters.SetFileInformation.FileInformationClass;
	FLT_FILE_NAME_INFORMATION *name = get_name(data), *target = NULL;
	FILE_RENAME_INFORMATION *info = data->Iopb->Parameters.SetFileInformation.InfoBuffer;
	FLT_PREOP_CALLBACK_STATUS ret = FLT_PREOP_SUCCESS_WITH_CALLBACK;

	*context = NULL;
	if (!name)
		return FLT_PREOP_SUCCESS_NO_CALLBACK;

	switch (class) {
	case 65:	/* FileRenameInformationEx */
	case FileRenameInformation:
	case FileLinkInformation:
		if (FltGetDestinationFileNameInformation(objs->Instance, objs->FileObject, info->RootDirectory, info->FileName,
							 info->FileNameLength, FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT,
							 &target))
			CHECK(!"FltGetDestinationFileNameInformation");
		CHECK(data->Iopb->Parameters.SetFileInformation.ParentOfTarget != NULL ||
		      (!info->RootDirectory && info->FileName[0] != '\\'));
		/* fall through */
	case 64:	/* FileDispositionInformationEx */
	case FileDispositionInformation:
		if (get_behaviour(objs) == B_KEEP && class != FileLinkInformation)
			ret = complete(data, STATUS_ACCESS_DENIED, 0);
		break;
	}
	log_op(data, objs, 0, &name->Name, target ? &target->Name : NULL);
	if (target)
		FltReleaseFileNameInformation(target);
	FltReleaseFileNameInformation(name);
	return ret;
}

/* other operations that are only written down */
static FLT_PREOP_CALLBACK_STATUS NTAPI pre_other(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs, void **context)
{
	FLT_FILE_NAME_INFORMATION *name = get_name(data);

	*context = NULL;
	if (!name)
		return FLT_PREOP_SUCCESS_NO_CALLBACK;
	if (data->Iopb->MajorFunction != IRP_MJ_CLOSE)
		CHECK(PsGetCurrentProcessId() == client_pid || HandleToULong(PsGetCurrentProcessId()) == watched);
	log_op(data, objs, 0, &name->Name, NULL);
	FltReleaseFileNameInformation(name);
	if (data->Iopb->MajorFunction != IRP_MJ_CLOSE)
		check_reentered(objs);
	if (data->Iopb->MajorFunction == IRP_MJ_CLEANUP && get_behaviour(objs) == B_SLOW)
		take_time((LONG *)&counts.slow_closes);
	if (get_behaviour(objs) == B_LOCKS) {
		if (data->Iopb->MajorFunction == IRP_MJ_LOCK_CONTROL)
			return FltProcessFileLock(locks, data, &locks);
		if (data->Iopb->MajorFunction == IRP_MJ_CLEANUP)
			FsRtlFastUnlockAll(locks, objs->FileObject, FltGetRequestorProcess(data), &locks);
	}
	return data->Iopb->MajorFunction == IRP_MJ_CLOSE ? FLT_PREOP_SUCCESS_NO_CALLBACK : FLT_PREOP_SUCCESS_WITH_CALLBACK;
}

static FLT_POSTOP_CALLBACK_STATUS NTAPI post_other(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs,
						   void *completion, FLT_POST_OPERATION_FLAGS flags)
{
	FILE_STANDARD_INFORMATION *info = data->Iopb->Parameters.QueryFileInformation.InfoBuffer;

	if (flags & FLTFL_POST_OPERATION_DRAINING) {
		InterlockedIncrement((LONG *)&counts.drained);
		return FLT_POSTOP_FINISHED_PROCESSING;
	}
	if (data->Iopb->MajorFunction == IRP_MJ_QUERY_INFORMATION && NT_SUCCESS(data->IoStatus.Status) &&
	    data->Iopb->Parameters.QueryFileInformation.FileInformationClass == FileStandardInformation &&
	    get_behaviour(objs) == B_SIZE)
		info->EndOfFile.QuadPart = FAKE_SIZE;
	log_op(data, objs, 1, NULL, NULL);
	return FLT_POSTOP_FINISHED_PROCESSING;
}

static FLT_PREOP_CALLBACK_STATUS NTAPI pre_fsctl(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs, void **context)
{
	FLT_PARAMETERS *params = &data->Iopb->Parameters;
	UCHAR *buffer = params->FileSystemControl.Buffered.SystemBuffer;
	FLT_FILE_NAME_INFORMATION *name = get_name(data);
	ULONG i, len;

	*context = NULL;
	if (!name)
		return FLT_PREOP_SUCCESS_NO_CALLBACK;
	log_op(data, objs, 0, &name->Name, NULL);
	FltReleaseFileNameInformation(name);
	check_reentered(objs);
	if (params->FileSystemControl.Common.FsControlCode != FSCTL_LSW_INVERT)
		return FLT_PREOP_SUCCESS_NO_CALLBACK;
	len = params->FileSystemControl.Buffered.InputBufferLength;
	if (len > params->FileSystemControl.Buffered.OutputBufferLength)
		return complete(data, STATUS_BUFFER_TOO_SMALL, 0);
	for (i = 0; i < len; i++)
		buffer[i] = ~buffer[i];
	return complete(data, STATUS_SUCCESS, len);
}

static FLT_PREOP_CALLBACK_STATUS NTAPI pre_section(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs, void **context)
{
	*context = NULL;
	if (get_behaviour(objs) != B_NOMAP)
		return FLT_PREOP_SUCCESS_NO_CALLBACK;
	return complete(data, STATUS_ACCESS_DENIED, 0);
}

/* somebody waits for changes in a directory */
static FLT_PREOP_CALLBACK_STATUS pre_notify(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs, void **context)
{
	FLT_PARAMETERS *params = &data->Iopb->Parameters;
	FILE_NOTIFY_INFORMATION *info;
	const ULONG name_len = sizeof(VIRTUAL_CHANGE) - sizeof(WCHAR), len = offsetof(FILE_NOTIFY_INFORMATION, FileName) + name_len;

	switch (get_behaviour(objs)) {
	case B_SHORT:
		/* it hears about directories only */
		params->DirectoryControl.NotifyDirectory.CompletionFilter = FILE_NOTIFY_CHANGE_DIR_NAME;
		FltSetCallbackDataDirty(data);
		break;
	case B_VIRTUAL:
		info = (FILE_NOTIFY_INFORMATION *)map_buffer(data);
		CHECK(info != NULL && params->DirectoryControl.NotifyDirectory.Length >= len);
		if (!info || params->DirectoryControl.NotifyDirectory.Length < len)
			return complete(data, STATUS_NOTIFY_ENUM_DIR, 0);
		info->NextEntryOffset = 0;
		info->Action = FILE_ACTION_ADDED;
		info->FileNameLength = name_len;
		memcpy(info->FileName, VIRTUAL_CHANGE, name_len);
		return complete(data, STATUS_SUCCESS, len);
	case B_QUEUE:
		CHECK(!FltCbdqInsertIo(&queue, data, NULL, &queued));
		return FLT_PREOP_PENDING;
	case B_SWAPPED:
		if (!instance_number(objs))
			CHECK((*context = swap_buffer(data, NULL)) != NULL);
		break;
	default:
		break;
	}
	return FLT_PREOP_SUCCESS_WITH_CALLBACK;
}

static FLT_PREOP_CALLBACK_STATUS NTAPI pre_dir(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs, void **context)
{
	FLT_FILE_NAME_INFORMATION *name = get_name(data);

	*context = NULL;
	if (!name)
		return FLT_PREOP_SUCCESS_NO_CALLBACK;
	if (data->Iopb->MinorFunction == IRP_MN_NOTIFY_CHANGE_DIRECTORY || instance_number(objs))
		log_op(data, objs, 0, &name->Name, NULL);
	FltReleaseFileNameInformation(name);
	if (data->Iopb->MinorFunction == IRP_MN_NOTIFY_CHANGE_DIRECTORY)
		return pre_notify(data, objs, context);
	if (data->Iopb->MinorFunction != IRP_MN_QUERY_DIRECTORY)
		return FLT_PREOP_SUCCESS_NO_CALLBACK;
	return FLT_PREOP_SYNCHRONIZE;
}

/* Take the hidden files out of the list.  Returns 0 if nothing is left. */
static int hide_files(UCHAR *buffer, ULONG class)
{
	ULONG *next = (ULONG *)buffer, *prev = NULL, offset, len;
	UCHAR *entry = buffer;
	int count = 0;

	switch (class) {
	case FileDirectoryInformation:		offset = 64; break;
	case FileFullDirectoryInformation:	offset = 68; break;
	case FileBothDirectoryInformation:	offset = 94; break;
	case FileNamesInformation:		offset = 12; break;
	case FileIdBothDirectoryInformation:	offset = 104; break;
	case FileIdFullDirectoryInformation:	offset = 80; break;
	default: return 1;
	}
	for (;;) {
		next = (ULONG *)entry;
		len = *(ULONG *)(entry + (class == FileNamesInformation ? 8 : 60)) / sizeof(WCHAR);
		if (starts_with((WCHAR *)(entry + offset), len, names[B_HIDDEN])) {
			if (prev && *next) {
				*prev += *next;
			} else if (prev) {
				*prev = 0;
			} else if (*next) {
				/* the first one; what comes after it moves to the front */
				UCHAR *second = entry + *next, *end = second;
				ULONG name_len;

				while (*(ULONG *)end)
					end += *(ULONG *)end;
				name_len = *(ULONG *)(end + (class == FileNamesInformation ? 8 : 60));
				memmove(entry, second, end + offset + name_len - second);
				continue;
			}
		} else {
			prev = next;
			count++;
		}
		if (!*next)
			return count;
		entry += *next;
	}
}

static FLT_POSTOP_CALLBACK_STATUS NTAPI post_dir(FLT_CALLBACK_DATA *data, const FLT_RELATED_OBJECTS *objs,
						 void *completion, FLT_POST_OPERATION_FLAGS flags)
{
	FLT_PARAMETERS *params = &data->Iopb->Parameters;
	struct swap *swap = completion;
	UCHAR *buffer;

	if (swap) {
		CHECK(!(flags & FLTFL_POST_OPERATION_DRAINING) && !(data->Flags & FLTFL_CALLBACK_DATA_DRAINING_IO));
		if (NT_SUCCESS(data->IoStatus.Status) && data->IoStatus.Information) {
			buffer = map_buffer(data);
			CHECK(buffer != NULL && buffer != swap->buffer);
			if (buffer)
				memcpy(buffer, swap->buffer, data->IoStatus.Information);
		}
		free_swap(swap);
	}
	if (flags & FLTFL_POST_OPERATION_DRAINING) {
		InterlockedIncrement((LONG *)&counts.drained);
		return FLT_POSTOP_FINISHED_PROCESSING;
	}
	if (data->Iopb->MinorFunction == IRP_MN_NOTIFY_CHANGE_DIRECTORY) {
		log_op(data, objs, 1, NULL, NULL);
		return FLT_POSTOP_FINISHED_PROCESSING;
	}
	buffer = NT_SUCCESS(data->IoStatus.Status) ? map_buffer(data) : NULL;
	while (buffer && NT_SUCCESS(data->IoStatus.Status) &&
	       !hide_files(buffer, params->DirectoryControl.QueryDirectory.FileInformationClass)) {
		/* it would mean the end of the list; ask for the next ones */
		data->Iopb->OperationFlags &= ~SL_RESTART_SCAN;
		FltSetCallbackDataDirty(data);
		FltReissueSynchronousIo(objs->Instance, data);
	}
	return FLT_POSTOP_FINISHED_PROCESSING;
}

static const FLT_OPERATION_REGISTRATION operations[] = {
	{ IRP_MJ_CREATE, 0, pre_create, post_create },
	{ IRP_MJ_READ, 0, pre_io, post_io },
	{ IRP_MJ_WRITE, 0, pre_io, post_io },
	{ IRP_MJ_SET_INFORMATION, 0, pre_set_info, post_other },
	{ IRP_MJ_QUERY_INFORMATION, 0, pre_other, post_other },
	{ IRP_MJ_DIRECTORY_CONTROL, 0, pre_dir, post_dir },
	{ IRP_MJ_FILE_SYSTEM_CONTROL, 0, pre_fsctl, NULL },
	{ IRP_MJ_LOCK_CONTROL, 0, pre_other, post_other },
	{ IRP_MJ_FLUSH_BUFFERS, 0, pre_other, post_other },
	{ IRP_MJ_CLEANUP, 0, pre_other, post_other },
	{ IRP_MJ_CLOSE, 0, pre_other, NULL },
	{ IRP_MJ_ACQUIRE_FOR_SECTION_SYNCHRONIZATION, 0, pre_section, NULL },
	{ IRP_MJ_OPERATION_END }
};

static void NTAPI context_cleanup(PFLT_CONTEXT context, FLT_CONTEXT_TYPE type)
{
	int i = type == FLT_INSTANCE_CONTEXT ? 0 : type == FLT_STREAM_CONTEXT ? 1 : 2;

	InterlockedIncrement((LONG *)&counts.cleanups[i]);
}

static const FLT_CONTEXT_REGISTRATION contexts[] = {
	{ FLT_INSTANCE_CONTEXT, 0, context_cleanup, sizeof(struct instance_context), TAG },
	{ FLT_STREAM_CONTEXT, 0, context_cleanup, sizeof(struct stream_context), TAG },
	{ FLT_STREAMHANDLE_CONTEXT, 0, context_cleanup, sizeof(struct handle_context), TAG },
	{ FLT_SECTION_CONTEXT, 0, NULL, sizeof(ULONG), TAG },
	{ FLT_CONTEXT_END }
};

static NTSTATUS NTAPI instance_setup(const FLT_RELATED_OBJECTS *objs, FLT_INSTANCE_SETUP_FLAGS flags,
				     DEVICE_TYPE type, FLT_FILESYSTEM_TYPE fs)
{
	FLT_VOLUME_PROPERTIES props;
	struct instance_context *context;
	WCHAR name[100];
	UNICODE_STRING str = { 0, sizeof(name), name };
	ULONGLONG buffer[20];
	INSTANCE_BASIC_INFORMATION *info = (INSTANCE_BASIC_INFORMATION *)buffer;
	ULONG size = 0;
	NTSTATUS status;

	CHECK(type == FILE_DEVICE_DISK_FILE_SYSTEM || type == FILE_DEVICE_NETWORK_FILE_SYSTEM ||
	      type == FILE_DEVICE_CD_ROM_FILE_SYSTEM);
	CHECK(fs != FLT_FSTYPE_UNKNOWN);
	if (type != FILE_DEVICE_DISK_FILE_SYSTEM)
		return STATUS_FLT_DO_NOT_ATTACH;
	CHECK(objs->Filter == filter && objs->Volume && objs->Instance && !objs->FileObject);

	status = FltGetVolumeProperties(objs->Volume, &props, sizeof(props), &size);
	CHECK(!status || status == STATUS_BUFFER_OVERFLOW);
	CHECK(props.SectorSize && !(props.SectorSize & (props.SectorSize - 1)));
	CHECK(!FltGetVolumeName(objs->Volume, &str, &size));
	CHECK(str.Length == size && starts_with(str.Buffer, str.Length / sizeof(WCHAR), L"\\device\\"));

	status = FltAllocateContext(filter, FLT_INSTANCE_CONTEXT, sizeof(*context), NonPagedPool, (PFLT_CONTEXT *)&context);
	CHECK(!status);
	if (status)
		return STATUS_FLT_DO_NOT_ATTACH;
	/* the test attaches a second one by hand, and sometimes the first one again */
	status = FltGetInstanceInformation(objs->Instance, InstanceBasicInformation, info, sizeof(buffer), &size);
	CHECK(!status);
	context->number = !status && info->InstanceNameLength != 5 * sizeof(WCHAR);
	CHECK(context->number == 0 || (flags & FLTFL_INSTANCE_SETUP_MANUAL_ATTACHMENT));
	status = FltSetInstanceContext(objs->Instance, FLT_SET_CONTEXT_KEEP_IF_EXISTS, context, NULL);
	CHECK(!status);
	InterlockedIncrement((LONG *)&counts.contexts[0]);
	FltReleaseContext(context);
	InterlockedIncrement((LONG *)&counts.setups);
	InterlockedIncrement(&instances);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI query_teardown(const FLT_RELATED_OBJECTS *objs, FLT_INSTANCE_QUERY_TEARDOWN_FLAGS flags)
{
	return STATUS_SUCCESS;
}

static void NTAPI teardown_start(const FLT_RELATED_OBJECTS *objs, FLT_INSTANCE_TEARDOWN_FLAGS flags)
{
	release_queue();
	InterlockedIncrement((LONG *)&counts.teardown_starts);
}

static void NTAPI teardown_complete(const FLT_RELATED_OBJECTS *objs, FLT_INSTANCE_TEARDOWN_FLAGS flags)
{
	InterlockedIncrement((LONG *)&counts.teardowns);
	InterlockedDecrement(&instances);
}

/* A filter works with files itself, without being asked about that. */
/* what security software asks to find out about others and itself */
static void test_information(PFLT_VOLUME volume, PFLT_INSTANCE instance)
{
	union {
		FILTER_AGGREGATE_BASIC_INFORMATION filter;
		INSTANCE_FULL_INFORMATION instance;
		FILTER_VOLUME_BASIC_INFORMATION volume;
		WCHAR text[300];
	} info;
	ULONG size, i, found = 0;
	NTSTATUS status;

	CHECK(FltGetFilterInformation(filter, FilterAggregateBasicInformation, &info, 0, &size) == STATUS_BUFFER_TOO_SMALL);
	CHECK(size == sizeof(info.filter) + 2 * 6 * sizeof(WCHAR));
	CHECK(!FltGetFilterInformation(filter, FilterAggregateBasicInformation, &info, size, &size));
	CHECK(info.filter.Type.MiniFilter.FilterNameLength == 6 * sizeof(WCHAR));
	CHECK(info.filter.Type.MiniFilter.FilterAltitudeLength == 6 * sizeof(WCHAR));
	CHECK(info.text[info.filter.Type.MiniFilter.FilterAltitudeBufferOffset / sizeof(WCHAR)] == FLT_ALTITUDE[0]);

	for (i = 0; i < 100; i++) {
		status = FltEnumerateFilterInformation(i, FilterAggregateBasicInformation, &info, sizeof(info), &size);
		if (status)
			break;
		if (info.text[info.filter.Type.MiniFilter.FilterNameBufferOffset / sizeof(WCHAR)] == 'l')
			found++;
	}
	CHECK(status == STATUS_NO_MORE_ENTRIES && found == 1);

	CHECK(!FltGetInstanceInformation(instance, InstanceFullInformation, &info, sizeof(info), &size));
	CHECK(info.instance.FilterNameLength == 6 * sizeof(WCHAR) && info.instance.AltitudeLength == 6 * sizeof(WCHAR));
	CHECK(info.text[info.instance.FilterNameBufferOffset / sizeof(WCHAR)] == 'l');
	CHECK(info.text[info.instance.VolumeNameBufferOffset / sizeof(WCHAR)] == '\\');

	for (i = 0; !(status = FltEnumerateInstanceInformationByFilter(filter, i, InstanceFullInformation, &info,
								       sizeof(info), &size)); i++)
		CHECK(info.text[info.instance.FilterNameBufferOffset / sizeof(WCHAR)] == 'l');
	CHECK(status == STATUS_NO_MORE_ENTRIES && i >= 1);
	for (i = 0; !(status = FltEnumerateInstanceInformationByVolume(volume, i, InstanceFullInformation, &info,
								       sizeof(info), &size)); i++)
		;
	CHECK(status == STATUS_NO_MORE_ENTRIES && i >= 1);
	for (i = 0; !(status = FltEnumerateVolumeInformation(filter, i, FilterVolumeBasicInformation, &info,
							     sizeof(info), &size)); i++)
		CHECK(info.volume.FilterVolumeName[0] == '\\');
	CHECK(status == STATUS_NO_MORE_ENTRIES && i >= 1);
}

static void test_volume(PFLT_VOLUME volume, PFLT_INSTANCE instance)
{
	union {
		INSTANCE_FULL_INFORMATION instance;
		FILTER_VOLUME_BASIC_INFORMATION volume;
		FILE_FS_SIZE_INFORMATION size;
		WCHAR text[300];
	} info;
	WCHAR buffer[100];
	UNICODE_STRING name = { 0, sizeof(buffer), buffer };
	DEVICE_OBJECT *device;
	IO_STATUS_BLOCK io;
	ULONG size, i;
	NTSTATUS status;
	BOOLEAN flag;

	CHECK(!FltGetVolumeName(volume, &name, NULL));
	CHECK(FltGetVolumeInformation(volume, FilterVolumeBasicInformation, &info, 0, &size) == STATUS_BUFFER_TOO_SMALL);
	CHECK(!FltGetVolumeInformation(volume, FilterVolumeBasicInformation, &info, sizeof(info), &size));
	CHECK(info.volume.FilterVolumeNameLength == name.Length &&
	      RtlCompareMemory(info.volume.FilterVolumeName, name.Buffer, name.Length) == name.Length);

	for (i = 0; !(status = FltEnumerateInstanceInformationByVolumeName(&name, i, InstanceFullInformation, &info,
									   sizeof(info), &size)); i++)
		;
	CHECK(status == STATUS_NO_MORE_ENTRIES && i >= 1);
	status = FltGetDeviceObject(volume, &device);
	CHECK(!status);
	if (!status) {
		CHECK(!FltIsFltMgrVolumeDeviceObject(device));
		for (i = 0; !(status = FltEnumerateInstanceInformationByDeviceObject(device, i, InstanceFullInformation,
										     &info, sizeof(info), &size)); i++)
			;
		CHECK(status == STATUS_NO_MORE_ENTRIES && i >= 1);
		ObDereferenceObject(device);
	}
	flag = 2;
	CHECK(!FltIsVolumeSnapshot(volume, &flag) && !flag);
	flag = 2;
	CHECK(!FltIsVolumeSnapshot(instance, &flag) && !flag);
	CHECK(FltIsVolumeSnapshot(filter, &flag) == STATUS_INVALID_PARAMETER);
	CHECK(!FltQueryVolumeInformation(instance, &io, &info, sizeof(info), FileFsSizeInformation));
	CHECK(io.Information == sizeof(info.size) && info.size.BytesPerSector);
	CHECK(FltSetVolumeInformation(instance, &io, &info, sizeof(info.size), FileFsSizeInformation) != STATUS_SUCCESS);
	CHECK(!FltIsIoRedirectionAllowed(instance, instance, &flag));
}

/* a filter can be the server of a pipe */
static void test_pipes(PFLT_VOLUME volume)
{
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name;
	FILE_OBJECT *file;
	IO_STATUS_BLOCK io;
	LARGE_INTEGER timeout, offset;
	FILE_PIPE_LOCAL_INFORMATION local;
	FILE_MAILSLOT_QUERY_INFORMATION slot;
	HANDLE server, client;
	char buffer[10];

	timeout.QuadPart = -10000000;
	offset.QuadPart = 0;
	RtlInitUnicodeString(&name, L"\\Device\\NamedPipe\\lswflt");
	InitializeObjectAttributes(&attr, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
	CHECK(!FltCreateNamedPipeFile(filter, NULL, &server, &file, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &attr, &io,
				      FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_CREATE, FILE_SYNCHRONOUS_IO_NONALERT,
				      FILE_PIPE_MESSAGE_TYPE, FILE_PIPE_MESSAGE_MODE, FILE_PIPE_QUEUE_OPERATION, 3,
				      4096, 4096, &timeout, NULL));
	CHECK(file != NULL);
	if (file) {
		CHECK(!ZwQueryInformationFile(server, &io, &local, sizeof(local), FilePipeLocalInformation));
		CHECK(local.NamedPipeType == FILE_PIPE_MESSAGE_TYPE && local.MaximumInstances == 3);
		CHECK(!ZwOpenFile(&client, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &attr, &io, 0,
				  FILE_SYNCHRONOUS_IO_NONALERT));
		CHECK(!ZwWriteFile(client, NULL, NULL, NULL, &io, (void *)"pipe", 4, &offset, NULL));
		CHECK(!ZwReadFile(server, NULL, NULL, NULL, &io, buffer, sizeof(buffer), &offset, NULL) &&
		      io.Information == 4 && buffer[0] == 'p');
		ZwClose(client);
		ObDereferenceObject(file);
		ZwClose(server);
	}

	RtlInitUnicodeString(&name, L"\\Device\\Mailslot\\lswflt");
	CHECK(!FltCreateMailslotFile(filter, NULL, &server, &file, GENERIC_READ | SYNCHRONIZE, &attr, &io,
				     FILE_SYNCHRONOUS_IO_NONALERT, 0, 100, &timeout, NULL));
	CHECK(file != NULL);
	if (file) {
		CHECK(!ZwQueryInformationFile(server, &io, &slot, sizeof(slot), FileMailslotQueryInformation));
		CHECK(slot.MaximumMessageSize == 100 && !slot.MessagesAvailable);
		ObDereferenceObject(file);
		ZwClose(server);
	}
}

/* map a file for a virus scanner */
static void test_section(PFLT_INSTANCE instance, FILE_OBJECT *file)
{
	FLT_RELATED_CONTEXTS_EX related;
	FLT_RELATED_OBJECTS objs;
	LARGE_INTEGER size;
	ULONG *context, *found = NULL;
	OBJECT_ATTRIBUTES attr;
	HANDLE section = NULL;
	void *object = NULL;
	NTSTATUS status;

	CHECK(!FltRegisterForDataScan(instance));
	CHECK(FltGetSectionContext(instance, file, (PFLT_CONTEXT *)&found) == STATUS_NOT_FOUND);
	status = FltAllocateContext(filter, FLT_SECTION_CONTEXT, sizeof(*context), PagedPool, (PFLT_CONTEXT *)&context);
	CHECK(!status);
	if (status)
		return;
	*context = 77;
	InitializeObjectAttributes(&attr, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
	status = FltCreateSectionForDataScan(instance, file, context, SECTION_MAP_READ, &attr, NULL, PAGE_READONLY,
					     SEC_COMMIT, 0, &section, &object, &size);
	CHECK(!status);
	CHECK(size.QuadPart == 7 && section && object);
	CHECK(!FltGetSectionContext(instance, file, (PFLT_CONTEXT *)&found) && found == context);
	if (found)
		FltReleaseContext(found);
	memset(&objs, 0, sizeof(objs));
	objs.Size = sizeof(objs);
	*(PFLT_FILTER *)&objs.Filter = filter;
	*(PFLT_INSTANCE *)&objs.Instance = instance;
	*(FILE_OBJECT **)&objs.FileObject = file;
	CHECK(!FltGetContextsEx(&objs, FLT_SECTION_CONTEXT | FLT_INSTANCE_CONTEXT, sizeof(related), &related));
	CHECK(related.SectionContext == context && related.InstanceContext && !related.StreamContext);
	FltReleaseContextsEx(sizeof(related), &related);
	CHECK(!related.SectionContext && !related.InstanceContext);
	CHECK(!FltCloseSectionForDataScan(context));
	FltReleaseContext(context);
	CHECK(FltGetSectionContext(instance, file, (PFLT_CONTEXT *)&found) == STATUS_NOT_FOUND);
	if (object)
		ObDereferenceObject(object);
	if (section)
		ZwClose(section);
}

static void test_priorities(PFLT_INSTANCE instance, FILE_OBJECT *file)
{
	IO_PRIORITY_INFO info, old;
	FLT_CALLBACK_DATA *data;
	EX_PUSH_LOCK push_lock;
	OPLOCK oplock = NULL;
	KPRIORITY before;
	BOOLEAN flag;
	GUID id;

	CHECK(FltGetIoPriorityHintFromFileObject(file) == IoPriorityNormal);
	CHECK(!FltSetIoPriorityHintIntoFileObject(file, IoPriorityLow));
	CHECK(FltGetIoPriorityHintFromFileObject(file) == IoPriorityLow);
	CHECK(FltSetIoPriorityHintIntoFileObject(file, MaxIoPriorityTypes) == STATUS_INVALID_PARAMETER);
	info.Size = sizeof(info);
	CHECK(!FltRetrieveIoPriorityInfo(NULL, file, PsGetCurrentThread(), &info));
	CHECK(info.IoPriority == IoPriorityLow && info.ThreadPriority >= 1 && info.ThreadPriority <= 31);

	before = KeQueryPriorityThread(KeGetCurrentThread());
	info.ThreadPriority = 5;
	CHECK(!FltApplyPriorityInfoThread(&info, &old, PsGetCurrentThread()));
	CHECK(KeQueryPriorityThread(KeGetCurrentThread()) == 5);
	/* the first thread of a program has a little more than it was given */
	CHECK(old.ThreadPriority == (ULONG)before || old.ThreadPriority + 1 == (ULONG)before);
	CHECK(!FltApplyPriorityInfoThread(&old, NULL, PsGetCurrentThread()));
	CHECK(KeQueryPriorityThread(KeGetCurrentThread()) == (KPRIORITY)old.ThreadPriority);

	CHECK(!FltAllocateCallbackData(instance, file, &data));
	data->Iopb->MajorFunction = IRP_MJ_READ;
	CHECK(FltGetIoPriorityHint(data) == IoPriorityLow);
	CHECK(FltGetActivityIdCallbackData(data, &id) == STATUS_NOT_FOUND);
	CHECK(FltRequestFileInfoOnCreateCompletion(filter, data, QoCFileStatInformation) == STATUS_INVALID_PARAMETER_2);
	CHECK(!FltIsIoCanceled(data));
	FltInitializeOplock(&oplock);
	CHECK(FltCheckOplock(&oplock, data, NULL, NULL, NULL) == FLT_PREOP_SUCCESS_NO_CALLBACK);
	CHECK(FltOplockIsFastIoPossible(&oplock) && !FltCurrentBatchOplock(&oplock));
	CHECK(FltOplockKeysEqual(file, file) && !FltOplockKeysEqual(file, NULL));
	data->Iopb->MajorFunction = IRP_MJ_FILE_SYSTEM_CONTROL;
	data->Iopb->Parameters.FileSystemControl.Common.FsControlCode = FSCTL_REQUEST_BATCH_OPLOCK;
	CHECK(FltOplockFsctrl(&oplock, data, 1) == FLT_PREOP_COMPLETE &&
	      data->IoStatus.Status == STATUS_OPLOCK_NOT_GRANTED);
	FltUninitializeOplock(&oplock);
	CHECK(!FltIsIoRedirectionAllowedForOperation(data, instance, &flag, NULL));
	FltFreeCallbackData(data);

	FltInitializePushLock(&push_lock);
	FltAcquirePushLockSharedEx(&push_lock, 0);
	FltReleasePushLockEx(&push_lock, 0);
	FltAcquirePushLockExclusiveEx(&push_lock, 0);
	FltReleasePushLockEx(&push_lock, 0);
	FltDeletePushLock(&push_lock);
}

static NTSTATUS kernel_io(const WCHAR *dir)
{
	static const char text[] = "written by the filter";
	PFLT_INSTANCE *list = NULL;
	PFLT_INSTANCE instance = NULL;
	PFLT_VOLUME volume = NULL;
	DEVICE_OBJECT *disk = NULL;
	UNICODE_STRING str, drive;
	OBJECT_ATTRIBUTES attr;
	IO_STATUS_BLOCK io;
	FILE_STANDARD_INFORMATION std;
	FILE_END_OF_FILE_INFORMATION eof;
	FILE_DISPOSITION_INFORMATION disposition;
	FILE_OBJECT *file = NULL;
	LARGE_INTEGER offset;
	WCHAR *path;
	char buffer[64];
	HANDLE handle;
	ULONG count = 0, size, len = 0, before = entry_count;
	NTSTATUS status;
	BOOLEAN flag;

	path = ExAllocatePoolWithTag(PagedPool, 1024, TAG);
	if (!path)
		return STATUS_INSUFFICIENT_RESOURCES;
	while (dir[len] && len < 400) {
		path[len] = dir[len];
		len++;
	}
	memcpy(path + len, L"\\kernel.txt", sizeof(L"\\kernel.txt"));
	RtlInitUnicodeString(&str, path);
	/* the drive, for a short while */
	str.Length = 6 * sizeof(WCHAR);
	CHECK(!FltGetVolumeFromName(filter, &str, &volume) && volume);
	str.Length = (len + 11) * sizeof(WCHAR);
	if (!volume)
		goto done;

	/* from the volume to its drive letter */
	CHECK(!FltGetDiskDeviceObject(volume, &disk) && disk);
	if (disk) {
		status = IoVolumeDeviceToDosName(disk, &drive);
		CHECK(!status);
		if (!status) {
			CHECK(drive.Length == 2 * sizeof(WCHAR) && drive.Buffer[0] == path[4] && drive.Buffer[1] == ':');
			ExFreePool(drive.Buffer);
		}
		ObDereferenceObject(disk);
	}

	status = FltEnumerateInstances(volume, filter, NULL, 0, &count);
	CHECK(status == STATUS_BUFFER_TOO_SMALL && count >= 1);
	list = ExAllocatePoolWithTag(PagedPool, count * sizeof(*list), TAG);
	CHECK(!FltEnumerateInstances(volume, filter, list, count, &count));
	instance = list[0];
	while (count > 1)
		FltObjectDereference(list[--count]);
	test_information(volume, instance);
	test_volume(volume, instance);
	test_pipes(volume);
	FltObjectDereference(volume);

	InitializeObjectAttributes(&attr, &str, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
	status = FltCreateFileEx(filter, instance, &handle, &file, GENERIC_READ | GENERIC_WRITE | DELETE | SYNCHRONIZE, &attr, &io,
				 NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
				 FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0, IO_IGNORE_SHARE_ACCESS_CHECK);
	CHECK(!status);
	CHECK(io.Information == FILE_CREATED);
	if (status)
		goto done;
	CHECK(file && file->Type == 5 /* IO_TYPE_FILE */);

	offset.QuadPart = 100;
	size = 0;
	CHECK(!FltWriteFile(instance, file, &offset, sizeof(text), (void *)text, 0, &size, NULL, NULL));
	CHECK(size == sizeof(text));
	CHECK(!FltQueryInformationFile(instance, file, &std, sizeof(std), FileStandardInformation, &size));
	CHECK(size == sizeof(std));
	CHECK(std.EndOfFile.QuadPart == 100 + sizeof(text) && !std.Directory && std.NumberOfLinks == 1);
	size = 0;
	memset(buffer, 1, sizeof(buffer));
	CHECK(!FltReadFile(instance, file, &offset, sizeof(buffer), buffer, 0, &size, NULL, NULL));
	CHECK(size == sizeof(text) && RtlCompareMemory(buffer, text, size) == size && buffer[size] == 1);
	eof.EndOfFile.QuadPart = 7;
	CHECK(!FltSetInformationFile(instance, file, &eof, sizeof(eof), FileEndOfFileInformation));
	CHECK(!FltQueryInformationFile(instance, file, &std, sizeof(std), FileStandardInformation, NULL));
	CHECK(std.EndOfFile.QuadPart == 7);
	CHECK(FltReadFile(instance, file, &offset, sizeof(buffer), buffer, 0, &size, NULL, NULL) == STATUS_END_OF_FILE);
	CHECK(!FltFlushBuffers(instance, file));
	CHECK(!FltFlushBuffers2(instance, file, FLT_FLUSH_TYPE_NO_SYNC, NULL));
	CHECK(!FltIsDirectory(file, instance, &flag) && !flag);
	test_section(instance, file);
	test_priorities(instance, file);
	CHECK(!FltQueryInformationByName(filter, instance, &attr, &io, &std, sizeof(std), FileStandardInformation, NULL));
	CHECK(std.EndOfFile.QuadPart == 7);
	CHECK(FltMupGetProviderInfoFromFileObject(instance, file, 2, buffer, &size) != STATUS_SUCCESS);
	disposition.DeleteFile = TRUE;
	CHECK(!FltSetInformationFile(instance, file, &disposition, sizeof(disposition), FileDispositionInformation));
	ObDereferenceObject(file);
	CHECK(!FltClose(handle));
	CHECK(FltCreateFile(filter, instance, &handle, GENERIC_READ | SYNCHRONIZE, &attr, &io, NULL, 0, 7, FILE_OPEN,
			    FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0, 0) == STATUS_OBJECT_NAME_NOT_FOUND);
	CHECK(entry_count == before);
done:
	if (instance)
		FltObjectDereference(instance);
	if (list)
		ExFreePoolWithTag(list, TAG);
	ExFreePoolWithTag(path, TAG);
	return STATUS_SUCCESS;
}

static void NTAPI io_done(PFLT_CALLBACK_DATA data, PFLT_CONTEXT context)
{
	CHECK(!data->IoStatus.Status && data->IoStatus.Information == 5);
	FltFreeCallbackData(data);
	KeSetEvent((KEVENT *)context, 0, FALSE);
}

/* what a filter does itself is seen only by the instances below the one that it does it for; filter.c looks who has */
static NTSTATUS generated_io(const WCHAR *dir, ULONG number)
{
	static const char text[] = "0123456789";
	PFLT_INSTANCE *list, instance = NULL;
	PFLT_VOLUME volume;
	UNICODE_STRING str, pattern;
	OBJECT_ATTRIBUTES attr;
	IO_STATUS_BLOCK io;
	FILE_STANDARD_INFORMATION std;
	FILE_DISPOSITION_INFORMATION disposition = { TRUE };
	FLT_CALLBACK_DATA *data;
	FILE_OBJECT *file = NULL;
	LARGE_INTEGER offset, timeout;
	ULONG count = 0, size, len = 0, i, inverted;
	struct instance_context *context;
	NTSTATUS status;
	HANDLE handle;
	KEVENT event;
	WCHAR *path;
	union {
		char text[64];
		FILE_NAMES_INFORMATION names;
	} buffer;

	path = ExAllocatePoolWithTag(PagedPool, 1024, TAG);
	list = ExAllocatePoolWithTag(PagedPool, 40 * sizeof(*list), TAG);
	CHECK(path && list);
	while (dir[len] && len < 400) {
		path[len] = dir[len];
		len++;
	}
	memcpy(path + len, L"\\generated.txt", sizeof(L"\\generated.txt"));
	RtlInitUnicodeString(&str, path);
	str.Length = 6 * sizeof(WCHAR);
	CHECK(!FltGetVolumeFromName(filter, &str, &volume));
	str.Length = (len + 14) * sizeof(WCHAR);
	CHECK(!FltEnumerateInstances(volume, filter, list, 40, &count));
	FltObjectDereference(volume);
	for (i = 0; i < count; i++) {
		if (!FltGetInstanceContext(list[i], (PFLT_CONTEXT *)&context)) {
			if (context->number == number)
				instance = list[i];
			FltReleaseContext(context);
		}
	}

	/* without an instance, everybody sees it */
	InitializeObjectAttributes(&attr, &str, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
	status = FltCreateFileEx(filter, instance, &handle, &file, GENERIC_READ | GENERIC_WRITE | DELETE | SYNCHRONIZE, &attr, &io,
				 NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
				 FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0, 0);
	CHECK(!status && io.Information == FILE_CREATED && file);
	if (status)
		goto done;
	if (!instance)
		instance = list[0];

	offset.QuadPart = 0;
	CHECK(!FltWriteFile(instance, file, &offset, 10, (void *)text, 0, &size, NULL, NULL) && size == 10);
	CHECK(!FltReadFile(instance, file, &offset, 7, buffer.text, 0, &size, NULL, NULL) && size == 7 && buffer.text[6] == '6');
	CHECK(!FltQueryInformationFile(instance, file, &std, sizeof(std), FileStandardInformation, NULL));
	CHECK(std.EndOfFile.QuadPart == 10);
	CHECK(!FltFlushBuffers(instance, file));

	/* the first instance answers it if it sees it; the file system doesn't know it */
	inverted = 0x12345678;
	status = FltFsControlFile(instance, file, FSCTL_LSW_INVERT, &inverted, sizeof(inverted), &inverted, sizeof(inverted), &size);
	CHECK(status ? inverted == 0x12345678 : inverted == ~0x12345678);

	/* the same with a callback */
	KeInitializeEvent(&event, NotificationEvent, FALSE);
	timeout.QuadPart = -10 * 10000000LL;
	offset.QuadPart = 5;
	CHECK(!FltReadFile(instance, file, &offset, 20, buffer.text, 0, &size, NULL, NULL) && size == 5);
	CHECK(!FltAllocateCallbackData(instance, file, &data));
	data->Iopb->MajorFunction = IRP_MJ_READ;
	data->Iopb->Parameters.Read.Length = 5;
	data->Iopb->Parameters.Read.ByteOffset.QuadPart = 5;
	data->Iopb->Parameters.Read.ReadBuffer = buffer.text;
	buffer.text[0] = 0;
	FltPerformSynchronousIo(data);
	CHECK(!data->IoStatus.Status && data->IoStatus.Information == 5 && buffer.text[0] == '5');
	FltReuseCallbackData(data);
	data->Iopb->MajorFunction = IRP_MJ_READ;
	data->Iopb->Parameters.Read.Length = 5;
	data->Iopb->Parameters.Read.ByteOffset.QuadPart = 5;
	data->Iopb->Parameters.Read.ReadBuffer = buffer.text;
	buffer.text[0] = 0;
	CHECK(NT_SUCCESS(FltPerformAsynchronousIo(data, io_done, &event)));
	CHECK(!KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, &timeout) && buffer.text[0] == '5');

	CHECK(!FltSetInformationFile(instance, file, &disposition, sizeof(disposition), FileDispositionInformation));
	ObDereferenceObject(file);
	CHECK(!FltClose(handle));

	/* its directory */
	str.Length = len * sizeof(WCHAR);
	status = FltCreateFileEx(filter, number < 2 ? instance : NULL, &handle, &file, FILE_LIST_DIRECTORY | SYNCHRONIZE, &attr, &io,
				 NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
				 FILE_SYNCHRONOUS_IO_NONALERT | FILE_DIRECTORY_FILE, NULL, 0, 0);
	CHECK(!status && file);
	if (status)
		goto done;
	RtlInitUnicodeString(&pattern, L"target.txt");
	CHECK(!FltQueryDirectoryFile(instance, file, &buffer, sizeof(buffer), FileNamesInformation, TRUE, &pattern, TRUE, &size));
	CHECK(buffer.names.FileNameLength == pattern.Length);
	CHECK(FltQueryDirectoryFile(instance, file, &buffer, sizeof(buffer), FileNamesInformation, TRUE, NULL, FALSE, &size) ==
	      STATUS_NO_MORE_FILES);
	ObDereferenceObject(file);
	CHECK(!FltClose(handle));

	/* The second instance says that it's another file, unless it asks itself */
	memcpy(path + len, L"\\below.txt", sizeof(L"\\below.txt"));
	str.Length = (len + 10) * sizeof(WCHAR);
	status = FltCreateFileEx(filter, number < 2 ? instance : NULL, &handle, &file, GENERIC_READ | SYNCHRONIZE, &attr, &io,
				 NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
				 FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0, 0);
	CHECK(!status);
	if (!status) {
		offset.QuadPart = 0;
		CHECK(!FltReadFile(instance, file, &offset, 20, buffer.text, 0, &size, NULL, NULL));
		if (number == 1)
			CHECK(size == 12 && !memcmp(buffer.text, "not this one", 12));
		else
			CHECK(size == 6 && !memcmp(buffer.text, "target", 6));
		ObDereferenceObject(file);
		CHECK(!FltClose(handle));
	}

	/* the second instance answers this, and has to work with the memory of the first one */
	memcpy(path + len, L"\\late.txt", sizeof(L"\\late.txt"));
	str.Length = (len + 9) * sizeof(WCHAR);
	status = number < 2 ? FltCreateFileEx(filter, instance, &handle, &file, GENERIC_READ | SYNCHRONIZE, &attr, &io, NULL, 0,
					      FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0, 0) : 0;
	CHECK(!status);
	if (!status && number < 2) {
		offset.QuadPart = 0;
		status = FltReadFile(instance, file, &offset, 20, buffer.text, 0, &size, NULL, NULL);
		CHECK(!status);
		if (number == 1)
			CHECK(size == 10 && !memcmp(buffer.text, text, 10));
		else
			CHECK(size == 20 && (UCHAR)buffer.text[19] == VIRTUAL_BYTE(19));
		ObDereferenceObject(file);
		CHECK(!FltClose(handle));
	}
done:
	while (count)
		FltObjectDereference(list[--count]);
	ExFreePoolWithTag(list, TAG);
	ExFreePoolWithTag(path, TAG);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI port_connect(PFLT_PORT port, void *cookie, void *context, ULONG size, void **connection)
{
	struct connect *connect = context;

	CHECK(cookie == &client_port);
	if (size != sizeof(*connect) || connect->magic != CONNECT_MAGIC)
		return STATUS_INVALID_PARAMETER;
	CHECK(PsGetCurrentProcessId() == ULongToHandle(connect->pid));
	client_pid = PsGetCurrentProcessId();
	client_port = port;
	*connection = &client_pid;
	return STATUS_SUCCESS;
}

static void NTAPI port_disconnect(void *connection)
{
	InterlockedIncrement((LONG *)&counts.disconnects);
	client_pid = 0;
	FltCloseClientPort(filter, &client_port);
}

static NTSTATUS answer(void *output, ULONG size, ULONG *ret, const void *data, ULONG len)
{
	if (size < len)
		return STATUS_BUFFER_TOO_SMALL;
	memcpy(output, data, len);
	*ret = len;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI port_message(void *connection, void *input, ULONG in_size, void *output, ULONG out_size, ULONG *ret)
{
	struct command *command = input;
	struct entry *copy;
	ULONG count;
	NTSTATUS status;
	KIRQL irql;

	CHECK(connection == &client_pid);
	*ret = 0;
	if (in_size != sizeof(*command))
		return STATUS_INVALID_PARAMETER;
	watched = command->watched;
	switch (command->code) {
	case CMD_REPORT:
		return answer(output, out_size, ret, report, sizeof(*report));
	case CMD_COUNTS:
		return answer(output, out_size, ret, &counts, sizeof(counts));
	case CMD_LOG:
		/* the memory of the program isn't available with a spin lock */
		copy = ExAllocatePoolWithTag(NonPagedPool, MAX_ENTRIES * sizeof(*copy), TAG);
		if (!copy)
			return STATUS_INSUFFICIENT_RESOURCES;
		KeAcquireSpinLock(&lock, &irql);
		count = entry_count;
		memcpy(copy, entries, count * sizeof(*copy));
		entry_count = 0;
		KeReleaseSpinLock(&lock, irql);
		status = answer(output, out_size, ret, copy, count * sizeof(*copy));
		ExFreePoolWithTag(copy, TAG);
		return status;
	case CMD_KERNEL_IO:
		return kernel_io(command->path);
	case CMD_RELEASE:
		release_queue();
		return STATUS_SUCCESS;
	case CMD_GENERATED:
		return generated_io(command->path, command->param);
	default:
		return STATUS_ACCESS_DENIED;
	}
}

static NTSTATUS NTAPI unload(FLT_FILTER_UNLOAD_FLAGS flags)
{
	FltCloseCommunicationPort(server_port);
	FltUnregisterFilter(filter);
	FltFreeFileLock(locks);
	ExDeleteResourceLite(&slow_lock);
	ExFreePoolWithTag(entries, TAG);
	ExFreePoolWithTag(report, TAG);
	return STATUS_SUCCESS;
}

static const FLT_REGISTRATION registration = {
	.Size = sizeof(registration),
	.Version = FLT_REGISTRATION_VERSION,
	.ContextRegistration = contexts,
	.OperationRegistration = operations,
	.FilterUnloadCallback = unload,
	.InstanceSetupCallback = instance_setup,
	.InstanceQueryTeardownCallback = query_teardown,
	.InstanceTeardownStartCallback = teardown_start,
	.InstanceTeardownCompleteCallback = teardown_complete,
};

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	PSECURITY_DESCRIPTOR sd;
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING str;
	NTSTATUS status;

	KeInitializeSpinLock(&lock);
	ExInitializeResourceLite(&slow_lock);
	RtlInitUnicodeString(&str, L"IoReplaceFileObjectName");
	replace_name = (replace_name_fn)MmGetSystemRoutineAddress(&str);
	report = ExAllocatePoolWithTag(NonPagedPool, sizeof(*report), TAG);
	entries = ExAllocatePoolWithTag(NonPagedPool, MAX_ENTRIES * sizeof(*entries), TAG);
	locks = FltAllocateFileLock(lock_done, unlocked);
	if (!report || !entries || !replace_name || !locks)
		return STATUS_INSUFFICIENT_RESOURCES;
	memset(report, 0, sizeof(*report));
	KeInitializeEvent(&never, NotificationEvent, FALSE);
	KeInitializeSpinLock(&queue_lock);
	InitializeListHead(&queued);

	status = FltRegisterFilter(driver, &registration, &filter);
	if (status)
		return status;
	FltCbdqInitialize(NULL, &queue, queue_insert, queue_remove, queue_peek, queue_acquire, queue_release, queue_canceled);
	status = FltBuildDefaultSecurityDescriptor(&sd, FLT_PORT_ALL_ACCESS);
	if (!status) {
		RtlInitUnicodeString(&str, FLT_PORT_NAME);
		InitializeObjectAttributes(&attr, &str, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, sd);
		status = FltCreateCommunicationPort(filter, &server_port, &attr, &client_port, port_connect, port_disconnect,
						    port_message, 1);
		FltFreeSecurityDescriptor(sd);
	}
	if (!status) {
		status = FltStartFiltering(filter);
		if (status)
			FltCloseCommunicationPort(server_port);
	}
	if (status)
		FltUnregisterFilter(filter);
	return status;
}
