/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * A HID minidriver for both frameworks, the way that Microsoft's documentation
 * describes: a filter below mshidkmdf.sys or mshidumdf.sys, which are what the
 * HID class driver knows.  An output report comes back as an input report
 * with all bits inverted.  A value in the device's key says whether reports
 * have numbers.
 */
#ifdef UMDF_VERSION_MAJOR
#include "umdfentry.h"
#else
#include "wdfentry.h"
#endif
#include "testhid.h"

#define HID_CODE(n, method) CTL_CODE(FILE_DEVICE_KEYBOARD, n, method, FILE_ANY_ACCESS)
#define GET_DEVICE_DESCRIPTOR	HID_CODE(0, METHOD_NEITHER)
#define GET_REPORT_DESCRIPTOR	HID_CODE(1, METHOD_NEITHER)
#define READ_REPORT		HID_CODE(2, METHOD_NEITHER)
#define WRITE_REPORT		HID_CODE(3, METHOD_NEITHER)
#define GET_STRING		HID_CODE(4, METHOD_NEITHER)
#define GET_DEVICE_ATTRIBUTES	HID_CODE(9, METHOD_NEITHER)
#define GET_INDEXED_STRING	HID_CODE(120, METHOD_OUT_DIRECT)
#ifdef UMDF_VERSION_MAJOR
#define SET_FEATURE		HID_CODE(20, METHOD_NEITHER)
#define GET_FEATURE		HID_CODE(21, METHOD_NEITHER)
#define SET_OUTPUT_REPORT	HID_CODE(22, METHOD_NEITHER)
#define GET_INPUT_REPORT	HID_CODE(23, METHOD_NEITHER)
#define VERSION			TESTHID_VERSION_UM
#else
#define SET_FEATURE		HID_CODE(100, METHOD_IN_DIRECT)
#define GET_FEATURE		HID_CODE(100, METHOD_OUT_DIRECT)
#define SET_OUTPUT_REPORT	HID_CODE(101, METHOD_IN_DIRECT)
#define GET_INPUT_REPORT	HID_CODE(104, METHOD_OUT_DIRECT)
#define VERSION			TESTHID_VERSION_KM
#endif

struct packet {
	UCHAR *buffer;
	ULONG size;
	UCHAR id;
};

struct attributes {
	ULONG size;
	USHORT vendor, product, version, reserved[11];
};

#pragma pack(push, 1)
struct descriptor {
	UCHAR size, type;
	USHORT version;
	UCHAR country, count, report_type;
	USHORT report_size;
};
#pragma pack(pop)

typedef struct {
	WDFQUEUE readers;
	ULONG numbered;
	UCHAR features[2][TESTHID_FEATURE_SIZE];
	struct testhid_last last;
	UCHAR reports[8][TESTHID_REPORT_SIZE];	/* that nobody has read yet */
	ULONG first, count;
} DEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, get_context)

/* all of it is for a purpose that only its vendor knows, or programs would take it for a keyboard or a joystick */
#define REPORTS \
	0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, \
	0x95, TESTHID_REPORT_SIZE, 0x09, 0x02, 0x81, 0x02, \
	0x95, TESTHID_REPORT_SIZE, 0x09, 0x03, 0x91, 0x02, \
	0x95, TESTHID_FEATURE_SIZE, 0x09, 0x04, 0xb1, 0x02
static const UCHAR plain_descriptor[] = {
	0x06, 0x00, 0xff, 0x09, 0x01, 0xa1, 0x01, REPORTS, 0xc0
};
static const UCHAR numbered_descriptor[] = {
	0x06, 0x00, 0xff, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x01, REPORTS,
	0x85, 0x02, 0x95, TESTHID_FEATURE_SIZE, 0x09, 0x05, 0xb1, 0x02, 0xc0
};

static NTSTATUS reply(WDFREQUEST request, const void *data, size_t size)
{
	NTSTATUS status;
	void *buffer;

	status = WdfRequestRetrieveOutputBuffer(request, size, &buffer, NULL);
	if (!NT_SUCCESS(status))
		return status;
	memcpy(buffer, data, size);
	WdfRequestSetInformation(request, size);
	return status;
}

#ifdef UMDF_VERSION_MAJOR
/* the id is the only thing in the other buffer, or its size */
static NTSTATUS get_packet(WDFREQUEST request, int to_device, size_t in_size, size_t out_size, struct packet *packet)
{
	NTSTATUS status;
	void *id, *buffer;

	if (to_device) {
		status = WdfRequestRetrieveInputBuffer(request, 1, &buffer, NULL);
		packet->id = (UCHAR)out_size;
		packet->size = in_size;
	} else {
		status = WdfRequestRetrieveInputBuffer(request, 1, &id, NULL);
		if (!NT_SUCCESS(status))
			return status;
		if (in_size != 1)
			return STATUS_INVALID_BUFFER_SIZE;
		packet->id = *(UCHAR *)id;
		status = WdfRequestRetrieveOutputBuffer(request, 1, &buffer, NULL);
		packet->size = out_size;
	}
	packet->buffer = buffer;
	return status;
}

static NTSTATUS get_string_id(WDFREQUEST request, ULONG *id)
{
	NTSTATUS status;
	void *buffer;

	status = WdfRequestRetrieveInputBuffer(request, sizeof(*id), &buffer, NULL);
	if (NT_SUCCESS(status))
		*id = *(ULONG *)buffer;
	return status;
}
#else
struct xfer_packet {
	UCHAR *buffer;
	ULONG size;
	UCHAR id;
};

static NTSTATUS get_packet(WDFREQUEST request, int to_device, size_t in_size, size_t out_size, struct packet *packet)
{
	const struct xfer_packet *xfer = WdfRequestWdmGetIrp(request)->UserBuffer;

	if ((to_device ? in_size : out_size) < sizeof(*xfer))
		return STATUS_BUFFER_TOO_SMALL;
	packet->buffer = xfer->buffer;
	packet->size = xfer->size;
	packet->id = xfer->id;
	return STATUS_SUCCESS;
}

static NTSTATUS get_string_id(WDFREQUEST request, ULONG *id)
{
	*id = PtrToUlong(IoGetCurrentIrpStackLocation(WdfRequestWdmGetIrp(request))->
			 Parameters.DeviceIoControl.Type3InputBuffer);
	return STATUS_SUCCESS;
}
#endif

/* an input report, with the id in front if there is one */
static NTSTATUS send_report(DEVICE_CONTEXT *context, WDFREQUEST request, const void *data)
{
	UCHAR report[1 + TESTHID_REPORT_SIZE] = { 1 };

	memcpy(report + 1, data, TESTHID_REPORT_SIZE);
	if (context->numbered)
		return reply(request, report, sizeof(report));
	return reply(request, report + 1, TESTHID_REPORT_SIZE);
}

static NTSTATUS transfer(DEVICE_CONTEXT *context, WDFREQUEST request, ULONG code, size_t in_size, size_t out_size)
{
	int to_device = code != GET_FEATURE && code != GET_INPUT_REPORT, i;
	int skip = context->numbered;	/* the id is a part of the report */
	int feature = code == GET_FEATURE || code == SET_FEATURE;
	ULONG size = feature ? TESTHID_FEATURE_SIZE : TESTHID_REPORT_SIZE;
	struct packet packet;
	NTSTATUS status;
	WDFREQUEST reader;
	UCHAR *data;

	status = get_packet(request, to_device, in_size, out_size, &packet);
	if (!NT_SUCCESS(status))
		return status;
	if (packet.size < size + skip)
		return STATUS_INVALID_BUFFER_SIZE;
	if (!skip ? packet.id : packet.id != 1 && (packet.id != 2 || !feature))
		return STATUS_INVALID_PARAMETER;
	if (skip && to_device && packet.buffer[0] != packet.id)
		return STATUS_DATA_ERROR;
	data = packet.buffer + skip;

	switch (code) {
	case SET_FEATURE:
		memcpy(context->features[packet.id == 2], data, size);
		break;
	case GET_FEATURE:
		memcpy(data, context->features[packet.id == 2], size);
		break;
	case GET_INPUT_REPORT:
		memcpy(data, &context->last, size);
		break;
	default:
		context->last.function = code >> 2;
		context->last.id = packet.id;
		context->last.size = packet.size;
		context->last.first = data[0];
		context->last.last = data[size - 1];
		break;
	}
	if (code == GET_FEATURE || code == GET_INPUT_REPORT)
		packet.buffer[0] = skip ? packet.id : data[0];

	if (code == WRITE_REPORT && context->count < ARRAYSIZE(context->reports)) {
		UCHAR *report = context->reports[(context->first + context->count) % ARRAYSIZE(context->reports)];

		for (i = 0; i < size; i++)
			report[i] = ~data[i];
		if (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(context->readers, &reader)))
			WdfRequestComplete(reader, send_report(context, reader, report));
		else
			context->count++;
	}
	/* the class driver takes one away for the id, which it counts in addition to the report */
	WdfRequestSetInformation(request, packet.size + (code == WRITE_REPORT));
	return STATUS_SUCCESS;
}

static VOID NTAPI device_control(WDFQUEUE queue, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code)
{
	DEVICE_CONTEXT *context = get_context(WdfIoQueueGetDevice(queue));
	const UCHAR *reports = context->numbered ? numbered_descriptor : plain_descriptor;
	USHORT size = context->numbered ? sizeof(numbered_descriptor) : sizeof(plain_descriptor);
	struct descriptor descriptor = { sizeof(descriptor), 0x21, 0x0100, 0, 1, 0x22, size };
	struct attributes attributes = { sizeof(attributes), TESTHID_VENDOR, TESTHID_PRODUCT, VERSION };
	NTSTATUS status;
	ULONG id;

	switch (code) {
	case GET_DEVICE_DESCRIPTOR:
		status = reply(request, &descriptor, sizeof(descriptor));
		break;
	case GET_REPORT_DESCRIPTOR:
		status = reply(request, reports, size);
		break;
	case GET_DEVICE_ATTRIBUTES:
		status = reply(request, &attributes, sizeof(attributes));
		break;
	case GET_STRING:
		status = get_string_id(request, &id);
		if (!NT_SUCCESS(status))
			break;
		if ((USHORT)id == 14)
			status = reply(request, L"LSW", sizeof(L"LSW"));
		else if ((USHORT)id == 15)
			status = reply(request, L"Test device", sizeof(L"Test device"));
		else if ((USHORT)id == 16)
			status = reply(request, L"0815", sizeof(L"0815"));
		else
			status = STATUS_INVALID_PARAMETER;
		break;
	case GET_INDEXED_STRING:
		status = get_string_id(request, &id);
		if (NT_SUCCESS(status))
			status = (USHORT)id == TESTHID_STRING ? reply(request, L"Five", sizeof(L"Five")) :
				 STATUS_INVALID_PARAMETER;
		break;
	case READ_REPORT:
		if (!context->count) {
			status = WdfRequestForwardToIoQueue(request, context->readers);
			if (NT_SUCCESS(status))
				return;
			break;
		}
		status = send_report(context, request, context->reports[context->first]);
		context->first = (context->first + 1) % ARRAYSIZE(context->reports);
		context->count--;
		break;
	case WRITE_REPORT:
	case SET_FEATURE:
	case GET_FEATURE:
	case SET_OUTPUT_REPORT:
	case GET_INPUT_REPORT:
		status = transfer(context, request, code, in_size, out_size);
		break;
	default:
		status = STATUS_NOT_IMPLEMENTED;
		break;
	}
	WdfRequestComplete(request, status);
}

static NTSTATUS NTAPI add_device(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
	WCHAR name[] = L"NumberedReports";
	UNICODE_STRING numbered = { sizeof(name) - sizeof(WCHAR), sizeof(name), name };
	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_IO_QUEUE_CONFIG config;
	DEVICE_CONTEXT *context;
	WDFDEVICE device;
	NTSTATUS status;
	WDFKEY key;

	WdfFdoInitSetFilter(init);
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DEVICE_CONTEXT);
	status = WdfDeviceCreate(&init, &attributes, &device);
	if (!NT_SUCCESS(status))
		return status;
	context = get_context(device);

	status = WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_READ, NULL, &key);
	if (!NT_SUCCESS(status))
		return status;
	status = WdfRegistryQueryULong(key, &numbered, &context->numbered);
	WdfRegistryClose(key);
	if (!NT_SUCCESS(status))
		return status;

	WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&config, WdfIoQueueDispatchSequential);
#ifdef UMDF_VERSION_MAJOR
	config.EvtIoDeviceControl = device_control;
#else
	config.EvtIoInternalDeviceControl = device_control;
#endif
	status = WdfIoQueueCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, NULL);
	if (!NT_SUCCESS(status))
		return status;
	WDF_IO_QUEUE_CONFIG_INIT(&config, WdfIoQueueDispatchManual);
	return WdfIoQueueCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, &context->readers);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, UNICODE_STRING *path)
{
	WDF_DRIVER_CONFIG config;

	WDF_DRIVER_CONFIG_INIT(&config, add_device);
	return WdfDriverCreate(driver, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
