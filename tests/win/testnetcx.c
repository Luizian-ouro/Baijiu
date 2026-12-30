// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver of network adapters for the framework and its extension NetAdapterCx, with the network of echonet.h behind
 * them.  See netcx.c.
 */
#include "netcxddi.h"
#include <bcrypt.h>
#include "echonet.h"
#include "testnetcx.h"

#define TAG 'xcnt'
#define MAX_FRAME 1514
#define HEADER (state.mode == MODE_ETHERNET ? 14 : 0)
#define BACKFILL 32		/* in front of the data */
#define SPEED 2000000000	/* bit/s */

struct frame {
	LIST_ENTRY entry;
	ULONG size;
	UCHAR data[MAX_FRAME];
};

struct adapter {
	NETADAPTER handle;
	ULONG number;
	NETPACKETQUEUE tx, rx;
	BOOLEAN stopped;
	KSPIN_LOCK lock;
	LIST_ENTRY replies;
	LONG reply_count, rx_notify;
};

typedef struct queue {
	struct adapter *adapter;
	const NET_RING_COLLECTION *rings;
	NET_EXTENSION address, checksum, buffer;
	WDFTIMER timer;
	ULONG ready, turns;	/* the packets that can be completed */
	BOOLEAN canceled;
} QUEUE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(QUEUE_CONTEXT, get_queue)

typedef struct {
	struct adapter *adapter;
} ADAPTER_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ADAPTER_CONTEXT, get_adapter)

static struct netcx_state state;
static struct adapter adapters[2];

static ULONG next(const NET_RING *ring, ULONG index)
{
	return (index + 1) & ring->ElementIndexMask;
}

static void *element(const NET_RING *ring, ULONG index)
{
	return (void *)(ring->Buffer + (index & ring->ElementIndexMask) * ring->ElementStride);
}

static void *extension_data(const NET_EXTENSION *extension, ULONG index)
{
	return (UCHAR *)extension->Reserved[0] + index * (ULONG_PTR)extension->Reserved[1];
}

static BOOLEAN query_extension(NETPACKETQUEUE queue, BOOLEAN tx, const WCHAR *name, ULONG type, NET_EXTENSION *extension)
{
	NET_EXTENSION_QUERY query = { sizeof(query), name, 1, type };

	if (tx)
		NetTxQueueGetExtension(queue, &query, extension);
	else
		NetRxQueueGetExtension(queue, &query, extension);
	return extension->Enabled;
}

static void check_rings(const NET_RING_COLLECTION *rings)
{
	NTSTATUS status = 0;
	int i;

	for (i = 0; i < 2; i++) {
		NET_RING *ring = rings->Rings[i];

		CHECK(ring->ElementIndexMask == ring->NumberOfElements - 1);
		CHECK(!(ring->NumberOfElements & ring->ElementIndexMask) && ring->NumberOfElements >= 16);
		CHECK(!ring->BeginIndex && !ring->EndIndex && !ring->NextIndex);
		CHECK(!((ULONG_PTR)ring->Buffer & 63));
	}
	CHECK(rings->Rings[0]->ElementStride >= sizeof(NET_PACKET) && rings->Rings[1]->ElementStride >= sizeof(NET_FRAGMENT));
}

/* --- sending --- */

static void answer(struct adapter *a, struct frame *frame)
{
	BOOLEAN notify, ok;
	KIRQL irql;

	ok = state.mode == MODE_ETHERNET ? frame->size > 14 && make_answer(frame->data, frame->size) :
		make_ip_answer(frame->data, frame->size);
	if (!ok) {
		InterlockedIncrement((LONG *)&state.other);
		ExFreePoolWithTag(frame, TAG);
		return;
	}
	KeAcquireSpinLock(&a->lock, &irql);
	InsertTailList(&a->replies, &frame->entry);
	notify = InterlockedExchange(&a->rx_notify, 0) != 0;
	/* another thread stops the queue without this lock being free */
	if (notify)
		NetRxQueueNotifyMoreReceivedPacketsAvailable(a->rx);
	KeReleaseSpinLock(&a->lock, irql);
}

static void transmit(struct queue *q, const NET_PACKET *packet)
{
	NET_RING *fragments = q->rings->Rings[1];
	NTSTATUS status = packet->FragmentCount;
	const NET_PACKET_LAYOUT *layout = &packet->Layout;
	ULONG i, index, skip = state.mode == MODE_IP ? BACKFILL : 0;
	struct frame *frame;

	if (!(frame = ExAllocatePoolWithTag(NonPagedPool, sizeof(*frame), TAG)))
		return;
	frame->size = 0;
	CHECK(packet->FragmentCount > 0 && !packet->Ignore);
	CHECK(state.mode != MODE_IP || packet->FragmentCount == 1);
	for (i = 0; i < packet->FragmentCount; i++) {
		NET_FRAGMENT *fragment;
		UCHAR *data;

		index = (packet->FragmentIndex + i) & fragments->ElementIndexMask;
		fragment = element(fragments, index);
		data = *(UCHAR **)extension_data(&q->address, index);
		data += fragment->Offset + skip;
		status = fragment->ValidLength;
		CHECK(fragment->Offset + fragment->ValidLength <= fragment->Capacity && fragment->ValidLength > skip);
		CHECK(frame->size + fragment->ValidLength - skip <= sizeof(frame->data));
		CHECK(state.mode != MODE_IP || !((ULONG_PTR)(data - skip) & 63));
		if (frame->size + fragment->ValidLength - skip > sizeof(frame->data))
			break;
		RtlCopyMemory(frame->data + frame->size, data, fragment->ValidLength - skip);
		frame->size += fragment->ValidLength - skip;
		skip = 0;
	}
	/* where the headers are */
	status = *(const ULONG *)layout;
	CHECK(layout->Layer2Type == (HEADER ? 2 : 1) && layout->Layer2HeaderLength == HEADER);
	if (frame->size >= HEADER + 28 && frame->data[HEADER] == 0x45) {
		CHECK(layout->Layer3Type == 3 && layout->Layer3HeaderLength == 20);
		if (frame->data[HEADER + 9] == 17 && !(frame->data[HEADER + 6] & 0x3f) && !frame->data[HEADER + 7])
			CHECK(layout->Layer4Type == 2 && layout->Layer4HeaderLength == 8);
	}
	InterlockedIncrement((LONG *)&state.sent);
	answer(q->adapter, frame);
}

static void NTAPI tx_advance(NETPACKETQUEUE handle)
{
	struct queue *q = get_queue(handle);
	NET_RING *packets = q->rings->Rings[0], *fragments = q->rings->Rings[1];
	NTSTATUS status = KeGetCurrentIrql();

	CHECK(status <= DISPATCH_LEVEL);
	for (; packets->NextIndex != packets->EndIndex; packets->NextIndex = next(packets, packets->NextIndex))
		if (!q->canceled)
			transmit(q, element(packets, packets->NextIndex));

	/* one of them only gives the packets back later, when the timer has run */
	if (state.mode == MODE_ETHERNET || q->canceled || ++q->turns % 7 == 0)
		q->ready = packets->NextIndex;
	if (packets->BeginIndex != q->ready) {
		packets->BeginIndex = q->ready;
		fragments->BeginIndex = packets->BeginIndex == packets->EndIndex ? fragments->EndIndex :
			((NET_PACKET *)element(packets, packets->BeginIndex))->FragmentIndex;
	}
}

static void NTAPI tx_timer(WDFTIMER timer)
{
	NETPACKETQUEUE handle = WdfTimerGetParentObject(timer);
	struct queue *q = get_queue(handle);

	q->ready = q->rings->Rings[0]->NextIndex;
	InterlockedIncrement((LONG *)&state.sent_later);
	NetTxQueueNotifyMoreCompletedPacketsAvailable(handle);
}

static void NTAPI tx_notify(NETPACKETQUEUE handle, BOOLEAN enabled)
{
	struct queue *q = get_queue(handle);
	NTSTATUS status = 0;

	/* there is something to wait for */
	CHECK(q->rings->Rings[0]->BeginIndex != q->rings->Rings[0]->EndIndex);
	if (enabled && !q->canceled)
		WdfTimerStart(q->timer, WDF_REL_TIMEOUT_IN_US(200));
}

static void NTAPI tx_cancel(NETPACKETQUEUE handle)
{
	struct queue *q = get_queue(handle);

	WdfTimerStop(q->timer, TRUE);
	q->canceled = TRUE;
	state.tx.canceled++;
}

static void NTAPI tx_start(NETPACKETQUEUE handle)
{
	struct queue *q = get_queue(handle);

	check_rings(q->rings);
	state.tx.started++;
}

static void NTAPI tx_stop(NETPACKETQUEUE handle)
{
	struct queue *q = get_queue(handle);
	NTSTATUS status = 0;

	CHECK(q->rings->Rings[0]->BeginIndex == q->rings->Rings[0]->EndIndex);
	WdfTimerStop(q->timer, TRUE);
	state.tx.stopped++;
}

static void NTAPI tx_destroy(WDFOBJECT object)
{
	state.tx.deleted++;
}

static NTSTATUS NTAPI create_tx(NETADAPTER adapter, NETQUEUE_INIT *init)
{
	NET_PACKET_QUEUE_CONFIG config = {
		sizeof(config), tx_start, tx_stop, tx_advance, tx_notify, tx_cancel
	};
	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_TIMER_CONFIG timer;
	NET_EXTENSION extension;
	NETPACKETQUEUE handle;
	struct queue *q;
	NTSTATUS status = 0;

	CHECK(!NetTxQueueInitGetQueueId(init));
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, QUEUE_CONTEXT);
	attributes.EvtDestroyCallback = tx_destroy;
	status = NetTxQueueCreate(init, &attributes, &config, &handle);
	CHECK(!status);
	if (status)
		return status;
	state.tx.created++;
	q = get_queue(handle);
	q->adapter = get_adapter(adapter)->adapter;
	q->adapter->tx = handle;
	q->rings = NetTxQueueGetRingCollection(handle);
	CHECK(query_extension(handle, TRUE, L"ms_fragment_virtualaddress", 2, &q->address));
	CHECK(!query_extension(handle, TRUE, L"ms_fragment_virtualaddress", 1, &extension));
	CHECK(!query_extension(handle, TRUE, L"nobody has this", 1, &extension));

	WDF_TIMER_CONFIG_INIT(&timer, tx_timer);
	timer.AutomaticSerialization = FALSE;
	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	attributes.ParentObject = handle;
	status = WdfTimerCreate(&timer, &attributes, &q->timer);
	CHECK(!status);
	return status;
}

/* --- receiving --- */

static void NTAPI return_buffer(NETADAPTER adapter, void *context)
{
	InterlockedIncrement((LONG *)&state.buffers_returned);
	ExFreePoolWithTag(context, TAG);
}

/* the driver has the memory, and says where it is */
static BOOLEAN provide_buffer(struct queue *q, ULONG index)
{
	NET_FRAGMENT *fragment = element(q->rings->Rings[1], index);
	UCHAR *data = ExAllocatePoolWithTag(NonPagedPool, 2048, TAG);

	if (!data)
		return FALSE;
	InterlockedIncrement((LONG *)&state.buffers);
	*(UCHAR **)extension_data(&q->address, index) = data;
	*(UCHAR **)extension_data(&q->buffer, index) = data;
	fragment->Capacity = 2048;
	return TRUE;
}

static void put_data(struct queue *q, ULONG index, ULONG offset, const UCHAR *data, ULONG size)
{
	NET_FRAGMENT *fragment = element(q->rings->Rings[1], index);

	fragment->Offset = offset;
	fragment->ValidLength = size;
	RtlCopyMemory(*(UCHAR **)extension_data(&q->address, index) + offset, data, size);
}

static struct frame *get_reply(struct adapter *a)
{
	struct frame *frame = NULL;
	KIRQL irql;

	KeAcquireSpinLock(&a->lock, &irql);
	if (!IsListEmpty(&a->replies))
		frame = CONTAINING_RECORD(RemoveHeadList(&a->replies), struct frame, entry);
	KeReleaseSpinLock(&a->lock, irql);
	return frame;
}

static void NTAPI rx_advance(NETPACKETQUEUE handle)
{
	struct queue *q = get_queue(handle);
	NET_RING *packets = q->rings->Rings[0], *fragments = q->rings->Rings[1];
	NTSTATUS status = 0;
	NET_PACKET *packet;
	NET_FRAGMENT *fragment;
	struct frame *frame;
	ULONG index, first;

	while (packets->BeginIndex != packets->EndIndex) {
		packet = element(packets, packets->BeginIndex);
		CHECK(!packet->Ignore && !packet->FragmentCount);
		if (q->canceled) {
			packet->Ignore = TRUE;
			packets->BeginIndex = next(packets, packets->BeginIndex);
			continue;
		}
		/* in one or two parts */
		index = fragments->BeginIndex;
		if (index == fragments->EndIndex || next(fragments, index) == fragments->EndIndex)
			break;
		if (++q->turns % 50 == 0) {
			packet->Ignore = TRUE;
			state.ignored++;
			packets->BeginIndex = next(packets, packets->BeginIndex);
			continue;
		}
		if (!(frame = get_reply(q->adapter)))
			break;
		fragment = element(fragments, index);
		packet->FragmentIndex = index;
		packet->FragmentCount = 1;
		first = frame->size;
		if (state.mode == MODE_IP) {
			if (q->turns % 3 == 0 && frame->size > 40) {
				first = 21;
				packet->FragmentCount = 2;
				state.fragments++;
				if (!provide_buffer(q, next(fragments, index)))
					break;
				put_data(q, next(fragments, index), 0, frame->data + first, frame->size - first);
			}
			if (!provide_buffer(q, index))
				break;
		} else {
			status = fragment->Capacity;
			CHECK(fragment->Capacity >= MAX_FRAME + 2 && !fragment->Offset && !fragment->ValidLength);
			*(UCHAR *)extension_data(&q->checksum, packets->BeginIndex) = 0x14;	/* valid */
		}
		/* the header of IP is aligned */
		put_data(q, index, 2, frame->data, first);
		fragments->BeginIndex = (index + packet->FragmentCount) & fragments->ElementIndexMask;
		packets->BeginIndex = next(packets, packets->BeginIndex);
		ExFreePoolWithTag(frame, TAG);
		InterlockedIncrement((LONG *)&state.received);
	}
	if (q->canceled)
		fragments->BeginIndex = fragments->EndIndex;
}

static void NTAPI rx_notify(NETPACKETQUEUE handle, BOOLEAN enabled)
{
	get_queue(handle)->adapter->rx_notify = enabled;
}

static void NTAPI rx_cancel(NETPACKETQUEUE handle)
{
	struct queue *q = get_queue(handle);
	KIRQL irql;

	KeAcquireSpinLock(&q->adapter->lock, &irql);
	q->adapter->rx_notify = FALSE;
	q->canceled = TRUE;
	KeReleaseSpinLock(&q->adapter->lock, irql);
	state.rx.canceled++;
}

static void NTAPI rx_start(NETPACKETQUEUE handle)
{
	check_rings(get_queue(handle)->rings);
	state.rx.started++;
}

static void NTAPI rx_stop(NETPACKETQUEUE handle)
{
	struct queue *q = get_queue(handle);
	NTSTATUS status = 0;

	CHECK(q->canceled);
	CHECK(q->rings->Rings[0]->BeginIndex == q->rings->Rings[0]->EndIndex);
	CHECK(q->rings->Rings[1]->BeginIndex == q->rings->Rings[1]->EndIndex);
	state.rx.stopped++;
}

static void NTAPI rx_destroy(WDFOBJECT object)
{
	state.rx.deleted++;
}

static NTSTATUS NTAPI create_rx(NETADAPTER adapter, NETQUEUE_INIT *init)
{
	NET_PACKET_QUEUE_CONFIG config = {
		sizeof(config), rx_start, rx_stop, rx_advance, rx_notify, rx_cancel
	};
	WDF_OBJECT_ATTRIBUTES attributes;
	NETPACKETQUEUE handle;
	struct queue *q;
	NTSTATUS status = 0;

	CHECK(!NetRxQueueInitGetQueueId(init));
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, QUEUE_CONTEXT);
	attributes.EvtDestroyCallback = rx_destroy;
	status = NetRxQueueCreate(init, &attributes, &config, &handle);
	CHECK(!status);
	if (status)
		return status;
	state.rx.created++;
	q = get_queue(handle);
	q->adapter = get_adapter(adapter)->adapter;
	q->adapter->rx = handle;
	q->rings = NetRxQueueGetRingCollection(handle);
	CHECK(query_extension(handle, FALSE, L"ms_fragment_virtualaddress", 2, &q->address));
	CHECK(query_extension(handle, FALSE, L"ms_packet_checksum", 1, &q->checksum));
	if (state.mode == MODE_IP)
		CHECK(query_extension(handle, FALSE, L"ms_fragment_returncontext", 2, &q->buffer));
	return status;
}

/* --- adapters --- */

static void NTAPI set_filter(NETADAPTER adapter, NETRECEIVEFILTER filter)
{
	const NET_ADAPTER_LINK_LAYER_ADDRESS *list = NetReceiveFilterGetMulticastAddressList(filter);
	SIZE_T i, count = NetReceiveFilterGetMulticastAddressCount(filter);
	NTSTATUS status = count;

	CHECK(count <= NETCX_MULTICAST);
	state.filter = NetReceiveFilterGetPacketFilter(filter);
	for (i = 0; i < count && i < NETCX_MULTICAST; i++) {
		CHECK(list[i].Length == 6);
		RtlCopyMemory(state.multicast[i], list[i].Address, 6);
	}
	state.multicast_count = i;
	state.filters_set++;
}

static void NTAPI set_checksum(NETADAPTER adapter, NETOFFLOAD offload)
{
	NTSTATUS status = 0;

	CHECK(NetOffloadIsRxChecksumIPv4Enabled(offload) && NetOffloadIsRxChecksumTcpEnabled(offload) &&
	      NetOffloadIsRxChecksumUdpEnabled(offload));
	state.checksums_set++;
}

static void set_connection(struct adapter *a, BOOLEAN connected)
{
	NET_ADAPTER_LINK_STATE link = { sizeof(link) };

	link.TxLinkSpeed = link.RxLinkSpeed = connected ? SPEED : 0;
	link.MediaConnectState = connected ? 1 : 2;
	link.MediaDuplexState = connected ? 2 : 0;
	NetAdapterSetLinkState(a->handle, &link);
}

static void check_configuration(WDFDEVICE device, NETADAPTER adapter)
{
	DECLARE_CONST_UNICODE_STRING(number, L"TestNumber");
	DECLARE_CONST_UNICODE_STRING(hex, L"TestHex");
	DECLARE_CONST_UNICODE_STRING(text, L"TestText");
	DECLARE_CONST_UNICODE_STRING(nothing, L"TestNothing");
	DECLARE_CONST_UNICODE_STRING(list, L"TestList");
	DECLARE_CONST_UNICODE_STRING(binary, L"TestBinary");
	DECLARE_CONST_UNICODE_STRING(ndi, L"Ndi");
	DECLARE_CONST_UNICODE_STRING(service, L"Service");
	static const UCHAR bytes[] = { 1, 2, 3, 0, 5 };
	NET_ADAPTER_LINK_LAYER_ADDRESS address;
	NETCONFIGURATION config, sub;
	WDF_OBJECT_ATTRIBUTES attributes;
	WDFCOLLECTION collection, copy;
	UNICODE_STRING value;
	WDFSTRING string;
	WDFMEMORY memory;
	NTSTATUS status;
	size_t size;
	void *data;
	ULONG n;

	status = NetAdapterOpenConfiguration(adapter, NULL, &config);
	CHECK(!status);
	if (status)
		return;
	n = 0;
	status = NetConfigurationQueryUlong(config, 0, &number, &n);
	CHECK(!status && n == 4711);
	status = NetConfigurationQueryUlong(config, 1, &hex, &n);
	CHECK(!status && n == 0xbeef);
	status = NetConfigurationQueryUlong(config, 0, &nothing, &n);
	CHECK(status == STATUS_OBJECT_NAME_NOT_FOUND || (!status && n == 0x12345678));	/* the second time */
	status = NetConfigurationAssignUlong(config, &nothing, 0x12345678);
	CHECK(!status);
	status = NetConfigurationQueryUlong(config, 0, &nothing, &n);
	CHECK(!status && n == 0x12345678);
	status = NetConfigurationQueryString(config, &nothing, WDF_NO_OBJECT_ATTRIBUTES, &string);
	CHECK(status == STATUS_OBJECT_TYPE_MISMATCH);

	status = NetConfigurationQueryString(config, &number, WDF_NO_OBJECT_ATTRIBUTES, &string);
	CHECK(!status);
	if (!status) {
		WdfStringGetUnicodeString(string, &value);
		CHECK(value.Length == 8 && !wcsncmp(value.Buffer, L"4711", 4));
	}
	status = NetConfigurationAssignUnicodeString(config, &text, &service);
	CHECK(!status);
	status = NetConfigurationQueryString(config, &text, WDF_NO_OBJECT_ATTRIBUTES, &string);
	CHECK(!status);
	if (!status) {
		WdfStringGetUnicodeString(string, &value);
		CHECK(RtlEqualUnicodeString(&value, &service, FALSE));
	}

	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	attributes.ParentObject = config;
	status = WdfCollectionCreate(&attributes, &collection);
	CHECK(!status);
	status = WdfCollectionCreate(&attributes, &copy);
	CHECK(!status);
	WdfStringCreate(&text, &attributes, &string);
	WdfCollectionAdd(collection, string);
	WdfStringCreate(&ndi, &attributes, &string);
	WdfCollectionAdd(collection, string);
	status = NetConfigurationAssignMultiString(config, &list, collection);
	CHECK(!status);
	status = NetConfigurationQueryMultiString(config, &list, WDF_NO_OBJECT_ATTRIBUTES, copy);
	CHECK(!status && WdfCollectionGetCount(copy) == 2);
	if (WdfCollectionGetCount(copy) == 2) {
		WdfStringGetUnicodeString(WdfCollectionGetItem(copy, 1), &value);
		CHECK(RtlEqualUnicodeString(&value, &ndi, FALSE));
	}

	status = NetConfigurationAssignBinary(config, &binary, bytes, sizeof(bytes));
	CHECK(!status);
	status = NetConfigurationQueryBinary(config, &binary, NonPagedPool, WDF_NO_OBJECT_ATTRIBUTES, &memory);
	CHECK(!status);
	if (!status) {
		data = WdfMemoryGetBuffer(memory, &size);
		CHECK(size == sizeof(bytes) && is_same(data, bytes, sizeof(bytes)));
	}

	/* netcx.c has set it, before the driver was started for the second time */
	status = NetConfigurationQueryLinkLayerAddress(config, &address);
	CHECK(status == STATUS_OBJECT_NAME_NOT_FOUND || (!status && address.Length == 6));
	if (!status)
		NetAdapterSetCurrentLinkLayerAddress(adapter, &address);

	status = NetConfigurationOpenSubConfiguration(config, &ndi, WDF_NO_OBJECT_ATTRIBUTES, &sub);
	CHECK(!status);
	if (!status) {
		status = NetConfigurationQueryString(sub, &service, WDF_NO_OBJECT_ATTRIBUTES, &string);
		CHECK(!status);
		NetConfigurationClose(sub);
	}
	NetConfigurationClose(config);

	status = NetDeviceOpenConfiguration(device, WDF_NO_OBJECT_ATTRIBUTES, &config);
	CHECK(!status);
	if (!status) {
		status = NetConfigurationQueryUlong(config, 0, &number, &n);
		CHECK(!status && n == 4711);
		NetConfigurationClose(config);
	}
}

static NTSTATUS create_adapter(WDFDEVICE device, ULONG number)
{
	NET_ADAPTER_DATAPATH_CALLBACKS datapath = { sizeof(datapath), create_tx, create_rx };
	NET_ADAPTER_LINK_LAYER_CAPABILITIES link = { sizeof(link), SPEED, SPEED };
	NET_ADAPTER_LINK_LAYER_ADDRESS address = { 6, { 2, 0x4c, 0x53, 0x57, 2, (UCHAR)state.mode } };
	NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES filter = {
		sizeof(filter), 0xf, NETCX_MULTICAST, set_filter	/* directed, all multicast, broadcast */
	};
	NET_ADAPTER_OFFLOAD_RX_CHECKSUM_CAPABILITIES checksum = { sizeof(checksum), set_checksum };
	NET_ADAPTER_TX_CAPABILITIES tx = { sizeof(tx) };
	NET_ADAPTER_RX_CAPABILITIES rx = { sizeof(rx) };
	struct adapter *a = &adapters[number];
	WDF_OBJECT_ATTRIBUTES attributes;
	NETADAPTER_INIT *init;
	NTSTATUS status = 0;

	a->number = number;
	a->stopped = FALSE;
	a->rx_notify = FALSE;
	KeInitializeSpinLock(&a->lock);
	InitializeListHead(&a->replies);

	init = NetAdapterInitAllocate(device);
	CHECK(init != NULL);
	if (!init)
		return STATUS_INSUFFICIENT_RESOURCES;
	NetAdapterInitSetDatapathCallbacks(init, &datapath);
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, ADAPTER_CONTEXT);
	status = NetAdapterCreate(init, &attributes, &a->handle);
	NetAdapterInitFree(init);
	CHECK(!status);
	if (status)
		return status;
	get_adapter(a->handle)->adapter = a;
	state.adapters++;

	NetAdapterSetLinkLayerCapabilities(a->handle, &link);
	NetAdapterSetLinkLayerMtuSize(a->handle, state.mode == MODE_ETHERNET ? 1500 : 1400);
	tx.MaximumNumberOfQueues = rx.MaximumNumberOfQueues = 1;
	rx.MaximumFrameSize = MAX_FRAME + 2;
	if (state.mode == MODE_ETHERNET) {
		NetAdapterSetPermanentLinkLayerAddress(a->handle, &address);
		NetAdapterSetCurrentLinkLayerAddress(a->handle, &address);
		NetAdapterSetReceiveFilterCapabilities(a->handle, &filter);
		rx.FragmentBufferAlignment = 1;
		check_configuration(device, a->handle);
	} else {
		tx.PayloadBackfill = BACKFILL;
		tx.MaximumNumberOfFragments = 1;
		tx.FragmentBufferAlignment = 64;
		rx.AllocationMode = rx.AttachmentMode = 1;
		rx.EvtAdapterReturnRxBuffer = return_buffer;
	}
	NetAdapterSetDataPathCapabilities(a->handle, &tx, &rx);
	NetAdapterOffloadSetRxChecksumCapabilities(a->handle, &checksum);
	set_connection(a, TRUE);
	status = NetAdapterStart(a->handle);
	CHECK(!status);
	if (!number)
		state.luid = NetAdapterGetNetLuid(a->handle);
	return status;
}

static void drop_replies(struct adapter *a)
{
	struct frame *frame;

	if (a->replies.Flink)
		while ((frame = get_reply(a)))
			ExFreePoolWithTag(frame, TAG);
}

/* --- the device --- */

static NTSTATUS NTAPI prepare_hardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
	NTSTATUS status;

	state.prepared++;
	if (state.mode != MODE_IP)
		return STATUS_SUCCESS;
	status = create_adapter(device, 0);
	return NT_SUCCESS(status) ? create_adapter(device, 1) : status;
}

static NTSTATUS NTAPI release_hardware(WDFDEVICE device, WDFCMRESLIST translated)
{
	NTSTATUS status = 0;
	int i;

	/* packets came to an end before */
	CHECK(state.tx.created == state.tx.deleted && state.rx.created == state.rx.deleted);
	for (i = 0; state.mode == MODE_IP && i < 2; i++) {
		if (!adapters[i].handle)
			continue;
		WdfObjectDelete(adapters[i].handle);
		adapters[i].handle = NULL;
	}
	for (i = 0; i < 2; i++)
		drop_replies(&adapters[i]);
	state.released++;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI d0_entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
	NTSTATUS status = 0;

	CHECK(state.tx.created == state.tx.deleted);
	state.d0_entries++;
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI d0_exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
	NTSTATUS status = 0;

	CHECK(state.tx.created == state.tx.deleted);
	state.d0_exits++;
	return STATUS_SUCCESS;
}

static void NTAPI ioctl(WDFQUEUE queue, WDFREQUEST request, size_t out_size, size_t in_size, ULONG code)
{
	NTSTATUS status = STATUS_SUCCESS;
	NET_ADAPTER_LINK_LAYER_ADDRESS address = { 6 };
	ULONG_PTR size = 0;
	ULONG *value = NULL;
	void *out;

	if (code != IOCTL_NETCX_STATE)
		status = WdfRequestRetrieveInputBuffer(request, sizeof(*value), (void **)&value, NULL);
	if (!status)
		switch (code) {
		case IOCTL_NETCX_STATE:
			if ((status = WdfRequestRetrieveOutputBuffer(request, sizeof(state), &out, NULL)))
				break;
			RtlCopyMemory(out, &state, sizeof(state));
			size = sizeof(state);
			break;
		case IOCTL_NETCX_CONNECT:
			set_connection(&adapters[0], *value != 0);
			break;
		case IOCTL_NETCX_STOP:
			if (*value)
				NetAdapterStop(adapters[0].handle);
			else
				status = NetAdapterStart(adapters[0].handle);
			break;
		case IOCTL_NETCX_MTU:
			NetAdapterSetLinkLayerMtuSize(adapters[0].handle, *value);
			break;
		case IOCTL_NETCX_ADDRESS:
			if (in_size != 6) {
				status = STATUS_INVALID_PARAMETER;
				break;
			}
			RtlCopyMemory(address.Address, value, 6);
			NetAdapterSetCurrentLinkLayerAddress(adapters[0].handle, &address);
			break;
		default:
			status = STATUS_INVALID_DEVICE_REQUEST;
		}
	WdfRequestCompleteWithInformation(request, status, size);
}

static NTSTATUS NTAPI add_device(WDFDRIVER driver, struct WDFDEVICE_INIT *init)
{
	DECLARE_CONST_UNICODE_STRING(link, L"\\DosDevices\\" TESTNETCX_NAME);
	WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
	WDF_IO_QUEUE_CONFIG config;
	WDFDEVICE device;
	NTSTATUS status;

	RtlZeroMemory(adapters, sizeof(adapters));
	status = NetDeviceInitConfig(init);
	CHECK(!status);
	if (status)
		return status;
	WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
	callbacks.EvtDevicePrepareHardware = prepare_hardware;
	callbacks.EvtDeviceReleaseHardware = release_hardware;
	callbacks.EvtDeviceD0Entry = d0_entry;
	callbacks.EvtDeviceD0Exit = d0_exit;
	WdfDeviceInitSetPnpPowerEventCallbacks(init, &callbacks);
	status = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &device);
	CHECK(!status);
	if (status)
		return status;
	status = WdfDeviceCreateSymbolicLink(device, &link);
	CHECK(!status);
	WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&config, WdfIoQueueDispatchParallel);
	config.EvtIoDeviceControl = ioctl;
	status = WdfIoQueueCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, NULL);
	CHECK(!status);
	return state.mode == MODE_ETHERNET ? create_adapter(device, 0) : STATUS_SUCCESS;
}

/* what is left of it for netcx.c */
static void NTAPI unload(WDFDRIVER driver)
{
	RtlCreateRegistryKey(RTL_REGISTRY_ABSOLUTE, (WCHAR *)NETCX_KERNEL_KEY);
	RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, NETCX_KERNEL_KEY, L"testnetcx", REG_BINARY, &state, sizeof(state));
}

/* what drivers of tunnels need: they encrypt in the callbacks of their queues */
static void test_encryption(void)
{
	static const WCHAR *const algorithms[] = { BCRYPT_AES_ALGORITHM, L"CHACHA20_POLY1305", L"HKDF" };
	/* test case 2 of "The Galois/Counter Mode of Operation" */
	static const UCHAR result[16] = { 0x03, 0x88, 0xda, 0xce, 0x60, 0xb6, 0xa3, 0x92, 0xf3, 0x28, 0xc2, 0xb9, 0x71, 0xb2, 0xfe, 0x78 };
	static const UCHAR result_tag[16] = { 0xab, 0x6e, 0x47, 0xd4, 0x2c, 0xec, 0x13, 0xbd, 0xf5, 0x3a, 0x67, 0xb2, 0x12, 0x57, 0xbd, 0xdf };
	BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
	BCRYPT_ALG_HANDLE algorithm;
	UCHAR secret[16] = { 0 }, nonce[12] = { 0 }, data[16] = { 0 }, tag[16];
	BCRYPT_KEY_HANDLE key;
	NTSTATUS status;
	ULONG i, size;
	KIRQL irql;

	for (i = 0; i < ARRAYSIZE(algorithms); i++) {
		status = BCryptOpenAlgorithmProvider(&algorithm, algorithms[i], NULL, BCRYPT_PROV_DISPATCH);
		CHECK(!status);
		if (!status)
			BCryptCloseAlgorithmProvider(algorithm, 0);
	}

	status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_AES_ALGORITHM, NULL, BCRYPT_PROV_DISPATCH);
	if (status)
		return;
	status = BCryptSetProperty(algorithm, BCRYPT_CHAINING_MODE, (UCHAR *)BCRYPT_CHAIN_MODE_GCM, sizeof(BCRYPT_CHAIN_MODE_GCM), 0);
	CHECK(!status);
	status = BCryptGenerateSymmetricKey(algorithm, &key, NULL, 0, secret, sizeof(secret), 0);
	CHECK(!status);
	BCRYPT_INIT_AUTH_MODE_INFO(info);
	info.pbNonce = nonce;
	info.cbNonce = sizeof(nonce);
	info.pbTag = tag;
	info.cbTag = sizeof(tag);
	KeRaiseIrql(DISPATCH_LEVEL, &irql);
	for (i = 0; i < 3; i++) {
		status = BCryptEncrypt(key, data, sizeof(data), &info, NULL, 0, data, sizeof(data), &size, 0);
		CHECK(!status && size == sizeof(data));
		CHECK(!memcmp(data, result, sizeof(result)));
		CHECK(!memcmp(tag, result_tag, sizeof(result_tag)));
		status = BCryptDecrypt(key, data, sizeof(data), &info, NULL, 0, data, sizeof(data), &size, 0);
		CHECK(!status && size == sizeof(data) && !data[0] && !data[15]);
	}
	KeLowerIrql(irql);
	BCryptDestroyKey(key);
	BCryptCloseAlgorithmProvider(algorithm, 0);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	DECLARE_CONST_UNICODE_STRING(name, L"Mode");
	WDF_DRIVER_CONFIG config;
	WDFKEY key;
	NTSTATUS status;

	report = &state.report;
	WDF_DRIVER_CONFIG_INIT(&config, add_device);
	config.EvtDriverUnload = unload;
	status = WdfDriverCreate(driver, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
	if (status)
		return status;
	status = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
	CHECK(!status);
	if (!status) {
		status = WdfRegistryQueryULong(key, &name, &state.mode);
		CHECK(!status);
		WdfRegistryClose(key);
	}
	test_encryption();
	return STATUS_SUCCESS;
}
