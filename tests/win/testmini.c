// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver of a network adapter as they were before NDIS 6.  Behind the adapter is a network in which every address
 * answers ARP requests, pings and what is sent to UDP port 7, in upper case.  The driver takes the longest way
 * that is allowed whenever it can, and notes when it is called in a way that it shouldn't be.  See miniport.c.
 */
#include <ntifs.h>
#include <stdio.h>
#define NDIS_MINIPORT_DRIVER 1
#define NDIS51_MINIPORT 1
#include "types.h"	/* of wfpcompat */
#include "ndis.h"
#include "testmini.h"

#define TAG 'mrsl'
#define HEADER 14
#define RING 5		/* packets that it can hold */
#define AT_ONCE 8
#define RECEIVES 16
#define SPEED 1000000	/* 100 bit/s */

NTSYSAPI NTSTATUS NTAPI ZwClose(HANDLE);

struct frame {
	LIST_ENTRY entry;
	ULONG size;
	/* if the rest of it is asked for */
	NDIS_PACKET *transfer;
	ULONG offset, count;
	UCHAR data[1514];
};

struct receive {
	NDIS_PACKET *packet;
	NDIS_BUFFER *buffers[2];
	struct frame *frame;
};

struct request {
	BOOLEAN pending, set;
	NDIS_OID oid;
	void *buffer;
	ULONG size, *done, *needed;
};

struct adapter {
	NDIS_HANDLE handle, device;
	DEVICE_OBJECT *device_object;
	NDIS_SPIN_LOCK lock;
	NDIS_MINIPORT_TIMER timer, ticker;
	BOOLEAN armed, full, hang, resetting, connected, halting;
	LONG inside;
	void *owner;
	LIST_ENTRY sends;	/* packets to complete */
	LIST_ENTRY replies, transfers;
	NDIS_PACKET *refused;
	ULONG held, turn, receive_turn, transfer_turn, request_turn;
	NDIS_HANDLE packet_pool, buffer_pool;
	struct receive receives[RECEIVES];
	struct request request;
	UCHAR mac[6];
};

static const UCHAR peer_mac[6] = { 2, 0, 0, 0x4c, 0x53, 0x57 };
static NDIS_HANDLE wrapper;
static struct adapter *the_adapter;
static struct mini_state state;
static struct mini_end end;

static void bad(const char *text, ULONG value)
{
	if (InterlockedIncrement((LONG *)&state.bad) == 1)
		_snprintf(state.bad_text, sizeof(state.bad_text) - 1, "%s (%#lx)", text, value);
}

static void *allocate(SIZE_T size)
{
	void *ret = NULL;

	if (NdisAllocateMemoryWithTag(&ret, size, TAG))
		return NULL;
	NdisZeroMemory(ret, size);
	return ret;
}

static void release(void *ptr)
{
	NdisFreeMemory(ptr, 0, 0);
}

/* what all functions of the driver start and end with, except for those that may wait */
static void enter(struct adapter *a, const char *where)
{
	void *thread = PsGetCurrentThread();

	if (KeGetCurrentIrql() != DISPATCH_LEVEL)
		bad(where, KeGetCurrentIrql());
	if (state.mode == MODE_DESERIALIZED)
		return;
	if (InterlockedIncrement(&a->inside) > 1 && a->owner != thread)
		bad(where, 0xffff);
	a->owner = thread;
}

static void leave(struct adapter *a)
{
	if (state.mode != MODE_DESERIALIZED)
		InterlockedDecrement(&a->inside);
}

/* only drivers that can be called several times at once have to do this */
static void lock(struct adapter *a)
{
	if (state.mode == MODE_DESERIALIZED)
		NdisAcquireSpinLock(&a->lock);
}

static void unlock(struct adapter *a)
{
	if (state.mode == MODE_DESERIALIZED)
		NdisReleaseSpinLock(&a->lock);
}

static void arm(struct adapter *a)
{
	if (a->armed || a->halting)
		return;
	a->armed = TRUE;
	NdisMSetTimer(&a->timer, 1);
}

static BOOLEAN is_same(const void *a, const void *b, ULONG size)
{
	return RtlCompareMemory(a, b, size) == size;
}

/* --- the network --- */

static void swap(UCHAR *a, UCHAR *b, ULONG size)
{
	UCHAR byte;

	while (size--) {
		byte = *a;
		*a++ = *b;
		*b++ = byte;
	}
}

static BOOLEAN make_answer(UCHAR *data, ULONG size)
{
	ULONG type = data[12] << 8 | data[13], i;

	if (type == 0x806 && size >= 42 && data[21] == 1) {
		if (is_same(data + 28, data + 38, 4) || is_same(data + 28, "\0\0\0", 4))
			return FALSE;	/* somebody says or asks who has their own address */
		NdisMoveMemory(data, data + 6, 6);
		NdisMoveMemory(data + 6, peer_mac, 6);
		data[21] = 2;
		swap(data + 22, data + 32, 10);
		NdisMoveMemory(data + 22, peer_mac, 6);
		return TRUE;
	}
	if (type != 0x800 || size < 42 || data[14] != 0x45 || !is_same(data, peer_mac, 6))
		return FALSE;
	if (data[23] == 17 && !data[36] && data[37] == 7) {
		swap(data + 34, data + 36, 2);
		data[40] = data[41] = 0;	/* no checksum */
		for (i = 42; i < size; i++)
			if (data[i] >= 'a' && data[i] <= 'z')
				data[i] -= 'a' - 'A';
	} else if (data[23] == 1 && data[34] == 8) {
		i = data[36] + 8;
		data[34] = 0;
		data[36] = (UCHAR)i;
		if (i > 0xff && !++data[37])
			data[36]++;
	} else {
		return FALSE;
	}
	swap(data, data + 6, 6);
	swap(data + 26, data + 30, 4);
	return TRUE;
}

static void transmit(struct adapter *a, NDIS_PACKET *packet)
{
	UINT physical, count, total, size, sum = 0, first;
	struct frame *frame;
	NDIS_BUFFER *buffer;
	void *data;

	NdisQueryPacket(packet, &physical, &count, &buffer, &total);
	if (!physical || !count || !buffer || total < HEADER || total > sizeof(frame->data)) {
		bad("packet", total);
		return;
	}
	NdisGetFirstBufferFromPacketSafe(packet, &buffer, &data, &first, &size, NormalPagePriority);
	if (size != total || first < HEADER)
		bad("first buffer", first);
	state.sent++;
	if (!(frame = allocate(sizeof(*frame))))
		return;
	for (; buffer; NdisGetNextBuffer(buffer, &buffer)) {
		NdisQueryBufferSafe(buffer, &data, &size, NormalPagePriority);
		if (!data || sum + size > total) {
			bad("buffer", size);
			break;
		}
		NdisMoveMemory(frame->data + sum, data, size);
		sum += size;
	}
	if (sum != total)
		bad("size of the buffers", sum);
	if (!is_same(frame->data + 6, a->mac, 6))
		bad("source", frame->data[11]);
	/* the padding isn't part of the data */
	frame->size = total < 60 ? 60 : total;
	if (!make_answer(frame->data, total)) {
		state.other++;
		release(frame);
		return;
	}
	lock(a);
	InsertTailList(&a->replies, &frame->entry);
	arm(a);
	unlock(a);
}

/* --- sending --- */

static NDIS_PACKET *packet_from(LIST_ENTRY *entry)
{
	return CONTAINING_RECORD(entry, NDIS_PACKET, MiniportReserved);
}

static void hold(struct adapter *a, NDIS_PACKET *packet)
{
	lock(a);
	InsertTailList(&a->sends, (LIST_ENTRY *)packet->MiniportReserved);
	a->held++;
	state.sent_later++;
	arm(a);
	unlock(a);
}

static void complete_sends(struct adapter *a, NDIS_STATUS status)
{
	NDIS_PACKET *packet;

	for (;;) {
		packet = NULL;
		lock(a);
		if (!IsListEmpty(&a->sends)) {
			packet = packet_from(RemoveHeadList(&a->sends));
			a->held--;
		}
		unlock(a);
		if (!packet)
			return;
		NdisMSendComplete(a->handle, packet, status);
	}
}

static void check_refused(struct adapter *a, NDIS_PACKET *packet)
{
	/* it is given to the driver again before all others */
	if (a->refused && a->refused != packet)
		bad("order of packets", 0);
	if (a->full)
		bad("packet for a driver that has no place for it", 0);
	a->refused = NULL;
}

static void refuse(struct adapter *a, NDIS_PACKET *packet)
{
	a->refused = packet;
	a->full = TRUE;
	state.refused++;
	arm(a);
}

static NDIS_STATUS NTAPI mini_send(NDIS_HANDLE context, NDIS_PACKET *packet, UINT flags)
{
	struct adapter *a = context;
	NDIS_STATUS status = NDIS_STATUS_SUCCESS;

	enter(a, "MiniportSend");
	state.calls++;
	state.most = 1;
	check_refused(a, packet);
	switch (a->turn++ % 4) {
	case 0:
		refuse(a, packet);
		status = NDIS_STATUS_RESOURCES;
		break;
	case 1:
		transmit(a, packet);
		hold(a, packet);
		status = NDIS_STATUS_PENDING;
		break;
	default:
		transmit(a, packet);
		break;
	}
	leave(a);
	return status;
}

static void NTAPI mini_send_packets(NDIS_HANDLE context, NDIS_PACKET **packets, UINT count)
{
	struct adapter *a = context;
	UINT i;

	enter(a, "MiniportSendPackets");
	state.calls++;
	if (count > state.most)
		state.most = count;
	if (!count || (state.mode == MODE_PACKETS && count > AT_ONCE))
		bad("number of packets", count);
	for (i = 0; i < count; i++) {
		if (state.mode == MODE_PACKETS) {
			check_refused(a, packets[i]);
			if (a->held >= RING) {
				NDIS_SET_PACKET_STATUS(packets[i], NDIS_STATUS_RESOURCES);
				refuse(a, packets[i]);
				break;
			}
		}
		transmit(a, packets[i]);
		switch (InterlockedIncrement((LONG *)&a->turn) % 3) {
		case 0:
			if (state.mode == MODE_PACKETS) {
				NDIS_SET_PACKET_STATUS(packets[i], NDIS_STATUS_SUCCESS);
				break;
			}
			/* fall through */
		case 1:
			/* nobody looks at that */
			NDIS_SET_PACKET_STATUS(packets[i], state.mode == MODE_PACKETS ? NDIS_STATUS_PENDING :
							   NDIS_STATUS_FAILURE);
			hold(a, packets[i]);
			break;
		case 2:
			state.sent_inside++;
			NDIS_SET_PACKET_STATUS(packets[i], NDIS_STATUS_PENDING);
			NdisMSendComplete(a->handle, packets[i], NDIS_STATUS_SUCCESS);
			break;
		}
	}
	leave(a);
}

/* --- receiving --- */

static void copy_to_packet(NDIS_PACKET *packet, const UCHAR *data, ULONG count)
{
	NDIS_BUFFER *buffer;
	UINT size, total;
	void *to;

	NdisQueryPacket(packet, NULL, NULL, &buffer, &total);
	if (total < count)
		bad("size of a packet for data", total);
	for (; buffer && count; NdisGetNextBuffer(buffer, &buffer)) {
		NdisQueryBufferSafe(buffer, &to, &size, NormalPagePriority);
		if (size > count)
			size = count;
		NdisMoveMemory(to, data, size);
		data += size;
		count -= size;
	}
}

static NDIS_STATUS NTAPI mini_transfer(NDIS_PACKET *packet, UINT *done, NDIS_HANDLE context, NDIS_HANDLE receive,
				       UINT offset, UINT count)
{
	struct adapter *a = context;
	struct frame *frame = receive;
	NDIS_STATUS status = NDIS_STATUS_SUCCESS;

	enter(a, "MiniportTransferData");
	state.transfers++;
	if (offset + count > frame->size - HEADER) {
		bad("bytes to transfer", offset + count);
		status = NDIS_STATUS_FAILURE;
	} else if (a->transfer_turn++ & 1 && !frame->transfer) {
		state.transfers_later++;
		frame->transfer = packet;
		frame->offset = offset;
		frame->count = count;
		InsertTailList(&a->transfers, &frame->entry);
		arm(a);
		*done = 0;
		status = NDIS_STATUS_PENDING;
	} else {
		copy_to_packet(packet, frame->data + HEADER + offset, count);
		*done = count;
	}
	leave(a);
	return status;
}

static void indicate_start(struct adapter *a, struct frame *frame)
{
	UINT size = frame->size - HEADER, lookahead = size;

	if (lookahead > state.lookahead)
		lookahead = state.lookahead;
	NdisMEthIndicateReceive(a->handle, frame, frame->data, HEADER, frame->data + HEADER, lookahead, size);
	NdisMEthIndicateReceiveComplete(a->handle);
	if (!frame->transfer)
		release(frame);
}

static void finish_receive(struct adapter *a, struct receive *receive)
{
	struct frame *frame = receive->frame;
	NDIS_BUFFER *buffer;
	int i;

	if (!frame) {
		bad("packet that is given back twice", 0);
		return;
	}
	for (i = 0; i < 2; i++) {
		NdisUnchainBufferAtFront(receive->packet, &buffer);
		if (buffer != receive->buffers[i])
			bad("buffers of a returned packet", i);
		NdisFreeBuffer(receive->buffers[i]);
	}
	release(frame);
	lock(a);
	receive->frame = NULL;
	unlock(a);
}

static void NTAPI mini_return(NDIS_HANDLE context, NDIS_PACKET *packet)
{
	struct adapter *a = context;

	enter(a, "MiniportReturnPacket");
	state.kept++;
	finish_receive(a, *(struct receive **)packet->MiniportReserved);
	leave(a);
}

static struct frame *next_reply(struct adapter *a)
{
	struct frame *frame = NULL;

	lock(a);
	if (!IsListEmpty(&a->replies))
		frame = CONTAINING_RECORD(RemoveHeadList(&a->replies), struct frame, entry);
	unlock(a);
	return frame;
}

static BOOLEAN indicate_replies(struct adapter *a)
{
	struct receive *receives[AT_ONCE], *receive;
	NDIS_PACKET *packets[AT_ONCE];
	BOOLEAN low[AT_ONCE];
	struct frame *frame;
	NDIS_STATUS status, status2;
	UINT count = 0, i;

	if (state.mode == MODE_SEND) {
		if (!(frame = next_reply(a)))
			return FALSE;
		state.received++;
		indicate_start(a, frame);
		return TRUE;
	}
	for (i = 0; i < RECEIVES && count < AT_ONCE; i++) {
		receive = &a->receives[i];
		if (receive->frame)
			continue;
		if (!(frame = next_reply(a)))
			break;
		NdisAllocateBuffer(&status, &receive->buffers[0], a->buffer_pool, frame->data, HEADER);
		NdisAllocateBuffer(&status2, &receive->buffers[1], a->buffer_pool, frame->data + HEADER,
				   frame->size - HEADER);
		if (status || status2)
			bad("NdisAllocateBuffer", status ? status : status2);
		NdisChainBufferAtBack(receive->packet, receive->buffers[1]);
		NdisChainBufferAtFront(receive->packet, receive->buffers[0]);
		NDIS_SET_PACKET_HEADER_SIZE(receive->packet, HEADER);
		low[count] = a->receive_turn++ % 3 == 2;
		NDIS_SET_PACKET_STATUS(receive->packet, low[count] ? NDIS_STATUS_RESOURCES : NDIS_STATUS_SUCCESS);
		receive->frame = frame;
		receives[count] = receive;
		packets[count++] = receive->packet;
	}
	if (!count)
		return FALSE;
	state.received += count;
	NdisMIndicateReceivePacket(a->handle, packets, count);
	for (i = 0; i < count; i++) {
		/* the others are given back */
		if (state.mode == MODE_DESERIALIZED ? low[i] :
		    NDIS_GET_PACKET_STATUS(packets[i]) != NDIS_STATUS_PENDING)
			finish_receive(a, receives[i]);
		else if (low[i])
			bad("packet kept", 0);
	}
	return TRUE;
}

/* --- requests --- */

static const NDIS_OID oids[] = {
	OID_GEN_SUPPORTED_LIST, OID_GEN_HARDWARE_STATUS, OID_GEN_MEDIA_SUPPORTED, OID_GEN_MEDIA_IN_USE,
	OID_GEN_MAXIMUM_LOOKAHEAD, OID_GEN_MAXIMUM_FRAME_SIZE, OID_GEN_LINK_SPEED, OID_GEN_TRANSMIT_BUFFER_SPACE,
	OID_GEN_RECEIVE_BUFFER_SPACE, OID_GEN_TRANSMIT_BLOCK_SIZE, OID_GEN_RECEIVE_BLOCK_SIZE, OID_GEN_VENDOR_ID,
	OID_GEN_VENDOR_DESCRIPTION, OID_GEN_VENDOR_DRIVER_VERSION, OID_GEN_CURRENT_PACKET_FILTER,
	OID_GEN_CURRENT_LOOKAHEAD, OID_GEN_DRIVER_VERSION, OID_GEN_MAXIMUM_TOTAL_SIZE, OID_GEN_MAC_OPTIONS,
	OID_GEN_MEDIA_CONNECT_STATUS, OID_GEN_MAXIMUM_SEND_PACKETS, OID_GEN_XMIT_OK, OID_GEN_RCV_OK,
	OID_GEN_XMIT_ERROR, OID_GEN_RCV_ERROR, OID_GEN_RCV_NO_BUFFER, OID_802_3_PERMANENT_ADDRESS,
	OID_802_3_CURRENT_ADDRESS, OID_802_3_MULTICAST_LIST, OID_802_3_MAXIMUM_LIST_SIZE,
};

static NDIS_STATUS query(struct adapter *a, NDIS_OID oid, void *buffer, ULONG size, ULONG *done, ULONG *needed)
{
	const void *data;
	ULONG value = 0, length = sizeof(value);

	data = &value;
	switch (oid) {
	case OID_GEN_SUPPORTED_LIST:
		data = oids;
		length = sizeof(oids);
		break;
	case OID_GEN_HARDWARE_STATUS:
		value = NdisHardwareStatusReady;
		break;
	case OID_GEN_MEDIA_SUPPORTED:
	case OID_GEN_MEDIA_IN_USE:
		value = NdisMedium802_3;
		break;
	case OID_GEN_MAXIMUM_LOOKAHEAD:
	case OID_GEN_MAXIMUM_FRAME_SIZE:
		value = 1500;
		break;
	case OID_GEN_LINK_SPEED:
		value = SPEED;
		break;
	case OID_GEN_TRANSMIT_BLOCK_SIZE:
	case OID_GEN_RECEIVE_BLOCK_SIZE:
	case OID_GEN_MAXIMUM_TOTAL_SIZE:
		value = 1514;
		break;
	case OID_GEN_TRANSMIT_BUFFER_SPACE:
	case OID_GEN_RECEIVE_BUFFER_SPACE:
		value = 1514 * 8;
		break;
	case OID_GEN_VENDOR_ID:
		value = 0x4c5357;
		break;
	case OID_GEN_VENDOR_DESCRIPTION:
		data = "LSW test adapter";
		length = 17;
		break;
	case OID_GEN_VENDOR_DRIVER_VERSION:
		value = 0x10002;
		break;
	case OID_GEN_CURRENT_PACKET_FILTER:
		value = state.filter;
		break;
	case OID_GEN_CURRENT_LOOKAHEAD:
		value = state.lookahead;
		break;
	case OID_GEN_DRIVER_VERSION:
		value = state.mode == MODE_SEND ? 0x400 : state.mode == MODE_PACKETS ? 0x500 : 0x501;
		length = 2;
		break;
	case OID_GEN_MAC_OPTIONS:
		value = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA | NDIS_MAC_OPTION_NO_LOOPBACK;
		if (state.mode != MODE_DESERIALIZED)
			value |= NDIS_MAC_OPTION_RECEIVE_SERIALIZED;
		break;
	case OID_GEN_MEDIA_CONNECT_STATUS:
		value = a->connected ? NdisMediaStateConnected : NdisMediaStateDisconnected;
		break;
	case OID_GEN_MAXIMUM_SEND_PACKETS:
		value = AT_ONCE;
		break;
	case OID_GEN_XMIT_OK:
		value = state.sent;
		break;
	case OID_GEN_RCV_OK:
		value = state.received;
		break;
	case OID_GEN_XMIT_ERROR:
	case OID_GEN_RCV_ERROR:
	case OID_GEN_RCV_NO_BUFFER:
		break;
	case OID_802_3_PERMANENT_ADDRESS:
	case OID_802_3_CURRENT_ADDRESS:
		data = a->mac;
		length = 6;
		break;
	case OID_802_3_MULTICAST_LIST:
		data = state.multicast;
		length = state.multicast_count * 6;
		break;
	case OID_802_3_MAXIMUM_LIST_SIZE:
		value = MINI_MULTICAST;
		break;
	default:
		return NDIS_STATUS_NOT_SUPPORTED;
	}
	if (size < length) {
		*needed = length;
		return NDIS_STATUS_BUFFER_TOO_SHORT;
	}
	NdisMoveMemory(buffer, data, length);
	*done = length;
	return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS set(struct adapter *a, NDIS_OID oid, const void *buffer, ULONG size, ULONG *done, ULONG *needed)
{
	ULONG value = 0;

	if (oid != OID_802_3_MULTICAST_LIST) {
		if (size < sizeof(value)) {
			*needed = sizeof(value);
			return NDIS_STATUS_INVALID_LENGTH;
		}
		NdisMoveMemory(&value, buffer, sizeof(value));
	}
	switch (oid) {
	case OID_GEN_CURRENT_PACKET_FILTER:
		/* as adapters that only have a list of addresses */
		if (state.mode != MODE_DESERIALIZED && value & NDIS_PACKET_TYPE_ALL_MULTICAST)
			return NDIS_STATUS_NOT_SUPPORTED;
		state.filter = value;
		break;
	case OID_GEN_CURRENT_LOOKAHEAD:
		state.lookahead = value;
		break;
	case OID_802_3_MULTICAST_LIST:
		if (size % 6 || size > sizeof(state.multicast))
			return NDIS_STATUS_INVALID_LENGTH;
		NdisMoveMemory(state.multicast, buffer, size);
		state.multicast_count = size / 6;
		break;
	default:
		return NDIS_STATUS_INVALID_OID;
	}
	*done = size;
	return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS request(struct adapter *a, BOOLEAN is_set, NDIS_OID oid, void *buffer, ULONG size, ULONG *done,
			   ULONG *needed)
{
	NDIS_STATUS status;

	enter(a, is_set ? "MiniportSetInformation" : "MiniportQueryInformation");
	state.requests++;
	if (a->request.pending)
		bad("two requests", oid);
	if (a->request_turn++ & 1) {
		state.requests_later++;
		a->request.set = is_set;
		a->request.oid = oid;
		a->request.buffer = buffer;
		a->request.size = size;
		a->request.done = done;
		a->request.needed = needed;
		lock(a);
		a->request.pending = TRUE;
		arm(a);
		unlock(a);
		status = NDIS_STATUS_PENDING;
	} else if (is_set) {
		status = set(a, oid, buffer, size, done, needed);
	} else {
		status = query(a, oid, buffer, size, done, needed);
	}
	leave(a);
	return status;
}

static NDIS_STATUS NTAPI mini_query(NDIS_HANDLE context, NDIS_OID oid, void *buffer, ULONG size, ULONG *done,
				    ULONG *needed)
{
	return request(context, FALSE, oid, buffer, size, done, needed);
}

static NDIS_STATUS NTAPI mini_set(NDIS_HANDLE context, NDIS_OID oid, void *buffer, ULONG size, ULONG *done,
				  ULONG *needed)
{
	return request(context, TRUE, oid, buffer, size, done, needed);
}

static void finish_request(struct adapter *a)
{
	struct request request = a->request;
	NDIS_STATUS status;

	if (!request.pending)
		return;
	if (request.set)
		status = set(a, request.oid, request.buffer, request.size, request.done, request.needed);
	else
		status = query(a, request.oid, request.buffer, request.size, request.done, request.needed);
	a->request.pending = FALSE;
	if (request.set)
		NdisMSetInformationComplete(a->handle, status);
	else
		NdisMQueryInformationComplete(a->handle, status);
}

/* --- timers, resets --- */

static void NTAPI timer(void *unused, void *context, void *unused2, void *unused3)
{
	struct adapter *a = context;
	struct frame *frame;
	BOOLEAN reset, full;
	int i;

	enter(a, "timer");
	lock(a);
	a->armed = FALSE;
	reset = a->resetting;
	a->resetting = FALSE;
	unlock(a);

	finish_request(a);
	while (!IsListEmpty(&a->transfers)) {
		frame = CONTAINING_RECORD(RemoveHeadList(&a->transfers), struct frame, entry);
		copy_to_packet(frame->transfer, frame->data + HEADER + frame->offset, frame->count);
		NdisMTransferDataComplete(a->handle, frame->transfer, NDIS_STATUS_SUCCESS, frame->count);
		release(frame);
	}
	full = a->full;
	a->full = FALSE;
	/* each of these is enough for more to be sent */
	if (IsListEmpty(&a->sends) && full)
		NdisMSendResourcesAvailable(a->handle);
	complete_sends(a, NDIS_STATUS_SUCCESS);
	for (i = 0; i < 10 && indicate_replies(a); i++)
		;
	if (reset)
		NdisMResetComplete(a->handle, NDIS_STATUS_SUCCESS, TRUE);
	lock(a);
	if (!IsListEmpty(&a->replies))
		arm(a);
	unlock(a);
	leave(a);
}

static void NTAPI tick(void *unused, void *context, void *unused2, void *unused3)
{
	struct adapter *a = context;

	enter(a, "periodic timer");
	state.ticks++;
	leave(a);
}

static BOOLEAN NTAPI mini_check_for_hang(NDIS_HANDLE context)
{
	struct adapter *a = context;
	BOOLEAN ret = a->hang;

	enter(a, "MiniportCheckForHang");
	state.hang_checks++;
	a->hang = FALSE;
	leave(a);
	return ret;
}

static NDIS_STATUS NTAPI mini_reset(BOOLEAN *addressing, NDIS_HANDLE context)
{
	struct adapter *a = context;
	NDIS_STATUS status = NDIS_STATUS_SUCCESS;

	enter(a, "MiniportReset");
	/* it forgets everything */
	state.filter = state.lookahead = state.multicast_count = 0;
	complete_sends(a, NDIS_STATUS_FAILURE);
	*addressing = TRUE;
	if (++state.resets & 1) {
		*addressing = FALSE;	/* the other function says it */
		lock(a);
		a->resetting = TRUE;
		arm(a);
		unlock(a);
		status = NDIS_STATUS_PENDING;
	}
	leave(a);
	return status;
}

/* --- the device for the test program --- */

static NTSTATUS NTAPI dispatch(DEVICE_OBJECT *device, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	void *buffer = irp->AssociatedIrp.SystemBuffer;
	ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out = stack->Parameters.DeviceIoControl.OutputBufferLength;
	struct adapter *a = the_adapter;
	NTSTATUS status = STATUS_SUCCESS;

	irp->IoStatus.Information = 0;
	if (stack->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
		status = STATUS_BUFFER_TOO_SMALL;
		switch (stack->Parameters.DeviceIoControl.IoControlCode) {
		case IOCTL_MINI_STATE:
			if (out < sizeof(state))
				break;
			NdisMoveMemory(buffer, &state, sizeof(state));
			irp->IoStatus.Information = sizeof(state);
			status = STATUS_SUCCESS;
			break;
		case IOCTL_MINI_CONNECT:
			if (in < sizeof(ULONG))
				break;
			a->connected = !!*(ULONG *)buffer;
			NdisMIndicateStatus(a->handle, a->connected ? NDIS_STATUS_MEDIA_CONNECT :
							NDIS_STATUS_MEDIA_DISCONNECT, NULL, 0);
			NdisMIndicateStatusComplete(a->handle);
			status = STATUS_SUCCESS;
			break;
		case IOCTL_MINI_HANG:
			a->hang = TRUE;
			status = STATUS_SUCCESS;
			break;
		default:
			status = STATUS_INVALID_DEVICE_REQUEST;
			break;
		}
	}
	irp->IoStatus.Status = status;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static NDIS_STATUS make_device(struct adapter *a)
{
	PDRIVER_DISPATCH functions[IRP_MJ_MAXIMUM_FUNCTION + 1];
	UNICODE_STRING name, link;

	NdisZeroMemory(functions, sizeof(functions));
	functions[IRP_MJ_CREATE] = functions[IRP_MJ_CLOSE] = functions[IRP_MJ_CLEANUP] = dispatch;
	functions[IRP_MJ_DEVICE_CONTROL] = dispatch;
	NdisInitUnicodeString(&name, L"\\Device\\" TESTMINI_NAME);
	NdisInitUnicodeString(&link, L"\\DosDevices\\" TESTMINI_NAME);
	return NdisMRegisterDevice(wrapper, &name, &link, functions, &a->device_object, &a->device);
}

/* --- start and end --- */

static void read_configuration(struct adapter *a, NDIS_HANDLE context)
{
	NDIS_CONFIGURATION_PARAMETER *param;
	NDIS_HANDLE config;
	NDIS_STATUS status;
	NDIS_STRING name;
	void *address;
	UINT length;

	NdisOpenConfiguration(&status, &config, context);
	if (status) {
		bad("NdisOpenConfiguration", status);
		return;
	}
	NdisInitUnicodeString(&name, L"TestNumber");
	NdisReadConfiguration(&status, &param, config, &name, NdisParameterInteger);
	if (!status && param->ParameterType == NdisParameterInteger)
		state.number = param->ParameterData.IntegerData;
	NdisInitUnicodeString(&name, L"MiniportName");
	NdisReadConfiguration(&status, &param, config, &name, NdisParameterString);
	if (!status && param->ParameterType == NdisParameterString &&
	    param->ParameterData.StringData.Length < sizeof(state.name))
		NdisMoveMemory(state.name, param->ParameterData.StringData.Buffer,
			       param->ParameterData.StringData.Length);
	NdisReadNetworkAddress(&status, &address, &length, config);
	if (!status && length == 6)
		NdisMoveMemory(a->mac, address, 6);
	NdisCloseConfiguration(config);
}

static void free_adapter(struct adapter *a)
{
	int i;

	for (i = 0; i < RECEIVES && a->receives[i].packet; i++) {
		if (a->receives[i].frame)
			end.out++;
		NdisFreePacket(a->receives[i].packet);
	}
	if (a->packet_pool)
		NdisFreePacketPool(a->packet_pool);
	if (a->buffer_pool)
		NdisFreeBufferPool(a->buffer_pool);
	NdisFreeSpinLock(&a->lock);
	release(a);
}

static void NTAPI shutdown(void *context)
{
}

static NDIS_STATUS NTAPI mini_initialize(NDIS_STATUS *open_error, UINT *selected, NDIS_MEDIUM *media, UINT count,
					 NDIS_HANDLE handle, NDIS_HANDLE context)
{
	static const UCHAR mac[5] = { 2, 0x4c, 0x53, 0x57, 1 };
	struct adapter *a;
	NDIS_STATUS status;
	UINT i;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		bad("MiniportInitialize", KeGetCurrentIrql());
	for (i = 0; i < count && media[i] != NdisMedium802_3; i++)
		;
	if (i == count)
		return NDIS_STATUS_UNSUPPORTED_MEDIA;
	*selected = i;
	if (!(a = allocate(sizeof(*a))))
		return NDIS_STATUS_RESOURCES;
	a->handle = handle;
	a->connected = TRUE;
	NdisMoveMemory(a->mac, mac, 5);
	a->mac[5] = (UCHAR)state.mode;
	NdisAllocateSpinLock(&a->lock);
	InitializeListHead(&a->sends);
	InitializeListHead(&a->replies);
	InitializeListHead(&a->transfers);

	if (state.mode == MODE_SEND)
		NdisMSetAttributes(handle, a, FALSE, NdisInterfaceInternal);
	else
		NdisMSetAttributesEx(handle, a, 1, state.mode == MODE_DESERIALIZED ? NDIS_ATTRIBUTE_DESERIALIZE |
				     NDIS_ATTRIBUTE_SURPRISE_REMOVE_OK : NDIS_ATTRIBUTE_NO_HALT_ON_SUSPEND,
				     NdisInterfaceInternal);
	read_configuration(a, context);
	NdisMSleep(1000);
	NdisAllocatePacketPoolEx(&status, &a->packet_pool, RECEIVES, 0, 4 * sizeof(void *));
	if (!status)
		NdisAllocateBufferPool(&status, &a->buffer_pool, RECEIVES * 2);
	for (i = 0; i < RECEIVES && !status; i++) {
		NdisAllocatePacket(&status, &a->receives[i].packet, a->packet_pool);
		if (!status)
			*(struct receive **)a->receives[i].packet->MiniportReserved = &a->receives[i];
	}
	if (!status)
		status = make_device(a);
	if (status) {
		bad("MiniportInitialize", status);
		free_adapter(a);
		return status;
	}
	the_adapter = a;
	NdisMInitializeTimer(&a->timer, handle, (void *)timer, a);
	NdisMInitializeTimer(&a->ticker, handle, (void *)tick, a);
	NdisMSetPeriodicTimer(&a->ticker, 100);
	NdisMRegisterAdapterShutdownHandler(handle, a, shutdown);
	state.started++;
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI mini_halt(NDIS_HANDLE context)
{
	struct adapter *a = context;
	BOOLEAN cancelled;
	struct frame *frame;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		bad("MiniportHalt", KeGetCurrentIrql());
	a->halting = TRUE;
	NdisMDeregisterAdapterShutdownHandler(a->handle);
	NdisMCancelTimer(&a->ticker, &cancelled);
	NdisMCancelTimer(&a->timer, &cancelled);
	NdisMSleep(20000);
	complete_sends(a, NDIS_STATUS_FAILURE);
	NdisMDeregisterDevice(a->device);
	the_adapter = NULL;
	while ((frame = next_reply(a)))
		release(frame);
	while (!IsListEmpty(&a->transfers)) {
		frame = CONTAINING_RECORD(RemoveHeadList(&a->transfers), struct frame, entry);
		NdisMTransferDataComplete(a->handle, frame->transfer, NDIS_STATUS_FAILURE, 0);
		release(frame);
	}
	free_adapter(a);
	end.halted++;
}

static void NTAPI mini_event(NDIS_HANDLE context, NDIS_DEVICE_PNP_EVENT event, void *buffer, ULONG size)
{
	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		bad("MiniportPnPEventNotify", KeGetCurrentIrql());
	if (event == NdisDevicePnPEventPowerProfileChanged && size == sizeof(ULONG))
		state.power = *(ULONG *)buffer + 1;
}

static void write_value(const WCHAR *name, ULONG type, const void *data, ULONG size)
{
	RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, MINI_KERNEL_KEY, name, type,
			      (void *)data, size);
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	end.unloaded = 1;
	end.bad = state.bad;
	RtlCreateRegistryKey(RTL_REGISTRY_ABSOLUTE, MINI_KERNEL_KEY);
	write_value(L"testmini", REG_BINARY, &end, sizeof(end));
	write_value(L"testmini text", REG_BINARY, state.bad_text, sizeof(state.bad_text));
}

static ULONG read_mode(UNICODE_STRING *path)
{
	struct {
		KEY_VALUE_PARTIAL_INFORMATION info;
		UCHAR space[20];
	} value;
	WCHAR buffer[200];
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name;
	HANDLE key;
	ULONG size, ret = MODES;

	NdisZeroMemory(buffer, sizeof(buffer));
	if (path->Length + sizeof(L"\\Parameters") > sizeof(buffer))
		return ret;
	NdisMoveMemory(buffer, path->Buffer, path->Length);
	NdisMoveMemory(buffer + path->Length / sizeof(WCHAR), L"\\Parameters", sizeof(L"\\Parameters"));
	NdisInitUnicodeString(&name, buffer);
	InitializeObjectAttributes(&attr, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
	if (ZwOpenKey(&key, KEY_READ, &attr))
		return ret;
	NdisInitUnicodeString(&name, L"Mode");
	if (!ZwQueryValueKey(key, &name, KeyValuePartialInformation, &value, sizeof(value), &size) &&
	    value.info.DataLength == sizeof(ULONG))
		ret = *(ULONG *)value.info.Data;
	ZwClose(key);
	return ret;
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NDIS_MINIPORT_CHARACTERISTICS chars;
	NDIS_STATUS status;
	UINT size;

	if ((state.mode = read_mode(path)) >= MODES)
		return STATUS_INVALID_PARAMETER;
	NdisMInitializeWrapper(&wrapper, driver, path, NULL);
	if (!wrapper)
		return STATUS_NO_MEMORY;
	NdisZeroMemory(&chars, sizeof(chars));
	chars.CheckForHangHandler = mini_check_for_hang;
	chars.HaltHandler = mini_halt;
	chars.InitializeHandler = mini_initialize;
	chars.QueryInformationHandler = mini_query;
	chars.SetInformationHandler = mini_set;
	chars.ResetHandler = mini_reset;
	switch (state.mode) {
	case MODE_SEND:
		chars.MajorNdisVersion = 4;
		size = FIELD_OFFSET(NDIS_MINIPORT_CHARACTERISTICS, CoCreateVcHandler);
		chars.SendHandler = mini_send;
		chars.TransferDataHandler = mini_transfer;
		break;
	case MODE_PACKETS:
		chars.MajorNdisVersion = 5;
		size = FIELD_OFFSET(NDIS_MINIPORT_CHARACTERISTICS, CancelSendPacketsHandler);
		chars.SendPacketsHandler = mini_send_packets;
		chars.ReturnPacketHandler = mini_return;
		break;
	default:
		chars.MajorNdisVersion = 5;
		chars.MinorNdisVersion = 1;
		size = sizeof(chars);
		chars.SendPacketsHandler = mini_send_packets;
		chars.ReturnPacketHandler = mini_return;
		chars.PnPEventNotifyHandler = mini_event;
		chars.AdapterShutdownHandler = shutdown;
		break;
	}
	/* what it must refuse */
	if (NdisMRegisterMiniport(wrapper, &chars, FIELD_OFFSET(NDIS_MINIPORT_CHARACTERISTICS, SendHandler)) !=
	    NDIS_STATUS_BAD_CHARACTERISTICS)
		bad("characteristics that are too short", 0);
	chars.MajorNdisVersion = 2;
	if (NdisMRegisterMiniport(wrapper, &chars, size) != NDIS_STATUS_BAD_VERSION)
		bad("version 2", 0);
	chars.MajorNdisVersion = state.mode == MODE_SEND ? 4 : 5;

	if ((status = NdisMRegisterMiniport(wrapper, &chars, size))) {
		NdisTerminateWrapper(wrapper, NULL);
		return status;
	}
	NdisMRegisterUnloadHandler(wrapper, unload);
	return STATUS_SUCCESS;
}
