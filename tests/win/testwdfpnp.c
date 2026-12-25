/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * A driver for a plug and play device, written for Microsoft's driver
 * framework.  The device is a bus: programs plug devices into it, as drivers
 * for virtual game controllers do.  It is installed by wdfpnp.c.
 */
#include "wdfentry.h"
#include <initguid.h>
#include <wdmguid.h>

/* of the bus and of the devices on it */
DEFINE_GUID(bus_interface, 0x3b5a52a1, 0x6d41, 0x4e4a, 0x9c, 0x59, 0x0e, 0x1d, 0x3a, 0x2b, 0x77, 0x01);
DEFINE_GUID(child_interface, 0x3b5a52a1, 0x6d41, 0x4e4a, 0x9c, 0x59, 0x0e, 0x1d, 0x3a, 0x2b, 0x77, 0x02);
DEFINE_GUID(child_class, 0x3b5a52a1, 0x6d41, 0x4e4a, 0x9c, 0x59, 0x0e, 0x1d, 0x3a, 0x2b, 0x77, 0x03);

typedef struct {
	WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER header;
	ULONG serial;
} CHILD_ID;

typedef struct {
	WDFQUEUE powered;
} BUS_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BUS_CONTEXT, get_bus)

typedef struct {
	ULONG serial;
	WDFQUEUE waiting;
} CHILD_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CHILD_CONTEXT, get_child)

static struct pnp_state state;

/* ---- the devices on the bus ---- */

static void NTAPI child_ioctl(WDFQUEUE queue, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code)
{
	CHILD_CONTEXT *child = get_child(WdfIoQueueGetDevice(queue));
	NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
	ULONG *out;

	switch (code) {
	case IOCTL_WDF_PNP_SERIAL:
		status = WdfRequestRetrieveOutputBuffer(request, sizeof(*out), (void **)&out, NULL);
		if (status)
			break;
		*out = child->serial;
		WdfRequestCompleteWithInformation(request, status, sizeof(*out));
		return;
	case IOCTL_WDF_PNP_WAIT:
		status = WdfRequestForwardToIoQueue(request, child->waiting);
		if (status)
			break;
		return;
	case IOCTL_WDF_PNP_BREAK:
		WdfDeviceSetFailed(WdfIoQueueGetDevice(queue), WdfDeviceFailedNoRestart);
		status = STATUS_SUCCESS;
		break;
	}
	WdfRequestComplete(request, status);
}

/* the system asked for all of this before it started the device */
static NTSTATUS NTAPI child_init(WDFDEVICE device)
{
	ULONG serial = get_child(device)->serial, value, len;
	WCHAR text[40];
	NTSTATUS status;
	GUID guid;

	status = WdfDeviceQueryProperty(device, DevicePropertyBusTypeGuid, sizeof(guid), &guid, &len);
	CHECK(!status && len == sizeof(guid) && !memcmp(&guid, &child_class, sizeof(guid)));
	status = WdfDeviceQueryProperty(device, DevicePropertyLegacyBusType, sizeof(value), &value, &len);
	CHECK(!status && value == PNPBus);
	status = WdfDeviceQueryProperty(device, DevicePropertyBusNumber, sizeof(value), &value, &len);
	CHECK(!status && value == 7);
	status = WdfDeviceQueryProperty(device, DevicePropertyAddress, sizeof(value), &value, &len);
	CHECK(!status && value == serial);
	status = WdfDeviceQueryProperty(device, DevicePropertyUINumber, sizeof(value), &value, &len);
	CHECK(!status && value == serial);
	status = WdfDeviceQueryProperty(device, DevicePropertyLocationInformation, sizeof(text), text, &len);
	CHECK(!status && !wcscmp(text, L"Test bus"));
	status = WdfDeviceQueryProperty(device, DevicePropertyLocationInformation, 4, text, &len);
	CHECK(status == STATUS_BUFFER_TOO_SMALL && len == sizeof(L"Test bus"));
	status = WdfDeviceQueryProperty(device, DevicePropertyFriendlyName, sizeof(text), text, &len);
	CHECK(status == STATUS_OBJECT_NAME_NOT_FOUND);
	return STATUS_SUCCESS;
}

static void NTAPI child_cleanup(WDFOBJECT device)
{
	InterlockedIncrement((LONG *)&state.children_gone);
}

static NTSTATUS NTAPI create_child(WDFCHILDLIST list, WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER *header,
				   struct WDFDEVICE_INIT *init)
{
	DECLARE_CONST_UNICODE_STRING(hardware_id, L"LSWTEST\\Child");
	DECLARE_CONST_UNICODE_STRING(compatible_id, L"LSWTEST\\Thing");
	DECLARE_CONST_UNICODE_STRING(location, L"Test bus");
	CHILD_ID *id = CONTAINING_RECORD(header, CHILD_ID, header);
	WDF_DEVICE_PNP_CAPABILITIES pnp_caps;
	WDF_DEVICE_POWER_CAPABILITIES power_caps;
	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
	WDF_IO_QUEUE_CONFIG config;
	UNICODE_STRING text;
	WCHAR text_buffer[40];
	CHILD_CONTEXT *child;
	WDFDEVICE device;
	NTSTATUS status;

	WdfDeviceInitSetDeviceType(init, FILE_DEVICE_UNKNOWN);
	/* it works without a driver of its own */
	status = WdfPdoInitAssignRawDevice(init, &child_class);
	CHECK(!status);
	status = WdfPdoInitAssignDeviceID(init, &hardware_id);
	CHECK(!status);
	status = WdfPdoInitAddHardwareID(init, &hardware_id);
	CHECK(!status);
	status = WdfPdoInitAddCompatibleID(init, &compatible_id);
	CHECK(!status);
	RtlStringCbPrintfW(text_buffer, sizeof(text_buffer), L"%02d", id->serial);
	RtlInitUnicodeString(&text, text_buffer);
	status = WdfPdoInitAssignInstanceID(init, &text);
	CHECK(!status);
	RtlStringCbPrintfW(text_buffer, sizeof(text_buffer), L"Test child %d", id->serial);
	RtlInitUnicodeString(&text, text_buffer);
	status = WdfPdoInitAddDeviceText(init, &text, &location, 0x409);
	CHECK(!status);
	WdfPdoInitSetDefaultLocale(init, 0x409);
	WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
	callbacks.EvtDeviceSelfManagedIoInit = child_init;
	WdfDeviceInitSetPnpPowerEventCallbacks(init, &callbacks);

	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CHILD_CONTEXT);
	attributes.EvtCleanupCallback = child_cleanup;
	status = WdfDeviceCreate(&init, &attributes, &device);
	CHECK(!status);
	if (status)
		return status;
	child = get_child(device);
	child->serial = id->serial;
	CHECK(WdfPdoGetParent(device) == WdfChildListGetDevice(list));

	WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&config, WdfIoQueueDispatchParallel);
	config.EvtIoDeviceControl = child_ioctl;
	status = WdfIoQueueCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, NULL);
	CHECK(!status);
	WDF_IO_QUEUE_CONFIG_INIT(&config, WdfIoQueueDispatchManual);
	status = WdfIoQueueCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, &child->waiting);
	CHECK(!status);

	WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnp_caps);
	pnp_caps.Removable = WdfTrue;
	pnp_caps.SurpriseRemovalOK = WdfTrue;
	pnp_caps.UniqueID = WdfTrue;
	pnp_caps.Address = id->serial;
	pnp_caps.UINumber = id->serial;
	WdfDeviceSetPnpCapabilities(device, &pnp_caps);
	WDF_DEVICE_POWER_CAPABILITIES_INIT(&power_caps);
	power_caps.DeviceState[PowerSystemWorking] = PowerDeviceD0;
	power_caps.DeviceState[PowerSystemShutdown] = PowerDeviceD3;
	WdfDeviceSetPowerCapabilities(device, &power_caps);

	status = WdfDeviceCreateDeviceInterface(device, &child_interface, NULL);
	CHECK(!status);
	InterlockedIncrement((LONG *)&state.children_created);
	return status;
}

/* ---- the bus ---- */

static NTSTATUS NTAPI prepare_hardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
	NTSTATUS status = 0;

	state.prepared++;
	state.d0_entries = state.d0_exits = 0;
	CHECK(!WdfCmResourceListGetCount(raw) && !WdfCmResourceListGetCount(translated));
	return status;
}

static NTSTATUS NTAPI release_hardware(WDFDEVICE device, WDFCMRESLIST translated)
{
	state.released++;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI d0_entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
	NTSTATUS status = previous;

	CHECK(previous == (state.d0_entries ? WdfPowerDeviceD3 : WdfPowerDeviceD3Final));
	CHECK(!state.powered);
	state.d0_entries++;
	state.powered = 1;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI d0_exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
	NTSTATUS status = target;

	CHECK(target == WdfPowerDeviceD3 || target == WdfPowerDeviceD3Final);
	CHECK(state.powered);
	state.d0_exits++;
	state.powered = 0;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI io_init(WDFDEVICE device)
{
	state.io_started++;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI io_suspend(WDFDEVICE device)
{
	state.io_suspended++;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI io_restart(WDFDEVICE device)
{
	state.io_restarted++;
	return STATUS_SUCCESS;
}

static NTSTATUS return_state(WDFREQUEST request)
{
	struct pnp_state *out;
	NTSTATUS status = WdfRequestRetrieveOutputBuffer(request, sizeof(*out), (void **)&out, NULL);

	if (status)
		return status;
	*out = state;
	WdfRequestCompleteWithInformation(request, status, sizeof(*out));
	return STATUS_PENDING;
}

/* its queue works while the device sleeps */
static void NTAPI bus_ioctl(WDFQUEUE queue, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code)
{
	NTSTATUS status;

	if (code == IOCTL_WDF_PNP_STATE)
		status = return_state(request);
	else if (!(status = WdfRequestForwardToIoQueue(request, get_bus(WdfIoQueueGetDevice(queue))->powered)))
		return;
	if (status != STATUS_PENDING)
		WdfRequestComplete(request, status);
}

/* and this one's wakes it up */
static void NTAPI powered_ioctl(WDFQUEUE queue, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code)
{
	WDFCHILDLIST list = WdfFdoGetDefaultChildList(WdfIoQueueGetDevice(queue));
	NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
	ULONG *serial;
	CHILD_ID id;

	CHECK(state.powered);
	WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&id.header, sizeof(id));
	switch (code) {
	case IOCTL_WDF_PNP_WAKE:
		status = return_state(request);
		break;
	case IOCTL_WDF_PNP_PLUG:
	case IOCTL_WDF_PNP_UNPLUG:
		status = WdfRequestRetrieveInputBuffer(request, sizeof(*serial), (void **)&serial, NULL);
		if (status)
			break;
		id.serial = *serial;
		if (code == IOCTL_WDF_PNP_PLUG)
			status = WdfChildListAddOrUpdateChildDescriptionAsPresent(list, &id.header, NULL);
		else
			status = WdfChildListUpdateChildDescriptionAsMissing(list, &id.header);
		if (status == STATUS_OBJECT_NAME_EXISTS)
			status = STATUS_OBJECT_NAME_COLLISION;
		break;
	}
	if (status != STATUS_PENDING)
		WdfRequestComplete(request, status);
}

static void test_properties(WDFDEVICE device)
{
	DECLARE_CONST_UNICODE_STRING(value, L"FromInf");
	WCHAR text[80];
	ULONG len, number;
	WDFMEMORY memory;
	NTSTATUS status;
	WDFKEY key;

	status = WdfDeviceQueryProperty(device, DevicePropertyHardwareID, sizeof(text), text, &len);
	CHECK(!status && !wcscmp(text, L"Root\\LswWdfPnp"));
	status = WdfDeviceAllocAndQueryProperty(device, DevicePropertyEnumeratorName, PagedPool,
						WDF_NO_OBJECT_ATTRIBUTES, &memory);
	CHECK(!status && !_wcsicmp(WdfMemoryGetBuffer(memory, NULL), L"ROOT"));
	/* it has the values that the .inf file asked for */
	status = WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
	CHECK(!status);
	if (!status) {
		status = WdfRegistryQueryULong(key, &value, &number);
		CHECK(!status && number == 1234);
		WdfRegistryClose(key);
	}
	CHECK(WdfDeviceWdmGetPhysicalDevice(device) != WdfDeviceWdmGetDeviceObject(device));
	CHECK(WdfDeviceWdmGetAttachedDevice(device) == WdfDeviceWdmGetPhysicalDevice(device));
	CHECK(WdfDeviceGetDevicePnpState(device) == WdfDevStatePnpInit);
}

static NTSTATUS NTAPI device_add(WDFDRIVER driver, struct WDFDEVICE_INIT *init)
{
	WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS idle;
	WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
	PNP_BUS_INFORMATION bus_info = { child_class, PNPBus, 7 };
	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_CHILD_LIST_CONFIG children;
	WDF_IO_QUEUE_CONFIG config;
	WDFDEVICE device;
	NTSTATUS status;

	WdfDeviceInitSetDeviceType(init, FILE_DEVICE_BUS_EXTENDER);
	WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
	callbacks.EvtDevicePrepareHardware = prepare_hardware;
	callbacks.EvtDeviceReleaseHardware = release_hardware;
	callbacks.EvtDeviceD0Entry = d0_entry;
	callbacks.EvtDeviceD0Exit = d0_exit;
	callbacks.EvtDeviceSelfManagedIoInit = io_init;
	callbacks.EvtDeviceSelfManagedIoSuspend = io_suspend;
	callbacks.EvtDeviceSelfManagedIoRestart = io_restart;
	WdfDeviceInitSetPnpPowerEventCallbacks(init, &callbacks);
	WDF_CHILD_LIST_CONFIG_INIT(&children, sizeof(CHILD_ID), create_child);
	WdfFdoInitSetDefaultChildListConfig(init, &children, WDF_NO_OBJECT_ATTRIBUTES);

	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, BUS_CONTEXT);
	status = WdfDeviceCreate(&init, &attributes, &device);
	CHECK(!status);
	if (status)
		return status;
	test_properties(device);

	WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&config, WdfIoQueueDispatchParallel);
	config.EvtIoDeviceControl = bus_ioctl;
	config.PowerManaged = WdfFalse;
	status = WdfIoQueueCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, NULL);
	CHECK(!status);
	WDF_IO_QUEUE_CONFIG_INIT(&config, WdfIoQueueDispatchSequential);
	config.EvtIoDeviceControl = powered_ioctl;
	config.PowerManaged = WdfTrue;
	status = WdfIoQueueCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, &get_bus(device)->powered);
	CHECK(!status);

	/* sleeps after a while without requests */
	WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&idle, IdleCannotWakeFromS0);
	idle.IdleTimeout = 300;
	idle.UserControlOfIdleSettings = IdleDoNotAllowUserControl;
	idle.Enabled = WdfTrue;
	status = WdfDeviceAssignS0IdleSettings(device, &idle);
	CHECK(!status);

	WdfDeviceSetBusInformationForChildren(device, &bus_info);
	status = WdfDeviceCreateDeviceInterface(device, &bus_interface, NULL);
	CHECK(!status);
	return STATUS_SUCCESS;
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *object, UNICODE_STRING *path)
{
	WDF_DRIVER_CONFIG config;

	report = &state.report;
	WDF_DRIVER_CONFIG_INIT(&config, device_add);
	return WdfDriverCreate(object, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
