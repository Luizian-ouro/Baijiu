// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A filter driver from before NDIS 6: a protocol that opens each network adapter, and an adapter above each of them
 * which everything else uses instead.  What comes from one side goes to the other one, except for what netconfig.c
 * tells it to do with some frames.
 */
#include <ntifs.h>
#include <stdio.h>
#define NDIS_MINIPORT_DRIVER 1
#define NDIS51_MINIPORT 1
#define NDIS51 1
#include "types.h"	/* of wfpcompat */
#include "ndis.h"
#include "testpass.h"

#define TAG 'psrl'
#define HEADER 14
#define MAX_FRAME 1514

struct adapter {
	struct pass_info info;
	NDIS_HANDLE lower, upper;
	NDIS_STRING name;		/* of the one above */
	NDIS_MEDIUM media[1];
	UINT selected;
	KEVENT event;
	NDIS_STATUS status;
	/* the request that the adapter below has got for the one above */
	NDIS_REQUEST request;
	ULONG *done, *needed;
	LONG busy;
};

/* the request of the test program */
struct own_request {
	NDIS_REQUEST request;
	KEVENT event;
	NDIS_STATUS status;
};

/* in the packets of this driver */
struct context {
	NDIS_PACKET *original;	/* NULL: with memory of its own */
	void *memory;
	struct adapter *adapter;
};

static struct pass_state state;
static struct pass_rule rules[2];
static struct adapter *adapters[MAX_PASS];
static KSPIN_LOCK lock;
static NDIS_HANDLE wrapper, miniport_driver, protocol, packet_pool, buffer_pool, control;
static struct own_request own;
static NDIS_PACKET *kept[64];
static ULONG kept_count;

static void bad(const char *text, ULONG value)
{
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	if (!state.bad++)
		_snprintf(state.bad_text, sizeof(state.bad_text) - 1, "%s (%#lx)", text, value);
	KeReleaseSpinLock(&lock, irql);
}

static void wait(KEVENT *event, const char *what)
{
	LARGE_INTEGER timeout;

	timeout.QuadPart = -100000000;	/* 10 s */
	if (KeWaitForSingleObject(event, Executive, KernelMode, FALSE, &timeout))
		bad(what, 0);
}

/* --- packets --- */

static struct context *get_context(NDIS_PACKET *packet, BOOLEAN sent)
{
	/* those that go up belong to a miniport, and the others to a protocol */
	return (struct context *)(sent ? packet->ProtocolReserved : packet->MiniportReserved);
}

static NDIS_PACKET *new_packet(struct adapter *a, NDIS_PACKET *original, void *memory, BOOLEAN sent)
{
	struct context *context;
	NDIS_PACKET *packet;
	NDIS_STATUS status;

	NdisAllocatePacket(&status, &packet, packet_pool);
	if (status)
		return NULL;
	context = get_context(packet, sent);
	context->original = original;
	context->memory = memory;
	/* the miniport's part is too small for more */
	if (sent)
		context->adapter = a;
	if (original && !memory) {
		packet->Private.Head = original->Private.Head;
		packet->Private.Tail = original->Private.Tail;
		packet->Private.ValidCounts = FALSE;
	}
	NDIS_SET_PACKET_HEADER_SIZE(packet, HEADER);
	return packet;
}

static NDIS_PACKET *copy_packet(struct adapter *a, NDIS_PACKET *original, const void *data, ULONG length, BOOLEAN sent)
{
	UCHAR *memory = ExAllocatePoolWithTag(NonPagedPool, length, TAG);
	NDIS_PACKET *packet = NULL;
	NDIS_BUFFER *buffer;
	NDIS_STATUS status;

	if (!memory)
		return NULL;
	RtlCopyMemory(memory, data, length);
	NdisAllocateBuffer(&status, &buffer, buffer_pool, memory, length);
	if (!status && (packet = new_packet(a, original, memory, sent)))
		NdisChainBufferAtFront(packet, buffer);
	if (!packet) {
		if (!status)
			NdisFreeBuffer(buffer);
		ExFreePoolWithTag(memory, TAG);
	}
	return packet;
}

static void free_packet(NDIS_PACKET *packet, void *memory)
{
	NDIS_BUFFER *buffer;

	if (memory) {
		NdisUnchainBufferAtFront(packet, &buffer);
		NdisFreeBuffer(buffer);
		ExFreePoolWithTag(memory, TAG);
	}
	NdisFreePacket(packet);
}

/* a frame in one piece */
static ULONG read_packet(NDIS_PACKET *packet, UCHAR *data)
{
	NDIS_BUFFER *buffer;
	UINT size, total, pos = 0;
	void *part;

	NdisQueryPacket(packet, NULL, NULL, &buffer, &total);
	if (total > MAX_FRAME || total < HEADER) {
		bad("size of a frame", total);
		return 0;
	}
	while (buffer) {
		NdisQueryBufferSafe(buffer, &part, &size, NormalPagePriority);
		if (!part || pos + size > total) {
			bad("a buffer of a frame", size);
			return 0;
		}
		RtlCopyMemory(data + pos, part, size);
		pos += size;
		NdisGetNextBuffer(buffer, &buffer);
	}
	if (pos != total)
		bad("the buffers of a frame", pos);
	return pos;
}

/* What to do with a frame, which is changed for this. */
static ULONG apply_rule(struct adapter *a, UCHAR *data, ULONG length, BOOLEAN outgoing)
{
	struct pass_rule *rule = &rules[outgoing];
	UCHAR *udp = data + 34;
	USHORT port = outgoing ? 2 : 0;
	ULONG end = length;

	if (data[12] == 8 && !data[13] && data[14] == 0x45 && data[23] == 17 && length > 42 &&
	    (udp[port] << 8 | udp[port + 1]) == rule->port) {
		end = 34 + (udp[4] << 8 | udp[5]);
		if (rule->action == PASS_CHANGE)
			udp[6] = udp[7] = 0;	/* no checksum */
	} else if (data[12] != 0x88 || data[13] != 0xb5) {
		return PASS_ALL;
	}
	InterlockedIncrement((LONG *)&a->info.tests[outgoing]);
	if (rule->action == PASS_CHANGE && end <= length)
		data[end - 1] = rule->value;
	return rule->action;
}

/* --- down --- */

static void NTAPI send_complete(NDIS_HANDLE binding, NDIS_PACKET *packet, NDIS_STATUS status)
{
	struct context context = *get_context(packet, TRUE);
	struct adapter *a = context.adapter;

	if (binding != a)
		bad("the context for a packet that was sent", 0);
	if (context.original && !context.memory)
		NdisIMCopySendCompletePerPacketInfo(context.original, packet);
	free_packet(packet, context.memory);
	if (context.original)
		NdisMSendComplete(a->upper, context.original, status);
	InterlockedIncrement((LONG *)&a->info.completed);
	InterlockedDecrement(&a->busy);
}

static void send_down(struct adapter *a, NDIS_PACKET *packet)
{
	NDIS_STATUS status;

	InterlockedIncrement(&a->busy);
	/* it is not for this driver itself */
	NdisSetPacketFlags(packet, NDIS_FLAGS_DONT_LOOPBACK);
	NdisSend(&status, a->lower, packet);
	if (status != NDIS_STATUS_PENDING)
		send_complete(a, packet, status);
}

static void NTAPI mini_send_packets(NDIS_HANDLE context, NDIS_PACKET **packets, UINT count)
{
	struct adapter *a = context;
	UCHAR data[MAX_FRAME];
	NDIS_PACKET *packet;
	ULONG length, action;
	UINT i;

	for (i = 0; i < count; i++) {
		InterlockedIncrement((LONG *)&a->info.frames[1]);
		length = read_packet(packets[i], data);
		action = length ? apply_rule(a, data, length, TRUE) : PASS_DROP;
		if (action == PASS_DROP) {
			NdisMSendComplete(a->upper, packets[i], NDIS_STATUS_SUCCESS);
			continue;
		}
		packet = action == PASS_CHANGE ? copy_packet(a, packets[i], data, length, TRUE) :
						 new_packet(a, packets[i], NULL, TRUE);
		if (!packet) {
			NdisMSendComplete(a->upper, packets[i], NDIS_STATUS_RESOURCES);
			continue;
		}
		if (action != PASS_CHANGE)
			NdisIMCopySendPerPacketInfo(packet, packets[i]);
		send_down(a, packet);
	}
}

/* --- up --- */

static void NTAPI mini_return(NDIS_HANDLE context, NDIS_PACKET *packet)
{
	struct context saved = *get_context(packet, FALSE);
	struct adapter *a = context;

	free_packet(packet, saved.memory);
	if (saved.original)
		NdisReturnPackets(&saved.original, 1);
	InterlockedIncrement((LONG *)&a->info.returned);
	InterlockedDecrement(&a->busy);
}

/* the ones above may keep it if the status isn't NDIS_STATUS_RESOURCES */
static void send_up(struct adapter *a, NDIS_PACKET *packet, NDIS_STATUS status)
{
	InterlockedIncrement(&a->busy);
	NDIS_SET_PACKET_STATUS(packet, status);
	NdisMIndicateReceivePacket(a->upper, &packet, 1);
	if (status == NDIS_STATUS_RESOURCES)
		mini_return(a, packet);
}

static INT NTAPI receive_packet(NDIS_HANDLE context, NDIS_PACKET *packet)
{
	struct adapter *a = context;
	NDIS_STATUS status = NDIS_GET_PACKET_STATUS(packet);
	UCHAR data[MAX_FRAME];
	NDIS_PACKET *own_packet;
	ULONG length, action;
	KIRQL irql;

	if (!a->upper)
		return 0;
	InterlockedIncrement((LONG *)&a->info.frames[0]);
	if (!(length = read_packet(packet, data)))
		return 0;
	switch ((action = apply_rule(a, data, length, FALSE))) {
	case PASS_DROP:
		return 0;
	case PASS_CHANGE:
		if ((own_packet = copy_packet(a, NULL, data, length, FALSE)))
			send_up(a, own_packet, NDIS_STATUS_SUCCESS);
		return 0;
	case PASS_KEEP:
		if (status == NDIS_STATUS_RESOURCES)
			return 0;
		KeAcquireSpinLock(&lock, &irql);
		if (kept_count == ARRAYSIZE(kept)) {
			KeReleaseSpinLock(&lock, irql);
			return 0;
		}
		kept[kept_count++] = packet;
		a->info.kept++;
		KeReleaseSpinLock(&lock, irql);
		return 1;
	}
	if (!(own_packet = new_packet(a, status == NDIS_STATUS_RESOURCES ? NULL : packet, NULL, FALSE)))
		return 0;
	if (status == NDIS_STATUS_RESOURCES) {
		own_packet->Private.Head = packet->Private.Head;
		own_packet->Private.Tail = packet->Private.Tail;
		own_packet->Private.ValidCounts = FALSE;
	}
	send_up(a, own_packet, status);
	return status != NDIS_STATUS_RESOURCES;
}

static void give_back_kept(void)
{
	NDIS_PACKET *packets[ARRAYSIZE(kept)];
	ULONG count;
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	RtlCopyMemory(packets, kept, sizeof(kept));
	count = kept_count;
	kept_count = 0;
	KeReleaseSpinLock(&lock, irql);
	if (count)
		NdisReturnPackets(packets, count);
}

static NDIS_STATUS NTAPI receive(NDIS_HANDLE context, NDIS_HANDLE receive, void *header, UINT header_size, void *data,
				 UINT lookahead, UINT size)
{
	bad("a frame without a packet", size);
	return NDIS_STATUS_NOT_ACCEPTED;
}

static void NTAPI transfer_complete(NDIS_HANDLE context, NDIS_PACKET *packet, NDIS_STATUS status, UINT count)
{
	bad("data that nobody asked for", count);
}

static void NTAPI receive_complete(NDIS_HANDLE context)
{
	struct adapter *a = context;

	if (a->upper)
		NdisMEthIndicateReceiveComplete(a->upper);
}

static void NTAPI status_changed(NDIS_HANDLE context, NDIS_STATUS status, void *data, UINT size)
{
	struct adapter *a = context;

	if (status == NDIS_STATUS_MEDIA_CONNECT)
		a->info.connects++;
	else if (status == NDIS_STATUS_MEDIA_DISCONNECT)
		a->info.disconnects++;
	if (a->upper)
		NdisMIndicateStatus(a->upper, status, data, size);
}

static void NTAPI status_complete(NDIS_HANDLE context)
{
	struct adapter *a = context;

	if (a->upper)
		NdisMIndicateStatusComplete(a->upper);
}

/* --- requests --- */

static void NTAPI request_complete(NDIS_HANDLE context, NDIS_REQUEST *request, NDIS_STATUS status)
{
	struct adapter *a = context;

	if (request == &own.request) {
		own.status = status;
		KeSetEvent(&own.event, 0, FALSE);
		return;
	}
	if (request != &a->request) {
		bad("an unknown request", status);
		return;
	}
	*a->done = request->DATA.QUERY_INFORMATION.BytesWritten;
	*a->needed = request->DATA.QUERY_INFORMATION.BytesNeeded;
	if (request->RequestType == NdisRequestSetInformation)
		NdisMSetInformationComplete(a->upper, status);
	else
		NdisMQueryInformationComplete(a->upper, status);
}

static NDIS_STATUS forward(struct adapter *a, NDIS_REQUEST_TYPE type, NDIS_OID oid, void *buffer, ULONG size, ULONG *done,
			   ULONG *needed)
{
	NDIS_STATUS status;

	a->info.requests++;
	RtlZeroMemory(&a->request, sizeof(a->request));
	a->request.RequestType = type;
	a->request.DATA.QUERY_INFORMATION.Oid = oid;
	a->request.DATA.QUERY_INFORMATION.InformationBuffer = buffer;
	a->request.DATA.QUERY_INFORMATION.InformationBufferLength = size;
	a->done = done;
	a->needed = needed;
	NdisRequest(&status, a->lower, &a->request);
	if (status == NDIS_STATUS_PENDING) {
		a->info.pended++;
		return status;
	}
	*done = a->request.DATA.QUERY_INFORMATION.BytesWritten;
	*needed = a->request.DATA.QUERY_INFORMATION.BytesNeeded;
	return status;
}

static NDIS_STATUS NTAPI mini_query(NDIS_HANDLE context, NDIS_OID oid, void *buffer, ULONG size, ULONG *done, ULONG *needed)
{
	return forward(context, NdisRequestQueryInformation, oid, buffer, size, done, needed);
}

static NDIS_STATUS NTAPI mini_set(NDIS_HANDLE context, NDIS_OID oid, void *buffer, ULONG size, ULONG *done, ULONG *needed)
{
	return forward(context, NdisRequestSetInformation, oid, buffer, size, done, needed);
}

/* --- the adapters above --- */

static NDIS_STATUS NTAPI mini_initialize(NDIS_STATUS *open_error, UINT *selected, NDIS_MEDIUM *media, UINT count,
					 NDIS_HANDLE handle, NDIS_HANDLE config)
{
	struct adapter *a = NdisIMGetDeviceContext(handle);
	NDIS_STRING description;
	UINT i;

	for (i = 0; i < count && media[i] != a->media[a->selected]; i++)
		;
	if (i == count)
		return NDIS_STATUS_UNSUPPORTED_MEDIA;
	*selected = i;
	if (a->upper)
		bad("an adapter is started twice", a->info.started);
	NdisMSetAttributesEx(handle, a, 0, NDIS_ATTRIBUTE_INTERMEDIATE_DRIVER | NDIS_ATTRIBUTE_DESERIALIZE |
			     NDIS_ATTRIBUTE_IGNORE_PACKET_TIMEOUT | NDIS_ATTRIBUTE_IGNORE_REQUEST_TIMEOUT |
			     NDIS_ATTRIBUTE_NO_HALT_ON_SUSPEND, 0);
	if (!NdisMQueryAdapterInstanceName(&description, handle)) {
		RtlCopyMemory(a->info.description, description.Buffer,
			      min(description.Length, sizeof(a->info.description) - sizeof(WCHAR)));
		NdisFreeMemory(description.Buffer, 0, 0);
	}
	a->upper = handle;
	a->info.started++;
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI mini_halt(NDIS_HANDLE context)
{
	struct adapter *a = context;
	int i;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		bad("halt", KeGetCurrentIrql());
	give_back_kept();
	for (i = 0; i < 500 && a->busy; i++)
		NdisMSleep(10000);
	if (a->busy)
		bad("packets are missing", a->busy);
	a->upper = NULL;
	a->info.halted++;
}

static NDIS_STATUS NTAPI mini_reset(BOOLEAN *addressing, NDIS_HANDLE context)
{
	*addressing = FALSE;
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI mini_event(NDIS_HANDLE context, NDIS_DEVICE_PNP_EVENT event, void *buffer, ULONG size)
{
}

static void NTAPI mini_shutdown(void *context)
{
}

/* --- those below --- */

static void NTAPI open_complete(NDIS_HANDLE context, NDIS_STATUS status, NDIS_STATUS error)
{
	struct adapter *a = context;

	a->status = status;
	KeSetEvent(&a->event, 0, FALSE);
}

static void NTAPI close_complete(NDIS_HANDLE context, NDIS_STATUS status)
{
	open_complete(context, status, 0);
}

static void NTAPI bind(NDIS_STATUS *status, NDIS_HANDLE bind_context, NDIS_STRING *name, void *specific1, void *specific2)
{
	NDIS_CONFIGURATION_PARAMETER *value;
	struct adapter *a;
	NDIS_HANDLE config;
	NDIS_STATUS error;
	NDIS_STRING key;
	ULONG i;

	state.binds++;
	NdisOpenProtocolConfiguration(status, &config, specific1);
	if (*status) {
		bad("no configuration", *status);
		return;
	}
	NdisInitUnicodeString(&key, L"UpperBindings");
	NdisReadConfiguration(status, &value, config, &key, NdisParameterString);
	for (i = 0; i < MAX_PASS && adapters[i]; i++)
		;
	if (*status || i == MAX_PASS || value->ParameterData.StringData.Length >= sizeof(a->info.upper) ||
	    name->Length >= sizeof(a->info.lower) || !(a = ExAllocatePoolWithTag(NonPagedPool, sizeof(*a), TAG))) {
		bad("UpperBindings", *status);
		NdisCloseConfiguration(config);
		*status = NDIS_STATUS_FAILURE;
		return;
	}
	RtlZeroMemory(a, sizeof(*a));
	KeInitializeEvent(&a->event, SynchronizationEvent, FALSE);
	RtlCopyMemory(a->info.lower, name->Buffer, name->Length);
	RtlCopyMemory(a->info.upper, value->ParameterData.StringData.Buffer, value->ParameterData.StringData.Length);
	NdisInitUnicodeString(&a->name, a->info.upper);
	NdisCloseConfiguration(config);
	a->media[0] = NdisMedium802_3;

	NdisOpenAdapter(status, &error, &a->lower, &a->selected, a->media, 1, protocol, a, name, 0, NULL);
	if (*status == NDIS_STATUS_PENDING) {
		wait(&a->event, "opening an adapter takes too long");
		*status = a->status;
	}
	if (*status) {
		bad("NdisOpenAdapter", *status);
		ExFreePoolWithTag(a, TAG);
		return;
	}
	adapters[i] = a;
	a->info.used = 1;
	if ((*status = NdisIMInitializeDeviceInstanceEx(miniport_driver, &a->name, a))) {
		bad("NdisIMInitializeDeviceInstanceEx", *status);
		adapters[i] = NULL;
		NdisCloseAdapter(&error, a->lower);
		if (error == NDIS_STATUS_PENDING)
			wait(&a->event, "closing an adapter takes too long");
		ExFreePoolWithTag(a, TAG);
	}
}

static void NTAPI unbind(NDIS_STATUS *status, NDIS_HANDLE context, NDIS_HANDLE unbind_context)
{
	struct adapter *a = context;
	ULONG i;

	state.unbinds++;
	if (a->upper) {
		if ((*status = NdisIMDeInitializeDeviceInstance(a->upper)))
			bad("NdisIMDeInitializeDeviceInstance", *status);
		if (a->upper)
			bad("the adapter wasn't halted", a->info.started);
	}
	for (i = 0; i < MAX_PASS; i++)
		if (adapters[i] == a)
			adapters[i] = NULL;
	NdisCloseAdapter(status, a->lower);
	if (*status == NDIS_STATUS_PENDING) {
		wait(&a->event, "closing an adapter takes too long");
		*status = a->status;
	}
	ExFreePoolWithTag(a, TAG);
}

static NDIS_STATUS NTAPI protocol_event(NDIS_HANDLE context, NET_PNP_EVENT *event)
{
	state.events++;
	return NDIS_STATUS_SUCCESS;
}

/* --- the device for the test program --- */

static void send_own(struct pass_send *req)
{
	struct adapter *a = adapters[req->adapter];
	NDIS_PACKET *packet = copy_packet(a, NULL, req->data, req->length, !req->up);

	if (!packet) {
		req->status = NDIS_STATUS_RESOURCES;
		return;
	}
	if (req->up)
		send_up(a, packet, NDIS_STATUS_SUCCESS);
	else
		send_down(a, packet);
	req->status = NDIS_STATUS_SUCCESS;
}

static void ask_below(struct pass_oid *req)
{
	RtlZeroMemory(&own.request, sizeof(own.request));
	KeClearEvent(&own.event);
	own.request.RequestType = NdisRequestQueryInformation;
	own.request.DATA.QUERY_INFORMATION.Oid = req->oid;
	own.request.DATA.QUERY_INFORMATION.InformationBuffer = req->data;
	own.request.DATA.QUERY_INFORMATION.InformationBufferLength = req->length;
	NdisRequest(&own.status, adapters[req->adapter]->lower, &own.request);
	if (own.status == NDIS_STATUS_PENDING)
		wait(&own.event, "a request takes too long");
	req->status = own.status;
	req->done = own.request.DATA.QUERY_INFORMATION.BytesWritten;
}

static NTSTATUS NTAPI dispatch(DEVICE_OBJECT *device, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	void *buffer = irp->AssociatedIrp.SystemBuffer;
	ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out = stack->Parameters.DeviceIoControl.OutputBufferLength;
	NTSTATUS status = STATUS_SUCCESS;
	struct pass_rule *rule = buffer;
	struct pass_send *send = buffer;
	struct pass_oid *oid = buffer;
	ULONG i;

	irp->IoStatus.Information = 0;
	if (stack->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
		status = STATUS_INVALID_PARAMETER;
		switch (stack->Parameters.DeviceIoControl.IoControlCode) {
		case IOCTL_PASS_STATE:
			if (out < sizeof(state))
				break;
			RtlZeroMemory(state.adapters, sizeof(state.adapters));
			for (i = 0; i < MAX_PASS; i++) {
				if (!adapters[i])
					continue;
				state.adapters[i] = adapters[i]->info;
				state.adapters[i].sending = adapters[i]->busy;
			}
			RtlCopyMemory(buffer, &state, sizeof(state));
			irp->IoStatus.Information = sizeof(state);
			status = STATUS_SUCCESS;
			break;
		case IOCTL_PASS_RULE:
			if (in < sizeof(*rule) || rule->outgoing > 1)
				break;
			rules[rule->outgoing] = *rule;
			if (rule->action != PASS_KEEP)
				give_back_kept();
			status = STATUS_SUCCESS;
			break;
		case IOCTL_PASS_SEND:
			if (in < sizeof(*send) || out < sizeof(*send) || send->adapter >= MAX_PASS ||
			    !adapters[send->adapter] || send->length > MAX_FRAME)
				break;
			send_own(send);
			irp->IoStatus.Information = sizeof(*send);
			status = STATUS_SUCCESS;
			break;
		case IOCTL_PASS_OID:
			if (in < sizeof(*oid) || out < sizeof(*oid) || oid->adapter >= MAX_PASS || !adapters[oid->adapter] ||
			    oid->length > sizeof(oid->data))
				break;
			ask_below(oid);
			irp->IoStatus.Information = sizeof(*oid);
			status = STATUS_SUCCESS;
			break;
		}
	}
	irp->IoStatus.Status = status;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

/* --- the start and the end --- */

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	NDIS_STATUS status;

	NdisDeregisterProtocol(&status, protocol);
	NdisIMDeregisterLayeredMiniport(miniport_driver);
	NdisFreePacketPool(packet_pool);
	NdisFreeBufferPool(buffer_pool);
	if (control)
		NdisMDeregisterDevice(control);
}

static NDIS_STATUS register_miniport(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NDIS_MINIPORT_CHARACTERISTICS chars;
	NDIS_STATUS status;

	NdisMInitializeWrapper(&wrapper, driver, path, NULL);
	if (!wrapper)
		return NDIS_STATUS_RESOURCES;
	NdisZeroMemory(&chars, sizeof(chars));
	chars.MajorNdisVersion = 5;
	chars.MinorNdisVersion = 1;
	chars.HaltHandler = mini_halt;
	chars.InitializeHandler = mini_initialize;
	chars.QueryInformationHandler = mini_query;
	chars.SetInformationHandler = mini_set;
	chars.ResetHandler = mini_reset;
	chars.SendPacketsHandler = mini_send_packets;
	chars.ReturnPacketHandler = mini_return;
	chars.PnPEventNotifyHandler = mini_event;
	chars.AdapterShutdownHandler = mini_shutdown;
	if ((status = NdisIMRegisterLayeredMiniport(wrapper, &chars, sizeof(chars), &miniport_driver))) {
		NdisTerminateWrapper(wrapper, NULL);
		return status;
	}
	NdisMRegisterUnloadHandler(wrapper, unload);
	return status;
}

static NDIS_STATUS register_protocol(void)
{
	NDIS_PROTOCOL_CHARACTERISTICS chars;
	NDIS_STATUS status;

	RtlZeroMemory(&chars, sizeof(chars));
	chars.MajorNdisVersion = 5;
	chars.OpenAdapterCompleteHandler = open_complete;
	chars.CloseAdapterCompleteHandler = close_complete;
	chars.SendCompleteHandler = send_complete;
	chars.TransferDataCompleteHandler = transfer_complete;
	chars.ResetCompleteHandler = close_complete;
	chars.RequestCompleteHandler = request_complete;
	chars.ReceiveHandler = receive;
	chars.ReceiveCompleteHandler = receive_complete;
	chars.StatusHandler = status_changed;
	chars.StatusCompleteHandler = status_complete;
	chars.ReceivePacketHandler = receive_packet;
	chars.BindAdapterHandler = bind;
	chars.UnbindAdapterHandler = unbind;
	chars.PnPEventHandler = protocol_event;
	RtlInitUnicodeString(&chars.Name, L"" TESTPASS_NAME);
	NdisRegisterProtocol(&status, &protocol, &chars, sizeof(chars));
	return status;
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	PDRIVER_DISPATCH dispatches[IRP_MJ_MAXIMUM_FUNCTION + 1] = { 0 };
	UNICODE_STRING name, link;
	DEVICE_OBJECT *device;
	NDIS_STATUS status;

	KeInitializeSpinLock(&lock);
	KeInitializeEvent(&own.event, SynchronizationEvent, FALSE);
	NdisAllocatePacketPoolEx(&status, &packet_pool, 256, 1024, sizeof(struct context));
	if (status)
		return status;
	NdisAllocateBufferPool(&status, &buffer_pool, 256);
	if ((status = register_miniport(driver, path)))
		return status;

	RtlInitUnicodeString(&name, L"\\Device\\" TESTPASS_NAME);
	RtlInitUnicodeString(&link, L"\\DosDevices\\" TESTPASS_NAME);
	dispatches[IRP_MJ_CREATE] = dispatch;
	dispatches[IRP_MJ_CLEANUP] = dispatch;
	dispatches[IRP_MJ_CLOSE] = dispatch;
	dispatches[IRP_MJ_DEVICE_CONTROL] = dispatch;
	if ((status = NdisMRegisterDevice(wrapper, &name, &link, dispatches, &device, &control)))
		bad("the device", status);
	if ((status = register_protocol())) {
		bad("the protocol", status);
		return STATUS_SUCCESS;
	}
	NdisIMAssociateMiniport(miniport_driver, protocol);
	return STATUS_SUCCESS;
}
