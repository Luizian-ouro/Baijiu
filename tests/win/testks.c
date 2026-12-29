// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A camera without hardware, as an AVStream minidriver, and a filter that
 * inverts bytes.  ks.c installs it, and looks at what programs get from it.
 */
#include <initguid.h>
#include <wdm.h>
#include <windef.h>
typedef WCHAR TCHAR;	/* ksmedia.h wants it */
#include <punknown.h>
#include <ks.h>
#include <ksmedia.h>
#include "testks.h"

/* the types of the callbacks have no calling convention in these headers, therefore the casts to PVOID below */

#define TAG		0x736b534c
#define SIZEOF(a)	(sizeof(a) / sizeof((a)[0]))

DEFINE_GUID(test_set, 0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x01);
DEFINE_GUID(category_camera, 0xe5323777, 0xf976, 0x4f5b, 0x9b, 0x55, 0xb9, 0x46, 0x99, 0xc4, 0x6e, 0x44);
DEFINE_GUID(invert_category, 0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x03);
DEFINE_GUID(node_type, 0x7d1f6a30, 0x54e2, 0x4c0b, 0xa1, 0x3e, 0x11, 0x22, 0x33, 0x44, 0x55, 0x04);

static struct test_stats stats;
static LONG test_mode;
static LONG node_value = 5;

/***********************************************************************
 * pictures
 */

struct camera_pin {
	PKSPIN pin;
	ULONG size, number;
	LONGLONG frame_time, due;
	int mode;
	BOOLEAN running;
	KTIMER timer;
	KDPC dpc;
	PIKSREFERENCECLOCK clock;
};

struct clone_context {
	ULONG magic;
};

static void draw(PKSSTREAM_POINTER ptr, struct camera_pin *camera)
{
	ULONG i, n = camera->number++, size = camera->size;
	PKSSTREAM_HEADER header = ptr->StreamHeader;
	PUCHAR data = ptr->OffsetOut.Data;

	InterlockedIncrement(&stats.frames);
	if (ptr->OffsetOut.Remaining < size) {
		KsStreamPointerSetStatusCode(ptr, STATUS_BUFFER_TOO_SMALL);
		return;
	}
	for (i = 4; i < size; i++) data[i] = PICTURE_BYTE(n, i);
	*(ULONG *)data = n;
	header->DataUsed = size;
	header->Duration = camera->frame_time;
	header->PresentationTime.Time = 0;
	header->PresentationTime.Numerator = header->PresentationTime.Denominator = 1;
	header->OptionsFlags = KSSTREAM_HEADER_OPTIONSF_SPLICEPOINT;
	if (camera->clock) {
		header->PresentationTime.Time = camera->clock->lpVtbl->GetTime(camera->clock);
		header->OptionsFlags |= KSSTREAM_HEADER_OPTIONSF_TIMEVALID | KSSTREAM_HEADER_OPTIONSF_DURATIONVALID;
	}
	/* what is behind these members is different for 32-bit programs */
	if (header->Size >= sizeof(*header) + FIELD_OFFSET(KS_FRAME_INFO, hDirectDraw)) {
		PKS_FRAME_INFO info = (PKS_FRAME_INFO)(header + 1);
		info->PictureNumber = n;
		info->DropCount = 0;
	}
}

static void delete_clone(PKSSTREAM_POINTER clone)
{
	KsStreamPointerDelete(clone);
	InterlockedDecrement(&stats.clones);
}

static void NTAPI clone_cancelled(PKSSTREAM_POINTER clone)
{
	InterlockedIncrement(&stats.cancelled);
	delete_clone(clone);
}

static void NTAPI clone_timeout(PKSSTREAM_POINTER clone)
{
	struct camera_pin *camera = clone->Pin->Context;

	if (((struct clone_context *)clone->Context)->magic != TAG) return;
	/* if it goes on, the clone gets another one */
	if (!camera->running) return;
	if (KsStreamPointerLock(clone)) return;
	draw(clone, camera);
	delete_clone(clone);
}

static void NTAPI camera_dpc(PKDPC dpc, PVOID context, PVOID arg1, PVOID arg2)
{
	struct camera_pin *camera = context;
	PKSSTREAM_POINTER ptr;

	(void)dpc; (void)arg1; (void)arg2;
	if (!camera->running) return;
	switch (camera->mode) {
	case MODE_LOCKED:
		if (!(ptr = KsPinGetFirstCloneStreamPointer(camera->pin))) {
			camera->number++;
			return;
		}
		draw(ptr, camera);
		delete_clone(ptr);
		break;
	case MODE_LEADING:
		if (!(ptr = KsPinGetLeadingEdgeStreamPointer(camera->pin, KSSTREAM_POINTER_STATE_LOCKED))) {
			camera->number++;
			return;
		}
		draw(ptr, camera);
		/* in two halves, which count as used without that we say so */
		ptr->StreamHeader->DataUsed = 0;
		KsStreamPointerAdvanceOffsets(ptr, 0, camera->size / 2, FALSE);
		if (ptr->StreamHeader->DataUsed != camera->size / 2) KsStreamPointerSetStatusCode(ptr, STATUS_UNSUCCESSFUL);
		KsStreamPointerAdvanceOffsetsAndUnlock(ptr, 0, camera->size - camera->size / 2, TRUE);
		break;
	}
}

/* takes all the buffers that there are; with MODE_LEADING they wait in the queue */
static NTSTATUS NTAPI camera_process(PKSPIN pin)
{
	struct camera_pin *camera = pin->Context;
	PKSSTREAM_POINTER ptr, clone;
	LONGLONG now = KeQueryInterruptTime();
	NTSTATUS status;

	if (camera->mode == MODE_LEADING) return STATUS_PENDING;
	ptr = KsPinGetLeadingEdgeStreamPointer(pin, KSSTREAM_POINTER_STATE_LOCKED);
	while (ptr) {
		if ((status = KsStreamPointerClone(ptr, camera->mode == MODE_LOCKED ? NULL : (PVOID)clone_cancelled,
						   sizeof(struct clone_context), &clone))) {
			KsStreamPointerUnlock(ptr, FALSE);
			break;
		}
		InterlockedIncrement(&stats.clones);
		((struct clone_context *)clone->Context)->magic = TAG;
		clone->StreamHeader->DataUsed = 0;
		if (camera->mode == MODE_TIMEOUT) {
			camera->due = (camera->due > now ? camera->due : now) + camera->frame_time;
			KsStreamPointerScheduleTimeout(clone, (PVOID)clone_timeout, camera->due - now);
		}
		if (camera->mode != MODE_LOCKED) KsStreamPointerUnlock(clone, FALSE);
		if (KsStreamPointerAdvance(ptr)) break;
	}
	return STATUS_PENDING;
}

static NTSTATUS NTAPI camera_set_state(PKSPIN pin, KSSTATE to, KSSTATE from)
{
	struct camera_pin *camera = pin->Context;
	PKS_VIDEOINFOHEADER info = &((PKS_DATAFORMAT_VIDEOINFOHEADER)pin->ConnectionFormat)->VideoInfoHeader;
	PKSSTREAM_POINTER clone;
	LARGE_INTEGER due;

	switch (to) {
	case KSSTATE_ACQUIRE:
		if (from != KSSTATE_STOP) break;
		camera->size = info->bmiHeader.biSizeImage;
		camera->frame_time = info->AvgTimePerFrame ? info->AvgTimePerFrame : FRAME_TIME;
		camera->number = 0;
		camera->due = 0;
		camera->mode = test_mode;
		if (KsPinGetReferenceClockInterface(pin, &camera->clock)) camera->clock = NULL;
		break;
	case KSSTATE_RUN:
		InterlockedIncrement(&stats.starts);
		if (camera->mode == MODE_TIMEOUT) {
			/* the pictures have to stay in order */
			camera->due = KeQueryInterruptTime();
			for (clone = KsPinGetFirstCloneStreamPointer(pin); clone; clone = KsStreamPointerGetNextClone(clone)) {
				camera->due += camera->frame_time;
				KsStreamPointerScheduleTimeout(clone, (PVOID)clone_timeout, camera->due - KeQueryInterruptTime());
			}
		}
		camera->running = TRUE;
		if (camera->mode == MODE_LOCKED || camera->mode == MODE_LEADING) {
			due.QuadPart = -camera->frame_time;
			KeSetTimerEx(&camera->timer, due, (LONG)(camera->frame_time / 10000), &camera->dpc);
		}
		break;
	case KSSTATE_PAUSE:
		if (from != KSSTATE_RUN) break;
		camera->running = FALSE;
		KeCancelTimer(&camera->timer);
		KeFlushQueuedDpcs();
		break;
	case KSSTATE_STOP:
		InterlockedIncrement(&stats.stops);
		KsPinGenerateEvents(pin, &test_set, TEST_STOPPED, 0, NULL, NULL, NULL);
		if (camera->clock) camera->clock->lpVtbl->Release(camera->clock);
		camera->clock = NULL;
		/* the hardware has nothing left to do for them */
		if (camera->mode == MODE_LOCKED)
			while ((clone = KsPinGetFirstCloneStreamPointer(pin))) delete_clone(clone);
		break;
	}
	return STATUS_SUCCESS;
}

/***********************************************************************
 * formats
 */

#define FOURCC_YUY2	0x32595559
#define FOURCC_NV12	0x3231564e

#define VIDEO_RANGE(name, type, bits, planes12, compression) \
static const KS_DATARANGE_VIDEO name = { \
	{ { sizeof(KS_DATARANGE_VIDEO), 0, MAX_WIDTH * MAX_HEIGHT * (bits) / 8, 0, \
	    { STATIC_KSDATAFORMAT_TYPE_VIDEO }, type, { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO } } }, \
	TRUE, FALSE, 0, 0, \
	{ { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO }, 0, { MAX_WIDTH, MAX_HEIGHT }, { MIN_WIDTH, MIN_HEIGHT }, \
	  { MAX_WIDTH, MAX_HEIGHT }, STEP, STEP, STEP, STEP, { MIN_WIDTH, MIN_HEIGHT }, { MAX_WIDTH, MAX_HEIGHT }, \
	  STEP, STEP, 0, 0, 0, 0, FRAME_TIME, 10 * FRAME_TIME, \
	  MIN_WIDTH * MIN_HEIGHT * (bits) * 10, MAX_WIDTH * MAX_HEIGHT * (bits) * 100 }, \
	{ { 0 }, { 0 }, MAX_WIDTH * MAX_HEIGHT * (bits) * 100, 0, FRAME_TIME, \
	  { sizeof(KS_BITMAPINFOHEADER), MAX_WIDTH, MAX_HEIGHT, 1, bits, compression, MAX_WIDTH * MAX_HEIGHT * (bits) / 8 } } \
}
#define RGB24_TYPE	{ 0xe436eb7d, 0x524f, 0x11ce, { 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 } }
#define YUY2_TYPE	{ FOURCC_YUY2, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } }
#define NV12_TYPE	{ FOURCC_NV12, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } }
VIDEO_RANGE(range_rgb24, RGB24_TYPE, 24, 0, 0);
VIDEO_RANGE(range_yuy2, YUY2_TYPE, 16, 0, FOURCC_YUY2);
VIDEO_RANGE(range_nv12, NV12_TYPE, 12, 1, FOURCC_NV12);

static const PKSDATARANGE camera_ranges[] = {
	(PKSDATARANGE)&range_rgb24, (PKSDATARANGE)&range_yuy2, (PKSDATARANGE)&range_nv12,
};

static NTSTATUS NTAPI camera_set_format(PKSPIN pin, PKSDATAFORMAT old_format, PKSMULTIPLE_ITEM old_list,
				  const KSDATARANGE *range, const KSATTRIBUTE_LIST *attributes)
{
	const KS_DATARANGE_VIDEO *video = (const KS_DATARANGE_VIDEO *)range;
	PKS_DATAFORMAT_VIDEOINFOHEADER format = (PKS_DATAFORMAT_VIDEOINFOHEADER)pin->ConnectionFormat;
	PKS_BITMAPINFOHEADER bitmap = &format->VideoInfoHeader.bmiHeader;
	PKSALLOCATOR_FRAMING_EX framing;
	NTSTATUS status;
	ULONG size;

	(void)old_list; (void)attributes;
	InterlockedIncrement(&stats.formats);
	if (format->DataFormat.FormatSize < sizeof(*format)) return STATUS_NO_MATCH;
	if (bitmap->biBitCount != video->VideoInfoHeader.bmiHeader.biBitCount ||
	    bitmap->biCompression != video->VideoInfoHeader.bmiHeader.biCompression ||
	    bitmap->biWidth < MIN_WIDTH || bitmap->biWidth > MAX_WIDTH || bitmap->biWidth % STEP ||
	    bitmap->biHeight < MIN_HEIGHT || bitmap->biHeight > MAX_HEIGHT || bitmap->biHeight % STEP)
		return STATUS_NO_MATCH;
	size = bitmap->biWidth * bitmap->biHeight * bitmap->biBitCount / 8;
	if (bitmap->biSizeImage != size) return STATUS_NO_MATCH;
	/* not while it runs */
	if (old_format && pin->DeviceState != KSSTATE_STOP) return STATUS_INVALID_DEVICE_STATE;

	/* the size of the buffers depends on it */
	if ((status = KsEdit(pin, &pin->Descriptor, TAG))) return status;
	if ((status = KsEdit(pin, &pin->Descriptor->AllocatorFraming, TAG))) return status;
	framing = (PKSALLOCATOR_FRAMING_EX)pin->Descriptor->AllocatorFraming;
	framing->FramingItem[0].Frames = 3;
	framing->FramingItem[0].PhysicalRange.MinFrameSize = framing->FramingItem[0].PhysicalRange.MaxFrameSize =
		framing->FramingItem[0].FramingRange.Range.MinFrameSize =
		framing->FramingItem[0].FramingRange.Range.MaxFrameSize = size;
	framing->FramingItem[0].PhysicalRange.Stepping = framing->FramingItem[0].FramingRange.Range.Stepping = 0;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI camera_intersect(PVOID context, PIRP irp, PKSP_PIN pin, PKSDATARANGE caller, PKSDATARANGE range,
				 ULONG size, PVOID data, PULONG data_size)
{
	const KS_DATARANGE_VIDEO *video = (const KS_DATARANGE_VIDEO *)range, *wanted = (const KS_DATARANGE_VIDEO *)caller;
	PKS_DATAFORMAT_VIDEOINFOHEADER format = data;
	PKS_BITMAPINFOHEADER bitmap;

	(void)context; (void)irp; (void)pin;
	if (!IsEqualGUID(&caller->Specifier, &KSDATAFORMAT_SPECIFIER_VIDEOINFO) || caller->FormatSize < sizeof(*wanted) ||
	    wanted->VideoInfoHeader.bmiHeader.biBitCount != video->VideoInfoHeader.bmiHeader.biBitCount)
		return STATUS_NO_MATCH;
	*data_size = sizeof(*format);
	if (!size) return STATUS_BUFFER_OVERFLOW;
	if (size < sizeof(*format)) return STATUS_BUFFER_TOO_SMALL;
	format->DataFormat = range[0];
	format->DataFormat.FormatSize = sizeof(*format);
	format->VideoInfoHeader = wanted->VideoInfoHeader;
	bitmap = &format->VideoInfoHeader.bmiHeader;
	if (bitmap->biWidth < MIN_WIDTH || bitmap->biWidth > MAX_WIDTH) bitmap->biWidth = MAX_WIDTH;
	if (bitmap->biHeight < MIN_HEIGHT || bitmap->biHeight > MAX_HEIGHT) bitmap->biHeight = MAX_HEIGHT;
	bitmap->biSizeImage = bitmap->biWidth * bitmap->biHeight * bitmap->biBitCount / 8;
	format->DataFormat.SampleSize = bitmap->biSizeImage;
	return STATUS_SUCCESS;
}

/***********************************************************************
 * the filter of the camera
 */

static NTSTATUS NTAPI camera_create(PKSPIN pin, PIRP irp)
{
	struct camera_pin *camera;

	(void)irp;
	if (!(camera = ExAllocatePoolWithTag(NonPagedPool, sizeof(*camera), TAG))) return STATUS_INSUFFICIENT_RESOURCES;
	RtlZeroMemory(camera, sizeof(*camera));
	/* it is gone when the pin is */
	if (KsAddItemToObjectBag(pin->Bag, camera, NULL)) {
		ExFreePoolWithTag(camera, TAG);
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	camera->pin = pin;
	KeInitializeTimerEx(&camera->timer, NotificationTimer);
	KeInitializeDpc(&camera->dpc, camera_dpc, camera);
	pin->Context = camera;
	InterlockedIncrement(&stats.pins);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI camera_close(PKSPIN pin, PIRP irp)
{
	(void)pin; (void)irp;
	InterlockedDecrement(&stats.pins);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI filter_create(PKSFILTER filter, PIRP irp)
{
	(void)filter; (void)irp;
	InterlockedIncrement(&stats.filters);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI filter_close(PKSFILTER filter, PIRP irp)
{
	(void)filter; (void)irp;
	InterlockedDecrement(&stats.filters);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI get_stats(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
	(void)request;
	*(struct test_stats *)data = stats;
	irp->IoStatus.Information = sizeof(stats);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI get_mode(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
	(void)request;
	*(LONG *)data = test_mode;
	irp->IoStatus.Information = sizeof(LONG);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI set_mode(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
	(void)irp; (void)request;
	if (*(LONG *)data > MODE_NEVER) return STATUS_INVALID_PARAMETER;
	test_mode = *(LONG *)data;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI get_node_value(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
	(void)request;
	if (KsGetNodeIdFromIrp(irp) != 0) return STATUS_INVALID_PARAMETER;
	*(LONG *)data = node_value;
	irp->IoStatus.Information = sizeof(LONG);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI set_node_value(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
	(void)irp; (void)request;
	node_value = *(LONG *)data;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI add_numbers(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
	const LONG *numbers = (const LONG *)(request + 1);

	*(LONG *)data = numbers[0] + numbers[1];
	irp->IoStatus.Information = sizeof(LONG);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI get_selftest(PIRP irp, PKSIDENTIFIER request, PVOID data);

static LONG brightness = BRIGHTNESS, brightness_flags = KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO;

static NTSTATUS NTAPI get_brightness(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
	KSPROPERTY_VIDEOPROCAMP_S *value = data;

	value->Property = *request;
	value->Value = brightness;
	value->Flags = brightness_flags;
	value->Capabilities = KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO | KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
	irp->IoStatus.Information = sizeof(*value);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI set_brightness(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
	const KSPROPERTY_VIDEOPROCAMP_S *value = data;

	(void)irp; (void)request;
	if (value->Value < MIN_BRIGHTNESS || value->Value > MAX_BRIGHTNESS) return STATUS_INVALID_PARAMETER;
	brightness = value->Value;
	brightness_flags = value->Flags;
	return STATUS_SUCCESS;
}

static const KSPROPERTY_STEPPING_LONG brightness_range[] = {
	{ .SteppingDelta = BRIGHTNESS_STEP, .Bounds = {{ .SignedMinimum = MIN_BRIGHTNESS, .SignedMaximum = MAX_BRIGHTNESS }} },
};
static const LONG default_brightness[] = { BRIGHTNESS };
static const KSPROPERTY_MEMBERSLIST brightness_members[] = {
	{ { KSPROPERTY_MEMBER_STEPPEDRANGES, sizeof(brightness_range), 1, 0 }, brightness_range },
	{ { KSPROPERTY_MEMBER_VALUES, sizeof(default_brightness), 1, KSPROPERTY_MEMBER_FLAG_DEFAULT }, default_brightness },
};
static const KSPROPERTY_VALUES brightness_values = {
	{ STATIC_KSPROPTYPESETID_General, VT_I4, 0 }, SIZEOF(brightness_members), brightness_members
};
static const KSPROPERTY_ITEM amp_properties[] = {
	{ .PropertyId = KSPROPERTY_VIDEOPROCAMP_BRIGHTNESS, .GetPropertyHandler = (PVOID)get_brightness,
	  .MinProperty = sizeof(KSPROPERTY_VIDEOPROCAMP_S), .MinData = sizeof(KSPROPERTY_VIDEOPROCAMP_S),
	  .SetPropertyHandler = (PVOID)set_brightness, .Values = &brightness_values },
};
static const GUID amp_set = { STATIC_PROPSETID_VIDCAP_VIDEOPROCAMP };

static const KSPROPERTY_ITEM test_properties[] = {
	{ .PropertyId = TEST_STATS, .GetPropertyHandler = (PVOID)get_stats, .MinProperty = sizeof(KSPROPERTY),
	  .MinData = sizeof(struct test_stats) },
	{ .PropertyId = TEST_MODE, .GetPropertyHandler = (PVOID)get_mode, .MinProperty = sizeof(KSPROPERTY),
	  .MinData = sizeof(LONG), .SetPropertyHandler = (PVOID)set_mode },
	{ .PropertyId = TEST_SELFTEST, .GetPropertyHandler = (PVOID)get_selftest, .MinProperty = sizeof(KSPROPERTY),
	  .MinData = sizeof(struct test_result) },
};
static const KSPROPERTY_SET test_property_sets[] = {
	{ &test_set, SIZEOF(test_properties), test_properties, 0, NULL },
	{ &amp_set, SIZEOF(amp_properties), amp_properties, 0, NULL },
};
static const KSMETHOD_ITEM test_methods[] = {
	{ .MethodId = TEST_ADD, .MethodHandler = (PVOID)add_numbers, .MinMethod = sizeof(KSMETHOD) + 2 * sizeof(LONG),
	  .MinData = sizeof(LONG), .Flags = KSMETHOD_TYPE_WRITE },
};
static const KSMETHOD_SET test_method_sets[] = {
	{ &test_set, SIZEOF(test_methods), test_methods, 0, NULL },
};
static const KSAUTOMATION_TABLE test_table = {
	SIZEOF(test_property_sets), sizeof(KSPROPERTY_ITEM), test_property_sets,
	SIZEOF(test_method_sets), sizeof(KSMETHOD_ITEM), test_method_sets,
	0, sizeof(KSEVENT_ITEM), NULL,
};

static const KSPROPERTY_ITEM node_properties[] = {
	{ .PropertyId = TEST_NODE, .GetPropertyHandler = (PVOID)get_node_value, .MinProperty = sizeof(KSP_NODE),
	  .MinData = sizeof(LONG), .SetPropertyHandler = (PVOID)set_node_value },
};
static const KSPROPERTY_SET node_property_sets[] = {
	{ &test_set, SIZEOF(node_properties), node_properties, 0, NULL },
};
static const KSAUTOMATION_TABLE node_table = {
	SIZEOF(node_property_sets), sizeof(KSPROPERTY_ITEM), node_property_sets,
	0, sizeof(KSMETHOD_ITEM), NULL, 0, sizeof(KSEVENT_ITEM), NULL,
};
static const KSNODE_DESCRIPTOR camera_nodes[] = {
	{ .AutomationTable = &node_table, .Type = &node_type },
};

static const KSEVENT_ITEM camera_events[] = {
	{ .EventId = TEST_STOPPED, .DataInput = sizeof(KSEVENTDATA) },
};
static const KSEVENT_SET camera_event_sets[] = {
	{ &test_set, SIZEOF(camera_events), camera_events },
};
static const KSAUTOMATION_TABLE camera_table = {
	0, sizeof(KSPROPERTY_ITEM), NULL, 0, sizeof(KSMETHOD_ITEM), NULL,
	SIZEOF(camera_event_sets), sizeof(KSEVENT_ITEM), camera_event_sets,
};

static const KSPIN_DISPATCH camera_dispatch = {
	.Create = (PVOID)camera_create, .Close = (PVOID)camera_close, .Process = (PVOID)camera_process, .SetDataFormat = (PVOID)camera_set_format,
	.SetDeviceState = (PVOID)camera_set_state,
};

static DECLARE_SIMPLE_FRAMING_EX(camera_framing, STATIC_KSMEMORY_TYPE_KERNEL_NONPAGED,
				 KSALLOCATOR_REQUIREMENTF_SYSTEM_MEMORY | KSALLOCATOR_REQUIREMENTF_PREFERENCES_ONLY,
				 3, 0, 1024, MAX_WIDTH * MAX_HEIGHT * 3);

static const GUID camera_pin_category = { STATIC_PINNAME_VIDEO_CAPTURE };
static const KSPIN_DESCRIPTOR_EX camera_pins[] = {
	{
		&camera_dispatch, &camera_table,
		{ .DataRangesCount = SIZEOF(camera_ranges), .DataRanges = camera_ranges, .DataFlow = KSPIN_DATAFLOW_OUT,
		  .Communication = KSPIN_COMMUNICATION_BOTH, .Category = &camera_pin_category, .Name = &camera_pin_category },
		KSPIN_FLAG_PROCESS_IN_RUN_STATE_ONLY | KSPIN_FLAG_INITIATE_PROCESSING_ON_EVERY_ARRIVAL |
		KSPIN_FLAG_IMPLEMENT_CLOCK,
		1, 1, &camera_framing, (PVOID)camera_intersect,
	},
};
static const GUID camera_categories[] = {
	{ STATIC_KSCATEGORY_VIDEO }, { STATIC_KSCATEGORY_CAPTURE },
	{ 0xe5323777, 0xf976, 0x4f5b, { 0x9b, 0x55, 0xb9, 0x46, 0x99, 0xc4, 0x6e, 0x44 } },
};
static const KSCOMPONENTID camera_component = {
	{ COMPONENT }, { COMPONENT }, { COMPONENT }, { COMPONENT }, 3, 4
};
static const KSFILTER_DISPATCH camera_filter_dispatch = { .Create = (PVOID)filter_create, .Close = (PVOID)filter_close };
static const GUID camera_name = { STATIC_KSCATEGORY_VIDEO };
static const KSFILTER_DESCRIPTOR camera_filter = {
	&camera_filter_dispatch, &test_table, KSFILTER_DESCRIPTOR_VERSION, 0, &camera_name,
	SIZEOF(camera_pins), sizeof(KSPIN_DESCRIPTOR_EX), camera_pins,
	SIZEOF(camera_categories), camera_categories,
	SIZEOF(camera_nodes), sizeof(KSNODE_DESCRIPTOR), camera_nodes,
	0, NULL, &camera_component,
};

/***********************************************************************
 * the filter that inverts: all of its pins are processed at once
 */

static NTSTATUS NTAPI invert_process(PKSFILTER filter, PKSPROCESSPIN_INDEXENTRY index)
{
	PKSPROCESSPIN in = index[0].Pins[0], out = index[1].Pins[0];
	ULONG i, size = min(in->BytesAvailable, out->BytesAvailable);

	(void)filter;
	for (i = 0; i < size; i++) ((UCHAR *)out->Data)[i] = ~((const UCHAR *)in->Data)[i];
	in->BytesUsed = out->BytesUsed = size;
	if (size == in->BytesAvailable) {
		if (in->Flags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) {
			out->Flags |= KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM;
			out->Terminate = TRUE;
		}
	}
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI invert_pin_create(PKSPIN pin, PIRP irp)
{
	(void)pin; (void)irp;
	InterlockedIncrement(&stats.pins);
	return STATUS_SUCCESS;
}

static const KSDATARANGE bytes_range = {
	{ sizeof(KSDATARANGE), 0, 0, 0, { STATIC_KSDATAFORMAT_TYPE_STREAM }, { BYTES_TYPE }, { STATIC_KSDATAFORMAT_SPECIFIER_NONE } }
};
static const PKSDATARANGE invert_ranges[] = { (PKSDATARANGE)&bytes_range };
static const KSPIN_DISPATCH invert_dispatch = { .Create = (PVOID)invert_pin_create, .Close = (PVOID)camera_close };
static const KSPIN_DESCRIPTOR_EX invert_pins[] = {
	{
		&invert_dispatch, NULL,
		{ .DataRangesCount = 1, .DataRanges = invert_ranges, .DataFlow = KSPIN_DATAFLOW_IN,
		  .Communication = KSPIN_COMMUNICATION_SINK },
		KSPIN_FLAG_GENERATE_EOS_EVENTS, 1, 1, NULL, NULL,
	}, {
		&invert_dispatch, NULL,
		{ .DataRangesCount = 1, .DataRanges = invert_ranges, .DataFlow = KSPIN_DATAFLOW_OUT,
		  .Communication = KSPIN_COMMUNICATION_SINK },
		0, 1, 1, NULL, NULL,
	},
};
static const GUID invert_categories[] = { { INVERT_CATEGORY } };
static const KSFILTER_DISPATCH invert_filter_dispatch = {
	.Create = (PVOID)filter_create, .Close = (PVOID)filter_close, .Process = (PVOID)invert_process
};
static const KSFILTER_DESCRIPTOR invert_filter = {
	&invert_filter_dispatch, &test_table, KSFILTER_DESCRIPTOR_VERSION, 0, &invert_category,
	SIZEOF(invert_pins), sizeof(KSPIN_DESCRIPTOR_EX), invert_pins,
	SIZEOF(invert_categories), invert_categories,
	0, sizeof(KSNODE_DESCRIPTOR), NULL, 0, NULL, NULL,
};

/***********************************************************************
 * what programs don't see
 */

static struct test_result result;
static LONG freed;

static void check(int ok, const char *what, int line)
{
	char *p;
	int i;

	result.checks++;
	if (ok) return;
	if (result.failures++) return;
	for (p = result.failure, i = 1000; i; i /= 10) *p++ = '0' + line / i % 10;
	*p++ = ' ';
	while (*what && p < result.failure + sizeof(result.failure) - 1) *p++ = *what++;
	*p = 0;
}
#define CHECK(cond)	check(!!(cond), #cond, __LINE__)

static void NTAPI free_item(PVOID item)
{
	freed++;
	ExFreePoolWithTag(item, TAG);
}

static void test_bags(PKSFILTER filter)
{
	PKSDEVICE device = KsFilterGetDevice(filter);
	KSOBJECT_BAG a, b;
	static const ULONG constant[2] = { 11, 22 };
	const ULONG *value = constant;
	PVOID item;

	CHECK(device && device->Started && device->Context == &stats);
	freed = 0;
	CHECK(KsAllocateObjectBag(device, &a) == STATUS_SUCCESS);
	CHECK(KsAllocateObjectBag(device, &b) == STATUS_SUCCESS);
	item = ExAllocatePoolWithTag(PagedPool, 16, TAG);
	CHECK(KsAddItemToObjectBag(a, item, (PVOID)free_item) == STATUS_SUCCESS);
	CHECK(KsCopyObjectBagItems(b, a) == STATUS_SUCCESS);
	/* it goes when the last bag doesn't have it any more */
	CHECK(KsRemoveItemFromObjectBag(a, item, TRUE) == 2);
	CHECK(freed == 0);
	CHECK(KsRemoveItemFromObjectBag(a, item, TRUE) == 0);
	CHECK(freed == 0);
	KsFreeObjectBag(a);
	CHECK(freed == 0);
	KsFreeObjectBag(b);
	CHECK(freed == 1);

	CHECK(_KsEdit(filter->Bag, (PVOID *)&value, sizeof(constant), sizeof(constant), TAG) == STATUS_SUCCESS);
	CHECK(value != constant && value[0] == 11 && value[1] == 22);
	item = (PVOID)value;
	CHECK(_KsEdit(filter->Bag, (PVOID *)&value, sizeof(constant), sizeof(constant), TAG) == STATUS_SUCCESS);
	CHECK(value == item);
	CHECK(_KsEdit(filter->Bag, (PVOID *)&value, 2 * sizeof(constant), sizeof(constant), TAG) == STATUS_SUCCESS);
	CHECK(value[0] == 11 && value[1] == 22 && value[2] == 0 && value[3] == 0);
	KsDiscard(filter, (PVOID)value);
}

static void test_objects(PKSFILTER filter, PIRP irp)
{
	PKSFILTERFACTORY factory = KsFilterGetParentFilterFactory(filter);
	PKSDEVICE device = KsGetDevice(filter);
	PUNICODE_STRING link;
	int count = 0;
	PKSFILTERFACTORY next;

	CHECK(KsGetObjectTypeFromIrp(irp) == KsObjectTypeFilter);
	CHECK(KsGetFilterFromIrp(irp) == filter);
	CHECK(KsGetObjectFromFileObject(IoGetCurrentIrpStackLocation(irp)->FileObject) == filter);
	CHECK(KsGetParent(filter) == factory);
	CHECK(KsGetParent(factory) == device);
	CHECK(KsFilterFactoryGetParentDevice(factory) == device);
	CHECK(KsGetDeviceForDeviceObject(device->FunctionalDeviceObject) == device);
	for (next = KsDeviceGetFirstChildFilterFactory(device); next; next = KsFilterFactoryGetNextSiblingFilterFactory(next))
		count++;
	CHECK(count == 2);
	CHECK(factory->FilterDescriptor == filter->Descriptor);
	CHECK((link = KsFilterFactoryGetSymbolicLink(factory)) && link->Length > 8);
}

static void test_gates(void)
{
	KSGATE and_gate, or_gate;

	KsGateInitializeAnd(&and_gate, NULL);
	KsGateInitializeOr(&or_gate, &and_gate);
	CHECK(KsGateGetStateUnsafe(&and_gate) == FALSE);
	KsGateTurnInputOn(&or_gate);
	CHECK(KsGateGetStateUnsafe(&and_gate));
	CHECK(KsGateCaptureThreshold(&and_gate));
	CHECK(!KsGateCaptureThreshold(&and_gate));
	KsGateTurnInputOn(&and_gate);
	KsGateTurnInputOff(&or_gate);
	CHECK(!KsGateGetStateUnsafe(&and_gate));
}

static void test_clock(void)
{
	LARGE_INTEGER delay;
	PKSDEFAULTCLOCK clock;
	LONGLONG time;

	CHECK(KsAllocateDefaultClock(&clock) == STATUS_SUCCESS);
	CHECK(KsGetDefaultClockState(clock) == KSSTATE_STOP);
	CHECK(KsGetDefaultClockTime(clock) == 0);
	KsSetDefaultClockTime(clock, 1000);
	delay.QuadPart = -200000;
	KeDelayExecutionThread(KernelMode, FALSE, &delay);
	CHECK(KsGetDefaultClockTime(clock) == 1000);
	KsSetDefaultClockState(clock, KSSTATE_RUN);
	KeDelayExecutionThread(KernelMode, FALSE, &delay);
	time = KsGetDefaultClockTime(clock);
	CHECK(time >= 1000 + 150000);
	KsSetDefaultClockState(clock, KSSTATE_PAUSE);
	time = KsGetDefaultClockTime(clock);
	KeDelayExecutionThread(KernelMode, FALSE, &delay);
	CHECK(KsGetDefaultClockTime(clock) == time);
	KsFreeDefaultClock(clock);
}

/* a filter that changes its descriptor */
static void test_descriptors(PKSFILTER filter)
{
	ULONG id = 0, pins = filter->Descriptor->PinDescriptorsCount, nodes = filter->Descriptor->NodeDescriptorsCount;
	KSTOPOLOGY_CONNECTION connection = { KSFILTER_NODE, 0, 0, 0 };

	CHECK(KsFilterCreatePinFactory(filter, &invert_pins[1], &id) == STATUS_SUCCESS && id == pins);
	CHECK(KsFilterCreateNode(filter, &camera_nodes[0], &id) == STATUS_SUCCESS && id == nodes);
	CHECK(KsFilterAddTopologyConnections(filter, 1, &connection) == STATUS_SUCCESS);
	CHECK(filter->Descriptor->PinDescriptorsCount == pins + 1 && filter->Descriptor->NodeDescriptorsCount == nodes + 1 &&
	      filter->Descriptor->ConnectionsCount == 1);
	CHECK(filter->Descriptor != KsFilterGetParentFilterFactory(filter)->FilterDescriptor);
}

static NTSTATUS NTAPI get_selftest(PIRP irp, PKSIDENTIFIER request, PVOID data)
{
	PKSFILTER filter = KsGetFilterFromIrp(irp);

	(void)request;
	RtlZeroMemory(&result, sizeof(result));
	test_objects(filter, irp);
	test_bags(filter);
	test_gates();
	test_clock();
	test_descriptors(filter);
	*(struct test_result *)data = result;
	irp->IoStatus.Information = sizeof(result);
	return STATUS_SUCCESS;
}

/***********************************************************************
 * the device
 */

static NTSTATUS NTAPI device_add(PKSDEVICE device)
{
	device->Context = &stats;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI device_start(PKSDEVICE device, PIRP irp, PCM_RESOURCE_LIST translated, PCM_RESOURCE_LIST raw)
{
	(void)irp; (void)translated; (void)raw;
	return device->Context == &stats && !device->Started ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

static void NTAPI device_removed(PKSDEVICE device, PIRP irp)
{
	(void)device; (void)irp;
	stats.removed++;
}

static const KSDEVICE_DISPATCH device_dispatch = {
	.Add = (PVOID)device_add, .Start = (PVOID)device_start, .SurpriseRemoval = (PVOID)device_removed,
};
static const KSFILTER_DESCRIPTOR *const filters[] = { &camera_filter, &invert_filter };
static const KSDEVICE_DESCRIPTOR device_descriptor = {
	&device_dispatch, SIZEOF(filters), filters, KSDEVICE_DESCRIPTOR_VERSION
};

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
	return KsInitializeDriver(driver, path, &device_descriptor);
}
