// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver with callouts of the Windows Filtering Platform for packets.  The
 * filters come from callout.c, and say what it does with a packet.
 */
#define INITGUID
#include <ntifs.h>
#include <winsock2.h>	/* of wfpcompat */
#define NDIS_SUPPORT_NDIS6 1
#include "ndis.h"
#include "fwpsk.h"
#include "fwpmk.h"
#include "testwfp.h"

#define TAG 'fwsl'

NTSYSAPI NTSTATUS NTAPI ZwClose(HANDLE);

static const GUID keys[LAYERS] = {
	CALLOUT_KEY(L_IN4), CALLOUT_KEY(L_IN6), CALLOUT_KEY(L_OUT4), CALLOUT_KEY(L_OUT6),
	CALLOUT_KEY(L_TRANSPORT_IN4), CALLOUT_KEY(L_TRANSPORT_IN6),
	CALLOUT_KEY(L_TRANSPORT_OUT4), CALLOUT_KEY(L_TRANSPORT_OUT6),
	CALLOUT_KEY(L_DATAGRAM4), CALLOUT_KEY(L_DATAGRAM6), CALLOUT_KEY(L_FLOW4), CALLOUT_KEY(L_FLOW6)
};

/* a packet that is sent by the driver */
struct work {
	LIST_ENTRY entry;
	NET_BUFFER_LIST *list, *original;
	MDL *mdl;
	UCHAR *data;
	ULONG inbound, interface_index, context, advanced;
	/* for a transport protocol */
	int transport;
	UINT64 endpoint;
	UCHAR remote[16];
	SCOPE_ID scope;
};

static DEVICE_OBJECT *device;
static UNICODE_STRING device_name, link_name;
static NDIS_HANDLE pool;
static HANDLE injection[2];	/* IPv4 and IPv6 */
static HANDLE transport_injection[2];
static KSPIN_LOCK lock;
static struct record records[MAX_RECORDS];
static ULONG record_count;
static struct state state;
static BOOLEAN registered;
static LIST_ENTRY queue;
static KEVENT queue_event, thread_done;
static BOOLEAN stop;

static void count(ULONG *counter)
{
	InterlockedIncrement((LONG *)counter);
}

/*
 * sending
 */

static void free_work(struct work *work)
{
	if (work->original) {
		FwpsFreeCloneNetBufferList0(work->list, 0);
		if (work->advanced)
			NdisAdvanceNetBufferDataStart(NET_BUFFER_LIST_FIRST_NB(work->original), work->advanced, FALSE, NULL);
		FwpsDereferenceNetBufferList0(work->original, KeGetCurrentIrql() >= DISPATCH_LEVEL);
	} else {
		FwpsFreeNetBufferList0(work->list);
		IoFreeMdl(work->mdl);
		ExFreePoolWithTag(work->data, TAG);
	}
	ExFreePoolWithTag(work, TAG);
}

static void NTAPI injection_done(void *context, NET_BUFFER_LIST *list, BOOLEAN dispatch)
{
	struct work *work = context;

	if (list != work->list || !NT_SUCCESS(list->Status))
		count(&state.failed);
	else
		count(&state.completed);
	free_work(work);
}

static NTSTATUS inject(struct work *work, int v6)
{
	NTSTATUS status;
	HANDLE context = (HANDLE)(ULONG_PTR)work->context;

	count(&state.injected);
	if (work->transport && work->inbound) {
		status = FwpsInjectTransportReceiveAsync0(transport_injection[v6], context, NULL, 0, v6 ? AF_INET6 : AF_INET,
							  DEFAULT_COMPARTMENT_ID, work->interface_index, 0, work->list,
							  injection_done, work);
	} else if (work->transport) {
		FWPS_TRANSPORT_SEND_PARAMS0 params = { 0 };

		params.remoteAddress = work->remote;
		params.remoteScopeId = work->scope;
		status = FwpsInjectTransportSendAsync0(transport_injection[v6], context, work->endpoint, 0, &params,
						       v6 ? AF_INET6 : AF_INET, DEFAULT_COMPARTMENT_ID, work->list,
						       injection_done, work);
		/* it doesn't need them any longer */
		RtlFillMemory(work->remote, sizeof(work->remote), 0xcc);
	} else if (work->inbound)
		status = FwpsInjectNetworkReceiveAsync0(injection[v6], context, 0, DEFAULT_COMPARTMENT_ID,
							work->interface_index, 0, work->list, injection_done, work);
	else
		status = FwpsInjectNetworkSendAsync0(injection[v6], context, 0, DEFAULT_COMPARTMENT_ID, work->list,
						     injection_done, work);
	if (status) {
		InterlockedExchange(&state.last_error, status);
		count(&state.failed);
		free_work(work);
	}
	return status;
}

static struct work *create_work(ULONG size)
{
	struct work *work = ExAllocatePoolWithTag(NonPagedPool, sizeof(*work), TAG);

	if (!work)
		return NULL;
	RtlZeroMemory(work, sizeof(*work));
	if (!size)
		return work;
	work->data = ExAllocatePoolWithTag(NonPagedPool, size, TAG);
	work->mdl = work->data ? IoAllocateMdl(work->data, size, FALSE, FALSE, NULL) : NULL;
	if (work->mdl) {
		MmBuildMdlForNonPagedPool(work->mdl);
		if (!FwpsAllocateNetBufferAndNetBufferList0(pool, 0, 0, work->mdl, 0, size, &work->list))
			return work;
		IoFreeMdl(work->mdl);
	}
	if (work->data)
		ExFreePoolWithTag(work->data, TAG);
	ExFreePoolWithTag(work, TAG);
	return NULL;
}

static void NTAPI thread(void *arg)
{
	struct work *work;
	LIST_ENTRY *entry;
	KIRQL irql;

	for (;;) {
		KeWaitForSingleObject(&queue_event, Executive, KernelMode, FALSE, NULL);
		for (;;) {
			KeAcquireSpinLock(&lock, &irql);
			entry = IsListEmpty(&queue) ? NULL : RemoveHeadList(&queue);
			KeReleaseSpinLock(&lock, irql);
			if (!entry)
				break;
			work = CONTAINING_RECORD(entry, struct work, entry);
			inject(work, work->context >> 16);
		}
		if (stop)
			break;
	}
	KeSetEvent(&thread_done, 0, FALSE);
	PsTerminateSystemThread(0);
}

/*
 * callouts
 */

static void swap_words(UCHAR *data, ULONG size, ULONG header)
{
	UCHAR *p = data + header + 8, tmp;
	int i;

	if (size < header + 12)
		return;
	for (i = 0; i < 2; i++) {
		tmp = p[i];
		p[i] = p[i + 2];
		p[i + 2] = tmp;
	}
}

/* returns 0 if it isn't one of ours */
static int get_transport_values(const FWPS_INCOMING_VALUES0 *values, struct record *record)
{
	const FWPS_INCOMING_VALUE0 *v = values->incomingValue;
	const FWP_VALUE0 *local, *remote;

/* the fields have the same numbers for both protocols */
#define GET_VALUES(name) do { \
	local = &v[FWPS_FIELD_##name##_V4_IP_LOCAL_ADDRESS].value; \
	remote = &v[FWPS_FIELD_##name##_V4_IP_REMOTE_ADDRESS].value; \
	record->protocol = v[FWPS_FIELD_##name##_V4_IP_PROTOCOL].value.uint8; \
	record->local_port = v[FWPS_FIELD_##name##_V4_IP_LOCAL_PORT].value.uint16; \
	record->remote_port = v[FWPS_FIELD_##name##_V4_IP_REMOTE_PORT].value.uint16; \
	record->address_type = v[FWPS_FIELD_##name##_V4_IP_LOCAL_ADDRESS_TYPE].value.uint8; \
	record->luid = *v[FWPS_FIELD_##name##_V4_IP_LOCAL_INTERFACE].value.uint64; \
	record->interface_index = v[FWPS_FIELD_##name##_V4_INTERFACE_INDEX].value.uint32; \
	record->flags = v[FWPS_FIELD_##name##_V4_FLAGS].value.uint32; \
	record->interface_type = v[FWPS_FIELD_##name##_V4_INTERFACE_TYPE].value.uint32; \
} while (0)

	switch (values->layerId) {
	case FWPS_LAYER_INBOUND_TRANSPORT_V4:
	case FWPS_LAYER_INBOUND_TRANSPORT_V6:
		record->layer = L_TRANSPORT_IN4 + (values->layerId == FWPS_LAYER_INBOUND_TRANSPORT_V6);
		GET_VALUES(INBOUND_TRANSPORT);
		break;
	case FWPS_LAYER_OUTBOUND_TRANSPORT_V4:
	case FWPS_LAYER_OUTBOUND_TRANSPORT_V6:
		record->layer = L_TRANSPORT_OUT4 + (values->layerId == FWPS_LAYER_OUTBOUND_TRANSPORT_V6);
		record->outbound = 1;
		GET_VALUES(OUTBOUND_TRANSPORT);
		break;
	case FWPS_LAYER_DATAGRAM_DATA_V4:
	case FWPS_LAYER_DATAGRAM_DATA_V6:
		record->layer = L_DATAGRAM4 + (values->layerId == FWPS_LAYER_DATAGRAM_DATA_V6);
		record->outbound = v[FWPS_FIELD_DATAGRAM_DATA_V4_DIRECTION].value.uint32 == FWP_DIRECTION_OUTBOUND;
		GET_VALUES(DATAGRAM_DATA);
		break;
	default:
		return 0;
	}
#undef GET_VALUES
	if (record->layer & 1) {
		memcpy(record->local6, local->byteArray16, 16);
		memcpy(record->remote6, remote->byteArray16, 16);
	} else {
		record->local = local->uint32;
		record->remote = remote->uint32;
	}
	return 1;
}

/* what the transport layers and the one for datagrams do instead of the packet */
static struct work *replace_transport(const FWPS_INCOMING_METADATA_VALUES0 *meta, NET_BUFFER_LIST *list,
				      const struct record *record, ULONG action)
{
	NET_BUFFER *buffer = NET_BUFFER_LIST_FIRST_NB(list);
	/* an incoming packet starts with the data here, and one that is sent with the header of the protocol */
	ULONG retreat = record->outbound ? 0 : meta->transportHeaderSize, size;
	UCHAR local[16], remote[16], *data;
	int v6 = record->layer & 1;
	struct work *work;
	NTSTATUS status;

	if (v6) {
		memcpy(local, record->local6, 16);
		memcpy(remote, record->remote6, 16);
	} else {
		*(ULONG *)local = __builtin_bswap32(record->local);
		*(ULONG *)remote = __builtin_bswap32(record->remote);
	}
	if (!record->outbound && action != A_CHANGE)
		retreat += meta->ipHeaderSize;
	if (retreat && NdisRetreatNetBufferDataStart(buffer, retreat, 0, NULL))
		return NULL;
	if (action == A_CHANGE) {
		/* without a header for IP, which the driver makes if it receives the packet */
		size = NET_BUFFER_DATA_LENGTH(buffer);
		if ((work = create_work(size))) {
			data = NdisGetDataBuffer(buffer, size, work->data, 1, 0);
			if (data && data != work->data)
				memcpy(work->data, data, size);
			swap_words(work->data, size, 0);
			if (size >= 8)
				work->data[6] = work->data[7] = 0;	/* the checksum */
		}
		if (retreat)
			NdisAdvanceNetBufferDataStart(buffer, retreat, FALSE, NULL);
	} else if ((work = create_work(0))) {
		if (action == A_CLONE)
			status = FwpsAllocateCloneNetBufferList0(list, NULL, NULL, 0, &work->list);
		else
			status = FwpsAllocateDeepCloneNetBufferList0(list, NULL, NULL, &work->list);
		if (status) {
			InterlockedExchange(&state.last_error, status);
			ExFreePoolWithTag(work, TAG);
			work = NULL;
			if (retreat)
				NdisAdvanceNetBufferDataStart(buffer, retreat, FALSE, NULL);
		} else {
			FwpsReferenceNetBufferList0(list, FALSE);
			work->original = list;
			work->advanced = retreat;
		}
	}
	if (!work)
		return NULL;
	work->transport = 1;
	work->inbound = !record->outbound;
	work->interface_index = record->interface_index;
	work->context = v6 << 16 | (0x100 + action);
	work->endpoint = meta->transportEndpointHandle;
	memcpy(work->remote, remote, sizeof(remote));
	work->scope = meta->remoteScopeId;
	if (work->inbound && action != A_DEEP_CLONE) {
		status = FwpsConstructIpHeaderForTransportPacket0(work->list, action == A_CHANGE ? 0 : meta->ipHeaderSize,
								  v6 ? AF_INET6 : AF_INET, remote, local,
								  (IPPROTO)record->protocol, meta->transportEndpointHandle,
								  NULL, 0, 0, NULL, record->interface_index, 0);
		if (status) {
			InterlockedExchange(&state.last_error, status);
			free_work(work);
			return NULL;
		}
	}
	return work;
}

static void add_record(const struct record *record)
{
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	if (record_count < MAX_RECORDS)
		records[record_count++] = *record;
	else
		state.lost++;
	KeReleaseSpinLock(&lock, irql);
}

static void queue_work(struct work *work)
{
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	InsertTailList(&queue, &work->entry);
	KeReleaseSpinLock(&lock, irql);
	KeSetEvent(&queue_event, 0, FALSE);
}

/* the layers for transport protocols and datagrams */
static void classify_transport(const FWPS_INCOMING_VALUES0 *values, const FWPS_INCOMING_METADATA_VALUES0 *meta,
			       NET_BUFFER_LIST *list, const FWPS_FILTER0 *filter, UINT64 flow, FWPS_CLASSIFY_OUT0 *out)
{
	NET_BUFFER *buffer = NET_BUFFER_LIST_FIRST_NB(list);
	ULONG action = filter->context, retreat, size;
	struct record buffered, *record = &buffered;
	HANDLE context = NULL;
	struct work *work;
	UCHAR *data;
	int v6;

	RtlZeroMemory(record, sizeof(*record));
	if (!get_transport_values(values, record))
		return;
	v6 = record->layer & 1;
	record->filter = filter->filterId;
	record->action = action;
	record->metadata = meta->currentMetadataValues;
	record->header_size = meta->ipHeaderSize;
	record->transport_header_size = meta->transportHeaderSize;
	record->compartment = meta->compartmentId;
	record->endpoint = meta->transportEndpointHandle;
	record->flow = meta->flowHandle;
	record->flow_context = flow;
	record->scope = meta->remoteScopeId.Value;
	record->icmp = meta->icmpIdAndSequence;
	record->type_before = out->actionType;
	record->rights_before = out->rights;
	record->state = FwpsQueryPacketInjectionState0(transport_injection[v6], list, &context);
	record->context = (ULONG)(ULONG_PTR)context;
	record->irql = KeGetCurrentIrql();
	for (; buffer; buffer = NET_BUFFER_NEXT_NB(buffer))
		record->buffers++;
	buffer = NET_BUFFER_LIST_FIRST_NB(list);
	record->size = NET_BUFFER_DATA_LENGTH(buffer);
	size = record->size < sizeof(record->data) ? record->size : sizeof(record->data);
	data = NdisGetDataBuffer(buffer, size, record->data, 1, 0);
	if (data && data != record->data)
		memcpy(record->data, data, size);
	if (!record->outbound) {
		/* the headers are still there */
		retreat = meta->ipHeaderSize + meta->transportHeaderSize;
		if (!NdisRetreatNetBufferDataStart(buffer, retreat, 0, NULL)) {
			record->whole = NET_BUFFER_DATA_LENGTH(buffer);
			if ((data = NdisGetDataBuffer(buffer, 1, &record->first, 1, 0)))
				record->first = *data;
			NdisAdvanceNetBufferDataStart(buffer, retreat, FALSE, NULL);
		}
	}
	add_record(record);

	if (filter->action.type == FWP_ACTION_CALLOUT_INSPECTION || !(out->rights & FWPS_RIGHT_ACTION_WRITE))
		return;
	if (action >= A_CHANGE && (record->state == FWPS_PACKET_INJECTED_BY_SELF ||
				   record->state == FWPS_PACKET_PREVIOUSLY_INJECTED_BY_SELF))
		action = A_PERMIT;
	if (action < A_CHANGE) {
		out->actionType = action == A_BLOCK ? FWP_ACTION_BLOCK : action == A_PERMIT ? FWP_ACTION_PERMIT :
				  FWP_ACTION_CONTINUE;
		return;
	}
	if (!(work = replace_transport(meta, list, record, action))) {
		count(&state.failed);
		return;
	}
	out->actionType = FWP_ACTION_BLOCK;
	out->rights &= ~FWPS_RIGHT_ACTION_WRITE;
	out->flags |= FWPS_CLASSIFY_OUT_FLAG_ABSORB;
	if (action == A_CHANGE)
		inject(work, v6);
	else
		queue_work(work);
}

/* a new flow gets a context for the layers that see its packets */
static void classify_flow(const FWPS_INCOMING_METADATA_VALUES0 *meta, int v6, FWPS_CLASSIFY_OUT0 *out)
{
	static const struct {
		UINT16 id[2];
		ULONG layer;
	} layers[] = {
		{ { FWPS_LAYER_DATAGRAM_DATA_V4, FWPS_LAYER_DATAGRAM_DATA_V6 }, L_DATAGRAM4 },
		{ { FWPS_LAYER_OUTBOUND_TRANSPORT_V4, FWPS_LAYER_OUTBOUND_TRANSPORT_V6 }, L_TRANSPORT_OUT4 },
	};
	NTSTATUS status;
	int i;

	for (i = 0; i < 2; i++) {
		status = FwpsFlowAssociateContext0(meta->flowHandle, layers[i].id[v6], state.ids[layers[i].layer + v6],
						   0xf100 + InterlockedIncrement((LONG *)&state.flows));
		if (status) {
			InterlockedExchange(&state.last_error, status);
			count(&state.failed);
		}
	}
	if (out->rights & FWPS_RIGHT_ACTION_WRITE)
		out->actionType = FWP_ACTION_CONTINUE;
}

static void NTAPI flow_deleted(UINT16 layer, UINT32 callout, UINT64 context)
{
	if (context > 0xf100)
		count(&state.flows_deleted);
}

static void NTAPI classify(const FWPS_INCOMING_VALUES0 *values, const FWPS_INCOMING_METADATA_VALUES0 *meta,
			   void *layer_data, const FWPS_FILTER0 *filter, UINT64 flow, FWPS_CLASSIFY_OUT0 *out)
{
	const FWPS_INCOMING_VALUE0 *v = values->incomingValue;
	NET_BUFFER_LIST *list = layer_data;
	NET_BUFFER *buffer;
	ULONG action = filter->context, retreat = 0, size;
	struct record buffered, *record = &buffered;
	HANDLE context = NULL;
	struct work *work;
	UCHAR *data;
	ULONG layer, i;
	int v6;

	switch (values->layerId) {
	case FWPS_LAYER_ALE_FLOW_ESTABLISHED_V4: classify_flow(meta, 0, out); return;
	case FWPS_LAYER_ALE_FLOW_ESTABLISHED_V6: classify_flow(meta, 1, out); return;
	case FWPS_LAYER_INBOUND_IPPACKET_V4: layer = L_IN4; break;
	case FWPS_LAYER_INBOUND_IPPACKET_V6: layer = L_IN6; break;
	case FWPS_LAYER_OUTBOUND_IPPACKET_V4: layer = L_OUT4; break;
	case FWPS_LAYER_OUTBOUND_IPPACKET_V6: layer = L_OUT6; break;
	default: classify_transport(values, meta, list, filter, flow, out); return;
	}
	v6 = layer & 1;
	buffer = NET_BUFFER_LIST_FIRST_NB(list);

	RtlZeroMemory(record, sizeof(*record));
	record->filter = filter->filterId;
	record->layer = layer;
	record->action = action;
	record->metadata = meta->currentMetadataValues;
	record->header_size = meta->ipHeaderSize;
	record->compartment = meta->compartmentId;
	record->type_before = out->actionType;
	record->rights_before = out->rights;
	record->state = FwpsQueryPacketInjectionState0(injection[v6], list, &context);
	record->context = (ULONG)(ULONG_PTR)context;
	record->irql = KeGetCurrentIrql();
	record->outbound = layer >= L_OUT4;
	if (layer < L_OUT4) {
		if (v6) {
			memcpy(record->local6, v[FWPS_FIELD_INBOUND_IPPACKET_V6_IP_LOCAL_ADDRESS].value.byteArray16, 16);
			memcpy(record->remote6, v[FWPS_FIELD_INBOUND_IPPACKET_V6_IP_REMOTE_ADDRESS].value.byteArray16, 16);
		} else {
			record->local = v[FWPS_FIELD_INBOUND_IPPACKET_V4_IP_LOCAL_ADDRESS].value.uint32;
			record->remote = v[FWPS_FIELD_INBOUND_IPPACKET_V4_IP_REMOTE_ADDRESS].value.uint32;
		}
		record->address_type = v[FWPS_FIELD_INBOUND_IPPACKET_V4_IP_LOCAL_ADDRESS_TYPE].value.uint8;
		record->luid = *v[FWPS_FIELD_INBOUND_IPPACKET_V4_IP_LOCAL_INTERFACE].value.uint64;
		record->interface_index = v[FWPS_FIELD_INBOUND_IPPACKET_V4_INTERFACE_INDEX].value.uint32;
		record->flags = v[FWPS_FIELD_INBOUND_IPPACKET_V4_FLAGS].value.uint32;
		record->interface_type = v[FWPS_FIELD_INBOUND_IPPACKET_V4_INTERFACE_TYPE].value.uint32;
	} else {
		if (v6) {
			memcpy(record->local6, v[FWPS_FIELD_OUTBOUND_IPPACKET_V6_IP_LOCAL_ADDRESS].value.byteArray16, 16);
			memcpy(record->remote6, v[FWPS_FIELD_OUTBOUND_IPPACKET_V6_IP_REMOTE_ADDRESS].value.byteArray16, 16);
		} else {
			record->local = v[FWPS_FIELD_OUTBOUND_IPPACKET_V4_IP_LOCAL_ADDRESS].value.uint32;
			record->remote = v[FWPS_FIELD_OUTBOUND_IPPACKET_V4_IP_REMOTE_ADDRESS].value.uint32;
		}
		record->address_type = v[FWPS_FIELD_OUTBOUND_IPPACKET_V4_IP_LOCAL_ADDRESS_TYPE].value.uint8;
		record->luid = *v[FWPS_FIELD_OUTBOUND_IPPACKET_V4_IP_LOCAL_INTERFACE].value.uint64;
		record->interface_index = v[FWPS_FIELD_OUTBOUND_IPPACKET_V4_INTERFACE_INDEX].value.uint32;
		record->flags = v[FWPS_FIELD_OUTBOUND_IPPACKET_V4_FLAGS].value.uint32;
		record->interface_type = v[FWPS_FIELD_OUTBOUND_IPPACKET_V4_INTERFACE_TYPE].value.uint32;
	}
	for (; buffer; buffer = NET_BUFFER_NEXT_NB(buffer))
		record->buffers++;
	buffer = NET_BUFFER_LIST_FIRST_NB(list);
	record->size = NET_BUFFER_DATA_LENGTH(buffer);
	i = record->size < sizeof(record->data) ? record->size : sizeof(record->data);
	data = NdisGetDataBuffer(buffer, i, record->data, 1, 0);
	if (data && data != record->data)
		memcpy(record->data, data, i);
	add_record(record);

	if (filter->action.type == FWP_ACTION_CALLOUT_INSPECTION || !(out->rights & FWPS_RIGHT_ACTION_WRITE)) {
		/* a veto is still possible */
		if (action != A_HARD_BLOCK)
			return;
	}
	if (action >= A_CHANGE && (record->state == FWPS_PACKET_INJECTED_BY_SELF ||
				   record->state == FWPS_PACKET_PREVIOUSLY_INJECTED_BY_SELF))
		action = A_PERMIT;

	switch (action) {
	case A_CONTINUE:
		out->actionType = FWP_ACTION_CONTINUE;
		return;
	case A_HARD_PERMIT:
		out->rights &= ~FWPS_RIGHT_ACTION_WRITE;
		/* fall through */
	case A_PERMIT:
		out->actionType = FWP_ACTION_PERMIT;
		return;
	case A_HARD_BLOCK:
		out->rights &= ~FWPS_RIGHT_ACTION_WRITE;
		/* fall through */
	case A_BLOCK:
		out->actionType = FWP_ACTION_BLOCK;
		return;
	}

	if (layer < L_OUT4) {
		retreat = meta->ipHeaderSize;
		if (NdisRetreatNetBufferDataStart(buffer, retreat, 0, NULL)) {
			count(&state.failed);
			return;
		}
	}
	size = NET_BUFFER_DATA_LENGTH(buffer);
	if (action == A_CHANGE) {
		if ((work = create_work(size))) {
			data = NdisGetDataBuffer(buffer, size, work->data, 1, 0);
			if (data && data != work->data)
				memcpy(work->data, data, size);
			swap_words(work->data, size, meta->ipHeaderSize);
		}
		if (retreat)
			NdisAdvanceNetBufferDataStart(buffer, retreat, FALSE, NULL);
	} else if ((work = create_work(0))) {
		NTSTATUS status;

		if (action == A_CLONE)
			status = FwpsAllocateCloneNetBufferList0(list, NULL, NULL, 0, &work->list);
		else
			status = FwpsAllocateDeepCloneNetBufferList0(list, NULL, NULL, &work->list);
		if (status) {
			InterlockedExchange(&state.last_error, status);
			ExFreePoolWithTag(work, TAG);
			work = NULL;
			if (retreat)
				NdisAdvanceNetBufferDataStart(buffer, retreat, FALSE, NULL);
		} else {
			FwpsReferenceNetBufferList0(list, FALSE);
			work->original = list;
			work->advanced = retreat;
		}
	}
	if (!work) {
		count(&state.failed);
		return;
	}
	work->inbound = layer < L_OUT4;
	work->interface_index = record->interface_index;
	work->context = v6 << 16 | (0x100 + action);
	out->actionType = FWP_ACTION_BLOCK;
	out->rights &= ~FWPS_RIGHT_ACTION_WRITE;
	out->flags |= FWPS_CLASSIFY_OUT_FLAG_ABSORB;
	if (action == A_CHANGE)
		inject(work, v6);
	else
		queue_work(work);
}

static void NTAPI classify1(const FWPS_INCOMING_VALUES0 *values, const FWPS_INCOMING_METADATA_VALUES0 *meta,
			    void *layer_data, const void *context, const FWPS_FILTER1 *filter, UINT64 flow,
			    FWPS_CLASSIFY_OUT0 *out)
{
	classify(values, meta, layer_data, (const FWPS_FILTER0 *)filter, flow, out);
}

static NTSTATUS NTAPI notify(FWPS_CALLOUT_NOTIFY_TYPE type, const GUID *key, FWPS_FILTER0 *filter)
{
	switch (type) {
	case FWPS_CALLOUT_NOTIFY_ADD_FILTER:
		if (key && filter->filterId)
			count(&state.added);
		break;
	case FWPS_CALLOUT_NOTIFY_DELETE_FILTER:
		if (filter->filterId)
			count(&state.deleted);
		break;
	case FWPS_CALLOUT_NOTIFY_ADD_FILTER_POST_COMMIT:
		count(&state.committed);
		break;
	default:
		break;
	}
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI notify1(FWPS_CALLOUT_NOTIFY_TYPE type, const GUID *key, FWPS_FILTER1 *filter)
{
	return notify(type, key, (FWPS_FILTER0 *)filter);
}

static NTSTATUS unregister_callouts(ULONG mask)
{
	NTSTATUS status, ret = STATUS_SUCCESS;
	int i;

	for (i = 0; i < LAYERS; i++) {
		if (!state.ids[i] || !(mask & 1 << i))
			continue;
		status = i & 1 ? FwpsCalloutUnregisterById0(state.ids[i]) : FwpsCalloutUnregisterByKey0(&keys[i]);
		if (status)
			ret = status;
		state.ids[i] = 0;
	}
	if (mask == ~0u)
		registered = FALSE;
	return ret;
}

static NTSTATUS register_callouts(ULONG version, ULONG all_flags, ULONG conditional)
{
	NTSTATUS status = STATUS_SUCCESS;
	int i;

	if (registered)
		return STATUS_INVALID_DEVICE_STATE;
	RtlZeroMemory(&state, sizeof(state));
	registered = TRUE;
	for (i = 0; i < LAYERS && !status; i++) {
		ULONG flags = all_flags | (conditional & 1 << i ? FWP_CALLOUT_FLAG_CONDITIONAL_ON_FLOW : 0);
		FWPS_CALLOUT0 callout0 = { keys[i], flags, classify, notify, flow_deleted };
		FWPS_CALLOUT1 callout1 = { keys[i], flags, classify1, notify1, flow_deleted };
		FWPS_CALLOUT2 callout2 = { keys[i], flags, (FWPS_CALLOUT_CLASSIFY_FN2)classify1,
					   (FWPS_CALLOUT_NOTIFY_FN2)notify1, flow_deleted };

		if (version == 0)
			status = FwpsCalloutRegister0(device, &callout0, (UINT32 *)&state.ids[i]);
		else if (version == 1)
			status = FwpsCalloutRegister1(device, &callout1, (UINT32 *)&state.ids[i]);
		else
			status = FwpsCalloutRegister2(device, &callout2, (UINT32 *)&state.ids[i]);
	}
	if (status)
		unregister_callouts(~0u);
	return status;
}

/*
 * things that can be tested without packets
 */

static struct selftest *test;

static void check(int ok, int line, const char *what)
{
	char *p = test->text, *end = p + sizeof(test->text) - 1;

	test->checks++;
	if (ok)
		return;
	test->failures++;
	while (*p)
		p++;
	if (p + strlen(what) + 13 > end)
		return;
	*p++ = '0' + line / 1000 % 10;
	*p++ = '0' + line / 100 % 10;
	*p++ = '0' + line / 10 % 10;
	*p++ = '0' + line % 10;
	*p++ = ':';
	*p++ = ' ';
	while (*what)
		*p++ = *what++;
	*p++ = '\n';
	*p = 0;
}
#define CHECK(cond) check(!!(cond), __LINE__, #cond)

static LONG state_calls;

static void NTAPI state_changed(void *context, FWPM_SERVICE_STATE new_state)
{
	InterlockedIncrement(&state_calls);
}

static void test_engine(void)
{
	static const GUID sublayer_key = { 0x6c737766, 0x7465, 0x7374, { 0x73, 0x75, 0x62, 0x6c, 0x61, 0x79, 0x65, 1 } };
	FWPM_SESSION0 session = { .flags = FWPM_SESSION_FLAG_DYNAMIC };
	FWPM_SUBLAYER0 sublayer = { .subLayerKey = sublayer_key, .weight = 7 }, *found;
	FWPM_FILTER0 filter = { { 0 } }, *found_filter;
	FWPM_CALLOUT0 callout = { { 0 } };
	HANDLE engine, subscription;
	UINT32 id = 0;
	UINT64 filter_id;
	int i;

	CHECK(FwpmBfeStateGet0() == FWPM_SERVICE_RUNNING);
	CHECK(FwpmBfeStateSubscribeChanges0(device, state_changed, NULL, &subscription) == STATUS_SUCCESS);
	CHECK(FwpmBfeStateUnsubscribeChanges0(subscription) == STATUS_SUCCESS);
	CHECK(!state_calls);

	CHECK(FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, &session, &engine) == STATUS_SUCCESS);
	CHECK(FwpmSubLayerGetByKey0(engine, &sublayer_key, &found) == STATUS_FWP_SUBLAYER_NOT_FOUND);
	sublayer.displayData.name = (WCHAR *)L"test of a driver";
	CHECK(FwpmTransactionBegin0(engine, 0) == STATUS_SUCCESS);
	CHECK(FwpmSubLayerAdd0(engine, &sublayer, NULL) == STATUS_SUCCESS);
	callout.calloutKey = sublayer_key;
	callout.displayData.name = (WCHAR *)L"test of a driver";
	callout.applicableLayer = FWPM_LAYER_OUTBOUND_IPPACKET_V4;
	CHECK(FwpmCalloutAdd0(engine, &callout, NULL, &id) == STATUS_SUCCESS);
	CHECK(id);
	filter.displayData.name = (WCHAR *)L"test of a driver";
	filter.layerKey = FWPM_LAYER_OUTBOUND_IPPACKET_V4;
	filter.subLayerKey = sublayer_key;
	filter.action.type = FWP_ACTION_CALLOUT_INSPECTION;
	filter.action.calloutKey = sublayer_key;
	filter.rawContext = 0x123456789abcull;
	CHECK(FwpmFilterAdd0(engine, &filter, NULL, &filter_id) == STATUS_SUCCESS);
	CHECK(FwpmTransactionCommit0(engine) == STATUS_SUCCESS);
	CHECK(FwpmTransactionCommit0(engine) == STATUS_FWP_NO_TXN_IN_PROGRESS);
	CHECK(FwpmFilterGetById0(engine, filter_id, &found_filter) == STATUS_SUCCESS);
	CHECK(found_filter->rawContext == 0x123456789abcull);
	FwpmFreeMemory0((void **)&found_filter);
	CHECK(FwpmEngineClose0(engine) == STATUS_SUCCESS);

	/* everything belongs to the session */
	CHECK(FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, NULL, &engine) == STATUS_SUCCESS);
	CHECK(FwpmSubLayerGetByKey0(engine, &sublayer_key, &found) == STATUS_FWP_SUBLAYER_NOT_FOUND);
	CHECK(FwpmFilterGetById0(engine, filter_id, &found_filter) == STATUS_FWP_FILTER_NOT_FOUND);
	CHECK(FwpmEngineClose0(engine) == STATUS_SUCCESS);

	/* more than one with the same key */
	for (i = 0; i < 2; i++) {
		FWPS_CALLOUT1 callout1 = { sublayer_key, 0, classify1, notify1, NULL };
		UINT32 id2 = 0;

		CHECK(FwpsCalloutRegister1(device, &callout1, &id) == STATUS_SUCCESS);
		CHECK(FwpsCalloutRegister1(device, &callout1, &id2) == STATUS_FWP_ALREADY_EXISTS);
		CHECK(FwpsCalloutUnregisterById0(id) == STATUS_SUCCESS);
		CHECK(FwpsCalloutUnregisterById0(id) == STATUS_FWP_CALLOUT_NOT_FOUND);
		CHECK(FwpsCalloutUnregisterByKey0(&sublayer_key) == STATUS_FWP_CALLOUT_NOT_FOUND);
	}
}

static int same_data(NET_BUFFER_LIST *list, const UCHAR *data, ULONG size)
{
	UCHAR buffer[256], *p;
	ULONG i;

	if (NET_BUFFER_DATA_LENGTH(NET_BUFFER_LIST_FIRST_NB(list)) != size)
		return 0;
	if (!(p = NdisGetDataBuffer(NET_BUFFER_LIST_FIRST_NB(list), size, buffer, 1, 0)))
		return 0;
	for (i = 0; i < size; i++)
		if (p[i] != data[i])
			return 0;
	return 1;
}

static void test_lists(void)
{
	NET_BUFFER_LIST *clone, *deep, *plain;
	HANDLE handle, context = (HANDLE)1;
	struct work *work;
	int i;

	CHECK(work = create_work(100));
	if (!work)
		return;
	for (i = 0; i < 100; i++)
		work->data[i] = i * 3;
	CHECK(same_data(work->list, work->data, 100));
	CHECK(FwpsQueryPacketInjectionState0(injection[0], work->list, &context) == FWPS_PACKET_NOT_INJECTED);

	CHECK(FwpsAllocateCloneNetBufferList0(work->list, NULL, NULL, 0, &clone) == STATUS_SUCCESS);
	CHECK(clone->ParentNetBufferList == work->list);
	CHECK(same_data(clone, work->data, 100));
	CHECK(FwpsAllocateDeepCloneNetBufferList0(work->list, NULL, NULL, &deep) == STATUS_SUCCESS);
	CHECK(same_data(deep, work->data, 100));
	work->data[7] = 0xff;
	CHECK(same_data(clone, work->data, 100));	/* the same memory */
	CHECK(!same_data(deep, work->data, 100));	/* its own */
	work->data[7] = 21;
	CHECK(same_data(deep, work->data, 100));
	FwpsFreeCloneNetBufferList0(clone, 0);
	FwpsFreeCloneNetBufferList0(deep, 0);

	/* lists that NDIS has made */
	plain = NdisAllocateNetBufferAndNetBufferList(pool, 0, 0, work->mdl, 10, 50);
	CHECK(plain != NULL);
	if (plain) {
		CHECK(FwpsQueryPacketInjectionState0(injection[0], plain, NULL) == FWPS_PACKET_NOT_INJECTED);
		CHECK(same_data(plain, work->data + 10, 50));
		NdisFreeNetBufferList(plain);
	}
	free_work(work);

	CHECK(FwpsInjectionHandleCreate0(AF_INET, FWPS_INJECTION_TYPE_NETWORK, &handle) == STATUS_SUCCESS);
	CHECK(handle != NULL);
	CHECK(FwpsInjectionHandleDestroy0(handle) == STATUS_SUCCESS);
}

/*
 * the rest of a driver
 */

static NTSTATUS inject_from_user(const struct injection *in, ULONG size)
{
	struct work *work;

	if (size < FIELD_OFFSET(struct injection, data) || size - FIELD_OFFSET(struct injection, data) < in->size)
		return STATUS_INVALID_PARAMETER;
	if (!(work = create_work(in->size)))
		return STATUS_NO_MEMORY;
	memcpy(work->data, in->data, in->size);
	work->inbound = in->inbound;
	work->interface_index = in->interface_index;
	work->context = 0x55;
	return inject(work, in->data[0] >> 4 == 6);
}

static NTSTATUS NTAPI ioctl(DEVICE_OBJECT *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out = stack->Parameters.DeviceIoControl.OutputBufferLength, size = 0;
	void *buffer = irp->AssociatedIrp.SystemBuffer;
	NTSTATUS status = STATUS_INVALID_PARAMETER;
	KIRQL irql;

	switch (stack->Parameters.DeviceIoControl.IoControlCode) {
	case IOCTL_REGISTER: {
		struct registration *r = buffer;

		if (in >= sizeof(*r))
			status = register_callouts(r->version, r->flags, r->conditional);
		break;
	}
	case IOCTL_UNREGISTER:
		status = unregister_callouts(in >= sizeof(ULONG) ? *(ULONG *)buffer : ~0u);
		break;
	case IOCTL_RECORDS:
		KeAcquireSpinLock(&lock, &irql);
		size = record_count * sizeof(struct record);
		if (size > out)
			size = out - out % sizeof(struct record);
		memcpy(buffer, records, size);
		record_count = 0;
		KeReleaseSpinLock(&lock, irql);
		status = STATUS_SUCCESS;
		break;
	case IOCTL_STATE:
		if (out < sizeof(state))
			break;
		*(struct state *)buffer = state;
		size = sizeof(state);
		status = STATUS_SUCCESS;
		break;
	case IOCTL_INJECT:
		status = inject_from_user(buffer, in);
		break;
	case IOCTL_SELFTEST:
		if (out < sizeof(*test))
			break;
		test = buffer;
		RtlZeroMemory(test, sizeof(*test));
		test_engine();
		test_lists();
		size = sizeof(*test);
		status = STATUS_SUCCESS;
		break;
	}
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = size;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static NTSTATUS NTAPI create_close(DEVICE_OBJECT *dev, IRP *irp)
{
	irp->IoStatus.Status = STATUS_SUCCESS;
	irp->IoStatus.Information = 0;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return STATUS_SUCCESS;
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	unregister_callouts(~0u);
	stop = TRUE;
	KeSetEvent(&queue_event, 0, FALSE);
	KeWaitForSingleObject(&thread_done, Executive, KernelMode, FALSE, NULL);
	FwpsInjectionHandleDestroy0(transport_injection[0]);
	FwpsInjectionHandleDestroy0(transport_injection[1]);
	FwpsInjectionHandleDestroy0(injection[0]);
	FwpsInjectionHandleDestroy0(injection[1]);
	NdisFreeNetBufferListPool(pool);
	IoDeleteSymbolicLink(&link_name);
	IoDeleteDevice(device);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NET_BUFFER_LIST_POOL_PARAMETERS params;
	HANDLE handle;
	NTSTATUS status;

	KeInitializeSpinLock(&lock);
	InitializeListHead(&queue);
	KeInitializeEvent(&queue_event, SynchronizationEvent, FALSE);
	KeInitializeEvent(&thread_done, NotificationEvent, FALSE);

	RtlInitUnicodeString(&device_name, L"\\Device\\" TESTWFP_NAME);
	RtlInitUnicodeString(&link_name, L"\\DosDevices\\" TESTWFP_NAME);
	if ((status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device)))
		return status;
	if ((status = IoCreateSymbolicLink(&link_name, &device_name)))
		goto failed_link;

	RtlZeroMemory(&params, sizeof(params));
	params.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
	params.Header.Revision = 1;
	params.Header.Size = sizeof(params);
	params.fAllocateNetBuffer = TRUE;
	params.PoolTag = TAG;
	status = STATUS_NO_MEMORY;
	if (!(pool = NdisAllocateNetBufferListPool(NULL, &params)))
		goto failed_pool;
	if ((status = FwpsInjectionHandleCreate0(AF_INET, FWPS_INJECTION_TYPE_NETWORK, &injection[0])))
		goto failed_handle;
	if ((status = FwpsInjectionHandleCreate0(AF_INET6, FWPS_INJECTION_TYPE_NETWORK, &injection[1])))
		goto failed_handle2;
	if ((status = FwpsInjectionHandleCreate0(AF_INET, FWPS_INJECTION_TYPE_TRANSPORT, &transport_injection[0])))
		goto failed_handle3;
	if ((status = FwpsInjectionHandleCreate0(AF_INET6, FWPS_INJECTION_TYPE_TRANSPORT, &transport_injection[1])))
		goto failed_handle4;
	if ((status = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL, thread, NULL)))
		goto failed_thread;
	ZwClose(handle);

	driver->MajorFunction[IRP_MJ_CREATE] = create_close;
	driver->MajorFunction[IRP_MJ_CLOSE] = create_close;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ioctl;
	driver->DriverUnload = unload;
	return STATUS_SUCCESS;

failed_thread:
	FwpsInjectionHandleDestroy0(transport_injection[1]);
failed_handle4:
	FwpsInjectionHandleDestroy0(transport_injection[0]);
failed_handle3:
	FwpsInjectionHandleDestroy0(injection[1]);
failed_handle2:
	FwpsInjectionHandleDestroy0(injection[0]);
failed_handle:
	NdisFreeNetBufferListPool(pool);
failed_pool:
	IoDeleteSymbolicLink(&link_name);
failed_link:
	IoDeleteDevice(device);
	return status;
}
