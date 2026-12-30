// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A kernel driver that does what drivers commonly do, for driver.c to look at
 * from outside.  It uses documented interfaces only, and gets those that are
 * newer than the import library from MmGetSystemRoutineAddress, as drivers do.
 */
#include <ntifs.h>
#include <ntddk.h>
#include "testdrv.h"

#define TAG 'tswl'

typedef NTSTATUS (NTAPI *copy_fn)(PEPROCESS, void *, PEPROCESS, void *, SIZE_T, KPROCESSOR_MODE, SIZE_T *);
typedef void *(NTAPI *process_ptr_fn)(PEPROCESS);
typedef char *(NTAPI *process_name_fn)(PEPROCESS);
typedef void *(NTAPI *alloc2_fn)(ULONGLONG, SIZE_T, ULONG);
typedef void (NTAPI *stack_attach_fn)(PEPROCESS, void *);

/*
 * ntoskrnl exports these as variables of the type POBJECT_TYPE.  mingw declares
 * them as imported pointers to that, which is one level too many.
 */
#define process_type ((POBJECT_TYPE)PsProcessType)
#define thread_type  ((POBJECT_TYPE)PsThreadType)
#define file_type    ((POBJECT_TYPE)IoFileObjectType)

static DEVICE_OBJECT *device;
static UNICODE_STRING device_name, link_name;
static struct report *report;

static void *routine(const WCHAR *name)
{
	UNICODE_STRING str;

	RtlInitUnicodeString(&str, name);
	return MmGetSystemRoutineAddress(&str);
}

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

/* ---- the driver checks its surroundings ---- */

static KEVENT done;
static KDPC dpc;
static KTIMER timer;
static LONG dpc_calls;
static KIRQL dpc_irql;

static void NTAPI dpc_routine(KDPC *d, void *context, void *arg1, void *arg2)
{
	dpc_irql = KeGetCurrentIrql();
	InterlockedIncrement(&dpc_calls);
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
}

static void NTAPI work_routine(DEVICE_OBJECT *dev, void *context)
{
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
}

static void NTAPI thread_routine(void *context)
{
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
	PsTerminateSystemThread(STATUS_SUCCESS);
}

static void test_memory(void)
{
	alloc2_fn alloc2 = (alloc2_fn)routine(L"ExAllocatePool2");
	NPAGED_LOOKASIDE_LIST list;
	ULONG *p, i;
	MDL *mdl;
	void *map;

	p = ExAllocatePoolWithTag(NonPagedPool, 8192, TAG);
	CHECK(p);
	for (i = 0; i < 2048; i++)
		p[i] = i;
	mdl = IoAllocateMdl(p, 8192, FALSE, FALSE, NULL);
	CHECK(mdl);
	MmBuildMdlForNonPagedPool(mdl);
	CHECK(MmGetMdlByteCount(mdl) == 8192);
	map = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
	CHECK(map && ((ULONG *)map)[2047] == 2047);
	IoFreeMdl(mdl);
	CHECK(MmIsAddressValid(p));
	ExFreePoolWithTag(p, TAG);
	CHECK(!MmIsAddressValid(NULL));

	CHECK(alloc2);
	if (alloc2) {
		/* zeroed, unlike the older ones */
		p = alloc2(0x40 /* POOL_FLAG_NON_PAGED */, 4096, TAG);
		CHECK(p && !p[0] && !p[1023]);
		if (p)
			ExFreePool(p);
	}
	ExInitializeNPagedLookasideList(&list, NULL, NULL, 0, 64, TAG, 0);
	p = ExAllocateFromNPagedLookasideList(&list);
	CHECK(p);
	ExFreeToNPagedLookasideList(&list, p);
	ExDeleteNPagedLookasideList(&list);
}

static void test_irql(void)
{
	KSPIN_LOCK lock;
	KIRQL old, old2;

	CHECK(KeGetCurrentIrql() == PASSIVE_LEVEL);
	KeInitializeSpinLock(&lock);
	KeAcquireSpinLock(&lock, &old);
	CHECK(old == PASSIVE_LEVEL);
	CHECK(KeGetCurrentIrql() == DISPATCH_LEVEL);
	KeReleaseSpinLock(&lock, old);
	CHECK(KeGetCurrentIrql() == PASSIVE_LEVEL);
	KeRaiseIrql(APC_LEVEL, &old);
	CHECK(old == PASSIVE_LEVEL && KeGetCurrentIrql() == APC_LEVEL);
	KeRaiseIrql(DISPATCH_LEVEL, &old2);
	CHECK(old2 == APC_LEVEL && KeGetCurrentIrql() == DISPATCH_LEVEL);
	KeLowerIrql(old);
	CHECK(KeGetCurrentIrql() == PASSIVE_LEVEL);
	KeEnterCriticalRegion();
	CHECK(KeAreApcsDisabled());
	KeLeaveCriticalRegion();
	CHECK(!KeAreApcsDisabled());
}

static void test_threads(void)
{
	LARGE_INTEGER due, timeout;
	PIO_WORKITEM item;
	HANDLE handle;
	void *thread;

	timeout.QuadPart = -10 * 10000000ll;
	KeInitializeEvent(&done, SynchronizationEvent, FALSE);
	due.QuadPart = -1;
	CHECK(KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, &due) == STATUS_TIMEOUT);

	dpc_calls = 0;
	KeInitializeDpc(&dpc, dpc_routine, &done);
	CHECK(KeInsertQueueDpc(&dpc, NULL, NULL));
	CHECK(!KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, &timeout));
	CHECK(dpc_calls == 1);
	CHECK(dpc_irql == DISPATCH_LEVEL);

	KeInitializeTimer(&timer);
	due.QuadPart = -10000;
	CHECK(!KeSetTimer(&timer, due, &dpc));
	CHECK(!KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, &timeout));
	CHECK(dpc_calls == 2);

	item = IoAllocateWorkItem(device);
	CHECK(item);
	IoQueueWorkItem(item, work_routine, DelayedWorkQueue, &done);
	CHECK(!KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, &timeout));
	IoFreeWorkItem(item);

	CHECK(!PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL, thread_routine, &done));
	CHECK(!KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, &timeout));
	CHECK(!ObReferenceObjectByHandle(handle, SYNCHRONIZE, thread_type, KernelMode, &thread, NULL));
	CHECK(!KeWaitForSingleObject(thread, Executive, KernelMode, FALSE, &timeout));
	ObDereferenceObject(thread);
	ZwClose(handle);
}

static void test_locks(void)
{
	EX_RUNDOWN_REF rundown;
	FAST_MUTEX mutex;
	ERESOURCE resource;

	ExInitializeFastMutex(&mutex);
	ExAcquireFastMutex(&mutex);
	CHECK(!ExTryToAcquireFastMutex(&mutex));
	ExReleaseFastMutex(&mutex);

	CHECK(!ExInitializeResourceLite(&resource));
	KeEnterCriticalRegion();
	CHECK(ExAcquireResourceExclusiveLite(&resource, TRUE));
	CHECK(ExIsResourceAcquiredExclusiveLite(&resource));
	ExReleaseResourceLite(&resource);
	KeLeaveCriticalRegion();
	ExDeleteResourceLite(&resource);

	ExInitializeRundownProtection(&rundown);
	CHECK(ExAcquireRundownProtection(&rundown));
	ExReleaseRundownProtection(&rundown);
	ExWaitForRundownProtectionRelease(&rundown);
	CHECK(!ExAcquireRundownProtection(&rundown));
	ExReInitializeRundownProtection(&rundown);
	CHECK(ExAcquireRundownProtection(&rundown));
	ExReleaseRundownProtection(&rundown);
}

static void test_system(void)
{
	static const WCHAR path[] = L"\\SystemRoot\\system32\\ntdll.dll";
	RTL_OSVERSIONINFOW version = { sizeof(version) };
	LARGE_INTEGER time, ticks;
	OBJECT_ATTRIBUTES attr;
	IO_STATUS_BLOCK io;
	UNICODE_STRING name;
	FILE_STANDARD_INFORMATION info;
	HANDLE file;
	char mz[2];

	CHECK(!RtlGetVersion(&version) && version.dwMajorVersion >= 6);
	KeQuerySystemTime(&time);
	CHECK(time.QuadPart);
	KeQueryTickCount(&ticks);
	CHECK(KeQueryTimeIncrement() > 0);
	CHECK(KeQueryActiveProcessors());
	CHECK(KeNumberProcessors >= 1 && KeNumberProcessors <= 64);
	/* user space ends below the driver, on Windows anyway; here it must be sane */
	CHECK((ULONG_PTR)MmHighestUserAddress > 0x7ffd0000);
	CHECK(PsInitialSystemProcess);
	CHECK(PsGetCurrentProcessId());

	RtlInitUnicodeString(&name, path);
	InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	io.Status = ZwCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &attr, &io, NULL, FILE_ATTRIBUTE_NORMAL,
				 FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
	CHECK(!io.Status);
	if (io.Status)
		return;
	CHECK(!ZwQueryInformationFile(file, &io, &info, sizeof(info), FileStandardInformation));
	CHECK(info.EndOfFile.QuadPart > 10000);
	CHECK(!ZwReadFile(file, NULL, NULL, NULL, &io, mz, 2, NULL, NULL) && mz[0] == 'M' && mz[1] == 'Z');
	ZwClose(file);
}

/* ---- functions that are not in the import library ---- */

#define FN(ret, name, args) ret (NTAPI *p##name) args = (ret (NTAPI *) args)routine(L"" #name)

struct avl_table {
	struct avl_links {
		struct avl_links *parent, *left, *right;
		CHAR balance;
		UCHAR reserved[3];
	} root;
	void *ordered;
	ULONG which, count, depth;
	void *restart;
	ULONG delete_count;
	void *compare, *allocate, *free, *context;
};

static LONG avl_allocated;

static ULONG NTAPI avl_compare(struct avl_table *table, void *a, void *b)
{
	ULONG x = *(ULONG *)a, y = *(ULONG *)b;

	return x < y ? 0 : x > y ? 1 : 2;
}

static void *NTAPI avl_allocate(struct avl_table *table, ULONG size)
{
	avl_allocated++;
	return ExAllocatePoolWithTag(PagedPool, size, TAG);
}

static void NTAPI avl_free(struct avl_table *table, void *p)
{
	avl_allocated--;
	ExFreePoolWithTag(p, TAG);
}

/* the height of a tree, or -1 if it isn't a proper one */
static LONG avl_height(struct avl_links *node)
{
	LONG left, right;

	if (!node)
		return 0;
	if ((node->left && node->left->parent != node) || (node->right && node->right->parent != node))
		return -1;
	left = avl_height(node->left);
	right = avl_height(node->right);
	if (left < 0 || right < 0 || right - left != node->balance || right - left > 1 || left - right > 1)
		return -1;
	return 1 + (left > right ? left : right);
}

static void test_avl(void)
{
	FN(void, RtlInitializeGenericTableAvl, (struct avl_table *, void *, void *, void *, void *));
	FN(ULONG *, RtlInsertElementGenericTableAvl, (struct avl_table *, void *, ULONG, BOOLEAN *));
	FN(BOOLEAN, RtlDeleteElementGenericTableAvl, (struct avl_table *, void *));
	FN(ULONG *, RtlLookupElementGenericTableAvl, (struct avl_table *, void *));
	FN(ULONG *, RtlEnumerateGenericTableAvl, (struct avl_table *, BOOLEAN));
	FN(ULONG *, RtlGetElementGenericTableAvl, (struct avl_table *, ULONG));
	FN(BOOLEAN, RtlIsGenericTableEmptyAvl, (struct avl_table *));
	struct avl_table table;
	ULONG i, value, *p, bad = 0, n, last, seed = 1;
	BOOLEAN added;

	CHECK(pRtlInitializeGenericTableAvl && pRtlInsertElementGenericTableAvl && pRtlDeleteElementGenericTableAvl &&
	      pRtlLookupElementGenericTableAvl && pRtlEnumerateGenericTableAvl && pRtlGetElementGenericTableAvl &&
	      pRtlIsGenericTableEmptyAvl);
	if (report->failures)
		return;
	pRtlInitializeGenericTableAvl(&table, avl_compare, avl_allocate, avl_free, NULL);
	CHECK(pRtlIsGenericTableEmptyAvl(&table));
	CHECK(!pRtlEnumerateGenericTableAvl(&table, TRUE));

	/* 7919 is prime, so this gives every number below 1024 once */
	for (i = 0; i < 1024; i++) {
		value = i * 7919 % 1024;
		added = FALSE;
		p = pRtlInsertElementGenericTableAvl(&table, &value, sizeof(value), &added);
		if (!p || *p != value || !added || avl_height(table.root.right) != (LONG)table.depth)
			bad++;
	}
	CHECK(!bad);
	CHECK(table.count == 1024 && avl_allocated == 1024);
	CHECK(table.depth >= 11 && table.depth <= 14);
	value = 5;
	added = TRUE;
	p = pRtlInsertElementGenericTableAvl(&table, &value, sizeof(value), &added);
	CHECK(p && *p == 5 && !added);
	CHECK((p = pRtlGetElementGenericTableAvl(&table, 700)) && *p == 700);
	CHECK((p = pRtlGetElementGenericTableAvl(&table, 690)) && *p == 690);
	CHECK((p = pRtlGetElementGenericTableAvl(&table, 3)) && *p == 3);
	CHECK(!pRtlGetElementGenericTableAvl(&table, 1024));

	for (i = 0; i < 700; i++) {
		seed = seed * 1103515245 + 12345;
		value = seed / 65536 % 1024;
		added = pRtlLookupElementGenericTableAvl(&table, &value) != NULL;
		if (pRtlDeleteElementGenericTableAvl(&table, &value) != added || pRtlLookupElementGenericTableAvl(&table, &value) ||
		    avl_height(table.root.right) != (LONG)table.depth)
			bad++;
	}
	CHECK(!bad);
	CHECK((LONG)table.count == avl_allocated && table.count > 300 && table.count < 1024);

	/* in order, also when elements go meanwhile */
	n = 0;
	last = 0;
	for (p = pRtlEnumerateGenericTableAvl(&table, TRUE); p; p = pRtlEnumerateGenericTableAvl(&table, FALSE)) {
		if (n++ && *p <= last)
			bad++;
		last = *p;
		pRtlDeleteElementGenericTableAvl(&table, p);
	}
	CHECK(!bad && n > 300);
	CHECK(pRtlIsGenericTableEmptyAvl(&table) && !avl_allocated && !table.depth);
}

typedef LONG EX_SPIN_LOCK;

static LONG shared_value;
static EX_SPIN_LOCK rw_lock;

static void NTAPI rw_thread(void *context)
{
	FN(KIRQL, ExAcquireSpinLockExclusive, (EX_SPIN_LOCK *));
	FN(void, ExReleaseSpinLockExclusive, (EX_SPIN_LOCK *, KIRQL));
	KIRQL irql;
	ULONG i;

	for (i = 0; i < 20000; i++) {
		irql = pExAcquireSpinLockExclusive(&rw_lock);
		*(volatile LONG *)&shared_value = shared_value + 1;
		pExReleaseSpinLockExclusive(&rw_lock, irql);
	}
	PsTerminateSystemThread(STATUS_SUCCESS);
}

static void test_push_locks(void)
{
	FN(void, ExAcquirePushLockExclusiveEx, (EX_PUSH_LOCK *, ULONG));
	FN(void, ExAcquirePushLockSharedEx, (EX_PUSH_LOCK *, ULONG));
	FN(void, ExReleasePushLockExclusiveEx, (EX_PUSH_LOCK *, ULONG));
	FN(void, ExReleasePushLockSharedEx, (EX_PUSH_LOCK *, ULONG));
	FN(void, ExReleasePushLockEx, (EX_PUSH_LOCK *, ULONG));
	EX_PUSH_LOCK lock = 0;
	int i;

	CHECK(pExAcquirePushLockExclusiveEx && pExAcquirePushLockSharedEx && pExReleasePushLockExclusiveEx &&
	      pExReleasePushLockSharedEx && pExReleasePushLockEx);
	if (!pExAcquirePushLockExclusiveEx || !pExAcquirePushLockSharedEx || !pExReleasePushLockExclusiveEx ||
	    !pExReleasePushLockSharedEx || !pExReleasePushLockEx)
		return;
	/* this hangs if something isn't released */
	for (i = 0; i < 3; i++) {
		pExAcquirePushLockExclusiveEx(&lock, 0);
		CHECK(lock != 0);
		pExReleasePushLockExclusiveEx(&lock, 0);
		CHECK(!lock);
		pExAcquirePushLockSharedEx(&lock, 0);
		pExAcquirePushLockSharedEx(&lock, 0);
		pExReleasePushLockSharedEx(&lock, 0);
		CHECK(lock != 0);
		pExReleasePushLockEx(&lock, 0);
		CHECK(!lock);
		pExAcquirePushLockExclusiveEx(&lock, 0);
		pExReleasePushLockEx(&lock, 0);
		CHECK(!lock);
	}
}

static void test_newer_locks(void)
{
	FN(KIRQL, ExAcquireSpinLockShared, (EX_SPIN_LOCK *));
	FN(void, ExReleaseSpinLockShared, (EX_SPIN_LOCK *, KIRQL));
	FN(ULONG, ExTryConvertSharedSpinLockExclusive, (EX_SPIN_LOCK *));
	FN(void, ExReleaseSpinLockExclusive, (EX_SPIN_LOCK *, KIRQL));
	FN(ULONG, KeRemoveQueueEx, (KQUEUE *, KPROCESSOR_MODE, BOOLEAN, LARGE_INTEGER *, LIST_ENTRY **, ULONG));
	LARGE_INTEGER zero;
	LIST_ENTRY entries[3], *removed[4];
	HANDLE threads[3];
	void *thread;
	KQUEUE queue;
	KIRQL irql;
	ULONG i;

	CHECK(pExAcquireSpinLockShared && pExReleaseSpinLockShared && pExTryConvertSharedSpinLockExclusive &&
	      pExReleaseSpinLockExclusive && pKeRemoveQueueEx);
	if (!pExAcquireSpinLockShared || !pExReleaseSpinLockShared || !pExTryConvertSharedSpinLockExclusive ||
	    !pExReleaseSpinLockExclusive || !pKeRemoveQueueEx)
		return;

	irql = pExAcquireSpinLockShared(&rw_lock);
	CHECK(irql == PASSIVE_LEVEL && KeGetCurrentIrql() == DISPATCH_LEVEL);
	pExAcquireSpinLockShared(&rw_lock);
	CHECK(!pExTryConvertSharedSpinLockExclusive(&rw_lock));
	pExReleaseSpinLockShared(&rw_lock, DISPATCH_LEVEL);
	CHECK(pExTryConvertSharedSpinLockExclusive(&rw_lock));
	pExReleaseSpinLockExclusive(&rw_lock, irql);
	CHECK(!rw_lock && KeGetCurrentIrql() == PASSIVE_LEVEL);

	shared_value = 0;
	for (i = 0; i < 3; i++)
		if (PsCreateSystemThread(&threads[i], THREAD_ALL_ACCESS, NULL, NULL, NULL, rw_thread, NULL))
			threads[i] = NULL;
	for (i = 0; i < 3; i++) {
		if (!threads[i])
			continue;
		if (!ObReferenceObjectByHandle(threads[i], SYNCHRONIZE, thread_type, KernelMode, &thread, NULL)) {
			KeWaitForSingleObject(thread, Executive, KernelMode, FALSE, NULL);
			ObDereferenceObject(thread);
		}
		ZwClose(threads[i]);
	}
	CHECK(shared_value == 60000);

	KeInitializeQueue(&queue, 0);
	zero.QuadPart = 0;
	/* the status takes the place of the first entry */
	removed[0] = NULL;
	CHECK(pKeRemoveQueueEx(&queue, KernelMode, FALSE, &zero, removed, 4) == 1);
	CHECK((LONG_PTR)removed[0] == STATUS_TIMEOUT);
	for (i = 0; i < 3; i++)
		KeInsertQueue(&queue, &entries[i]);
	CHECK(pKeRemoveQueueEx(&queue, KernelMode, FALSE, &zero, removed, 2) == 2);
	CHECK(removed[0] == &entries[0] && removed[1] == &entries[1]);
	CHECK(pKeRemoveQueueEx(&queue, KernelMode, FALSE, &zero, removed, 4) == 1 && removed[0] == &entries[2]);
	KeRundownQueue(&queue);
}

static LONG ex_calls, ex_deleted;
static KEVENT ex_event;

static void NTAPI ex_timer_routine(void *ex_timer, void *context)
{
	if (KeGetCurrentIrql() == DISPATCH_LEVEL)
		InterlockedIncrement(&ex_calls);
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
}

static void NTAPI ex_timer_deleted(void *context)
{
	InterlockedIncrement(&ex_deleted);
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
}

static void NTAPI work_routine_ex(void *object, void *context, PIO_WORKITEM item)
{
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
}

static void test_newer_timers(void)
{
	FN(void *, ExAllocateTimer, (void *, void *, ULONG));
	FN(BOOLEAN, ExSetTimer, (void *, LONGLONG, LONGLONG, void *));
	FN(BOOLEAN, ExDeleteTimer, (void *, BOOLEAN, BOOLEAN, void *));
	FN(ULONG, IoSizeofWorkItem, (void));
	FN(void, IoInitializeWorkItem, (void *, PIO_WORKITEM));
	FN(void, IoUninitializeWorkItem, (PIO_WORKITEM));
	FN(void, IoQueueWorkItemEx, (PIO_WORKITEM, void *, WORK_QUEUE_TYPE, void *));
	struct {
		ULONG version, reserved;
		void *callback, *context;
	} params = { 0, 0, ex_timer_deleted, &ex_event };
	LARGE_INTEGER timeout;
	PIO_WORKITEM item;
	void *t;
	ULONG i;

	timeout.QuadPart = -10 * 10000000ll;
	KeInitializeEvent(&ex_event, SynchronizationEvent, FALSE);
	ex_calls = ex_deleted = 0;

	CHECK(pExAllocateTimer && pExSetTimer && pExDeleteTimer);
	if (pExAllocateTimer && pExSetTimer && pExDeleteTimer) {
		CHECK((t = pExAllocateTimer(ex_timer_routine, &ex_event, 0)));
		CHECK(!pExSetTimer(t, -10000, 10000, NULL));
		for (i = 0; i < 3; i++)
			CHECK(!KeWaitForSingleObject(&ex_event, Executive, KernelMode, FALSE, &timeout));
		CHECK(pExDeleteTimer(t, TRUE, TRUE, NULL));
		CHECK(ex_calls >= 3 && !ex_deleted);

		/* one that goes after it has expired */
		KeClearEvent(&ex_event);
		ex_calls = 0;
		CHECK((t = pExAllocateTimer(ex_timer_routine, &ex_event, 8)));
		pExSetTimer(t, -20 * 10000, 0, NULL);
		CHECK(!pExDeleteTimer(t, FALSE, FALSE, &params));
		for (i = 0; i < 2 && !ex_deleted; i++)
			CHECK(!KeWaitForSingleObject(&ex_event, Executive, KernelMode, FALSE, &timeout));
		CHECK(ex_calls == 1 && ex_deleted == 1);
	}

	KeClearEvent(&ex_event);
	CHECK(pIoSizeofWorkItem && pIoInitializeWorkItem && pIoUninitializeWorkItem && pIoQueueWorkItemEx);
	if (!pIoSizeofWorkItem || !pIoInitializeWorkItem || !pIoUninitializeWorkItem || !pIoQueueWorkItemEx)
		return;
	CHECK((item = ExAllocatePoolWithTag(NonPagedPool, pIoSizeofWorkItem(), TAG)));
	pIoInitializeWorkItem(device, item);
	pIoQueueWorkItemEx(item, work_routine_ex, DelayedWorkQueue, &ex_event);
	CHECK(!KeWaitForSingleObject(&ex_event, Executive, KernelMode, FALSE, &timeout));
	pIoUninitializeWorkItem(item);
	ExFreePoolWithTag(item, TAG);
}

struct module_info {
	HANDLE section;
	void *mapped_base, *base;
	ULONG size, flags;
	USHORT load_index, init_index, load_count, name_offset;
	char name[256];
};

struct module_list {
	ULONG count;
	struct module_info modules[1];
};

static int same_name(const char *a, const char *b)
{
	while (*a && (*a | 32) == (*b | 32))
		a++, b++;
	return !*a && !*b;
}

static struct {
	int count;
	ULONG id, level;
	char text[600];
	USHORT len;
} printed;

static void NTAPI print_callback(STRING *output, ULONG id, ULONG level)
{
	USHORT i;

	/* other drivers print, too */
	if (output->Length < 8 || RtlCompareMemory(output->Buffer, "lswtest:", 8) != 8)
		return;
	printed.count++;
	printed.id = id;
	printed.level = level;
	printed.len = output->Length;
	for (i = 0; i < output->Length && i < sizeof(printed.text) - 1; i++)
		printed.text[i] = output->Buffer[i];
	printed.text[i] = 0;
}

static int was_printed(const char *text, ULONG id, ULONG level)
{
	int ok = printed.count == 1 && printed.id == id && printed.level == level && !strcmp(printed.text, text);

	printed.count = 0;
	return ok;
}

/* what DebugView does to get the messages of drivers */
static void test_debug_print(void)
{
	FN(NTSTATUS, DbgSetDebugPrintCallback, (void *, BOOLEAN));
	FN(NTSTATUS, DbgQueryDebugFilterState, (ULONG, ULONG));
	FN(NTSTATUS, DbgSetDebugFilterState, (ULONG, ULONG, BOOLEAN));
	static char text[701];
	KSPIN_LOCK lock;
	KIRQL irql;
	int i, old;

	CHECK(pDbgSetDebugPrintCallback && pDbgQueryDebugFilterState && pDbgSetDebugFilterState);
	if (!pDbgSetDebugPrintCallback || !pDbgQueryDebugFilterState || !pDbgSetDebugFilterState)
		return;

	CHECK(!pDbgSetDebugPrintCallback(print_callback, TRUE));
	DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "lswtest: %d %s %ws\n", 42, "text", L"wide");
	CHECK(was_printed("lswtest: 42 text wide\n", DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL));

	/* all but errors has to be enabled; DbgPrint is for information */
	old = pDbgQueryDebugFilterState(DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL);
	CHECK(old == TRUE || old == FALSE);
	CHECK(!pDbgSetDebugFilterState(DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL, FALSE));
	CHECK(pDbgQueryDebugFilterState(DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL) == FALSE);
	CHECK(pDbgQueryDebugFilterState(DPFLTR_DEFAULT_ID, DPFLTR_MASK | 1 << DPFLTR_INFO_LEVEL) == FALSE);
	CHECK(pDbgQueryDebugFilterState(DPFLTR_DEFAULT_ID, DPFLTR_ERROR_LEVEL) == TRUE);
	DbgPrint("lswtest: hidden\n");
	CHECK(!printed.count);
	CHECK(!pDbgSetDebugFilterState(DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL, TRUE));
	CHECK(pDbgQueryDebugFilterState(DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL) == TRUE);
	DbgPrint("lswtest: %s", "shown");
	CHECK(was_printed("lswtest: shown", DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL));
	pDbgSetDebugFilterState(DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL, old);

	/* also while a lock is held */
	KeInitializeSpinLock(&lock);
	KeAcquireSpinLock(&lock, &irql);
	DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "lswtest: locked");
	KeReleaseSpinLock(&lock, irql);
	CHECK(was_printed("lswtest: locked", DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL));

	/* long messages are cut */
	for (i = 0; i < 700; i++)
		text[i] = 'x';
	DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "lswtest: %s", text);
	CHECK(printed.count == 1 && printed.len > 500 && printed.len <= 512);
	printed.count = 0;

	CHECK(!pDbgSetDebugPrintCallback(print_callback, FALSE));
	DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "lswtest: without a callback\n");
	CHECK(!printed.count);
	CHECK(pDbgSetDebugPrintCallback(print_callback, FALSE));
}

/* find a function in the way that drivers do when they don't trust MmGetSystemRoutineAddress */
static void *find_export(char *base, const char *name)
{
	/* offsets, because the kernel headers don't have these structures */
	ULONG *exp = (void *)(base + *(ULONG *)(base + *(ULONG *)(base + 0x3c) + (sizeof(void *) == 8 ? 0x88 : 0x78)));
	ULONG count = exp[6], *funcs = (void *)(base + exp[7]), *names = (void *)(base + exp[8]), i;
	USHORT *ordinals = (void *)(base + exp[9]);

	for (i = 0; i < count; i++)
		if (same_name(base + names[i], name))
			return base + funcs[ordinals[i]];
	return NULL;
}

static void test_modules(void)
{
	FN(NTSTATUS, ZwQuerySystemInformation, (ULONG, void *, ULONG, ULONG *));
	LIST_ENTRY *head = routine(L"PsLoadedModuleList"), *entry;
	void *self = device->DriverObject->DriverSection, *base = NULL;
	struct module_list *list;
	ULONG size = 0, i, found = 0;
	NTSTATUS status;

	CHECK(head && !IsListEmpty(head));
	for (entry = head ? head->Flink : NULL; entry && entry != head; entry = entry->Flink)
		if (entry == self)
			found++;
	CHECK(found == 1);

	status = pZwQuerySystemInformation(11 /* SystemModuleInformation */, NULL, 0, &size);
	CHECK(status == STATUS_INFO_LENGTH_MISMATCH && size > sizeof(struct module_info));
	if (!size || !(list = ExAllocatePoolWithTag(PagedPool, size, TAG)))
		return;
	CHECK(!pZwQuerySystemInformation(11, list, size, &size));
	found = 0;
	for (i = 0; i < list->count; i++) {
		struct module_info *m = &list->modules[i];

		if (same_name(m->name + m->name_offset, "ntoskrnl.exe"))
			base = m->base;
		if (m->base == device->DriverObject->DriverStart && m->size == device->DriverObject->DriverSize)
			found++;
	}
	CHECK(found == 1);
	CHECK(base == list->modules[0].base);
	ExFreePoolWithTag(list, TAG);
	CHECK(base && *(USHORT *)base == 0x5a4d);
	if (base)
		CHECK(find_export(base, "ObReferenceObjectByHandle") == routine(L"ObReferenceObjectByHandle"));
}

static ULONG power_setting = 99;

static NTSTATUS NTAPI power_callback(const GUID *setting, void *value, ULONG size, void *context)
{
	if (size == sizeof(ULONG) && context == &power_setting)
		power_setting = *(ULONG *)value;
	return STATUS_SUCCESS;
}

static void test_newer_system(void)
{
	static const GUID acdc = { 0x5d3e9a59, 0xe9d5, 0x4b00, { 0xa6, 0xbd, 0xff, 0x34, 0xff, 0x51, 0x65, 0x48 } };
	FN(NTSTATUS, MmCopyMemory, (void *, LARGE_INTEGER, SIZE_T, ULONG, SIZE_T *));
	FN(NTSTATUS, RtlUnicodeStringToUTF8String, (STRING *, UNICODE_STRING *, BOOLEAN));
	FN(void, RtlFreeUTF8String, (STRING *));
	FN(NTSTATUS, EtwRegister, (const GUID *, void *, void *, ULONGLONG *));
	FN(BOOLEAN, EtwProviderEnabled, (ULONGLONG, UCHAR, ULONGLONG));
	FN(NTSTATUS, EtwUnregister, (ULONGLONG));
	FN(NTSTATUS, PoRegisterPowerSettingCallback, (void *, const GUID *, void *, void *, void **));
	FN(NTSTATUS, PoUnregisterPowerSettingCallback, (void *));
	FN(NTSTATUS, KeGetProcessorNumberFromIndex, (ULONG, PROCESSOR_NUMBER *));
	FN(ULONG, KeGetProcessorIndexFromNumber, (PROCESSOR_NUMBER *));
	FN(NTSTATUS, SeCreateClientSecurity, (PETHREAD, SECURITY_QUALITY_OF_SERVICE *, BOOLEAN, void *));
	FN(NTSTATUS, SeImpersonateClientEx, (void *, PETHREAD));
	FN(NTSTATUS, IoEnumerateDeviceObjectList, (DRIVER_OBJECT *, DEVICE_OBJECT **, ULONG, ULONG *));
	static WCHAR text[] = L"\x20ac uro";
	SECURITY_QUALITY_OF_SERVICE qos = { sizeof(qos), SecurityImpersonation, SECURITY_STATIC_TRACKING, FALSE };
	struct {
		SECURITY_QUALITY_OF_SERVICE qos;
		void *token;
		ULONG_PTR more[16];
	} client;
	ULONGLONG before, after, handle = 0;
	DEVICE_OBJECT *devices[4];
	PROCESSOR_NUMBER number;
	LARGE_INTEGER delay, address;
	UNICODE_STRING str;
	STRING utf8 = { 0 };
	ULONG value = 1234, copy = 0, count = 0;
	void *power = NULL;
	SIZE_T size = 0;

	/* in units of 100 ns */
	before = KeQueryInterruptTime();
	delay.QuadPart = -100 * 10000;
	KeDelayExecutionThread(KernelMode, FALSE, &delay);
	after = KeQueryInterruptTime();
	CHECK(after - before > 80 * 10000 && after - before < 60 * 10000000ull);

	CHECK(pMmCopyMemory);
	if (pMmCopyMemory) {
		address.QuadPart = (ULONG_PTR)&value;
		CHECK(!pMmCopyMemory(&copy, address, sizeof(copy), 2 /* virtual */, &size) && copy == 1234 && size == 4);
		address.QuadPart = 0x1000;
		size = 99;
		CHECK(pMmCopyMemory(&copy, address, sizeof(copy), 2, &size) && !size);
		address = MmGetPhysicalAddress(&value);
		copy = 0;
		CHECK(!pMmCopyMemory(&copy, address, sizeof(copy), 1 /* physical */, &size) && copy == 1234 && size == 4);
	}

	CHECK(pRtlUnicodeStringToUTF8String && pRtlFreeUTF8String);
	if (pRtlUnicodeStringToUTF8String && pRtlFreeUTF8String) {
		RtlInitUnicodeString(&str, text);
		CHECK(!pRtlUnicodeStringToUTF8String(&utf8, &str, TRUE));
		CHECK(utf8.Length == 7 && RtlCompareMemory(utf8.Buffer, "\xe2\x82\xac uro", 8) == 8);
		pRtlFreeUTF8String(&utf8);
	}

	CHECK(pEtwRegister && !pEtwRegister(&acdc, NULL, NULL, &handle) && handle);
	CHECK(pEtwProviderEnabled && !pEtwProviderEnabled(handle, 5, 0));
	CHECK(pEtwUnregister && !pEtwUnregister(handle));

	CHECK(pPoRegisterPowerSettingCallback && pPoUnregisterPowerSettingCallback);
	if (pPoRegisterPowerSettingCallback && pPoUnregisterPowerSettingCallback) {
		CHECK(!pPoRegisterPowerSettingCallback(NULL, &acdc, power_callback, &power_setting, &power) && power);
		CHECK(power_setting <= 2);
		CHECK(!pPoUnregisterPowerSettingCallback(power));
	}

	CHECK(pKeGetProcessorNumberFromIndex && !pKeGetProcessorNumberFromIndex(0, &number) && !number.Group);
	CHECK(pKeGetProcessorIndexFromNumber && !pKeGetProcessorIndexFromNumber(&number));
	CHECK(pKeGetProcessorNumberFromIndex && pKeGetProcessorNumberFromIndex(1000, &number) == STATUS_INVALID_PARAMETER);

	CHECK(pSeCreateClientSecurity && !pSeCreateClientSecurity(PsGetCurrentThread(), &qos, FALSE, &client));
	CHECK(!PsIsThreadTerminating(PsGetCurrentThread()));
	CHECK(pSeImpersonateClientEx && !pSeImpersonateClientEx(&client, NULL));
	PsRevertToSelf();
	ObDereferenceObject(client.token);

	CHECK(pIoEnumerateDeviceObjectList);
	if (pIoEnumerateDeviceObjectList) {
		CHECK(pIoEnumerateDeviceObjectList(device->DriverObject, NULL, 0, &count) == STATUS_BUFFER_TOO_SMALL && count);
		CHECK(!pIoEnumerateDeviceObjectList(device->DriverObject, devices, sizeof(devices), &count));
		for (value = 0; value < count; value++)
			ObDereferenceObject(devices[value]);
	}
}

/* ---- functions that file systems, filters and security programs use ---- */

static NTSTATUS remove_dots(const WCHAR *path, WCHAR *out, ULONG size)
{
	FN(NTSTATUS, FsRtlRemoveDotsFromPath, (WCHAR *, USHORT, USHORT *));
	USHORT len = 0, new_len = 0xfff;
	NTSTATUS status;

	while (path[len])
		len++;
	RtlZeroMemory(out, size);
	RtlCopyMemory(out, path, len * sizeof(WCHAR));
	status = pFsRtlRemoveDotsFromPath(out, len * sizeof(WCHAR), &new_len);
	if (!status)
		out[new_len / sizeof(WCHAR)] = 0;
	return status;
}

static BOOLEAN same_text(const WCHAR *a, const WCHAR *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

struct file_context {
	LIST_ENTRY links;
	void *owner, *instance;
	void (NTAPI *free)(void *);
};

static LONG freed_contexts;

static void NTAPI free_file_context(void *context)
{
	InterlockedIncrement(&freed_contexts);
}

static void test_files(void)
{
	FN(void *, FsRtlRemoveDotsFromPath, (void));
	FN(NTSTATUS, FsRtlInsertPerFileContext, (void **, struct file_context *));
	FN(void *, FsRtlLookupPerFileContext, (void **, void *, void *));
	FN(void *, FsRtlRemovePerFileContext, (void **, void *, void *));
	FN(void, FsRtlTeardownPerFileContexts, (void **));
	FN(NTSTATUS, FsRtlInsertPerFileObjectContext, (FILE_OBJECT *, struct file_context *));
	FN(void *, FsRtlLookupPerFileObjectContext, (FILE_OBJECT *, void *, void *));
	FN(void *, FsRtlRemovePerFileObjectContext, (FILE_OBJECT *, void *, void *));
	FN(NTSTATUS, FsRtlCancellableWaitForSingleObject, (void *, LARGE_INTEGER *, IRP *));
	FN(NTSTATUS, FsRtlCreateSectionForDataScan, (HANDLE *, void **, LARGE_INTEGER *, FILE_OBJECT *, ACCESS_MASK,
						     OBJECT_ATTRIBUTES *, LARGE_INTEGER *, ULONG, ULONG, ULONG));
	FN(NTSTATUS, FsRtlQueryInformationFile, (FILE_OBJECT *, void *, ULONG, FILE_INFORMATION_CLASS, ULONG *));
	FN(BOOLEAN, IoFastQueryNetworkAttributes, (OBJECT_ATTRIBUTES *, ACCESS_MASK, ULONG, IO_STATUS_BLOCK *, void *));
	FN(NTSTATUS, IoSetFileObjectIgnoreSharing, (FILE_OBJECT *));
	FN(BOOLEAN, IoIsFileObjectIgnoringSharing, (FILE_OBJECT *));
	FN(NTSTATUS, IoSetFileOrigin, (FILE_OBJECT *, BOOLEAN));
	FN(BOOLEAN, IoIsFileOriginRemote, (FILE_OBJECT *));
	FN(NTSTATUS, IoSetInformation, (FILE_OBJECT *, FILE_INFORMATION_CLASS, ULONG, void *));
	FN(NTSTATUS, IoCheckQuerySetFileInformation, (ULONG, ULONG, BOOLEAN));
	FN(NTSTATUS, IoCheckFunctionAccess, (ACCESS_MASK, UCHAR, UCHAR, ULONG, void *, void *));
	FN(NTSTATUS, IoCheckDesiredAccess, (ACCESS_MASK *, ACCESS_MASK));
	FN(NTSTATUS, MmMapViewInSystemSpaceEx, (void *, void **, SIZE_T *, LARGE_INTEGER *, ULONG_PTR));
	static const struct { const WCHAR *path, *result; } paths[] = {
		{ L"\\a\\b\\c.txt", L"\\a\\b\\c.txt" },
		{ L"\\a\\.\\b", L"\\a\\b" },
		{ L"\\a\\..\\b", L"\\b" },
		{ L"\\a\\b\\..\\..\\c", L"\\c" },
		{ L"\\a..b\\.c\\d.", L"\\a..b\\.c\\d." },
		{ L"\\..\\b", NULL },
		{ L"\\a\\..\\..\\b", NULL },
	};
	struct file_context a = { .owner = &a, .free = free_file_context }, b = { .owner = &a, .instance = &b, .free = free_file_context };
	FILE_STANDARD_INFORMATION standard;
	FILE_NETWORK_OPEN_INFORMATION network;
	FILE_DISPOSITION_INFORMATION disposition = { TRUE };
	LARGE_INTEGER timeout, size, offset;
	static char data[8192];
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name;
	IO_STATUS_BLOCK io;
	FILE_OBJECT *file = NULL;
	HANDLE handle = NULL, section = NULL;
	void *list = NULL, *object = NULL, *view = NULL;
	ACCESS_MASK access;
	WCHAR buffer[64];
	ULONG i, ret;
	SIZE_T view_size;
	KEVENT event;
	NTSTATUS status;
	IRP *irp;

	CHECK(pFsRtlRemoveDotsFromPath);
	for (i = 0; i < RTL_NUMBER_OF(paths) && pFsRtlRemoveDotsFromPath; i++) {
		status = remove_dots(paths[i].path, buffer, sizeof(buffer));
		if (paths[i].result)
			CHECK(!status && same_text(buffer, paths[i].result));
		else
			CHECK(status == STATUS_IO_REPARSE_DATA_INVALID);
	}

	CHECK(pFsRtlInsertPerFileContext && pFsRtlLookupPerFileContext && pFsRtlRemovePerFileContext &&
	      pFsRtlTeardownPerFileContexts);
	if (pFsRtlTeardownPerFileContexts) {
		CHECK(!pFsRtlLookupPerFileContext(&list, &a, NULL));
		CHECK(!pFsRtlInsertPerFileContext(&list, &a) && list);
		CHECK(!pFsRtlInsertPerFileContext(&list, &b));
		CHECK(pFsRtlLookupPerFileContext(&list, &a, &b) == &b);
		CHECK(pFsRtlLookupPerFileContext(&list, &a, NULL) == &b);
		CHECK(!pFsRtlLookupPerFileContext(&list, &b, NULL));
		CHECK(pFsRtlRemovePerFileContext(&list, &a, &b) == &b);
		CHECK(pFsRtlLookupPerFileContext(&list, &a, NULL) == &a);
		CHECK(!pFsRtlInsertPerFileContext(&list, &b));
		pFsRtlTeardownPerFileContexts(&list);
		CHECK(freed_contexts == 2 && !list);
	}

	/* waiting for something until a request is cancelled */
	KeInitializeEvent(&event, NotificationEvent, FALSE);
	irp = IoAllocateIrp(1, FALSE);
	CHECK(irp && pFsRtlCancellableWaitForSingleObject);
	if (irp && pFsRtlCancellableWaitForSingleObject) {
		timeout.QuadPart = -30 * 10000;
		CHECK(pFsRtlCancellableWaitForSingleObject(&event, &timeout, irp) == STATUS_TIMEOUT);
		irp->Cancel = TRUE;
		CHECK(pFsRtlCancellableWaitForSingleObject(&event, NULL, irp) == STATUS_CANCELLED);
		irp->Cancel = FALSE;
		KeSetEvent(&event, 0, FALSE);
		CHECK(!pFsRtlCancellableWaitForSingleObject(&event, NULL, irp));
		CHECK(!pFsRtlCancellableWaitForSingleObject(&event, NULL, NULL));
	}
	if (irp)
		IoFreeIrp(irp);

	RtlInitUnicodeString(&name, L"\\??\\C:\\windows\\temp\\testdrv.tmp");
	InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	CHECK(!ZwCreateFile(&handle, GENERIC_READ | GENERIC_WRITE | DELETE | SYNCHRONIZE, &attr, &io, NULL, 0,
			    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OVERWRITE_IF,
			    FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0));
	if (!handle)
		return;
	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 7 + i / 256;
	CHECK(!ZwWriteFile(handle, NULL, NULL, NULL, &io, data, sizeof(data), NULL, NULL));
	CHECK(!ObReferenceObjectByHandle(handle, 0, file_type, KernelMode, (void **)&file, NULL));

	CHECK(pFsRtlInsertPerFileObjectContext && pFsRtlLookupPerFileObjectContext && pFsRtlRemovePerFileObjectContext);
	if (file && pFsRtlRemovePerFileObjectContext) {
		CHECK(!pFsRtlLookupPerFileObjectContext(file, &a, NULL));
		CHECK(!pFsRtlInsertPerFileObjectContext(file, &a));
		CHECK(pFsRtlLookupPerFileObjectContext(file, &a, NULL) == &a);
		CHECK(pFsRtlRemovePerFileObjectContext(file, &a, NULL) == &a);
		CHECK(!pFsRtlLookupPerFileObjectContext(file, &a, NULL));
	}

	CHECK(pFsRtlQueryInformationFile && !pFsRtlQueryInformationFile(file, &standard, sizeof(standard),
									FileStandardInformation, &ret));
	CHECK(standard.EndOfFile.QuadPart == sizeof(data) && ret == sizeof(standard));
	CHECK(pIoFastQueryNetworkAttributes && pIoFastQueryNetworkAttributes(&attr, FILE_READ_ATTRIBUTES, 0, &io, &network));
	CHECK(!io.Status && network.EndOfFile.QuadPart == sizeof(data));

	CHECK(pFsRtlCreateSectionForDataScan);
	if (pFsRtlCreateSectionForDataScan) {
		InitializeObjectAttributes(&attr, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
		status = pFsRtlCreateSectionForDataScan(&section, &object, &size, file, SECTION_MAP_READ | SECTION_QUERY,
							&attr, NULL, PAGE_READONLY, SEC_COMMIT, 0);
		CHECK(!status && size.QuadPart == sizeof(data));
		if (!status) {
			view_size = 0;
			offset.QuadPart = 0;
			CHECK(pMmMapViewInSystemSpaceEx);
			if (pMmMapViewInSystemSpaceEx && !pMmMapViewInSystemSpaceEx(object, &view, &view_size, &offset, 0)) {
				CHECK(view_size >= sizeof(data));
				CHECK(RtlCompareMemory(view, data, sizeof(data)) == sizeof(data));
				CHECK(!MmUnmapViewInSystemSpace(view));
			} else
				CHECK(!"MmMapViewInSystemSpaceEx");
			ObDereferenceObject(object);
			ZwClose(section);
		}
	}

	CHECK(pIoIsFileObjectIgnoringSharing && !pIoIsFileObjectIgnoringSharing(file));
	CHECK(pIoSetFileObjectIgnoreSharing && !pIoSetFileObjectIgnoreSharing(file));
	CHECK(pIoIsFileObjectIgnoringSharing && pIoIsFileObjectIgnoringSharing(file));
	CHECK(pIoIsFileOriginRemote && !pIoIsFileOriginRemote(file));
	CHECK(pIoSetFileOrigin && !pIoSetFileOrigin(file, TRUE) && pIoIsFileOriginRemote(file));
	CHECK(pIoSetFileOrigin && !pIoSetFileOrigin(file, FALSE) && !pIoIsFileOriginRemote(file));

	CHECK(pIoSetInformation && !pIoSetInformation(file, FileDispositionInformation, sizeof(disposition), &disposition));
	ObDereferenceObject(file);
	ZwClose(handle);
	InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	CHECK(ZwOpenFile(&handle, SYNCHRONIZE, &attr, &io, FILE_SHARE_READ, 0) == STATUS_OBJECT_NAME_NOT_FOUND);

	/* what a program may ask for */
	CHECK(pIoCheckQuerySetFileInformation);
	if (pIoCheckQuerySetFileInformation) {
		CHECK(!pIoCheckQuerySetFileInformation(FileBasicInformation, sizeof(FILE_BASIC_INFORMATION), TRUE));
		CHECK(pIoCheckQuerySetFileInformation(FileBasicInformation, 8, FALSE) == STATUS_INFO_LENGTH_MISMATCH);
		CHECK(pIoCheckQuerySetFileInformation(FileStandardInformation, 64, TRUE) == STATUS_INVALID_INFO_CLASS);
		CHECK(pIoCheckQuerySetFileInformation(9999, 64, FALSE) == STATUS_INVALID_INFO_CLASS);
	}
	CHECK(pIoCheckFunctionAccess && !pIoCheckFunctionAccess(FILE_READ_DATA, IRP_MJ_READ, 0, 0, NULL, NULL));
	CHECK(pIoCheckFunctionAccess && pIoCheckFunctionAccess(FILE_READ_DATA, IRP_MJ_WRITE, 0, 0, NULL, NULL) == STATUS_ACCESS_DENIED);
	access = GENERIC_READ;
	CHECK(pIoCheckDesiredAccess && !pIoCheckDesiredAccess(&access, FILE_GENERIC_READ) && access == FILE_GENERIC_READ);
	access = GENERIC_WRITE;
	CHECK(pIoCheckDesiredAccess && pIoCheckDesiredAccess(&access, FILE_GENERIC_READ) == STATUS_ACCESS_DENIED);
}

static LONG silo_cleanups;

static void NTAPI silo_cleanup(void *context)
{
	InterlockedIncrement(&silo_cleanups);
}

static void NTAPI owned_thread(void *context)
{
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
	/* returning ends the thread */
}

/* a filter for a device of another process stays when the file is closed that it was found with */
static void test_foreign_device(void)
{
	UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\Nsi");
	DEVICE_OBJECT *foreign, *above, *lower;
	FILE_OBJECT *file;
	void *blocks[128];
	NTSTATUS status;
	int i, round;

	for (round = 0; round < 2; round++) {
		status = IoGetDeviceObjectPointer(&name, FILE_READ_ATTRIBUTES, &file, &foreign);
		CHECK(!status);
		if (status)
			return;
		CHECK(!IoCreateDevice(device->DriverObject, 0, NULL, foreign->DeviceType, 0, FALSE, &above));
		lower = IoAttachDeviceToDeviceStack(above, foreign);
		CHECK(lower == foreign);
		if (round)
			ObReferenceObject(foreign);
		ObDereferenceObject(file);
		for (i = 0; i < ARRAYSIZE(blocks); i++) {
			blocks[i] = ExAllocatePoolWithTag(NonPagedPool, 256 + i * 16, 'tseT');
			if (blocks[i])
				RtlFillMemory(blocks[i], 256 + i * 16, 0xcc);
		}
		CHECK(foreign->Type == IO_TYPE_DEVICE && foreign->AttachedDevice == above);
		CHECK(IoGetAttachedDevice(foreign) == above);
		for (i = 0; i < ARRAYSIZE(blocks); i++)
			if (blocks[i])
				ExFreePoolWithTag(blocks[i], 'tseT');
		if (foreign->AttachedDevice == above)
			IoDetachDevice(foreign);
		if (round) {
			CHECK(foreign->Type == IO_TYPE_DEVICE && !foreign->AttachedDevice);
			ObDereferenceObject(foreign);
		}
		IoDeleteDevice(above);
	}
}

static void test_newest_system(void)
{
	FN(NTSTATUS, MmAdvanceMdl, (MDL *, ULONG));
	FN(void *, MmAllocateMappingAddress, (SIZE_T, ULONG));
	FN(void, MmFreeMappingAddress, (void *, ULONG));
	FN(char *, MmMapLockedPagesWithReservedMapping, (void *, ULONG, MDL *, MEMORY_CACHING_TYPE));
	FN(void, MmUnmapReservedMapping, (void *, ULONG, MDL *));
	FN(NTSTATUS, KeQueryLogicalProcessorRelationship, (PROCESSOR_NUMBER *, ULONG, void *, ULONG *));
	FN(USHORT, KeQueryHighestNodeNumber, (void));
	FN(void, KeQueryNodeActiveAffinity, (USHORT, GROUP_AFFINITY *, USHORT *));
	FN(NTSTATUS, KeQueryDpcWatchdogInformation, (void *));
	FN(BOOLEAN, KeRemoveQueueDpcEx, (KDPC *, BOOLEAN));
	FN(ULONG64, KeQueryTotalCycleTimeThread, (void *, ULONG64 *));
	FN(LONGLONG, PsGetThreadCreateTime, (void *));
	FN(ULONGLONG, PsGetProcessStartKey, (void *));
	FN(UCHAR, PsGetProcessProtection, (void *));
	FN(void *, PsGetCurrentServerSilo, (void));
	FN(BOOLEAN, PsIsHostSilo, (void *));
	FN(NTSTATUS, PsAllocSiloContextSlot, (ULONG_PTR, ULONG *));
	FN(NTSTATUS, PsFreeSiloContextSlot, (ULONG));
	FN(NTSTATUS, PsCreateSiloContext, (void *, SIZE_T, POOL_TYPE, void *, void **));
	FN(NTSTATUS, PsInsertSiloContext, (void *, ULONG, void *));
	FN(NTSTATUS, PsGetSiloContext, (void *, ULONG, void **));
	FN(void, PsDereferenceSiloContext, (void *));
	FN(NTSTATUS, IoCreateSystemThread, (void *, HANDLE *, ULONG, OBJECT_ATTRIBUTES *, HANDLE, CLIENT_ID *,
					    PKSTART_ROUTINE, void *));
	FN(NTSTATUS, ObDuplicateObject, (void *, HANDLE, void *, HANDLE *, ACCESS_MASK, ULONG, ULONG, KPROCESSOR_MODE));
	FN(NTSTATUS, RtlCmEncodeMemIoResource, (CM_PARTIAL_RESOURCE_DESCRIPTOR *, UCHAR, ULONGLONG, ULONGLONG));
	FN(ULONGLONG, RtlCmDecodeMemIoResource, (CM_PARTIAL_RESOURCE_DESCRIPTOR *, ULONGLONG *));
	FN(ULONG, RtlNumberOfSetBitsUlongPtr, (ULONG_PTR));
	FN(BOOLEAN, RtlIsZeroMemory, (void *, SIZE_T));
	FN(void *, IoSetActivityIdThread, (void *));
	FN(void *, IoGetActivityIdThread, (void));
	FN(NTSTATUS, IoSetIoPriorityHint, (IRP *, ULONG));
	FN(ULONG, IoGetIoPriorityHint, (IRP *));
	FN(NTSTATUS, PcwRegister, (void **, void *));
	FN(NTSTATUS, PcwCreateInstance, (void **, void *, UNICODE_STRING *, ULONG, void *));
	FN(void, PcwUnregister, (void *));
	struct { ULONG version; UNICODE_STRING *name; ULONG count; void *counters, *callback, *context; } counters = { 0x100 };
	static union { char bytes[3 * PAGE_SIZE]; ULONGLONG align; } pages;
	CM_PARTIAL_RESOURCE_DESCRIPTOR desc;
	GUID id = { 1 };
	ULONGLONG start, cycles, stamp;
	LARGE_INTEGER timeout;
	GROUP_AFFINITY affinity;
	UNICODE_STRING name;
	OBJECT_ATTRIBUTES attr;
	ULONG slot, size, info[8];
	void *context = NULL, *other = NULL, *reserved, *object, *set, *instance;
	USHORT count = 0;
	HANDLE handle, copy;
	KEVENT event;
	NTSTATUS status;
	char *mapped;
	MDL *mdl;
	IRP *irp;
	int i;

	/* the front part of a buffer has been dealt with */
	mdl = IoAllocateMdl(pages.bytes + 100, 2 * PAGE_SIZE, FALSE, FALSE, NULL);
	CHECK(mdl && pMmAdvanceMdl);
	if (mdl && pMmAdvanceMdl) {
		MmBuildMdlForNonPagedPool(mdl);
		CHECK(!pMmAdvanceMdl(mdl, 50));
		CHECK((char *)MmGetMdlVirtualAddress(mdl) == pages.bytes + 150 && MmGetMdlByteCount(mdl) == 2 * PAGE_SIZE - 50);
		CHECK(!pMmAdvanceMdl(mdl, PAGE_SIZE));
		CHECK((char *)MmGetMdlVirtualAddress(mdl) == pages.bytes + 150 + PAGE_SIZE && MmGetMdlByteCount(mdl) == PAGE_SIZE - 50);
		CHECK((char *)MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority) == pages.bytes + 150 + PAGE_SIZE);
		CHECK(pMmAdvanceMdl(mdl, 2 * PAGE_SIZE) == STATUS_INVALID_PARAMETER_2);
	}
	if (mdl)
		IoFreeMdl(mdl);

	CHECK(pMmAllocateMappingAddress && pMmFreeMappingAddress && pMmMapLockedPagesWithReservedMapping && pMmUnmapReservedMapping);
	mdl = IoAllocateMdl(pages.bytes, PAGE_SIZE, FALSE, FALSE, NULL);
	if (mdl && pMmMapLockedPagesWithReservedMapping && (reserved = pMmAllocateMappingAddress(2 * PAGE_SIZE, TAG))) {
		MmProbeAndLockPages(mdl, KernelMode, IoModifyAccess);
		pages.bytes[17] = 5;
		mapped = pMmMapLockedPagesWithReservedMapping(reserved, TAG, mdl, MmCached);
		CHECK(mapped && mapped[17] == 5);
		if (mapped) {
			mapped[18] = 6;
			CHECK(pages.bytes[18] == 6);
			pMmUnmapReservedMapping(reserved, TAG, mdl);
		}
		MmUnlockPages(mdl);
		pMmFreeMappingAddress(reserved, TAG);
	}
	if (mdl)
		IoFreeMdl(mdl);

	size = 0;
	CHECK(pKeQueryLogicalProcessorRelationship);
	if (pKeQueryLogicalProcessorRelationship) {
		CHECK(pKeQueryLogicalProcessorRelationship(NULL, 0 /* cores */, NULL, &size) == STATUS_INFO_LENGTH_MISMATCH && size);
		object = ExAllocatePoolWithTag(PagedPool, size, TAG);
		if (object) {
			CHECK(!pKeQueryLogicalProcessorRelationship(NULL, 0, object, &size) && size);
			ExFreePoolWithTag(object, TAG);
		}
	}
	CHECK(pKeQueryHighestNodeNumber && !pKeQueryHighestNodeNumber());
	if (pKeQueryNodeActiveAffinity)
		pKeQueryNodeActiveAffinity(0, &affinity, &count);
	CHECK(pKeQueryNodeActiveAffinity && affinity.Mask == KeQueryActiveProcessors() && count == KeQueryActiveProcessorCount(NULL));
	CHECK(pKeQueryDpcWatchdogInformation && pKeQueryDpcWatchdogInformation(info) == STATUS_UNSUCCESSFUL);

	KeInitializeEvent(&event, NotificationEvent, FALSE);
	KeInitializeDpc(&dpc, dpc_routine, &event);
	CHECK(pKeRemoveQueueDpcEx && !pKeRemoveQueueDpcEx(&dpc, TRUE));
	if (pKeRemoveQueueDpcEx) {
		KeInsertQueueDpc(&dpc, NULL, NULL);
		if (!pKeRemoveQueueDpcEx(&dpc, TRUE))
			CHECK(KeReadStateEvent(&event));	/* it has run to its end */
	}

	/* threads and processes */
	CHECK(pKeQueryTotalCycleTimeThread);
	if (pKeQueryTotalCycleTimeThread) {
		cycles = pKeQueryTotalCycleTimeThread(KeGetCurrentThread(), &stamp);
		for (i = 0; i < 1000000; i++)
			__asm__ __volatile__("");
		CHECK(cycles && pKeQueryTotalCycleTimeThread(KeGetCurrentThread(), &start) > cycles && start > stamp);
	}
	KeQuerySystemTime(&timeout);
	CHECK(pPsGetThreadCreateTime);
	if (pPsGetThreadCreateTime) {
		start = pPsGetThreadCreateTime(KeGetCurrentThread());
		CHECK(start && start <= timeout.QuadPart && start > timeout.QuadPart - 600 * 10000000ll);
	}
	CHECK(pPsGetProcessStartKey && pPsGetProcessStartKey(PsGetCurrentProcess()) &&
	      pPsGetProcessStartKey(PsGetCurrentProcess()) == pPsGetProcessStartKey(PsGetCurrentProcess()));
	CHECK(pPsGetProcessProtection && !pPsGetProcessProtection(PsGetCurrentProcess()));

	KeInitializeEvent(&event, NotificationEvent, FALSE);
	CHECK(pIoCreateSystemThread);
	if (pIoCreateSystemThread) {
		InitializeObjectAttributes(&attr, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
		CHECK(!pIoCreateSystemThread(device, &handle, THREAD_ALL_ACCESS, &attr, NULL, NULL, owned_thread, &event));
		timeout.QuadPart = -10 * 10000000ll;
		CHECK(!ZwWaitForSingleObject(handle, FALSE, &timeout));
		CHECK(KeReadStateEvent(&event));
		CHECK(pObDuplicateObject && !pObDuplicateObject(PsGetCurrentProcess(), handle, PsGetCurrentProcess(), &copy, 0,
								OBJ_KERNEL_HANDLE, DUPLICATE_SAME_ACCESS, KernelMode));
		CHECK(!ZwClose(copy));
		CHECK(!ZwClose(handle));
	}

	/* there are no containers */
	CHECK(pPsGetCurrentServerSilo && !pPsGetCurrentServerSilo());
	CHECK(pPsIsHostSilo && pPsIsHostSilo(NULL));
	CHECK(pPsAllocSiloContextSlot && pPsFreeSiloContextSlot && pPsCreateSiloContext && pPsInsertSiloContext &&
	      pPsGetSiloContext && pPsDereferenceSiloContext);
	if (pPsAllocSiloContextSlot && pPsGetSiloContext) {
		CHECK(!pPsAllocSiloContextSlot(0, &slot));
		CHECK(pPsGetSiloContext(NULL, slot, &other) == STATUS_NOT_FOUND);
		CHECK(!pPsCreateSiloContext(NULL, 32, NonPagedPool, silo_cleanup, &context) && context);
		CHECK(!pPsInsertSiloContext(NULL, slot, context));
		CHECK(pPsInsertSiloContext(NULL, slot, context));
		pPsDereferenceSiloContext(context);
		CHECK(!pPsGetSiloContext(NULL, slot, &other) && other == context);
		pPsDereferenceSiloContext(other);
		CHECK(!silo_cleanups);
		CHECK(!pPsFreeSiloContextSlot(slot));
		CHECK(silo_cleanups == 1);
	}

	/* resources above 4 GB */
	RtlZeroMemory(&desc, sizeof(desc));
	CHECK(pRtlCmEncodeMemIoResource && pRtlCmDecodeMemIoResource);
	if (pRtlCmEncodeMemIoResource && pRtlCmDecodeMemIoResource) {
		CHECK(!pRtlCmEncodeMemIoResource(&desc, CmResourceTypeMemory, 0x10000, 0xfe000000));
		CHECK(desc.Type == CmResourceTypeMemory && desc.u.Memory.Length == 0x10000);
		CHECK(pRtlCmDecodeMemIoResource(&desc, &start) == 0x10000 && start == 0xfe000000);
		CHECK(!pRtlCmEncodeMemIoResource(&desc, CmResourceTypeMemory, 0x400000000ull, 0x800000000ull));
		CHECK(desc.Type == 7 /* CmResourceTypeMemoryLarge */ && desc.u.Memory.Length == 0x4000000 && (desc.Flags & 0xe00) == 0x200);
		CHECK(pRtlCmDecodeMemIoResource(&desc, &start) == 0x400000000ull && start == 0x800000000ull);
		CHECK(pRtlCmEncodeMemIoResource(&desc, CmResourceTypeMemory, 0x400000001ull, 0) == STATUS_UNSUCCESSFUL);
	}

	CHECK(pRtlNumberOfSetBitsUlongPtr && pRtlNumberOfSetBitsUlongPtr(0x80f0) == 5);
	CHECK(pRtlIsZeroMemory && pRtlIsZeroMemory(pages.bytes + PAGE_SIZE, 100) && !pRtlIsZeroMemory(pages.bytes, 100));

	CHECK(pIoGetActivityIdThread && !pIoGetActivityIdThread());
	CHECK(pIoSetActivityIdThread && !pIoSetActivityIdThread(&id) && pIoGetActivityIdThread() == &id);
	CHECK(pIoSetActivityIdThread && pIoSetActivityIdThread(NULL) == &id);

	irp = IoAllocateIrp(1, FALSE);
	CHECK(irp && pIoSetIoPriorityHint && pIoGetIoPriorityHint);
	if (irp && pIoSetIoPriorityHint && pIoGetIoPriorityHint) {
		CHECK(pIoGetIoPriorityHint(irp) == 2);
		CHECK(!pIoSetIoPriorityHint(irp, 0) && !pIoGetIoPriorityHint(irp));
		CHECK(!pIoSetIoPriorityHint(irp, 3) && pIoGetIoPriorityHint(irp) == 3);
		CHECK(pIoSetIoPriorityHint(irp, 5) == STATUS_INVALID_PARAMETER);
	}
	if (irp)
		IoFreeIrp(irp);

	RtlInitUnicodeString(&name, L"lsw test counters");
	CHECK(pPcwRegister && pPcwCreateInstance && pPcwUnregister);
	if (pPcwRegister && pPcwCreateInstance && pPcwUnregister) {
		CHECK(pPcwRegister(&set, &counters) == STATUS_INVALID_PARAMETER_2);
		counters.name = &name;
		status = pPcwRegister(&set, &counters);
		CHECK(!status);
		if (!status) {
			struct { void *data; ULONG size; } block = { &count, sizeof(count) };

			CHECK(!pPcwCreateInstance(&instance, set, &name, 1, &block) && instance);
			pPcwUnregister(set);
		}
	}
}

static void NTAPI self_test(void *context)
{
	test_memory();
	test_irql();
	test_threads();
	test_locks();
	test_system();
	test_avl();
	test_newer_locks();
	test_push_locks();
	test_newer_timers();
	test_modules();
	test_newer_system();
	test_files();
	test_newest_system();
	test_foreign_device();
	test_debug_print();
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
	PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- a device that the driver has found, and what it's told about it ---- */

static const GUID test_interface = TESTDRV_INTERFACE;
static const GUID interface_arrival = { 0xcb3a4004, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f } };
static const GUID interface_removal = { 0xcb3a4005, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f } };
static const GUID query_remove = { 0xcb3a4006, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f } };
static const GUID remove_cancelled = { 0xcb3a4007, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f } };
static const GUID remove_complete = { 0xcb3a4008, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f } };
static const GUID custom_event = { 0x11223344, 0x5566, 0x7788, { 1, 2, 3, 4, 5, 6, 7, 8 } };

static DEVICE_OBJECT *detected, *lower;
static UNICODE_STRING interface_link;
static FILE_OBJECT *detected_file;
static struct notified notified;
static void *registration[2];
static ULONG bad_events, custom_data;
static KEVENT notified_event;

static BOOLEAN same_guid(const GUID *a, const GUID *b)
{
	return RtlCompareMemory(a, b, sizeof(*a)) == sizeof(*a);
}

static NTSTATUS NTAPI interface_changed(void *data, void *context)
{
	DEVICE_INTERFACE_CHANGE_NOTIFICATION *change = data;

	if (change->Version != 1 || change->Size != sizeof(*change) || context != &interface_link ||
	    !same_guid(&change->InterfaceClassGuid, &test_interface) || KeGetCurrentIrql() ||
	    !RtlEqualUnicodeString(change->SymbolicLinkName, &interface_link, TRUE))
		bad_events++;
	if (same_guid(&change->Event, &interface_arrival))
		notified.arrivals++;
	else if (same_guid(&change->Event, &interface_removal))
		notified.removals++;
	else
		notified.other++;
	KeSetEvent(&notified_event, IO_NO_INCREMENT, FALSE);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI target_changed(void *data, void *context)
{
	TARGET_DEVICE_CUSTOM_NOTIFICATION *change = data;

	if (change->Version != 1 || context != &detected || change->FileObject != detected_file || KeGetCurrentIrql())
		bad_events++;
	if (same_guid(&change->Event, &query_remove)) {
		notified.queries++;
	} else if (same_guid(&change->Event, &remove_cancelled)) {
		notified.cancels++;
	} else if (same_guid(&change->Event, &remove_complete)) {
		if (change->Size != sizeof(TARGET_DEVICE_REMOVAL_NOTIFICATION))
			bad_events++;
		notified.completes++;
	} else if (same_guid(&change->Event, &custom_event)) {
		custom_data = *(ULONG *)change->CustomDataBuffer;
		notified.custom++;
	} else {
		notified.other++;
	}
	KeSetEvent(&notified_event, IO_NO_INCREMENT, FALSE);
	return STATUS_SUCCESS;
}

static void NTAPI change_reported(void *context)
{
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN wait_event(KEVENT *event)
{
	LARGE_INTEGER timeout;

	timeout.QuadPart = -50000000;
	return KeWaitForSingleObject(event, Executive, KernelMode, FALSE, &timeout) == STATUS_SUCCESS;
}

static void NTAPI detect(void *context)
{
	union {
		TARGET_DEVICE_CUSTOM_NOTIFICATION event;
		UCHAR space[sizeof(TARGET_DEVICE_CUSTOM_NOTIFICATION) + 4];
	} custom;
	FN(NTSTATUS, IoUnregisterPlugPlayNotificationEx, (void *));
	DEVICE_OBJECT *pdo = NULL, *found;
	WCHAR *list = NULL;
	KEVENT reported;

	KeInitializeEvent(&notified_event, SynchronizationEvent, FALSE);
	KeInitializeEvent(&reported, NotificationEvent, FALSE);
	CHECK(!IoReportDetectedDevice(device->DriverObject, InterfaceTypeUndefined, -1, -1, NULL, NULL, FALSE, &pdo) && pdo);
	if (!pdo)
		goto done;
	CHECK(!IoCreateDevice(device->DriverObject, 0, NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &detected));
	lower = IoAttachDeviceToDeviceStack(detected, pdo);
	CHECK(lower == pdo);
	detected->Flags &= ~DO_DEVICE_INITIALIZING;

	/* nothing is there yet */
	CHECK(!IoRegisterDeviceInterface(pdo, &test_interface, NULL, &interface_link));
	CHECK(!IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
					      PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES, (void *)&test_interface,
					      device->DriverObject, interface_changed, &interface_link, &registration[0]));
	CHECK(registration[0] && !notified.arrivals && !notified.removals);
	CHECK(!IoSetDeviceInterfaceState(&interface_link, TRUE));
	CHECK(wait_event(&notified_event) && notified.arrivals == 1 && !notified.removals);
	CHECK(!IoGetDeviceInterfaces(&test_interface, NULL, 0, &list) && list && list[0]);
	if (list)
		ExFreePool(list);

	/* another one is told at once about what is there */
	CHECK(!IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
					      PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES, (void *)&test_interface,
					      device->DriverObject, interface_changed, &interface_link, &registration[1]));
	CHECK(notified.arrivals == 2);
	KeClearEvent(&notified_event);
	CHECK(!IoUnregisterPlugPlayNotification(registration[1]));
	CHECK(!IoSetDeviceInterfaceState(&interface_link, FALSE));
	CHECK(wait_event(&notified_event) && notified.arrivals == 2 && notified.removals == 1);
	CHECK(!IoSetDeviceInterfaceState(&interface_link, TRUE));
	CHECK(wait_event(&notified_event) && notified.arrivals == 3 && notified.removals == 1);

	/* the device itself */
	CHECK(!IoGetDeviceObjectPointer(&interface_link, FILE_READ_DATA, &detected_file, &found) && found == detected);
	registration[1] = NULL;
	CHECK(!IoRegisterPlugPlayNotification(EventCategoryTargetDeviceChange, 0, detected_file, device->DriverObject,
					      target_changed, &detected, &registration[1]));
	RtlZeroMemory(&custom, sizeof(custom));
	custom.event.Version = 1;
	custom.event.Size = FIELD_OFFSET(TARGET_DEVICE_CUSTOM_NOTIFICATION, CustomDataBuffer) + 4;
	custom.event.Event = custom_event;
	custom.event.NameBufferOffset = -1;
	*(ULONG *)custom.event.CustomDataBuffer = 12345;
	CHECK(!IoReportTargetDeviceChange(pdo, &custom) && notified.custom == 1 && custom_data == 12345);
	*(ULONG *)custom.event.CustomDataBuffer = 678;
	CHECK(NT_SUCCESS(IoReportTargetDeviceChangeAsynchronous(pdo, &custom, change_reported, &reported)));
	CHECK(wait_event(&reported) && notified.custom == 2 && custom_data == 678);
	custom.event.Event = query_remove;
	CHECK(IoReportTargetDeviceChange(pdo, &custom) == STATUS_INVALID_DEVICE_REQUEST);
	CHECK(IoReportTargetDeviceChangeAsynchronous(pdo, &custom, NULL, NULL) == STATUS_INVALID_DEVICE_REQUEST);
	CHECK(!notified.queries && !notified.other);
	/* it would keep the device from going away */
	ObDereferenceObject(detected_file);

	if (pIoUnregisterPlugPlayNotificationEx) {
		CHECK(!IoRegisterPlugPlayNotification(EventCategoryHardwareProfileChange, 0, NULL, device->DriverObject,
						      target_changed, NULL, (void **)&list));
		CHECK(!pIoUnregisterPlugPlayNotificationEx(list));
	}
	CHECK(!bad_events);
	RtlZeroMemory(&notified, sizeof(notified));
done:
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
	PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS NTAPI pnp(DEVICE_OBJECT *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	DEVICE_OBJECT *next = lower;
	NTSTATUS status;

	if (dev != detected) {
		status = irp->IoStatus.Status;
		IoCompleteRequest(irp, IO_NO_INCREMENT);
		return status;
	}
	switch (stack->MinorFunction) {
	case IRP_MN_SURPRISE_REMOVAL:
		notified.surprise_irps++;
		irp->IoStatus.Status = STATUS_SUCCESS;
		break;
	case IRP_MN_REMOVE_DEVICE:
		notified.remove_irps++;
		irp->IoStatus.Status = STATUS_SUCCESS;
		IoSkipCurrentIrpStackLocation(irp);
		status = IoCallDriver(next, irp);
		IoDetachDevice(next);
		IoDeleteDevice(dev);
		detected = NULL;
		return status;
	}
	IoSkipCurrentIrpStackLocation(irp);
	return IoCallDriver(next, irp);
}

static void forget_detected(void)
{
	ULONG i;

	for (i = 0; i < 2; i++)
		if (registration[i])
			IoUnregisterPlugPlayNotification(registration[i]);
	if (interface_link.Buffer)
		RtlFreeUnicodeString(&interface_link);
}

/* ---- requests that wait in the thread of the program ---- */

static KEVENT wait_events[WAIT_EVENTS];
static EX_PUSH_LOCK wait_lock;
static LONG waiting;

static NTSTATUS wait_here(const struct wait *wait, ULONG *result)
{
	FN(void, ExAcquirePushLockExclusiveEx, (EX_PUSH_LOCK *, ULONG));
	FN(void, ExReleasePushLockExclusiveEx, (EX_PUSH_LOCK *, ULONG));
	LARGE_INTEGER delay;

	if (wait->event >= WAIT_EVENTS)
		return STATUS_INVALID_PARAMETER;
	InterlockedIncrement(&waiting);
	switch (wait->how) {
	case WAIT_KERNEL:
	case WAIT_ALERTABLE:
		*result = KeWaitForSingleObject(&wait_events[wait->event], UserRequest,
						wait->how == WAIT_ALERTABLE ? UserMode : KernelMode,
						wait->how == WAIT_ALERTABLE, NULL);
		break;
	case WAIT_DELAY:
		delay.QuadPart = -300 * 10000;
		*result = KeDelayExecutionThread(KernelMode, FALSE, &delay);
		break;
	case WAIT_PUSH_LOCK:
		pExAcquirePushLockExclusiveEx(&wait_lock, 0);
		pExReleasePushLockExclusiveEx(&wait_lock, 0);
		*result = 0;
		break;
	}
	InterlockedDecrement(&waiting);
	return STATUS_SUCCESS;
}

/* A thread closes one file before it does something else, however long the driver takes. */
static LONG closing, overlaps;

static void check_overlap(void)
{
	if (closing)
		InterlockedIncrement(&overlaps);
}

static void slow_close(void)
{
	LARGE_INTEGER delay;

	delay.QuadPart = -20 * 10000;
	check_overlap();
	InterlockedIncrement(&closing);
	KeDelayExecutionThread(KernelMode, FALSE, &delay);
	InterlockedDecrement(&closing);
}

static NTSTATUS wake(const struct wait *wait, FILE_OBJECT *file, ULONG *count)
{
	FN(void, ExAcquirePushLockExclusiveEx, (EX_PUSH_LOCK *, ULONG));
	FN(void, ExReleasePushLockExclusiveEx, (EX_PUSH_LOCK *, ULONG));

	if (wait->event >= WAIT_EVENTS)
		return STATUS_INVALID_PARAMETER;
	if (wait->how == WAKE_LOCK)
		pExAcquirePushLockExclusiveEx(&wait_lock, 0);
	else if (wait->how == WAKE_UNLOCK)
		pExReleasePushLockExclusiveEx(&wait_lock, 0);
	else if (wait->how == SLOW_CLOSE)
		file->FsContext = &closing;
	else if (wait->how != WAKE_COUNT && wait->how != CLOSE_OVERLAPS)
		KeSetEvent(&wait_events[wait->event], IO_NO_INCREMENT, FALSE);
	*count = wait->how == CLOSE_OVERLAPS ? overlaps : waiting;
	return STATUS_SUCCESS;
}

/* ---- memory of other processes ---- */

static NTSTATUS copy_memory(struct memory *m)
{
	copy_fn copy = (copy_fn)routine(L"MmCopyVirtualMemory");
	void *user = (void *)(ULONG_PTR)m->address;
	PEPROCESS process;
	NTSTATUS status;
	SIZE_T n = 0;
	ULONG *buf, i;

	if (!copy)
		return STATUS_NOT_IMPLEMENTED;
	if ((status = PsLookupProcessByProcessId(ULongToHandle(m->pid), &process)))
		return status;
	buf = ExAllocatePoolWithTag(NonPagedPool, m->size, TAG);
	status = copy(process, user, PsInitialSystemProcess, buf, m->size, KernelMode, &n);
	if (!status && n != m->size)
		status = STATUS_PARTIAL_COPY;
	for (i = 0; i < m->size / 4; i++)
		buf[i] += m->add;
	if (!status)
		status = copy(PsInitialSystemProcess, buf, process, user, m->size, KernelMode, &n);
	ExFreePoolWithTag(buf, TAG);
	ObDereferenceObject(process);
	return status;
}

static NTSTATUS attach_memory(struct memory *m)
{
	ULONG *user = (ULONG *)(ULONG_PTR)m->address, i;
	/* KAPC_STATE is smaller than this */
	ULONG_PTR state[16];
	PEPROCESS process;
	NTSTATUS status;

	if ((status = PsLookupProcessByProcessId(ULongToHandle(m->pid), &process)))
		return status;
	KeStackAttachProcess((PKPROCESS)process, (PKAPC_STATE)state);
	if (PsGetCurrentProcess() != process)
		status = STATUS_INVALID_CID;
	else
		for (i = 0; i < m->size / 4; i++)
			user[i] += m->add;
	KeUnstackDetachProcess((PKAPC_STATE)state);
	if (!status && PsGetCurrentProcess() == process && PsGetCurrentProcessId() != ULongToHandle(m->pid))
		status = STATUS_INVALID_CID;
	ObDereferenceObject(process);
	return status;
}

/* ---- notifications ---- */

static struct event *events;
static ULONG event_count, event_max = 200;
static KSPIN_LOCK event_lock;
static BOOLEAN watching;

static void copy_name(WCHAR *to, const UNICODE_STRING *from)
{
	ULONG n = 0;

	if (from && from->Buffer)
		for (; n < from->Length / sizeof(WCHAR) && n < 99; n++)
			to[n] = from->Buffer[n];
	to[n] = 0;
}

static void add_event(ULONG type, HANDLE pid, HANDLE other, void *base,
		      const UNICODE_STRING *name, const UNICODE_STRING *command)
{
	struct event *e;
	KIRQL irql;

	KeAcquireSpinLock(&event_lock, &irql);
	if (event_count < event_max) {
		e = &events[event_count++];
		e->type = type;
		e->pid = HandleToULong(pid);
		e->other = HandleToULong(other);
		e->base = (ULONG_PTR)base;
		copy_name(e->name, name);
		copy_name(e->command, command);
	}
	KeReleaseSpinLock(&event_lock, irql);
}

static void NTAPI process_notify(PEPROCESS process, HANDLE pid, PS_CREATE_NOTIFY_INFO *info)
{
	if (!info) {
		add_event(EV_PROCESS_EXIT, pid, NULL, NULL, NULL, NULL);
		return;
	}
	add_event(EV_PROCESS_START, pid, info->ParentProcessId, NULL, info->ImageFileName, info->CommandLine);
	if (info->CommandLine && info->CommandLine->Buffer) {
		static const WCHAR word[] = FORBIDDEN;
		const WCHAR *s = info->CommandLine->Buffer;
		ULONG len = info->CommandLine->Length / sizeof(WCHAR), n = sizeof(word) / sizeof(WCHAR) - 1, i;

		for (i = 0; i + n <= len; i++)
			if (RtlCompareMemory(s + i, word, n * sizeof(WCHAR)) == n * sizeof(WCHAR))
				info->CreationStatus = STATUS_ACCESS_DENIED;
	}
}

static void NTAPI thread_notify(HANDLE pid, HANDLE tid, BOOLEAN create)
{
	add_event(create ? EV_THREAD_START : EV_THREAD_EXIT, pid, tid, NULL, NULL, NULL);
}

static void NTAPI image_notify(UNICODE_STRING *name, HANDLE pid, IMAGE_INFO *info)
{
	add_event(EV_IMAGE, pid, NULL, info->ImageBase, name, NULL);
}

static NTSTATUS watch(BOOLEAN on)
{
	NTSTATUS status;

	if (on == watching)
		return STATUS_SUCCESS;
	if (on) {
		event_count = 0;
		if ((status = PsSetCreateProcessNotifyRoutineEx(process_notify, FALSE)))
			return status;
		if ((status = PsSetCreateThreadNotifyRoutine(thread_notify)))
			return status;
		status = PsSetLoadImageNotifyRoutine(image_notify);
	} else {
		status = PsRemoveLoadImageNotifyRoutine(image_notify);
		if (!status)
			status = PsRemoveCreateThreadNotifyRoutine(thread_notify);
		if (!status)
			status = PsSetCreateProcessNotifyRoutineEx(process_notify, TRUE);
	}
	watching = on;
	return status;
}

/* ---- protecting a process ---- */

static void *callbacks;
static HANDLE protected_pid;

static OB_PREOP_CALLBACK_STATUS NTAPI pre_open(void *context, OB_PRE_OPERATION_INFORMATION *info)
{
	ACCESS_MASK *access = info->Operation == OB_OPERATION_HANDLE_CREATE ?
		&info->Parameters->CreateHandleInformation.DesiredAccess :
		&info->Parameters->DuplicateHandleInformation.DesiredAccess;

	if (info->ObjectType == process_type && PsGetProcessId(info->Object) == protected_pid &&
	    PsGetCurrentProcessId() != protected_pid && !info->KernelHandle)
		/* PROCESS_TERMINATE, PROCESS_VM_WRITE */
		*access &= ~(0x0001 | 0x0020);
	return OB_PREOP_SUCCESS;
}

static NTSTATUS protect(ULONG pid)
{
	OB_OPERATION_REGISTRATION op = { 0 };
	OB_CALLBACK_REGISTRATION reg = { 0 };

	if (!pid) {
		if (callbacks)
			ObUnRegisterCallbacks(callbacks);
		callbacks = NULL;
		return STATUS_SUCCESS;
	}
	protected_pid = ULongToHandle(pid);
	op.ObjectType = (POBJECT_TYPE *)&PsProcessType;
	op.Operations = OB_OPERATION_HANDLE_CREATE | OB_OPERATION_HANDLE_DUPLICATE;
	op.PreOperation = pre_open;
	reg.Version = OB_FLT_REGISTRATION_VERSION;
	reg.OperationRegistrationCount = 1;
	reg.OperationRegistration = &op;
	RtlInitUnicodeString(&reg.Altitude, L"321000");
	return ObRegisterCallbacks(&reg, &callbacks);
}

/* ---- requests that take a while ---- */

static KTIMER pend_timer;
static KDPC pend_dpc;

static void NTAPI pend_complete(KDPC *d, void *irp_ptr, void *arg1, void *arg2)
{
	IRP *irp = irp_ptr;

	*(ULONG *)irp->AssociatedIrp.SystemBuffer = 0x600d;
	irp->IoStatus.Status = STATUS_SUCCESS;
	irp->IoStatus.Information = sizeof(ULONG);
	IoCompleteRequest(irp, IO_NO_INCREMENT);
}

static void NTAPI pend_cancel(DEVICE_OBJECT *dev, IRP *irp)
{
	IoReleaseCancelSpinLock(irp->CancelIrql);
	irp->IoStatus.Status = STATUS_CANCELLED;
	irp->IoStatus.Information = 0;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
}

static NTSTATUS process_info(ULONG pid, struct process_info *info)
{
	process_ptr_fn get_peb = (process_ptr_fn)routine(L"PsGetProcessPeb");
	process_ptr_fn get_base = (process_ptr_fn)routine(L"PsGetProcessSectionBaseAddress");
	process_name_fn get_name = (process_name_fn)routine(L"PsGetProcessImageFileName");
	PEPROCESS process;
	NTSTATUS status;

	RtlZeroMemory(info, sizeof(*info));
	if ((status = PsLookupProcessByProcessId(ULongToHandle(pid), &process)))
		return status;
	info->exists = 1;
	if (get_peb)
		info->peb = (ULONG_PTR)get_peb(process);
	if (get_base)
		info->base = (ULONG_PTR)get_base(process);
	if (get_name)
		RtlCopyMemory(info->name, get_name(process), 15);
	ObDereferenceObject(process);
	return STATUS_SUCCESS;
}

/* ---- hardware ---- */

#include "testhw.h"

/* ---- entry points ---- */

/* the kernel is above permissions, unless it asks for them */
static void read_key(struct key *result)
{
	UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
	KEY_VALUE_PARTIAL_INFORMATION *info = (void *)buf;
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name;
	HANDLE key;
	ULONG size;

	result->query = STATUS_UNSUCCESSFUL;
	RtlInitUnicodeString(&name, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\lswtest\\Parameters");
	InitializeObjectAttributes(&attr, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE | result->attributes,
				   NULL, NULL);
	result->open = ZwOpenKey(&key, result->access, &attr);
	if (!NT_SUCCESS(result->open))
		return;
	RtlInitUnicodeString(&name, L"value");
	result->query = ZwQueryValueKey(key, &name, KeyValuePartialInformation, info, sizeof(buf), &size);
	if (NT_SUCCESS(result->query))
		result->value = *(ULONG *)info->Data;
	ZwClose(key);
}

struct load_thread {
	UNICODE_STRING name;
	NTSTATUS status;
	ULONG ready;
};

static UNICODE_STRING twin_name = RTL_CONSTANT_STRING(L"\\Device\\LswTwin");

static void NTAPI load_thread(void *arg)
{
	struct load_thread *t = arg;
	DEVICE_OBJECT *dev;
	FILE_OBJECT *file;

	t->status = ZwLoadDriver(&t->name);
	if (!IoGetDeviceObjectPointer(&twin_name, FILE_READ_ATTRIBUTES, &file, &dev)) {
		ObDereferenceObject(file);
		t->ready = 1;
	}
	PsTerminateSystemThread(STATUS_SUCCESS);
}

/* drivers for a kind of device are loaded by whoever comes across the first of them */
static void load_twice(void *buf)
{
	struct load_thread t[2];
	struct load load;
	HANDLE threads[2];
	int i;

	for (i = 0; i < 2; i++) {
		RtlInitUnicodeString(&t[i].name, buf);
		t[i].status = STATUS_PENDING;
		t[i].ready = 0;
		if (PsCreateSystemThread(&threads[i], THREAD_ALL_ACCESS, NULL, NULL, NULL, load_thread, &t[i]))
			threads[i] = NULL;
	}
	for (i = 0; i < 2; i++) {
		if (!threads[i])
			continue;
		ZwWaitForSingleObject(threads[i], FALSE, NULL);
		ZwClose(threads[i]);
	}
	load.first = t[0].status;
	load.second = t[1].status;
	load.ready = t[0].ready + t[1].ready;
	load.again = ZwLoadDriver(&t[0].name);
	load.unload = ZwUnloadDriver(&t[0].name);
	RtlCopyMemory(buf, &load, sizeof(load));
}

static DEVICE_OBJECT *secure_device;
static UNICODE_STRING secure_name = RTL_CONSTANT_STRING(L"\\Device\\LswSecure");
static UNICODE_STRING secure_link = RTL_CONSTANT_STRING(L"\\DosDevices\\LswSecure");

static void forget_secure_device(void)
{
	if (!secure_device)
		return;
	IoDeleteSymbolicLink(&secure_link);
	IoDeleteDevice(secure_device);
	secure_device = NULL;
}

/* drivers for Windows have IoCreateDeviceSecure in them, and that does this */
static NTSTATUS secure_later(const struct secure *secure)
{
	NTSTATUS status;
	HANDLE handle;
	char buffer[200];
	SECURITY_DESCRIPTOR sd;
	ACL *acl = (ACL *)buffer;

	RtlCreateSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
	RtlCreateAcl(acl, sizeof(buffer), ACL_REVISION);
	RtlAddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, SeExports->SeLocalSystemSid);
	RtlSetDaclSecurityDescriptor(&sd, TRUE, acl, FALSE);
	status = ObOpenObjectByPointer(secure_device, OBJ_KERNEL_HANDLE, NULL, WRITE_DAC, NULL, KernelMode, &handle);
	if (status)
		return status;
	status = ZwSetSecurityObject(handle, DACL_SECURITY_INFORMATION, &sd);
	ZwClose(handle);
	return status;
}

static NTSTATUS open_secure(ULONG attributes)
{
	OBJECT_ATTRIBUTES attr;
	IO_STATUS_BLOCK io;
	NTSTATUS status;
	HANDLE handle;

	InitializeObjectAttributes(&attr, &secure_name, OBJ_KERNEL_HANDLE | attributes, NULL, NULL);
	status = ZwOpenFile(&handle, GENERIC_READ | SYNCHRONIZE, &attr, &io, 0, FILE_SYNCHRONOUS_IO_NONALERT);
	if (!status)
		ZwClose(handle);
	return status;
}

static void make_secure_device(DRIVER_OBJECT *driver, struct secure *secure)
{
	FN(NTSTATUS, IoCreateDeviceSecure, (DRIVER_OBJECT *, ULONG, UNICODE_STRING *, DEVICE_TYPE, ULONG, BOOLEAN,
					    UNICODE_STRING *, const GUID *, DEVICE_OBJECT **));
	UNICODE_STRING sddl;

	forget_secure_device();
	if (secure->how == SECURE_NONE)
		return;
	RtlInitUnicodeString(&sddl, secure->sddl);
	if (secure->how == SECURE_LATER)
		secure->create = IoCreateDevice(driver, 0, &secure_name, FILE_DEVICE_UNKNOWN, secure->characteristics,
						FALSE, &secure_device);
	else if (pIoCreateDeviceSecure)
		secure->create = pIoCreateDeviceSecure(driver, 0, secure->how == SECURE_UNNAMED ? NULL : &secure_name,
						       FILE_DEVICE_UNKNOWN, secure->characteristics, FALSE, &sddl,
						       secure->use_class ? &secure->class : NULL, &secure_device);
	else
		secure->create = STATUS_NOT_IMPLEMENTED;
	if (secure->create)
		return;
	secure->type = secure_device->DeviceType;
	secure->exclusive = !!(secure_device->Flags & DO_EXCLUSIVE);
	if (secure->how == SECURE_LATER)
		secure->create = secure_later(secure);
	IoCreateSymbolicLink(&secure_link, &secure_name);
	secure_device->Flags &= ~DO_DEVICE_INITIALIZING;
	secure->open = open_secure(0);
	secure->forced_open = open_secure(OBJ_FORCE_ACCESS_CHECK);
}

static NTSTATUS NTAPI ioctl(DEVICE_OBJECT *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out = stack->Parameters.DeviceIoControl.OutputBufferLength;
	void *buf = irp->AssociatedIrp.SystemBuffer;
	NTSTATUS status = STATUS_INVALID_PARAMETER;
	ULONG_PTR size = 0;
	LARGE_INTEGER due;
	KIRQL irql;
	ULONG i;

	check_overlap();
	switch (stack->Parameters.DeviceIoControl.IoControlCode) {
	case IOCTL_SELF_TEST:
	case IOCTL_DETECT: {
		KEVENT finished;
		HANDLE thread;

		if (out < sizeof(struct report))
			break;
		report = buf;
		RtlZeroMemory(report, sizeof(*report));
		KeInitializeEvent(&finished, NotificationEvent, FALSE);
		status = PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, NULL, NULL, NULL,
					      stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_DETECT ? detect : self_test,
					      &finished);
		if (status)
			break;
		KeWaitForSingleObject(&finished, Executive, KernelMode, FALSE, NULL);
		ZwClose(thread);
		size = sizeof(struct report);
		break;
	}
	case IOCTL_NOTIFIED:
		if (out < sizeof(notified))
			break;
		RtlCopyMemory(buf, &notified, sizeof(notified));
		RtlZeroMemory(&notified, sizeof(notified));
		size = sizeof(notified);
		status = STATUS_SUCCESS;
		break;
	case IOCTL_NOTHING:
	case IOCTL_NOTHING_DIRECT:
		status = in || out || buf || irp->MdlAddress ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
		break;
	case IOCTL_DIRECT: {
		UCHAR *p;

		if (!irp->MdlAddress)
			break;
		p = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority);
		status = STATUS_INSUFFICIENT_RESOURCES;
		if (!p || MmGetMdlByteCount(irp->MdlAddress) != out)
			break;
		for (i = 0; i < out; i++)
			p[i]++;
		size = out;
		status = STATUS_SUCCESS;
		break;
	}
	case IOCTL_IN_DIRECT: {
		const UCHAR *p, *first = irp->AssociatedIrp.SystemBuffer;

		if (!irp->MdlAddress || !in)
			break;
		p = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority);
		status = STATUS_INSUFFICIENT_RESOURCES;
		if (!p || MmGetMdlByteCount(irp->MdlAddress) != out)
			break;
		for (i = 0; i < out && p[i] == (UCHAR)(*first + i); i++)
			;
		size = i;
		status = STATUS_SUCCESS;
		break;
	}
	case IOCTL_NEITHER: {
		struct pointers *p = stack->Parameters.DeviceIoControl.Type3InputBuffer;
		ULONG *from, *to;

		if (in < sizeof(*p))
			break;
		ProbeForRead(p, sizeof(*p), 1);
		from = (ULONG *)(ULONG_PTR)p->in;
		to = (ULONG *)(ULONG_PTR)p->out;
		ProbeForRead(from, sizeof(*from), sizeof(*from));
		ProbeForWrite(to, sizeof(*to), sizeof(*to));
		*to = *from + 1;
		status = STATUS_SUCCESS;
		break;
	}
	case IOCTL_USER_BUFFER: {
		struct buffers *p = buf, *user = irp->UserBuffer;

		if (out < sizeof(*p))
			break;
		ProbeForWrite(user, sizeof(*user), 1);
		user->direct = 0x12345678;
		p->user = (ULONG_PTR)user;
		p->system = (ULONG_PTR)p;
		size = offsetof(struct buffers, direct);
		status = STATUS_SUCCESS;
		break;
	}
	case IOCTL_COPY:
		if (in >= sizeof(struct memory))
			status = copy_memory(buf);
		break;
	case IOCTL_ATTACH:
		if (in >= sizeof(struct memory))
			status = attach_memory(buf);
		break;
	case IOCTL_WATCH:
		if (in >= sizeof(ULONG))
			status = watch(*(ULONG *)buf != 0);
		break;
	case IOCTL_GET_EVENTS:
		KeAcquireSpinLock(&event_lock, &irql);
		size = min(out / sizeof(struct event), event_count) * sizeof(struct event);
		RtlCopyMemory(buf, events, size);
		KeReleaseSpinLock(&event_lock, irql);
		status = STATUS_SUCCESS;
		break;
	case IOCTL_PROTECT:
		if (in >= sizeof(ULONG))
			status = protect(*(ULONG *)buf);
		break;
	case IOCTL_PEND:
		if (out < sizeof(ULONG))
			break;
		IoMarkIrpPending(irp);
		KeInitializeTimer(&pend_timer);
		KeInitializeDpc(&pend_dpc, pend_complete, irp);
		due.QuadPart = -100 * 10000;
		KeSetTimer(&pend_timer, due, &pend_dpc);
		return STATUS_PENDING;
	case IOCTL_PEND_FOREVER:
		IoMarkIrpPending(irp);
		IoSetCancelRoutine(irp, pend_cancel);
		return STATUS_PENDING;
	case IOCTL_WAIT:
	case IOCTL_WAKE: {
		struct wait wait;

		if (in < sizeof(wait) || out < sizeof(ULONG))
			break;
		wait = *(struct wait *)buf;
		status = stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_WAIT ? wait_here(&wait, buf) : 
			 wake(&wait, stack->FileObject, buf);
		size = status ? 0 : sizeof(ULONG);
		break;
	}
	case IOCTL_PROCESS_INFO:
		if (in < sizeof(ULONG) || out < sizeof(struct process_info))
			break;
		status = process_info(*(ULONG *)buf, buf);
		size = sizeof(struct process_info);
		break;
	case IOCTL_HARDWARE:
		if (in < sizeof(struct hardware) || out < sizeof(struct hardware))
			break;
		((struct hardware *)buf)->status = hardware(buf);
		size = sizeof(struct hardware);
		status = STATUS_SUCCESS;
		break;
	case IOCTL_LOAD_TWICE:
		if (!in || in % sizeof(WCHAR) || ((WCHAR *)buf)[in / sizeof(WCHAR) - 1] || out < sizeof(struct load))
			break;
		load_twice(buf);
		size = sizeof(struct load);
		status = STATUS_SUCCESS;
		break;
	case IOCTL_LOAD: {
		UNICODE_STRING name;

		if (!in || in % sizeof(WCHAR) || ((WCHAR *)buf)[in / sizeof(WCHAR) - 1] || out < sizeof(ULONG))
			break;
		RtlInitUnicodeString(&name, buf);
		*(ULONG *)buf = ZwLoadDriver(&name);
		size = sizeof(ULONG);
		status = STATUS_SUCCESS;
		break;
	}
	case IOCTL_SECURE:
		if (in < sizeof(struct secure) || out < sizeof(struct secure))
			break;
		make_secure_device(dev->DriverObject, buf);
		size = sizeof(struct secure);
		status = STATUS_SUCCESS;
		break;
	case IOCTL_READ_KEY:
		if (in < sizeof(struct key) || out < sizeof(struct key))
			break;
		read_key(buf);
		size = sizeof(struct key);
		status = STATUS_SUCCESS;
		break;
	default:
		status = STATUS_INVALID_DEVICE_REQUEST;
	}
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = status ? 0 : size;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static NTSTATUS NTAPI open_close(DEVICE_OBJECT *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);

	if (stack->MajorFunction != IRP_MJ_CREATE && stack->FileObject->FsContext == &closing)
		slow_close();
	else
		check_overlap();
	irp->IoStatus.Status = STATUS_SUCCESS;
	irp->IoStatus.Information = 0;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return STATUS_SUCCESS;
}

static HANDLE named_handle;
static KEVENT *named_event;

static NTSTATUS NTAPI read_write(DEVICE_OBJECT *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG i, size = stack->Parameters.Read.Length;
	NTSTATUS status = STATUS_INVALID_PARAMETER;
	UCHAR *buf = irp->UserBuffer;
	MDL *mdl;

	irp->IoStatus.Information = 0;
	if (irp->AssociatedIrp.SystemBuffer || irp->MdlAddress || size < sizeof(ULONGLONG))
		goto done;
	if (stack->MajorFunction == IRP_MJ_WRITE) {
		KeSetEvent(named_event, IO_NO_INCREMENT, FALSE);
		if (*(ULONGLONG *)buf != (ULONG_PTR)buf)
			goto done;
		size -= sizeof(ULONGLONG);
	} else {
		KeClearEvent(named_event);
		mdl = IoAllocateMdl(buf, size, FALSE, FALSE, NULL);
		MmProbeAndLockPages(mdl, UserMode, IoWriteAccess);
		size /= 2;
		for (i = 0; i < size; i++)
			buf[i] = (UCHAR)(stack->Parameters.Read.ByteOffset.LowPart + i);
		MmUnlockPages(mdl);
		IoFreeMdl(mdl);
	}
	irp->IoStatus.Information = size;
	status = STATUS_SUCCESS;
done:
	irp->IoStatus.Status = status;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static BOOLEAN create_named_event(void)
{
	UNICODE_STRING name;

	RtlInitUnicodeString(&name, L"\\BaseNamedObjects\\" TESTDRV_EVENT);
	named_event = IoCreateNotificationEvent(&name, &named_handle);
	if (!named_event)
		return FALSE;
	/* it stays the event with that name */
	KeInitializeEvent(named_event, NotificationEvent, FALSE);
	return TRUE;
}

/* many drivers do it like this, but usually the thread is faster */
static void NTAPI slow_thread(void *context)
{
	KeSetEvent(&done, 0, FALSE);
	KeStallExecutionProcessor(50000);
	PsTerminateSystemThread(STATUS_SUCCESS);
}

/* a driver that takes its time and doesn't expect to be started twice */
static void NTAPI twin_unload(DRIVER_OBJECT *driver)
{
	HANDLE handle;

	KeInitializeEvent(&done, NotificationEvent, FALSE);
	if (!PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL, slow_thread, NULL)) {
		KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
		ZwClose(handle);
	}
	IoDeleteDevice(device);
}

static NTSTATUS twin_entry(DRIVER_OBJECT *driver)
{
	LARGE_INTEGER delay;

	delay.QuadPart = -500 * 10000;
	KeDelayExecutionThread(KernelMode, FALSE, &delay);
	driver->DriverUnload = twin_unload;
	driver->MajorFunction[IRP_MJ_CREATE] = open_close;
	driver->MajorFunction[IRP_MJ_CLOSE] = open_close;
	return IoCreateDevice(driver, 0, &twin_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device);
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	protect(0);
	watch(FALSE);
	forget_detected();
	forget_secure_device();
	IoDeleteSymbolicLink(&link_name);
	IoDeleteDevice(device);
	ZwClose(named_handle);
	ExFreePoolWithTag(events, TAG);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *registry)
{
	RTL_QUERY_REGISTRY_TABLE query[3] = { { 0 } };
	ULONG fail = 0, twin = 0, i;
	NTSTATUS status;

	query[0].Flags = RTL_QUERY_REGISTRY_DIRECT;
	query[0].Name = (WCHAR *)L"Fail";
	query[0].EntryContext = &fail;
	query[1].Flags = RTL_QUERY_REGISTRY_DIRECT;
	query[1].Name = (WCHAR *)L"Twin";
	query[1].EntryContext = &twin;
	RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, registry->Buffer, query, NULL, NULL);
	if (fail)
		return fail;
	if (twin)
		return twin_entry(driver);

	RtlInitUnicodeString(&device_name, L"\\Device\\LswTest");
	RtlInitUnicodeString(&link_name, L"\\DosDevices\\LswTest");
	KeInitializeSpinLock(&event_lock);
	for (i = 0; i < WAIT_EVENTS; i++)
		KeInitializeEvent(&wait_events[i], SynchronizationEvent, FALSE);
	events = ExAllocatePoolWithTag(NonPagedPool, event_max * sizeof(*events), TAG);
	if (!events)
		return STATUS_NO_MEMORY;
	status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device);
	if (status)
		return status;
	status = IoCreateSymbolicLink(&link_name, &device_name);
	if (!status && !create_named_event()) {
		IoDeleteSymbolicLink(&link_name);
		status = STATUS_UNSUCCESSFUL;
	}
	if (status) {
		IoDeleteDevice(device);
		return status;
	}
	driver->MajorFunction[IRP_MJ_READ] = read_write;
	driver->MajorFunction[IRP_MJ_WRITE] = read_write;
	driver->MajorFunction[IRP_MJ_CREATE] = open_close;
	driver->MajorFunction[IRP_MJ_CLOSE] = open_close;
	driver->MajorFunction[IRP_MJ_CLEANUP] = open_close;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ioctl;
	driver->MajorFunction[IRP_MJ_PNP] = pnp;
	driver->DriverUnload = unload;
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	return STATUS_SUCCESS;
}
