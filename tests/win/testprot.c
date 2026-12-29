// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver that binds to network adapters, with three protocols: one for NDIS 6,
 * one for NDIS 5, and one of the kind that opens adapters by name and gets the
 * start of each frame.  It does what protocol.c tells it.
 */
#include <ntifs.h>
#include <stdio.h>
#define NDIS_SUPPORT_NDIS6 1
#include "types.h"	/* of wfpcompat */
#include "ndis.h"
#include "testprot.h"

#define TAG 'prsl'
#define MAX_FRAMES 6000
#define MAX_KEPT 500

NTSYSAPI NTSTATUS NTAPI ZwClose(HANDLE);

#ifndef NDIS_OOB_DATA_FROM_PACKET
#define NDIS_OOB_DATA_FROM_PACKET(p) ((NDIS_PACKET_OOB_DATA *)((char *)(p) + (p)->Private.NdisPacketOobOffset))
#define NDIS_GET_PACKET_STATUS(p) (NDIS_OOB_DATA_FROM_PACKET(p)->Status)
#define NDIS_SET_PACKET_STATUS(p, s) (NDIS_OOB_DATA_FROM_PACKET(p)->Status = (s))
#define NDIS_GET_PACKET_HEADER_SIZE(p) (NDIS_OOB_DATA_FROM_PACKET(p)->HeaderSize)
#endif
#ifndef NDIS_STATUS_NOT_ACCEPTED
#define NDIS_STATUS_NOT_ACCEPTED ((NDIS_STATUS)0x00010003)
#endif

struct frame {
	LIST_ENTRY entry;
	struct frame_info info;
};

struct adapter {
	struct binding_info info;
	NDIS_HANDLE handle, bind_context;
	NDIS_STRING name;
	KEVENT done;
	NDIS_STATUS status;
	NDIS_MEDIUM media[2];
	UINT selected;
	BOOLEAN closed;
	ULONG mode;
	LIST_ENTRY frames;
	NET_BUFFER_LIST *lists;
	NDIS_PACKET *packets[MAX_KEPT];
	ULONG packet_count, list_count, frame_count;
	/* a request from the program */
	NDIS_OID_REQUEST oid_request;
	NDIS_REQUEST request;
	/* the frame that is being asked for */
	NDIS_PACKET *transfer;
	NDIS_BUFFER *transfer_buffer;
	struct frame *transfer_frame;
	NDIS_HANDLE work;
};

/* frames that are being sent */
struct sending {
	LONG pending;
	KEVENT done;
	ULONG completed, failed;
	NDIS_STATUS status;
};

struct packet_context {
	struct sending *sending;
	void *data;
};

static DEVICE_OBJECT *device;
static DRIVER_OBJECT *this_driver;
static UNICODE_STRING device_name, link_name;
static NDIS_HANDLE handle6, handle5, handle4;
static NDIS_GENERIC_OBJECT *object;	/* for the pools */
static NDIS_HANDLE list_pool, buffer_pool, packet_pool, descriptor_pool;
static KSPIN_LOCK lock;
static struct adapter adapters[MAX_BINDINGS];
static struct driver_state state;
static BOOLEAN entry_done, pend_bind, pend_unbind;

static void bad(const char *text, ULONG value)
{
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	if (!state.bad++)
		_snprintf(state.bad_text, sizeof(state.bad_text) - 1, "%s (%#lx)", text, value);
	KeReleaseSpinLock(&lock, irql);
}

static void *allocate(SIZE_T size)
{
	void *ret = ExAllocatePoolWithTag(NonPagedPool, size, TAG);

	if (ret)
		RtlZeroMemory(ret, size);
	return ret;
}

static void copy_name(WCHAR *dst, ULONG size, const UNICODE_STRING *src)
{
	ULONG length = src->Length < size ? src->Length : size - sizeof(WCHAR);

	RtlZeroMemory(dst, size);
	RtlCopyMemory(dst, src->Buffer, length);
}

static void wait(KEVENT *event, const char *what)
{
	LARGE_INTEGER timeout;

	timeout.QuadPart = -100000000;	/* 10 s */
	if (KeWaitForSingleObject(event, Executive, KernelMode, FALSE, &timeout))
		bad(what, 0);
}

/* --- frames that arrive --- */

static struct frame *new_frame(struct adapter *a, ULONG length)
{
	struct frame *frame;

	if (a->closed || !a->info.used)
		bad("frame for an adapter that is closed", length);
	if (length < 14 || length > 65550)
		bad("strange length", length);
	if (!(frame = allocate(sizeof(*frame))))
		return NULL;
	frame->info.length = length;
	return frame;
}

static void add_frame(struct adapter *a, struct frame *frame)
{
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	state.received[a->info.protocol]++;
	if (a->frame_count < MAX_FRAMES) {
		InsertTailList(&a->frames, &frame->entry);
		a->frame_count++;
		frame = NULL;
	} else {
		state.dropped++;
	}
	KeReleaseSpinLock(&lock, irql);
	if (frame)
		ExFreePoolWithTag(frame, TAG);
}

static void NTAPI receive6(NDIS_HANDLE context, NET_BUFFER_LIST *lists, NDIS_PORT_NUMBER port, ULONG count, ULONG flags)
{
	struct adapter *a = context;
	NET_BUFFER_LIST *list, *next, *give_back = NULL, **last = &give_back;
	BOOLEAN at_dispatch = KeGetCurrentIrql() == DISPATCH_LEVEL;
	ULONG found = 0;
	KIRQL irql;

	if (at_dispatch != !!(flags & NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL))
		bad("wrong IRQL for frames", flags);
	if (port)
		bad("wrong port", port);
	for (list = lists; list; list = next) {
		NET_BUFFER *nb = NET_BUFFER_LIST_FIRST_NB(list);
		ULONG length = NET_BUFFER_DATA_LENGTH(nb);
		struct frame *frame;

		found++;
		next = NET_BUFFER_LIST_NEXT_NBL(list);
		if (NET_BUFFER_NEXT_NB(nb))
			bad("more than one frame in a list", 0);
		if ((frame = new_frame(a, length))) {
			ULONG size = min(length, sizeof(frame->info.data));
			void *data = NdisGetDataBuffer(nb, size, frame->info.data, 1, 0);
			MDL *mdl;

			if (!data)
				bad("no data", length);
			else if (data != frame->info.data)
				RtlCopyMemory(frame->info.data, data, size);
			for (mdl = NET_BUFFER_CURRENT_MDL(nb); mdl; mdl = mdl->Next)
				frame->info.parts++;
			frame->info.flags = list->NblFlags;
			frame->info.loopback = !!(list->NblFlags & NDIS_NBL_FLAGS_IS_LOOPBACK_PACKET);
			frame->info.type = PtrToUlong(NET_BUFFER_LIST_INFO(list, NetBufferListFrameType));
			add_frame(a, frame);
		}
		if (flags & NDIS_RECEIVE_FLAGS_RESOURCES)
			continue;
		KeAcquireSpinLock(&lock, &irql);
		if ((a->mode & MODE_KEEP) && a->list_count < MAX_KEPT) {
			NET_BUFFER_LIST_NEXT_NBL(list) = a->lists;
			a->lists = list;
			a->list_count++;
			state.kept++;
		} else {
			NET_BUFFER_LIST_NEXT_NBL(list) = NULL;
			*last = list;
			last = &NET_BUFFER_LIST_NEXT_NBL(list);
		}
		KeReleaseSpinLock(&lock, irql);
	}
	if (found != count)
		bad("wrong number of lists", count);
	if (give_back)
		NdisReturnNetBufferLists(a->handle, give_back, at_dispatch ? NDIS_RETURN_FLAGS_DISPATCH_LEVEL : 0);
}

static INT NTAPI receive_packet(NDIS_HANDLE context, NDIS_PACKET *packet)
{
	struct adapter *a = context;
	NDIS_BUFFER *buffer;
	UINT first, total, done = 0;
	struct frame *frame;
	INT ret = 0;
	void *data;
	KIRQL irql;

	if (KeGetCurrentIrql() != DISPATCH_LEVEL)
		bad("wrong IRQL for a packet", KeGetCurrentIrql());
	NdisGetFirstBufferFromPacketSafe(packet, &buffer, &data, &first, &total, NormalPagePriority);
	if ((frame = new_frame(a, total))) {
		frame->info.header = NDIS_GET_PACKET_HEADER_SIZE(packet);
		frame->info.flags = packet->Private.Flags;
		frame->info.loopback = !!(packet->Private.Flags & NDIS_FLAGS_IS_LOOPBACK_PACKET);
		for (; buffer; buffer = buffer->Next) {
			UINT length;

			NdisQueryBufferSafe(buffer, &data, &length, NormalPagePriority);
			if (!frame->info.parts++ && length != first)
				bad("wrong length of the first buffer", first);
			if (done < sizeof(frame->info.data))
				RtlCopyMemory(frame->info.data + done, data, min(length, sizeof(frame->info.data) - done));
			done += length;
		}
		if (done != total)
			bad("wrong length of a packet", done);
		add_frame(a, frame);
	}
	if (NDIS_GET_PACKET_STATUS(packet) == NDIS_STATUS_RESOURCES)
		return 0;
	KeAcquireSpinLock(&lock, &irql);
	if ((a->mode & MODE_KEEP) && a->packet_count < MAX_KEPT) {
		a->packets[a->packet_count++] = packet;
		state.kept++;
		ret = 1;
	}
	KeReleaseSpinLock(&lock, irql);
	return ret;
}

static NDIS_STATUS NTAPI receive_unused(NDIS_HANDLE context, NDIS_HANDLE mac, void *header, UINT header_size,
					void *data, UINT size, UINT total)
{
	bad("wrong function for a frame", total);
	return NDIS_STATUS_NOT_ACCEPTED;
}

static void NTAPI transfer_complete(NDIS_HANDLE context, NDIS_PACKET *packet, NDIS_STATUS status, UINT size)
{
	struct adapter *a = context;
	struct frame *frame = a->transfer_frame;

	a->transfer_frame = NULL;
	if (status || size + 18 != frame->info.length)
		bad("wrong size of transferred data", size);
	InterlockedIncrement((LONG *)&state.transferred);
	add_frame(a, frame);
}

static NDIS_STATUS NTAPI receive4(NDIS_HANDLE context, NDIS_HANDLE mac, void *header, UINT header_size,
				  void *data, UINT size, UINT total)
{
	struct adapter *a = context;
	struct frame *frame;
	NDIS_STATUS status;
	UINT done = 0;

	if (KeGetCurrentIrql() != DISPATCH_LEVEL)
		bad("wrong IRQL for data", KeGetCurrentIrql());
	if (header_size != 14)
		bad("wrong size of a header", header_size);
	if (size > total)
		bad("too much data", size);
	if (!(frame = new_frame(a, total + header_size)))
		return NDIS_STATUS_NOT_ACCEPTED;
	frame->info.header = header_size;
	RtlCopyMemory(frame->info.data, header, header_size);
	if (!(a->mode & MODE_TRANSFER) || total <= 4 || total + header_size > sizeof(frame->info.data)) {
		/* that is where the rest is on Ethernet adapters if there is any */
		RtlCopyMemory(frame->info.data + header_size, data, min(size, sizeof(frame->info.data) - header_size));
		frame->info.parts = size == total;
		add_frame(a, frame);
		return NDIS_STATUS_SUCCESS;
	}
	RtlCopyMemory(frame->info.data + header_size, data, 4);
	a->transfer_frame = frame;
	/* a packet and a buffer of ours, for all but these four bytes */
	if (a->transfer_buffer)
		NdisFreeBuffer(a->transfer_buffer);
	NdisAllocateBuffer(&status, &a->transfer_buffer, descriptor_pool, frame->info.data + header_size + 4, total - 4);
	if (status)
		bad("no buffer", status);
	a->transfer->Private.Head = a->transfer->Private.Tail = a->transfer_buffer;
	a->transfer->Private.ValidCounts = FALSE;
	frame->info.parts = 2;
	NdisTransferData(&status, a->handle, mac, 4, total - 4, a->transfer, &done);
	if (status != NDIS_STATUS_PENDING)
		transfer_complete(a, a->transfer, status, done);
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI receive_complete(NDIS_HANDLE context)
{
	InterlockedIncrement((LONG *)&state.receive_complete);
}

static void give_back(struct adapter *a)
{
	NET_BUFFER_LIST *lists;
	ULONG count;
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	lists = a->lists;
	count = a->packet_count;
	a->lists = NULL;
	a->list_count = a->packet_count = a->mode = 0;
	KeReleaseSpinLock(&lock, irql);
	if (lists)
		NdisReturnNetBufferLists(a->handle, lists, 0);
	if (count)
		NdisReturnPackets(a->packets, count);
}

/* --- adapters --- */

static struct adapter *add_adapter(ULONG protocol, const UNICODE_STRING *name)
{
	struct adapter *a = NULL;
	NDIS_STATUS status;
	KIRQL irql;
	ULONG i;

	KeAcquireSpinLock(&lock, &irql);
	for (i = 0; i < MAX_BINDINGS && !a; i++) {
		if (adapters[i].info.used)
			continue;
		a = &adapters[i];
		RtlZeroMemory(a, sizeof(*a));
		a->info.used = TRUE;
	}
	KeReleaseSpinLock(&lock, irql);
	if (!a) {
		bad("too many adapters", protocol);
		return NULL;
	}
	a->info.protocol = protocol;
	copy_name(a->info.name, sizeof(a->info.name), name);
	RtlInitUnicodeString(&a->name, a->info.name);
	InitializeListHead(&a->frames);
	KeInitializeEvent(&a->done, SynchronizationEvent, FALSE);
	NdisAllocatePacket(&status, &a->transfer, packet_pool);
	/* not the first one, to see that the index is that of this array */
	a->media[0] = NdisMedium802_5;
	a->media[1] = NdisMedium802_3;
	a->selected = ~0u;
	return a;
}

static void remove_adapter(struct adapter *a)
{
	LIST_ENTRY *entry;

	if (a->transfer_buffer)
		NdisFreeBuffer(a->transfer_buffer);
	if (a->transfer) {
		a->transfer->Private.Head = a->transfer->Private.Tail = NULL;
		NdisFreePacket(a->transfer);
	}
	while (!IsListEmpty(&a->frames)) {
		entry = RemoveHeadList(&a->frames);
		ExFreePoolWithTag(CONTAINING_RECORD(entry, struct frame, entry), TAG);
	}
	if (a->work)
		NdisFreeIoWorkItem(a->work);
	a->info.used = FALSE;
}

static void NTAPI open_complete6(NDIS_HANDLE context, NDIS_STATUS status)
{
	struct adapter *a = context;

	a->status = status;
	KeSetEvent(&a->done, 0, FALSE);
}

static void NTAPI open_complete5(NDIS_HANDLE context, NDIS_STATUS status, NDIS_STATUS error)
{
	open_complete6(context, status);
}

static void NTAPI close_complete6(NDIS_HANDLE context)
{
	struct adapter *a = context;

	a->closed = TRUE;
	KeSetEvent(&a->done, 0, FALSE);
}

static void NTAPI close_complete5(NDIS_HANDLE context, NDIS_STATUS status)
{
	if (status)
		bad("closing an adapter failed", status);
	close_complete6(context);
}

static NDIS_STATUS open_adapter(struct adapter *a)
{
	static NET_FRAME_TYPE types[] = { TYPE_TEST, NDIS_ETH_TYPE_IPV4, NDIS_ETH_TYPE_802_1Q };
	NDIS_STATUS status, error;

	if (a->info.protocol == PROT_NDIS6) {
		NDIS_OPEN_PARAMETERS params;

		RtlZeroMemory(&params, sizeof(params));
		params.Header.Type = NDIS_OBJECT_TYPE_OPEN_PARAMETERS;
		params.Header.Revision = NDIS_OPEN_PARAMETERS_REVISION_1;
		params.Header.Size = NDIS_SIZEOF_OPEN_PARAMETERS_REVISION_1;
		params.AdapterName = &a->name;
		params.MediumArray = a->media;
		params.MediumArraySize = 2;
		params.SelectedMediumIndex = &a->selected;
		params.FrameTypeArray = types;
		params.FrameTypeArraySize = sizeof(types) / sizeof(types[0]);
		status = NdisOpenAdapterEx(handle6, a, &params, a->bind_context, &a->handle);
	} else {
		NdisOpenAdapter(&status, &error, &a->handle, &a->selected, a->media, 2,
				a->info.protocol == PROT_NDIS5 ? handle5 : handle4, a, &a->name, 0, NULL);
	}
	if (status == NDIS_STATUS_PENDING) {
		wait(&a->done, "opening an adapter takes too long");
		status = a->status;
	}
	a->info.status = status;
	a->info.selected_medium = a->selected;
	a->info.open = !status;
	if (!status)
		state.opens[a->info.protocol]++;
	return status;
}

static void close_adapter(struct adapter *a)
{
	NDIS_STATUS status;

	if (!a->info.open)
		return;
	give_back(a);
	a->info.open = FALSE;
	if (a->info.protocol == PROT_NDIS6)
		status = NdisCloseAdapterEx(a->handle);
	else
		NdisCloseAdapter(&status, a->handle);
	if (status == NDIS_STATUS_PENDING)
		wait(&a->done, "closing an adapter takes too long");
	else if (status)
		bad("closing an adapter failed", status);
	a->closed = TRUE;
}

static void NTAPI bind_later(void *context, NDIS_HANDLE work)
{
	struct adapter *a = context;
	NDIS_HANDLE bind_context = a->bind_context;
	ULONG protocol = a->info.protocol;
	NDIS_STATUS status;

	NdisMSleep(100000);
	if ((status = open_adapter(a)))
		remove_adapter(a);
	if (protocol == PROT_NDIS6)
		NdisCompleteBindAdapterEx(bind_context, status);
	else
		NdisCompleteBindAdapter(bind_context, status, 0);
}

static void NTAPI unbind_later(void *context, NDIS_HANDLE work)
{
	struct adapter *a = context;
	NDIS_HANDLE bind_context = a->bind_context;
	ULONG protocol = a->info.protocol;

	NdisMSleep(100000);
	close_adapter(a);
	remove_adapter(a);
	if (protocol == PROT_NDIS6)
		NdisCompleteUnbindAdapterEx(bind_context);
	else
		NdisCompleteUnbindAdapter(bind_context, NDIS_STATUS_SUCCESS);
}

/* every other time the driver takes its time */
static BOOLEAN do_later(struct adapter *a, BOOLEAN *pend, NDIS_IO_WORKITEM_ROUTINE func)
{
	*pend = !*pend;
	if (*pend)
		return FALSE;
	if (a->work)
		NdisFreeIoWorkItem(a->work);
	if (!(a->work = NdisAllocateIoWorkItem(a->info.protocol == PROT_NDIS6 ? handle6 : handle5)))
		return FALSE;
	NdisQueueIoWorkItem(a->work, func, a);
	return TRUE;
}

static ULONG refuse;

static NDIS_STATUS NTAPI bind6(NDIS_HANDLE protocol_context, NDIS_HANDLE bind_context, NDIS_BIND_PARAMETERS *params)
{
	struct adapter *a;
	NDIS_STATUS status;
	NDIS_STRING name;

	InterlockedIncrement((LONG *)&state.binds[PROT_NDIS6]);
	if (protocol_context != &state)
		bad("wrong context for binding", 0);
	if (params->Header.Type != NDIS_OBJECT_TYPE_BIND_PARAMETERS)
		bad("wrong type of parameters for binding", params->Header.Type);
	if (!params->PowerManagementCapabilities ||
	    params->PowerManagementCapabilities->WakeUpCapabilities.MinPatternWakeUp != NdisDeviceStateUnspecified)
		bad("the adapter can wake up the computer", !!params->PowerManagementCapabilities);
	if (params->Header.Revision > 1 &&
	    (!params->PowerManagementCapabilitiesEx ||
	     params->PowerManagementCapabilitiesEx->Header.Size < NDIS_SIZEOF_NDIS_PM_CAPABILITIES_REVISION_1))
		bad("no power management capabilities", params->Header.Revision);
	if (refuse) {
		InterlockedIncrement((LONG *)&state.refused);
		return NDIS_STATUS_FAILURE;
	}
	if (!(a = add_adapter(PROT_NDIS6, params->AdapterName)))
		return NDIS_STATUS_RESOURCES;
	a->bind_context = bind_context;
	a->info.index = params->BoundIfIndex;
	a->info.luid_index = params->BoundIfNetluid.Info.NetLuidIndex;
	a->info.luid_type = params->BoundIfNetluid.Info.IfType;
	a->info.mtu = params->MtuSize;
	a->info.medium = params->MediaType;
	a->info.physical = params->PhysicalMediumType;
	a->info.connected = params->MediaConnectState;
	a->info.filters = params->SupportedPacketFilters;
	a->info.max_multicast = params->MaxMulticastListSize;
	a->info.mac_options = params->MacOptions;
	a->info.mac_length = params->MacAddressLength;
	a->info.type = params->IfType;
	a->info.connector = params->IfConnectorPresent;
	a->info.xmit_speed = params->XmitLinkSpeed;
	RtlCopyMemory(a->info.mac, params->CurrentMacAddress, sizeof(a->info.mac));
	copy_name(a->info.section, sizeof(a->info.section), params->ProtocolSection);
	copy_name(a->info.bound_name, sizeof(a->info.bound_name), params->BoundAdapterName);
	if (!(status = NdisQueryBindInstanceName(&name, bind_context))) {
		copy_name(a->info.instance, sizeof(a->info.instance), &name);
		NdisFreeMemory(name.Buffer, 0, 0);
	} else {
		bad("the adapter has no description", status);
	}
	if (do_later(a, &pend_bind, bind_later))
		return NDIS_STATUS_PENDING;
	if ((status = open_adapter(a)))
		remove_adapter(a);
	return status;
}

static void NTAPI bind5(NDIS_STATUS *status, NDIS_HANDLE bind_context, NDIS_STRING *name, void *specific1, void *specific2)
{
	struct adapter *a;

	InterlockedIncrement((LONG *)&state.binds[PROT_NDIS5]);
	if (!(a = add_adapter(PROT_NDIS5, name))) {
		*status = NDIS_STATUS_RESOURCES;
		return;
	}
	a->bind_context = bind_context;
	copy_name(a->info.section, sizeof(a->info.section), specific1);
	if (do_later(a, &pend_bind, bind_later)) {
		*status = NDIS_STATUS_PENDING;
		return;
	}
	if ((*status = open_adapter(a)))
		remove_adapter(a);
}

static NDIS_STATUS NTAPI unbind6(NDIS_HANDLE unbind_context, NDIS_HANDLE context)
{
	struct adapter *a = context;

	InterlockedIncrement((LONG *)&state.unbinds[a->info.protocol]);
	if (!a->info.open)
		bad("unbinding an adapter that isn't open", 0);
	a->bind_context = unbind_context;
	if (do_later(a, &pend_unbind, unbind_later))
		return NDIS_STATUS_PENDING;
	close_adapter(a);
	remove_adapter(a);
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI unbind5(NDIS_STATUS *status, NDIS_HANDLE context, NDIS_HANDLE unbind_context)
{
	*status = unbind6(unbind_context, context);
}

/* --- news --- */

static NDIS_STATUS count_event(struct adapter *a, NET_PNP_EVENT *event)
{
	UCHAR *data = event->Buffer;

	switch (event->NetEvent) {
	case NetEventPause:
		InterlockedIncrement((LONG *)&state.pauses);
		break;
	case NetEventRestart:
		InterlockedIncrement((LONG *)&state.restarts);
		break;
	case NetEventBindsComplete:
		if (a)
			bad("the end of binding is for all adapters", 0);
		InterlockedIncrement((LONG *)&state.binds_complete);
		break;
	case NetEventSetPower:
	case NetEventQueryPower:
		InterlockedIncrement((LONG *)&state.power_events);
		break;
	case NetEventReconfigure:
		if (!a || a->info.index)	/* only NDIS 6 has told it */
			state.reconfig_index = a ? a->info.index : 0;
		state.reconfig_size = event->BufferLength;
		RtlZeroMemory(state.reconfig_data, sizeof(state.reconfig_data));
		if (data)
			RtlCopyMemory(state.reconfig_data, data, min(event->BufferLength, sizeof(state.reconfig_data)));
		InterlockedIncrement((LONG *)&state.reconfigured);
		if (data && event->BufferLength && data[0] == 0xff)
			return NDIS_STATUS_INVALID_DATA;
		break;
	default:
		InterlockedIncrement((LONG *)&state.other_events);
		break;
	}
	return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS NTAPI event6(NDIS_HANDLE context, NET_PNP_EVENT_NOTIFICATION *notification)
{
	NET_PNP_EVENT *event = &notification->NetPnPEvent;

	if (notification->Header.Type != NDIS_OBJECT_TYPE_DEFAULT)
		bad("wrong type of an event", notification->Header.Type);
	if (event->NetEvent == NetEventRestart && event->Buffer) {
		NDIS_PROTOCOL_RESTART_PARAMETERS *params = event->Buffer;
		struct adapter *a = context;

		if (params->Header.Type != NDIS_OBJECT_TYPE_PROTOCOL_RESTART_PARAMETERS)
			bad("wrong parameters for restarting", params->Header.Type);
		if (params->BoundIfIndex != a->info.index)
			bad("wrong interface is restarted", params->BoundIfIndex);
	}
	return count_event(context, event);
}

static NDIS_STATUS NTAPI event5(NDIS_HANDLE context, NET_PNP_EVENT *event)
{
	return count_event(context, event);
}

static void NTAPI status6(NDIS_HANDLE context, NDIS_STATUS_INDICATION *indication)
{
	NDIS_LINK_STATE *link = indication->StatusBuffer;

	if (indication->Header.Type != NDIS_OBJECT_TYPE_STATUS_INDICATION)
		bad("wrong type of an indication", indication->Header.Type);
	if (indication->StatusCode != NDIS_STATUS_LINK_STATE)
		return;
	if (indication->StatusBufferSize < sizeof(*link)) {
		bad("wrong size of an indication", indication->StatusBufferSize);
		return;
	}
	state.last_connect_state = link->MediaConnectState;
	state.last_speed = link->XmitLinkSpeed;
	InterlockedIncrement((LONG *)(link->MediaConnectState == MediaConnectStateConnected ?
				      &state.connects[PROT_NDIS6] : &state.disconnects[PROT_NDIS6]));
}

static void NTAPI status5(NDIS_HANDLE context, NDIS_STATUS status, void *data, UINT size)
{
	struct adapter *a = context;

	if (status == NDIS_STATUS_MEDIA_CONNECT)
		InterlockedIncrement((LONG *)&state.connects[a->info.protocol]);
	else if (status == NDIS_STATUS_MEDIA_DISCONNECT)
		InterlockedIncrement((LONG *)&state.disconnects[a->info.protocol]);
}

static void NTAPI status_complete5(NDIS_HANDLE context)
{
	InterlockedIncrement((LONG *)&state.status_complete);
}

/* --- requests --- */

static void NTAPI oid_complete6(NDIS_HANDLE context, NDIS_OID_REQUEST *request, NDIS_STATUS status)
{
	struct adapter *a = context;

	if (request != &a->oid_request)
		bad("wrong request completed", 0);
	open_complete6(a, status);
}

static void NTAPI oid_complete5(NDIS_HANDLE context, NDIS_REQUEST *request, NDIS_STATUS status)
{
	struct adapter *a = context;

	if (request != &a->request)
		bad("wrong request completed", 0);
	open_complete6(a, status);
}

static void NTAPI reset_complete(NDIS_HANDLE context, NDIS_STATUS status)
{
	open_complete6(context, status);
}

static void send_oid(struct adapter *a, struct oid_request *req)
{
	NDIS_STATUS status;

	if (a->info.protocol == PROT_NDIS6) {
		NDIS_OID_REQUEST *request = &a->oid_request;

		RtlZeroMemory(request, sizeof(*request));
		request->Header.Type = NDIS_OBJECT_TYPE_OID_REQUEST;
		request->Header.Revision = NDIS_OID_REQUEST_REVISION_1;
		request->Header.Size = NDIS_SIZEOF_OID_REQUEST_REVISION_1;
		request->RequestType = req->set ? NdisRequestSetInformation : NdisRequestQueryInformation;
		if (req->set) {
			request->DATA.SET_INFORMATION.Oid = req->oid;
			request->DATA.SET_INFORMATION.InformationBuffer = req->data;
			request->DATA.SET_INFORMATION.InformationBufferLength = req->length;
		} else {
			request->DATA.QUERY_INFORMATION.Oid = req->oid;
			request->DATA.QUERY_INFORMATION.InformationBuffer = req->data;
			request->DATA.QUERY_INFORMATION.InformationBufferLength = req->length;
		}
		status = NdisOidRequest(a->handle, request);
		if (status == NDIS_STATUS_PENDING) {
			wait(&a->done, "a request takes too long");
			status = a->status;
		}
		req->done = req->set ? request->DATA.SET_INFORMATION.BytesRead : request->DATA.QUERY_INFORMATION.BytesWritten;
		req->needed = req->set ? request->DATA.SET_INFORMATION.BytesNeeded : request->DATA.QUERY_INFORMATION.BytesNeeded;
	} else {
		NDIS_REQUEST *request = &a->request;

		RtlZeroMemory(request, sizeof(*request));
		request->RequestType = req->set ? NdisRequestSetInformation : NdisRequestQueryInformation;
		request->DATA.QUERY_INFORMATION.Oid = req->oid;
		request->DATA.QUERY_INFORMATION.InformationBuffer = req->data;
		request->DATA.QUERY_INFORMATION.InformationBufferLength = req->length;
		NdisRequest(&status, a->handle, request);
		if (status == NDIS_STATUS_PENDING) {
			wait(&a->done, "a request takes too long");
			status = a->status;
		}
		req->done = request->DATA.QUERY_INFORMATION.BytesWritten;
		req->needed = request->DATA.QUERY_INFORMATION.BytesNeeded;
	}
	req->status = status;
}

/* --- sending --- */

#define FRONT 24	/* bytes in front of the data in the first buffer, for lists */

static void sent(struct sending *sending, NDIS_STATUS status, ULONG count)
{
	KIRQL irql;
	BOOLEAN last;

	KeAcquireSpinLock(&lock, &irql);
	sending->completed += count;
	if (status) {
		sending->failed += count;
		sending->status = status;
	}
	last = !(sending->pending -= count);
	KeReleaseSpinLock(&lock, irql);
	if (last)
		KeSetEvent(&sending->done, 0, FALSE);
}

static MDL *make_mdls(UCHAR *data, ULONG size, ULONG parts)
{
	MDL *first = NULL, **last = &first;
	ULONG i, piece;

	for (i = 0; i < parts; i++) {
		piece = i == parts - 1 ? size : size / (parts - i);
		*last = NdisAllocateMdl(object, data, piece);
		data += piece;
		size -= piece;
		if (!*last) {
			bad("no MDL", 0);
			break;
		}
		last = &(*last)->Next;
	}
	return first;
}

static void NTAPI send_complete6(NDIS_HANDLE context, NET_BUFFER_LIST *lists, ULONG flags)
{
	NET_BUFFER_LIST *next;

	for (; lists; lists = next) {
		struct sending *sending = lists->ProtocolReserved[0];
		NET_BUFFER *nb, *next_nb, *first = NET_BUFFER_LIST_FIRST_NB(lists);
		NDIS_STATUS status = NET_BUFFER_LIST_STATUS(lists);
		ULONG count = 0;

		next = NET_BUFFER_LIST_NEXT_NBL(lists);
		for (nb = first; nb; nb = next_nb) {
			UCHAR *data = nb->ProtocolReserved[0];
			MDL *mdl, *next_mdl;

			next_nb = NET_BUFFER_NEXT_NB(nb);
			if (NET_BUFFER_DATA_OFFSET(nb) != FRONT)
				bad("sending has changed the frame", NET_BUFFER_DATA_OFFSET(nb));
			for (mdl = NET_BUFFER_FIRST_MDL(nb); mdl; mdl = next_mdl) {
				next_mdl = mdl->Next;
				NdisFreeMdl(mdl);
			}
			ExFreePoolWithTag(data, TAG);
			if (nb != first)
				NdisFreeNetBuffer(nb);
			count++;
		}
		NET_BUFFER_NEXT_NB(first) = NULL;
		NdisFreeNetBufferList(lists);
		sent(sending, status, count);
	}
}

static void send6(struct adapter *a, struct send_request *req, struct sending *sending)
{
	NET_BUFFER_LIST *first = NULL, **last = &first;
	ULONG i, j, flags = 0;
	KIRQL irql = 0;

	for (i = 0; i < req->lists; i++) {
		NET_BUFFER_LIST *list = NULL;
		NET_BUFFER *nb = NULL, *next;

		for (j = 0; j < req->buffers; j++) {
			UCHAR *data = allocate(FRONT + req->length);
			MDL *mdl;

			RtlFillMemory(data, FRONT, 0xee);
			RtlCopyMemory(data + FRONT, req->data, req->length);
			if (req->lists * req->buffers > 1)
				data[FRONT + 14] = i * req->buffers + j;
			mdl = make_mdls(data, FRONT + req->length, req->parts);
			if (!list) {
				list = NdisAllocateNetBufferAndNetBufferList(list_pool, 0, 0, mdl, FRONT, req->length);
				nb = NET_BUFFER_LIST_FIRST_NB(list);
			} else {
				next = NdisAllocateNetBuffer(buffer_pool, mdl, FRONT, req->length);
				NET_BUFFER_NEXT_NB(nb) = next;
				nb = next;
			}
			nb->ProtocolReserved[0] = data;
		}
		list->SourceHandle = a->handle;
		list->ProtocolReserved[0] = sending;
		*last = list;
		last = &NET_BUFFER_LIST_NEXT_NBL(list);
	}
	if (req->flags & SEND_LOOPBACK)
		flags |= NDIS_SEND_FLAGS_CHECK_FOR_LOOPBACK;
	if (req->flags & SEND_AT_DISPATCH) {
		flags |= NDIS_SEND_FLAGS_DISPATCH_LEVEL;
		KeRaiseIrql(DISPATCH_LEVEL, &irql);
	}
	NdisSendNetBufferLists(a->handle, first, 0, flags);
	if (req->flags & SEND_AT_DISPATCH)
		KeLowerIrql(irql);
}

static void NTAPI send_complete5(NDIS_HANDLE context, NDIS_PACKET *packet, NDIS_STATUS status)
{
	struct packet_context *pc = (struct packet_context *)packet->ProtocolReserved;
	struct sending *sending = pc->sending;
	NDIS_BUFFER *buffer;

	ExFreePoolWithTag(pc->data, TAG);
	for (;;) {
		NdisUnchainBufferAtFront(packet, &buffer);
		if (!buffer)
			break;
		NdisFreeBuffer(buffer);
	}
	NdisFreePacket(packet);
	sent(sending, status, 1);
}

static void send5(struct adapter *a, struct send_request *req, struct sending *sending)
{
	NDIS_PACKET **packets = allocate(req->lists * sizeof(*packets));
	NDIS_STATUS status;
	KIRQL irql = 0;
	ULONG i, j;

	for (i = 0; i < req->lists; i++) {
		UCHAR *data = allocate(req->length);
		struct packet_context *pc;
		ULONG size = req->length, piece, pos = 0;

		RtlCopyMemory(data, req->data, req->length);
		if (req->lists > 1)
			data[14] = i;
		NdisAllocatePacket(&status, &packets[i], packet_pool);
		if (status)
			bad("no packet", status);
		pc = (struct packet_context *)packets[i]->ProtocolReserved;
		pc->sending = sending;
		pc->data = data;
		for (j = 0; j < req->parts; j++) {
			NDIS_BUFFER *buffer;

			piece = j == req->parts - 1 ? size : size / (req->parts - j);
			NdisAllocateBuffer(&status, &buffer, descriptor_pool, data + pos, piece);
			if (status)
				bad("no buffer", status);
			pos += piece;
			size -= piece;
			if (packets[i]->Private.Head)
				packets[i]->Private.Tail->Next = buffer;
			else
				packets[i]->Private.Head = buffer;
			packets[i]->Private.Tail = buffer;
			buffer->Next = NULL;
		}
		packets[i]->Private.ValidCounts = FALSE;
		if (!(req->flags & SEND_LOOPBACK))
			packets[i]->Private.Flags = NDIS_FLAGS_DONT_LOOPBACK;
	}
	if (req->flags & SEND_AT_DISPATCH)
		KeRaiseIrql(DISPATCH_LEVEL, &irql);
	if (req->flags & SEND_PACKETS) {
		NdisSendPackets(a->handle, packets, req->lists);
	} else {
		for (i = 0; i < req->lists; i++) {
			NdisSend(&status, a->handle, packets[i]);
			if (status != NDIS_STATUS_PENDING)
				send_complete5(a, packets[i], status);
		}
	}
	if (req->flags & SEND_AT_DISPATCH)
		KeLowerIrql(irql);
	ExFreePoolWithTag(packets, TAG);
}

static void send_frames(struct adapter *a, struct send_request *req)
{
	struct sending sending;

	RtlZeroMemory(&sending, sizeof(sending));
	KeInitializeEvent(&sending.done, NotificationEvent, FALSE);
	sending.pending = req->lists * req->buffers;
	if (a->info.protocol == PROT_NDIS6)
		send6(a, req, &sending);
	else
		send5(a, req, &sending);
	wait(&sending.done, "sending takes too long");
	req->status = sending.status;
	req->completed = sending.completed;
	req->failed = sending.failed;
}

/* --- functions that need no adapter --- */

#define CHECK(cond) do { \
	result->checks++; \
	if (!(cond)) { \
		result->failures++; \
		if (used < sizeof(result->report) - 200) \
			used += _snprintf(result->report + used, sizeof(result->report) - used - 1, \
					  "testprot.c:%d: %s\n", __LINE__, #cond); \
	} \
} while (0)

static void self_test(struct test_result *result)
{
	NDIS_HANDLE packets, buffers, config;
	NDIS_PACKET *packet, *second, *third;
	NDIS_BUFFER *buffer, *other, *part, *found;
	NDIS_CONFIGURATION_OBJECT config_object;
	NDIS_CONFIGURATION_PARAMETER *parameter;
	NDIS_STATUS status, error;
	NDIS_STRING name, adapter;
	NDIS_HANDLE handle;
	NDIS_MEDIUM medium = NdisMedium802_3;
	ULONG i;
	UINT index, first, total, offset, length, copied;
	ULONG used = 0;
	UCHAR *data;
	void *address;

	/* packets */
	NdisAllocatePacketPoolEx(&status, &packets, 2, 0, 40);
	CHECK(!status);
	CHECK(!NdisPacketPoolUsage(packets));
	NdisAllocatePacket(&status, &packet, packets);
	CHECK(!status && packet);
	CHECK(NdisPacketPoolUsage(packets) == 1);
	NdisAllocatePacket(&status, &second, packets);
	CHECK(!status && second);
	NdisAllocatePacket(&status, &third, packets);
	CHECK(status == NDIS_STATUS_RESOURCES);
	NdisFreePacket(second);
	NdisAllocatePacket(&status, &second, packets);
	CHECK(!status && second);
	CHECK(NdisGetPoolFromPacket(packet) == packets);
	CHECK(!packet->Private.Head);
	/* what drivers find in the structure themselves */
	CHECK(packet->Private.NdisPacketOobOffset >= FIELD_OFFSET(NDIS_PACKET, ProtocolReserved) + 40);
	CHECK(NdisPacketSize(40) >= packet->Private.NdisPacketOobOffset + sizeof(NDIS_PACKET_OOB_DATA));
	NDIS_SET_PACKET_STATUS(packet, NDIS_STATUS_RESOURCES);
	RtlFillMemory(packet->ProtocolReserved, 40, 0xaa);
	CHECK(NDIS_GET_PACKET_STATUS(packet) == NDIS_STATUS_RESOURCES);
	CHECK(NdisGetPoolFromPacket(packet) == packets);
	NdisSetPacketCancelId(packet, &packets);
	CHECK(NdisGetPacketCancelId(packet) == &packets);
	CHECK(NdisGeneratePartialCancelId() != NdisGeneratePartialCancelId());

	/* buffers */
	NdisAllocateBufferPool(&status, &buffers, 10);
	CHECK(!status);
	data = allocate(3 * PAGE_SIZE);
	for (i = 0; i < 3 * PAGE_SIZE; i++)
		data[i] = i * 7;
	NdisAllocateBuffer(&status, &buffer, buffers, data, 100);
	CHECK(!status && buffer);
	NdisAllocateBuffer(&status, &other, buffers, data + 200, 2 * PAGE_SIZE);
	CHECK(!status && other);
	NdisQueryBufferSafe(buffer, &address, &length, NormalPagePriority);
	CHECK(address == data && length == 100);
	NdisQueryBuffer(other, &address, &length);
	CHECK(address == data + 200 && length == 2 * PAGE_SIZE);
	CHECK(NdisBufferVirtualAddress(other) == data + 200 && NdisBufferLength(other) == 2 * PAGE_SIZE);
	NdisQueryBufferOffset(other, &offset, &length);
	CHECK(offset == ((ULONG_PTR)(data + 200) & (PAGE_SIZE - 1)) && length == 2 * PAGE_SIZE);
	CHECK(NDIS_BUFFER_TO_SPAN_PAGES(other) == ADDRESS_AND_SIZE_TO_SPAN_PAGES(data + 200, 2 * PAGE_SIZE));
	NdisGetBufferPhysicalArraySize(other, &length);
	CHECK(length == ADDRESS_AND_SIZE_TO_SPAN_PAGES(data + 200, 2 * PAGE_SIZE));
	NdisAdjustBufferLength(buffer, 60);
	CHECK(NdisBufferLength(buffer) == 60);
	NdisCopyBuffer(&status, &part, buffers, other, 50, 1000);
	CHECK(!status && NdisBufferVirtualAddress(part) == data + 250 && NdisBufferLength(part) == 1000);

	/* both */
	packet->Private.Head = buffer;
	buffer->Next = other;
	other->Next = part;
	part->Next = NULL;
	packet->Private.Tail = part;
	packet->Private.ValidCounts = FALSE;
	NdisGetFirstBufferFromPacket(packet, &found, &address, &first, &total);
	CHECK(address == data && first == 60 && total == 60 + 2 * PAGE_SIZE + 1000);
	NdisUnchainBufferAtBack(packet, &part);
	CHECK(part && NdisBufferLength(part) == 1000 && packet->Private.Tail == other && !other->Next);
	NdisGetFirstBufferFromPacket(packet, &found, &address, &first, &total);
	CHECK(total == 60 + 2 * PAGE_SIZE);
	/* from the first two to another one */
	NdisAdjustBufferLength(part, 500);
	RtlZeroMemory(data + 250, 500);
	second->Private.Head = second->Private.Tail = part;
	second->Private.ValidCounts = FALSE;
	NdisCopyFromPacketToPacket(second, 10, 1000, packet, 0, &copied);
	CHECK(copied == 490);
	CHECK(!data[250 + 9] && data[250 + 10 + 1] == 7 && data[250 + 10 + 59] == (UCHAR)(59 * 7));
	CHECK(data[250 + 10 + 60] == (UCHAR)(200 * 7));
	NdisCopyFromPacketToPacketSafe(second, 0, 5, packet, 58, &copied, NormalPagePriority);
	CHECK(copied == 5 && data[250] == (UCHAR)(58 * 7) && data[252] == (UCHAR)(200 * 7));
	NdisUnchainBufferAtFront(packet, &buffer);
	CHECK(buffer && NdisBufferLength(buffer) == 60 && packet->Private.Head == other);
	NdisFreeBuffer(buffer);
	NdisUnchainBufferAtBack(packet, &buffer);
	CHECK(buffer == other && !packet->Private.Head);
	NdisUnchainBufferAtBack(packet, &buffer);
	CHECK(!buffer);
	NdisFreeBuffer(other);
	NdisFreeBuffer(part);
	NdisFreeBufferPool(buffers);
	NdisFreePacket(second);
	NdisFreePacket(packet);
	CHECK(!NdisPacketPoolUsage(packets));
	NdisFreePacketPool(packets);
	ExFreePoolWithTag(data, TAG);

	/* the parameters of the driver */
	RtlZeroMemory(&config_object, sizeof(config_object));
	config_object.Header.Type = NDIS_OBJECT_TYPE_CONFIGURATION_OBJECT;
	config_object.Header.Revision = 1;
	config_object.Header.Size = sizeof(config_object);
	config_object.NdisHandle = handle6;
	status = NdisOpenConfigurationEx(&config_object, &config);
	CHECK(!status);
	if (!status) {
		RtlInitUnicodeString(&name, L"TestNumber");
		NdisReadConfiguration(&status, &parameter, config, &name, NdisParameterInteger);
		CHECK(!status && parameter->ParameterData.IntegerData == 4711);
		RtlInitUnicodeString(&name, L"TestNone");
		NdisReadConfiguration(&status, &parameter, config, &name, NdisParameterInteger);
		CHECK(status == NDIS_STATUS_FAILURE);
		NdisCloseConfiguration(config);
	}

	/* those of the protocol for an adapter */
	for (i = 0; i < MAX_BINDINGS; i++) {
		NDIS_CONFIGURATION_PARAMETER number;

		if (!adapters[i].info.open || adapters[i].info.protocol != PROT_NDIS5)
			continue;
		RtlInitUnicodeString(&name, adapters[i].info.section);
		NdisOpenProtocolConfiguration(&status, &config, &name);
		CHECK(!status);
		if (status)
			continue;
		RtlInitUnicodeString(&name, L"TestValue");
		number.ParameterType = NdisParameterInteger;
		number.ParameterData.IntegerData = 815 + i;
		NdisWriteConfiguration(&status, config, &name, &number);
		CHECK(!status);
		NdisReadConfiguration(&status, &parameter, config, &name, NdisParameterInteger);
		CHECK(!status && parameter->ParameterData.IntegerData == 815 + i);
		NdisCloseConfiguration(config);
	}

	/* adapters that aren't there */
	RtlInitUnicodeString(&adapter, L"\\Device\\{12345678-0000-0000-0000-000000000000}");
	NdisOpenAdapter(&status, &error, &handle, &index, &medium, 1, handle4, NULL, &adapter, 0, NULL);
	CHECK(status == NDIS_STATUS_ADAPTER_NOT_FOUND || status == NDIS_STATUS_OPEN_FAILED);
	CHECK(NdisGetVersion() >= 0x60014);
}

/* --- the program --- */

static NTSTATUS open_by_name(void *buffer, ULONG_PTR *info)
{
	ULONG which = *(ULONG *)buffer;
	struct adapter *a;
	NDIS_STATUS status;

	if (!(a = add_adapter(PROT_NDIS4, &adapters[which].name)))
		return STATUS_INSUFFICIENT_RESOURCES;
	if ((status = open_adapter(a))) {
		remove_adapter(a);
		return status;
	}
	*(ULONG *)buffer = a - adapters;
	*info = sizeof(ULONG);
	return STATUS_SUCCESS;
}

static void read_frame(struct adapter *a, struct frame_info *info)
{
	struct frame *frame = NULL;
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	if (!IsListEmpty(&a->frames)) {
		frame = CONTAINING_RECORD(RemoveHeadList(&a->frames), struct frame, entry);
		a->frame_count--;
	}
	KeReleaseSpinLock(&lock, irql);
	if (frame) {
		*info = frame->info;
		ExFreePoolWithTag(frame, TAG);
	} else {
		info->length = 0;
	}
}

static NTSTATUS NTAPI dispatch_create(DEVICE_OBJECT *dev, IRP *irp)
{
	irp->IoStatus.Status = STATUS_SUCCESS;
	irp->IoStatus.Information = 0;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI dispatch_ioctl(DEVICE_OBJECT *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG i, code = stack->Parameters.DeviceIoControl.IoControlCode;
	void *buffer = irp->AssociatedIrp.SystemBuffer;
	NTSTATUS status = STATUS_SUCCESS;
	struct adapter *a = NULL;
	ULONG_PTR info = 0;

	switch (code) {
	case IOCTL_PROT_OPEN:
	case IOCTL_PROT_CLOSE:
	case IOCTL_PROT_OID:
	case IOCTL_PROT_SEND:
	case IOCTL_PROT_READ:
	case IOCTL_PROT_MODE:
	case IOCTL_PROT_UNBIND:
		/* they all start with the number of the adapter */
		if (*(ULONG *)buffer < MAX_BINDINGS)
			a = &adapters[*(ULONG *)buffer];
		if (!a || !a->info.open) {
			status = STATUS_NO_SUCH_DEVICE;
			goto done;
		}
		break;
	}
	switch (code) {
	case IOCTL_PROT_SELF_TEST:
		RtlZeroMemory(buffer, info = sizeof(struct test_result));
		self_test(buffer);
		break;
	case IOCTL_PROT_BINDINGS:
		info = MAX_BINDINGS * sizeof(struct binding_info);
		for (i = 0; i < MAX_BINDINGS; i++)
			((struct binding_info *)buffer)[i] = adapters[i].info;
		break;
	case IOCTL_PROT_OPEN:
		status = open_by_name(buffer, &info);
		break;
	case IOCTL_PROT_CLOSE:
		close_adapter(a);
		remove_adapter(a);
		break;
	case IOCTL_PROT_OID:
		info = sizeof(struct oid_request);
		send_oid(a, buffer);
		break;
	case IOCTL_PROT_SEND:
		info = sizeof(struct send_request);
		send_frames(a, buffer);
		break;
	case IOCTL_PROT_READ:
		info = sizeof(struct frame_info);
		read_frame(a, buffer);
		break;
	case IOCTL_PROT_MODE:
		give_back(a);
		a->mode = ((struct mode_request *)buffer)->mode;
		break;
	case IOCTL_PROT_STATE:
		info = sizeof(state);
		*(struct driver_state *)buffer = state;
		break;
	case IOCTL_PROT_UNBIND:
		status = NdisUnbindAdapter(a->handle);
		break;
	case IOCTL_PROT_REFUSE:
		refuse = *(ULONG *)buffer;
		break;
	case IOCTL_PROT_REBIND:
		NdisReEnumerateProtocolBindings(handle6);
		break;
	default:
		status = STATUS_INVALID_DEVICE_REQUEST;
		break;
	}
done:
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = info;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

/* --- start and end --- */

static NTSTATUS register6(void)
{
	NDIS_PROTOCOL_DRIVER_CHARACTERISTICS chars;

	RtlZeroMemory(&chars, sizeof(chars));
	chars.Header.Type = NDIS_OBJECT_TYPE_PROTOCOL_DRIVER_CHARACTERISTICS;
	chars.Header.Revision = NDIS_PROTOCOL_DRIVER_CHARACTERISTICS_REVISION_1;
	chars.Header.Size = NDIS_SIZEOF_PROTOCOL_DRIVER_CHARACTERISTICS_REVISION_1;
	chars.MajorNdisVersion = 6;
	chars.MinorNdisVersion = 0;
	RtlInitUnicodeString(&chars.Name, L"LSWPROT");
	chars.BindAdapterHandlerEx = bind6;
	chars.UnbindAdapterHandlerEx = unbind6;
	chars.OpenAdapterCompleteHandlerEx = open_complete6;
	chars.CloseAdapterCompleteHandlerEx = close_complete6;
	chars.NetPnPEventHandler = event6;
	chars.OidRequestCompleteHandler = oid_complete6;
	chars.StatusHandlerEx = status6;
	chars.ReceiveNetBufferListsHandler = receive6;
	chars.SendNetBufferListsCompleteHandler = send_complete6;
	return NdisRegisterProtocolDriver(&state, &chars, &handle6);
}

static NTSTATUS register5(ULONG protocol, NDIS_HANDLE *handle)
{
	NDIS_PROTOCOL_CHARACTERISTICS chars;
	NDIS_STATUS status;

	RtlZeroMemory(&chars, sizeof(chars));
	chars.MajorNdisVersion = protocol == PROT_NDIS5 ? 5 : 4;
	chars.OpenAdapterCompleteHandler = open_complete5;
	chars.CloseAdapterCompleteHandler = close_complete5;
	chars.SendCompleteHandler = send_complete5;
	chars.TransferDataCompleteHandler = transfer_complete;
	chars.ResetCompleteHandler = reset_complete;
	chars.RequestCompleteHandler = oid_complete5;
	chars.ReceiveCompleteHandler = receive_complete;
	chars.StatusHandler = status5;
	chars.StatusCompleteHandler = status_complete5;
	if (protocol == PROT_NDIS5) {
		RtlInitUnicodeString(&chars.Name, L"LSWPROT5");
		chars.ReceiveHandler = receive_unused;
		chars.ReceivePacketHandler = receive_packet;
		chars.BindAdapterHandler = bind5;
		chars.UnbindAdapterHandler = unbind5;
		chars.PnPEventHandler = event5;
	} else {
		RtlInitUnicodeString(&chars.Name, L"LSWPROT4");
		chars.ReceiveHandler = receive4;
	}
	NdisRegisterProtocol(&status, handle, &chars, sizeof(chars));
	return status;
}

static void NTAPI reinitialize(DRIVER_OBJECT *driver, void *context, ULONG count)
{
	if (driver != this_driver || context != &entry_done)
		bad("wrong arguments for the reinitialization routine", count);
	if (!entry_done)
		state.reinit_early++;
	state.reinit_count = count;
	if (++state.reinit < 3)
		IoRegisterDriverReinitialization(driver, reinitialize, context);
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	NDIS_STATUS status;
	ULONG i;

	for (i = 0; i < MAX_BINDINGS; i++) {
		if (!adapters[i].info.used || adapters[i].info.protocol != PROT_NDIS4)
			continue;
		close_adapter(&adapters[i]);
		remove_adapter(&adapters[i]);
	}
	if (handle4)
		NdisDeregisterProtocol(&status, handle4);
	if (handle5)
		NdisDeregisterProtocol(&status, handle5);
	if (handle6)
		NdisDeregisterProtocolDriver(handle6);
	for (i = 0; i < MAX_BINDINGS; i++)
		if (adapters[i].info.used)
			DbgPrint("testprot: adapter %lu of protocol %lu is still bound\n", i, adapters[i].info.protocol);
	if (state.bad)
		DbgPrint("testprot: %s\n", state.bad_text);
	if (list_pool)
		NdisFreeNetBufferListPool(list_pool);
	if (buffer_pool)
		NdisFreeNetBufferPool(buffer_pool);
	if (packet_pool)
		NdisFreePacketPool(packet_pool);
	if (descriptor_pool)
		NdisFreeBufferPool(descriptor_pool);
	if (object)
		NdisFreeGenericObject(object);
	if (device) {
		IoDeleteSymbolicLink(&link_name);
		IoDeleteDevice(device);
	}
}

static NTSTATUS make_pools(void)
{
	NET_BUFFER_LIST_POOL_PARAMETERS lists;
	NET_BUFFER_POOL_PARAMETERS buffers;
	NDIS_STATUS status;

	if (!(object = NdisAllocateGenericObject(this_driver, TAG, sizeof(*object))))
		return STATUS_NO_MEMORY;
	RtlZeroMemory(&lists, sizeof(lists));
	lists.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
	lists.Header.Revision = 1;
	lists.Header.Size = sizeof(lists);
	lists.fAllocateNetBuffer = TRUE;
	lists.PoolTag = TAG;
	RtlZeroMemory(&buffers, sizeof(buffers));
	buffers.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
	buffers.Header.Revision = 1;
	buffers.Header.Size = sizeof(buffers);
	buffers.PoolTag = TAG;
	list_pool = NdisAllocateNetBufferListPool(object, &lists);
	buffer_pool = NdisAllocateNetBufferPool(object, &buffers);
	if (!list_pool || !buffer_pool)
		return STATUS_NO_MEMORY;
	NdisAllocatePacketPoolEx(&status, &packet_pool, 300, 300, sizeof(struct packet_context));
	if (!status)
		NdisAllocateBufferPool(&status, &descriptor_pool, 1000);
	return status;
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NTSTATUS status;

	this_driver = driver;
	driver->MajorFunction[IRP_MJ_CREATE] = dispatch_create;
	driver->MajorFunction[IRP_MJ_CLOSE] = dispatch_create;
	driver->MajorFunction[IRP_MJ_CLEANUP] = dispatch_create;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = dispatch_ioctl;
	driver->DriverUnload = unload;
	KeInitializeSpinLock(&lock);
	RtlInitUnicodeString(&device_name, L"\\Device\\" TESTPROT_NAME);
	RtlInitUnicodeString(&link_name, L"\\??\\" TESTPROT_NAME);
	if (!(status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device)))
		status = IoCreateSymbolicLink(&link_name, &device_name);
	if (!status)
		status = make_pools();
	/* adapters may be bound from here on */
	if (!status)
		status = register6();
	if (!status)
		status = register5(PROT_NDIS5, &handle5);
	if (!status)
		status = register5(PROT_NDIS4, &handle4);
	if (status) {
		unload(driver);
		return status;
	}
	IoRegisterDriverReinitialization(driver, reinitialize, &entry_done);
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	entry_done = TRUE;
	return STATUS_SUCCESS;
}
