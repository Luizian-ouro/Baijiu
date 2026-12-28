// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver with callouts of the Windows Filtering Platform for sockets and
 * connections.  The filters come from connections.c, and say what it does.
 */
#define INITGUID
#include <ntifs.h>
#include <winsock2.h>	/* of wfpcompat */
#define NDIS_SUPPORT_NDIS6 1
#include "ndis.h"
#include "fwpsk.h"
#include "fwpmk.h"
#include "testale.h"

#define TAG 'aswl'

NTSYSAPI NTSTATUS NTAPI ZwClose(HANDLE);

#define KEYS(layer) CALLOUT_KEY(layer), CALLOUT_KEY(layer + 1)
static const GUID keys[LAYERS] = {
	KEYS(L_BIND), KEYS(L_LISTEN), KEYS(L_ACCEPT), KEYS(L_CONNECT), KEYS(L_BIND_REDIRECT), KEYS(L_CONNECT_REDIRECT),
	KEYS(L_FLOW), KEYS(L_RELEASE), KEYS(L_CLOSE)
};

/* The fields that are in every layer, or in many.  They have the same numbers for both protocols. */
struct fields {
	UINT16 ids[2];
	int app, user, local, local_type, local_port, protocol, flags, remote, remote_port, direction;
};

#define COMMON(l) { FWPS_LAYER_##l##_V4, FWPS_LAYER_##l##_V6 }, FWPS_FIELD_##l##_V4_ALE_APP_ID, \
	FWPS_FIELD_##l##_V4_ALE_USER_ID, FWPS_FIELD_##l##_V4_IP_LOCAL_ADDRESS, FWPS_FIELD_##l##_V4_IP_LOCAL_ADDRESS_TYPE, \
	FWPS_FIELD_##l##_V4_IP_LOCAL_PORT
#define PROTOCOL(l) FWPS_FIELD_##l##_V4_IP_PROTOCOL, FWPS_FIELD_##l##_V4_FLAGS
#define REMOTE(l) FWPS_FIELD_##l##_V4_IP_REMOTE_ADDRESS, FWPS_FIELD_##l##_V4_IP_REMOTE_PORT

static const struct fields layer_fields[LAYERS / 2] = {
	{ COMMON(ALE_RESOURCE_ASSIGNMENT), PROTOCOL(ALE_RESOURCE_ASSIGNMENT), -1, -1, -1 },
	{ COMMON(ALE_AUTH_LISTEN), -1, FWPS_FIELD_ALE_AUTH_LISTEN_V4_FLAGS, -1, -1, -1 },
	{ COMMON(ALE_AUTH_RECV_ACCEPT), PROTOCOL(ALE_AUTH_RECV_ACCEPT), REMOTE(ALE_AUTH_RECV_ACCEPT), -1 },
	{ COMMON(ALE_AUTH_CONNECT), PROTOCOL(ALE_AUTH_CONNECT), REMOTE(ALE_AUTH_CONNECT), -1 },
	{ COMMON(ALE_BIND_REDIRECT), PROTOCOL(ALE_BIND_REDIRECT), -1, -1, -1 },
	{ COMMON(ALE_CONNECT_REDIRECT), PROTOCOL(ALE_CONNECT_REDIRECT), REMOTE(ALE_CONNECT_REDIRECT), -1 },
	{ COMMON(ALE_FLOW_ESTABLISHED), PROTOCOL(ALE_FLOW_ESTABLISHED), REMOTE(ALE_FLOW_ESTABLISHED),
	  FWPS_FIELD_ALE_FLOW_ESTABLISHED_V4_DIRECTION },
	{ COMMON(ALE_RESOURCE_RELEASE), PROTOCOL(ALE_RESOURCE_RELEASE), -1, -1, -1 },
	{ COMMON(ALE_ENDPOINT_CLOSURE), PROTOCOL(ALE_ENDPOINT_CLOSURE), REMOTE(ALE_ENDPOINT_CLOSURE), -1 },
};

/* something that is finished by the thread */
struct work {
	LIST_ENTRY entry;
	LARGE_INTEGER time;
	ULONG action, layer;
	UINT64 filter;
	HANDLE completion;	/* of FwpsPendOperation0 */
	UINT64 classify;	/* handle of FwpsAcquireClassifyHandle0 */
	NET_BUFFER_LIST *clone;
	ULONG interface_index, retreat;
};

static DEVICE_OBJECT *device;
static UNICODE_STRING device_name, link_name;
static HANDLE injection[2], redirect_handle;
static KSPIN_LOCK lock;
static struct record records[MAX_RECORDS];
static ULONG record_count;
static struct state state;
static struct settings settings;
static BOOLEAN registered;
static LIST_ENTRY queue;
static KEVENT queue_event, thread_done;
static BOOLEAN stop;

static void failed(NTSTATUS status)
{
	InterlockedExchange(&state.last_error, status);
}

/*
 * decisions
 */

static void decide(ULONG action, FWPS_CLASSIFY_OUT0 *out)
{
	switch (action) {
	case A_HARD_PERMIT:
		out->rights &= ~FWPS_RIGHT_ACTION_WRITE;
		/* fall through */
	case A_PERMIT:
		out->actionType = FWP_ACTION_PERMIT;
		break;
	case A_HARD_BLOCK:
		out->rights &= ~FWPS_RIGHT_ACTION_WRITE;
		/* fall through */
	case A_BLOCK:
		out->actionType = FWP_ACTION_BLOCK;
		break;
	default:
		out->actionType = FWP_ACTION_CONTINUE;
		break;
	}
}

static void set_target(SOCKADDR_STORAGE *addr, int v6)
{
	USHORT port = __builtin_bswap16((USHORT)settings.port);

	if (v6) {
		if (settings.change_address)
			memcpy(&((SOCKADDR_IN6 *)addr)->sin6_addr, settings.address, 16);
		((SOCKADDR_IN6 *)addr)->sin6_port = port;
	} else {
		if (settings.change_address)
			memcpy(&((SOCKADDR_IN *)addr)->sin_addr, settings.address, 4);
		((SOCKADDR_IN *)addr)->sin_port = port;
	}
}

static void redirect(UINT64 classify, UINT64 filter, ULONG layer, FWPS_CLASSIFY_OUT0 *out)
{
	void *data;
	NTSTATUS status = FwpsAcquireWritableLayerDataPointer0(classify, filter, 0, &data, out);

	if (status) {
		failed(status);
		return;
	}
	if (layer < L_CONNECT_REDIRECT) {
		set_target(&((FWPS_BIND_REQUEST0 *)data)->localAddressAndPort, layer & 1);
	} else {
		FWPS_CONNECT_REQUEST0 *request = data;

		set_target(settings.change_local ? &request->localAddressAndPort : &request->remoteAddressAndPort, layer & 1);
		request->localRedirectTargetPID = settings.target_pid;
		if (settings.use_handle)
			request->localRedirectHandle = redirect_handle;
		if (settings.context) {
			request->localRedirectContext = ExAllocatePoolWithTag(NonPagedPool, sizeof(ULONG), TAG);
			if (request->localRedirectContext) {
				*(ULONG *)request->localRedirectContext = settings.context;
				request->localRedirectContextSize = sizeof(ULONG);
			}
		}
	}
	FwpsApplyModifiedLayerData0(classify, data, 0);
	out->actionType = FWP_ACTION_PERMIT;
	out->rights |= FWPS_RIGHT_ACTION_WRITE;
}

static void NTAPI injection_done(void *context, NET_BUFFER_LIST *list, BOOLEAN dispatch)
{
	if (!NT_SUCCESS(list->Status))
		failed(list->Status);
	FwpsFreeCloneNetBufferList0(list, 0);
}

static void finish_work(struct work *work)
{
	NTSTATUS status;

	if (work->completion) {
		FwpsCompleteOperation0(work->completion, work->clone);
		if (work->clone) {
			status = FwpsInjectTransportReceiveAsync0(injection[work->layer & 1], NULL, NULL, 0,
								  work->layer & 1 ? AF_INET6 : AF_INET, DEFAULT_COMPARTMENT_ID,
								  work->interface_index, 0, work->clone, injection_done, NULL);
			if (status) {
				failed(status);
				FwpsFreeCloneNetBufferList0(work->clone, 0);
			}
		}
	} else {
		FWPS_CLASSIFY_OUT0 out = { 0 };

		out.rights = FWPS_RIGHT_ACTION_WRITE;
		if (work->action == A_REDIRECT_LATER)
			redirect(work->classify, work->filter, work->layer, &out);
		else
			decide(settings.answer, &out);
		FwpsCompleteClassify0(work->classify, 0, &out);
		FwpsReleaseClassifyHandle0(work->classify);
	}
	ExFreePoolWithTag(work, TAG);
}

static void NTAPI thread(void *arg)
{
	LARGE_INTEGER timeout;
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
			timeout.QuadPart = settings.delay * -10000ll;
			KeDelayExecutionThread(KernelMode, FALSE, &timeout);
			finish_work(work);
		}
		if (stop)
			break;
	}
	KeSetEvent(&thread_done, 0, FALSE);
	PsTerminateSystemThread(0);
}

static void queue_work(struct work *work)
{
	KIRQL irql;

	InterlockedIncrement((LONG *)&state.pended);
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
	if (v6 && value->type == FWP_BYTE_ARRAY16_TYPE)
		memcpy(address, value->byteArray16, 16);
	if (!v6 && value->type == FWP_UINT32)
		*(ULONG *)address = __builtin_bswap32(value->uint32);
}

static ULONG get_port(const SOCKADDR_STORAGE *addr)
{
	return __builtin_bswap16(((const SOCKADDR_IN *)addr)->sin_port);
}

static void get_requests(struct record *record, void *data)
{
	if (record->layer < L_CONNECT_REDIRECT) {
		FWPS_BIND_REQUEST0 *bind;

		for (bind = data; bind; bind = bind->previousVersion) {
			record->versions++;
			record->modifiers += bind->modifierFilterId != 0;
			record->last_port = get_port(&bind->localAddressAndPort);
			if (record->versions == 1)
				record->first_port = record->last_port;
		}
	} else {
		FWPS_CONNECT_REQUEST0 *connect;

		for (connect = data; connect; connect = connect->previousVersion) {
			record->versions++;
			record->modifiers += connect->modifierFilterId != 0;
			record->last_port = get_port(&connect->remoteAddressAndPort);
			if (record->versions == 1)
				record->first_port = record->last_port;
		}
	}
}

static void get_packet(struct record *record, const FWPS_INCOMING_METADATA_VALUES0 *meta, NET_BUFFER_LIST *list)
{
	ULONG retreat = meta->ipHeaderSize + meta->transportHeaderSize, size;
	NET_BUFFER *buffer = NET_BUFFER_LIST_FIRST_NB(list);
	HANDLE context;
	UCHAR *data;

	record->injection_state = FwpsQueryPacketInjectionState0(injection[record->layer & 1], list, &context);
	record->header_size = meta->ipHeaderSize;
	record->transport_size = meta->transportHeaderSize;
	if (NdisRetreatNetBufferDataStart(buffer, retreat, 0, NULL))
		return;
	size = record->packet_size = NET_BUFFER_DATA_LENGTH(buffer);
	if (size > sizeof(record->packet))
		size = sizeof(record->packet);
	data = NdisGetDataBuffer(buffer, size, record->packet, 1, 0);
	if (data && data != record->packet)
		memcpy(record->packet, data, size);
	NdisAdvanceNetBufferDataStart(buffer, retreat, FALSE, NULL);
}

static void get_values(struct record *record, const struct fields *fields, const FWPS_INCOMING_VALUES0 *values)
{
	const FWPS_INCOMING_VALUE0 *v = values->incomingValue;
	int v6 = record->layer & 1;
	const FWP_VALUE0 *value;
	ULONG size;

	value = &v[fields->app].value;
	if (value->type == FWP_BYTE_BLOB_TYPE && value->byteBlob) {
		size = value->byteBlob->size;
		if (size > sizeof(record->app) - sizeof(WCHAR))
			size = sizeof(record->app) - sizeof(WCHAR);
		memcpy(record->app, value->byteBlob->data, size);
	}
	value = &v[fields->user].value;
	if (value->type == FWP_TOKEN_ACCESS_INFORMATION_TYPE && value->tokenAccessInformation) {
		const TOKEN_ACCESS_INFORMATION *info = (void *)value->tokenAccessInformation->data;

		record->user_ok = info->SidHash->SidCount > 1 && RtlValidSid(info->SidHash->SidAttr[0].Sid);
	}
	get_address(&v[fields->local].value, v6, record->local);
	record->address_type = v[fields->local_type].value.uint8;
	record->local_port = v[fields->local_port].value.uint16;
	record->protocol = fields->protocol < 0 ? 0 : v[fields->protocol].value.uint8;
	record->flags = v[fields->flags].value.uint32;
	if (fields->remote >= 0) {
		get_address(&v[fields->remote].value, v6, record->remote);
		record->remote_port = v[fields->remote_port].value.uint16;
	}
	if (fields->direction >= 0)
		record->direction = v[fields->direction].value.uint32;
}

static void get_metadata(struct record *record, const FWPS_INCOMING_METADATA_VALUES0 *meta)
{
	void *context = NULL;

	record->metadata = meta->currentMetadataValues;
	if (record->metadata & FWPS_METADATA_FIELD_PROCESS_ID)
		record->pid = (ULONG)meta->processId;
	if (record->metadata & FWPS_METADATA_FIELD_FLOW_HANDLE)
		record->flow = meta->flowHandle;
	if (record->metadata & FWPS_METADATA_FIELD_TRANSPORT_ENDPOINT_HANDLE)
		record->endpoint = meta->transportEndpointHandle;
	if (record->metadata & FWPS_METADATA_FIELD_PARENT_ENDPOINT_HANDLE)
		record->parent = meta->parentEndpointHandle;
	if (record->metadata & FWPS_METADATA_FIELD_LOCAL_REDIRECT_TARGET_PID)
		record->target_pid = meta->localRedirectTargetPID;
	if (record->metadata & FWPS_METADATA_FIELD_TOKEN) {
		TOKEN_STATISTICS stats;
		ULONG size;

		if (KeGetCurrentIrql() == PASSIVE_LEVEL)
			record->token_ok = !ZwQueryInformationToken((HANDLE)(ULONG_PTR)meta->token, TokenStatistics,
								    &stats, sizeof(stats), &size);
		else
			record->token_ok = 2;
	}
	if (record->metadata & FWPS_METADATA_FIELD_ORIGINAL_DESTINATION) {
		record->original_port = get_port((SOCKADDR_STORAGE *)meta->originalDestination);
		record->original_address = *(ULONG *)&((SOCKADDR_IN *)meta->originalDestination)->sin_addr;
	}
	if (record->metadata & FWPS_METADATA_FIELD_REDIRECT_RECORD_HANDLE) {
		record->redirect_state = FwpsQueryConnectionRedirectState0(meta->redirectRecords, redirect_handle, &context);
		if (context)
			record->redirect_context = *(ULONG *)context;
	}
}

static void NTAPI classify(const FWPS_INCOMING_VALUES0 *values, const FWPS_INCOMING_METADATA_VALUES0 *meta,
			   void *layer_data, const void *context, const FWPS_FILTER1 *filter, UINT64 flow,
			   FWPS_CLASSIFY_OUT0 *out)
{
	ULONG layer, action = filter->context, retreat;
	struct record *record;
	struct work *work;
	NTSTATUS status;
	KIRQL irql;

	for (layer = 0; layer < LAYERS; layer++)
		if (layer_fields[layer / 2].ids[layer & 1] == values->layerId)
			break;
	if (layer == LAYERS || !(record = ExAllocatePoolWithTag(NonPagedPool, sizeof(*record), TAG)))
		return;
	RtlZeroMemory(record, sizeof(*record));
	record->filter = filter->filterId;
	record->layer = layer;
	record->action = action;
	record->type_before = out->actionType;
	record->rights_before = out->rights;
	record->context = flow;
	record->irql = KeGetCurrentIrql();
	get_values(record, &layer_fields[layer / 2], values);
	get_metadata(record, meta);
	if ((layer & ~1) == L_ACCEPT && layer_data)
		get_packet(record, meta, layer_data);

	if ((layer & ~1) == L_BIND_REDIRECT || (layer & ~1) == L_CONNECT_REDIRECT) {
		UINT64 handle;
		FWPS_CLASSIFY_OUT0 unused = *out;
		void *data;

		status = FwpsAcquireClassifyHandle0((void *)context, 0, &handle);
		if (!status) {
			status = FwpsAcquireWritableLayerDataPointer0(handle, filter->filterId, 0, &data, &unused);
			if (!status)
				get_requests(record, data);
			FwpsReleaseClassifyHandle0(handle);
		}
		if (status)
			failed(status);
	}
	KeAcquireSpinLock(&lock, &irql);
	if (record_count < MAX_RECORDS)
		records[record_count++] = *record;
	else
		state.lost++;
	KeReleaseSpinLock(&lock, irql);

	/* asked again */
	if ((action == A_PEND || action == A_PEND_LOST) &&
	    ((record->flags & FWP_CONDITION_FLAG_IS_REAUTHORIZE) || record->injection_state == FWPS_PACKET_INJECTED_BY_SELF))
		action = settings.answer;
	/* our own redirection */
	if ((action == A_REDIRECT || action == A_REDIRECT_LATER) && record->redirect_state == FWPS_CONNECTION_REDIRECTED_BY_SELF)
		action = A_PERMIT;
	ExFreePoolWithTag(record, TAG);

	if (filter->action.type == FWP_ACTION_CALLOUT_INSPECTION && action != A_CONTEXT)
		return;
	if (!(out->rights & FWPS_RIGHT_ACTION_WRITE) && action != A_HARD_BLOCK && action != A_CONTEXT)
		return;

	switch (action) {
	case A_CONTEXT:
		status = FwpsFlowAssociateContext0(meta->flowHandle, values->layerId, state.ids[layer], 0x1000 + (ULONG)meta->processId);
		if (status)
			failed(status);
		return;
	case A_PEND:
	case A_PEND_LOST:
	case A_PEND_CLASSIFY:
	case A_REDIRECT_LATER:
		if (!(work = ExAllocatePoolWithTag(NonPagedPool, sizeof(*work), TAG)))
			return;
		RtlZeroMemory(work, sizeof(*work));
		work->action = action;
		work->layer = layer;
		work->filter = filter->filterId;
		if (action == A_PEND || action == A_PEND_LOST) {
			status = FwpsPendOperation0(meta->completionHandle, &work->completion);
			if (!status && (layer & ~1) == L_ACCEPT && action == A_PEND) {
				NET_BUFFER *buffer = NET_BUFFER_LIST_FIRST_NB((NET_BUFFER_LIST *)layer_data);

				/* the clone has to start with the header of IP */
				retreat = meta->ipHeaderSize + meta->transportHeaderSize;
				NdisRetreatNetBufferDataStart(buffer, retreat, 0, NULL);
				status = FwpsAllocateCloneNetBufferList0(layer_data, NULL, NULL, 0, &work->clone);
				NdisAdvanceNetBufferDataStart(buffer, retreat, FALSE, NULL);
			}
		} else {
			status = FwpsAcquireClassifyHandle0((void *)context, 0, &work->classify);
			if (!status)
				status = FwpsPendClassify0(work->classify, filter->filterId, 0, out);
		}
		if (status) {
			failed(status);
			ExFreePoolWithTag(work, TAG);
			return;
		}
		out->actionType = FWP_ACTION_BLOCK;
		out->rights &= ~FWPS_RIGHT_ACTION_WRITE;
		out->flags |= FWPS_CLASSIFY_OUT_FLAG_ABSORB;
		queue_work(work);
		return;
	case A_REDIRECT: {
		UINT64 handle;

		status = FwpsAcquireClassifyHandle0((void *)context, 0, &handle);
		if (status) {
			failed(status);
			return;
		}
		redirect(handle, filter->filterId, layer, out);
		FwpsReleaseClassifyHandle0(handle);
		return;
	}
	default:
		decide(action, out);
		return;
	}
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
	struct flow *flow = buffer;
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
	case IOCTL_REMOVE:
		if (in >= sizeof(*flow) && flow->layer < LAYERS)
			status = FwpsFlowRemoveContext0(flow->id, layer_fields[flow->layer / 2].ids[flow->layer & 1],
							state.ids[flow->layer]);
		break;
	case IOCTL_ABORT:
		if (in >= sizeof(*flow))
			status = FwpsFlowAbort0(flow->id);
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
	FwpsRedirectHandleDestroy0(redirect_handle);
	FwpsInjectionHandleDestroy0(injection[0]);
	FwpsInjectionHandleDestroy0(injection[1]);
	IoDeleteSymbolicLink(&link_name);
	IoDeleteDevice(device);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	HANDLE handle;
	NTSTATUS status;

	KeInitializeSpinLock(&lock);
	InitializeListHead(&queue);
	KeInitializeEvent(&queue_event, SynchronizationEvent, FALSE);
	KeInitializeEvent(&thread_done, NotificationEvent, FALSE);

	RtlInitUnicodeString(&device_name, L"\\Device\\" TESTALE_NAME);
	RtlInitUnicodeString(&link_name, L"\\DosDevices\\" TESTALE_NAME);
	if ((status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device)))
		return status;
	if ((status = IoCreateSymbolicLink(&link_name, &device_name)))
		goto failed_link;
	if ((status = FwpsInjectionHandleCreate0(AF_INET, FWPS_INJECTION_TYPE_TRANSPORT, &injection[0])))
		goto failed_handle;
	if ((status = FwpsInjectionHandleCreate0(AF_INET6, FWPS_INJECTION_TYPE_TRANSPORT, &injection[1])))
		goto failed_handle2;
	if ((status = FwpsRedirectHandleCreate0(&keys[0], 0, &redirect_handle)))
		goto failed_redirect;
	if ((status = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL, thread, NULL)))
		goto failed_thread;
	ZwClose(handle);

	driver->MajorFunction[IRP_MJ_CREATE] = create_close;
	driver->MajorFunction[IRP_MJ_CLOSE] = create_close;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ioctl;
	driver->DriverUnload = unload;
	return STATUS_SUCCESS;

failed_thread:
	FwpsRedirectHandleDestroy0(redirect_handle);
failed_redirect:
	FwpsInjectionHandleDestroy0(injection[1]);
failed_handle2:
	FwpsInjectionHandleDestroy0(injection[0]);
failed_handle:
	IoDeleteSymbolicLink(&link_name);
failed_link:
	IoDeleteDevice(device);
	return status;
}
