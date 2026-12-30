// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver for version 2 of the User-Mode Driver Framework, a DLL.  umdf.c
 * installs it two times for the same device: the second one is a filter above
 * the first.
 */
#include "umdfentry.h"

#define NT_NAME(str) { sizeof(str) - sizeof(WCHAR), sizeof(str), (WCHAR *)(str) }

typedef struct {
	WDFQUEUE parked;
	WDFTIMER periodic;
	WDFSPINLOCK lock;
	WDFWAITLOCK wait_lock;
	BOOLEAN link;
	UCHAR data[64];
	size_t data_size;
	struct umdf_state state;
} DEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, get_device)

typedef struct {
	ULONG ioctls;
} FILE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FILE_CONTEXT, get_file)

typedef struct {
	WDFREQUEST request;
	WDFTIMER timer;
} LATER_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(LATER_CONTEXT, get_later)

typedef struct {
	LONG passed;
} FILTER_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FILTER_CONTEXT, get_filter)

static const GUID interface_guid = UMDF_INTERFACE, event_guid = UMDF_EVENT;
static const DEVPROPKEY device_property = { UMDF_PROPERTIES, 2 }, interface_property = { UMDF_PROPERTIES, 3 };

/* what happens to a device that is going away can only be told outside of it */
static void log_event(char event)
{
	char text[64] = "";
	DWORD size = sizeof(text) - 2;
	HKEY key;

	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, UMDF_EVENTS, 0, KEY_READ | KEY_SET_VALUE, &key))
		return;
	RegQueryValueExA(key, "Events", NULL, NULL, (BYTE *)text, &size);
	text[strlen(text)] = event;
	RegSetValueExA(key, "Events", 0, REG_SZ, (const BYTE *)text, strlen(text) + 1);
	RegCloseKey(key);
}

/***** what doesn't need requests *****/

static void check_registry(WDFDEVICE device)
{
	UNICODE_STRING from_inf = NT_NAME(L"FromInf"), written = NT_NAME(L"Written"), missing = NT_NAME(L"Missing");
	ULONG value = 0;
	NTSTATUS status;
	WDFKEY key;

	status = WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
	CHECK(!status);
	status = WdfRegistryQueryULong(key, &from_inf, &value);
	CHECK(!status && value == 0x1234);
	status = WdfRegistryQueryULong(key, &missing, &value);
	CHECK(status == STATUS_OBJECT_NAME_NOT_FOUND);
	WdfRegistryClose(key);
	/* a driver can't change what isn't its own */
	status = WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_READ | KEY_SET_VALUE,
					  WDF_NO_OBJECT_ATTRIBUTES, &key);
	CHECK(status == STATUS_ACCESS_DENIED);
	status = WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE | WDF_REGKEY_DEVICE_SUBKEY,
					  KEY_READ | KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key);
	CHECK(!status);
	status = WdfRegistryAssignULong(key, &written, 4321);
	CHECK(!status);
	WdfRegistryClose(key);
	status = WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DRIVER | WDF_REGKEY_DRIVER_SUBKEY,
					  KEY_READ | KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key);
	CHECK(!status);
	WdfRegistryClose(key);

	status = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
	CHECK(!status);
	value = 0;
	status = WdfRegistryQueryULong(key, &from_inf, &value);
	CHECK(!status && value == 0x4567);
	WdfRegistryClose(key);
	status = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), GENERIC_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key);
	CHECK(status == STATUS_ACCESS_DENIED);

	if (bind_info.minor < 27)
		return;
	status = WdfDriverOpenPersistentStateRegistryKey(WdfGetDriver(), KEY_READ | KEY_SET_VALUE,
							 WDF_NO_OBJECT_ATTRIBUTES, &key);
	CHECK(!status);
	status = WdfRegistryAssignULong(key, &written, 1);
	CHECK(!status);
	WdfRegistryClose(key);
}

static void get_directories(WDFDEVICE device, struct umdf_state *state)
{
	UNICODE_STRING text;
	NTSTATUS status;
	WDFSTRING string;

	if (bind_info.minor < 27)
		return;
	status = WdfStringCreate(NULL, WDF_NO_OBJECT_ATTRIBUTES, &string);
	CHECK(!status);
	status = WdfDriverRetrieveDriverDataDirectoryString(WdfGetDriver(), string);
	CHECK(!status);
	WdfStringGetUnicodeString(string, &text);
	lstrcpynW(state->data_directory, text.Buffer, MAX_PATH);
	status = WdfDeviceRetrieveDeviceDirectoryString(device, string);
	CHECK(!status);
	WdfStringGetUnicodeString(string, &text);
	lstrcpynW(state->device_directory, text.Buffer, MAX_PATH);
	WdfObjectDelete(string);
}

static void check_properties(WDFDEVICE device)
{
	WDF_DEVICE_INTERFACE_PROPERTY_DATA interface_data;
	static const WCHAR text[] = L"written by the driver";
	WDF_DEVICE_PROPERTY_DATA data;
	WDF_OBJECT_ATTRIBUTES attributes;
	WCHAR buffer[64];
	WDFMEMORY memory;
	DEVPROPTYPE type;
	NTSTATUS status;
	size_t size;
	ULONG len;

	status = WdfDeviceQueryProperty(device, DevicePropertyHardwareID, sizeof(buffer), buffer, &len);
	CHECK(!status && !_wcsnicmp(buffer, L"Root\\LswUmdf", 12));
	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	attributes.ParentObject = device;
	status = WdfDeviceAllocAndQueryProperty(device, DevicePropertyDeviceDescription, NonPagedPoolNx, &attributes, &memory);
	CHECK(!status);
	if (!status) {
		CHECK(!wcscmp(WdfMemoryGetBuffer(memory, &size), L"LSW test device"));
		WdfObjectDelete(memory);
	}

	WDF_DEVICE_PROPERTY_DATA_INIT(&data, &device_property);
	status = WdfDeviceAssignProperty(device, &data, DEVPROP_TYPE_STRING, sizeof(text), (void *)text);
	CHECK(!status);
	status = WdfDeviceQueryPropertyEx(device, &data, sizeof(buffer), buffer, &len, &type);
	CHECK(!status && len == sizeof(text) && type == DEVPROP_TYPE_STRING && !wcscmp(buffer, text));

	if (bind_info.minor < 15)
		return;
	WDF_DEVICE_INTERFACE_PROPERTY_DATA_INIT(&interface_data, &interface_guid, &interface_property);
	status = WdfDeviceAssignInterfaceProperty(device, &interface_data, DEVPROP_TYPE_STRING, sizeof(text), (void *)text);
	CHECK(!status);
	status = WdfDeviceQueryInterfaceProperty(device, &interface_data, 0, NULL, &len, &type);
	CHECK(status == STATUS_BUFFER_TOO_SMALL && len == sizeof(text));
	status = WdfDeviceQueryInterfaceProperty(device, &interface_data, sizeof(buffer), buffer, &len, &type);
	CHECK(!status && len == sizeof(text) && type == DEVPROP_TYPE_STRING && !wcscmp(buffer, text));
	status = WdfDeviceAllocAndQueryInterfaceProperty(device, &interface_data, NonPagedPoolNx, &attributes, &memory,
							 &type);
	CHECK(!status);
	if (!status) {
		CHECK(!wcscmp(WdfMemoryGetBuffer(memory, &size), text) && size == sizeof(text));
		WdfObjectDelete(memory);
	}
	interface_data.InterfaceClassGUID = &event_guid;
	status = WdfDeviceQueryInterfaceProperty(device, &interface_data, sizeof(buffer), buffer, &len, &type);
	CHECK(status == STATUS_OBJECT_NAME_NOT_FOUND);
}

static void check_objects(WDFDEVICE device)
{
	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_DEVICE_IO_TYPE rw, ioctl;
	WDFCOLLECTION collection;
	NTSTATUS status;
	WDFMEMORY memory;
	WDFSTRING string;
	UNICODE_STRING text = NT_NAME(L"text"), text2;
	void *buffer;

	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	attributes.ParentObject = device;
	status = WdfCollectionCreate(&attributes, &collection);
	CHECK(!status);
	status = WdfStringCreate(&text, &attributes, &string);
	CHECK(!status);
	status = WdfCollectionAdd(collection, string);
	CHECK(!status && WdfCollectionGetCount(collection) == 1);
	WdfStringGetUnicodeString(WdfCollectionGetFirstItem(collection), &text2);
	CHECK(text2.Length == text.Length && !memcmp(text2.Buffer, text.Buffer, text.Length));
	WdfObjectDelete(collection);
	WdfObjectDelete(string);
	status = WdfMemoryCreate(&attributes, PagedPool, 'tseT', 100000, &memory, &buffer);
	CHECK(!status && buffer);
	memset(buffer, 1, 100000);
	WdfObjectDelete(memory);

	WdfDeviceGetDeviceStackIoType(device, &rw, &ioctl);
	CHECK(rw == WdfDeviceIoBuffered && ioctl == WdfDeviceIoBuffered);
	CHECK(WdfDeviceGetDriver(device) == WdfGetDriver());
	CHECK(WdfDeviceGetIoTarget(device) != NULL);
}

/* locks of drivers in user mode can be used while the driver does anything else */
static void check_locks(DEVICE_CONTEXT *context)
{
	NTSTATUS status;
	WDFMEMORY memory;
	LONGLONG timeout = 0;

	WdfSpinLockAcquire(context->lock);
	Sleep(1);
	status = WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, PagedPool, 0, 10, &memory, NULL);
	CHECK(!status);
	WdfObjectDelete(memory);
	WdfSpinLockRelease(context->lock);
	status = WdfWaitLockAcquire(context->wait_lock, &timeout);
	CHECK(!status);
	WdfWaitLockRelease(context->wait_lock);
}

/***** requests *****/

static void NTAPI work_done(WDFWORKITEM item)
{
	WDFREQUEST request = get_later(item)->request;

	/* a timer waits for its callback when it is deleted, so that can't do it */
	WdfObjectDelete(get_later(item)->timer);
	WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, 0);
	WdfObjectDelete(item);
}

/* a timer that runs once, and a work item after it */
static void NTAPI later(WDFTIMER timer)
{
	WDFREQUEST request = get_later(timer)->request;
	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_WORKITEM_CONFIG config;
	WDFWORKITEM item;
	NTSTATUS status;

	WDF_WORKITEM_CONFIG_INIT(&config, work_done);
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, LATER_CONTEXT);
	attributes.ParentObject = WdfTimerGetParentObject(timer);
	status = WdfWorkItemCreate(&config, &attributes, &item);
	if (status) {
		WdfRequestComplete(request, status);
	} else {
		get_later(item)->request = request;
		get_later(item)->timer = timer;
		WdfWorkItemEnqueue(item);
	}
}

static NTSTATUS start_later(WDFDEVICE device, WDFREQUEST request)
{
	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_TIMER_CONFIG config;
	WDFTIMER timer;
	NTSTATUS status;
	ULONG *ms;

	status = WdfRequestRetrieveInputBuffer(request, sizeof(*ms), (void **)&ms, NULL);
	if (status)
		return status;
	WDF_TIMER_CONFIG_INIT(&config, later);
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, LATER_CONTEXT);
	attributes.ParentObject = device;
	status = WdfTimerCreate(&config, &attributes, &timer);
	if (status)
		return status;
	get_later(timer)->request = request;
	WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(*ms));
	return STATUS_PENDING;
}

static void NTAPI periodic(WDFTIMER timer)
{
	InterlockedIncrement((LONG *)&get_device(WdfTimerGetParentObject(timer))->state.timers);
}

static void NTAPI impersonated(WDFREQUEST request, void *context)
{
	struct umdf_client *client = context;
	SECURITY_IMPERSONATION_LEVEL level;
	DWORD size = sizeof(client->user) / sizeof(WCHAR), len;
	HANDLE token;

	client->calls++;
	if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token))
		return;
	if (GetTokenInformation(token, TokenImpersonationLevel, &level, sizeof(level), &len))
		client->level = level;
	CloseHandle(token);
	GetUserNameW(client->user, &size);
}

static NTSTATUS impersonate(WDFREQUEST request, size_t *written)
{
	struct umdf_client *client;
	NTSTATUS status;
	HANDLE token;
	ULONG *level, wanted;

	status = WdfRequestRetrieveInputBuffer(request, sizeof(*level), (void **)&level, NULL);
	if (status)
		return status;
	wanted = *level;
	status = WdfRequestRetrieveOutputBuffer(request, sizeof(*client), (void **)&client, NULL);
	if (status)
		return status;
	memset(client, 0, sizeof(*client));
	client->status = WdfRequestImpersonate(request, wanted, impersonated, client);
	client->after = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token);
	client->pid = WdfRequestGetRequestorProcessId(request);
	*written = sizeof(*client);
	return STATUS_SUCCESS;
}

/* the same device from another side, and a file */
static NTSTATUS use_target(WDFDEVICE device, WDFREQUEST request, size_t *written)
{
	WDF_MEMORY_DESCRIPTOR in, out;
	WDF_IO_TARGET_OPEN_PARAMS params;
	WDF_REQUEST_SEND_OPTIONS options;
	struct report *previous = report, *own;
	UNICODE_STRING path;
	WCHAR name[MAX_PATH];
	WDFIOTARGET target;
	ULONG value = 0x12345678, result = 0;
	ULONG_PTR transferred;
	LONGLONG offset = 0;
	char text[8] = "";
	NTSTATUS status;
	size_t size;
	WCHAR *in_buffer;

	status = WdfRequestRetrieveInputBuffer(request, sizeof(WCHAR), (void **)&in_buffer, &size);
	if (status || size >= sizeof(name))
		return STATUS_INVALID_PARAMETER;
	memcpy(name, in_buffer, size);
	name[size / sizeof(WCHAR)] = 0;
	status = WdfRequestRetrieveOutputBuffer(request, sizeof(*own), (void **)&own, NULL);
	if (status)
		return status;
	memset(own, 0, sizeof(*own));
	report = own;
	*written = sizeof(*own);

	status = WdfIoTargetCreate(device, WDF_NO_OBJECT_ATTRIBUTES, &target);
	CHECK(!status);
	/* what CreateFile() needs */
	RtlInitUnicodeString(&path, name);
	WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&params, &path, GENERIC_READ | GENERIC_WRITE);
	params.CreateDisposition = OPEN_EXISTING;
	params.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
	status = WdfIoTargetOpen(target, &params);
	CHECK(!status);
	if (!status) {
		WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in, &value, sizeof(value));
		WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&out, &result, sizeof(result));
		WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
		WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_SEC(5));
		status = WdfIoTargetSendIoctlSynchronously(target, NULL, IOCTL_UMDF_ECHO, &in, &out, &options, &transferred);
		CHECK(!status && transferred == sizeof(result) && result == ~value);
		CHECK(WdfIoTargetGetState(target) == WdfIoTargetStarted);
		WdfIoTargetClose(target);
	}

	GetTempPathW(MAX_PATH - 20, name);
	wcscat(name, L"lswumdf.txt");
	RtlInitUnicodeString(&path, name);
	WDF_IO_TARGET_OPEN_PARAMS_INIT_CREATE_BY_NAME(&params, &path, GENERIC_READ | GENERIC_WRITE);
	params.CreateDisposition = CREATE_ALWAYS;
	status = WdfIoTargetOpen(target, &params);
	CHECK(!status);
	if (!status) {
		WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in, "a text", 7);
		status = WdfIoTargetSendWriteSynchronously(target, NULL, &in, &offset, NULL, &transferred);
		CHECK(!status && transferred == 7);
		WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&out, text, sizeof(text));
		status = WdfIoTargetSendReadSynchronously(target, NULL, &out, &offset, NULL, &transferred);
		CHECK(!status && transferred == 7 && !strcmp(text, "a text"));
		WdfIoTargetClose(target);
	}
	DeleteFileW(name);

	params.CreateDisposition = OPEN_EXISTING;
	status = WdfIoTargetOpen(target, &params);
	CHECK(status == STATUS_OBJECT_NAME_NOT_FOUND);
	WdfObjectDelete(target);
	report = previous;
	return STATUS_SUCCESS;
}

static void NTAPI device_control(WDFQUEUE queue, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code)
{
	WDFDEVICE device = WdfIoQueueGetDevice(queue);
	DEVICE_CONTEXT *context = get_device(device);
	WDFFILEOBJECT file = WdfRequestGetFileObject(request);
	struct umdf_file *info;
	size_t size = 0, i;
	UCHAR *in, *out;
	NTSTATUS status;
	WDFREQUEST parked;
	ULONG left;

	if (file)
		InterlockedIncrement((LONG *)&get_file(file)->ioctls);

	switch (code) {
	case IOCTL_UMDF_STATE:
		status = WdfRequestRetrieveOutputBuffer(request, sizeof(context->state), (void **)&out, NULL);
		if (status)
			break;
		WdfSpinLockAcquire(context->lock);
		size = sizeof(context->state);
		memcpy(out, &context->state, size);
		WdfSpinLockRelease(context->lock);
		break;
	case IOCTL_UMDF_ECHO:
	case IOCTL_UMDF_NEITHER:
		status = WdfRequestRetrieveInputBuffer(request, 1, (void **)&in, &in_size);
		if (!status)
			status = WdfRequestRetrieveOutputBuffer(request, in_size, (void **)&out, NULL);
		if (status)
			break;
		for (size = 0; size < in_size; size++)
			out[size] = code == IOCTL_UMDF_ECHO ? ~in[size] : in[size] + 1;
		break;
	case IOCTL_UMDF_DIRECT:
		status = WdfRequestRetrieveOutputBuffer(request, 1, (void **)&out, &size);
		for (i = 0; !status && i < size; i++)
			out[i]++;
		break;
	case IOCTL_UMDF_IN_DIRECT:
		status = WdfRequestRetrieveInputBuffer(request, 1, (void **)&in, NULL);
		if (!status)
			status = WdfRequestRetrieveOutputBuffer(request, 1, (void **)&out, &out_size);
		for (i = 0; !status && i < out_size; i++)
			size += out[i] == *in;
		break;
	case IOCTL_UMDF_PARK:
		status = WdfRequestForwardToIoQueue(request, context->parked);
		if (!status)
			return;
		break;
	case IOCTL_UMDF_RELEASE:
		status = WdfIoQueueRetrieveNextRequest(context->parked, &parked);
		if (!status)
			WdfRequestComplete(parked, STATUS_SUCCESS);
		if (!status)
			status = WdfRequestRetrieveOutputBuffer(request, sizeof(left), (void **)&out, NULL);
		if (status)
			break;
		WdfIoQueueGetState(context->parked, &left, NULL);
		memcpy(out, &left, size = sizeof(left));
		break;
	case IOCTL_UMDF_LATER:
		status = start_later(device, request);
		if (status == STATUS_PENDING)
			return;
		break;
	case IOCTL_UMDF_FILE:
		status = WdfRequestRetrieveOutputBuffer(request, size = sizeof(*info), (void **)&info, NULL);
		if (status)
			break;
		memset(info, 0, sizeof(*info));
		info->ioctls = get_file(file)->ioctls;
		if (WdfFileObjectGetFileName(file))
			lstrcpynW(info->name, WdfFileObjectGetFileName(file)->Buffer,
				  min(ARRAYSIZE(info->name), WdfFileObjectGetFileName(file)->Length / sizeof(WCHAR) + 1));
		break;
	case IOCTL_UMDF_IMPERSONATE:
		status = impersonate(request, &size);
		break;
	case IOCTL_UMDF_EVENT:
		status = WdfRequestRetrieveInputBuffer(request, 1, (void **)&in, &in_size);
		if (!status)
			status = WdfDevicePostEvent(device, &event_guid, WdfEventBroadcast, in, in_size);
		break;
	case IOCTL_UMDF_TARGET:
		status = use_target(device, request, &size);
		break;
	default:
		status = STATUS_INVALID_DEVICE_REQUEST;
		break;
	}
	WdfRequestCompleteWithInformation(request, status, status ? 0 : size);
}

static void NTAPI write_data(WDFQUEUE queue, WDFREQUEST request, size_t length)
{
	DEVICE_CONTEXT *context = get_device(WdfIoQueueGetDevice(queue));
	WDFMEMORY memory;
	NTSTATUS status;

	length = min(length, sizeof(context->data));
	status = WdfRequestRetrieveInputMemory(request, &memory);
	if (!status)
		status = WdfMemoryCopyToBuffer(memory, 0, context->data, length);
	if (!status)
		context->data_size = length;
	WdfRequestCompleteWithInformation(request, status, length);
}

static void NTAPI read_data(WDFQUEUE queue, WDFREQUEST request, size_t length)
{
	DEVICE_CONTEXT *context = get_device(WdfIoQueueGetDevice(queue));
	WDFMEMORY memory;
	NTSTATUS status;

	length = min(length, context->data_size);
	status = WdfRequestRetrieveOutputMemory(request, &memory);
	if (!status)
		status = WdfMemoryCopyFromBuffer(memory, 0, context->data, length);
	WdfRequestCompleteWithInformation(request, status, length);
}

/***** files *****/

static void NTAPI file_create(WDFDEVICE device, WDFREQUEST request, WDFFILEOBJECT file)
{
	UNICODE_STRING *name = WdfFileObjectGetFileName(file);

	InterlockedIncrement((LONG *)&get_device(device)->state.created);
	WdfRequestComplete(request, name && name->Length == 14 && !memcmp(name->Buffer, L"\\denied", 14) ?
			   STATUS_ACCESS_DENIED : STATUS_SUCCESS);
}

static void NTAPI file_cleanup(WDFFILEOBJECT file)
{
	InterlockedIncrement((LONG *)&get_device(WdfFileObjectGetDevice(file))->state.cleaned);
	log_event('C');
}

static void NTAPI file_close(WDFFILEOBJECT file)
{
	InterlockedIncrement((LONG *)&get_device(WdfFileObjectGetDevice(file))->state.closed);
	log_event('L');
}

/***** plug and play *****/

static NTSTATUS NTAPI prepare_hardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
	DEVICE_CONTEXT *context = get_device(device);

	context->state.prepared++;
	report = &context->state.report;
	check_registry(device);
	check_properties(device);
	check_objects(device);
	check_locks(context);
	get_directories(device, &context->state);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI release_hardware(WDFDEVICE device, WDFCMRESLIST translated)
{
	get_device(device)->state.released++;
	log_event('R');
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI d0_entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
	get_device(device)->state.d0_entries++;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI d0_exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
	get_device(device)->state.d0_exits++;
	log_event('X');
	return STATUS_SUCCESS;
}

static void NTAPI surprise_removal(WDFDEVICE device)
{
	log_event('S');
}

static void NTAPI destroy_device(WDFOBJECT device)
{
	log_event('D');
}

static NTSTATUS NTAPI io_init(WDFDEVICE device)
{
	DEVICE_CONTEXT *context = get_device(device);

	context->state.io_started++;
	WdfTimerStart(context->periodic, WDF_REL_TIMEOUT_IN_MS(10));
	return STATUS_SUCCESS;
}

static void NTAPI io_flush(WDFDEVICE device)
{
	WdfTimerStop(get_device(device)->periodic, TRUE);
}

static NTSTATUS create_objects(WDFDEVICE device, DEVICE_CONTEXT *context)
{
	UNICODE_STRING link = NT_NAME(UMDF_LINK);
	WDF_IO_QUEUE_CONFIG queue_config;
	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_TIMER_CONFIG timer_config;
	NTSTATUS status;

	WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue_config, WdfIoQueueDispatchParallel);
	queue_config.EvtIoDeviceControl = device_control;
	queue_config.EvtIoRead = read_data;
	queue_config.EvtIoWrite = write_data;
	status = WdfIoQueueCreate(device, &queue_config, WDF_NO_OBJECT_ATTRIBUTES, NULL);
	if (status)
		return status;
	WDF_IO_QUEUE_CONFIG_INIT(&queue_config, WdfIoQueueDispatchManual);
	status = WdfIoQueueCreate(device, &queue_config, WDF_NO_OBJECT_ATTRIBUTES, &context->parked);
	if (status)
		return status;

	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	attributes.ParentObject = device;
	WDF_TIMER_CONFIG_INIT_PERIODIC(&timer_config, periodic, 20);
	status = WdfTimerCreate(&timer_config, &attributes, &context->periodic);
	if (status)
		return status;
	status = WdfSpinLockCreate(&attributes, &context->lock);
	if (status)
		return status;
	status = WdfWaitLockCreate(&attributes, &context->wait_lock);
	if (status)
		return status;
	status = WdfDeviceCreateSymbolicLink(device, &link);
	if (status)
		return status;
	return WdfDeviceCreateDeviceInterface(device, &interface_guid, NULL);
}

/***** the filter *****/

static void check_filter(WDFDEVICE device, struct umdf_filter *result)
{
	UNICODE_STRING name = NT_NAME(L"\\from filter");
	ULONG value = 0x12345678;
	WDF_IO_TARGET_OPEN_PARAMS params;
	WDF_MEMORY_DESCRIPTOR in, out;
	WDFIOTARGET target;
	NTSTATUS status;
	ULONG_PTR size;

	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in, &value, sizeof(value));
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&out, &result->echo, sizeof(result->echo));
	status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(device), NULL, IOCTL_UMDF_ECHO, &in, &out, NULL,
						   &size);
	CHECK(!status && size == sizeof(value));

	status = WdfIoTargetCreate(device, WDF_NO_OBJECT_ATTRIBUTES, &target);
	CHECK(!status);
	WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_FILE(&params, &name);
	result->created = status = WdfIoTargetOpen(target, &params);
	CHECK(!status);
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&out, &result->file, sizeof(result->file));
	if (!status) {
		status = WdfIoTargetSendIoctlSynchronously(target, NULL, IOCTL_UMDF_FILE, NULL, &out, NULL, &size);
		CHECK(!status && size == sizeof(result->file));
		status = WdfIoTargetSendIoctlSynchronously(target, NULL, IOCTL_UMDF_FILE, NULL, &out, NULL, &size);
		CHECK(!status && size == sizeof(result->file));
		WdfIoTargetClose(target);
	}
	WdfObjectDelete(target);
}

static void NTAPI passed(WDFREQUEST request, WDFIOTARGET target, WDF_REQUEST_COMPLETION_PARAMS *params, void *context)
{
	WdfRequestCompleteWithInformation(request, params->IoStatus.Status, params->IoStatus.Information);
}

static void NTAPI filter_control(WDFQUEUE queue, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code)
{
	WDFDEVICE device = WdfIoQueueGetDevice(queue);
	struct umdf_filter *result;
	NTSTATUS status;

	if (code == IOCTL_UMDF_FILTER) {
		status = WdfRequestRetrieveOutputBuffer(request, sizeof(*result), (void **)&result, NULL);
		if (!status) {
			memset(result, 0, sizeof(*result));
			result->passed = get_filter(device)->passed;
			report = &result->report;
			check_filter(device, result);
		}
		WdfRequestCompleteWithInformation(request, status, status ? 0 : sizeof(*result));
		return;
	}
	InterlockedIncrement(&get_filter(device)->passed);
	WdfRequestFormatRequestUsingCurrentType(request);
	WdfRequestSetCompletionRoutine(request, passed, NULL);
	if (!WdfRequestSend(request, WdfDeviceGetIoTarget(device), WDF_NO_SEND_OPTIONS))
		WdfRequestComplete(request, WdfRequestGetStatus(request));
}

static NTSTATUS NTAPI add_filter(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_IO_QUEUE_CONFIG config;
	NTSTATUS status;
	WDFDEVICE device;

	WdfFdoInitSetFilter(init);
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, FILTER_CONTEXT);
	status = WdfDeviceCreate(&init, &attributes, &device);
	if (status)
		return status;
	WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&config, WdfIoQueueDispatchParallel);
	config.EvtIoDeviceControl = filter_control;
	return WdfIoQueueCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, NULL);
}

/***** the driver *****/

static NTSTATUS NTAPI add_device(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
	WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
	WDF_FILEOBJECT_CONFIG file_config;
	WDF_OBJECT_ATTRIBUTES attributes;
	DEVICE_CONTEXT *context;
	NTSTATUS status;
	WDFDEVICE device;

	WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
	callbacks.EvtDevicePrepareHardware = prepare_hardware;
	callbacks.EvtDeviceReleaseHardware = release_hardware;
	callbacks.EvtDeviceD0Entry = d0_entry;
	callbacks.EvtDeviceD0Exit = d0_exit;
	callbacks.EvtDeviceSurpriseRemoval = surprise_removal;
	callbacks.EvtDeviceSelfManagedIoInit = io_init;
	callbacks.EvtDeviceSelfManagedIoFlush = io_flush;
	WdfDeviceInitSetPnpPowerEventCallbacks(init, &callbacks);

	WDF_FILEOBJECT_CONFIG_INIT(&file_config, file_create, file_close, file_cleanup);
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, FILE_CONTEXT);
	WdfDeviceInitSetFileObjectConfig(init, &file_config, &attributes);
	/* the framework has the choice */
	WdfDeviceInitSetIoType(init, WdfDeviceIoBufferedOrDirect);

	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DEVICE_CONTEXT);
	attributes.EvtDestroyCallback = destroy_device;
	status = WdfDeviceCreate(&init, &attributes, &device);
	if (status)
		return status;
	context = get_device(device);
	context->state.size = sizeof(context->state);
	context->state.pid = GetCurrentProcessId();
	context->state.version = bind_info.minor;
	context->state.client_is_newer = WdfClientVersionHigherThanFramework;
	context->state.function_count = WdfFunctionCount;
	context->state.structure_count = WdfStructureCount;
	return create_objects(device, context);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, UNICODE_STRING *path)
{
	WDF_DRIVER_CONFIG config;

	/* the name of the service is at the end */
	WDF_DRIVER_CONFIG_INIT(&config, path->Buffer[path->Length / sizeof(WCHAR) - 1] == 'r' ? add_filter : add_device);
	return WdfDriverCreate(driver, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
