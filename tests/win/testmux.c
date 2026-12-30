// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * An intermediate driver: a protocol for the network adapters that already exist, and adapters of its own that send
 * and receive through them.  The configuration of the protocol says which ones, in the value UpperBindings of
 * the section for an adapter.  There is a version of it for NDIS 5.1 and one for NDIS 6.  See netmux.c.
 */
#include <ntifs.h>
#include <stdio.h>
#define NDIS_SUPPORT_NDIS6 1
#define NDIS_MINIPORT_DRIVER 1
#define NDIS51_MINIPORT 1
#include "types.h"	/* of wfpcompat */
#include "ndis.h"
#include "testmux.h"

#define TAG 'xrsl'
#define HEADER 14
#define MAX_LOWER 8
#define MTU 1500
#define SPEED 50000000ull

NTSYSAPI NTSTATUS NTAPI ZwClose(HANDLE);

struct lower;

/* an adapter of this driver */
struct upper {
	struct upper_info info;
	struct lower *lower;
	NDIS_STRING name;
	NDIS_HANDLE handle;	/* while it is initialized */
	LONG sending;
	ULONG filter;
	/* the request that the adapter below has got */
	NDIS_OID_REQUEST oid_request, *original;
	NDIS_REQUEST request;
	ULONG *done, *needed;
	/* the protocol above it */
	NDIS_HANDLE open;
	KEVENT event;
	NDIS_STATUS status;
};

/* an adapter below */
struct lower {
	NDIS_HANDLE handle;
	NDIS_MEDIUM media[1];
	UINT selected;
	KEVENT event;
	NDIS_STATUS status;
	NDIS_OID_REQUEST oid_request;
	NDIS_REQUEST request;
	ULONG filter;
	WCHAR section[200];	/* its configuration, for NDIS 5 */
};

struct send_context {
	struct upper *upper;
	NDIS_PACKET *original;
};

static struct mux_state state;
static struct upper uppers[MAX_UPPER];
static struct lower *lowers[MAX_LOWER];
static KSPIN_LOCK lock;
static NDIS_HANDLE wrapper, miniport_driver, protocol, above, packet_pool;
static NDIS_HANDLE control;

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

static void wait_sending(struct upper *u)
{
	int i;

	for (i = 0; i < 500 && u->sending; i++)
		NdisMSleep(10000);
	if (u->sending)
		bad("frames that were not sent", u->sending);
}

static BOOLEAN is_for(struct upper *u, const UCHAR *frame)
{
	return u->info.used && u->handle && ((frame[0] & 1) || RtlCompareMemory(frame, u->info.mac, 6) == 6);
}

/* --- the adapters below --- */

static void set_filter(struct lower *l)
{
	NDIS_STATUS status;

	/* the adapters above have other addresses */
	l->filter = NDIS_PACKET_TYPE_PROMISCUOUS;
	KeClearEvent(&l->event);
	if (state.mode == MODE_NDIS6) {
		l->oid_request.Header.Type = NDIS_OBJECT_TYPE_OID_REQUEST;
		l->oid_request.Header.Revision = NDIS_OID_REQUEST_REVISION_1;
		l->oid_request.Header.Size = NDIS_SIZEOF_OID_REQUEST_REVISION_1;
		l->oid_request.RequestType = NdisRequestSetInformation;
		l->oid_request.DATA.SET_INFORMATION.Oid = OID_GEN_CURRENT_PACKET_FILTER;
		l->oid_request.DATA.SET_INFORMATION.InformationBuffer = &l->filter;
		l->oid_request.DATA.SET_INFORMATION.InformationBufferLength = sizeof(l->filter);
		status = NdisOidRequest(l->handle, &l->oid_request);
	} else {
		l->request.RequestType = NdisRequestSetInformation;
		l->request.DATA.SET_INFORMATION.Oid = OID_GEN_CURRENT_PACKET_FILTER;
		l->request.DATA.SET_INFORMATION.InformationBuffer = &l->filter;
		l->request.DATA.SET_INFORMATION.InformationBufferLength = sizeof(l->filter);
		NdisRequest(&status, l->handle, &l->request);
	}
	if (status == NDIS_STATUS_PENDING) {
		wait(&l->event, "setting the filter takes too long");
		status = l->status;
	}
	if (status)
		bad("no filter", status);
}

static NDIS_STATUS halt_upper(struct upper *u)
{
	if (u->handle)
		return NdisIMDeInitializeDeviceInstance(u->handle);
	return NdisIMCancelInitializeDeviceInstance(miniport_driver, &u->name);
}

static void remove_upper(struct upper *u)
{
	halt_upper(u);
	if (u->handle)
		bad("an adapter is still there", u->info.started);
	u->info.used = 0;
}

static void add_upper(struct lower *l, NDIS_STRING *name)
{
	NDIS_STATUS status;
	struct upper *u;
	ULONG i;

	for (i = 0; i < MAX_UPPER && uppers[i].info.used; i++)
		;
	if (i == MAX_UPPER || name->Length >= sizeof(u->info.name)) {
		bad("too much in UpperBindings", i);
		return;
	}
	u = &uppers[i];
	RtlZeroMemory(u, sizeof(*u));
	KeInitializeEvent(&u->event, SynchronizationEvent, FALSE);
	u->lower = l;
	u->info.mac[0] = 2;
	u->info.mac[1] = 0x4c;
	u->info.mac[2] = 0x53;
	u->info.mac[3] = 0x57;
	u->info.mac[4] = 0x40 + state.mode;
	u->info.mac[5] = (UCHAR)i;
	RtlCopyMemory(u->info.name, name->Buffer, name->Length);
	NdisInitUnicodeString(&u->name, u->info.name);
	u->info.used = 1;
	/* the adapter may be initialized before this returns */
	if ((status = NdisIMInitializeDeviceInstanceEx(miniport_driver, &u->name, u)))
		bad("NdisIMInitializeDeviceInstanceEx", status);
}

static NDIS_STATUS open_configuration(struct lower *l, NDIS_HANDLE *config)
{
	NDIS_CONFIGURATION_OBJECT object;
	NDIS_STRING section;
	NDIS_STATUS status;

	if (state.mode == MODE_NDIS5) {
		NdisInitUnicodeString(&section, l->section);
		NdisOpenProtocolConfiguration(&status, config, &section);
		return status;
	}
	RtlZeroMemory(&object, sizeof(object));
	object.Header.Type = NDIS_OBJECT_TYPE_CONFIGURATION_OBJECT;
	object.Header.Revision = 1;
	object.Header.Size = sizeof(object);
	object.NdisHandle = l->handle;
	return NdisOpenConfigurationEx(&object, config);
}

/* Which adapters of this driver are above that one: end those that aren't any more, or give the new ones to NDIS. */
static void read_bindings(struct lower *l, BOOLEAN add)
{
	NDIS_STRING key, name;
	NDIS_CONFIGURATION_PARAMETER *value;
	BOOLEAN found[MAX_UPPER] = { 0 };
	WCHAR *str = NULL, *end = NULL;
	NDIS_HANDLE config;
	NDIS_STATUS status;
	ULONG i;

	if ((status = open_configuration(l, &config))) {
		bad("no configuration for the adapter", status);
		return;
	}
	NdisInitUnicodeString(&key, L"UpperBindings");
	NdisReadConfiguration(&status, &value, config, &key, NdisParameterMultiString);
	if (!status) {
		if (value->ParameterType != NdisParameterMultiString)
			bad("type of UpperBindings", value->ParameterType);
		str = value->ParameterData.StringData.Buffer;
		end = str + value->ParameterData.StringData.Length / sizeof(WCHAR);
	}
	for (; str < end && *str; str += name.Length / sizeof(WCHAR) + 1) {
		NdisInitUnicodeString(&name, str);
		for (i = 0; i < MAX_UPPER; i++)
			if (uppers[i].info.used && RtlEqualUnicodeString(&uppers[i].name, &name, TRUE))
				break;
		if (i < MAX_UPPER && uppers[i].lower == l)
			found[i] = TRUE;
		if (i == MAX_UPPER && add)
			add_upper(l, &name);
	}
	NdisCloseConfiguration(config);
	for (i = 0; !add && i < MAX_UPPER; i++)
		if (uppers[i].info.used && uppers[i].lower == l && !found[i])
			remove_upper(&uppers[i]);
}

static void read_all_bindings(void)
{
	int i;

	/* an adapter can move from one to another */
	for (i = 0; i < MAX_LOWER; i++)
		if (lowers[i])
			read_bindings(lowers[i], FALSE);
	for (i = 0; i < MAX_LOWER; i++)
		if (lowers[i])
			read_bindings(lowers[i], TRUE);
}

static void add_lower(struct lower *l)
{
	int i;

	for (i = 0; i < MAX_LOWER && lowers[i]; i++)
		;
	if (i == MAX_LOWER) {
		bad("too many adapters", i);
		return;
	}
	lowers[i] = l;
	state.bound++;
	set_filter(l);
	read_bindings(l, TRUE);
}

static void NTAPI open_complete6(NDIS_HANDLE context, NDIS_STATUS status)
{
	struct lower *l = context;

	l->status = status;
	KeSetEvent(&l->event, 0, FALSE);
}

static void NTAPI open_complete5(NDIS_HANDLE context, NDIS_STATUS status, NDIS_STATUS error)
{
	open_complete6(context, status);
}

static void NTAPI close_complete6(NDIS_HANDLE context)
{
	open_complete6(context, NDIS_STATUS_SUCCESS);
}

static struct lower *new_lower(void)
{
	struct lower *l = ExAllocatePoolWithTag(NonPagedPool, sizeof(*l), TAG);

	if (!l)
		return NULL;
	RtlZeroMemory(l, sizeof(*l));
	KeInitializeEvent(&l->event, SynchronizationEvent, FALSE);
	l->media[0] = NdisMedium802_3;
	return l;
}

static NDIS_STATUS NTAPI bind6(NDIS_HANDLE protocol_context, NDIS_HANDLE bind_context, NDIS_BIND_PARAMETERS *params)
{
	NET_FRAME_TYPE types[1] = { 0 };
	NDIS_OPEN_PARAMETERS open;
	NDIS_STATUS status;
	struct lower *l;
	ULONG i;

	for (i = 0; i < MAX_UPPER; i++)
		if (uppers[i].info.used && RtlEqualUnicodeString(&uppers[i].name, params->AdapterName, TRUE))
			return NDIS_STATUS_NOT_SUPPORTED;	/* it's from here */
	if (params->MediaType != NdisMedium802_3 || !(l = new_lower()))
		return NDIS_STATUS_NOT_SUPPORTED;
	RtlZeroMemory(&open, sizeof(open));
	open.Header.Type = NDIS_OBJECT_TYPE_OPEN_PARAMETERS;
	open.Header.Revision = NDIS_OPEN_PARAMETERS_REVISION_1;
	open.Header.Size = NDIS_SIZEOF_OPEN_PARAMETERS_REVISION_1;
	open.AdapterName = params->AdapterName;
	open.MediumArray = l->media;
	open.MediumArraySize = 1;
	open.SelectedMediumIndex = &l->selected;
	open.FrameTypeArray = types;
	status = NdisOpenAdapterEx(protocol, l, &open, bind_context, &l->handle);
	if (status == NDIS_STATUS_PENDING) {
		wait(&l->event, "opening an adapter takes too long");
		status = l->status;
	}
	if (status) {
		ExFreePoolWithTag(l, TAG);
		return status;
	}
	add_lower(l);
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI bind5(NDIS_STATUS *status, NDIS_HANDLE bind_context, NDIS_STRING *name, void *specific1, void *specific2)
{
	NDIS_STRING *section = specific1;
	NDIS_STATUS error;
	struct lower *l;
	ULONG i;

	*status = NDIS_STATUS_NOT_SUPPORTED;
	for (i = 0; i < MAX_UPPER; i++)
		if (uppers[i].info.used && RtlEqualUnicodeString(&uppers[i].name, name, TRUE))
			return;
	if (!(l = new_lower()))
		return;
	NdisOpenAdapter(status, &error, &l->handle, &l->selected, l->media, 1, protocol, l, name, 0, NULL);
	if (*status == NDIS_STATUS_PENDING) {
		wait(&l->event, "opening an adapter takes too long");
		*status = l->status;
	}
	if (*status) {
		ExFreePoolWithTag(l, TAG);
		return;
	}
	if (section->Length < sizeof(l->section))
		RtlCopyMemory(l->section, section->Buffer, section->Length);
	add_lower(l);
}

static NDIS_STATUS NTAPI unbind6(NDIS_HANDLE unbind_context, NDIS_HANDLE context)
{
	struct lower *l = context;
	NDIS_STATUS status;
	ULONG i;

	for (i = 0; i < MAX_LOWER; i++)
		if (lowers[i] == l)
			lowers[i] = NULL;
	for (i = 0; i < MAX_UPPER; i++)
		if (uppers[i].info.used && uppers[i].lower == l)
			remove_upper(&uppers[i]);
	KeClearEvent(&l->event);
	if (state.mode == MODE_NDIS6)
		status = NdisCloseAdapterEx(l->handle);
	else
		NdisCloseAdapter(&status, l->handle);
	if (status == NDIS_STATUS_PENDING)
		wait(&l->event, "closing an adapter takes too long");
	ExFreePoolWithTag(l, TAG);
	state.bound--;
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI unbind5(NDIS_STATUS *status, NDIS_HANDLE context, NDIS_HANDLE unbind_context)
{
	*status = unbind6(unbind_context, context);
}

static void enable_upper(const NDIS_STRING *name)
{
	ULONG i;

	for (i = 0; i < MAX_UPPER; i++) {
		if (!uppers[i].info.used || !RtlEqualUnicodeString(&uppers[i].name, name, TRUE))
			continue;
		uppers[i].info.enabled++;
		NdisIMInitializeDeviceInstanceEx(miniport_driver, &uppers[i].name, &uppers[i]);
		return;
	}
	bad("an unknown device was enabled", name->Length);
}

static NDIS_STATUS NTAPI event5(NDIS_HANDLE context, NET_PNP_EVENT *event)
{
	if (event->NetEvent == NetEventIMReEnableDevice) {
		if (context || event->BufferLength != sizeof(NDIS_STRING))
			bad("an event for a device", event->BufferLength);
		else
			enable_upper(event->Buffer);
	}
	if (event->NetEvent == NetEventReconfigure) {
		state.reconfigured++;
		read_all_bindings();
	}
	return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS NTAPI event6(NDIS_HANDLE context, NET_PNP_EVENT_NOTIFICATION *notification)
{
	return event5(context, &notification->NetPnPEvent);
}

static void NTAPI status5(NDIS_HANDLE context, NDIS_STATUS status, void *data, UINT size)
{
}

static void NTAPI status6(NDIS_HANDLE context, NDIS_STATUS_INDICATION *indication)
{
}

static void NTAPI nothing(NDIS_HANDLE context)
{
}

/* --- requests --- */

/* What this driver knows itself.  FALSE if the adapter below should say it. */
static BOOLEAN query(struct upper *u, NDIS_OID oid, void *buffer, ULONG size, ULONG *done, ULONG *needed,
		     NDIS_STATUS *status)
{
	static const NDIS_OID oids[] = { OID_GEN_SUPPORTED_LIST, OID_GEN_HARDWARE_STATUS, OID_GEN_MEDIA_SUPPORTED,
		OID_GEN_MEDIA_IN_USE, OID_GEN_MAXIMUM_LOOKAHEAD, OID_GEN_MAXIMUM_FRAME_SIZE, OID_GEN_LINK_SPEED,
		OID_GEN_TRANSMIT_BUFFER_SPACE, OID_GEN_RECEIVE_BUFFER_SPACE, OID_GEN_TRANSMIT_BLOCK_SIZE,
		OID_GEN_RECEIVE_BLOCK_SIZE, OID_GEN_VENDOR_ID, OID_GEN_VENDOR_DESCRIPTION, OID_GEN_CURRENT_PACKET_FILTER,
		OID_GEN_CURRENT_LOOKAHEAD, OID_GEN_DRIVER_VERSION, OID_GEN_MAXIMUM_TOTAL_SIZE, OID_GEN_MAC_OPTIONS,
		OID_GEN_MEDIA_CONNECT_STATUS, OID_GEN_MAXIMUM_SEND_PACKETS, OID_GEN_XMIT_OK, OID_GEN_RCV_OK,
		OID_802_3_PERMANENT_ADDRESS, OID_802_3_CURRENT_ADDRESS, OID_802_3_MULTICAST_LIST,
		OID_802_3_MAXIMUM_LIST_SIZE };
	static const char vendor[] = "LSW test";
	const void *data;
	USHORT version;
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
	case OID_GEN_CURRENT_LOOKAHEAD:
	case OID_GEN_MAXIMUM_FRAME_SIZE:
		value = MTU;
		break;
	case OID_GEN_LINK_SPEED:
		value = (ULONG)(SPEED / 100);
		break;
	case OID_GEN_TRANSMIT_BUFFER_SPACE:
	case OID_GEN_RECEIVE_BUFFER_SPACE:
	case OID_GEN_TRANSMIT_BLOCK_SIZE:
	case OID_GEN_RECEIVE_BLOCK_SIZE:
	case OID_GEN_MAXIMUM_TOTAL_SIZE:
		value = MTU + HEADER;
		break;
	case OID_GEN_VENDOR_ID:
		value = 0xffffff;
		break;
	case OID_GEN_VENDOR_DESCRIPTION:
		data = vendor;
		length = sizeof(vendor);
		break;
	case OID_GEN_CURRENT_PACKET_FILTER:
		value = u->filter;
		break;
	case OID_GEN_DRIVER_VERSION:
		version = state.mode == MODE_NDIS6 ? 0x600 : 0x501;
		data = &version;
		length = sizeof(version);
		break;
	case OID_GEN_MAC_OPTIONS:
		value = NDIS_MAC_OPTION_NO_LOOPBACK;
		break;
	case OID_GEN_MEDIA_CONNECT_STATUS:
		value = NdisMediaStateConnected;
		break;
	case OID_GEN_MAXIMUM_SEND_PACKETS:
		value = 8;
		break;
	case OID_GEN_XMIT_OK:
		value = u->info.sent;
		break;
	case OID_GEN_RCV_OK:
		value = u->info.received;
		break;
	case OID_802_3_PERMANENT_ADDRESS:
	case OID_802_3_CURRENT_ADDRESS:
		data = u->info.mac;
		length = 6;
		break;
	case OID_802_3_MULTICAST_LIST:
		length = 0;
		break;
	case OID_802_3_MAXIMUM_LIST_SIZE:
		value = 32;
		break;
	default:
		return FALSE;
	}
	*done = *needed = 0;
	if (size < length) {
		*needed = length;
		*status = NDIS_STATUS_INVALID_LENGTH;
		return TRUE;
	}
	RtlCopyMemory(buffer, data, length);
	*done = length;
	*status = NDIS_STATUS_SUCCESS;
	return TRUE;
}

static BOOLEAN set(struct upper *u, NDIS_OID oid, void *buffer, ULONG size, ULONG *done, ULONG *needed, NDIS_STATUS *status)
{
	*done = size;
	*needed = 0;
	*status = NDIS_STATUS_SUCCESS;
	switch (oid) {
	case OID_GEN_CURRENT_PACKET_FILTER:
		if (size != sizeof(ULONG)) {
			*done = 0;
			*needed = sizeof(ULONG);
			*status = NDIS_STATUS_INVALID_LENGTH;
		} else {
			u->filter = *(ULONG *)buffer;
		}
		return TRUE;
	case OID_GEN_CURRENT_LOOKAHEAD:
	case OID_802_3_MULTICAST_LIST:
	case OID_GEN_NETWORK_LAYER_ADDRESSES:
		return TRUE;
	}
	*done = 0;
	return FALSE;
}

static void NTAPI oid_complete5(NDIS_HANDLE context, NDIS_REQUEST *request, NDIS_STATUS status)
{
	struct lower *l = context;
	struct upper *u;

	if (request == &l->request) {
		open_complete6(l, status);
		return;
	}
	u = CONTAINING_RECORD(request, struct upper, request);
	*u->done = request->DATA.QUERY_INFORMATION.BytesWritten;
	*u->needed = request->DATA.QUERY_INFORMATION.BytesNeeded;
	if (request->RequestType == NdisRequestSetInformation)
		NdisMSetInformationComplete(u->handle, status);
	else
		NdisMQueryInformationComplete(u->handle, status);
}

static NDIS_STATUS forward5(struct upper *u, BOOLEAN set, NDIS_OID oid, void *buffer, ULONG size, ULONG *done, ULONG *needed)
{
	NDIS_STATUS status;

	u->info.forwarded++;
	RtlZeroMemory(&u->request, sizeof(u->request));
	u->request.RequestType = set ? NdisRequestSetInformation : NdisRequestQueryInformation;
	u->request.DATA.QUERY_INFORMATION.Oid = oid;
	u->request.DATA.QUERY_INFORMATION.InformationBuffer = buffer;
	u->request.DATA.QUERY_INFORMATION.InformationBufferLength = size;
	u->done = done;
	u->needed = needed;
	NdisRequest(&status, u->lower->handle, &u->request);
	if (status != NDIS_STATUS_PENDING) {
		*done = u->request.DATA.QUERY_INFORMATION.BytesWritten;
		*needed = u->request.DATA.QUERY_INFORMATION.BytesNeeded;
	}
	return status;
}

static NDIS_STATUS NTAPI mini_query(NDIS_HANDLE context, NDIS_OID oid, void *buffer, ULONG size, ULONG *done, ULONG *needed)
{
	NDIS_STATUS status;

	return query(context, oid, buffer, size, done, needed, &status) ? status :
		forward5(context, FALSE, oid, buffer, size, done, needed);
}

static NDIS_STATUS NTAPI mini_set(NDIS_HANDLE context, NDIS_OID oid, void *buffer, ULONG size, ULONG *done, ULONG *needed)
{
	NDIS_STATUS status;

	return set(context, oid, buffer, size, done, needed, &status) ? status :
		forward5(context, TRUE, oid, buffer, size, done, needed);
}

static void copy_result(struct upper *u, NDIS_OID_REQUEST *to)
{
	/* the fields of both kinds are in the same place */
	to->DATA.QUERY_INFORMATION.BytesWritten = u->oid_request.DATA.QUERY_INFORMATION.BytesWritten;
	to->DATA.QUERY_INFORMATION.BytesNeeded = u->oid_request.DATA.QUERY_INFORMATION.BytesNeeded;
}

static void NTAPI oid_complete6(NDIS_HANDLE context, NDIS_OID_REQUEST *request, NDIS_STATUS status)
{
	struct lower *l = context;
	NDIS_OID_REQUEST *original;
	struct upper *u;

	if (request == &l->oid_request) {
		open_complete6(l, status);
		return;
	}
	u = CONTAINING_RECORD(request, struct upper, oid_request);
	original = u->original;
	copy_result(u, original);
	NdisMOidRequestComplete(u->handle, original, status);
}

static NDIS_STATUS NTAPI mini_oid(NDIS_HANDLE context, NDIS_OID_REQUEST *request)
{
	struct upper *u = context;
	NDIS_STATUS status;
	ULONG done, needed;
	BOOLEAN known;

	if (request->RequestType == NdisRequestSetInformation)
		known = set(u, request->DATA.SET_INFORMATION.Oid, request->DATA.SET_INFORMATION.InformationBuffer,
			    request->DATA.SET_INFORMATION.InformationBufferLength, &done, &needed, &status);
	else if (request->RequestType == NdisRequestQueryInformation || request->RequestType == NdisRequestQueryStatistics)
		known = query(u, request->DATA.QUERY_INFORMATION.Oid, request->DATA.QUERY_INFORMATION.InformationBuffer,
			      request->DATA.QUERY_INFORMATION.InformationBufferLength, &done, &needed, &status);
	else
		return NDIS_STATUS_NOT_SUPPORTED;
	if (known) {
		request->DATA.QUERY_INFORMATION.BytesWritten = done;
		request->DATA.QUERY_INFORMATION.BytesNeeded = needed;
		return status;
	}
	u->info.forwarded++;
	u->original = request;
	RtlZeroMemory(&u->oid_request, sizeof(u->oid_request));
	u->oid_request.Header.Type = NDIS_OBJECT_TYPE_OID_REQUEST;
	u->oid_request.Header.Revision = NDIS_OID_REQUEST_REVISION_1;
	u->oid_request.Header.Size = NDIS_SIZEOF_OID_REQUEST_REVISION_1;
	u->oid_request.RequestType = request->RequestType;
	u->oid_request.DATA = request->DATA;
	status = NdisOidRequest(u->lower->handle, &u->oid_request);
	if (status != NDIS_STATUS_PENDING)
		copy_result(u, request);
	return status;
}

static void NTAPI mini_cancel_oid(NDIS_HANDLE context, void *id)
{
}

/* --- frames --- */

static void NTAPI send_complete5(NDIS_HANDLE context, NDIS_PACKET *packet, NDIS_STATUS status)
{
	struct send_context *send = (struct send_context *)packet->ProtocolReserved;
	NDIS_PACKET *original = send->original;
	struct upper *u = send->upper;

	NdisIMCopySendCompletePerPacketInfo(original, packet);
	NdisFreePacket(packet);
	NdisMSendComplete(u->handle, original, status);
	InterlockedDecrement(&u->sending);
}

static void NTAPI mini_send_packets(NDIS_HANDLE context, NDIS_PACKET **packets, UINT count)
{
	struct upper *u = context;
	struct send_context *send;
	NDIS_PACKET *packet;
	NDIS_STATUS status;
	BOOLEAN remaining;
	UINT i;

	for (i = 0; i < count; i++) {
		if (NdisIMGetCurrentPacketStack(packets[i], &remaining) && remaining)
			InterlockedIncrement((LONG *)&state.packet_stacks);
		NdisAllocatePacket(&status, &packet, packet_pool);
		if (status) {
			NdisMSendComplete(u->handle, packets[i], NDIS_STATUS_RESOURCES);
			continue;
		}
		send = (struct send_context *)packet->ProtocolReserved;
		send->upper = u;
		send->original = packets[i];
		packet->Private.Head = packets[i]->Private.Head;
		packet->Private.Tail = packets[i]->Private.Tail;
		packet->Private.ValidCounts = FALSE;
		NdisIMCopySendPerPacketInfo(packet, packets[i]);
		InterlockedIncrement(&u->sending);
		InterlockedIncrement((LONG *)&u->info.sent);
		NdisSend(&status, u->lower->handle, packet);
		if (status != NDIS_STATUS_PENDING)
			send_complete5(u->lower, packet, status);
	}
}

static INT NTAPI receive_packet(NDIS_HANDLE context, NDIS_PACKET *packet)
{
	struct lower *l = context;
	NDIS_BUFFER *buffer;
	NDIS_STATUS status;
	UINT length, total;
	UCHAR *data;
	ULONG i;

	NdisGetFirstBufferFromPacketSafe(packet, &buffer, (void **)&data, &length, &total, NormalPagePriority);
	if (!data || length < HEADER) {
		bad("start of a frame", length);
		return 0;
	}
	for (i = 0; i < MAX_UPPER; i++) {
		struct upper *u = &uppers[i];
		NDIS_PACKET *copy;

		if (!is_for(u, data) || u->lower != l)
			continue;
		NdisAllocatePacket(&status, &copy, packet_pool);
		if (status)
			continue;
		copy->Private.Head = packet->Private.Head;
		copy->Private.Tail = packet->Private.Tail;
		copy->Private.ValidCounts = FALSE;
		NDIS_SET_PACKET_HEADER_SIZE(copy, HEADER);
		NDIS_SET_PACKET_STATUS(copy, NDIS_STATUS_RESOURCES);
		InterlockedIncrement((LONG *)&u->info.received);
		NdisMIndicateReceivePacket(u->handle, &copy, 1);
		NdisFreePacket(copy);
	}
	return 0;
}

static NDIS_STATUS NTAPI receive5(NDIS_HANDLE context, NDIS_HANDLE receive, void *header, UINT header_size, void *data,
				  UINT lookahead, UINT size)
{
	bad("a frame without a packet", size);
	return NDIS_STATUS_NOT_ACCEPTED;
}

static void NTAPI transfer_complete(NDIS_HANDLE context, NDIS_PACKET *packet, NDIS_STATUS status, UINT count)
{
	bad("data that nobody asked for", count);
}

static void NTAPI mini_return(NDIS_HANDLE context, NDIS_PACKET *packet)
{
	bad("a packet came back that wasn't given away", 0);
}

/* the lists go through this driver as they are, with a little more in their context */
static void NTAPI send_complete6(NDIS_HANDLE context, NET_BUFFER_LIST *lists, ULONG flags)
{
	NET_BUFFER_LIST *list, *next;

	for (list = lists; list; list = next) {
		struct send_context *send = (struct send_context *)NET_BUFFER_LIST_CONTEXT_DATA_START(list);
		struct upper *u = send->upper;

		next = NET_BUFFER_LIST_NEXT_NBL(list);
		NET_BUFFER_LIST_NEXT_NBL(list) = NULL;
		list->SourceHandle = (NDIS_HANDLE)send->original;
		NdisFreeNetBufferListContext(list, sizeof(*send));
		NdisMSendNetBufferListsComplete(u->handle, list, flags & NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL);
		InterlockedDecrement(&u->sending);
	}
}

static void NTAPI mini_send_lists(NDIS_HANDLE context, NET_BUFFER_LIST *lists, NDIS_PORT_NUMBER port, ULONG flags)
{
	struct upper *u = context;
	NET_BUFFER_LIST *list, *next;
	NET_BUFFER *nb;

	for (list = lists; list; list = next) {
		struct send_context *send;

		next = NET_BUFFER_LIST_NEXT_NBL(list);
		NET_BUFFER_LIST_NEXT_NBL(list) = NULL;
		if (NdisAllocateNetBufferListContext(list, sizeof(*send), 0, TAG)) {
			NET_BUFFER_LIST_STATUS(list) = NDIS_STATUS_RESOURCES;
			NdisMSendNetBufferListsComplete(u->handle, list, flags & NDIS_SEND_FLAGS_DISPATCH_LEVEL ?
							NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0);
			continue;
		}
		send = (struct send_context *)NET_BUFFER_LIST_CONTEXT_DATA_START(list);
		send->upper = u;
		send->original = (NDIS_PACKET *)list->SourceHandle;
		list->SourceHandle = u->lower->handle;
		for (nb = NET_BUFFER_LIST_FIRST_NB(list); nb; nb = NET_BUFFER_NEXT_NB(nb))
			InterlockedIncrement((LONG *)&u->info.sent);
		InterlockedIncrement(&u->sending);
		NdisSendNetBufferLists(u->lower->handle, list, 0, flags & NDIS_SEND_FLAGS_DISPATCH_LEVEL);
	}
}

static void NTAPI receive6(NDIS_HANDLE context, NET_BUFFER_LIST *lists, NDIS_PORT_NUMBER port, ULONG count, ULONG flags)
{
	ULONG up_flags = NDIS_RECEIVE_FLAGS_RESOURCES | (flags & NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL), i;
	struct lower *l = context;
	NET_BUFFER_LIST *list, *next;

	for (list = lists; list; list = next) {
		UCHAR header[HEADER], *data;

		next = NET_BUFFER_LIST_NEXT_NBL(list);
		NET_BUFFER_LIST_NEXT_NBL(list) = NULL;
		data = NdisGetDataBuffer(NET_BUFFER_LIST_FIRST_NB(list), HEADER, header, 1, 0);
		for (i = 0; data && i < MAX_UPPER; i++) {
			struct upper *u = &uppers[i];

			if (!is_for(u, data) || u->lower != l)
				continue;
			InterlockedIncrement((LONG *)&u->info.received);
			NdisMIndicateReceiveNetBufferLists(u->handle, list, 0, 1, up_flags);
		}
		NET_BUFFER_LIST_NEXT_NBL(list) = next;
	}
	if (!(flags & NDIS_RECEIVE_FLAGS_RESOURCES))
		NdisReturnNetBufferLists(l->handle, lists, flags & NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL ?
					 NDIS_RETURN_FLAGS_DISPATCH_LEVEL : 0);
}

static void NTAPI mini_return_lists(NDIS_HANDLE context, NET_BUFFER_LIST *lists, ULONG flags)
{
	bad("lists came back that weren't given away", 0);
}

/* --- the adapters of this driver --- */

static struct upper *find_upper(NDIS_HANDLE handle, void *context)
{
	struct upper *u = NdisIMGetDeviceContext(handle);

	if (u < uppers || u >= uppers + MAX_UPPER || !u->info.used || u->handle) {
		bad("the context of an adapter", PtrToUlong(u));
		return NULL;
	}
	u->info.context = u == context;
	return u;
}

/* not documented, but drivers use it to find their adapter in a request for its device */
NTSYSAPI void *NTAPI NdisWdfGetAdapterContextFromAdapterHandle(void *extension);

static void check_context(struct upper *u, NDIS_HANDLE handle)
{
	DEVICE_OBJECT *device = NULL;

	NdisMGetDeviceProperty(handle, NULL, &device, NULL, NULL, NULL);
	if (!device || NdisWdfGetAdapterContextFromAdapterHandle(device->DeviceExtension) != u)
		bad("the context by the device", PtrToUlong(device));
}

static NDIS_STATUS NTAPI mini_initialize5(NDIS_STATUS *open_error, UINT *selected, NDIS_MEDIUM *media, UINT count,
					  NDIS_HANDLE handle, NDIS_HANDLE config)
{
	struct upper *u;
	UINT i;

	for (i = 0; i < count && media[i] != NdisMedium802_3; i++)
		;
	if (i == count)
		return NDIS_STATUS_UNSUPPORTED_MEDIA;
	*selected = i;
	if (!(u = find_upper(handle, NdisIMGetDeviceContext(handle))))
		return NDIS_STATUS_FAILURE;
	NdisMSetAttributesEx(handle, u, 0, NDIS_ATTRIBUTE_INTERMEDIATE_DRIVER | NDIS_ATTRIBUTE_DESERIALIZE |
			     NDIS_ATTRIBUTE_IGNORE_PACKET_TIMEOUT | NDIS_ATTRIBUTE_IGNORE_REQUEST_TIMEOUT |
			     NDIS_ATTRIBUTE_NO_HALT_ON_SUSPEND, 0);
	check_context(u, handle);
	u->handle = handle;
	u->info.started++;
	return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS NTAPI mini_initialize6(NDIS_HANDLE handle, NDIS_HANDLE driver_context, NDIS_MINIPORT_INIT_PARAMETERS *params)
{
	static NDIS_OID oids[] = { OID_GEN_CURRENT_PACKET_FILTER, OID_GEN_XMIT_OK, OID_GEN_RCV_OK, OID_802_3_MULTICAST_LIST };
	NDIS_MINIPORT_ADAPTER_ATTRIBUTES attr;
	NDIS_STATUS status;
	struct upper *u;

	if (!(u = find_upper(handle, params->IMDeviceInstanceContext)))
		return NDIS_STATUS_FAILURE;
	u->info.index = params->IfIndex;
	RtlZeroMemory(&attr, sizeof(attr));
	attr.RegistrationAttributes.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
	attr.RegistrationAttributes.Header.Revision = 1;
	attr.RegistrationAttributes.Header.Size = sizeof(attr.RegistrationAttributes);
	attr.RegistrationAttributes.MiniportAdapterContext = u;
	attr.RegistrationAttributes.AttributeFlags = NDIS_ATTRIBUTE_NO_HALT_ON_SUSPEND;
	attr.RegistrationAttributes.InterfaceType = NdisInterfaceInternal;
	if ((status = NdisMSetMiniportAttributes(handle, &attr))) {
		bad("registration attributes", status);
		return status;
	}
	check_context(u, handle);
	RtlZeroMemory(&attr, sizeof(attr));
	attr.GeneralAttributes.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
	attr.GeneralAttributes.Header.Revision = 1;
	attr.GeneralAttributes.Header.Size = FIELD_OFFSET(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES,
							  PowerManagementCapabilitiesEx);
	attr.GeneralAttributes.MediaType = NdisMedium802_3;
	attr.GeneralAttributes.MtuSize = MTU;
	attr.GeneralAttributes.MaxXmitLinkSpeed = attr.GeneralAttributes.XmitLinkSpeed = SPEED;
	attr.GeneralAttributes.MaxRcvLinkSpeed = attr.GeneralAttributes.RcvLinkSpeed = SPEED;
	attr.GeneralAttributes.MediaConnectState = MediaConnectStateConnected;
	attr.GeneralAttributes.MediaDuplexState = MediaDuplexStateFull;
	attr.GeneralAttributes.LookaheadSize = MTU;
	attr.GeneralAttributes.MacOptions = NDIS_MAC_OPTION_NO_LOOPBACK;
	attr.GeneralAttributes.SupportedPacketFilters = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST |
		NDIS_PACKET_TYPE_ALL_MULTICAST | NDIS_PACKET_TYPE_BROADCAST | NDIS_PACKET_TYPE_PROMISCUOUS;
	attr.GeneralAttributes.MaxMulticastListSize = 32;
	attr.GeneralAttributes.MacAddressLength = 6;
	RtlCopyMemory(attr.GeneralAttributes.PermanentMacAddress, u->info.mac, 6);
	RtlCopyMemory(attr.GeneralAttributes.CurrentMacAddress, u->info.mac, 6);
	attr.GeneralAttributes.AccessType = NET_IF_ACCESS_BROADCAST;
	attr.GeneralAttributes.DirectionType = NET_IF_DIRECTION_SENDRECEIVE;
	attr.GeneralAttributes.ConnectionType = NET_IF_CONNECTION_DEDICATED;
	attr.GeneralAttributes.IfType = 6;
	attr.GeneralAttributes.SupportedOidList = oids;
	attr.GeneralAttributes.SupportedOidListLength = sizeof(oids);
	if ((status = NdisMSetMiniportAttributes(handle, &attr))) {
		bad("general attributes", status);
		return status;
	}
	u->handle = handle;
	u->info.started++;
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI mini_halt5(NDIS_HANDLE context)
{
	struct upper *u = context;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL)
		bad("halt", KeGetCurrentIrql());
	wait_sending(u);
	u->handle = NULL;
	u->info.halted++;
}

static void NTAPI mini_halt6(NDIS_HANDLE context, NDIS_HALT_ACTION action)
{
	struct upper *u = context;

	if (action != NdisHaltDeviceInstanceDeInitialized && action != NdisHaltDeviceDisabled &&
	    action != NdisHaltDeviceStopped && action != NdisHaltDeviceSurpriseRemoved)
		bad("reason for a halt", action);
	mini_halt5(u);
}

static NDIS_STATUS NTAPI mini_pause(NDIS_HANDLE context, NDIS_MINIPORT_PAUSE_PARAMETERS *params)
{
	wait_sending(context);
	return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS NTAPI mini_restart(NDIS_HANDLE context, NDIS_MINIPORT_RESTART_PARAMETERS *params)
{
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI mini_event(NDIS_HANDLE context, NDIS_DEVICE_PNP_EVENT event, void *buffer, ULONG size)
{
}

static void NTAPI mini_event6(NDIS_HANDLE context, NET_DEVICE_PNP_EVENT *event)
{
}

static void NTAPI mini_shutdown(void *context)
{
}

static void NTAPI mini_shutdown6(NDIS_HANDLE context, NDIS_SHUTDOWN_ACTION action)
{
}

static void NTAPI mini_cancel_send(NDIS_HANDLE context, void *id)
{
}

static BOOLEAN NTAPI mini_check_for_hang(NDIS_HANDLE context)
{
	return FALSE;
}

static NDIS_STATUS NTAPI mini_reset5(BOOLEAN *addressing, NDIS_HANDLE context)
{
	*addressing = FALSE;
	return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS NTAPI mini_reset6(NDIS_HANDLE context, BOOLEAN *addressing)
{
	return mini_reset5(addressing, context);
}

/* --- a protocol that only wants these adapters --- */

static void NTAPI above_open_complete(NDIS_HANDLE context, NDIS_STATUS status, NDIS_STATUS error)
{
	struct upper *u = context;

	u->status = status;
	KeSetEvent(&u->event, 0, FALSE);
}

static void NTAPI above_close_complete(NDIS_HANDLE context, NDIS_STATUS status)
{
	above_open_complete(context, status, 0);
}

static void NTAPI above_bind(NDIS_STATUS *status, NDIS_HANDLE bind_context, NDIS_STRING *name, void *specific1, void *specific2)
{
	NDIS_MEDIUM media[1] = { NdisMedium802_3 };
	struct upper *u = NULL;
	NDIS_STATUS error;
	UINT selected;
	ULONG i;

	*status = NDIS_STATUS_NOT_SUPPORTED;
	for (i = 0; i < MAX_UPPER; i++)
		if (uppers[i].info.used && RtlEqualUnicodeString(&uppers[i].name, name, TRUE))
			u = &uppers[i];
	if (!u)
		return;
	NdisOpenAdapter(status, &error, &u->open, &selected, media, 1, above, u, name, 0, NULL);
	if (*status == NDIS_STATUS_PENDING) {
		wait(&u->event, "opening an own adapter takes too long");
		*status = u->status;
	}
	if (*status)
		return;
	u->info.binding_context = NdisIMGetBindingContext(u->open) == u;
	u->info.opened++;
}

static void NTAPI above_unbind(NDIS_STATUS *status, NDIS_HANDLE context, NDIS_HANDLE unbind_context)
{
	struct upper *u = context;

	KeClearEvent(&u->event);
	NdisCloseAdapter(status, u->open);
	if (*status == NDIS_STATUS_PENDING) {
		wait(&u->event, "closing an own adapter takes too long");
		*status = NDIS_STATUS_SUCCESS;
	}
	u->info.opened--;
}

static NDIS_STATUS NTAPI above_event(NDIS_HANDLE context, NET_PNP_EVENT *event)
{
	struct upper *u = context;
	ULONG i;

	if (event->NetEvent != NetEventReconfigure || !u)
		return NDIS_STATUS_SUCCESS;
	if (event->BufferLength != MUX_EVENT_SIZE)
		bad("size of an event", event->BufferLength);
	for (i = 0; i < event->BufferLength; i++)
		if (((UCHAR *)event->Buffer)[i] != i + 1)
			bad("data of an event", i);
	InterlockedIncrement((LONG *)&u->info.events);
	return NDIS_STATUS_SUCCESS;
}

static void NTAPI above_send_complete(NDIS_HANDLE context, NDIS_PACKET *packet, NDIS_STATUS status)
{
}

static void NTAPI above_oid_complete(NDIS_HANDLE context, NDIS_REQUEST *request, NDIS_STATUS status)
{
}

static INT NTAPI above_receive_packet(NDIS_HANDLE context, NDIS_PACKET *packet)
{
	return 0;
}

static NDIS_STATUS NTAPI above_receive(NDIS_HANDLE context, NDIS_HANDLE receive, void *header, UINT header_size, void *data,
				       UINT lookahead, UINT size)
{
	return NDIS_STATUS_NOT_ACCEPTED;
}

/* --- the device for the test program --- */

static void NTAPI queued(NDIS_HANDLE context, void *arg)
{
	struct upper **ret = arg;

	*ret = context;
}

/* Functions of NDIS 5 for a driver that wants to call the other half of itself. */
static void check_switching(struct upper *u)
{
	struct upper *called = NULL;
	NDIS_HANDLE prev = NULL;
	KIRQL irql = KeGetCurrentIrql();
	NDIS_STATUS status;
	ULONG count = 1234;

	if (!NdisIMSwitchToMiniport(u->handle, &prev))
		bad("NdisIMSwitchToMiniport", 0);
	else
		NdisIMRevertBack(u->handle, prev);
	if (KeGetCurrentIrql() != irql)
		bad("the IRQL after NdisIMRevertBack", KeGetCurrentIrql());
	if ((status = NdisIMQueueMiniportCallback(u->handle, queued, &called)) && status != NDIS_STATUS_PENDING)
		bad("NdisIMQueueMiniportCallback", status);
	if (!status && called != u)
		bad("the callback for a miniport", !!called);
	if ((status = NdisQueryPendingIOCount(u->lower->handle, &count)) || count > 1000)
		bad("NdisQueryPendingIOCount", count);
}

static NDIS_STATUS notify(struct upper *u)
{
	UCHAR data[MUX_EVENT_SIZE];
	NET_PNP_EVENT event;
	ULONG i;

	if (state.mode == MODE_NDIS5)
		check_switching(u);
	for (i = 0; i < sizeof(data); i++)
		data[i] = (UCHAR)(i + 1);
	RtlZeroMemory(&event, sizeof(event));
	event.NetEvent = NetEventReconfigure;
	event.Buffer = data;
	event.BufferLength = sizeof(data);
	return NdisIMNotifyPnPEvent(u->handle, &event);
}

static NTSTATUS NTAPI dispatch(DEVICE_OBJECT *device, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	void *buffer = irp->AssociatedIrp.SystemBuffer;
	ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out = stack->Parameters.DeviceIoControl.OutputBufferLength;
	NTSTATUS status = STATUS_SUCCESS;
	struct cancel_request *cancel = buffer;
	NDIS_STRING name;
	struct upper *u;
	ULONG i;

	irp->IoStatus.Information = 0;
	if (stack->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
		status = STATUS_INVALID_PARAMETER;
		switch (stack->Parameters.DeviceIoControl.IoControlCode) {
		case IOCTL_MUX_STATE:
			if (out < sizeof(state))
				break;
			for (i = 0; i < MAX_UPPER; i++)
				state.upper[i] = uppers[i].info;
			RtlCopyMemory(buffer, &state, sizeof(state));
			irp->IoStatus.Information = sizeof(state);
			status = STATUS_SUCCESS;
			break;
		case IOCTL_MUX_HALT:
		case IOCTL_MUX_START:
		case IOCTL_MUX_NOTIFY:
			if (in < sizeof(ULONG) || out < sizeof(LONG) || *(ULONG *)buffer >= MAX_UPPER)
				break;
			u = &uppers[*(ULONG *)buffer];
			if (!u->info.used)
				break;
			if (stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_MUX_START)
				*(LONG *)buffer = NdisIMInitializeDeviceInstanceEx(miniport_driver, &u->name, u);
			else if (!u->handle)
				break;
			else if (stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_MUX_HALT)
				*(LONG *)buffer = NdisIMDeInitializeDeviceInstance(u->handle);
			else
				*(LONG *)buffer = notify(u);
			irp->IoStatus.Information = sizeof(LONG);
			status = STATUS_SUCCESS;
			break;
		case IOCTL_MUX_READ:
			read_all_bindings();
			status = STATUS_SUCCESS;
			break;
		case IOCTL_MUX_CANCEL:
			if (out < sizeof(*cancel))
				break;
			NdisInitUnicodeString(&name, L"\\Device\\{0c8bf6a1-1111-4222-8333-444455556666}");
			cancel->ask = NdisIMInitializeDeviceInstanceEx(miniport_driver, &name, &uppers[0]);
			cancel->cancel = NdisIMCancelInitializeDeviceInstance(miniport_driver, &name);
			cancel->again = NdisIMCancelInitializeDeviceInstance(miniport_driver, &name);
			irp->IoStatus.Information = sizeof(*cancel);
			status = STATUS_SUCCESS;
			break;
		}
	}
	irp->IoStatus.Status = status;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

/* --- the start and the end --- */

static NDIS_STATUS add_control(void)
{
	PDRIVER_DISPATCH dispatches[IRP_MJ_MAXIMUM_FUNCTION + 1] = { 0 };
	NDIS_DEVICE_OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name, link;
	DEVICE_OBJECT *device;

	RtlInitUnicodeString(&name, L"\\Device\\" TESTMUX_NAME);
	RtlInitUnicodeString(&link, L"\\DosDevices\\" TESTMUX_NAME);
	dispatches[IRP_MJ_CREATE] = dispatch;
	dispatches[IRP_MJ_CLEANUP] = dispatch;
	dispatches[IRP_MJ_CLOSE] = dispatch;
	dispatches[IRP_MJ_DEVICE_CONTROL] = dispatch;
	if (state.mode == MODE_NDIS5)
		return NdisMRegisterDevice(wrapper, &name, &link, dispatches, &device, &control);
	RtlZeroMemory(&attr, sizeof(attr));
	attr.Header.Type = NDIS_OBJECT_TYPE_DEVICE_OBJECT_ATTRIBUTES;
	attr.Header.Revision = 1;
	attr.Header.Size = sizeof(attr);
	attr.DeviceName = &name;
	attr.SymbolicName = &link;
	attr.MajorFunctions = dispatches;
	return NdisRegisterDeviceEx(miniport_driver, &attr, &device, &control);
}

static void remove_control(void)
{
	if (!control)
		return;
	if (state.mode == MODE_NDIS5)
		NdisMDeregisterDevice(control);
	else
		NdisDeregisterDeviceEx(control);
}

static void NTAPI unload5(DRIVER_OBJECT *driver)
{
	NDIS_STATUS status;

	NdisDeregisterProtocol(&status, above);
	NdisDeregisterProtocol(&status, protocol);
	NdisIMDeregisterLayeredMiniport(miniport_driver);
	NdisFreePacketPool(packet_pool);
	remove_control();
}

static void NTAPI unload6(DRIVER_OBJECT *driver)
{
	NDIS_STATUS status;

	NdisDeregisterProtocol(&status, above);
	NdisDeregisterProtocolDriver(protocol);
	NdisMDeregisterMiniportDriver(miniport_driver);
	remove_control();
}

static ULONG read_mode(void)
{
	struct {
		KEY_VALUE_PARTIAL_INFORMATION info;
		UCHAR space[20];
	} value;
	OBJECT_ATTRIBUTES attr;
	UNICODE_STRING name;
	HANDLE key;
	ULONG size, ret = MODES;

	/* whichever of the services was started */
	NdisInitUnicodeString(&name, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\testmux\\Parameters");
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

static NDIS_STATUS register_miniport5(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NDIS_MINIPORT_CHARACTERISTICS chars;
	NDIS_STATUS status;

	NdisMInitializeWrapper(&wrapper, driver, path, NULL);
	if (!wrapper)
		return NDIS_STATUS_RESOURCES;
	NdisZeroMemory(&chars, sizeof(chars));
	chars.MajorNdisVersion = 5;
	chars.MinorNdisVersion = 1;
	chars.HaltHandler = mini_halt5;
	chars.InitializeHandler = mini_initialize5;
	chars.QueryInformationHandler = mini_query;
	chars.SetInformationHandler = mini_set;
	chars.ResetHandler = mini_reset5;
	chars.SendPacketsHandler = mini_send_packets;
	chars.ReturnPacketHandler = mini_return;
	chars.PnPEventNotifyHandler = mini_event;
	chars.AdapterShutdownHandler = mini_shutdown;
	if ((status = NdisIMRegisterLayeredMiniport(wrapper, &chars, sizeof(chars), &miniport_driver))) {
		NdisTerminateWrapper(wrapper, NULL);
		return status;
	}
	NdisMRegisterUnloadHandler(wrapper, unload5);
	NdisAllocatePacketPoolEx(&status, &packet_pool, 64, 256, sizeof(struct send_context));
	return status;
}

static NDIS_STATUS register_miniport6(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NDIS_MINIPORT_DRIVER_CHARACTERISTICS chars;

	RtlZeroMemory(&chars, sizeof(chars));
	chars.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
	chars.Header.Revision = 1;
	chars.Header.Size = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1;
	chars.MajorNdisVersion = 6;
	chars.Flags = NDIS_INTERMEDIATE_DRIVER;
	chars.InitializeHandlerEx = mini_initialize6;
	chars.HaltHandlerEx = mini_halt6;
	chars.UnloadHandler = unload6;
	chars.PauseHandler = mini_pause;
	chars.RestartHandler = mini_restart;
	chars.OidRequestHandler = mini_oid;
	chars.SendNetBufferListsHandler = mini_send_lists;
	chars.ReturnNetBufferListsHandler = mini_return_lists;
	chars.CancelSendHandler = mini_cancel_send;
	chars.CheckForHangHandlerEx = mini_check_for_hang;
	chars.ResetHandlerEx = mini_reset6;
	chars.DevicePnPEventNotifyHandler = mini_event6;
	chars.ShutdownHandlerEx = mini_shutdown6;
	chars.CancelOidRequestHandler = mini_cancel_oid;
	return NdisMRegisterMiniportDriver(driver, path, NULL, &chars, &miniport_driver);
}

static NDIS_STATUS register_protocol6(void)
{
	NDIS_PROTOCOL_DRIVER_CHARACTERISTICS chars;

	RtlZeroMemory(&chars, sizeof(chars));
	chars.Header.Type = NDIS_OBJECT_TYPE_PROTOCOL_DRIVER_CHARACTERISTICS;
	chars.Header.Revision = NDIS_PROTOCOL_DRIVER_CHARACTERISTICS_REVISION_1;
	chars.Header.Size = NDIS_SIZEOF_PROTOCOL_DRIVER_CHARACTERISTICS_REVISION_1;
	chars.MajorNdisVersion = 6;
	RtlInitUnicodeString(&chars.Name, L"" TESTMUX_PROTOCOL);
	chars.BindAdapterHandlerEx = bind6;
	chars.UnbindAdapterHandlerEx = unbind6;
	chars.OpenAdapterCompleteHandlerEx = open_complete6;
	chars.CloseAdapterCompleteHandlerEx = close_complete6;
	chars.NetPnPEventHandler = event6;
	chars.OidRequestCompleteHandler = oid_complete6;
	chars.StatusHandlerEx = status6;
	chars.ReceiveNetBufferListsHandler = receive6;
	chars.SendNetBufferListsCompleteHandler = send_complete6;
	return NdisRegisterProtocolDriver(&state, &chars, &protocol);
}

static NDIS_STATUS register_protocol5(void)
{
	NDIS_PROTOCOL_CHARACTERISTICS chars;
	NDIS_STATUS status;

	RtlZeroMemory(&chars, sizeof(chars));
	chars.MajorNdisVersion = 5;
	chars.OpenAdapterCompleteHandler = open_complete5;
	chars.CloseAdapterCompleteHandler = open_complete6;
	chars.SendCompleteHandler = send_complete5;
	chars.TransferDataCompleteHandler = transfer_complete;
	chars.ResetCompleteHandler = open_complete6;
	chars.RequestCompleteHandler = oid_complete5;
	chars.ReceiveHandler = receive5;
	chars.ReceiveCompleteHandler = nothing;
	chars.StatusHandler = status5;
	chars.StatusCompleteHandler = nothing;
	chars.ReceivePacketHandler = receive_packet;
	chars.BindAdapterHandler = bind5;
	chars.UnbindAdapterHandler = unbind5;
	chars.PnPEventHandler = event5;
	RtlInitUnicodeString(&chars.Name, L"" TESTMUX_PROTOCOL);
	NdisRegisterProtocol(&status, &protocol, &chars, sizeof(chars));
	return status;
}

static NDIS_STATUS register_above(void)
{
	NDIS_PROTOCOL_CHARACTERISTICS chars;
	NDIS_STATUS status;

	RtlZeroMemory(&chars, sizeof(chars));
	chars.MajorNdisVersion = 5;
	chars.OpenAdapterCompleteHandler = above_open_complete;
	chars.CloseAdapterCompleteHandler = above_close_complete;
	chars.SendCompleteHandler = above_send_complete;
	chars.TransferDataCompleteHandler = transfer_complete;
	chars.ResetCompleteHandler = above_close_complete;
	chars.RequestCompleteHandler = above_oid_complete;
	chars.ReceiveHandler = above_receive;
	chars.ReceiveCompleteHandler = nothing;
	chars.StatusHandler = status5;
	chars.StatusCompleteHandler = nothing;
	chars.ReceivePacketHandler = above_receive_packet;
	chars.BindAdapterHandler = above_bind;
	chars.UnbindAdapterHandler = above_unbind;
	chars.PnPEventHandler = above_event;
	RtlInitUnicodeString(&chars.Name, L"LSWABOVE");
	NdisRegisterProtocol(&status, &above, &chars, sizeof(chars));
	return status;
}

/* Small functions that old drivers use. */
static void check_library(void)
{
	ULONG value = 40, idle = 0, all = 0, idle2 = 0, all2 = 0, cpu = ~0u, usage = ~0u;
	SINGLE_LIST_ENTRY list = { NULL }, entries[2];
	LARGE_INTEGER large, delay;
	ANSI_STRING ansi, ansi2;
	UNICODE_STRING str, str2;
	NDIS_SPIN_LOCK spin;

	NdisAllocateSpinLock(&spin);
	if (NdisInterlockedAddUlong(&value, 2, &spin) != 40 || value != 42)
		bad("NdisInterlockedAddUlong", value);
	large.QuadPart = 0xffffffff;
	NdisInterlockedAddLargeInterger(&large, 0xffffffff, &spin);
	if (large.QuadPart != 0x1fffffffell)
		bad("NdisInterlockedAddLargeInterger", large.LowPart);
	if (NdisInterlockedPushEntryList(&list, &entries[0], &spin) ||
	    NdisInterlockedPushEntryList(&list, &entries[1], &spin) != &entries[0])
		bad("NdisInterlockedPushEntryList", 0);
	if (NdisInterlockedPopEntryList(&list, &spin) != &entries[1] ||
	    NdisInterlockedPopEntryList(&list, &spin) != &entries[0] || NdisInterlockedPopEntryList(&list, &spin))
		bad("NdisInterlockedPopEntryList", 0);
	NdisFreeSpinLock(&spin);

	NdisInitAnsiString(&ansi, "Adapter");
	NdisInitAnsiString(&ansi2, "aDAPTER");
	if (ansi.Length != 7 || ansi.MaximumLength != 8)
		bad("NdisInitAnsiString", ansi.Length);
	if (NdisCompareAnsiString(&ansi, &ansi2, TRUE) || NdisCompareAnsiString(&ansi, &ansi2, FALSE) >= 0)
		bad("NdisCompareAnsiString", 0);
	NdisInitUnicodeString(&str, L"Adapter");
	NdisInitUnicodeString(&str2, L"aDAPTER1");
	if (NdisCompareUnicodeString(&str, &str2, TRUE) >= 0 || NdisCompareUnicodeString(&str2, &str, FALSE) <= 0)
		bad("NdisCompareUnicodeString", 0);

	NdisGetCurrentProcessorCpuUsage(&usage);
	if (usage > 100)
		bad("NdisGetCurrentProcessorCpuUsage", usage);
	NdisGetCurrentProcessorCounts(&idle, &all, &cpu);
	if (idle > all || !all || cpu >= (ULONG)KeNumberProcessors)
		bad("NdisGetCurrentProcessorCounts", cpu);
	delay.QuadPart = -1000000;
	KeDelayExecutionThread(KernelMode, FALSE, &delay);
	NdisGetCurrentProcessorCounts(&idle2, &all2, &usage);
	if (usage == cpu && (all2 <= all || idle2 < idle))	/* it can be another one by now */
		bad("the counts of a processor", all2 - all);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	NDIS_STATUS status;

	KeInitializeSpinLock(&lock);
	state.loads++;
	if ((state.mode = read_mode()) >= MODES)
		return STATUS_INVALID_PARAMETER;
	/* its protocol can only have adapters when there is something to make them with */
	status = state.mode == MODE_NDIS6 ? register_miniport6(driver, path) : register_miniport5(driver, path);
	if (status)
		return status;
	if ((status = add_control()))
		bad("the device", status);

	if ((status = state.mode == MODE_NDIS6 ? register_protocol6() : register_protocol5())) {
		bad("the protocol", status);
		return STATUS_SUCCESS;
	}
	NdisIMAssociateMiniport(miniport_driver, protocol);
	check_library();
	if ((status = register_above()))
		bad("the other protocol", status);
	return STATUS_SUCCESS;
}
