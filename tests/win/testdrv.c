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
	if (p + strlen(what) + 12 > end)
		return;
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

static void NTAPI self_test(void *context)
{
	test_memory();
	test_irql();
	test_threads();
	test_locks();
	test_system();
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
	PsTerminateSystemThread(STATUS_SUCCESS);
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

	switch (stack->Parameters.DeviceIoControl.IoControlCode) {
	case IOCTL_SELF_TEST: {
		KEVENT finished;
		HANDLE thread;

		if (out < sizeof(struct report))
			break;
		report = buf;
		RtlZeroMemory(report, sizeof(*report));
		KeInitializeEvent(&finished, NotificationEvent, FALSE);
		status = PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, NULL, NULL, NULL, self_test, &finished);
		if (status)
			break;
		KeWaitForSingleObject(&finished, Executive, KernelMode, FALSE, NULL);
		ZwClose(thread);
		size = sizeof(struct report);
		break;
	}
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
	irp->IoStatus.Status = STATUS_SUCCESS;
	irp->IoStatus.Information = 0;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return STATUS_SUCCESS;
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	protect(0);
	watch(FALSE);
	IoDeleteSymbolicLink(&link_name);
	IoDeleteDevice(device);
	ExFreePoolWithTag(events, TAG);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *registry)
{
	NTSTATUS status;

	RtlInitUnicodeString(&device_name, L"\\Device\\LswTest");
	RtlInitUnicodeString(&link_name, L"\\DosDevices\\LswTest");
	KeInitializeSpinLock(&event_lock);
	events = ExAllocatePoolWithTag(NonPagedPool, event_max * sizeof(*events), TAG);
	if (!events)
		return STATUS_NO_MEMORY;
	status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device);
	if (status)
		return status;
	status = IoCreateSymbolicLink(&link_name, &device_name);
	if (status) {
		IoDeleteDevice(device);
		return status;
	}
	driver->MajorFunction[IRP_MJ_CREATE] = open_close;
	driver->MajorFunction[IRP_MJ_CLOSE] = open_close;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ioctl;
	driver->DriverUnload = unload;
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	return STATUS_SUCCESS;
}
