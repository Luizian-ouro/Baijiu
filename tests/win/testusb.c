// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Two drivers for USB devices, for usbdrv.c.  Which one it is depends on the
 * name of the service:
 *
 * "lswusbflt" is a filter for the class USB, as programs that record the
 * traffic have it.  It attaches to root hubs, sees there which devices are
 * plugged in and gets into their stacks before other drivers do.
 *
 * "lswusbdrv" is a function driver without a framework, which hands the pipes
 * of a device to programs.
 */
#define __USE_MINGW_ANSI_STDIO 0
#define INITGUID
#include <ntifs.h>
#include <wdmguid.h>
#include <usb.h>
#include <usbioctl.h>
#include <usbdlib.h>
#include <usbbusif.h>
#include <stdio.h>
#include <stdarg.h>
#include "testusb.h"

DEFINE_GUID(GUID_driver, 0x6b1f7ac5, 0x53a8, 0x4a0f, 0x9d, 0x0e, 0x5c, 0x1e, 0x0a, 0x7d, 0x9f, 0x31);

#define TAG 'bsuL'
#define MAX_CHILDREN 32
#define MAX_PIPES 32
#define MAX_STAGE 0x10000	/* bytes in one transfer */

enum kind { KIND_CONTROL, KIND_HUB, KIND_CHILD, KIND_FUNCTION };

struct pipe {
	USBD_PIPE_HANDLE handle;
	UCHAR endpoint;
	USBD_PIPE_TYPE type;
	USHORT packet_size;
};

/* all device objects begin with this */
struct device {
	enum kind kind;
	DEVICE_OBJECT *self, *pdo, *lower;
	IO_REMOVE_LOCK lock;
	struct pipe pipes[MAX_PIPES];
	ULONG pipe_count;

	/* filters */
	USHORT product;
	DEVICE_OBJECT *hub;			/* physical one of the hub above a child */
	DEVICE_OBJECT *children[MAX_CHILDREN];	/* physical ones that have a filter already */

	/* function driver */
	UNICODE_STRING link;
	USB_DEVICE_DESCRIPTOR desc;
	USB_CONFIGURATION_DESCRIPTOR *config;
	WCHAR serial[32];
	volatile LONG reads;
};

static DRIVER_OBJECT *driver_object;
static BOOLEAN is_filter;
static DEVICE_OBJECT *control_device;
static struct filter_state state;
static struct device *last_hub, *last_child;
static struct urb_record records[MAX_RECORDS];
static ULONG record_count;
static LONG mode;
static KSPIN_LOCK lock;
static UNICODE_STRING device_name = RTL_CONSTANT_STRING(L"\\Device\\LswUsbFilter");
static UNICODE_STRING link_name = RTL_CONSTANT_STRING(L"\\DosDevices\\LswUsbFilter");
static char report[4096];
static ULONG report_pos;

#define CHECK(cond, ...) do { \
	if (!(cond)) \
		fail(__LINE__, #cond, __VA_ARGS__); \
} while (0)

static void fail(int line, const char *cond, const char *format, ...)
{
	va_list args;

	if (report_pos + 300 > sizeof(report))
		return;
	report_pos += sprintf(report + report_pos, "testusb.c:%d: %.100s: ", line, cond);
	va_start(args, format);
	report_pos += vsprintf(report + report_pos, format, args);
	va_end(args);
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

static NTSTATUS NTAPI set_event(DEVICE_OBJECT *device, IRP *irp, void *context)
{
	KeSetEvent(context, IO_NO_INCREMENT, FALSE);
	return STATUS_MORE_PROCESSING_REQUIRED;
}

/* the caller has to complete it */
static NTSTATUS forward_and_wait(struct device *dev, IRP *irp)
{
	KEVENT event;

	KeInitializeEvent(&event, NotificationEvent, FALSE);
	IoCopyCurrentIrpStackLocationToNext(irp);
	IoSetCompletionRoutine(irp, set_event, &event, TRUE, TRUE, TRUE);
	if (IoCallDriver(dev->lower, irp) == STATUS_PENDING)
		KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
	return irp->IoStatus.Status;
}

static NTSTATUS pass(struct device *dev, IRP *irp)
{
	IoSkipCurrentIrpStackLocation(irp);
	return IoCallDriver(dev->lower, irp);
}

/* requests to the bus driver.  With a timeout it's STATUS_TIMEOUT if the request had to be cancelled. */
static NTSTATUS internal_ioctl(DEVICE_OBJECT *target, ULONG code, void *arg1, void *arg2, ULONG timeout)
{
	IO_STATUS_BLOCK iosb = { { STATUS_PENDING } };
	LARGE_INTEGER time;
	NTSTATUS status;
	KEVENT event;
	IRP *irp;

	KeInitializeEvent(&event, NotificationEvent, FALSE);
	irp = IoBuildDeviceIoControlRequest(code, target, NULL, 0, NULL, 0, TRUE, &event, &iosb);
	if (!irp)
		return STATUS_INSUFFICIENT_RESOURCES;
	IoGetNextIrpStackLocation(irp)->Parameters.Others.Argument1 = arg1;
	IoGetNextIrpStackLocation(irp)->Parameters.Others.Argument2 = arg2;
	ObReferenceObject(target);
	status = IoCallDriver(target, irp);
	if (status == STATUS_PENDING) {
		time.QuadPart = timeout * -10000ll;
		status = KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, timeout ? &time : NULL);
		if (status == STATUS_TIMEOUT) {
			IoCancelIrp(irp);
			KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
			if (iosb.Status == STATUS_CANCELLED)
				iosb.Status = STATUS_IO_TIMEOUT;
		}
		status = iosb.Status;
	}
	ObDereferenceObject(target);
	return status;
}

static NTSTATUS submit_urb(struct device *dev, URB *urb, ULONG timeout)
{
	NTSTATUS status = internal_ioctl(dev->lower, IOCTL_INTERNAL_USB_SUBMIT_URB, urb, NULL, timeout);

	if (NT_SUCCESS(status) && !USBD_SUCCESS(urb->UrbHeader.Status))
		return STATUS_UNSUCCESSFUL;
	return status;
}

static NTSTATUS get_descriptor(struct device *dev, UCHAR type, UCHAR index, USHORT language, void *buf, ULONG *size)
{
	NTSTATUS status;
	URB urb;

	RtlZeroMemory(&urb, sizeof(urb));
	UsbBuildGetDescriptorRequest(&urb, sizeof(urb.UrbControlDescriptorRequest), type, index, language, buf, NULL, *size, NULL);
	status = submit_urb(dev, &urb, 5000);
	*size = urb.UrbControlDescriptorRequest.TransferBufferLength;
	return status;
}

static NTSTATUS vendor_request(struct device *dev, const struct usb_control *req, void *buf, MDL *mdl, ULONG *size)
{
	static const USHORT functions[] = { URB_FUNCTION_VENDOR_DEVICE, URB_FUNCTION_VENDOR_INTERFACE,
					    URB_FUNCTION_VENDOR_ENDPOINT, URB_FUNCTION_VENDOR_OTHER };
	NTSTATUS status;
	URB urb;

	RtlZeroMemory(&urb, sizeof(urb));
	UsbBuildVendorRequest(&urb, functions[req->type & 3], sizeof(urb.UrbControlVendorClassRequest),
			      req->type & 0x80 ? USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK : 0,
			      0, req->request, req->value, req->index, buf, mdl, *size, NULL);
	status = submit_urb(dev, &urb, req->timeout);
	*size = urb.UrbControlVendorClassRequest.TransferBufferLength;
	return status;
}

/* the filter */

static BOOLEAN is_root_hub(DEVICE_OBJECT *pdo)
{
	WCHAR ids[512];
	ULONG size;

	RtlZeroMemory(ids, sizeof(ids));
	if (IoGetDeviceProperty(pdo, DevicePropertyHardwareID, sizeof(ids) - 4, ids, &size))
		return FALSE;
	return !_wcsnicmp(ids, L"USB\\ROOT_HUB", 12);
}

static struct device *create_filter(DEVICE_OBJECT *pdo, enum kind kind)
{
	struct device *dev;
	DEVICE_OBJECT *obj;

	if (IoCreateDevice(driver_object, sizeof(*dev), NULL, pdo->DeviceType, 0, FALSE, &obj))
		return NULL;
	dev = obj->DeviceExtension;
	RtlZeroMemory(dev, sizeof(*dev));
	dev->kind = kind;
	dev->self = obj;
	dev->pdo = pdo;
	IoInitializeRemoveLock(&dev->lock, TAG, 0, 0);
	dev->lower = IoAttachDeviceToDeviceStack(obj, pdo);
	if (!dev->lower) {
		IoDeleteDevice(obj);
		return NULL;
	}
	obj->Flags |= dev->lower->Flags & (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE);
	obj->Flags &= ~DO_DEVICE_INITIALIZING;
	return dev;
}

/* It's there as long as there is a hub: with a device that is left the driver would never be unloaded. */
static void create_control_device(void)
{
	if (control_device)
		return;
	if (!IoCreateDevice(driver_object, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &control_device)) {
		IoCreateSymbolicLink(&link_name, &device_name);
		control_device->Flags &= ~DO_DEVICE_INITIALIZING;
	}
}

static void delete_control_device(void)
{
	DEVICE_OBJECT *obj = InterlockedExchangePointer((void **)&control_device, NULL);

	if (!obj)
		return;
	IoDeleteSymbolicLink(&link_name);
	IoDeleteDevice(obj);
}

static NTSTATUS add_filter(DEVICE_OBJECT *pdo)
{
	struct device *dev;

	if (!is_root_hub(pdo))
		return STATUS_SUCCESS;
	dev = create_filter(pdo, KIND_HUB);
	if (!dev)
		return STATUS_UNSUCCESSFUL;
	CHECK(dev->lower == pdo, "the hub has other drivers already");
	create_control_device();
	state.root_hubs++;
	last_hub = dev;
	return STATUS_SUCCESS;
}

static void add_children(struct device *hub, const DEVICE_RELATIONS *relations)
{
	DEVICE_OBJECT *old[MAX_CHILDREN];
	struct device *dev;
	ULONG i, j;

	RtlCopyMemory(old, hub->children, sizeof(old));
	RtlZeroMemory(hub->children, sizeof(hub->children));
	for (i = 0; i < relations->Count && i < MAX_CHILDREN; i++) {
		hub->children[i] = relations->Objects[i];
		for (j = 0; j < MAX_CHILDREN && old[j] != relations->Objects[i]; j++)
			;
		if (j < MAX_CHILDREN)
			continue;
		dev = create_filter(relations->Objects[i], KIND_CHILD);
		if (!dev)
			continue;
		CHECK(dev->lower == dev->pdo, "a new device has drivers already");
		dev->hub = hub->pdo;
		state.children++;
		state.attached++;
	}
}

/* when a device works it can tell who it is */
static void child_started(struct device *dev)
{
	USB_DEVICE_DESCRIPTOR desc;
	ULONG size = sizeof(desc);
	DEVICE_OBJECT *root = NULL;
	NTSTATUS status;

	state.started++;
	status = get_descriptor(dev, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, &desc, &size);
	CHECK(!status && size == sizeof(desc), "status %#lx, size %lu", status, size);
	if (!status)
		dev->product = desc.idProduct;
	last_child = dev;

	status = internal_ioctl(dev->lower, IOCTL_INTERNAL_USB_GET_ROOTHUB_PDO, &root, NULL, 0);
	CHECK(!status && root && root == dev->hub, "status %#lx, root hub %p, %p expected", status, root, dev->hub);
}

static NTSTATUS filter_pnp(struct device *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	NTSTATUS status;

	status = IoAcquireRemoveLock(&dev->lock, irp);
	if (!NT_SUCCESS(status))
		return complete(irp, status, 0);

	switch (stack->MinorFunction) {
	case IRP_MN_START_DEVICE:
		status = forward_and_wait(dev, irp);
		if (NT_SUCCESS(status) && dev->kind == KIND_CHILD)
			child_started(dev);
		IoCompleteRequest(irp, IO_NO_INCREMENT);
		break;

	case IRP_MN_QUERY_DEVICE_RELATIONS:
		if (dev->kind != KIND_HUB || stack->Parameters.QueryDeviceRelations.Type != BusRelations) {
			status = pass(dev, irp);
			break;
		}
		status = forward_and_wait(dev, irp);
		if (NT_SUCCESS(status) && irp->IoStatus.Information)
			add_children(dev, (DEVICE_RELATIONS *)irp->IoStatus.Information);
		IoCompleteRequest(irp, IO_NO_INCREMENT);
		break;

	case IRP_MN_SURPRISE_REMOVAL:
		if (dev->kind == KIND_CHILD)
			state.surprised++;
		status = pass(dev, irp);
		break;

	case IRP_MN_REMOVE_DEVICE:
		status = pass(dev, irp);
		IoReleaseRemoveLockAndWait(&dev->lock, irp);
		if (dev->kind == KIND_CHILD) {
			state.children--;
			state.removed++;
		} else {
			state.root_hubs--;
		}
		if (last_child == dev)
			last_child = NULL;
		if (last_hub == dev)
			last_hub = NULL;
		IoDetachDevice(dev->lower);
		IoDeleteDevice(dev->self);
		if (!state.root_hubs)
			delete_control_device();
		return status;

	default:
		status = pass(dev, irp);
		break;
	}
	IoReleaseRemoveLock(&dev->lock, irp);
	return status;
}

/* the handles of pipes say nothing to others until the configuration is known */
static void store_pipes(struct device *dev, URB *urb)
{
	USBD_INTERFACE_INFORMATION *info = &urb->UrbSelectConfiguration.Interface;
	char *end = (char *)urb + urb->UrbHeader.Length;
	ULONG i, count = 0;

	if (!urb->UrbSelectConfiguration.ConfigurationDescriptor)
		end = NULL;
	while ((char *)info + FIELD_OFFSET(USBD_INTERFACE_INFORMATION, Pipes) <= end && info->Length) {
		for (i = 0; i < info->NumberOfPipes && count < MAX_PIPES; i++, count++) {
			dev->pipes[count].handle = info->Pipes[i].PipeHandle;
			dev->pipes[count].endpoint = info->Pipes[i].EndpointAddress;
			dev->pipes[count].type = info->Pipes[i].PipeType;
			dev->pipes[count].packet_size = info->Pipes[i].MaximumPacketSize;
		}
		info = (USBD_INTERFACE_INFORMATION *)((char *)info + info->Length);
	}
	dev->pipe_count = count;
}

static const struct pipe *find_pipe(struct device *dev, const URB *urb)
{
	USBD_PIPE_HANDLE handle;
	ULONG i;

	switch (urb->UrbHeader.Function) {
	case URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER:
	case URB_FUNCTION_ISOCH_TRANSFER:
		handle = urb->UrbBulkOrInterruptTransfer.PipeHandle;
		break;
	case URB_FUNCTION_ABORT_PIPE:
	case URB_FUNCTION_SYNC_RESET_PIPE:
	case URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL:
	case URB_FUNCTION_SYNC_CLEAR_STALL:
		handle = urb->UrbPipeRequest.PipeHandle;
		break;
	default:
		return NULL;
	}
	for (i = 0; i < dev->pipe_count; i++)
		if (dev->pipes[i].handle == handle)
			return &dev->pipes[i];
	return NULL;
}

static ULONG get_length(const URB *urb)
{
	switch (urb->UrbHeader.Function) {
	case URB_FUNCTION_SELECT_CONFIGURATION:
	case URB_FUNCTION_SELECT_INTERFACE:
	case URB_FUNCTION_ABORT_PIPE:
	case URB_FUNCTION_SYNC_RESET_PIPE:
	case URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL:
	case URB_FUNCTION_SYNC_CLEAR_STALL:
	case URB_FUNCTION_GET_CURRENT_FRAME_NUMBER:
		return 0;
	default:
		return urb->UrbControlTransfer.TransferBufferLength;
	}
}

static void invert(URB *urb)
{
	struct _URB_BULK_OR_INTERRUPT_TRANSFER *transfer = &urb->UrbBulkOrInterruptTransfer;
	UCHAR *data = transfer->TransferBuffer;
	ULONG i;

	if (transfer->TransferBufferMDL)
		data = MmGetSystemAddressForMdlSafe(transfer->TransferBufferMDL, NormalPagePriority);
	for (i = 0; data && i < transfer->TransferBufferLength; i++)
		data[i] ^= 0xff;
}

struct urb_context {
	struct device *dev;
	URB *urb;
	ULONG asked;
	UCHAR endpoint;
	USBD_PIPE_TYPE type;
};

static NTSTATUS NTAPI urb_done(DEVICE_OBJECT *device, IRP *irp, void *ptr)
{
	struct urb_context *context = ptr;
	struct device *dev = context->dev;
	URB *urb = context->urb;
	struct urb_record *record;
	KIRQL irql;

	CHECK(device == dev->self, "%p, not %p", device, dev->self);
	if (irp->PendingReturned)
		IoMarkIrpPending(irp);
	if (urb->UrbHeader.Function == URB_FUNCTION_SELECT_CONFIGURATION && NT_SUCCESS(irp->IoStatus.Status))
		store_pipes(dev, urb);
	if (mode == MODE_CHANGE && context->type == UsbdPipeTypeBulk && (context->endpoint & 0x80) &&
	    urb->UrbHeader.Function == URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER && NT_SUCCESS(irp->IoStatus.Status))
		invert(urb);

	KeAcquireSpinLock(&lock, &irql);
	if (record_count < MAX_RECORDS) {
		record = &records[record_count++];
		record->product = dev->product;
		record->function = urb->UrbHeader.Function;
		record->endpoint = context->endpoint;
		record->asked = context->asked;
		record->done = get_length(urb);
		record->status = irp->IoStatus.Status;
		record->usbd_status = urb->UrbHeader.Status;
	}
	KeReleaseSpinLock(&lock, irql);
	InterlockedDecrement((LONG *)&state.pending);
	ExFreePoolWithTag(context, TAG);
	IoReleaseRemoveLock(&dev->lock, irp);
	return STATUS_SUCCESS;
}

static NTSTATUS filter_internal_ioctl(struct device *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	URB *urb = stack->Parameters.Others.Argument1;
	struct urb_context *context;
	const struct pipe *pipe;
	NTSTATUS status;

	status = IoAcquireRemoveLock(&dev->lock, irp);
	if (!NT_SUCCESS(status))
		return complete(irp, status, 0);
	if (dev->kind != KIND_CHILD || stack->Parameters.DeviceIoControl.IoControlCode != IOCTL_INTERNAL_USB_SUBMIT_URB ||
	    !(context = ExAllocatePoolWithTag(NonPagedPool, sizeof(*context), TAG))) {
		status = pass(dev, irp);
		IoReleaseRemoveLock(&dev->lock, irp);
		return status;
	}

	pipe = find_pipe(dev, urb);
	if (mode == MODE_FAIL && pipe && pipe->type == UsbdPipeTypeBulk &&
	    urb->UrbHeader.Function == URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER) {
		ExFreePoolWithTag(context, TAG);
		urb->UrbHeader.Status = USBD_STATUS_STALL_PID;
		urb->UrbBulkOrInterruptTransfer.TransferBufferLength = 0;
		status = complete(irp, STATUS_UNSUCCESSFUL, 0);
		IoReleaseRemoveLock(&dev->lock, irp);
		return status;
	}
	context->dev = dev;
	context->urb = urb;
	context->asked = get_length(urb);
	context->endpoint = pipe ? pipe->endpoint : 0;
	context->type = pipe ? pipe->type : UsbdPipeTypeControl;
	InterlockedIncrement((LONG *)&state.pending);
	IoCopyCurrentIrpStackLocationToNext(irp);
	IoSetCompletionRoutine(irp, urb_done, context, TRUE, TRUE, TRUE);
	return IoCallDriver(dev->lower, irp);
}

/* what the hub says about itself */
static void ask_hub(struct device *hub)
{
	static union { USB_HUB_NAME name; WCHAR buf[130]; } name;
	USB_NODE_INFORMATION node;
	USB_BUS_NOTIFICATION bus;
	IO_STATUS_BLOCK iosb;
	DEVICE_OBJECT *top;
	NTSTATUS status;
	KEVENT event;
	IRP *irp;

	RtlZeroMemory(&node, sizeof(node));
	top = IoGetAttachedDeviceReference(hub->pdo);
	CHECK(top == hub->self, "%p, not %p", top, hub->self);
	KeInitializeEvent(&event, NotificationEvent, FALSE);
	irp = IoBuildDeviceIoControlRequest(IOCTL_USB_GET_NODE_INFORMATION, top, &node, sizeof(node), &node, sizeof(node),
					    FALSE, &event, &iosb);
	status = IoCallDriver(top, irp);
	if (status == STATUS_PENDING) {
		KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
		status = iosb.Status;
	}
	ObDereferenceObject(top);
	CHECK(!status && node.NodeType == UsbHub, "status %#lx, type %d", status, node.NodeType);
	state.ports = node.u.HubInformation.HubDescriptor.bNumberOfPorts;

	RtlZeroMemory(&bus, sizeof(bus));
	bus.NotificationType = AcquireBusInfo;
	status = internal_ioctl(hub->lower, IOCTL_INTERNAL_USB_GET_BUS_INFO, &bus, NULL, 0);
	CHECK(!status, "status %#lx", status);
	state.bandwidth = bus.TotalBandwidth;

	/* the first time only for the size, which is without the member for it */
	RtlZeroMemory(&name, sizeof(name));
	status = internal_ioctl(hub->lower, IOCTL_INTERNAL_USB_GET_CONTROLLER_NAME, &name.name,
				(void *)(ULONG_PTR)sizeof(name.name), 0);
	CHECK(!status && name.name.ActualLength == bus.ControllerNameLength, "status %#lx, size %lu, not %lu",
	      status, name.name.ActualLength, bus.ControllerNameLength);
	status = internal_ioctl(hub->lower, IOCTL_INTERNAL_USB_GET_CONTROLLER_NAME, &name.name,
				(void *)(ULONG_PTR)sizeof(name), 0);
	CHECK(!status, "status %#lx", status);
	RtlCopyMemory(state.controller_name, name.name.HubName, sizeof(name) - sizeof(ULONG));
	state.controller_name[ARRAYSIZE(state.controller_name) - 1] = 0;

	RtlZeroMemory(&name, sizeof(name));
	KeInitializeEvent(&event, NotificationEvent, FALSE);
	irp = IoBuildDeviceIoControlRequest(IOCTL_INTERNAL_USB_GET_HUB_NAME, hub->lower, &name, sizeof(name), &name,
					    sizeof(name), TRUE, &event, &iosb);
	status = IoCallDriver(hub->lower, irp);
	if (status == STATUS_PENDING) {
		KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
		status = iosb.Status;
	}
	CHECK(!status, "status %#lx", status);
	RtlCopyMemory(state.hub_name, name.name.HubName, sizeof(name) - sizeof(ULONG));
	state.hub_name[ARRAYSIZE(state.hub_name) - 1] = 0;
}

static NTSTATUS filter_ioctl(IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG in_size = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out_size = stack->Parameters.DeviceIoControl.OutputBufferLength;
	struct usb_control echo = { .type = 0xc1, .request = 3, .timeout = 5000 };
	void *buf = irp->AssociatedIrp.SystemBuffer;
	NTSTATUS status;
	KIRQL irql;
	ULONG size;

	switch (stack->Parameters.DeviceIoControl.IoControlCode) {
	case FILTER_GET_STATE:
		if (out_size < sizeof(state))
			break;
		if (last_hub)
			ask_hub(last_hub);
		RtlCopyMemory(buf, &state, sizeof(state));
		return complete(irp, STATUS_SUCCESS, sizeof(state));

	case FILTER_GET_LOG:
		KeAcquireSpinLock(&lock, &irql);
		size = min(out_size / sizeof(records[0]), record_count) * sizeof(records[0]);
		RtlCopyMemory(buf, records, size);
		record_count = 0;
		KeReleaseSpinLock(&lock, irql);
		return complete(irp, STATUS_SUCCESS, size);

	case FILTER_SET_MODE:
		if (in_size < sizeof(ULONG))
			break;
		InterlockedExchange(&mode, *(LONG *)buf);
		return complete(irp, STATUS_SUCCESS, 0);

	case FILTER_GET_REPORT:
		size = min(out_size, report_pos + 1);
		RtlCopyMemory(buf, report, size);
		report_pos = 0;
		report[0] = 0;
		return complete(irp, STATUS_SUCCESS, size);

	case FILTER_ECHO:
		if (!last_child || !out_size)
			break;
		size = out_size;
		echo.value = out_size;
		status = vendor_request(last_child, &echo, buf, NULL, &size);
		return complete(irp, status, size);
	}
	return complete(irp, STATUS_INVALID_PARAMETER, 0);
}

/* the function driver */

static NTSTATUS add_function(DEVICE_OBJECT *pdo)
{
	struct device *dev;
	DEVICE_OBJECT *obj;
	NTSTATUS status;

	status = IoCreateDevice(driver_object, sizeof(*dev), NULL, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &obj);
	if (status)
		return status;
	dev = obj->DeviceExtension;
	RtlZeroMemory(dev, sizeof(*dev));
	dev->kind = KIND_FUNCTION;
	dev->self = obj;
	dev->pdo = pdo;
	IoInitializeRemoveLock(&dev->lock, TAG, 0, 0);
	status = IoRegisterDeviceInterface(pdo, &GUID_driver, NULL, &dev->link);
	if (!status && !(dev->lower = IoAttachDeviceToDeviceStack(obj, pdo)))
		status = STATUS_NO_SUCH_DEVICE;
	if (status) {
		RtlFreeUnicodeString(&dev->link);
		IoDeleteDevice(obj);
		return status;
	}
	obj->Flags |= DO_DIRECT_IO | DO_POWER_PAGABLE;
	obj->Flags &= ~DO_DEVICE_INITIALIZING;
	return STATUS_SUCCESS;
}

static NTSTATUS configure(struct device *dev)
{
	USBD_INTERFACE_LIST_ENTRY list[9];
	NTSTATUS status;
	ULONG i;
	URB *urb;

	RtlZeroMemory(list, sizeof(list));
	for (i = 0; i < dev->config->bNumInterfaces && i < 8; i++) {
		list[i].InterfaceDescriptor =
			USBD_ParseConfigurationDescriptorEx(dev->config, dev->config, i, 0, -1, -1, -1);
		if (!list[i].InterfaceDescriptor)
			return STATUS_INVALID_PARAMETER;
	}
	urb = USBD_CreateConfigurationRequestEx(dev->config, list);
	if (!urb)
		return STATUS_INSUFFICIENT_RESOURCES;
	for (i = 0; i < dev->config->bNumInterfaces && i < 8; i++)
		if (list[i].Interface->NumberOfPipes)
			list[i].Interface->Pipes[0].MaximumTransferSize = MAX_STAGE;
	status = submit_urb(dev, urb, 0);
	if (!status)
		store_pipes(dev, urb);
	ExFreePool(urb);
	return status;
}

static NTSTATUS unconfigure(struct device *dev)
{
	URB urb;

	RtlZeroMemory(&urb, sizeof(urb));
	UsbBuildSelectConfigurationRequest(&urb, sizeof(urb.UrbSelectConfiguration), NULL);
	dev->pipe_count = 0;
	return submit_urb(dev, &urb, 0);
}

static NTSTATUS start_function(struct device *dev)
{
	USB_CONFIGURATION_DESCRIPTOR config;
	ULONG size = sizeof(dev->desc);
	WCHAR string[34];
	NTSTATUS status;

	status = get_descriptor(dev, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, &dev->desc, &size);
	if (status)
		return status;
	size = sizeof(config);
	status = get_descriptor(dev, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, &config, &size);
	if (status)
		return status;
	dev->config = ExAllocatePoolWithTag(NonPagedPool, config.wTotalLength, TAG);
	if (!dev->config)
		return STATUS_INSUFFICIENT_RESOURCES;
	size = config.wTotalLength;
	status = get_descriptor(dev, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, dev->config, &size);
	if (status)
		return status;

	size = sizeof(string) - sizeof(WCHAR);
	RtlZeroMemory(string, sizeof(string));
	if (!get_descriptor(dev, USB_STRING_DESCRIPTOR_TYPE, dev->desc.iSerialNumber, 0x409, string, &size))
		RtlCopyMemory(dev->serial, string + 1, sizeof(dev->serial));
	status = configure(dev);
	return status ? status : IoSetDeviceInterfaceState(&dev->link, TRUE);
}

static NTSTATUS function_pnp(struct device *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	NTSTATUS status;

	status = IoAcquireRemoveLock(&dev->lock, irp);
	if (!NT_SUCCESS(status))
		return complete(irp, status, 0);

	switch (stack->MinorFunction) {
	case IRP_MN_START_DEVICE:
		status = forward_and_wait(dev, irp);
		if (NT_SUCCESS(status))
			status = start_function(dev);
		complete(irp, status, 0);
		break;

	case IRP_MN_QUERY_CAPABILITIES:
		stack->Parameters.DeviceCapabilities.Capabilities->SurpriseRemovalOK = TRUE;
		status = forward_and_wait(dev, irp);
		if (NT_SUCCESS(status))
			stack->Parameters.DeviceCapabilities.Capabilities->SurpriseRemovalOK = TRUE;
		IoCompleteRequest(irp, IO_NO_INCREMENT);
		break;

	case IRP_MN_SURPRISE_REMOVAL:
		IoSetDeviceInterfaceState(&dev->link, FALSE);
		irp->IoStatus.Status = STATUS_SUCCESS;
		status = pass(dev, irp);
		break;

	case IRP_MN_REMOVE_DEVICE:
		IoSetDeviceInterfaceState(&dev->link, FALSE);
		if (dev->pipe_count)
			unconfigure(dev);	/* this ends the transfers */
		IoReleaseRemoveLockAndWait(&dev->lock, irp);
		irp->IoStatus.Status = STATUS_SUCCESS;
		status = pass(dev, irp);
		IoDetachDevice(dev->lower);
		RtlFreeUnicodeString(&dev->link);
		if (dev->config)
			ExFreePoolWithTag(dev->config, TAG);
		IoDeleteDevice(dev->self);
		return status;

	case IRP_MN_QUERY_STOP_DEVICE:
	case IRP_MN_CANCEL_STOP_DEVICE:
	case IRP_MN_QUERY_REMOVE_DEVICE:
	case IRP_MN_CANCEL_REMOVE_DEVICE:
		irp->IoStatus.Status = STATUS_SUCCESS;
		/* fall through */
	default:
		status = pass(dev, irp);
		break;
	}
	IoReleaseRemoveLock(&dev->lock, irp);
	return status;
}

/* a read or write of a program, which can take several transfers */
struct transfer {
	struct device *dev;
	const struct pipe *pipe;
	URB urb;
	MDL *mdl, *part;
	ULONG done, left, stage;
	BOOLEAN in;
};

static void next_stage(struct transfer *t, IRP *irp);

static NTSTATUS NTAPI stage_done(DEVICE_OBJECT *device, IRP *irp, void *context)
{
	struct transfer *t = context;
	struct device *dev = t->dev;
	ULONG count = t->urb.UrbBulkOrInterruptTransfer.TransferBufferLength;

	if (NT_SUCCESS(irp->IoStatus.Status)) {
		t->done += count;
		t->left -= count;
		if (t->left && count == t->stage) {
			MmPrepareMdlForReuse(t->part);
			next_stage(t, irp);
			return STATUS_MORE_PROCESSING_REQUIRED;
		}
	}
	irp->IoStatus.Information = t->done;
	if (t->in)
		InterlockedDecrement(&dev->reads);
	IoFreeMdl(t->part);
	ExFreePoolWithTag(t, TAG);
	IoReleaseRemoveLock(&dev->lock, irp);
	return STATUS_CONTINUE_COMPLETION;
}

static void next_stage(struct transfer *t, IRP *irp)
{
	IO_STACK_LOCATION *next = IoGetNextIrpStackLocation(irp);

	t->stage = min(t->left, MAX_STAGE);
	IoBuildPartialMdl(t->mdl, t->part, (char *)MmGetMdlVirtualAddress(t->mdl) + t->done, t->stage);
	UsbBuildInterruptOrBulkTransferRequest(&t->urb, sizeof(t->urb.UrbBulkOrInterruptTransfer), t->pipe->handle, NULL,
					       t->part, t->stage,
					       t->in ? USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK : 0, NULL);
	next->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
	next->Parameters.Others.Argument1 = &t->urb;
	next->Parameters.DeviceIoControl.IoControlCode = IOCTL_INTERNAL_USB_SUBMIT_URB;
	IoSetCompletionRoutine(irp, stage_done, t, TRUE, TRUE, TRUE);
	IoCallDriver(t->dev->lower, irp);
}

static NTSTATUS transfer_irp(struct device *dev, IRP *irp, USBD_PIPE_TYPE type, BOOLEAN in)
{
	const struct pipe *pipe;
	struct transfer *t;
	NTSTATUS status;

	for (pipe = dev->pipes; pipe < dev->pipes + dev->pipe_count; pipe++)
		if (pipe->type == type && !(pipe->endpoint & 0x80) == !in)
			break;
	if (pipe == dev->pipes + dev->pipe_count)
		return complete(irp, STATUS_INVALID_DEVICE_STATE, 0);
	if (!irp->MdlAddress)
		return complete(irp, STATUS_SUCCESS, 0);
	status = IoAcquireRemoveLock(&dev->lock, irp);
	if (!NT_SUCCESS(status))
		return complete(irp, status, 0);

	t = ExAllocatePoolWithTag(NonPagedPool, sizeof(*t), TAG);
	RtlZeroMemory(t, sizeof(*t));
	t->dev = dev;
	t->pipe = pipe;
	t->in = in;
	t->mdl = irp->MdlAddress;
	t->left = MmGetMdlByteCount(t->mdl);
	t->part = IoAllocateMdl(MmGetMdlVirtualAddress(t->mdl), min(t->left, MAX_STAGE) + PAGE_SIZE, FALSE, FALSE, NULL);
	if (in)
		InterlockedIncrement(&dev->reads);
	IoMarkIrpPending(irp);
	next_stage(t, irp);
	return STATUS_PENDING;
}

static NTSTATUS pipe_request(struct device *dev, USHORT function, USBD_PIPE_TYPE type, BOOLEAN in)
{
	const struct pipe *pipe;
	URB urb;

	for (pipe = dev->pipes; pipe < dev->pipes + dev->pipe_count; pipe++) {
		if (pipe->type != type || !(pipe->endpoint & 0x80) != !in)
			continue;
		RtlZeroMemory(&urb, sizeof(urb));
		urb.UrbHeader.Length = sizeof(urb.UrbPipeRequest);
		urb.UrbHeader.Function = function;
		urb.UrbPipeRequest.PipeHandle = pipe->handle;
		return submit_urb(dev, &urb, 0);
	}
	return STATUS_INVALID_DEVICE_STATE;
}

static void get_info(struct device *dev, struct usb_info *info)
{
	USB_BUS_INTERFACE_USBDI_V1 bus;
	USBD_VERSION_INFORMATION version;
	IO_STATUS_BLOCK iosb;
	LARGE_INTEGER delay;
	DEVICE_OBJECT *top;
	ULONG i, value;
	KEVENT event;
	IRP *irp;

	RtlZeroMemory(info, sizeof(*info));
	info->vendor = dev->desc.idVendor;
	info->product = dev->desc.idProduct;
	info->version = dev->desc.bcdDevice;
	info->configurations = dev->desc.bNumConfigurations;
	info->interfaces = dev->config->bNumInterfaces;
	info->config_size = dev->config->wTotalLength;
	info->pipes = dev->pipe_count;
	for (i = 0; i < dev->pipe_count && i < ARRAYSIZE(info->endpoints); i++) {
		info->endpoints[i] = dev->pipes[i].endpoint;
		info->packet_sizes[i] = dev->pipes[i].packet_size;
		info->types[i] = dev->pipes[i].type;
	}
	RtlCopyMemory(info->serial, dev->serial, sizeof(info->serial));
	IoGetDeviceProperty(dev->pdo, DevicePropertyAddress, sizeof(info->address), &info->address, &value);
	internal_ioctl(dev->lower, IOCTL_INTERNAL_USB_GET_PORT_STATUS, &info->port_status, NULL, 0);
	internal_ioctl(dev->lower, IOCTL_INTERNAL_USB_GET_HUB_COUNT, &info->hubs, NULL, 0);

	RtlZeroMemory(&bus, sizeof(bus));
	KeInitializeEvent(&event, NotificationEvent, FALSE);
	top = IoGetAttachedDeviceReference(dev->self);
	irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, top, NULL, 0, NULL, &event, &iosb);
	irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
	IoGetNextIrpStackLocation(irp)->MinorFunction = IRP_MN_QUERY_INTERFACE;
	IoGetNextIrpStackLocation(irp)->Parameters.QueryInterface.InterfaceType = &USB_BUS_INTERFACE_USBDI_GUID;
	IoGetNextIrpStackLocation(irp)->Parameters.QueryInterface.Size = sizeof(bus);
	IoGetNextIrpStackLocation(irp)->Parameters.QueryInterface.Version = USB_BUSIF_USBDI_VERSION_1;
	IoGetNextIrpStackLocation(irp)->Parameters.QueryInterface.Interface = (INTERFACE *)&bus;
	if (IoCallDriver(top, irp) == STATUS_PENDING)
		KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
	ObDereferenceObject(top);
	if (iosb.Status)
		return;
	bus.GetUSBDIVersion(bus.BusContext, &version, &value);
	info->usbdi_version = version.USBDI_Version;
	info->high_speed = bus.IsDeviceHighSpeed(bus.BusContext);
	bus.QueryBusTime(bus.BusContext, &info->first_frame);
	delay.QuadPart = -200000;
	KeDelayExecutionThread(KernelMode, FALSE, &delay);
	bus.QueryBusTime(bus.BusContext, &info->second_frame);
	bus.InterfaceDereference(bus.BusContext);
}

static NTSTATUS function_ioctl(struct device *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG in_size = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out_size = stack->Parameters.DeviceIoControl.OutputBufferLength;
	ULONG code = stack->Parameters.DeviceIoControl.IoControlCode, size = 0;
	void *buf = irp->AssociatedIrp.SystemBuffer;
	struct usb_control req;
	NTSTATUS status;

	if (code == USB_READ_INTERRUPT)
		return transfer_irp(dev, irp, UsbdPipeTypeInterrupt, TRUE);

	status = IoAcquireRemoveLock(&dev->lock, irp);
	if (!NT_SUCCESS(status))
		return complete(irp, status, 0);
	status = STATUS_INVALID_PARAMETER;
	switch (code) {
	case USB_GET_INFO:
		if (out_size < sizeof(struct usb_info))
			break;
		get_info(dev, buf);
		size = sizeof(struct usb_info);
		status = STATUS_SUCCESS;
		break;
	case USB_CONTROL_IN:
	case USB_CONTROL_OUT:
		if (in_size < sizeof(req))
			break;
		req = *(struct usb_control *)buf;
		if (code == USB_CONTROL_IN)
			req.type |= 0x80;
		size = irp->MdlAddress ? MmGetMdlByteCount(irp->MdlAddress) : 0;
		status = vendor_request(dev, &req, NULL, irp->MdlAddress, &size);
		break;
	case USB_ABORT_READS:
		if (out_size < sizeof(ULONG))
			break;
		status = pipe_request(dev, URB_FUNCTION_ABORT_PIPE, UsbdPipeTypeBulk, TRUE);
		*(ULONG *)buf = dev->reads;
		size = sizeof(ULONG);
		break;
	case USB_RESET_IN_PIPE:
		status = pipe_request(dev, URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL, UsbdPipeTypeBulk, TRUE);
		break;
	case USB_RESET_DEVICE:
		status = internal_ioctl(dev->lower, IOCTL_INTERNAL_USB_RESET_PORT, NULL, NULL, 0);
		break;
	case USB_CONFIGURE:
		if (in_size < sizeof(ULONG))
			break;
		status = *(ULONG *)buf ? configure(dev) : unconfigure(dev);
		break;
	}
	complete(irp, status, size);
	IoReleaseRemoveLock(&dev->lock, irp);
	return status;
}

static NTSTATUS NTAPI dispatch(DEVICE_OBJECT *device, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	struct device *dev = device->DeviceExtension;

	if (device == control_device) {
		if (stack->MajorFunction == IRP_MJ_DEVICE_CONTROL)
			return filter_ioctl(irp);
		return complete(irp, STATUS_SUCCESS, 0);
	}

	switch (stack->MajorFunction) {
	case IRP_MJ_PNP:
		return dev->kind == KIND_FUNCTION ? function_pnp(dev, irp) : filter_pnp(dev, irp);
	case IRP_MJ_POWER:
		PoStartNextPowerIrp(irp);
		IoSkipCurrentIrpStackLocation(irp);
		return PoCallDriver(dev->lower, irp);
	}
	if (dev->kind != KIND_FUNCTION) {
		if (stack->MajorFunction == IRP_MJ_INTERNAL_DEVICE_CONTROL)
			return filter_internal_ioctl(dev, irp);
		return pass(dev, irp);
	}
	switch (stack->MajorFunction) {
	case IRP_MJ_CREATE:
	case IRP_MJ_CLOSE:
	case IRP_MJ_CLEANUP:
		return complete(irp, STATUS_SUCCESS, 0);
	case IRP_MJ_READ:
		return transfer_irp(dev, irp, UsbdPipeTypeBulk, TRUE);
	case IRP_MJ_WRITE:
		return transfer_irp(dev, irp, UsbdPipeTypeBulk, FALSE);
	case IRP_MJ_DEVICE_CONTROL:
		return function_ioctl(dev, irp);
	default:
		return pass(dev, irp);
	}
}

static NTSTATUS NTAPI add_device(DRIVER_OBJECT *driver, DEVICE_OBJECT *pdo)
{
	return is_filter ? add_filter(pdo) : add_function(pdo);
}

static VOID NTAPI unload(DRIVER_OBJECT *driver)
{
	delete_control_device();
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	UNICODE_STRING name;
	ULONG i;

	driver_object = driver;
	KeInitializeSpinLock(&lock);
	for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
		driver->MajorFunction[i] = dispatch;
	driver->DriverExtension->AddDevice = add_device;
	driver->DriverUnload = unload;

	RtlInitUnicodeString(&name, L"lswusbflt");
	if (path->Length > name.Length) {
		UNICODE_STRING end = { name.Length, name.Length,
				       path->Buffer + (path->Length - name.Length) / sizeof(WCHAR) };

		is_filter = RtlEqualUnicodeString(&end, &name, TRUE);
	}
	return STATUS_SUCCESS;
}
