// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Share access with links, controllers, stream files, APCs, RCU, and the cache of files
 */
#include <ntifs.h>
#include <ntddk.h>
#include "testddi.h"

#define TAG 'oidd'

typedef struct _LINK_SHARE_ACCESS {
	ULONG OpenCount, Deleters, SharedDelete;
} LINK_SHARE_ACCESS;

#define UPDATE			0x1
#define DONT_UPDATE_FILE	0x2
#define DONT_CHECK_READ		0x4
#define DONT_CHECK_WRITE	0x8
#define DONT_CHECK_DELETE	0x10
#define FORCE_CHECK		0x20
#define FORCE_USING_SCB		0x40
#define NON_PRIMARY_STREAM	0x80
#define NO_WRITE_PERMISSION	0x80000000

typedef struct _KE_SRCU_LOCK {
	ULONG_PTR Placeholder[2];
} KE_SRCU_LOCK;
struct _KSRCU;

typedef struct {
	USHORT Size, Flags;
	DEVICE_OBJECT *TargetDeviceObject;
} STREAM_FILE_OPTIONS;

typedef void (NTAPI *kernel_routine)(PRKAPC, PKNORMAL_ROUTINE *, PVOID *, PVOID *, PVOID *);

NTSTATUS NTAPI IoCheckLinkShareAccess(ACCESS_MASK, ULONG, FILE_OBJECT *, SHARE_ACCESS *, LINK_SHARE_ACCESS *, ULONG);
void NTAPI IoSetLinkShareAccess(ACCESS_MASK, ULONG, FILE_OBJECT *, SHARE_ACCESS *, LINK_SHARE_ACCESS *, ULONG);
void NTAPI IoUpdateLinkShareAccess(FILE_OBJECT *, SHARE_ACCESS *, LINK_SHARE_ACCESS *);
void NTAPI IoUpdateLinkShareAccessEx(FILE_OBJECT *, SHARE_ACCESS *, LINK_SHARE_ACCESS *, ULONG);
void NTAPI IoRemoveLinkShareAccess(FILE_OBJECT *, SHARE_ACCESS *, LINK_SHARE_ACCESS *);
void NTAPI IoRemoveLinkShareAccessEx(FILE_OBJECT *, SHARE_ACCESS *, LINK_SHARE_ACCESS *, ULONG);
BOOLEAN NTAPI IoIsValidIrpStatus(NTSTATUS);
IRP *NTAPI IoAllocateIrpEx(DEVICE_OBJECT *, CCHAR, BOOLEAN);
NTSTATUS NTAPI IoCreateStreamFileObjectEx2(STREAM_FILE_OPTIONS *, FILE_OBJECT *, DEVICE_OBJECT *, FILE_OBJECT **, HANDLE *);
void NTAPI KeInitializeApc(PRKAPC, PRKTHREAD, int, kernel_routine, PVOID, PKNORMAL_ROUTINE, KPROCESSOR_MODE, PVOID);
BOOLEAN NTAPI KeInsertQueueApc(PRKAPC, PVOID, PVOID, KPRIORITY);
BOOLEAN NTAPI KeRemoveQueueApc(PRKAPC);
void NTAPI KeRcuReadLock(void);
void NTAPI KeRcuReadUnlock(void);
void NTAPI KeRcuSynchronize(void);
struct _KSRCU *NTAPI KeSrcuAllocate(ULONG);
void NTAPI KeSrcuFree(struct _KSRCU *);
void NTAPI KeSrcuReadLock(struct _KSRCU *, KE_SRCU_LOCK *);
void NTAPI KeSrcuReadUnlock(struct _KSRCU *, KE_SRCU_LOCK *);
void NTAPI KeSrcuSynchronize(struct _KSRCU *);
BOOLEAN NTAPI FsRtlIsNameInUnUpcasedExpression(UNICODE_STRING *, UNICODE_STRING *, BOOLEAN, WCHAR *);
NTSTATUS NTAPI FsRtlQueryCachedVdl(FILE_OBJECT *, LONGLONG *);
NTSTATUS NTAPI FsRtlMdlReadEx(FILE_OBJECT *, LARGE_INTEGER *, ULONG, ULONG, MDL **, IO_STATUS_BLOCK *);
NTSTATUS NTAPI FsRtlPrepareMdlWriteEx(FILE_OBJECT *, LARGE_INTEGER *, ULONG, ULONG, MDL **, IO_STATUS_BLOCK *);
BOOLEAN NTAPI MmForceSectionClosedEx(PSECTION_OBJECT_POINTERS, ULONG);
NTSTATUS NTAPI MmMapMdl(MDL *, ULONG, void (NTAPI *)(void *, void *), void *);
NTSTATUS NTAPI NtCopyFileChunk(HANDLE, HANDLE, HANDLE, IO_STATUS_BLOCK *, ULONG, LARGE_INTEGER *, LARGE_INTEGER *,
			       ULONG *, ULONG *, ULONG);

static NTSTATUS complete(IRP *irp, NTSTATUS status, ULONG_PTR information)
{
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = information;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

/* a volume whose files are all the same one, with a cache */
struct volume {
	struct test_device header;
	SECTION_OBJECT_POINTERS pointers;
	FSRTL_COMMON_FCB_HEADER fcb;
	UCHAR data[4 * PAGE_SIZE];
	FILE_OBJECT *reader;		/* whose request was the last one */
	LONG reads, writes, mdl_reads, mdl_writes;
};

static NTSTATUS volume_dispatch(DEVICE_OBJECT *device, IRP *irp)
{
	struct volume *volume = device->DeviceExtension;
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	LARGE_INTEGER offset;
	ULONG length;
	void *buffer;

	if (stack->MajorFunction != IRP_MJ_READ && stack->MajorFunction != IRP_MJ_WRITE)
		return complete(irp, stack->MajorFunction == IRP_MJ_CLEANUP || stack->MajorFunction == IRP_MJ_CLOSE ?
				STATUS_SUCCESS : STATUS_INVALID_DEVICE_REQUEST, 0);
	offset = stack->Parameters.Read.ByteOffset;
	length = stack->Parameters.Read.Length;
	if (stack->MinorFunction & IRP_MN_MDL) {
		IO_STATUS_BLOCK io = { };

		if (stack->MajorFunction == IRP_MJ_READ) {
			volume->mdl_reads++;
			CcMdlRead(stack->FileObject, &offset, length, &irp->MdlAddress, &io);
		} else {
			volume->mdl_writes++;
			CcPrepareMdlWrite(stack->FileObject, &offset, length, &irp->MdlAddress, &io);
		}
		return complete(irp, io.Status, io.Information);
	}
	if ((ULONGLONG)offset.QuadPart >= sizeof(volume->data))
		return complete(irp, STATUS_END_OF_FILE, 0);
	length = min(length, sizeof(volume->data) - offset.LowPart);
	buffer = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority);
	volume->reader = stack->FileObject;
	if (stack->MajorFunction == IRP_MJ_READ) {
		InterlockedIncrement(&volume->reads);
		RtlCopyMemory(buffer, volume->data + offset.LowPart, length);
	} else {
		InterlockedIncrement(&volume->writes);
		RtlCopyMemory(volume->data + offset.LowPart, buffer, length);
	}
	return complete(irp, STATUS_SUCCESS, length);
}

static DEVICE_OBJECT *create_volume(void)
{
	DEVICE_OBJECT *device;
	struct volume *volume;
	NTSTATUS status;
	int i;

	status = IoCreateDevice(test_driver, sizeof(*volume), NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &device);
	CHECK(!status, "status %lx", status);
	volume = device->DeviceExtension;
	RtlZeroMemory(volume, sizeof(*volume));
	volume->header.dispatch = volume_dispatch;
	for (i = 0; i < (int)sizeof(volume->data); i++)
		volume->data[i] = i ^ i >> 8;
	volume->fcb.AllocationSize.QuadPart = volume->fcb.FileSize.QuadPart =
		volume->fcb.ValidDataLength.QuadPart = sizeof(volume->data);
	device->Flags |= DO_DIRECT_IO;
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	return device;
}

static FILE_OBJECT *open_file(DEVICE_OBJECT *device)
{
	struct volume *volume = device->DeviceExtension;
	FILE_OBJECT *file = IoCreateStreamFileObjectLite(NULL, device);

	file->FsContext = &volume->fcb;
	file->SectionObjectPointer = &volume->pointers;
	file->ReadAccess = file->WriteAccess = TRUE;
	return file;
}

static void check_share(int line, const SHARE_ACCESS *share, const LINK_SHARE_ACCESS *link, ULONG opens,
			ULONG deleters, ULONG shared_delete, ULONG link_opens, ULONG link_deleters, ULONG link_shared)
{
	CHECK(share->OpenCount == opens && share->Deleters == deleters && share->SharedDelete == shared_delete,
	      "line %d: %lu %lu %lu", line, share->OpenCount, share->Deleters, share->SharedDelete);
	CHECK(link->OpenCount == link_opens && link->Deleters == link_deleters && link->SharedDelete == link_shared,
	      "line %d: %lu %lu %lu", line, link->OpenCount, link->Deleters, link->SharedDelete);
}
#define check_share(...) check_share(__LINE__, __VA_ARGS__)

static void test_link_share(void)
{
	DEVICE_OBJECT *device = create_volume();
	FILE_OBJECT *a = IoCreateStreamFileObjectLite(NULL, device), *b = IoCreateStreamFileObjectLite(NULL, device);
	LINK_SHARE_ACCESS link1 = { 9, 9, 9 }, link2 = { };
	SHARE_ACCESS share;
	NTSTATUS status;

	/* somebody has it open by the first name, and doesn't allow to delete that */
	IoSetLinkShareAccess(FILE_READ_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, a, &share, &link1, 0);
	CHECK(a->ReadAccess && !a->WriteAccess && !a->DeleteAccess);
	CHECK(a->SharedRead && a->SharedWrite && !a->SharedDelete);
	check_share(&share, &link1, 1, 0, 0, 1, 0, 0);
	status = IoCheckLinkShareAccess(DELETE, 7, b, &share, &link1, UPDATE);
	CHECK(status == STATUS_SHARING_VIOLATION, "status %lx", status);
	/* another name of the file can go */
	status = IoCheckLinkShareAccess(DELETE, 7, b, &share, &link2, UPDATE);
	CHECK(!status, "status %lx", status);
	CHECK(!b->ReadAccess && b->DeleteAccess);
	check_share(&share, &link1, 2, 1, 1, 1, 0, 0);
	check_share(&share, &link2, 2, 1, 1, 1, 1, 1);
	IoRemoveLinkShareAccess(b, &share, &link2);
	check_share(&share, &link2, 1, 0, 0, 0, 0, 0);
	IoUpdateLinkShareAccess(b, &share, &link2);
	check_share(&share, &link2, 2, 1, 1, 1, 1, 1);
	/* and who opens that name must agree with it */
	status = IoCheckLinkShareAccess(FILE_READ_DATA, FILE_SHARE_READ, a, &share, &link2, DONT_UPDATE_FILE);
	CHECK(status == STATUS_SHARING_VIOLATION, "status %lx", status);
	status = IoCheckLinkShareAccess(FILE_READ_DATA, FILE_SHARE_READ, a, &share, &link1, DONT_UPDATE_FILE);
	CHECK(!status, "status %lx", status);
	CHECK(a->SharedWrite);
	status = IoCheckLinkShareAccess(FILE_READ_DATA, FILE_SHARE_READ, a, &share, &link1,
					DONT_UPDATE_FILE | FORCE_USING_SCB);
	CHECK(status == STATUS_SHARING_VIOLATION, "status %lx", status);
	status = IoCheckLinkShareAccess(FILE_READ_DATA, FILE_SHARE_READ, a, &share, &link2,
					DONT_UPDATE_FILE | DONT_CHECK_DELETE);
	CHECK(!status, "status %lx", status);
	IoRemoveLinkShareAccess(b, &share, &link2);

	/* streams have no such names */
	status = IoCheckLinkShareAccess(DELETE, 7, b, &share, &link2, UPDATE | NON_PRIMARY_STREAM);
	CHECK(status == STATUS_SHARING_VIOLATION, "status %lx", status);
	IoUpdateLinkShareAccessEx(b, &share, &link2, NON_PRIMARY_STREAM);
	check_share(&share, &link2, 2, 1, 1, 0, 0, 0);
	IoRemoveLinkShareAccessEx(b, &share, &link2, NON_PRIMARY_STREAM);
	check_share(&share, &link2, 1, 0, 0, 0, 0, 0);

	/* what isn't checked */
	IoSetLinkShareAccess(FILE_READ_DATA | FILE_WRITE_DATA, 0, a, &share, &link1, 0);
	status = IoCheckLinkShareAccess(FILE_READ_DATA, 7, b, &share, &link1, DONT_CHECK_WRITE);
	CHECK(status == STATUS_SHARING_VIOLATION, "status %lx", status);
	status = IoCheckLinkShareAccess(FILE_READ_DATA, 7, b, &share, &link1, DONT_CHECK_READ);
	CHECK(!status, "status %lx", status);
	status = IoCheckLinkShareAccess(FILE_READ_ATTRIBUTES, 0, b, &share, &link1, 0);
	CHECK(!status, "status %lx", status);
	status = IoCheckLinkShareAccess(FILE_READ_ATTRIBUTES, 0, b, &share, &link1, FORCE_CHECK);
	CHECK(status == STATUS_SHARING_VIOLATION, "status %lx", status);
	/* those who may not write can't lock others out */
	IoSetLinkShareAccess(FILE_READ_DATA, 0, a, &share, &link1, NO_WRITE_PERMISSION);
	CHECK(share.SharedRead == 1 && !share.SharedWrite);
	/* the functions without links are the same */
	IoSetShareAccess(FILE_WRITE_DATA, FILE_SHARE_READ, a, &share);
	CHECK(share.OpenCount == 1 && share.Writers == 1 && share.SharedRead == 1 && !share.SharedWrite);
	status = IoCheckShareAccess(FILE_READ_DATA, FILE_SHARE_READ, b, &share, TRUE);
	CHECK(status == STATUS_SHARING_VIOLATION && share.OpenCount == 1, "status %lx", status);
	status = IoCheckShareAccess(FILE_READ_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, b, &share, TRUE);
	CHECK(!status && share.OpenCount == 2 && share.Readers == 1, "status %lx", status);
	IoRemoveShareAccess(b, &share);
	CHECK(share.OpenCount == 1 && !share.Readers);

	ObDereferenceObject(a);
	ObDereferenceObject(b);
	IoDeleteDevice(device);
}

static struct {
	DEVICE_OBJECT *devices[8];
	IO_ALLOCATION_ACTION action;
	int count;
} controlled;

static IO_ALLOCATION_ACTION NTAPI control(DEVICE_OBJECT *device, IRP *irp, void *base, void *context)
{
	CHECK(!base);
	CHECK(context == &controlled + 1, "%p", context);
	CHECK(irp == device->CurrentIrp);
	if (controlled.count < 8)
		controlled.devices[controlled.count++] = device;
	return controlled.action;
}

static void test_controller(void)
{
	DEVICE_OBJECT *devices[3];
	CONTROLLER_OBJECT *controller = IoCreateController(100);
	UCHAR *extension;
	NTSTATUS status;
	KIRQL irql;
	int i;

	CHECK(controller != NULL);
	if (!controller)
		return;
	extension = controller->ControllerExtension;
	CHECK(controller->Size == sizeof(*controller) + 100, "size %d", controller->Size);
	for (i = 0; i < 100; i++)
		CHECK(!extension[i]);
	for (i = 0; i < 3; i++) {
		status = IoCreateDevice(test_driver, 0, NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &devices[i]);
		CHECK(!status, "status %lx", status);
		devices[i]->CurrentIrp = (IRP *)(ULONG_PTR)(0x1000 + i);
	}
	KeRaiseIrql(DISPATCH_LEVEL, &irql);
	controlled.count = 0;
	controlled.action = KeepObject;
	for (i = 0; i < 3; i++)
		IoAllocateController(controller, devices[i], control, &controlled + 1);
	CHECK(controlled.count == 1 && controlled.devices[0] == devices[0], "%d", controlled.count);
	IoFreeController(controller);
	CHECK(controlled.count == 2 && controlled.devices[1] == devices[1], "%d", controlled.count);
	/* one that doesn't keep it passes it on */
	IoAllocateController(controller, devices[0], control, &controlled + 1);
	controlled.action = DeallocateObject;
	IoFreeController(controller);
	CHECK(controlled.count == 4 && controlled.devices[2] == devices[2] && controlled.devices[3] == devices[0],
	      "%d", controlled.count);
	IoAllocateController(controller, devices[1], control, &controlled + 1);
	IoAllocateController(controller, devices[2], control, &controlled + 1);
	CHECK(controlled.count == 6, "%d", controlled.count);
	KeLowerIrql(irql);
	for (i = 0; i < 3; i++) {
		devices[i]->CurrentIrp = NULL;
		IoDeleteDevice(devices[i]);
	}
	IoDeleteController(controller);
	CHECK(!IoCreateController(0x10000));
}

static void test_irp(void)
{
	static const struct {
		NTSTATUS status;
		BOOLEAN valid;
	} status[] = {
		{ STATUS_SUCCESS, TRUE }, { STATUS_PENDING, TRUE }, { STATUS_ACCESS_DENIED, TRUE },
		{ STATUS_BUFFER_OVERFLOW, TRUE }, { STATUS_REPARSE, TRUE }, { 0xe0001234, TRUE },
		{ 0xc0000000, FALSE }, { 0xd0000022, FALSE },
	};
	DEVICE_OBJECT *device = create_volume();
	IRP *irp;
	int i;

	for (i = 0; i < ARRAYSIZE(status); i++)
		CHECK(IoIsValidIrpStatus(status[i].status) == status[i].valid, "%lx", status[i].status);
	irp = IoAllocateIrpEx(device, 3, FALSE);
	CHECK(irp && irp->Type == IO_TYPE_IRP && irp->StackCount == 3);
	if (irp)
		IoFreeIrp(irp);
	IoDeleteDevice(device);
}

static void test_stream_file(void)
{
	STREAM_FILE_OPTIONS options = { sizeof(options) };
	DEVICE_OBJECT *device = create_volume();
	FILE_OBJECT *file, *other;
	NTSTATUS status;
	HANDLE handle;
	void *object;

	handle = NULL;
	status = IoCreateStreamFileObjectEx2(&options, NULL, device, &file, &handle);
	CHECK(!status && file, "status %lx", status);
	CHECK(file->Type == IO_TYPE_FILE && file->DeviceObject == device && (file->Flags & FO_STREAM_FILE));
	if (handle) {	/* Wine doesn't have any yet */
		status = ObReferenceObjectByHandle(handle, 0, (POBJECT_TYPE)IoFileObjectType, KernelMode, &object, NULL);
		CHECK(!status && object == file, "status %lx", status);
		if (!status)
			ObDereferenceObject(object);
		ZwClose(handle);
	}
	status = IoCreateStreamFileObjectEx2(&options, file, NULL, &other, NULL);
	CHECK(!status && other && other->DeviceObject == device, "status %lx", status);
	ObDereferenceObject(other);
	ObDereferenceObject(file);

	options.Flags = 2;	/* no handle, no cleanup */
	handle = (HANDLE)1;
	status = IoCreateStreamFileObjectEx2(&options, NULL, device, &file, &handle);
	CHECK(!status && file && !handle, "status %lx", status);
	ObDereferenceObject(file);
	options.Flags = 0;
	status = IoCreateStreamFileObjectEx2(&options, NULL, NULL, &file, NULL);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	options.Size--;
	status = IoCreateStreamFileObjectEx2(&options, NULL, device, &file, NULL);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	IoDeleteDevice(device);
}

struct apc_test {
	KAPC apc;
	KSEMAPHORE done;	/* two of them may have run before the first wait */
	LONG kernel, normal;
};

static void NTAPI apc_kernel(PRKAPC apc, PKNORMAL_ROUTINE *routine, PVOID *context, PVOID *arg1, PVOID *arg2)
{
	struct apc_test *test = CONTAINING_RECORD(apc, struct apc_test, apc);

	InterlockedIncrement(&test->kernel);
}

static void NTAPI apc_normal(PVOID context, PVOID arg1, PVOID arg2)
{
	struct apc_test *test = context;

	CHECK(arg1 == (void *)5 && arg2 == (void *)6);
	InterlockedIncrement(&test->normal);
	KeReleaseSemaphore(&test->done, 0, 1, FALSE);
}

static void test_apc(void)
{
	struct apc_test *test = ExAllocatePoolWithTag(NonPagedPool, sizeof(*test), TAG);
	LARGE_INTEGER timeout;
	int i, inserted = 0, removed = 0;
	NTSTATUS status;
	KIRQL irql;

	timeout.QuadPart = -10 * 10000000ll;
	RtlZeroMemory(test, sizeof(*test));
	KeInitializeSemaphore(&test->done, 0, 1000);
	KeInitializeApc(&test->apc, KeGetCurrentThread(), 0, apc_kernel, NULL, apc_normal, KernelMode, test);
	CHECK(!KeRemoveQueueApc(&test->apc));
	/* either it runs or it's taken back */
	for (i = 0; i < 500; i++) {
		BOOLEAN ret;

		KeRaiseIrql(APC_LEVEL, &irql);
		ret = KeInsertQueueApc(&test->apc, (void *)5, (void *)6, 0);
		CHECK(ret);
		inserted += ret;
		if (i % 2 && KeInsertQueueApc(&test->apc, (void *)5, (void *)6, 0)) {
			/* only if the first one isn't in the queue any more */
			inserted++;
			status = KeWaitForSingleObject(&test->done, Executive, KernelMode, FALSE, &timeout);
			CHECK(!status, "%d: status %lx", i, status);
		}
		ret = KeRemoveQueueApc(&test->apc);
		KeLowerIrql(irql);
		if (ret) {
			removed++;
			CHECK(!test->apc.Inserted);
			continue;
		}
		status = KeWaitForSingleObject(&test->done, Executive, KernelMode, TRUE, &timeout);
		CHECK(!status, "%d: status %lx", i, status);
		CHECK(!KeRemoveQueueApc(&test->apc));
	}
	CHECK(inserted >= 500 && test->normal + removed == inserted, "%ld + %d, %d", test->normal, removed, inserted);
	CHECK(test->kernel == test->normal, "%ld %ld", test->kernel, test->normal);
	KeInsertQueueApc(&test->apc, (void *)5, (void *)6, 0);
	status = KeWaitForSingleObject(&test->done, Executive, KernelMode, TRUE, &timeout);
	CHECK(!status, "status %lx", status);
	ExFreePool(test);
}

/* readers look at an object that a writer replaces and destroys */
struct rcu_test {
	struct _KSRCU *rcu;		/* NULL for the one of the system */
	LONG *volatile current;
	volatile LONG stop, reads, bad;
};

static void read_lock(struct rcu_test *test, KE_SRCU_LOCK *lock)
{
	if (test->rcu)
		KeSrcuReadLock(test->rcu, lock);
	else
		KeRcuReadLock();
}

static void read_unlock(struct rcu_test *test, KE_SRCU_LOCK *lock)
{
	if (test->rcu)
		KeSrcuReadUnlock(test->rcu, lock);
	else
		KeRcuReadUnlock();
}

static void rcu_reader(void *arg)
{
	struct rcu_test *test = arg;
	KE_SRCU_LOCK lock, inner;
	LONG *object, i;

	while (!test->stop) {
		read_lock(test, &lock);
		object = test->current;
		if (*object != 0x1234)
			InterlockedIncrement(&test->bad);
		read_lock(test, &inner);
		for (i = 0; i < 50; i++)
			YieldProcessor();
		read_unlock(test, &inner);
		if (*object != 0x1234)
			InterlockedIncrement(&test->bad);
		read_unlock(test, &lock);
		InterlockedIncrement(&test->reads);
	}
}

static void check_rcu(struct _KSRCU *rcu)
{
	struct rcu_test test = { rcu };
	void *threads[4];
	LONG *old, *object, rounds = 0;
	LARGE_INTEGER start, now;
	int i;

	test.current = ExAllocatePoolWithTag(NonPagedPool, sizeof(LONG), TAG);
	*test.current = 0x1234;
	for (i = 0; i < 4; i++)
		threads[i] = start_thread(rcu_reader, &test);
	KeQuerySystemTime(&start);
	do {
		object = ExAllocatePoolWithTag(NonPagedPool, sizeof(LONG), TAG);
		*object = 0x1234;
		old = InterlockedExchangePointer((void **)&test.current, object);
		if (rcu)
			KeSrcuSynchronize(rcu);
		else
			KeRcuSynchronize();
		*old = 0;
		ExFreePool(old);
		rounds++;
		KeQuerySystemTime(&now);
	} while (now.QuadPart - start.QuadPart < 5000000 || test.reads < 100);
	test.stop = 1;
	for (i = 0; i < 4; i++)
		CHECK(wait_thread(threads[i], 60000));
	CHECK(!test.bad, "%ld of %ld", test.bad, test.reads);
	CHECK(rounds > 1, "%ld", rounds);
	ExFreePool(test.current);
}

static void rcu_writer(void *arg)
{
	struct rcu_test *test = arg;

	if (test->rcu)
		KeSrcuSynchronize(test->rcu);
	else
		KeRcuSynchronize();
	test->stop = 1;
}

static void check_rcu_wait(struct _KSRCU *rcu)
{
	struct rcu_test test = { rcu };
	KE_SRCU_LOCK lock;
	void *thread;

	read_lock(&test, &lock);
	thread = start_thread(rcu_writer, &test);
	sleep_ms(200);
	CHECK(!test.stop);
	read_unlock(&test, &lock);
	CHECK(wait_thread(thread, 60000) && test.stop);
}

static void test_rcu(void)
{
	struct _KSRCU *rcu;
	KE_SRCU_LOCK lock;
	KIRQL irql;
	int i;

	irql = KeGetCurrentIrql();
	KeRcuReadLock();
	CHECK(KeGetCurrentIrql() == DISPATCH_LEVEL, "%d", KeGetCurrentIrql());
	KeRcuReadUnlock();
	CHECK(KeGetCurrentIrql() == irql);
	check_rcu(NULL);
	check_rcu_wait(NULL);
	rcu = KeSrcuAllocate(TAG);
	CHECK(rcu != NULL);
	check_rcu(rcu);
	check_rcu_wait(rcu);
	KeSrcuFree(rcu);
	for (i = 0; i < 200; i++) {
		rcu = KeSrcuAllocate(TAG);
		KeSrcuReadLock(rcu, &lock);
		KeSrcuReadUnlock(rcu, &lock);
		KeSrcuFree(rcu);
	}
}

static void test_expression(void)
{
	static const struct {
		const WCHAR *expression, *name;
		BOOLEAN ignore, match;
	} tests[] = {
		{ L"*.txt", L"FILE.TXT", TRUE, TRUE }, { L"*.TXT", L"file.txt", TRUE, TRUE },
		{ L"*.txt", L"FILE.TXT", FALSE, FALSE }, { L"*.txt", L"file.txt", FALSE, TRUE },
		{ L"\x00e4?c", L"\x00c4" L"bC", TRUE, TRUE }, { L"a*", L"BA", TRUE, FALSE },
	};
	UNICODE_STRING expression, name;
	int i;

	for (i = 0; i < ARRAYSIZE(tests); i++) {
		RtlInitUnicodeString(&expression, tests[i].expression);
		RtlInitUnicodeString(&name, tests[i].name);
		CHECK(FsRtlIsNameInUnUpcasedExpression(&expression, &name, tests[i].ignore, NULL) == tests[i].match, "%d", i);
	}
}

static BOOLEAN NTAPI acquire_lazy(void *context, BOOLEAN wait)
{
	return TRUE;
}

static void NTAPI release_lazy(void *context)
{
}

static CACHE_MANAGER_CALLBACKS callbacks = { acquire_lazy, release_lazy, acquire_lazy, release_lazy };

static void test_file_cache(void)
{
	DEVICE_OBJECT *device = create_volume();
	struct volume *volume = device->DeviceExtension;
	FILE_OBJECT *file = open_file(device), *other = open_file(device), *stranger = open_file(device);
	SECTION_OBJECT_POINTERS none = { };
	CC_FILE_SIZES sizes;
	LARGE_INTEGER offset, size;
	LONGLONG valid;
	IO_STATUS_BLOCK io;
	NTSTATUS status;
	MDL *mdl;
	UCHAR *data, small[5];
	int i;

	CHECK(FsRtlOplockKeysEqual(file, file));
	CHECK(!FsRtlOplockKeysEqual(file, other));
	CHECK(!FsRtlOplockKeysEqual(file, NULL));
	CHECK(!NT_SUCCESS(FsRtlQueryCachedVdl(file, &valid)));
	sizes.AllocationSize = sizes.FileSize = sizes.ValidDataLength = volume->fcb.FileSize;
	sizes.ValidDataLength.QuadPart = 5000;
	CcInitializeCacheMap(file, &sizes, FALSE, &callbacks, volume);
	valid = 0;
	status = FsRtlQueryCachedVdl(file, &valid);
	CHECK(!status && valid == 5000, "status %lx, %lld", status, valid);
	CcUninitializeCacheMap(file, NULL, NULL);
	sizes.ValidDataLength = sizes.FileSize;
	CcInitializeCacheMap(file, &sizes, FALSE, &callbacks, volume);

	/* the driver has no functions for it, so it gets a request */
	offset.QuadPart = PAGE_SIZE + 100;
	status = FsRtlMdlReadEx(file, &offset, 300, 0, &mdl, &io);
	CHECK(!status && !io.Status && io.Information == 300 && mdl, "status %lx, %Iu", status, io.Information);
	CHECK(volume->mdl_reads == 1);
	if (mdl) {
		data = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
		for (i = 0; i < 300; i++)
			CHECK(data[i] == volume->data[PAGE_SIZE + 100 + i], "%d", i);
		CcMdlReadComplete(file, mdl);
	}
	CHECK(volume->reader == file);
	status = FsRtlPrepareMdlWriteEx(file, &offset, 200, 0, &mdl, &io);
	CHECK(!status && io.Information == 200 && mdl, "status %lx, %Iu", status, io.Information);
	CHECK(volume->mdl_writes == 1);
	if (mdl) {
		data = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
		for (i = 0; i < 200; i++)
			data[i] = 0x55;
		CcMdlWriteComplete(file, &offset, mdl);
	}
	CcFlushCache(&volume->pointers, NULL, 0, &io);
	CHECK(!io.Status, "status %lx", io.Status);
	CHECK(volume->data[PAGE_SIZE + 99] != 0x55 && volume->data[PAGE_SIZE + 100] == 0x55 &&
	      volume->data[PAGE_SIZE + 299] == 0x55 && volume->data[PAGE_SIZE + 300] != 0x55);
	CHECK(volume->reader == file);

	/* another object takes over the work for the cache */
	stranger->SectionObjectPointer = &none;
	status = FsRtlChangeBackingFileObject(file, stranger, 2, 0);
	CHECK(status == STATUS_INVALID_PARAMETER_2, "status %lx", status);
	status = FsRtlChangeBackingFileObject(file, other, 3, 0);
	CHECK(status == STATUS_INVALID_PARAMETER_3, "status %lx", status);
	status = FsRtlChangeBackingFileObject(file, other, 2, 1);
	CHECK(status == STATUS_INVALID_PARAMETER_4, "status %lx", status);
	status = FsRtlChangeBackingFileObject(file, other, 2, 0);
	CHECK(!status, "status %lx", status);
	offset.QuadPart = 2 * PAGE_SIZE + 10;
	CHECK(CcCopyRead(file, &offset, 5, TRUE, small, &io));
	CHECK(volume->reader == other && !memcmp(small, volume->data + offset.LowPart, 5), "%p %p", volume->reader, file);
	CHECK(CcCopyWrite(file, &offset, 5, TRUE, "12345"));
	CcFlushCache(&volume->pointers, NULL, 0, &io);
	CHECK(!io.Status && !memcmp(volume->data + offset.LowPart, "12345", 5), "status %lx", io.Status);
	status = FsRtlChangeBackingFileObject(NULL, file, 2, 0);
	CHECK(!status, "status %lx", status);
	offset.QuadPart = 3 * PAGE_SIZE;
	CHECK(CcCopyRead(file, &offset, 5, TRUE, small, &io));
	CHECK(volume->reader == file && !memcmp(small, volume->data + offset.LowPart, 5), "%p %p", volume->reader, other);
	status = FsRtlChangeBackingFileObject(file, other, 0, 0);	/* there's no section */
	CHECK(!status, "status %lx", status);

	CHECK(MmForceSectionClosedEx(&volume->pointers, 3));
	size.QuadPart = 0;
	CcUninitializeCacheMap(file, &size, NULL);
	stranger->SectionObjectPointer = NULL;
	ObDereferenceObject(file);
	ObDereferenceObject(other);
	ObDereferenceObject(stranger);
	sleep_ms(50);
	IoDeleteDevice(device);
}

struct mapping {
	UCHAR *expected;
	int calls;
};

static void NTAPI use_mapping(void *context, void *addr)
{
	struct mapping *mapping = context;

	mapping->calls++;
	CHECK(RtlCompareMemory(addr, mapping->expected, 100) == 100);
	((UCHAR *)addr)[7] = 0x77;
}

static void test_memory(void)
{
	UCHAR *pool = ExAllocatePoolWithTag(NonPagedPool, 3 * PAGE_SIZE, TAG), expected[100];
	struct mapping mapping = { expected };
	MDL *mdl = IoAllocateMdl(pool + 50, 2 * PAGE_SIZE, FALSE, FALSE, NULL);
	PERESOURCE resource;
	NTSTATUS status;
	int i;

	for (i = 0; i < 100; i++)
		expected[i] = pool[50 + i] = i * 3;
	MmProbeAndLockPages(mdl, KernelMode, IoWriteAccess);
	status = MmMapMdl(mdl, PAGE_READWRITE, use_mapping, &mapping);
	CHECK(!status && mapping.calls == 1, "status %lx", status);
	CHECK(pool[57] == 0x77);
	CHECK(!(mdl->MdlFlags & MDL_MAPPED_TO_SYSTEM_VA));
	MmUnlockPages(mdl);
	IoFreeMdl(mdl);
	ExFreePool(pool);

	for (i = 0; i < 40; i++) {
		resource = FsRtlAllocateResource();
		KeEnterCriticalRegion();
		CHECK(ExAcquireResourceExclusiveLite(resource, TRUE));
		CHECK(ExIsResourceAcquiredExclusiveLite(resource));
		ExReleaseResourceLite(resource);
		KeLeaveCriticalRegion();
	}
}

static HANDLE create_temp_file(const WCHAR *path)
{
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name;
	IO_STATUS_BLOCK io;
	HANDLE file = NULL;
	NTSTATUS status;

	RtlInitUnicodeString(&name, path);
	InitializeObjectAttributes(&attr, &name, OBJ_KERNEL_HANDLE, NULL, NULL);
	status = ZwCreateFile(&file, GENERIC_READ | GENERIC_WRITE | DELETE | SYNCHRONIZE, &attr, &io, NULL, 0, 0,
			      FILE_SUPERSEDE, FILE_SYNCHRONOUS_IO_NONALERT | FILE_DELETE_ON_CLOSE, NULL, 0);
	CHECK(!status, "status %lx", status);
	return file;
}

static void test_copy_chunk(void)
{
	HANDLE from = create_temp_file(L"\\??\\C:\\windows\\temp\\ddi1.tmp");
	HANDLE to = create_temp_file(L"\\??\\C:\\windows\\temp\\ddi2.tmp");
	ULONG size = 700000, i, *data = ExAllocatePoolWithTag(PagedPool, size, TAG);
	LARGE_INTEGER offset, dest;
	IO_STATUS_BLOCK io;
	NTSTATUS status;

	for (i = 0; i < size / 4; i++)
		data[i] = i * 7;
	offset.QuadPart = 0;
	status = ZwWriteFile(from, NULL, NULL, NULL, &io, data, size, &offset, NULL);
	CHECK(!status, "status %lx", status);
	offset.QuadPart = 4000;
	dest.QuadPart = 8000;
	status = NtCopyFileChunk(from, to, NULL, &io, 600000, &offset, &dest, NULL, NULL, 0);
	CHECK(!status && io.Information == 600000, "status %lx, %Iu", status, io.Information);
	RtlZeroMemory(data, size);
	status = ZwReadFile(to, NULL, NULL, NULL, &io, data, size, &dest, NULL);
	CHECK(!status && io.Information == 600000, "status %lx, %Iu", status, io.Information);
	for (i = 0; i < 150000 && data[i] == (i + 1000) * 7; i++)
		;
	CHECK(i == 150000, "%lu", i);
	/* less than wanted, and nothing */
	offset.QuadPart = size - 1000;
	status = NtCopyFileChunk(from, to, NULL, &io, 5000, &offset, &dest, NULL, NULL, 0);
	CHECK(!status && io.Information == 1000, "status %lx, %Iu", status, io.Information);
	offset.QuadPart = size;
	status = NtCopyFileChunk(from, to, NULL, &io, 5000, &offset, &dest, NULL, NULL, 0);
	CHECK(status == STATUS_END_OF_FILE, "status %lx", status);
	offset.QuadPart = 0;
	status = NtCopyFileChunk(from, to, NULL, &io, 5000, &offset, &dest, NULL, NULL, 0x80);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	ZwClose(from);
	ZwClose(to);
	ExFreePool(data);
}

const struct test io_tests[] = {
	{ "test_link_share", test_link_share },
	{ "test_controller", test_controller },
	{ "test_irp", test_irp },
	{ "test_stream_file", test_stream_file },
	{ "test_apc", test_apc },
	{ "test_rcu", test_rcu },
	{ "test_expression", test_expression },
	{ "test_file_cache", test_file_cache },
	{ "test_memory", test_memory },
	{ "test_copy_chunk", test_copy_chunk },
	{ NULL }
};
