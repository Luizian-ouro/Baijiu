// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver on top of Microsoft's driver framework (KMDF), without a device
 * that could be plugged in.  wdf.c looks at it from outside.
 */
#include "wdfentry.h"

#define TAG 'fdwl'

DECLARE_CONST_UNICODE_STRING(device_name, L"\\Device\\LswWdf");
DECLARE_CONST_UNICODE_STRING(link_name, L"\\DosDevices\\Global\\LswWdf");
DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGWGX;;;WD)");

static WDFDEVICE device;
static WDFQUEUE parallel, sequential, manual;

/* ---- objects ---- */

typedef struct {
	ULONG magic;
	LONG *cleanups, *destroys;
} OBJECT_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBJECT_CONTEXT, get_context)

typedef struct {
	ULONG value;
} OTHER_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OTHER_CONTEXT, get_other_context)

static void NTAPI object_cleanup(WDFOBJECT object)
{
	InterlockedIncrement(get_context(object)->cleanups);
}

static void NTAPI object_destroy(WDFOBJECT object)
{
	InterlockedIncrement(get_context(object)->destroys);
}

static void test_objects(void)
{
	NTSTATUS status;
	WDF_OBJECT_ATTRIBUTES attr;
	WDFOBJECT parent, child, other;
	LONG cleanups = 0, destroys = 0;

	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OBJECT_CONTEXT);
	attr.EvtCleanupCallback = object_cleanup;
	attr.EvtDestroyCallback = object_destroy;
	status = WdfObjectCreate(&attr, &parent);
	CHECK(!status);
	if (status)
		return;
	CHECK(!get_context(parent)->magic);
	*get_context(parent) = (OBJECT_CONTEXT){ 1, &cleanups, &destroys };

	attr.ParentObject = parent;
	status = WdfObjectCreate(&attr, &child);
	CHECK(!status);
	*get_context(child) = (OBJECT_CONTEXT){ 2, &cleanups, &destroys };
	CHECK(get_context(parent)->magic == 1);
	CHECK(WdfObjectContextGetObject(get_context(child)) == child);
	CHECK(!get_other_context(child));

	/* a second context */
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OTHER_CONTEXT);
	status = WdfObjectAllocateContext(child, &attr, (void **)&other);
	CHECK(!status && get_other_context(child) == (OTHER_CONTEXT *)other);
	status = WdfObjectAllocateContext(child, &attr, (void **)&other);
	CHECK(status == STATUS_OBJECT_NAME_EXISTS);

	/* a reference delays the end, but not the cleanup */
	WdfObjectReference(child);
	WdfObjectDelete(parent);
	CHECK(cleanups == 2);
	CHECK(destroys == 0 || destroys == 1);
	WdfObjectDereference(child);
	CHECK(destroys == 2);
}

static void test_memory(void)
{
	NTSTATUS status;
	WDFMEMORY memory, memory2;
	WDFLOOKASIDE lookaside;
	WDFCOLLECTION collection;
	WDFSTRING string;
	UNICODE_STRING str;
	unsigned char *buffer, bytes[64];
	size_t size;
	int i;

	status = WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, NonPagedPool, TAG, 100, &memory, (void **)&buffer);
	CHECK(!status);
	CHECK(WdfMemoryGetBuffer(memory, &size) == buffer);
	CHECK(size == 100);
	for (i = 0; i < 64; i++)
		bytes[i] = i;
	status = WdfMemoryCopyFromBuffer(memory, 36, bytes, 64);
	CHECK(!status && buffer[36] == 0 && buffer[99] == 63);
	status = WdfMemoryCopyFromBuffer(memory, 37, bytes, 64);
	CHECK(status == STATUS_INVALID_BUFFER_SIZE);
	memset(bytes, 0, sizeof(bytes));
	status = WdfMemoryCopyToBuffer(memory, 68, bytes, 32);
	CHECK(!status && bytes[0] == 32 && bytes[31] == 63);
	status = WdfMemoryCreatePreallocated(WDF_NO_OBJECT_ATTRIBUTES, bytes, sizeof(bytes), &memory2);
	CHECK(!status && WdfMemoryGetBuffer(memory2, NULL) == bytes);

	status = WdfCollectionCreate(WDF_NO_OBJECT_ATTRIBUTES, &collection);
	CHECK(!status);
	status = WdfCollectionAdd(collection, memory);
	CHECK(!status);
	status = WdfCollectionAdd(collection, memory2);
	CHECK(!status);
	CHECK(WdfCollectionGetCount(collection) == 2);
	CHECK(WdfCollectionGetItem(collection, 1) == memory2);
	CHECK(WdfCollectionGetFirstItem(collection) == memory);
	CHECK(WdfCollectionGetLastItem(collection) == memory2);
	CHECK(!WdfCollectionGetItem(collection, 2));
	WdfCollectionRemoveItem(collection, 0);
	CHECK(WdfCollectionGetFirstItem(collection) == memory2);
	WdfObjectDelete(collection);
	WdfObjectDelete(memory2);
	WdfObjectDelete(memory);

	status = WdfLookasideListCreate(WDF_NO_OBJECT_ATTRIBUTES, 300, NonPagedPool, WDF_NO_OBJECT_ATTRIBUTES,
					TAG, &lookaside);
	CHECK(!status);
	for (i = 0; i < 3; i++) {
		status = WdfMemoryCreateFromLookaside(lookaside, &memory);
		CHECK(!status);
		buffer = WdfMemoryGetBuffer(memory, &size);
		CHECK(size == 300);
		memset(buffer, i, size);
		WdfObjectDelete(memory);
	}
	WdfObjectDelete(lookaside);

	RtlInitUnicodeString(&str, L"some text");
	status = WdfStringCreate(&str, WDF_NO_OBJECT_ATTRIBUTES, &string);
	CHECK(!status);
	WdfStringGetUnicodeString(string, &str);
	CHECK(str.Length == 18 && str.Buffer[8] == 't');
	WdfObjectDelete(string);
}

/* ---- synchronization, and what runs later ---- */

static void test_locks(void)
{
	NTSTATUS status;
	WDFSPINLOCK spin;
	WDFWAITLOCK wait;
	LONGLONG timeout = 0;
	BOOLEAN disabled = KeAreApcsDisabled();

	status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &spin);
	CHECK(!status);
	WdfSpinLockAcquire(spin);
	CHECK(KeGetCurrentIrql() == DISPATCH_LEVEL);
	WdfSpinLockRelease(spin);
	CHECK(KeGetCurrentIrql() == PASSIVE_LEVEL);
	WdfObjectDelete(spin);

	status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &wait);
	CHECK(!status);
	status = WdfWaitLockAcquire(wait, NULL);
	CHECK(!status);
	CHECK(KeAreApcsDisabled());
	WdfWaitLockRelease(wait);
	CHECK(KeAreApcsDisabled() == disabled);	/* they are during I/O on a synchronous file */
	status = WdfWaitLockAcquire(wait, &timeout);
	CHECK(!status);
	WdfWaitLockRelease(wait);
	WdfObjectDelete(wait);
}

static KEVENT event;
static LONG calls;
static KIRQL call_irql;

static void called(void)
{
	call_irql = KeGetCurrentIrql();
	if (InterlockedIncrement(&calls) >= 1)
		KeSetEvent(&event, 0, FALSE);
}

static void NTAPI timer_func(WDFTIMER timer)
{
	called();
}

static void NTAPI dpc_func(WDFDPC dpc)
{
	called();
}

static void NTAPI work_func(WDFWORKITEM work)
{
	called();
}

static BOOLEAN wait_for_call(void)
{
	LARGE_INTEGER timeout = { .QuadPart = -50000000 };

	return KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, &timeout) == STATUS_SUCCESS;
}

static void test_deferred(void)
{
	NTSTATUS status;
	WDF_OBJECT_ATTRIBUTES attr;
	WDF_TIMER_CONFIG timer_config;
	WDF_DPC_CONFIG dpc_config;
	WDF_WORKITEM_CONFIG work_config;
	WDFTIMER timer;
	WDFDPC dpc;
	WDFWORKITEM work;
	LONG n;

	KeInitializeEvent(&event, SynchronizationEvent, FALSE);
	WDF_OBJECT_ATTRIBUTES_INIT(&attr);
	attr.ParentObject = device;

	WDF_TIMER_CONFIG_INIT(&timer_config, timer_func);
	status = WdfTimerCreate(&timer_config, &attr, &timer);
	CHECK(!status);
	CHECK(WdfTimerGetParentObject(timer) == device);
	calls = 0;
	CHECK(!WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(20)));
	CHECK(wait_for_call());
	CHECK(call_irql == DISPATCH_LEVEL);
	CHECK(!WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_SEC(100)));
	CHECK(WdfTimerStop(timer, TRUE));
	CHECK(!WdfTimerStop(timer, TRUE));
	CHECK(calls == 1);
	WdfObjectDelete(timer);

	WDF_TIMER_CONFIG_INIT_PERIODIC(&timer_config, timer_func, 20);
	status = WdfTimerCreate(&timer_config, &attr, &timer);
	CHECK(!status);
	WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(10));
	for (n = 0; n < 3; n++)
		CHECK(wait_for_call());
	WdfTimerStop(timer, TRUE);
	n = calls;
	CHECK(n >= 4);
	WdfObjectDelete(timer);
	CHECK(calls == n);
	KeClearEvent(&event);

	/* a timer whose function may wait */
	WDF_TIMER_CONFIG_INIT(&timer_config, timer_func);
	timer_config.AutomaticSerialization = FALSE;
	attr.ExecutionLevel = WdfExecutionLevelPassive;
	status = WdfTimerCreate(&timer_config, &attr, &timer);
	CHECK(!status);
	WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(1));
	CHECK(wait_for_call());
	CHECK(call_irql == PASSIVE_LEVEL);
	WdfObjectDelete(timer);
	attr.ExecutionLevel = WdfExecutionLevelInheritFromParent;

	WDF_DPC_CONFIG_INIT(&dpc_config, dpc_func);
	status = WdfDpcCreate(&dpc_config, &attr, &dpc);
	CHECK(!status);
	CHECK(WdfDpcEnqueue(dpc));
	CHECK(wait_for_call());
	CHECK(call_irql == DISPATCH_LEVEL);
	WdfDpcCancel(dpc, TRUE);
	WdfObjectDelete(dpc);

	WDF_WORKITEM_CONFIG_INIT(&work_config, work_func);
	status = WdfWorkItemCreate(&work_config, &attr, &work);
	CHECK(!status);
	n = calls;
	WdfWorkItemEnqueue(work);
	WdfWorkItemFlush(work);
	CHECK(calls == n + 1);
	CHECK(call_irql == PASSIVE_LEVEL);
	WdfObjectDelete(work);
}

/* ---- the driver, the registry and other drivers ---- */

static void test_registry(void)
{
	DECLARE_CONST_UNICODE_STRING(number_name, L"Number");
	DECLARE_CONST_UNICODE_STRING(string_name, L"String");
	DECLARE_CONST_UNICODE_STRING(list_name, L"List");
	DECLARE_CONST_UNICODE_STRING(missing_name, L"Missing");
	DECLARE_CONST_UNICODE_STRING(key_name, L"Subkey");
	DECLARE_CONST_UNICODE_STRING(text, L"value");
	DECLARE_UNICODE_STRING_SIZE(buffer, 32);
	NTSTATUS status;
	WDFKEY key, subkey;
	WDFCOLLECTION list;
	WDFSTRING string;
	WDF_OBJECT_ATTRIBUTES attr;
	WDFMEMORY memory;
	UNICODE_STRING str;
	ULONG value = 0, type, length;
	USHORT required;

	status = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_ALL_ACCESS, WDF_NO_OBJECT_ATTRIBUTES, &key);
	CHECK(!status);
	if (status)
		return;
	status = WdfRegistryCreateKey(key, &key_name, KEY_ALL_ACCESS, REG_OPTION_NON_VOLATILE, NULL,
				      WDF_NO_OBJECT_ATTRIBUTES, &subkey);
	CHECK(!status);
	status = WdfRegistryAssignULong(subkey, &number_name, 1234);
	CHECK(!status);
	status = WdfRegistryQueryULong(subkey, &number_name, &value);
	CHECK(!status && value == 1234);
	status = WdfRegistryQueryULong(subkey, &missing_name, &value);
	CHECK(status == STATUS_OBJECT_NAME_NOT_FOUND);
	status = WdfRegistryAssignUnicodeString(subkey, &string_name, &text);
	CHECK(!status);
	status = WdfRegistryQueryUnicodeString(subkey, &string_name, &required, &buffer);
	CHECK(!status && required == 12 && RtlEqualUnicodeString(&buffer, &text, FALSE));
	status = WdfRegistryQueryULong(subkey, &string_name, &value);
	CHECK(status == STATUS_OBJECT_TYPE_MISMATCH);
	status = WdfRegistryQueryMemory(subkey, &string_name, PagedPool, NULL, &memory, &type);
	CHECK(!status && type == REG_SZ);
	if (!status)
		WdfObjectDelete(memory);
	status = WdfRegistryQueryValue(subkey, &number_name, sizeof(value), &value, &length, &type);
	CHECK(!status && length == 4 && type == REG_DWORD);

	WdfCollectionCreate(WDF_NO_OBJECT_ATTRIBUTES, &list);
	WDF_OBJECT_ATTRIBUTES_INIT(&attr);
	attr.ParentObject = list;
	WdfStringCreate(&text, &attr, &string);
	WdfCollectionAdd(list, string);
	WdfStringCreate(&key_name, &attr, &string);
	WdfCollectionAdd(list, string);
	status = WdfRegistryAssignMultiString(subkey, &list_name, list);
	CHECK(!status);
	WdfObjectDelete(list);
	WdfCollectionCreate(WDF_NO_OBJECT_ATTRIBUTES, &list);
	attr.ParentObject = list;
	status = WdfRegistryQueryMultiString(subkey, &list_name, &attr, list);
	CHECK(!status && WdfCollectionGetCount(list) == 2);
	if (!status) {
		WdfStringGetUnicodeString(WdfCollectionGetItem(list, 1), &str);
		CHECK(RtlEqualUnicodeString(&str, &key_name, FALSE));
	}
	WdfObjectDelete(list);

	status = WdfRegistryRemoveValue(subkey, &number_name);
	CHECK(!status);
	status = WdfRegistryRemoveKey(subkey);
	CHECK(!status);
	status = WdfRegistryOpenKey(key, &key_name, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &subkey);
	CHECK(status == STATUS_OBJECT_NAME_NOT_FOUND);
	WdfRegistryClose(key);
}

static void test_driver(void)
{
	WDF_DRIVER_VERSION_AVAILABLE_PARAMS version;
	NTSTATUS status;
	WDFSTRING string;
	UNICODE_STRING str;
	DRIVER_OBJECT *object = WdfDriverWdmGetDriverObject(WdfGetDriver());

	status = WdfStringCreate(NULL, WDF_NO_OBJECT_ATTRIBUTES, &string);
	CHECK(!status);
	status = WdfDriverRetrieveVersionString(WdfGetDriver(), string);
	CHECK(!status);
	WdfStringGetUnicodeString(string, &str);
	CHECK(str.Length > 10);
	WdfObjectDelete(string);
	WDF_DRIVER_VERSION_AVAILABLE_PARAMS_INIT(&version, 1, 9);
	CHECK(WdfDriverIsVersionAvailable(WdfGetDriver(), &version));
	WDF_DRIVER_VERSION_AVAILABLE_PARAMS_INIT(&version, 2, 0);
	CHECK(!WdfDriverIsVersionAvailable(WdfGetDriver(), &version));
	CHECK(object->DeviceObject == WdfDeviceWdmGetDeviceObject(device));
	CHECK(WdfWdmDeviceGetWdfDeviceHandle(object->DeviceObject) == device);
	CHECK(WdfDeviceGetDriver(device) == WdfGetDriver());
	CHECK(!memcmp(WdfDriverGlobals->DriverName, "lswwdf", 7));
	CHECK(!_wcsicmp(WdfDriverGetRegistryPath(WdfGetDriver()) +
			wcslen(WdfDriverGetRegistryPath(WdfGetDriver())) - 7, L"\\lswwdf"));
}

/* a request of our own, to our own device */
static void NTAPI target_done(WDFREQUEST request, WDFIOTARGET target, WDF_REQUEST_COMPLETION_PARAMS *params,
			      void *context)
{
	*(NTSTATUS *)context = params->IoStatus.Status;
	called();
}

static void test_io_target(void)
{
	NTSTATUS status, result = -1;
	WDF_IO_TARGET_OPEN_PARAMS params;
	WDF_MEMORY_DESCRIPTOR in_desc, out_desc;
	WDF_REQUEST_SEND_OPTIONS options;
	WDFMEMORY in_memory, out_memory;
	WDFIOTARGET target;
	WDFREQUEST request;
	ULONG in = 0x12345678, out = 0, *in_buffer, *out_buffer;
	ULONG_PTR size = 0;

	status = WdfIoTargetCreate(device, WDF_NO_OBJECT_ATTRIBUTES, &target);
	CHECK(!status);
	WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&params, &device_name, GENERIC_READ | GENERIC_WRITE);
	status = WdfIoTargetOpen(target, &params);
	CHECK(!status);
	if (status)
		return;
	CHECK(WdfIoTargetWdmGetTargetDeviceObject(target) == WdfDeviceWdmGetDeviceObject(device));
	CHECK(WdfIoTargetGetState(target) == WdfIoTargetStarted);

	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in_desc, &in, sizeof(in));
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&out_desc, &out, sizeof(out));
	WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_SYNCHRONOUS);
	status = WdfIoTargetSendIoctlSynchronously(target, NULL, IOCTL_WDF_ECHO, &in_desc, &out_desc, &options, &size);
	CHECK(!status && size == 4 && out == ~in);

	/* nobody answers this one */
	WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(50));
	status = WdfIoTargetSendIoctlSynchronously(target, NULL, IOCTL_WDF_CANCELABLE, NULL, NULL, &options, NULL);
	CHECK(status == STATUS_IO_TIMEOUT);

	/* asynchronous */
	status = WdfRequestCreate(WDF_NO_OBJECT_ATTRIBUTES, target, &request);
	CHECK(!status);
	WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, NonPagedPool, TAG, 4, &in_memory, (void **)&in_buffer);
	WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, NonPagedPool, TAG, 4, &out_memory, (void **)&out_buffer);
	*in_buffer = 5;
	status = WdfIoTargetFormatRequestForIoctl(target, request, IOCTL_WDF_ECHO, in_memory, NULL, out_memory, NULL);
	CHECK(!status);
	WdfRequestSetCompletionRoutine(request, target_done, &result);
	KeClearEvent(&event);
	CHECK(WdfRequestSend(request, target, WDF_NO_SEND_OPTIONS));
	CHECK(wait_for_call());
	CHECK(!result);
	status = WdfRequestGetStatus(request);
	CHECK(!status && WdfRequestGetInformation(request) == 4 && *out_buffer == ~5u);
	WdfObjectDelete(request);
	WdfObjectDelete(in_memory);
	WdfObjectDelete(out_memory);
	WdfIoTargetClose(target);
	WdfObjectDelete(target);
}

/* ---- requests from outside ---- */

typedef struct {
	ULONG timed;
	WDFTIMER timer;
	WDFMEMORY in, out;
} REQUEST_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(REQUEST_CONTEXT, get_request_context)

typedef struct {
	ULONG ioctls;
} FILE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FILE_CONTEXT, get_file_context)

static LONG created, cleaned, closed;

static void NTAPI file_create(WDFDEVICE dev, WDFREQUEST request, WDFFILEOBJECT file)
{
	UNICODE_STRING *name = WdfFileObjectGetFileName(file);
	WDF_REQUEST_PARAMETERS params;

	WDF_REQUEST_PARAMETERS_INIT(&params);
	WdfRequestGetParameters(request, &params);
	InterlockedIncrement(&created);
	if (name->Length && name->Buffer[1] == 'n')	/* "\no": not this one */
		WdfRequestComplete(request, STATUS_OBJECT_NAME_NOT_FOUND);
	else
		WdfRequestComplete(request, params.Type == WdfRequestTypeCreate ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL);
}

static void NTAPI file_cleanup(WDFFILEOBJECT file)
{
	InterlockedIncrement(&cleaned);
}

static void NTAPI file_close(WDFFILEOBJECT file)
{
	InterlockedIncrement(&closed);
}

/* the pointers of METHOD_NEITHER only mean something in the caller's context */
static void NTAPI in_caller_context(WDFDEVICE dev, WDFREQUEST request)
{
	WDF_REQUEST_PARAMETERS params;
	WDF_OBJECT_ATTRIBUTES attr;
	REQUEST_CONTEXT *context;
	NTSTATUS status;
	void *in, *out;
	size_t in_size, out_size;

	WDF_REQUEST_PARAMETERS_INIT(&params);
	WdfRequestGetParameters(request, &params);
	if (params.Type == WdfRequestTypeDeviceControl &&
	    params.Parameters.DeviceIoControl.IoControlCode == IOCTL_WDF_NEITHER) {
		WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, REQUEST_CONTEXT);
		status = WdfObjectAllocateContext(request, &attr, (void **)&context);
		if (!status || status == STATUS_OBJECT_NAME_EXISTS)
			status = WdfRequestRetrieveUnsafeUserInputBuffer(request, 1, &in, &in_size);
		if (!status)
			status = WdfRequestRetrieveUnsafeUserOutputBuffer(request, in_size, &out, &out_size);
		context = get_request_context(request);
		if (!status)
			status = WdfRequestProbeAndLockUserBufferForRead(request, in, in_size, &context->in);
		if (!status)
			status = WdfRequestProbeAndLockUserBufferForWrite(request, out, in_size, &context->out);
		if (status) {
			WdfRequestComplete(request, status);
			return;
		}
	}
	status = WdfDeviceEnqueueRequest(dev, request);
	if (!NT_SUCCESS(status))
		WdfRequestComplete(request, status);
}

static void NTAPI on_cancel(WDFREQUEST request)
{
	WdfRequestComplete(request, STATUS_CANCELLED);
}

static void NTAPI later_func(WDFTIMER timer)
{
	WDFREQUEST request = WdfTimerGetParentObject(timer);

	WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, 0);
}

static NTSTATUS complete_later(WDFREQUEST request)
{
	WDF_OBJECT_ATTRIBUTES attr;
	WDF_TIMER_CONFIG config;
	WDFTIMER timer;
	NTSTATUS status;
	ULONG *ms;

	status = WdfRequestRetrieveInputBuffer(request, sizeof(*ms), (void **)&ms, NULL);
	if (status)
		return status;
	WDF_TIMER_CONFIG_INIT(&config, later_func);
	config.AutomaticSerialization = FALSE;
	WDF_OBJECT_ATTRIBUTES_INIT(&attr);
	attr.ParentObject = request;
	status = WdfTimerCreate(&config, &attr, &timer);
	if (status)
		return status;
	WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(*ms));
	return STATUS_PENDING;
}

/*
 * Not in the callback of the queue: the framework does not cancel requests of a queue while one of its
 * callbacks waits, and the driver sends requests to itself.
 */
static void NTAPI self_test(WDFWORKITEM work)
{
	WDFREQUEST request = WdfWorkItemGetParentObject(work);
	NTSTATUS status = WdfRequestRetrieveOutputBuffer(request, sizeof(*report), (void **)&report, NULL);

	if (status) {
		WdfRequestComplete(request, status);
		return;
	}
	memset(report, 0, sizeof(*report));
	test_objects();
	test_memory();
	test_locks();
	test_deferred();
	test_registry();
	test_driver();
	test_io_target();
	WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(*report));
}

static NTSTATUS queue_self_test(WDFREQUEST request)
{
	WDF_WORKITEM_CONFIG config;
	WDF_OBJECT_ATTRIBUTES attr;
	WDFWORKITEM work;
	NTSTATUS status;

	WDF_WORKITEM_CONFIG_INIT(&config, self_test);
	config.AutomaticSerialization = FALSE;
	WDF_OBJECT_ATTRIBUTES_INIT(&attr);
	attr.ParentObject = request;
	status = WdfWorkItemCreate(&config, &attr, &work);
	if (status)
		return status;
	WdfWorkItemEnqueue(work);
	return STATUS_PENDING;
}

static void NTAPI ioctl(WDFQUEUE queue, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code)
{
	WDFFILEOBJECT file = WdfRequestGetFileObject(request);
	REQUEST_CONTEXT *context;
	NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
	unsigned char *in, *out;
	struct file_info *file_info;
	WDFREQUEST other;
	size_t size = 0, i;
	ULONG n;

	if (file)
		get_file_context(file)->ioctls++;
	switch (code) {
	case IOCTL_SELF_TEST:
		status = queue_self_test(request);
		if (status == STATUS_PENDING)
			return;
		break;
	case IOCTL_WDF_ECHO:
		status = WdfRequestRetrieveInputBuffer(request, 1, (void **)&in, &size);
		if (!status)
			status = WdfRequestRetrieveOutputBuffer(request, size, (void **)&out, NULL);
		for (i = 0; !status && i < size; i++)
			out[i] = ~in[i];
		break;
	case IOCTL_WDF_DIRECT:
		status = WdfRequestRetrieveOutputBuffer(request, 1, (void **)&out, &size);
		for (i = 0; !status && i < size; i++)
			out[i]++;
		break;
	case IOCTL_WDF_NEITHER:
		context = get_request_context(request);
		in = WdfMemoryGetBuffer(context->in, &size);
		out = WdfMemoryGetBuffer(context->out, NULL);
		for (i = 0; i < size; i++)
			out[i] = in[i] + 1;
		status = STATUS_SUCCESS;
		break;
	case IOCTL_WDF_PARK:
		status = WdfRequestForwardToIoQueue(request, manual);
		if (!status)
			return;
		break;
	case IOCTL_WDF_RELEASE:
		status = WdfRequestRetrieveOutputBuffer(request, sizeof(n), (void **)&out, NULL);
		if (status)
			break;
		status = WdfIoQueueRetrieveNextRequest(manual, &other);
		if (status)
			break;
		WdfRequestComplete(other, STATUS_SUCCESS);
		WdfIoQueueGetState(manual, &n, NULL);
		*(ULONG *)out = n;
		size = sizeof(n);
		break;
	case IOCTL_WDF_CANCELABLE:
		status = WdfRequestMarkCancelableEx(request, on_cancel);
		if (!status)
			return;
		break;
	case IOCTL_WDF_SEQUENTIAL:
		status = WdfRequestForwardToIoQueue(request, sequential);
		if (!status)
			return;
		break;
	case IOCTL_WDF_FILE:
		status = WdfRequestRetrieveOutputBuffer(request, sizeof(*file_info), (void **)&file_info, NULL);
		if (status)
			break;
		memset(file_info, 0, sizeof(*file_info));
		file_info->ioctls = get_file_context(file)->ioctls;
		file_info->created = created;
		file_info->cleaned = cleaned;
		file_info->closed = closed;
		memcpy(file_info->name, WdfFileObjectGetFileName(file)->Buffer,
		       min(WdfFileObjectGetFileName(file)->Length, 62));
		size = sizeof(*file_info);
		break;
	case IOCTL_WDF_LATER:
		status = complete_later(request);
		if (status == STATUS_PENDING)
			return;
		break;
	}
	WdfRequestCompleteWithInformation(request, status, status ? 0 : size);
}

/* a small device to read from and write to */
static unsigned char storage[4096];

static void NTAPI do_read(WDFQUEUE queue, WDFREQUEST request, size_t length)
{
	WDF_REQUEST_PARAMETERS params;
	WDFMEMORY memory;
	NTSTATUS status;
	LONGLONG offset;

	WDF_REQUEST_PARAMETERS_INIT(&params);
	WdfRequestGetParameters(request, &params);
	offset = params.Parameters.Read.DeviceOffset;
	if (offset < 0 || offset >= sizeof(storage)) {
		WdfRequestComplete(request, STATUS_END_OF_FILE);
		return;
	}
	length = min(length, sizeof(storage) - (size_t)offset);
	status = WdfRequestRetrieveOutputMemory(request, &memory);
	if (!status)
		status = WdfMemoryCopyFromBuffer(memory, 0, storage + offset, length);
	WdfRequestCompleteWithInformation(request, status, status ? 0 : length);
}

static void NTAPI do_write(WDFQUEUE queue, WDFREQUEST request, size_t length)
{
	WDF_REQUEST_PARAMETERS params;
	WDFMEMORY memory;
	NTSTATUS status;
	LONGLONG offset;

	WDF_REQUEST_PARAMETERS_INIT(&params);
	WdfRequestGetParameters(request, &params);
	offset = params.Parameters.Write.DeviceOffset;
	if (offset < 0 || offset >= sizeof(storage)) {
		WdfRequestComplete(request, STATUS_DISK_FULL);
		return;
	}
	length = min(length, sizeof(storage) - (size_t)offset);
	status = WdfRequestRetrieveInputMemory(request, &memory);
	if (!status)
		status = WdfMemoryCopyToBuffer(memory, 0, storage + offset, length);
	WdfRequestCompleteWithInformation(request, status, status ? 0 : length);
}

static LONG in_sequence;
static ULONG sequence_number;

static void NTAPI sequential_ioctl(WDFQUEUE queue, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code)
{
	LARGE_INTEGER timeout = { .QuadPart = -20000 };
	struct sequence *out;
	NTSTATUS status;
	LONG others = InterlockedIncrement(&in_sequence) - 1;

	KeDelayExecutionThread(KernelMode, FALSE, &timeout);
	status = WdfRequestRetrieveOutputBuffer(request, sizeof(*out), (void **)&out, NULL);
	if (!status) {
		out->number = ++sequence_number;
		out->others = others;
	}
	InterlockedDecrement(&in_sequence);
	WdfRequestCompleteWithInformation(request, status, status ? 0 : sizeof(*out));
}

/* ---- the frame ---- */

static NTSTATUS create_device(WDFDRIVER driver)
{
	WDF_FILEOBJECT_CONFIG file_config;
	WDF_OBJECT_ATTRIBUTES attr;
	WDF_IO_QUEUE_CONFIG config;
	PWDFDEVICE_INIT init;
	NTSTATUS status;

	init = WdfControlDeviceInitAllocate(driver, &sddl);
	if (!init)
		return STATUS_INSUFFICIENT_RESOURCES;
	WdfDeviceInitSetIoType(init, WdfDeviceIoBuffered);
	status = WdfDeviceInitAssignName(init, &device_name);
	if (status)
		goto fail;
	WDF_FILEOBJECT_CONFIG_INIT(&file_config, file_create, file_close, file_cleanup);
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, FILE_CONTEXT);
	WdfDeviceInitSetFileObjectConfig(init, &file_config, &attr);
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, REQUEST_CONTEXT);
	WdfDeviceInitSetRequestAttributes(init, &attr);
	WdfDeviceInitSetIoInCallerContextCallback(init, in_caller_context);

	WDF_OBJECT_ATTRIBUTES_INIT(&attr);
	status = WdfDeviceCreate(&init, &attr, &device);
	if (status)
		goto fail;
	status = WdfDeviceCreateSymbolicLink(device, &link_name);
	if (status)
		return status;

	WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&config, WdfIoQueueDispatchParallel);
	config.EvtIoDeviceControl = ioctl;
	config.EvtIoRead = do_read;
	config.EvtIoWrite = do_write;
	WDF_OBJECT_ATTRIBUTES_INIT(&attr);
	attr.ExecutionLevel = WdfExecutionLevelPassive;
	status = WdfIoQueueCreate(device, &config, &attr, &parallel);
	if (status)
		return status;
	WDF_IO_QUEUE_CONFIG_INIT(&config, WdfIoQueueDispatchSequential);
	config.EvtIoDeviceControl = sequential_ioctl;
	status = WdfIoQueueCreate(device, &config, &attr, &sequential);
	if (status)
		return status;
	WDF_IO_QUEUE_CONFIG_INIT(&config, WdfIoQueueDispatchManual);
	status = WdfIoQueueCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, &manual);
	if (status)
		return status;
	WdfControlFinishInitializing(device);
	return STATUS_SUCCESS;
fail:
	WdfDeviceInitFree(init);
	return status;
}

static void NTAPI unload(WDFDRIVER driver)
{
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *object, UNICODE_STRING *path)
{
	WDF_DRIVER_CONFIG config;
	WDFDRIVER driver;
	NTSTATUS status;

	WDF_DRIVER_CONFIG_INIT(&config, WDF_NO_EVENT_CALLBACK);
	config.DriverInitFlags |= WdfDriverInitNonPnpDriver;
	config.EvtDriverUnload = unload;
	status = WdfDriverCreate(object, path, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
	if (status)
		return status;
	return create_device(driver);
}
