// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A filter driver of keyboards and mice, for inputfilter.c: what remappers of
 * keys, programs for macros and drivers against cheats do.  It gets between
 * the port and the class driver when it is in the UpperFilters of the class,
 * and replaces the service callback there.  It can also attach to a class
 * device, where key loggers see what Windows reads.
 */
#define __USE_MINGW_ANSI_STDIO 0
#include <ntifs.h>
#include <ntddkbd.h>
#include <ntddmou.h>
#include <kbdmou.h>
#include <stdio.h>
#include <stdarg.h>
#include "testinput.h"

#define QUEUE_SIZE 32

union packet {
	KEYBOARD_INPUT_DATA key;
	MOUSE_INPUT_DATA mouse;
};

struct filter {
	DEVICE_OBJECT *lower;
	BOOLEAN control, above, mouse;
	CONNECT_DATA upper;
	KDPC dpc;
	KSPIN_LOCK lock;
	union packet queue[QUEUE_SIZE];
	ULONG queued, sent;
};

typedef VOID (NTAPI *service_callback)(DEVICE_OBJECT *device, void *start, void *end, ULONG *consumed);

NTSYSAPI NTSTATUS NTAPI ObReferenceObjectByName(PUNICODE_STRING, ULONG, PACCESS_STATE, ACCESS_MASK, POBJECT_TYPE,
						KPROCESSOR_MODE, PVOID, PVOID *);
extern __declspec(dllimport) POBJECT_TYPE *IoDriverObjectType;

static DRIVER_OBJECT *driver_object;
static DEVICE_OBJECT *control_device, *above_device, *detached_device;
static LONG filter_count;
static struct filter *keyboard, *mouse;
static struct input_modes modes;
static struct input_state state;
static KSPIN_LOCK lock;
static UNICODE_STRING device_name = RTL_CONSTANT_STRING(L"\\Device\\LswInput");
static UNICODE_STRING link_name = RTL_CONSTANT_STRING(L"\\DosDevices\\LswInput");
static char *report;
static ULONG report_size, report_pos;

#define CHECK(cond, ...) do { \
	if (!(cond)) \
		fail(#cond, __VA_ARGS__); \
} while (0)

static void fail(const char *cond, const char *format, ...)
{
	va_list args;
	int len;

	if (report_pos + 200 > report_size)
		return;
	report_pos += sprintf(report + report_pos, "testinput.sys: %.80s: ", cond);
	va_start(args, format);
	len = vsprintf(report + report_pos, format, args);
	va_end(args);
	report_pos += len;
	report[report_pos++] = '\n';
	report[report_pos] = 0;
}

static NTSTATUS complete(IRP *irp, NTSTATUS status, ULONG_PTR information)
{
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = information;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static void send_up(struct filter *f, void *start, void *end)
{
	ULONG consumed = 0;

	((service_callback)f->upper.ClassService)(f->upper.ClassDeviceObject, start, end, &consumed);
}

/* the class drivers get what is in here from a DPC */
static void queue_packet(struct filter *f, const void *packet, ULONG size)
{
	KIRQL irql;

	KeAcquireSpinLock(&f->lock, &irql);
	RtlCopyMemory(&f->queue[f->queued++ % QUEUE_SIZE], packet, size);
	KeReleaseSpinLock(&f->lock, irql);
	KeInsertQueueDpc(&f->dpc, NULL, NULL);
}

static VOID NTAPI send_later(KDPC *dpc, PVOID context, PVOID arg1, PVOID arg2)
{
	struct filter *f = context;
	union packet packet;
	KIRQL irql;

	for (;;) {
		KeAcquireSpinLock(&f->lock, &irql);
		if (f->sent == f->queued)
			break;
		packet = f->queue[f->sent++ % QUEUE_SIZE];
		KeReleaseSpinLock(&f->lock, irql);
		if (f->mouse)
			send_up(f, &packet.mouse, &packet.mouse + 1);
		else
			send_up(f, &packet.key, &packet.key + 1);
	}
	KeReleaseSpinLock(&f->lock, irql);
}

static VOID NTAPI keyboard_service(DEVICE_OBJECT *device, KEYBOARD_INPUT_DATA *start, KEYBOARD_INPUT_DATA *end,
				   ULONG *consumed)
{
	struct filter *f = device->DeviceExtension;
	KEYBOARD_INPUT_DATA *packet, keys[2];

	if (KeGetCurrentIrql() != DISPATCH_LEVEL)
		InterlockedIncrement((LONG *)&state.bad_irql);
	for (packet = start; packet < end; packet++) {
		state.keys[state.key_count++ % INPUT_LOG] = *packet;
		if (modes.keyboard == MODE_CHANGE && packet->MakeCode == 0x1e)
			packet->MakeCode = 0x30;
	}
	*consumed += end - start;
	switch (modes.keyboard) {
	case MODE_SWALLOW:
		return;
	case MODE_LATER:
		for (packet = start; packet < end; packet++)
			queue_packet(f, packet, sizeof(*packet));
		return;
	case MODE_DOUBLE:
		keys[0] = keys[1] = *start;
		keys[1].MakeCode = 0x2e;
		send_up(f, keys, keys + 2);
		return;
	}
	send_up(f, start, end);
}

static VOID NTAPI mouse_service(DEVICE_OBJECT *device, MOUSE_INPUT_DATA *start, MOUSE_INPUT_DATA *end, ULONG *consumed)
{
	struct filter *f = device->DeviceExtension;
	MOUSE_INPUT_DATA *packet, motion = { 0 };

	if (KeGetCurrentIrql() != DISPATCH_LEVEL)
		InterlockedIncrement((LONG *)&state.bad_irql);
	for (packet = start; packet < end; packet++) {
		state.motion[state.mouse_count++ % INPUT_LOG] = *packet;
		if (modes.mouse == MODE_CHANGE) {
			USHORT buttons = packet->ButtonFlags;

			packet->LastX = -packet->LastX;
			packet->LastY = -packet->LastY;
			packet->ButtonFlags = (buttons & ~15) | (buttons & 3) << 2 | (buttons & 12) >> 2;
		}
	}
	*consumed += end - start;
	switch (modes.mouse) {
	case MODE_SWALLOW:
		return;
	case MODE_LATER:
		for (packet = start; packet < end; packet++)
			queue_packet(f, packet, sizeof(*packet));
		return;
	case MODE_DOUBLE:
		send_up(f, start, end);
		if (!start->LastX && !start->LastY)
			return;
		motion.LastX = motion.LastY = 1;
		send_up(f, &motion, &motion + 1);
		return;
	}
	send_up(f, start, end);
}

/* the read has been completed below, look at what Windows gets */
static NTSTATUS NTAPI read_done(DEVICE_OBJECT *device, IRP *irp, PVOID context)
{
	KEYBOARD_INPUT_DATA *keys = irp->AssociatedIrp.SystemBuffer;
	ULONG i;

	if (NT_SUCCESS(irp->IoStatus.Status)) {
		for (i = 0; i < irp->IoStatus.Information / sizeof(*keys); i++) {
			state.above[state.above_count++ % INPUT_LOG] = keys[i];
			if (modes.above == MODE_CHANGE && keys[i].MakeCode == 0x1e)
				keys[i].MakeCode = 0x20;
		}
	}
	if (irp->PendingReturned)
		IoMarkIrpPending(irp);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI read(DEVICE_OBJECT *device, IRP *irp)
{
	struct filter *f = device->DeviceExtension;

	if (f->control)
		return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
	IoCopyCurrentIrpStackLocationToNext(irp);
	if (f->above)
		IoSetCompletionRoutine(irp, read_done, NULL, TRUE, TRUE, TRUE);
	return IoCallDriver(f->lower, irp);
}

static NTSTATUS NTAPI pass_down(DEVICE_OBJECT *device, IRP *irp)
{
	struct filter *f = device->DeviceExtension;

	if (f->control)
		return complete(irp, STATUS_SUCCESS, 0);
	IoSkipCurrentIrpStackLocation(irp);
	return IoCallDriver(f->lower, irp);
}

static NTSTATUS NTAPI internal_control(DEVICE_OBJECT *device, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	struct filter *f = device->DeviceExtension;
	ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
	CONNECT_DATA *connect;

	if (f->control)
		return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
	if (code == IOCTL_INTERNAL_KEYBOARD_CONNECT || code == IOCTL_INTERNAL_MOUSE_CONNECT) {
		if (f->upper.ClassService)
			return complete(irp, STATUS_SHARING_VIOLATION, 0);
		if (stack->Parameters.DeviceIoControl.InputBufferLength < sizeof(*connect))
			return complete(irp, STATUS_INVALID_PARAMETER, 0);
		connect = stack->Parameters.DeviceIoControl.Type3InputBuffer;
		f->upper = *connect;
		f->mouse = code == IOCTL_INTERNAL_MOUSE_CONNECT;
		connect->ClassDeviceObject = device;
		connect->ClassService = f->mouse ? (PVOID)mouse_service : (PVOID)keyboard_service;
		if (f->mouse) {
			mouse = f;
			state.mice++;
		} else {
			keyboard = f;
			state.keyboards++;
		}
		state.connections++;
	}
	IoSkipCurrentIrpStackLocation(irp);
	return IoCallDriver(f->lower, irp);
}

static NTSTATUS call_lower(DEVICE_OBJECT *device, ULONG code, void *buffer, ULONG in_size, ULONG out_size, ULONG_PTR *info)
{
	IO_STATUS_BLOCK io = { 0 };
	NTSTATUS status;
	KEVENT event;
	IRP *irp;

	KeInitializeEvent(&event, NotificationEvent, FALSE);
	irp = IoBuildDeviceIoControlRequest(code, device, buffer, in_size, buffer, out_size, FALSE, &event, &io);
	if (!irp)
		return STATUS_INSUFFICIENT_RESOURCES;
	status = IoCallDriver(device, irp);
	if (status == STATUS_PENDING) {
		KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
		status = io.Status;
	}
	*info = io.Information;
	return status;
}

static void check_keyboard(void)
{
	union {
		KEYBOARD_ATTRIBUTES attributes;
		KEYBOARD_TYPEMATIC_PARAMETERS typematic;
		KEYBOARD_INDICATOR_PARAMETERS indicators;
		KEYBOARD_INDICATOR_TRANSLATION translation;
		UCHAR space[64];
	} data;
	UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\KeyboardClass0");
	DEVICE_OBJECT *device;
	FILE_OBJECT *file;
	ULONG_PTR info;
	NTSTATUS status;

	CHECK(keyboard, "no keyboard");
	if (!keyboard)
		return;
	CHECK(keyboard->lower->DeviceType == FILE_DEVICE_KEYBOARD, "type %#lx", keyboard->lower->DeviceType);
	CHECK(keyboard->upper.ClassDeviceObject->DeviceType == FILE_DEVICE_KEYBOARD, "type %#lx",
	      keyboard->upper.ClassDeviceObject->DeviceType);
	CHECK(keyboard->upper.ClassDeviceObject->Flags & DO_BUFFERED_IO, "flags %#lx",
	      keyboard->upper.ClassDeviceObject->Flags);

	status = call_lower(keyboard->lower, IOCTL_KEYBOARD_QUERY_ATTRIBUTES, &data, 0, sizeof(data), &info);
	CHECK(!status && info == sizeof(data.attributes), "status %#lx, %lu bytes", status, (ULONG)info);
	CHECK(data.attributes.KeyboardIdentifier.Type, "type %u", data.attributes.KeyboardIdentifier.Type);
	CHECK(data.attributes.NumberOfFunctionKeys == 12, "%u keys", data.attributes.NumberOfFunctionKeys);
	CHECK(data.attributes.NumberOfIndicators == 3, "%u indicators", data.attributes.NumberOfIndicators);
	status = call_lower(keyboard->lower, IOCTL_KEYBOARD_QUERY_ATTRIBUTES, &data, 0, 4, &info);
	CHECK(status == STATUS_BUFFER_TOO_SMALL, "status %#lx", status);

	RtlZeroMemory(&data, sizeof(data));
	data.indicators.LedFlags = KEYBOARD_CAPS_LOCK_ON;
	status = call_lower(keyboard->lower, IOCTL_KEYBOARD_SET_INDICATORS, &data, sizeof(data.indicators), 0, &info);
	CHECK(!status, "status %#lx", status);
	RtlZeroMemory(&data, sizeof(data));
	status = call_lower(keyboard->lower, IOCTL_KEYBOARD_QUERY_INDICATORS, &data, sizeof(data.indicators),
			    sizeof(data.indicators), &info);
	CHECK(!status && info == sizeof(data.indicators) && data.indicators.LedFlags == KEYBOARD_CAPS_LOCK_ON,
	      "status %#lx, flags %#x", status, data.indicators.LedFlags);
	data.indicators.LedFlags = 0;
	call_lower(keyboard->lower, IOCTL_KEYBOARD_SET_INDICATORS, &data, sizeof(data.indicators), 0, &info);
	status = call_lower(keyboard->lower, IOCTL_KEYBOARD_QUERY_TYPEMATIC, &data, 0, sizeof(data), &info);
	CHECK(!status && data.typematic.Rate && data.typematic.Delay, "status %#lx", status);
	status = call_lower(keyboard->lower, IOCTL_KEYBOARD_QUERY_INDICATOR_TRANSLATION, &data, 0, sizeof(data), &info);
	CHECK(!status && data.translation.NumberOfIndicatorKeys == 3, "status %#lx, %u keys", status,
	      data.translation.NumberOfIndicatorKeys);

	/* Windows has it open already, but drivers can, too */
	status = IoGetDeviceObjectPointer(&name, FILE_READ_ATTRIBUTES, &file, &device);
	CHECK(!status, "status %#lx", status);
	if (!status) {
		CHECK(file->DeviceObject == keyboard->upper.ClassDeviceObject, "%p, %p", file->DeviceObject,
		      keyboard->upper.ClassDeviceObject);
		ObDereferenceObject(file);
	}
}

static void check_mouse(void)
{
	MOUSE_ATTRIBUTES attributes = { 0 };
	ULONG_PTR info;
	NTSTATUS status;

	CHECK(mouse, "no mouse");
	if (!mouse)
		return;
	CHECK(mouse->lower->DeviceType == FILE_DEVICE_MOUSE, "type %#lx", mouse->lower->DeviceType);
	CHECK(mouse->upper.ClassDeviceObject->DeviceType == FILE_DEVICE_MOUSE, "type %#lx",
	      mouse->upper.ClassDeviceObject->DeviceType);
	status = call_lower(mouse->lower, IOCTL_MOUSE_QUERY_ATTRIBUTES, &attributes, 0, sizeof(attributes), &info);
	CHECK(!status && info == sizeof(attributes), "status %#lx, %lu bytes", status, (ULONG)info);
	CHECK(attributes.NumberOfButtons >= 3 && (attributes.MouseIdentifier & WHEELMOUSE_HID_HARDWARE), "%u buttons, %#x",
	      attributes.NumberOfButtons, attributes.MouseIdentifier);
}

/* the way to all devices of a class: the ones of its driver */
static void find_driver(const WCHAR *path, DEVICE_OBJECT *expected)
{
	DRIVER_OBJECT *object;
	DEVICE_OBJECT *device;
	UNICODE_STRING name;
	NTSTATUS status;

	RtlInitUnicodeString(&name, path);
	status = ObReferenceObjectByName(&name, OBJ_CASE_INSENSITIVE, NULL, 0, *IoDriverObjectType, KernelMode, NULL,
					 (PVOID *)&object);
	CHECK(!status, "%ls: status %#lx", path, status);
	if (status)
		return;
	for (device = object->DeviceObject; device && device != expected; device = device->NextDevice)
		;
	CHECK(device, "%ls doesn't have the device", path);
	CHECK(object->MajorFunction[IRP_MJ_READ], "%ls can't read", path);
	ObDereferenceObject(object);
}

static NTSTATUS create_filter(DEVICE_OBJECT **ret)
{
	NTSTATUS status = IoCreateDevice(driver_object, sizeof(struct filter), NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, ret);

	if (NT_SUCCESS(status)) {
		struct filter *f = (*ret)->DeviceExtension;

		RtlZeroMemory(f, sizeof(*f));
		KeInitializeSpinLock(&f->lock);
		KeInitializeDpc(&f->dpc, send_later, f);
	}
	return status;
}

static NTSTATUS attach_above(ULONG attach)
{
	UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\KeyboardClass0");
	struct filter *f;
	NTSTATUS status;

	if (!attach) {
		if (!above_device)
			return STATUS_SUCCESS;
		f = above_device->DeviceExtension;
		IoDetachDevice(f->lower);
		/* a read may still be on its way, the device stays until the keyboard goes */
		detached_device = above_device;
		above_device = NULL;
		return STATUS_SUCCESS;
	}
	if (above_device || detached_device)
		return STATUS_DEVICE_BUSY;
	status = create_filter(&above_device);
	if (!NT_SUCCESS(status))
		return status;
	f = above_device->DeviceExtension;
	f->above = TRUE;
	above_device->Flags |= DO_BUFFERED_IO;
	above_device->Flags &= ~DO_DEVICE_INITIALIZING;
	status = IoAttachDevice(above_device, &name, &f->lower);
	if (!NT_SUCCESS(status)) {
		IoDeleteDevice(above_device);
		above_device = NULL;
	}
	return status;
}

static NTSTATUS NTAPI control(DEVICE_OBJECT *device, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG in_size = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out_size = stack->Parameters.DeviceIoControl.OutputBufferLength;
	struct filter *f = device->DeviceExtension;
	void *buffer = irp->AssociatedIrp.SystemBuffer;
	KIRQL irql;

	if (!f->control)
		return pass_down(device, irp);

	switch (stack->Parameters.DeviceIoControl.IoControlCode) {
	case IOCTL_INPUT_GET_STATE:
		if (out_size < sizeof(state))
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		RtlCopyMemory(buffer, &state, sizeof(state));
		return complete(irp, STATUS_SUCCESS, sizeof(state));
	case IOCTL_INPUT_SET_MODE:
		if (in_size < sizeof(modes))
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		KeAcquireSpinLock(&lock, &irql);
		modes = *(struct input_modes *)buffer;
		state.key_count = state.mouse_count = state.above_count = 0;
		KeReleaseSpinLock(&lock, irql);
		return complete(irp, STATUS_SUCCESS, 0);
	case IOCTL_INPUT_ADD_KEYS:
	case IOCTL_INPUT_ADD_MOUSE:
		f = stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_INPUT_ADD_KEYS ? keyboard : mouse;
		if (!f)
			return complete(irp, STATUS_NO_SUCH_DEVICE, 0);
		KeRaiseIrql(DISPATCH_LEVEL, &irql);
		send_up(f, buffer, (char *)buffer + in_size);
		KeLowerIrql(irql);
		return complete(irp, STATUS_SUCCESS, 0);
	case IOCTL_INPUT_ATTACH:
		if (in_size < sizeof(ULONG))
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		return complete(irp, attach_above(*(ULONG *)buffer), 0);
	case IOCTL_INPUT_CHECK:
	case IOCTL_INPUT_FIND_DRIVERS:
		if (!out_size)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		report = buffer;
		report_size = out_size;
		report_pos = 0;
		report[0] = 0;
		if (stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_INPUT_CHECK) {
			check_keyboard();
			check_mouse();
		} else if (keyboard && mouse) {
			find_driver(L"\\Driver\\kbdclass", keyboard->upper.ClassDeviceObject);
			find_driver(L"\\Driver\\Mouclass", mouse->upper.ClassDeviceObject);
			find_driver(L"\\Driver\\kbdhid", keyboard->lower);
			find_driver(L"\\Driver\\mouhid", mouse->lower);
		}
		return complete(irp, STATUS_SUCCESS, report_pos + 1);
	}
	return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static NTSTATUS NTAPI power(DEVICE_OBJECT *device, IRP *irp)
{
	struct filter *f = device->DeviceExtension;

	PoStartNextPowerIrp(irp);
	if (f->control)
		return complete(irp, STATUS_SUCCESS, 0);
	IoSkipCurrentIrpStackLocation(irp);
	return PoCallDriver(f->lower, irp);
}

/* It's there as long as there are filters: with a device that is left the driver would never be unloaded. */
static NTSTATUS create_control_device(void)
{
	NTSTATUS status;

	if (control_device)
		return STATUS_SUCCESS;
	status = IoCreateDevice(driver_object, sizeof(struct filter), &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE,
				&control_device);
	if (!NT_SUCCESS(status))
		return status;
	RtlZeroMemory(control_device->DeviceExtension, sizeof(struct filter));
	((struct filter *)control_device->DeviceExtension)->control = TRUE;
	control_device->Flags &= ~DO_DEVICE_INITIALIZING;
	return IoCreateSymbolicLink(&link_name, &device_name);
}

static NTSTATUS NTAPI pnp(DEVICE_OBJECT *device, IRP *irp)
{
	struct filter *f = device->DeviceExtension;
	NTSTATUS status;

	if (IoGetCurrentIrpStackLocation(irp)->MinorFunction != IRP_MN_REMOVE_DEVICE)
		return pass_down(device, irp);
	if (f == keyboard)
		keyboard = NULL;
	if (f == mouse)
		mouse = NULL;
	irp->IoStatus.Status = STATUS_SUCCESS;
	status = pass_down(device, irp);
	IoDetachDevice(f->lower);
	IoDeleteDevice(device);
	if (!InterlockedDecrement(&filter_count)) {
		if (detached_device)
			IoDeleteDevice(detached_device);
		detached_device = NULL;
		IoDeleteSymbolicLink(&link_name);
		IoDeleteDevice(control_device);
		control_device = NULL;
	}
	return status;
}

static VOID NTAPI unload(DRIVER_OBJECT *driver)
{
}

static NTSTATUS NTAPI add_device(DRIVER_OBJECT *driver, DEVICE_OBJECT *pdo)
{
	DEVICE_OBJECT *device;
	struct filter *f;
	NTSTATUS status = create_control_device();

	if (NT_SUCCESS(status))
		status = create_filter(&device);
	if (!NT_SUCCESS(status))
		return status;
	InterlockedIncrement(&filter_count);
	f = device->DeviceExtension;
	f->lower = IoAttachDeviceToDeviceStack(device, pdo);
	device->DeviceType = f->lower->DeviceType;
	device->Flags |= f->lower->Flags & (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE);
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	return STATUS_SUCCESS;
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	int i;

	driver_object = driver;
	KeInitializeSpinLock(&lock);
	for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
		driver->MajorFunction[i] = pass_down;
	driver->MajorFunction[IRP_MJ_READ] = read;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = control;
	driver->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = internal_control;
	driver->MajorFunction[IRP_MJ_POWER] = power;
	driver->MajorFunction[IRP_MJ_PNP] = pnp;
	driver->DriverExtension->AddDevice = add_device;
	driver->DriverUnload = unload;
	return STATUS_SUCCESS;
}
