// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A filter driver for network adapters.  It sees all frames in both directions and
 * does with some of them what netfilter.c tells it.  Its name is that of its
 * service, so that there can be two.
 */
#include <ntifs.h>
#include <stdio.h>
#define NDIS_SUPPORT_NDIS6 1
#include "types.h"	/* of wfpcompat */
#include "ndis.h"
#include "testlwf.h"

#define TAG 'fwsl'
#define MAX_FRAMES 6000
#define FRONT 24	/* bytes in front of the data in the first buffer */
#define PRIVATE_STATUS ((NDIS_STATUS)0x40010999)
#define CANCEL_ID ((void *)(ULONG_PTR)0x47110815)

struct frame {
	LIST_ENTRY entry;
	struct lwf_frame info;
};

struct module {
	struct module_info info;
	NDIS_HANDLE handle;
	struct lwf_rule rules[2];
	ULONG options;
	LIST_ENTRY frames;
	ULONG frame_count;
	NET_BUFFER_LIST *kept[2], **kept_end[2];
	NDIS_HANDLE pause_work, restart_work, oid_work;
	/* a request from the program */
	KEVENT oid_done;
	NDIS_STATUS oid_status;
	/* one from above that waits */
	NDIS_OID_REQUEST *waiting;
};

/* frames that the program sends */
struct sending {
	LONG pending;
	KEVENT done;
	ULONG completed, failed;
	NDIS_STATUS status;
};

/* what our own lists have */
struct context {
	struct sending *sending;
	void *unused;
};
C_ASSERT(sizeof(struct context) == MEMORY_ALLOCATION_ALIGNMENT);

static DEVICE_OBJECT *device;
static DRIVER_OBJECT *this_driver;
static WCHAR service[40], device_buffer[60], link_buffer[60];
static UNICODE_STRING device_name, link_name;
static NDIS_HANDLE driver_handle, list_pool, buffer_pool;
static KSPIN_LOCK lock;
static struct module modules[MAX_MODULES];
static BOOLEAN fail_attach;

static void bad(struct module *m, const char *text, ULONG value)
{
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	if (!m->info.bad++)
		_snprintf(m->info.bad_text, sizeof(m->info.bad_text) - 1, "%s (%#lx)", text, value);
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

static void check_irql(struct module *m, ULONG flags)
{
	/* the flag for this is the same for all */
	if ((KeGetCurrentIrql() == DISPATCH_LEVEL) != !!(flags & NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL))
		bad(m, "wrong IRQL", flags);
}

/* --- our own frames --- */

static MDL *make_mdls(UCHAR *data, ULONG size, ULONG parts)
{
	MDL *first = NULL, **last = &first;
	ULONG i, piece;

	for (i = 0; i < parts; i++) {
		piece = i == parts - 1 ? size : size / (parts - i);
		if (!(*last = NdisAllocateMdl(driver_handle, data, piece)))
			break;
		data += piece;
		size -= piece;
		last = &(*last)->Next;
	}
	return first;
}

static NET_BUFFER_LIST *new_list(struct module *m, const void *data, ULONG length, ULONG parts, struct sending *sending)
{
	UCHAR *copy = allocate(FRONT + length);
	NET_BUFFER_LIST *list;

	RtlFillMemory(copy, FRONT, 0xee);
	RtlCopyMemory(copy + FRONT, data, length);
	list = NdisAllocateNetBufferAndNetBufferList(list_pool, sizeof(struct context), 0,
						     make_mdls(copy, FRONT + length, parts), FRONT, length);
	NET_BUFFER_LIST_FIRST_NB(list)->ProtocolReserved[0] = copy;
	((struct context *)NET_BUFFER_LIST_CONTEXT_DATA_START(list))->sending = sending;
	list->SourceHandle = m->handle;
	InterlockedIncrement((LONG *)&m->info.own_pending);
	return list;
}

static void add_buffer(NET_BUFFER_LIST *list, const void *data, ULONG length, ULONG parts)
{
	UCHAR *copy = allocate(FRONT + length);
	NET_BUFFER *nb, *last = NET_BUFFER_LIST_FIRST_NB(list);

	RtlCopyMemory(copy + FRONT, data, length);
	nb = NdisAllocateNetBuffer(buffer_pool, make_mdls(copy, FRONT + length, parts), FRONT, length);
	nb->ProtocolReserved[0] = copy;
	while (NET_BUFFER_NEXT_NB(last))
		last = NET_BUFFER_NEXT_NB(last);
	NET_BUFFER_NEXT_NB(last) = nb;
}

static void free_list(struct module *m, NET_BUFFER_LIST *list)
{
	struct sending *sending = ((struct context *)NET_BUFFER_LIST_CONTEXT_DATA_START(list))->sending;
	NET_BUFFER *nb, *next, *first = NET_BUFFER_LIST_FIRST_NB(list);
	NDIS_STATUS status = NET_BUFFER_LIST_STATUS(list);
	BOOLEAN last = FALSE;
	ULONG count = 0;
	KIRQL irql;

	if (list->SourceHandle != m->handle)
		bad(m, "frame of somebody else", 0);
	for (nb = first; nb; nb = next) {
		UCHAR *data = nb->ProtocolReserved[0];
		MDL *mdl, *next_mdl;

		next = NET_BUFFER_NEXT_NB(nb);
		if (NET_BUFFER_DATA_OFFSET(nb) != FRONT)
			bad(m, "a frame has another start now", NET_BUFFER_DATA_OFFSET(nb));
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
	NdisFreeNetBufferList(list);
	if (sending) {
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
	InterlockedDecrement((LONG *)&m->info.own_pending);
}

/* --- frames --- */

static void pass_on(struct module *m, ULONG outgoing, NET_BUFFER_LIST *lists, NDIS_PORT_NUMBER port)
{
	ULONG flags = KeGetCurrentIrql() == DISPATCH_LEVEL ? 1 : 0, count = 0;
	NET_BUFFER_LIST *list;

	if (!lists)
		return;
	for (list = lists; list; list = NET_BUFFER_LIST_NEXT_NBL(list))
		count++;
	if (outgoing)
		NdisFSendNetBufferLists(m->handle, lists, port, flags);
	else
		NdisFIndicateReceiveNetBufferLists(m->handle, lists, port, count, flags);
}

/* frames that others are done with, and those that we don't want to have */
static void give_back(struct module *m, ULONG outgoing, NET_BUFFER_LIST *lists, ULONG flags)
{
	NET_BUFFER_LIST *list, *next, *others = NULL, **last = &others;

	for (list = lists; list; list = next) {
		next = NET_BUFFER_LIST_NEXT_NBL(list);
		NET_BUFFER_LIST_NEXT_NBL(list) = NULL;
		if (NdisGetPoolFromNetBufferList(list) == list_pool) {
			free_list(m, list);
			continue;
		}
		InterlockedIncrement((LONG *)&m->info.given_back[outgoing]);
		*last = list;
		last = &NET_BUFFER_LIST_NEXT_NBL(list);
	}
	if (!others)
		return;
	if (outgoing)
		NdisFSendNetBufferListsComplete(m->handle, others, flags);
	else
		NdisFReturnNetBufferLists(m->handle, others, flags);
}

/* returns the UDP packet in it, or NULL */
static UCHAR *find_udp(UCHAR *data, ULONG length, USHORT port)
{
	if (!port || length < 42 || data[12] != 8 || data[13] || data[14] != 0x45 || data[23] != 17 || (data[20] & 0x1f))
		return NULL;
	data += 34;
	return (data[0] << 8 | data[1]) == port || (data[2] << 8 | data[3]) == port ? data : NULL;
}

static ULONG get_action(struct module *m, ULONG outgoing, NET_BUFFER_LIST *list)
{
	NET_BUFFER *nb = NET_BUFFER_LIST_FIRST_NB(list);
	ULONG length = NET_BUFFER_DATA_LENGTH(nb), size = min(length, sizeof(((struct lwf_frame *)0)->data));
	const struct lwf_rule *rule = &m->rules[outgoing];
	struct frame *frame;
	UCHAR *data;
	KIRQL irql;
	MDL *mdl;

	InterlockedIncrement((LONG *)&m->info.frames[outgoing]);
	if (NET_BUFFER_NEXT_NB(nb) && !outgoing)
		bad(m, "more than one frame in a list", 0);
	if (length < 14 || length > 65550) {
		bad(m, "strange length", length);
		return RULE_PASS;
	}
	if (!list->SourceHandle)
		bad(m, "no source", 0);
	if (!(frame = allocate(sizeof(*frame))))
		return RULE_PASS;
	data = NdisGetDataBuffer(nb, size, frame->info.data, 1, 0);
	if (!data)
		bad(m, "no data", length);
	else if (data != frame->info.data)
		RtlCopyMemory(frame->info.data, data, size);
	data = frame->info.data;
	if ((data[12] != TYPE_TEST >> 8 || data[13] != (TYPE_TEST & 0xff)) && !find_udp(data, size, rule->port)) {
		ExFreePoolWithTag(frame, TAG);
		return RULE_PASS;
	}
	frame->info.length = length;
	frame->info.outgoing = outgoing;
	frame->info.type = PtrToUlong(NET_BUFFER_LIST_INFO(list, NetBufferListFrameType));
	for (mdl = NET_BUFFER_CURRENT_MDL(nb); mdl; mdl = mdl->Next)
		frame->info.parts++;
	KeAcquireSpinLock(&lock, &irql);
	if (m->frame_count < MAX_FRAMES) {
		InsertTailList(&m->frames, &frame->entry);
		m->frame_count++;
		frame = NULL;
	}
	KeReleaseSpinLock(&lock, irql);
	if (frame)
		ExFreePoolWithTag(frame, TAG);
	return rule->action;
}

static void change(struct module *m, ULONG outgoing, NET_BUFFER_LIST *list)
{
	NET_BUFFER *nb = NET_BUFFER_LIST_FIRST_NB(list);
	ULONG length = NET_BUFFER_DATA_LENGTH(nb);
	UCHAR *udp, *data = NdisGetDataBuffer(nb, length, NULL, 1, 0);

	if (!data) {
		bad(m, "a frame is in pieces", length);
		return;
	}
	if ((udp = find_udp(data, length, m->rules[outgoing].port))) {
		udp[6] = udp[7] = 0;	/* no checksum */
		length = 34 + (udp[4] << 8 | udp[5]);	/* the frame can be longer */
	}
	data[length - 1] = m->rules[outgoing].value;
}

static NET_BUFFER_LIST *copy_list(struct module *m, NET_BUFFER_LIST *list, BOOLEAN answer)
{
	NET_BUFFER *nb = NET_BUFFER_LIST_FIRST_NB(list);
	ULONG i, length = NET_BUFFER_DATA_LENGTH(nb);
	UCHAR *buffer = allocate(length), *data = NdisGetDataBuffer(nb, length, buffer, 1, 0), other;
	NET_BUFFER_LIST *ret;

	if (data != buffer)
		RtlCopyMemory(buffer, data, length);
	if (answer) {
		for (i = 0; i < 6; i++) {
			other = buffer[i];
			buffer[i] = buffer[i + 6];
			buffer[i + 6] = other;
		}
	}
	ret = new_list(m, buffer, length, 1, NULL);
	NET_BUFFER_LIST_INFO(ret, NetBufferListFrameType) = NET_BUFFER_LIST_INFO(list, NetBufferListFrameType);
	ExFreePoolWithTag(buffer, TAG);
	return ret;
}

static void handle_frames(struct module *m, ULONG outgoing, NET_BUFFER_LIST *lists, NDIS_PORT_NUMBER port, ULONG flags)
{
	BOOLEAN only_copy = !outgoing && (flags & NDIS_RECEIVE_FLAGS_RESOURCES);
	NET_BUFFER_LIST *pass = NULL, **pass_end = &pass, *done = NULL, **done_end = &done;
	NET_BUFFER_LIST *back = NULL, **back_end = &back, *list, *next, *copy;
	ULONG action;
	KIRQL irql;

#define ADD(where, l) do { \
	NET_BUFFER_LIST_NEXT_NBL(l) = NULL; \
	*where##_end = l; \
	where##_end = &NET_BUFFER_LIST_NEXT_NBL(l); \
} while (0)

	check_irql(m, flags);
	if (!m->info.running)
		bad(m, "frames while it is paused", outgoing);
	if (port)
		bad(m, "wrong port", port);
	for (list = lists; list; list = next) {
		next = NET_BUFFER_LIST_NEXT_NBL(list);
		action = get_action(m, outgoing, list);
		if (only_copy) {
			/* the lists have to stay as they are */
			m->info.resources++;
			if (action == RULE_DROP || action == RULE_ANSWER)
				continue;
			copy = copy_list(m, list, FALSE);
			if (action == RULE_CHANGE)
				change(m, outgoing, copy);
			ADD(pass, copy);
			continue;
		}
		switch (action) {
		case RULE_CHANGE:
			change(m, outgoing, list);
			/* fall through */
		case RULE_PASS:
			ADD(pass, list);
			break;
		case RULE_COPY:
			copy = copy_list(m, list, FALSE);
			ADD(pass, copy);
			ADD(done, list);
			break;
		case RULE_TWICE:
			copy = copy_list(m, list, FALSE);
			ADD(pass, list);
			ADD(pass, copy);
			break;
		case RULE_KEEP:
			NET_BUFFER_LIST_NEXT_NBL(list) = NULL;
			KeAcquireSpinLock(&lock, &irql);
			*m->kept_end[outgoing] = list;
			m->kept_end[outgoing] = &NET_BUFFER_LIST_NEXT_NBL(list);
			m->info.kept++;
			KeReleaseSpinLock(&lock, irql);
			break;
		case RULE_ANSWER:
			copy = copy_list(m, list, TRUE);
			ADD(back, copy);
			/* fall through */
		default:
			ADD(done, list);
			break;
		}
	}
	pass_on(m, outgoing, pass, port);
	pass_on(m, !outgoing, back, port);
	if (done)
		give_back(m, outgoing, done, flags & 1);
}

static NET_BUFFER_LIST *take_kept(struct module *m, ULONG outgoing)
{
	NET_BUFFER_LIST *ret, *list;
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	ret = m->kept[outgoing];
	m->kept[outgoing] = NULL;
	m->kept_end[outgoing] = &m->kept[outgoing];
	for (list = ret; list; list = NET_BUFFER_LIST_NEXT_NBL(list))
		m->info.kept--;
	KeReleaseSpinLock(&lock, irql);
	return ret;
}

static void NTAPI filter_send(NDIS_HANDLE context, NET_BUFFER_LIST *lists, NDIS_PORT_NUMBER port, ULONG flags)
{
	handle_frames(context, 1, lists, port, flags);
}

static void NTAPI filter_send_complete(NDIS_HANDLE context, NET_BUFFER_LIST *lists, ULONG flags)
{
	check_irql(context, flags);
	give_back(context, 1, lists, flags);
}

static void NTAPI filter_receive(NDIS_HANDLE context, NET_BUFFER_LIST *lists, NDIS_PORT_NUMBER port, ULONG count, ULONG flags)
{
	NET_BUFFER_LIST *list;

	for (list = lists; list; list = NET_BUFFER_LIST_NEXT_NBL(list))
		count--;
	if (count)
		bad(context, "wrong number of frames", count);
	handle_frames(context, 0, lists, port, flags);
}

static void NTAPI filter_return(NDIS_HANDLE context, NET_BUFFER_LIST *lists, ULONG flags)
{
	check_irql(context, flags);
	give_back(context, 0, lists, flags);
}

static void NTAPI filter_cancel_send(NDIS_HANDLE context, void *id)
{
	struct module *m = context;

	if (id == CANCEL_ID)
		m->info.cancels++;
	NdisFCancelSendNetBufferLists(m->handle, id);
}

static void send_frames(struct module *m, struct lwf_send *req)
{
	NET_BUFFER_LIST *first = NULL, **last = &first, *list, *next;
	ULONG i, j, flags = 0, count = req->lists;
	struct sending sending;
	LARGE_INTEGER timeout;
	KIRQL irql = 0;

	RtlZeroMemory(&sending, sizeof(sending));
	KeInitializeEvent(&sending.done, NotificationEvent, FALSE);
	sending.pending = req->lists * req->buffers;
	for (i = 0; i < req->lists; i++) {
		for (j = 0; j < req->buffers; j++) {
			if (req->lists * req->buffers > 1)
				req->data[14] = i * req->buffers + j;
			if (!j)
				*last = new_list(m, req->data, req->length, req->parts, &sending);
			else
				add_buffer(*last, req->data, req->length, req->parts);
		}
		if (req->flags & SEND_UP)
			NET_BUFFER_LIST_INFO(*last, NetBufferListFrameType) = ULongToPtr(req->data[13] << 8 | req->data[12]);
		last = &NET_BUFFER_LIST_NEXT_NBL(*last);
	}
	if (req->flags & SEND_AT_DISPATCH) {
		flags = 1;
		KeRaiseIrql(DISPATCH_LEVEL, &irql);
	}
	if (!(req->flags & SEND_UP)) {
		NdisFSendNetBufferLists(m->handle, first, 0, flags);
	} else if (req->flags & SEND_RESOURCES) {
		NdisFIndicateReceiveNetBufferLists(m->handle, first, 0, count, flags | NDIS_RECEIVE_FLAGS_RESOURCES);
		for (list = first; list; list = next) {
			next = NET_BUFFER_LIST_NEXT_NBL(list);
			free_list(m, list);
			count--;
		}
		if (count)
			bad(m, "the lists have changed", count);
	} else {
		NdisFIndicateReceiveNetBufferLists(m->handle, first, 0, count, flags);
	}
	if (req->flags & SEND_AT_DISPATCH)
		KeLowerIrql(irql);
	timeout.QuadPart = -100000000;	/* 10 s */
	if (KeWaitForSingleObject(&sending.done, Executive, KernelMode, FALSE, &timeout))
		bad(m, "sending takes too long", sending.pending);
	req->status = sending.status;
	req->completed = sending.completed;
	req->failed = sending.failed;
}

/* --- requests --- */

static void finish_clone(struct module *m, NDIS_OID_REQUEST *request, NDIS_OID_REQUEST *clone)
{
	switch (request->RequestType) {
	case NdisRequestQueryInformation:
	case NdisRequestQueryStatistics:
		request->DATA.QUERY_INFORMATION.BytesWritten = clone->DATA.QUERY_INFORMATION.BytesWritten;
		request->DATA.QUERY_INFORMATION.BytesNeeded = clone->DATA.QUERY_INFORMATION.BytesNeeded;
		break;
	case NdisRequestSetInformation:
		request->DATA.SET_INFORMATION.BytesRead = clone->DATA.SET_INFORMATION.BytesRead;
		request->DATA.SET_INFORMATION.BytesNeeded = clone->DATA.SET_INFORMATION.BytesNeeded;
		break;
	default:
		break;
	}
	NdisFreeCloneOidRequest(m->handle, clone);
}

static NDIS_STATUS pass_request(struct module *m, NDIS_OID_REQUEST *request)
{
	NDIS_OID_REQUEST *clone;
	NDIS_STATUS status;

	if ((status = NdisAllocateCloneOidRequest(m->handle, request, TAG, &clone)))
		return status;
	clone->SourceReserved[0] = request;
	status = NdisFOidRequest(m->handle, clone);
	if (status != NDIS_STATUS_PENDING)
		finish_clone(m, request, clone);
	return status;
}

static void NTAPI pass_request_later(void *context, NDIS_HANDLE work)
{
	struct module *m = context;
	NDIS_OID_REQUEST *request = m->waiting;
	NDIS_STATUS status;

	m->waiting = NULL;
	status = pass_request(m, request);
	if (status != NDIS_STATUS_PENDING)
		NdisFOidRequestComplete(m->handle, request, status);
}

static NDIS_STATUS NTAPI filter_oid(NDIS_HANDLE context, NDIS_OID_REQUEST *request)
{
	static const char description[] = "answer of testlwf";
	NDIS_OID oid = request->DATA.QUERY_INFORMATION.Oid;
	struct module *m = context;

	m->info.oids_seen++;
	if (request->RequestType == NdisRequestSetInformation) {
		if (oid == OID_GEN_CURRENT_PACKET_FILTER)
			m->info.packet_filter = *(ULONG *)request->DATA.SET_INFORMATION.InformationBuffer;
		if (oid == OID_802_3_MULTICAST_LIST)
			m->info.multicast_bytes = request->DATA.SET_INFORMATION.InformationBufferLength;
	} else if ((m->options & OPT_ANSWER_OID) && oid == OID_GEN_VENDOR_DESCRIPTION) {
		request->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(description);
		if (request->DATA.QUERY_INFORMATION.InformationBufferLength < sizeof(description))
			return NDIS_STATUS_INVALID_LENGTH;
		RtlCopyMemory(request->DATA.QUERY_INFORMATION.InformationBuffer, description, sizeof(description));
		request->DATA.QUERY_INFORMATION.BytesWritten = sizeof(description);
		return NDIS_STATUS_SUCCESS;
	}
	if (!(m->options & OPT_PEND_OID))
		return pass_request(m, request);
	if (m->waiting)
		bad(m, "two requests at once", oid);
	m->waiting = request;
	NdisQueueIoWorkItem(m->oid_work, pass_request_later, m);
	return NDIS_STATUS_PENDING;
}

static void NTAPI filter_oid_complete(NDIS_HANDLE context, NDIS_OID_REQUEST *request, NDIS_STATUS status)
{
	NDIS_OID_REQUEST *original = request->SourceReserved[0];
	struct module *m = context;

	if (original) {
		finish_clone(m, original, request);
		NdisFOidRequestComplete(m->handle, original, status);
		return;
	}
	m->oid_status = status;
	KeSetEvent(&m->oid_done, 0, FALSE);
}

static void NTAPI filter_cancel_oid(NDIS_HANDLE context, void *id)
{
	struct module *m = context;

	if (id == CANCEL_ID)
		m->info.cancelled_oids++;
	NdisFCancelOidRequest(m->handle, id);
}

static void send_oid(struct module *m, struct lwf_oid *req)
{
	NDIS_OID_REQUEST request;
	LARGE_INTEGER timeout;

	RtlZeroMemory(&request, sizeof(request));
	request.Header.Type = NDIS_OBJECT_TYPE_OID_REQUEST;
	request.Header.Revision = NDIS_OID_REQUEST_REVISION_1;
	request.Header.Size = NDIS_SIZEOF_OID_REQUEST_REVISION_1;
	request.RequestType = req->type & ~OID_DIRECT;
	/* these are the same for the other types */
	request.DATA.QUERY_INFORMATION.Oid = req->oid;
	request.DATA.QUERY_INFORMATION.InformationBuffer = req->data;
	request.DATA.QUERY_INFORMATION.InformationBufferLength = req->length;
	KeClearEvent(&m->oid_done);
	if (req->type & OID_DIRECT)
		req->status = NdisFDirectOidRequest(m->handle, &request);
	else
		req->status = NdisFOidRequest(m->handle, &request);
	if (req->status == NDIS_STATUS_PENDING) {
		timeout.QuadPart = -100000000;
		if (KeWaitForSingleObject(&m->oid_done, Executive, KernelMode, FALSE, &timeout))
			bad(m, "a request takes too long", req->oid);
		req->status = m->oid_status;
	}
	req->done = request.DATA.QUERY_INFORMATION.BytesWritten;
	req->needed = request.DATA.QUERY_INFORMATION.BytesNeeded;
}

/* --- events --- */

static void NTAPI filter_status(NDIS_HANDLE context, NDIS_STATUS_INDICATION *indication)
{
	struct module *m = context;

	if (indication->Header.Type != NDIS_OBJECT_TYPE_STATUS_INDICATION)
		bad(m, "strange status", indication->Header.Type);
	if (indication->StatusCode == PRIVATE_STATUS)
		m->info.events++;
	else
		m->info.statuses++;
	if (indication->StatusCode == NDIS_STATUS_LINK_STATE) {
		const NDIS_LINK_STATE *link = indication->StatusBuffer;

		if (indication->StatusBufferSize < sizeof(*link))
			bad(m, "status too small", indication->StatusBufferSize);
		if (link->MediaConnectState == MediaConnectStateConnected)
			m->info.connects++;
		else
			m->info.disconnects++;
		m->info.speed = link->XmitLinkSpeed;
	}
	NdisFIndicateStatus(m->handle, indication);
}

static NDIS_STATUS NTAPI filter_net_event(NDIS_HANDLE context, NET_PNP_EVENT_NOTIFICATION *notification)
{
	struct module *m = context;

	m->info.events++;
	return NdisFNetPnPEvent(m->handle, notification);
}

static void NTAPI filter_device_event(NDIS_HANDLE context, NET_DEVICE_PNP_EVENT *event)
{
	struct module *m = context;

	m->info.device_events++;
	NdisFDevicePnPEventNotify(m->handle, event);
}

static NTSTATUS send_events(struct module *m)
{
	NET_PNP_EVENT_NOTIFICATION notification;
	NDIS_STATUS_INDICATION indication;
	NET_DEVICE_PNP_EVENT event;
	NDIS_STATUS status;

	RtlZeroMemory(&indication, sizeof(indication));
	indication.Header.Type = NDIS_OBJECT_TYPE_STATUS_INDICATION;
	indication.Header.Revision = 1;
	indication.Header.Size = sizeof(indication);
	indication.SourceHandle = m->handle;
	indication.StatusCode = PRIVATE_STATUS;
	NdisFIndicateStatus(m->handle, &indication);

	RtlZeroMemory(&notification, sizeof(notification));
	notification.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
	notification.Header.Revision = 1;
	notification.Header.Size = sizeof(notification);
	notification.NetPnPEvent.NetEvent = NetEventPortActivation;
	status = NdisFNetPnPEvent(m->handle, &notification);

	RtlZeroMemory(&event, sizeof(event));
	event.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
	event.Header.Revision = 1;
	event.Header.Size = sizeof(event);
	event.DevicePnPEvent = NdisDevicePnPEventPowerProfileChanged;
	NdisFDevicePnPEventNotify(m->handle, &event);

	NdisFCancelSendNetBufferLists(m->handle, CANCEL_ID);
	NdisFCancelOidRequest(m->handle, CANCEL_ID);
	return status;
}

/* --- attaching, pausing and so on --- */

static NDIS_STATUS NTAPI filter_attach(NDIS_HANDLE handle, NDIS_HANDLE context, NDIS_FILTER_ATTACH_PARAMETERS *params)
{
	NDIS_FILTER_ATTRIBUTES attributes;
	struct module *m = NULL;
	NDIS_STATUS status;
	ULONG i;

	if (fail_attach)
		return NDIS_STATUS_RESOURCES;
	for (i = 0; i < MAX_MODULES && !m; i++)
		if (!modules[i].info.used)
			m = &modules[i];
	if (!m)
		return NDIS_STATUS_RESOURCES;
	RtlZeroMemory(m, sizeof(*m));
	m->info.used = TRUE;
	m->handle = handle;
	m->kept_end[0] = &m->kept[0];
	m->kept_end[1] = &m->kept[1];
	InitializeListHead(&m->frames);
	KeInitializeEvent(&m->oid_done, SynchronizationEvent, FALSE);
	if (context != this_driver || KeGetCurrentIrql())
		bad(m, "wrong context or IRQL", KeGetCurrentIrql());
	if (params->Header.Type != NDIS_OBJECT_TYPE_FILTER_ATTACH_PARAMETERS)
		bad(m, "wrong type", params->Header.Type);
	m->info.revision = params->Header.Revision;
	m->info.size = params->Header.Size;
	m->info.index = params->IfIndex;
	m->info.luid_type = params->NetLuid.Info.IfType;
	m->info.luid_index = params->NetLuid.Info.NetLuidIndex;
	m->info.base_index = params->BaseMiniportIfIndex;
	m->info.media = params->MiniportMediaType;
	m->info.physical = params->MiniportPhysicalMediaType;
	m->info.connect_state = params->MediaConnectState;
	m->info.duplex = params->MediaDuplexState;
	m->info.xmit_speed = params->XmitLinkSpeed;
	m->info.mac_length = params->MacAddressLength;
	RtlCopyMemory(m->info.mac, params->CurrentMacAddress, sizeof(m->info.mac));
	copy_name(m->info.name, sizeof(m->info.name), params->FilterModuleGuidName);
	copy_name(m->info.base_name, sizeof(m->info.base_name), params->BaseMiniportName);
	copy_name(m->info.instance, sizeof(m->info.instance), params->BaseMiniportInstanceName);
	if (params->Header.Revision >= 2) {
		m->info.base_luid_index = params->BaseMiniportNetLuid.Info.NetLuidIndex;
		m->info.lower_index = params->LowerIfIndex;
	}
	if (params->Header.Revision >= 3)
		m->info.connector = params->BaseMiniportIfConnectorPresent;
	m->pause_work = NdisAllocateIoWorkItem(handle);
	m->restart_work = NdisAllocateIoWorkItem(handle);
	m->oid_work = NdisAllocateIoWorkItem(handle);

	RtlZeroMemory(&attributes, sizeof(attributes));
	attributes.Header.Type = NDIS_OBJECT_TYPE_FILTER_ATTRIBUTES;
	attributes.Header.Revision = NDIS_FILTER_ATTRIBUTES_REVISION_1;
	attributes.Header.Size = sizeof(attributes);
	if ((status = NdisFSetAttributes(handle, m, &attributes)))
		return status;
	m->info.attached = TRUE;
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI filter_detach(NDIS_HANDLE context)
{
	struct module *m = context;

	if (m->info.running || m->info.own_pending || m->info.kept)
		bad(m, "detached while it is busy", m->info.running);
	while (!IsListEmpty(&m->frames))
		ExFreePoolWithTag(CONTAINING_RECORD(RemoveHeadList(&m->frames), struct frame, entry), TAG);
	NdisFreeIoWorkItem(m->pause_work);
	NdisFreeIoWorkItem(m->restart_work);
	NdisFreeIoWorkItem(m->oid_work);
	if (m->info.bad)
		DbgPrint("testlwf: %s\n", m->info.bad_text);
	m->info.attached = m->info.used = FALSE;
}

static NDIS_STATUS NTAPI filter_set_options(NDIS_HANDLE context)
{
	NDIS_FILTER_PARTIAL_CHARACTERISTICS chars;
	struct module *m = context;
	NDIS_STATUS status;

	m->info.options_set++;
	RtlZeroMemory(&chars, sizeof(chars));
	chars.Header.Type = NDIS_OBJECT_TYPE_FILTER_PARTIAL_CHARACTERISTICS;
	chars.Header.Revision = NDIS_FILTER_PARTIAL_CHARACTERISTICS_REVISION_1;
	chars.Header.Size = sizeof(chars);
	if (!(m->options & OPT_NO_FRAMES)) {
		chars.SendNetBufferListsHandler = filter_send;
		chars.SendNetBufferListsCompleteHandler = filter_send_complete;
		chars.CancelSendNetBufferListsHandler = filter_cancel_send;
	}
	if (!(m->options & (OPT_NO_FRAMES | OPT_NO_RECEIVE))) {
		chars.ReceiveNetBufferListsHandler = filter_receive;
		chars.ReturnNetBufferListsHandler = filter_return;
	}
	if ((status = NdisSetOptionalHandlers(m->handle, (NDIS_OBJECT_HEADER *)&chars)))
		bad(m, "NdisSetOptionalHandlers", status);
	return status;
}

static void start(struct module *m)
{
	if (m->info.running)
		bad(m, "started twice", 0);
	m->info.restarts++;
	m->info.running = TRUE;
}

static void NTAPI start_later(void *context, NDIS_HANDLE work)
{
	struct module *m = context;

	start(m);
	NdisFRestartComplete(m->handle, NDIS_STATUS_SUCCESS);
}

static NDIS_STATUS NTAPI filter_restart(NDIS_HANDLE context, NDIS_FILTER_RESTART_PARAMETERS *params)
{
	NDIS_RESTART_ATTRIBUTES *attributes;
	struct module *m = context;

	if (params->Header.Type != NDIS_OBJECT_TYPE_FILTER_RESTART_PARAMETERS || params->Header.Revision != 1)
		bad(m, "wrong type for restart", params->Header.Type);
	if (params->MiniportMediaType != NdisMedium802_3)
		bad(m, "wrong medium for restart", params->MiniportMediaType);
	m->info.lower_index = params->LowerIfIndex;
	m->info.attributes = 0;
	for (attributes = params->RestartAttributes; attributes; attributes = attributes->Next) {
		const NDIS_RESTART_GENERAL_ATTRIBUTES *general = (void *)attributes->Data;

		m->info.attributes++;
		if (attributes->Oid != OID_GEN_MINIPORT_RESTART_ATTRIBUTES)
			continue;
		if (attributes->DataLength < NDIS_SIZEOF_RESTART_GENERAL_ATTRIBUTES_REVISION_1)
			bad(m, "restart attributes too small", attributes->DataLength);
		m->info.mtu = general->MtuSize;
		m->info.restart_speed = general->MaxXmitLinkSpeed;
		m->info.lookahead = general->LookaheadSize;
		m->info.mac_options = general->MacOptions;
		m->info.filters = general->SupportedPacketFilters;
		m->info.max_multicast = general->MaxMulticastListSize;
		m->info.oids = general->SupportedOidListLength / sizeof(NDIS_OID);
	}
	if (m->options & OPT_FAIL_RESTART)
		return NDIS_STATUS_RESOURCES;
	if (m->options & OPT_PEND_RESTART) {
		NdisQueueIoWorkItem(m->restart_work, start_later, m);
		return NDIS_STATUS_PENDING;
	}
	start(m);
	return NDIS_STATUS_SUCCESS;
}

static void stop(struct module *m)
{
	LARGE_INTEGER time;
	ULONG i;

	give_back(m, 0, take_kept(m, 0), 0);
	give_back(m, 1, take_kept(m, 1), 0);
	time.QuadPart = -10000;
	for (i = 0; m->info.own_pending && i < 5000; i++)
		KeDelayExecutionThread(KernelMode, FALSE, &time);
	if (m->info.own_pending)
		bad(m, "own frames don't come back", m->info.own_pending);
	m->info.running = FALSE;
}

static void NTAPI stop_later(void *context, NDIS_HANDLE work)
{
	struct module *m = context;

	stop(m);
	NdisFPauseComplete(m->handle);
}

static NDIS_STATUS NTAPI filter_pause(NDIS_HANDLE context, NDIS_FILTER_PAUSE_PARAMETERS *params)
{
	struct module *m = context;

	if (params->Header.Type != NDIS_OBJECT_TYPE_FILTER_PAUSE_PARAMETERS || params->Header.Revision != 1)
		bad(m, "wrong type for pause", params->Header.Type);
	if (!m->info.running)
		bad(m, "paused twice", 0);
	m->info.pauses++;
	m->info.pause_reason = params->PauseReason;
	if (m->options & OPT_PEND_PAUSE) {
		NdisQueueIoWorkItem(m->pause_work, stop_later, m);
		return NDIS_STATUS_PENDING;
	}
	stop(m);
	return NDIS_STATUS_SUCCESS;
}

/* --- functions that need no adapter --- */

#define CHECK(cond) do { \
	result->checks++; \
	if (!(cond)) { \
		result->failures++; \
		if (used < sizeof(result->report) - 200) \
			used += _snprintf(result->report + used, sizeof(result->report) - used - 1, \
					  "testlwf.c:%d: %s\n", __LINE__, #cond); \
	} \
} while (0)

static void fill_characteristics(NDIS_FILTER_DRIVER_CHARACTERISTICS *chars)
{
	BOOLEAN second = wcscmp(service, L"" TESTLWF_NAME);

	RtlZeroMemory(chars, sizeof(*chars));
	chars->Header.Type = NDIS_OBJECT_TYPE_FILTER_DRIVER_CHARACTERISTICS;
	/* an old and a newer one */
	chars->Header.Revision = second ? NDIS_FILTER_CHARACTERISTICS_REVISION_1 : NDIS_FILTER_CHARACTERISTICS_REVISION_2;
	chars->Header.Size = second ? NDIS_SIZEOF_FILTER_DRIVER_CHARACTERISTICS_REVISION_1
				    : NDIS_SIZEOF_FILTER_DRIVER_CHARACTERISTICS_REVISION_2;
	chars->MajorNdisVersion = 6;
	chars->MinorNdisVersion = second ? 0 : 20;
	chars->MajorDriverVersion = 1;
	RtlInitUnicodeString(&chars->FriendlyName, service);
	RtlInitUnicodeString(&chars->ServiceName, service);
	RtlInitUnicodeString(&chars->UniqueName, second ? L"{6fd3ba4e-93c2-4f83-8d6f-5a9a1c2b0a02}"
							: L"{6fd3ba4e-93c2-4f83-8d6f-5a9a1c2b0a01}");
	chars->SetFilterModuleOptionsHandler = filter_set_options;
	chars->AttachHandler = filter_attach;
	chars->DetachHandler = filter_detach;
	chars->RestartHandler = filter_restart;
	chars->PauseHandler = filter_pause;
	chars->SendNetBufferListsHandler = filter_send;
	chars->SendNetBufferListsCompleteHandler = filter_send_complete;
	chars->CancelSendNetBufferListsHandler = filter_cancel_send;
	chars->ReceiveNetBufferListsHandler = filter_receive;
	chars->ReturnNetBufferListsHandler = filter_return;
	chars->OidRequestHandler = filter_oid;
	chars->OidRequestCompleteHandler = filter_oid_complete;
	chars->CancelOidRequestHandler = filter_cancel_oid;
	chars->DevicePnPEventNotifyHandler = filter_device_event;
	chars->NetPnPEventHandler = filter_net_event;
	chars->StatusHandler = filter_status;
}

static void self_test(struct lwf_result *result)
{
	NDIS_FILTER_DRIVER_CHARACTERISTICS chars;
	NDIS_FILTER_PARTIAL_CHARACTERISTICS partial;
	NDIS_FILTER_ATTRIBUTES attributes;
	NDIS_HANDLE handle;
	struct module *m = NULL;
	ULONG i, used = 0;

	fill_characteristics(&chars);
	chars.MajorNdisVersion = 5;
	handle = &chars;
	CHECK(NdisFRegisterFilterDriver(this_driver, NULL, &chars, &handle) == NDIS_STATUS_BAD_VERSION);
	CHECK(!handle);
	fill_characteristics(&chars);
	chars.Header.Type = NDIS_OBJECT_TYPE_PROTOCOL_DRIVER_CHARACTERISTICS;
	CHECK(NdisFRegisterFilterDriver(this_driver, NULL, &chars, &handle) == NDIS_STATUS_BAD_CHARACTERISTICS);
	fill_characteristics(&chars);
	chars.Header.Size = 20;
	CHECK(NdisFRegisterFilterDriver(this_driver, NULL, &chars, &handle) == NDIS_STATUS_BAD_CHARACTERISTICS);
	fill_characteristics(&chars);
	chars.PauseHandler = NULL;
	CHECK(NdisFRegisterFilterDriver(this_driver, NULL, &chars, &handle) == NDIS_STATUS_BAD_CHARACTERISTICS);
	fill_characteristics(&chars);
	chars.AttachHandler = NULL;
	CHECK(NdisFRegisterFilterDriver(this_driver, NULL, &chars, &handle) == NDIS_STATUS_BAD_CHARACTERISTICS);

	for (i = 0; i < MAX_MODULES && !m; i++)
		if (modules[i].info.running)
			m = &modules[i];
	CHECK(m != NULL);
	if (!m)
		return;
	/* only when it is paused */
	RtlZeroMemory(&partial, sizeof(partial));
	partial.Header.Type = NDIS_OBJECT_TYPE_FILTER_PARTIAL_CHARACTERISTICS;
	partial.Header.Revision = NDIS_FILTER_PARTIAL_CHARACTERISTICS_REVISION_1;
	partial.Header.Size = sizeof(partial);
	CHECK(NdisSetOptionalHandlers(m->handle, (NDIS_OBJECT_HEADER *)&partial) != NDIS_STATUS_SUCCESS);
	RtlZeroMemory(&attributes, sizeof(attributes));
	CHECK(NdisFSetAttributes(m->handle, m, &attributes) != NDIS_STATUS_SUCCESS);
	CHECK(KeGetCurrentIrql() == PASSIVE_LEVEL);
}

/* --- the program --- */

static NDIS_STATUS open_configuration(NDIS_HANDLE handle, ULONG flags, NDIS_HANDLE *config)
{
	NDIS_CONFIGURATION_OBJECT object;

	RtlZeroMemory(&object, sizeof(object));
	object.Header.Type = NDIS_OBJECT_TYPE_CONFIGURATION_OBJECT;
	object.Header.Revision = 1;
	object.Header.Size = sizeof(object);
	object.NdisHandle = handle;
	object.Flags = flags;
	return NdisOpenConfigurationEx(&object, config);
}

static ULONG read_value(NDIS_HANDLE config, const WCHAR *name, NDIS_STATUS *status)
{
	NDIS_CONFIGURATION_PARAMETER *parameter;
	UNICODE_STRING str;

	RtlInitUnicodeString(&str, name);
	NdisReadConfiguration(status, &parameter, config, &str, NdisParameterInteger);
	return *status ? 0 : parameter->ParameterData.IntegerData;
}

static void configure(struct module *m, struct lwf_config *req)
{
	NDIS_CONFIGURATION_PARAMETER parameter;
	UNICODE_STRING str;
	NDIS_HANDLE config;

	if ((req->status = open_configuration(m->handle, req->instance ? NDIS_CONFIG_FLAG_FILTER_INSTANCE_CONFIGURATION : 0,
					      &config)))
		return;
	RtlInitUnicodeString(&str, L"TestValue");
	if (req->set) {
		parameter.ParameterType = NdisParameterInteger;
		parameter.ParameterData.IntegerData = req->value;
		NdisWriteConfiguration((NDIS_STATUS *)&req->status, config, &str, &parameter);
	} else {
		req->value = read_value(config, L"TestValue", (NDIS_STATUS *)&req->status);
	}
	NdisCloseConfiguration(config);
}

static void read_frame(struct module *m, struct lwf_frame *info)
{
	struct frame *frame = NULL;
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	if (!IsListEmpty(&m->frames)) {
		frame = CONTAINING_RECORD(RemoveHeadList(&m->frames), struct frame, entry);
		m->frame_count--;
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
	struct module *m = NULL;
	ULONG_PTR info = 0;

	if (code != IOCTL_LWF_SELF_TEST && code != IOCTL_LWF_MODULES) {
		if (*(ULONG *)buffer < MAX_MODULES)
			m = &modules[*(ULONG *)buffer];
		if (!m || !m->info.attached) {
			status = STATUS_NO_SUCH_DEVICE;
			goto done;
		}
	}
	switch (code) {
	case IOCTL_LWF_SELF_TEST:
		RtlZeroMemory(buffer, info = sizeof(struct lwf_result));
		self_test(buffer);
		break;
	case IOCTL_LWF_MODULES:
		info = MAX_MODULES * sizeof(struct module_info);
		for (i = 0; i < MAX_MODULES; i++)
			((struct module_info *)buffer)[i] = modules[i].info;
		break;
	case IOCTL_LWF_RULE:
		m->rules[!!((struct lwf_rule *)buffer)->outgoing] = *(struct lwf_rule *)buffer;
		break;
	case IOCTL_LWF_READ:
		info = sizeof(struct lwf_frame);
		read_frame(m, buffer);
		break;
	case IOCTL_LWF_SEND:
		info = sizeof(struct lwf_send);
		send_frames(m, buffer);
		break;
	case IOCTL_LWF_OID:
		info = sizeof(struct lwf_oid);
		send_oid(m, buffer);
		break;
	case IOCTL_LWF_OPTIONS:
		m->options = ((struct lwf_options *)buffer)->flags;
		break;
	case IOCTL_LWF_RESTART:
		status = NdisFRestartFilter(m->handle);
		break;
	case IOCTL_LWF_RELEASE:
		pass_on(m, 0, take_kept(m, 0), 0);
		pass_on(m, 1, take_kept(m, 1), 0);
		break;
	case IOCTL_LWF_EVENTS:
		status = send_events(m);
		break;
	case IOCTL_LWF_CONFIG:
		info = sizeof(struct lwf_config);
		configure(m, buffer);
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

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	ULONG i;

	if (driver_handle)
		NdisFDeregisterFilterDriver(driver_handle);
	for (i = 0; i < MAX_MODULES; i++)
		if (modules[i].info.used)
			DbgPrint("testlwf: module %lu is still attached\n", i);
	if (list_pool)
		NdisFreeNetBufferListPool(list_pool);
	if (buffer_pool)
		NdisFreeNetBufferPool(buffer_pool);
	if (device) {
		IoDeleteSymbolicLink(&link_name);
		IoDeleteDevice(device);
	}
}

static NTSTATUS make_pools(void)
{
	NET_BUFFER_LIST_POOL_PARAMETERS lists;
	NET_BUFFER_POOL_PARAMETERS buffers;

	RtlZeroMemory(&lists, sizeof(lists));
	lists.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
	lists.Header.Revision = 1;
	lists.Header.Size = sizeof(lists);
	lists.fAllocateNetBuffer = TRUE;
	lists.ContextSize = sizeof(struct context);
	lists.PoolTag = TAG;
	RtlZeroMemory(&buffers, sizeof(buffers));
	buffers.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
	buffers.Header.Revision = 1;
	buffers.Header.Size = sizeof(buffers);
	buffers.PoolTag = TAG;
	list_pool = NdisAllocateNetBufferListPool(driver_handle, &lists);
	buffer_pool = NdisAllocateNetBufferPool(driver_handle, &buffers);
	return list_pool && buffer_pool ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NDIS_FILTER_DRIVER_CHARACTERISTICS chars;
	ULONG length = path->Length / sizeof(WCHAR), start = length;
	NDIS_STATUS config_status;
	NDIS_HANDLE config;
	NTSTATUS status;

	this_driver = driver;
	driver->MajorFunction[IRP_MJ_CREATE] = dispatch_create;
	driver->MajorFunction[IRP_MJ_CLOSE] = dispatch_create;
	driver->MajorFunction[IRP_MJ_CLEANUP] = dispatch_create;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = dispatch_ioctl;
	driver->DriverUnload = unload;
	KeInitializeSpinLock(&lock);
	while (start && path->Buffer[start - 1] != '\\')
		start--;
	RtlCopyMemory(service, path->Buffer + start, min((length - start) * sizeof(WCHAR), sizeof(service) - sizeof(WCHAR)));
	wcscpy(device_buffer, L"\\Device\\");
	wcscat(device_buffer, service);
	wcscpy(link_buffer, L"\\??\\");
	wcscat(link_buffer, service);
	RtlInitUnicodeString(&device_name, device_buffer);
	RtlInitUnicodeString(&link_name, link_buffer);
	if (!(status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device)))
		status = IoCreateSymbolicLink(&link_name, &device_name);
	fill_characteristics(&chars);
	if (!status)
		status = NdisFRegisterFilterDriver(driver, driver, &chars, &driver_handle);
	if (!status)
		status = make_pools();
	if (status) {
		unload(driver);
		return status;
	}
	if (!open_configuration(driver_handle, 0, &config)) {
		fail_attach = read_value(config, L"FailAttach", &config_status);
		NdisCloseConfiguration(config);
	}
	if (modules[0].info.used)
		bad(&modules[0], "attached too early", 0);
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	return STATUS_SUCCESS;
}
