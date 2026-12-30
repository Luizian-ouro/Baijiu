// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver with callouts of the Windows Filtering Platform for the data of
 * connections.  The filters come from streams.c, and say what it does.
 */
#define INITGUID
#include <ntifs.h>
#include <winsock2.h>	/* of wfpcompat */
#define NDIS_SUPPORT_NDIS6 1
#include "ndis.h"
#include "fwpsk.h"
#include "fwpmk.h"
#include "teststm.h"

#define TAG 'mswl'

NTSYSAPI NTSTATUS NTAPI ZwClose(HANDLE);

#define KEYS(layer) CALLOUT_KEY(layer), CALLOUT_KEY(layer + 1)
static const GUID keys[LAYERS] = { KEYS(L_STREAM), KEYS(L_FLOW), KEYS(L_OTHER) };

/* something that the thread does */
struct work {
	LIST_ENTRY entry;
	UINT64 flow;
	UINT32 callout, stream_flags;
	UINT16 layer;
	BOOLEAN resume;		/* FwpsStreamContinue0 */
	NET_BUFFER_LIST *list;
	SIZE_T size;
};

static DEVICE_OBJECT *device;
static UNICODE_STRING device_name, link_name;
static HANDLE injection;
static NDIS_HANDLE pool;
static KSPIN_LOCK lock;
static struct record records[MAX_RECORDS];
static ULONG record_count;
static struct state state;
static struct settings settings;
static BOOLEAN registered, stop;
static LIST_ENTRY queue;
static KEVENT queue_event, thread_done;
static UINT64 seen[64];		/* flows, to know what comes first */
static ULONG seen_count;

static void failed_at(NTSTATUS status, ULONG line, ULONG stream_flags)
{
	if (InterlockedCompareExchange(&state.last_error, status, 0))
		return;
	state.line = line;
	state.stream_flags = stream_flags;
}
#define failed(status) failed_at(status, __LINE__, 0)

/* is it the first time? */
static BOOLEAN is_new(UINT64 flow, UINT32 direction)
{
	UINT64 key = flow * 2 + direction;
	BOOLEAN ret = TRUE;
	KIRQL irql;
	ULONG i;

	KeAcquireSpinLock(&lock, &irql);
	for (i = 0; i < RTL_NUMBER_OF(seen) && ret; i++)
		ret = seen[i] != key;
	if (ret)
		seen[seen_count++ % RTL_NUMBER_OF(seen)] = key;
	KeReleaseSpinLock(&lock, irql);
	return ret;
}

/*
 * injection
 */

struct text {
	NET_BUFFER_LIST *list;
	MDL *mdl;
	char data[1];
};

static void NTAPI text_done(void *context, NET_BUFFER_LIST *list, BOOLEAN dispatch)
{
	struct text *text = context;

	if (!NT_SUCCESS(list->Status))
		failed(list->Status);
	if (text->list != list)
		failed(STATUS_INVALID_PARAMETER);
	InterlockedIncrement((LONG *)&state.completed);
	FwpsFreeNetBufferList0(list);
	IoFreeMdl(text->mdl);
	ExFreePoolWithTag(text, TAG);
}

/* sends something that is not from the connection */
static void inject_text(const char *data, UINT64 flow, UINT32 callout, UINT16 layer, UINT32 flags)
{
	ULONG size = strlen(data);
	struct text *text = ExAllocatePoolWithTag(NonPagedPool, sizeof(*text) + size, TAG);
	NTSTATUS status;

	if (!text) {
		failed(STATUS_NO_MEMORY);
		return;
	}
	memcpy(text->data, data, size);
	text->mdl = IoAllocateMdl(text->data, size, FALSE, FALSE, NULL);
	MmBuildMdlForNonPagedPool(text->mdl);
	status = FwpsAllocateNetBufferAndNetBufferList0(pool, 0, 0, text->mdl, 0, size, &text->list);
	if (!status) {
		InterlockedIncrement((LONG *)&state.injected);
		status = FwpsStreamInjectAsync0(injection, NULL, 0, flow, callout, layer, flags, text->list, size, text_done, text);
		if (!status)
			return;
		FwpsFreeNetBufferList0(text->list);
	}
	failed_at(status, __LINE__, flags);
	IoFreeMdl(text->mdl);
	ExFreePoolWithTag(text, TAG);
}

static void NTAPI clone_done(void *context, NET_BUFFER_LIST *list, BOOLEAN dispatch)
{
	if (!NT_SUCCESS(list->Status))
		failed(list->Status);
	InterlockedIncrement((LONG *)&state.completed);
	FwpsDiscardClonedStreamData0(list, 0, dispatch);
}

static void do_work(struct work *work)
{
	NTSTATUS status;

	if (work->resume) {
		status = FwpsStreamContinue0(work->flow, work->callout, work->layer, work->stream_flags);
	} else {
		if (work->list)
			InterlockedIncrement((LONG *)&state.injected);
		status = FwpsStreamInjectAsync0(injection, NULL, 0, work->flow, work->callout, work->layer, work->stream_flags,
						work->list, work->size, clone_done, NULL);
		if (status && work->list)
			FwpsDiscardClonedStreamData0(work->list, 0, FALSE);
	}
	/* when the program has closed its socket in the meantime, nobody wants to know that the other side is done */
	if (status == STATUS_NOT_FOUND && !work->size && (work->stream_flags & FWPS_STREAM_FLAG_RECEIVE_DISCONNECT))
		status = STATUS_SUCCESS;
	if (status)
		failed_at(status, __LINE__, work->stream_flags);
	ExFreePoolWithTag(work, TAG);
}

static void NTAPI thread(void *arg)
{
	LARGE_INTEGER timeout;
	LIST_ENTRY *entry;
	KIRQL irql;

	for (;;) {
		KeWaitForSingleObject(&queue_event, Executive, KernelMode, FALSE, NULL);
		if (settings.delay) {
			timeout.QuadPart = settings.delay * -10000ll;
			KeDelayExecutionThread(KernelMode, FALSE, &timeout);
		}
		for (;;) {
			KeAcquireSpinLock(&lock, &irql);
			entry = IsListEmpty(&queue) ? NULL : RemoveHeadList(&queue);
			KeReleaseSpinLock(&lock, irql);
			if (!entry)
				break;
			do_work(CONTAINING_RECORD(entry, struct work, entry));
			if (settings.gap) {
				timeout.QuadPart = settings.gap * -10000ll;
				KeDelayExecutionThread(KernelMode, FALSE, &timeout);
			}
		}
		if (stop)
			break;
	}
	KeSetEvent(&thread_done, 0, FALSE);
	PsTerminateSystemThread(0);
}

static void queue_work(UINT64 flow, UINT32 callout, UINT16 layer, UINT32 flags, FWPS_STREAM_DATA0 *data)
{
	struct work *work = ExAllocatePoolWithTag(NonPagedPool, sizeof(*work), TAG);
	NTSTATUS status;
	KIRQL irql;

	if (!work) {
		failed(STATUS_NO_MEMORY);
		return;
	}
	RtlZeroMemory(work, sizeof(*work));
	work->flow = flow;
	work->callout = callout;
	work->layer = layer;
	work->stream_flags = flags;
	work->resume = !data;
	if (data && data->dataLength) {
		work->size = data->dataLength;
		if ((status = FwpsCloneStreamData0(data, NULL, NULL, 0, &work->list)))
			failed(status);
	}
	KeAcquireSpinLock(&lock, &irql);
	InsertTailList(&queue, &work->entry);
	KeReleaseSpinLock(&lock, irql);
	KeSetEvent(&queue_event, 0, FALSE);
}

/*
 * callouts
 */

static void get_address(const FWP_VALUE0 *value, int v6, UCHAR *address)
{
	UINT32 ip = __builtin_bswap32(value->uint32);

	if (v6)
		memcpy(address, value->byteArray16->byteArray16, 16);
	else
		memcpy(address, &ip, 4);
}

/* where the text starts, or the size if it isn't there */
static ULONG find(const char *data, ULONG size, const char *text)
{
	ULONG len = strlen(text), i;

	for (i = 0; i + len <= size; i++)
		if (!memcmp(data + i, text, len))
			return i;
	return size;
}

/* does the end look like the start of the text?  Returns the number of characters. */
static ULONG find_partly(const char *data, ULONG size, const char *text)
{
	ULONG len = strlen(text), i;

	for (i = len - 1; i; i--)
		if (size >= i && !memcmp(data + size - i, text, i))
			return i;
	return 0;
}

static void handle_data(const struct record *record, UINT32 callout, UINT16 layer, FWPS_STREAM_CALLOUT_IO_PACKET0 *packet,
			const char *data, FWPS_CLASSIFY_OUT0 *out)
{
	FWPS_STREAM_DATA0 *stream = packet->streamData;
	UINT32 flags = stream->flags, back;
	ULONG size = stream->dataLength, pos;

	back = flags & FWPS_STREAM_FLAG_SEND ? FWPS_STREAM_FLAG_RECEIVE : FWPS_STREAM_FLAG_SEND;
	switch (record->action) {
	case A_HARD_PERMIT:
		out->rights &= ~FWPS_RIGHT_ACTION_WRITE;
		/* fall through */
	case A_PERMIT:
		out->actionType = FWP_ACTION_PERMIT;
		break;
	case A_BLOCK_SOME:
		if (!size || !is_new(record->flow, record->direction))
			break;
		out->actionType = FWP_ACTION_BLOCK;
		packet->countBytesEnforced = settings.count;
		break;
	case A_REPLACE:
		out->actionType = FWP_ACTION_PERMIT;
		if (!size)
			break;
		pos = find(data, size, settings.find);
		if (!pos) {
			/* send the new text, and block the old one */
			inject_text(settings.replace, record->flow, callout, layer, flags & ~FWPS_STREAM_FLAG_RECEIVE_PUSH);
			out->actionType = FWP_ACTION_BLOCK;
			packet->countBytesEnforced = strlen(settings.find);
		} else if (pos < size) {
			packet->countBytesEnforced = pos;
		} else if ((pos = find_partly(data, size, settings.find)) && !(out->flags & FWPS_CLASSIFY_OUT_FLAG_NO_MORE_DATA)) {
			if (pos < size) {
				packet->countBytesEnforced = size - pos;
			} else {
				packet->streamAction = FWPS_STREAM_ACTION_NEED_MORE_DATA;
				packet->countBytesRequired = strlen(settings.find) - pos;
				out->actionType = FWP_ACTION_NONE;
			}
		}
		break;
	case A_LATER:
		/* there is nothing to send when the connection has been reset */
		if (flags & (FWPS_STREAM_FLAG_RECEIVE_ABORT | FWPS_STREAM_FLAG_SEND_ABORT))
			break;
		queue_work(record->flow, callout, layer, flags, stream);
		out->actionType = FWP_ACTION_BLOCK;
		break;
	case A_NEED:
		if (size >= settings.count || !size || (out->flags & FWPS_CLASSIFY_OUT_FLAG_NO_MORE_DATA))
			break;
		packet->streamAction = FWPS_STREAM_ACTION_NEED_MORE_DATA;
		packet->countBytesRequired = settings.count - size;
		out->actionType = FWP_ACTION_NONE;
		break;
	case A_SLOW_PIECES:
		KeStallExecutionProcessor(2000);
		/* fall through */
	case A_PIECES:
		out->actionType = FWP_ACTION_PERMIT;
		if (size > settings.count)
			packet->countBytesEnforced = settings.count;
		break;
	case A_DEFER:
		if (!size || record->direction != FWP_DIRECTION_INBOUND || !is_new(record->flow, record->direction))
			break;
		packet->streamAction = FWPS_STREAM_ACTION_DEFER;
		out->actionType = FWP_ACTION_NONE;
		queue_work(record->flow, callout, layer, flags, NULL);
		break;
	case A_ALLOW:
		packet->streamAction = FWPS_STREAM_ACTION_ALLOW_CONNECTION;
		out->actionType = FWP_ACTION_NONE;
		break;
	case A_DROP:
		if (!size || find(data, size, settings.find) == size)
			break;
		packet->streamAction = FWPS_STREAM_ACTION_DROP_CONNECTION;
		out->actionType = FWP_ACTION_NONE;
		break;
	case A_INSERT:
		if (size && is_new(record->flow, record->direction))
			inject_text(settings.replace, record->flow, callout, layer, flags & ~FWPS_STREAM_FLAG_RECEIVE_PUSH);
		break;
	case A_FINISH:
		if (!size || find(data, size, settings.find) == size)
			break;
		inject_text(settings.replace, record->flow, callout, layer, flags |
			    (back == FWPS_STREAM_FLAG_SEND ? FWPS_STREAM_FLAG_RECEIVE_DISCONNECT : FWPS_STREAM_FLAG_SEND_DISCONNECT));
		out->actionType = FWP_ACTION_BLOCK;
		break;
	case A_ANSWER:
		if (!size || find(data, size, settings.find) == size)
			break;
		inject_text(settings.replace, record->flow, callout, layer, back);
		out->actionType = FWP_ACTION_BLOCK;
		break;
	}
}

static void add_record(const struct record *record)
{
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	if (record_count < MAX_RECORDS)
		records[record_count++] = *record;
	KeReleaseSpinLock(&lock, irql);
}

static void NTAPI classify(const FWPS_INCOMING_VALUES0 *values, const FWPS_INCOMING_METADATA_VALUES0 *meta,
			   void *data, const void *classify_context, const FWPS_FILTER1 *filter, UINT64 flow_context,
			   FWPS_CLASSIFY_OUT0 *out)
{
	int v6 = values->layerId == FWPS_LAYER_STREAM_V6 || values->layerId == FWPS_LAYER_ALE_FLOW_ESTABLISHED_V6;
	int is_flow = values->layerId == FWPS_LAYER_ALE_FLOW_ESTABLISHED_V4 ||
		      values->layerId == FWPS_LAYER_ALE_FLOW_ESTABLISHED_V6;
	const FWPS_INCOMING_VALUE0 *fields = values->incomingValue;
	FWPS_STREAM_CALLOUT_IO_PACKET0 *packet = data;
	struct record record = { 0 };
	const FWPS_STREAM_DATA0 *stream;
	NET_BUFFER_LIST *list;
	NET_BUFFER *buffer;
	NTSTATUS status;
	SIZE_T copied = 0;
	char *copy;

	record.filter = filter->filterId;
	record.flow = meta->flowHandle;
	record.context = flow_context;
	record.layer = (is_flow ? L_FLOW : filter->action.calloutId == state.ids[L_OTHER + v6] ? L_OTHER : L_STREAM) + v6;
	record.action = (ULONG)filter->context;
	record.irql = KeGetCurrentIrql();
	record.metadata = meta->currentMetadataValues;
	record.type_before = out->actionType;
	record.rights_before = out->rights;
	if (is_flow) {
		if (record.action == A_CONTEXT) {
			status = FwpsFlowAssociateContext0(meta->flowHandle, v6 ? FWPS_LAYER_STREAM_V6 : FWPS_LAYER_STREAM_V4,
							   state.ids[L_STREAM + v6], settings.context);
			if (status)
				failed(status);
		}
		add_record(&record);
		return;
	}

	record.local_port = fields[FWPS_FIELD_STREAM_V4_IP_LOCAL_PORT].value.uint16;
	record.remote_port = fields[FWPS_FIELD_STREAM_V4_IP_REMOTE_PORT].value.uint16;
	record.flags = fields[FWPS_FIELD_STREAM_V4_FLAGS].value.uint32;
	record.direction = fields[FWPS_FIELD_STREAM_V4_DIRECTION].value.uint32;
	record.address_type = fields[FWPS_FIELD_STREAM_V4_IP_LOCAL_ADDRESS_TYPE].value.uint8;
	record.compartment = fields[FWPS_FIELD_STREAM_V4_COMPARTMENT_ID].value.uint32;
	get_address(&fields[FWPS_FIELD_STREAM_V4_IP_LOCAL_ADDRESS].value, v6, record.local);
	get_address(&fields[FWPS_FIELD_STREAM_V4_IP_REMOTE_ADDRESS].value, v6, record.remote);

	stream = packet->streamData;
	record.stream_flags = stream->flags;
	record.size = stream->dataLength;
	record.missed = packet->missedBytes;
	record.out_flags = out->flags;
	record.has_list = stream->netBufferListChain != NULL;
	for (list = stream->netBufferListChain; list; list = NET_BUFFER_LIST_NEXT_NBL(list))
		for (buffer = NET_BUFFER_LIST_FIRST_NB(list); buffer; buffer = NET_BUFFER_NEXT_NB(buffer))
			record.chain_size += NET_BUFFER_DATA_LENGTH(buffer);
	if (stream->dataLength) {
		/* in the simplest case it is all there at once */
		const char *start = MmGetSystemAddressForMdlSafe(stream->dataOffset.mdl, NormalPagePriority);
		ULONG size = min(stream->dataLength, sizeof(record.data));

		size = min(size, stream->dataOffset.mdl->ByteCount - stream->dataOffset.mdlOffset);
		memcpy(record.data, start + stream->dataOffset.mdlOffset, size);
	}
	InterlockedIncrement((LONG *)&state.calls);
	state.bytes[record.direction & 1] += stream->dataLength;
	add_record(&record);

	if (!(copy = ExAllocatePoolWithTag(NonPagedPool, stream->dataLength + 1, TAG))) {
		failed(STATUS_NO_MEMORY);
		return;
	}
	if (stream->dataLength)
		FwpsCopyStreamDataToBuffer0(stream, copy, stream->dataLength, &copied);
	if (copied != stream->dataLength)
		failed(STATUS_INVALID_BUFFER_SIZE);
	if (memcmp(copy, record.data, min(copied, sizeof(record.data))))
		failed(STATUS_DATA_ERROR);
	handle_data(&record, filter->action.calloutId, values->layerId, packet, copy, out);
	ExFreePoolWithTag(copy, TAG);
}

static NTSTATUS NTAPI notify(FWPS_CALLOUT_NOTIFY_TYPE type, const GUID *key, FWPS_FILTER1 *filter)
{
	return STATUS_SUCCESS;
}

static void NTAPI flow_deleted(UINT16 layer, UINT32 callout, UINT64 context)
{
	InterlockedExchange((LONG *)&state.last_deleted, (ULONG)context);
	InterlockedIncrement((LONG *)&state.deleted_contexts);
}

static NTSTATUS unregister_callouts(void)
{
	NTSTATUS status, ret = STATUS_SUCCESS;
	int i;

	for (i = 0; i < LAYERS; i++) {
		if (!state.ids[i])
			continue;
		status = FwpsCalloutUnregisterById0(state.ids[i]);
		if (status)
			ret = status;
		else
			state.ids[i] = 0;
	}
	if (!ret)
		registered = FALSE;
	return ret;
}

static NTSTATUS register_callouts(void)
{
	NTSTATUS status = STATUS_SUCCESS;
	int i;

	if (registered)
		return STATUS_INVALID_DEVICE_STATE;
	RtlZeroMemory(&state, sizeof(state));
	registered = TRUE;
	for (i = 0; i < LAYERS && !status; i++) {
		FWPS_CALLOUT1 callout = { keys[i], 0, classify, notify, flow_deleted };

		status = FwpsCalloutRegister1(device, &callout, (UINT32 *)&state.ids[i]);
	}
	if (status)
		unregister_callouts();
	return status;
}

static void check_errors(struct errors *errors)
{
	UINT32 id = state.ids[L_STREAM], receive = FWPS_STREAM_FLAG_RECEIVE, send = FWPS_STREAM_FLAG_SEND;
	UINT16 layer = FWPS_LAYER_STREAM_V4;
	UINT64 flow = errors->flow;
	NET_BUFFER_LIST *list;
	static char data[4];
	MDL *mdl = IoAllocateMdl(data, sizeof(data), FALSE, FALSE, NULL);

	MmBuildMdlForNonPagedPool(mdl);
	if (FwpsAllocateNetBufferAndNetBufferList0(pool, 0, 0, mdl, 0, 4, &list)) {
		failed(STATUS_NO_MEMORY);
		IoFreeMdl(mdl);
		return;
	}
	errors->no_list = FwpsStreamInjectAsync0(injection, NULL, 0, flow, id, layer, receive, NULL, 0, text_done, NULL);
	errors->wrong_direction = FwpsStreamInjectAsync0(injection, NULL, 0, flow, id, layer,
							 send | FWPS_STREAM_FLAG_RECEIVE_DISCONNECT, NULL, 0, text_done, NULL);
	errors->both_directions = FwpsStreamInjectAsync0(injection, NULL, 0, flow, id, layer, send | receive, list, 4,
							 text_done, NULL);
	errors->no_flow = FwpsStreamInjectAsync0(injection, NULL, 0, 0x123456789ull, id, layer, receive, list, 4, text_done, NULL);
	errors->no_completion = FwpsStreamInjectAsync0(injection, NULL, 0, flow, id, layer, receive, list, 4, NULL, NULL);
	errors->no_handle = FwpsStreamInjectAsync0(NULL, NULL, 0, flow, id, layer, receive, list, 4, text_done, NULL);
	errors->continue_no_flow = FwpsStreamContinue0(0x123456789ull, id, layer, receive);
	FwpsFreeNetBufferList0(list);
	IoFreeMdl(mdl);
}

/*
 * the rest of a driver
 */

static NTSTATUS NTAPI ioctl(DEVICE_OBJECT *dev, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out = stack->Parameters.DeviceIoControl.OutputBufferLength, size = 0;
	void *buffer = irp->AssociatedIrp.SystemBuffer;
	NTSTATUS status = STATUS_INVALID_PARAMETER;
	KIRQL irql;

	switch (stack->Parameters.DeviceIoControl.IoControlCode) {
	case IOCTL_REGISTER:
		status = register_callouts();
		break;
	case IOCTL_UNREGISTER:
		status = unregister_callouts();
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
		state.last_error = 0;
		size = sizeof(state);
		status = STATUS_SUCCESS;
		break;
	case IOCTL_SETTINGS:
		if (in < sizeof(settings))
			break;
		settings = *(struct settings *)buffer;
		status = STATUS_SUCCESS;
		break;
	case IOCTL_ERRORS:
		if (in < sizeof(struct errors) || out < sizeof(struct errors))
			break;
		check_errors(buffer);
		size = sizeof(struct errors);
		status = STATUS_SUCCESS;
		break;
	case IOCTL_ABORT:
		if (in >= sizeof(struct flow))
			status = FwpsFlowAbort0(((struct flow *)buffer)->id);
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
	unregister_callouts();
	stop = TRUE;
	KeSetEvent(&queue_event, 0, FALSE);
	KeWaitForSingleObject(&thread_done, Executive, KernelMode, FALSE, NULL);
	FwpsInjectionHandleDestroy0(injection);
	NdisFreeNetBufferListPool(pool);
	IoDeleteSymbolicLink(&link_name);
	IoDeleteDevice(device);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NET_BUFFER_LIST_POOL_PARAMETERS params = { { 0 } };
	HANDLE handle;
	NTSTATUS status;

	KeInitializeSpinLock(&lock);
	InitializeListHead(&queue);
	KeInitializeEvent(&queue_event, SynchronizationEvent, FALSE);
	KeInitializeEvent(&thread_done, NotificationEvent, FALSE);

	RtlInitUnicodeString(&device_name, L"\\Device\\" TESTSTM_NAME);
	RtlInitUnicodeString(&link_name, L"\\DosDevices\\" TESTSTM_NAME);
	if ((status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device)))
		return status;
	if ((status = IoCreateSymbolicLink(&link_name, &device_name)))
		goto failed_link;
	params.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
	params.Header.Revision = 1;
	params.Header.Size = sizeof(params);
	params.fAllocateNetBuffer = TRUE;
	params.PoolTag = TAG;
	status = STATUS_NO_MEMORY;
	if (!(pool = NdisAllocateNetBufferListPool(NULL, &params)))
		goto failed_pool;
	if ((status = FwpsInjectionHandleCreate0(AF_UNSPEC, FWPS_INJECTION_TYPE_STREAM, &injection)))
		goto failed_handle;
	if ((status = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL, thread, NULL)))
		goto failed_thread;
	ZwClose(handle);

	driver->MajorFunction[IRP_MJ_CREATE] = create_close;
	driver->MajorFunction[IRP_MJ_CLOSE] = create_close;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ioctl;
	driver->DriverUnload = unload;
	return STATUS_SUCCESS;

failed_thread:
	FwpsInjectionHandleDestroy0(injection);
failed_handle:
	NdisFreeNetBufferListPool(pool);
failed_pool:
	IoDeleteSymbolicLink(&link_name);
failed_link:
	IoDeleteDevice(device);
	return status;
}
