// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A driver that uses sockets (Winsock Kernel) and the IP helper functions for
 * drivers.  It does what wsk.c tells it.
 */
#define INITGUID
#include <ntifs.h>
#include <winsock2.h>	/* of wskcompat */
#include <ws2ipdef.h>
#include <ifdef.h>
#include <nldef.h>
#include <netioapi.h>
#include "wsk.h"
#include "testwsk.h"

#define TAG 'kwsl'

NTSYSAPI NTSTATUS NTAPI ZwClose(HANDLE);

#ifndef IP_OPTIONS
#define IP_OPTIONS 1
#endif

/* any will do: there's just one kind of provider */
DEFINE_GUID(NPI_ID, 0x2227e803, 0x8d8b, 0x11d4, 0xab, 0xad, 0x00, 0x90, 0x27, 0x71, 0x9e, 0x09);

struct request {
	IRP *irp;
	KEVENT done;
	LONG used;
	ULONG op, size, messages;
	LONG socket;		/* the one that this makes */
	UCHAR *buffer;
	MDL *mdls[8];
	WSK_BUF buf;
	WSK_BUF_LIST *list;
	SOCKADDR_INET addr[2];
	ULONG control_flags, control_length;
	ULONG_PTR control[32];
	UNICODE_STRING name, service;
	ADDRINFOEXW *info;
	WSK_INSPECT_ID id;
	LONG irql;
};

struct socket {
	LONG used;
	WSK_SOCKET *handle;
	ULONG mode, bytes;
	struct socket_state state;
	WSK_DATAGRAM_INDICATION *datagrams;
	WSK_DATA_INDICATION *data;
	WSK_INSPECT_ID id;
	ULONGLONG id_key;
};

static DEVICE_OBJECT *device;
static UNICODE_STRING device_name, link_name;
static WSK_REGISTRATION registration;
static WSK_PROVIDER_NPI provider;
static KSPIN_LOCK lock;
static struct request requests[MAX_SLOTS];
static struct socket sockets[MAX_SOCKETS];
static struct event *events;
static ULONG event_count;
static HANDLE notification;

static void *allocate(SIZE_T size)
{
	void *ret = ExAllocatePoolWithTag(NonPagedPool, size, TAG);

	if (ret)
		RtlZeroMemory(ret, size);
	return ret;
}

static void from_inet(const SOCKADDR *sa, struct address *ret)
{
	const SOCKADDR_INET *addr = (const SOCKADDR_INET *)sa;

	RtlZeroMemory(ret, sizeof(*ret));
	if (!addr)
		return;
	ret->family = addr->si_family;
	if (addr->si_family == AF_INET) {
		ret->port = addr->Ipv4.sin_port;
		RtlCopyMemory(&ret->u.v4, &addr->Ipv4.sin_addr, 4);
	} else if (addr->si_family == AF_INET6) {
		ret->port = addr->Ipv6.sin6_port;
		RtlCopyMemory(ret->u.v6.addr, &addr->Ipv6.sin6_addr, 16);
		ret->u.v6.scope = addr->Ipv6.sin6_scope_id;
	}
}

static SOCKADDR *to_inet(const struct address *addr, SOCKADDR_INET *ret)
{
	RtlZeroMemory(ret, sizeof(*ret));
	ret->si_family = addr->family;
	if (addr->family == AF_INET) {
		ret->Ipv4.sin_port = addr->port;
		RtlCopyMemory(&ret->Ipv4.sin_addr, &addr->u.v4, 4);
	} else if (addr->family == AF_INET6) {
		ret->Ipv6.sin6_port = addr->port;
		RtlCopyMemory(&ret->Ipv6.sin6_addr, addr->u.v6.addr, 16);
		ret->Ipv6.sin6_scope_id = addr->u.v6.scope;
	} else {
		return NULL;
	}
	return (SOCKADDR *)ret;
}

/* the lock is held */
static struct event *add_event(LONG socket, ULONG type)
{
	static struct event dummy;
	struct event *event = event_count < MAX_EVENTS ? &events[event_count++] : &dummy;

	RtlZeroMemory(event, sizeof(*event));
	event->socket = socket;
	event->type = type;
	event->accepted = -1;
	event->irql = KeGetCurrentIrql();
	return event;
}

static LONG new_socket(void)
{
	LONG i;

	for (i = 0; i < MAX_SOCKETS; i++) {
		if (InterlockedCompareExchange(&sockets[i].used, 1, 0))
			continue;
		RtlZeroMemory(&sockets[i].handle, sizeof(sockets[i]) - FIELD_OFFSET(struct socket, handle));
		return i;
	}
	return -1;
}

static void copy_mdl(const WSK_BUF *buf, SIZE_T pos, void *ret, SIZE_T size)
{
	SIZE_T offset = buf->Offset + pos;
	MDL *mdl;

	for (mdl = buf->Mdl; mdl && size; mdl = mdl->Next) {
		SIZE_T length = MmGetMdlByteCount(mdl);

		if (offset >= length) {
			offset -= length;
			continue;
		}
		length = min(length - offset, size);
		RtlCopyMemory(ret, (UCHAR *)MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority) + offset, length);
		ret = (UCHAR *)ret + length;
		size -= length;
		offset = 0;
	}
}

static void wait(ULONG ms)
{
	LARGE_INTEGER time;

	time.QuadPart = -(LONGLONG)ms * 10000;
	KeDelayExecutionThread(KernelMode, FALSE, &time);
}

/*
 * event callbacks; the context is the number of the socket + 1
 */

static NTSTATUS WSKAPI receive_from_event(void *context, ULONG flags, WSK_DATAGRAM_INDICATION *list)
{
	struct socket *socket = &sockets[(ULONG_PTR)context - 1];
	WSK_DATAGRAM_INDICATION *cur;
	NTSTATUS status = STATUS_SUCCESS;
	KIRQL irql;

	if (!list)
		return STATUS_SUCCESS;
	KeAcquireSpinLock(&lock, &irql);
	socket->state.receive_events++;
	if (socket->mode == MODE_REFUSE)
		status = STATUS_DATA_NOT_ACCEPTED;
	for (cur = list; cur && !status; cur = cur->Next) {
		struct event *event = add_event((LONG)(ULONG_PTR)context - 1, EVENT_DATAGRAM);
		CMSGHDR *control = cur->ControlInfo;

		socket->state.datagrams++;
		socket->state.received += cur->Buffer.Length;
		event->flags = flags;
		event->size = (ULONG)cur->Buffer.Length;
		event->control_length = cur->ControlInfoLength;
		from_inet(cur->RemoteAddress, &event->remote);
		if (control && control->cmsg_level == IPPROTO_IP && control->cmsg_type == IP_PKTINFO) {
			IN_PKTINFO *info = (IN_PKTINFO *)(control + 1);

			event->local.family = AF_INET;
			RtlCopyMemory(&event->local.u.v4, &info->ipi_addr, 4);
			event->ifindex = info->ipi_ifindex;
		} else if (control && control->cmsg_level == IPPROTO_IPV6 && control->cmsg_type == IPV6_PKTINFO) {
			IN6_PKTINFO *info = (IN6_PKTINFO *)(control + 1);

			event->local.family = AF_INET6;
			RtlCopyMemory(event->local.u.v6.addr, &info->ipi6_addr, 16);
			event->ifindex = info->ipi6_ifindex;
		}
		copy_mdl(&cur->Buffer, 0, event->data, min(sizeof(event->data), cur->Buffer.Length));
	}
	if (socket->mode == MODE_KEEP) {
		for (cur = list; cur->Next; cur = cur->Next)
			socket->state.kept++;
		socket->state.kept++;
		cur->Next = socket->datagrams;
		socket->datagrams = list;
		status = STATUS_PENDING;
	}
	KeReleaseSpinLock(&lock, irql);
	if (socket->mode == MODE_SLEEP)
		wait(500);
	return status;
}

static NTSTATUS WSKAPI receive_event(void *context, ULONG flags, WSK_DATA_INDICATION *list, SIZE_T bytes,
				     SIZE_T *accepted)
{
	struct socket *socket = &sockets[(ULONG_PTR)context - 1];
	SIZE_T done = 0, take = bytes, total = 0;
	WSK_DATA_INDICATION *cur;
	NTSTATUS status = STATUS_SUCCESS;
	struct event *event;
	UCHAR buffer[256];
	KIRQL irql;

	/* the connection doesn't work any more */
	if (!list)
		return STATUS_SUCCESS;
	KeAcquireSpinLock(&lock, &irql);
	socket->state.receive_events++;
	event = add_event((LONG)(ULONG_PTR)context - 1, EVENT_RECEIVE);
	event->flags = flags;
	event->size = (ULONG)bytes;
	if (socket->mode == MODE_PART)
		take = min(bytes, socket->bytes);
	if (socket->mode == MODE_REFUSE) {
		take = 0;
		status = STATUS_DATA_NOT_ACCEPTED;
	}
	for (cur = list; cur; cur = cur->Next) {
		SIZE_T pos, i, count;

		total += cur->Buffer.Length;
		for (pos = 0; pos < cur->Buffer.Length && done < take; pos += count, done += count) {
			count = min(sizeof(buffer), min(cur->Buffer.Length - pos, take - done));
			copy_mdl(&cur->Buffer, pos, buffer, count);
			if (!done)
				RtlCopyMemory(event->data, buffer, min(count, sizeof(event->data)));
			for (i = 0; i < count; i++)
				if (buffer[i] != pattern(socket->state.received + i) && !socket->state.wrong++)
					socket->state.first_wrong = socket->state.received + i;
			socket->state.received += count;
		}
	}
	if (total != bytes)
		socket->state.wrong += 1000000;
	if (socket->mode == MODE_PART && take < bytes)
		*accepted = take;
	if (socket->mode == MODE_KEEP) {
		for (cur = list; cur->Next; cur = cur->Next)
			;
		socket->state.kept++;
		cur->Next = socket->data;
		socket->data = list;
		status = STATUS_PENDING;
	}
	KeReleaseSpinLock(&lock, irql);
	if (socket->mode == MODE_SLEEP)
		wait(500);
	return status;
}

static NTSTATUS WSKAPI disconnect_event(void *context, ULONG flags)
{
	struct socket *socket = &sockets[(ULONG_PTR)context - 1];
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	socket->state.disconnect_events++;
	socket->state.disconnect_flags = flags;
	add_event((LONG)(ULONG_PTR)context - 1, EVENT_DISCONNECT)->flags = flags;
	KeReleaseSpinLock(&lock, irql);
	return STATUS_SUCCESS;
}

static const WSK_CLIENT_CONNECTION_DISPATCH connection_dispatch = { receive_event, disconnect_event, NULL };

static NTSTATUS WSKAPI accept_event(void *context, ULONG flags, SOCKADDR *local, SOCKADDR *remote, WSK_SOCKET *accepted,
				    void **accepted_context, const WSK_CLIENT_CONNECTION_DISPATCH **dispatch)
{
	struct socket *socket = &sockets[(ULONG_PTR)context - 1];
	LONG index = -1;
	struct event *event;
	KIRQL irql;

	if (accepted && socket->mode != MODE_REFUSE)
		index = new_socket();
	KeAcquireSpinLock(&lock, &irql);
	socket->state.accept_events++;
	event = add_event((LONG)(ULONG_PTR)context - 1, EVENT_ACCEPT);
	event->flags = flags;
	event->accepted = index;
	from_inet(local, &event->local);
	from_inet(remote, &event->remote);
	KeReleaseSpinLock(&lock, irql);
	if (index == -1)
		return STATUS_REQUEST_NOT_ACCEPTED;
	sockets[index].handle = accepted;
	*accepted_context = (void *)(ULONG_PTR)(index + 1);
	*dispatch = &connection_dispatch;
	return STATUS_SUCCESS;
}

static WSK_INSPECT_ACTION WSKAPI inspect_event(void *context, SOCKADDR *local, SOCKADDR *remote, WSK_INSPECT_ID *id)
{
	struct socket *socket = &sockets[(ULONG_PTR)context - 1];
	struct event *event;
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	socket->state.inspect_events++;
	event = add_event((LONG)(ULONG_PTR)context - 1, EVENT_INSPECT);
	from_inet(local, &event->local);
	from_inet(remote, &event->remote);
	socket->id = *id;
	KeReleaseSpinLock(&lock, irql);
	switch (socket->mode) {
	case MODE_INSPECT_PEND: return WskInspectPend;
	case MODE_INSPECT_REJECT: return WskInspectReject;
	default: return WskInspectAccept;
	}
}

static NTSTATUS WSKAPI abort_event(void *context, WSK_INSPECT_ID *id)
{
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	add_event((LONG)(ULONG_PTR)context - 1, EVENT_ABORT);
	KeReleaseSpinLock(&lock, irql);
	return STATUS_SUCCESS;
}

static const WSK_CLIENT_LISTEN_DISPATCH listen_dispatch = { accept_event, inspect_event, abort_event };
static const WSK_CLIENT_DATAGRAM_DISPATCH datagram_dispatch = { receive_from_event };
static const WSK_CLIENT_STREAM_DISPATCH stream_dispatch = { &listen_dispatch, &connection_dispatch };

static void NTAPI interface_change(void *context, MIB_IPINTERFACE_ROW *row, MIB_NOTIFICATION_TYPE type)
{
	struct event *event;
	KIRQL irql;

	KeAcquireSpinLock(&lock, &irql);
	event = add_event(-1, EVENT_CHANGE);
	event->flags = type;
	event->ifindex = row ? row->InterfaceIndex : 0;
	event->size = row != NULL;
	KeReleaseSpinLock(&lock, irql);
}

/*
 * requests
 */

static NTSTATUS NTAPI request_done(DEVICE_OBJECT *unused, IRP *irp, void *context)
{
	struct request *request = context;

	request->irql = KeGetCurrentIrql();
	KeSetEvent(&request->done, IO_NO_INCREMENT, FALSE);
	return STATUS_MORE_PROCESSING_REQUIRED;
}

static void free_request(struct request *request)
{
	ULONG i;

	for (i = 0; i < ARRAYSIZE(request->mdls); i++)
		if (request->mdls[i])
			IoFreeMdl(request->mdls[i]);
	if (request->buffer)
		ExFreePoolWithTag(request->buffer, TAG);
	if (request->list)
		ExFreePoolWithTag(request->list, TAG);
	if (request->info)
		provider.Dispatch->WskFreeAddressInfo(provider.Client, request->info);
	if (request->irp)
		IoFreeIrp(request->irp);
	RtlZeroMemory(request, sizeof(*request));
}

/* The memory is described by several MDLs if the program wants so. */
static NTSTATUS set_buffer(struct request *request, const void *data, ULONG size, ULONG count, BOOLEAN copy)
{
	ULONG i, pos = 0;

	if (count < 1 || count > ARRAYSIZE(request->mdls))
		count = 1;
	/* an offset for the first one, and one more byte at the end */
	if (!(request->buffer = allocate(size + 16)))
		return STATUS_NO_MEMORY;
	RtlFillMemory(request->buffer, size + 16, 0xcc);
	if (copy)
		RtlCopyMemory(request->buffer + 5, data, size);
	request->size = size;
	for (i = 0; i < count; i++) {
		ULONG length = i == count - 1 ? size + 16 - pos : (size + 16) / count;

		request->mdls[i] = IoAllocateMdl(request->buffer + pos, length, FALSE, FALSE, NULL);
		MmBuildMdlForNonPagedPool(request->mdls[i]);
		if (i)
			request->mdls[i - 1]->Next = request->mdls[i];
		pos += length;
	}
	request->buf.Mdl = request->mdls[0];
	request->buf.Offset = 5;
	request->buf.Length = size;
	return STATUS_SUCCESS;
}

static void *add_control(struct request *request, int level, int type, ULONG size)
{
	CMSGHDR *hdr = (CMSGHDR *)((UCHAR *)request->control + request->control_length);

	hdr->cmsg_len = sizeof(*hdr) + size;
	hdr->cmsg_level = level;
	hdr->cmsg_type = type;
	request->control_length += (ULONG)((hdr->cmsg_len + sizeof(SIZE_T) - 1) & ~(sizeof(SIZE_T) - 1));
	return hdr + 1;
}

static void set_control(struct request *request, const struct message *msg)
{
	BOOLEAN v4 = msg->addr[1].family == AF_INET;

	if (msg->args[0] & CONTROL_ADDRESS) {
		if (v4) {
			IN_PKTINFO *info = add_control(request, IPPROTO_IP, IP_PKTINFO, sizeof(*info));

			RtlCopyMemory(&info->ipi_addr, &msg->addr[1].u.v4, 4);
			info->ipi_ifindex = msg->args[1];
		} else {
			IN6_PKTINFO *info = add_control(request, IPPROTO_IPV6, IPV6_PKTINFO, sizeof(*info));

			RtlCopyMemory(&info->ipi6_addr, msg->addr[1].u.v6.addr, 16);
			info->ipi6_ifindex = msg->args[1];
		}
	}
	if (msg->args[0] & CONTROL_EMPTY)
		add_control(request, v4 ? IPPROTO_IP : IPPROTO_IPV6, v4 ? IP_OPTIONS : IPV6_RTHDR, 0);
	if (msg->args[0] & CONTROL_TTL)
		*(int *)add_control(request, v4 ? IPPROTO_IP : IPPROTO_IPV6, v4 ? IP_TTL : IPV6_HOPLIMIT, 4) = 77;
	if (msg->args[0] & CONTROL_TOS)
		*(int *)add_control(request, v4 ? IPPROTO_IP : IPPROTO_IPV6, v4 ? IP_TOS : IPV6_TCLASS, 4) = 0x28;
}

static const void *get_dispatch(ULONG category)
{
	switch (category) {
	case WSK_FLAG_LISTEN_SOCKET: return &listen_dispatch;
	case WSK_FLAG_CONNECTION_SOCKET: return &connection_dispatch;
	case WSK_FLAG_DATAGRAM_SOCKET: return &datagram_dispatch;
	case WSK_FLAG_STREAM_SOCKET: return &stream_dispatch;
	default: return NULL;
	}
}

static NTSTATUS start_request(struct message *msg)
{
	WSK_SOCKET *socket = msg->socket >= 0 && msg->socket < MAX_SOCKETS ? sockets[msg->socket].handle : NULL;
	const WSK_PROVIDER_BASIC_DISPATCH *basic = socket ? socket->Dispatch : NULL;
	const WSK_PROVIDER_CONNECTION_DISPATCH *connection = socket ? socket->Dispatch : NULL;
	const WSK_PROVIDER_STREAM_DISPATCH *stream = socket ? socket->Dispatch : NULL;
	const WSK_PROVIDER_DATAGRAM_DISPATCH *datagram = socket ? socket->Dispatch : NULL;
	const WSK_PROVIDER_LISTEN_DISPATCH *listen = socket ? socket->Dispatch : NULL;
	BOOLEAN is_stream = msg->control_flags;	/* the program knows it */
	struct request *request;
	SOCKADDR *addr;
	ULONG i;

	if (msg->slot < 0 || msg->slot >= MAX_SLOTS)
		return STATUS_INVALID_PARAMETER;
	request = &requests[msg->slot];
	if (InterlockedCompareExchange(&request->used, 1, 0))
		return STATUS_DEVICE_BUSY;
	request->op = msg->op;
	request->socket = -1;
	KeInitializeEvent(&request->done, NotificationEvent, FALSE);
	request->irp = IoAllocateIrp(1, FALSE);
	IoSetCompletionRoutine(request->irp, request_done, request, TRUE, TRUE, TRUE);
	addr = to_inet(&msg->addr[0], &request->addr[0]);

	switch (msg->op) {
	case OP_SOCKET:
		request->socket = new_socket();
		return provider.Dispatch->WskSocket(provider.Client, (ADDRESS_FAMILY)msg->args[1], (USHORT)msg->args[2],
						    msg->args[3], msg->args[0], (void *)(ULONG_PTR)(request->socket + 1),
						    get_dispatch(msg->args[0]), NULL, NULL, NULL, request->irp);
	case OP_SOCKET_CONNECT:
		request->socket = new_socket();
		return provider.Dispatch->WskSocketConnect(provider.Client, (USHORT)msg->args[2], msg->args[3], addr,
							   to_inet(&msg->addr[1], &request->addr[1]), 0,
							   (void *)(ULONG_PTR)(request->socket + 1),
							   &connection_dispatch, NULL, NULL, NULL, request->irp);
	case OP_CLOSE:
		sockets[msg->socket].handle = NULL;
		request->socket = msg->socket;
		return basic->WskCloseSocket(socket, request->irp);
	case OP_BIND:
		/* at the same place in all dispatch tables */
		return connection->WskBind(socket, addr, 0, request->irp);
	case OP_LISTEN:
		return stream->WskListen(socket, request->irp);
	case OP_CONNECT:
		if (is_stream)
			return stream->WskConnect(socket, addr, 0, request->irp);
		return connection->WskConnect(socket, addr, 0, request->irp);
	case OP_CONNECT_EX:
		if (set_buffer(request, msg->data, msg->size, 1, TRUE))
			return STATUS_NO_MEMORY;
		return connection->WskConnectEx(socket, addr, &request->buf, 0, request->irp);
	case OP_ACCEPT:
		request->socket = new_socket();
		return (is_stream ? stream->WskAccept : listen->WskAccept)(socket, 0,
				(void *)(ULONG_PTR)(request->socket + 1), &connection_dispatch,
				(SOCKADDR *)&request->addr[0], (SOCKADDR *)&request->addr[1], request->irp);
	case OP_INSPECT:
		request->id = sockets[msg->socket].id;
		if (msg->flags)
			request->id.SerialNumber += msg->flags;
		return listen->WskInspectComplete(socket, &request->id, msg->args[0], request->irp);
	case OP_SEND:
		if (set_buffer(request, msg->data, msg->size, msg->args[0], TRUE))
			return STATUS_NO_MEMORY;
		return (is_stream ? stream->WskSend : connection->WskSend)(socket, &request->buf, msg->flags,
									   request->irp);
	case OP_RECEIVE:
		if (set_buffer(request, NULL, msg->size, msg->args[0], FALSE))
			return STATUS_NO_MEMORY;
		return (is_stream ? stream->WskReceive : connection->WskReceive)(socket, &request->buf, msg->flags,
										 request->irp);
	case OP_DISCONNECT:
		if (msg->size && set_buffer(request, msg->data, msg->size, 1, TRUE))
			return STATUS_NO_MEMORY;
		return (is_stream ? stream->WskDisconnect : connection->WskDisconnect)(socket,
				msg->size ? &request->buf : NULL, msg->flags, request->irp);
	case OP_SEND_TO:
		if (set_buffer(request, msg->data, msg->size, 2, TRUE))
			return STATUS_NO_MEMORY;
		set_control(request, msg);
		return datagram->WskSendTo(socket, &request->buf, 0, addr, request->control_length,
					   request->control_length ? (CMSGHDR *)request->control : NULL, request->irp);
	case OP_SEND_MESSAGES:
		if (set_buffer(request, msg->data, msg->size, 1, TRUE) || !msg->args[3] ||
		    !(request->list = allocate(msg->args[3] * sizeof(*request->list))))
			return STATUS_NO_MEMORY;
		set_control(request, msg);
		for (i = 0; i < msg->args[3]; i++) {
			request->list[i].Next = i < msg->args[3] - 1 ? &request->list[i + 1] : NULL;
			request->list[i].Buffer.Mdl = request->mdls[0];
			request->list[i].Buffer.Offset = 5 + i * msg->args[2];
			request->list[i].Buffer.Length = i < msg->args[3] - 1 ? msg->args[2] : msg->size - i * msg->args[2];
		}
		return datagram->WskSendMessages(socket, request->list, 0, addr, request->control_length,
						 request->control_length ? (CMSGHDR *)request->control : NULL,
						 request->irp);
	case OP_RECEIVE_FROM:
		if (set_buffer(request, NULL, msg->size, msg->args[0], FALSE))
			return STATUS_NO_MEMORY;
		request->control_length = msg->control_length ? min(msg->control_length, sizeof(request->control)) : 0;
		return datagram->WskReceiveFrom(socket, &request->buf, 0, (SOCKADDR *)&request->addr[0],
						&request->control_length,
						request->control_length ? (CMSGHDR *)request->control : NULL,
						&request->control_flags, request->irp);
	case OP_LOCAL:
		switch (msg->args[0]) {
		case WSK_FLAG_LISTEN_SOCKET:
			return listen->WskGetLocalAddress(socket, (SOCKADDR *)&request->addr[0], request->irp);
		case WSK_FLAG_DATAGRAM_SOCKET:
			return datagram->WskGetLocalAddress(socket, (SOCKADDR *)&request->addr[0], request->irp);
		case WSK_FLAG_STREAM_SOCKET:
			return stream->WskGetLocalAddress(socket, (SOCKADDR *)&request->addr[0], request->irp);
		default:
			return connection->WskGetLocalAddress(socket, (SOCKADDR *)&request->addr[0], request->irp);
		}
	case OP_REMOTE:
		return (is_stream ? stream->WskGetRemoteAddress : connection->WskGetRemoteAddress)(socket,
				(SOCKADDR *)&request->addr[0], request->irp);
	case OP_CONTROL:
	{
		ULONG out = msg->args[3];

		if (set_buffer(request, msg->data, max(msg->size, out), 1, TRUE))
			return STATUS_NO_MEMORY;
		if (msg->flags) {
			WSK_EVENT_CALLBACK_CONTROL *control = (void *)(request->buffer + 8);

			control->NpiId = &NPI_ID;
			control->EventMask = msg->flags;
			return basic->WskControlSocket(socket, WskSetOption, SO_WSK_EVENT_CALLBACK, SOL_SOCKET,
						       sizeof(*control), control, 0, NULL, NULL, request->irp);
		}
		return basic->WskControlSocket(socket, msg->args[0], msg->args[1], msg->args[2], msg->size,
					       msg->size ? request->buffer + 5 : NULL, out,
					       out ? request->buffer + 5 : NULL, NULL, request->irp);
	}
	case OP_ADDRESS_INFO:
		if (set_buffer(request, msg->data, msg->size, 1, TRUE))
			return STATUS_NO_MEMORY;
		RtlMoveMemory(request->buffer, request->buffer + 5, msg->size);
		request->name.Buffer = (WCHAR *)request->buffer;
		request->name.Length = request->name.MaximumLength = (USHORT)msg->size;
		return provider.Dispatch->WskGetAddressInfo(provider.Client, &request->name, NULL, 0, NULL, NULL,
							    &request->info, NULL, NULL, request->irp);
	case OP_NAME_INFO:
		if (set_buffer(request, NULL, 512, 1, FALSE))
			return STATUS_NO_MEMORY;
		request->name.Buffer = (WCHAR *)request->buffer;
		request->name.MaximumLength = 256;
		request->service.Buffer = (WCHAR *)(request->buffer + 256);
		request->service.MaximumLength = 128;
		return provider.Dispatch->WskGetNameInfo(provider.Client, addr,
							 msg->addr[0].family == AF_INET ? sizeof(SOCKADDR_IN)
											: sizeof(SOCKADDR_IN6),
							 &request->name, &request->service, msg->flags, NULL, NULL,
							 request->irp);
	case OP_LIST_CHANGE:
		return provider.Dispatch->WskControlClient(provider.Client, WSK_TRANSPORT_LIST_CHANGE, 0, NULL, 0, NULL,
							   NULL, request->irp);
	}
	return STATUS_NOT_IMPLEMENTED;
}

static void wait_request(struct message *msg)
{
	struct request *request;
	LARGE_INTEGER timeout;
	IO_STATUS_BLOCK io;

	if (msg->slot < 0 || msg->slot >= MAX_SLOTS || !requests[msg->slot].used) {
		msg->status = STATUS_INVALID_PARAMETER;
		return;
	}
	request = &requests[msg->slot];
	timeout.QuadPart = -(LONGLONG)msg->args[0] * 10000;
	msg->completed = KeWaitForSingleObject(&request->done, Executive, KernelMode, FALSE, &timeout) == STATUS_SUCCESS;
	if (!msg->completed)
		return;
	io = request->irp->IoStatus;
	msg->status = io.Status;
	msg->information = io.Information;
	msg->irql = request->irql;
	msg->control_flags = request->control_flags;
	msg->control_length = request->control_length;
	from_inet((SOCKADDR *)&request->addr[0], &msg->addr[0]);
	from_inet((SOCKADDR *)&request->addr[1], &msg->addr[1]);
	msg->size = 0;
	switch (request->op) {
	case OP_SOCKET:
	case OP_SOCKET_CONNECT:
	case OP_ACCEPT:
		msg->socket = request->socket;
		if (!io.Status) {
			sockets[request->socket].handle = (WSK_SOCKET *)io.Information;
		} else if (request->socket != -1) {
			sockets[request->socket].used = 0;
			msg->socket = -1;
		}
		break;
	case OP_CLOSE:
		sockets[request->socket].used = 0;
		break;
	case OP_RECEIVE:
	case OP_RECEIVE_FROM:
	case OP_CONTROL:
		msg->size = request->size;
		RtlCopyMemory(msg->data, request->buffer + 5, request->size);
		/* nobody writes beyond the end */
		if (request->op != OP_CONTROL && (request->buffer[4] != 0xcc || request->buffer[5 + request->size] != 0xcc))
			msg->status = STATUS_BUFFER_OVERFLOW | 0x2000;
		if (request->op == OP_RECEIVE_FROM) {
			RtlCopyMemory(msg->data + request->size, request->control, sizeof(request->control));
			msg->size += sizeof(request->control);
		}
		break;
	case OP_ADDRESS_INFO:
		if (!io.Status) {
			ADDRINFOEXW *info;

			for (info = request->info; info; info = info->ai_next) {
				if (msg->size == 2 * sizeof(struct address))
					break;
				from_inet(info->ai_addr, (struct address *)msg->data + msg->size / sizeof(struct address));
				msg->size += sizeof(struct address);
			}
		}
		break;
	case OP_NAME_INFO:
		msg->size = 512;
		RtlCopyMemory(msg->data, request->buffer, 512);
		msg->args[0] = request->name.Length;
		msg->args[1] = request->service.Length;
		break;
	}
	free_request(request);
}

static void run_command(struct message *msg, ULONG max_size)
{
	struct socket *socket = msg->socket >= 0 && msg->socket < MAX_SOCKETS ? &sockets[msg->socket] : NULL;
	KIRQL irql;

	msg->completed = FALSE;
	msg->status = 0;
	msg->information = 0;
	if (msg->op < OP_WAIT) {
		msg->returned = start_request(msg);
		msg->size = 0;
		return;
	}
	msg->returned = STATUS_SUCCESS;
	switch (msg->op) {
	case OP_WAIT:
		wait_request(msg);
		return;
	case OP_CANCEL:
		msg->returned = IoCancelIrp(requests[msg->slot].irp);
		break;
	case OP_CONTROL_NOW:
	{
		const WSK_PROVIDER_BASIC_DISPATCH *basic = socket->handle->Dispatch;
		WSK_EVENT_CALLBACK_CONTROL control = { &NPI_ID, msg->flags };
		SIZE_T size = 0;

		if (msg->flags)
			msg->returned = basic->WskControlSocket(socket->handle, WskSetOption, SO_WSK_EVENT_CALLBACK,
								SOL_SOCKET, sizeof(control), &control, 0, NULL, NULL, NULL);
		else
			msg->returned = basic->WskControlSocket(socket->handle, msg->args[0], msg->args[1], msg->args[2],
								msg->size, msg->size ? msg->data : NULL, msg->args[3],
								msg->args[3] ? msg->data : NULL, &size, NULL);
		msg->size = (ULONG)size;
		return;
	}
	case OP_CLIENT:
	{
		WSK_EVENT_CALLBACK_CONTROL control = { &NPI_ID, msg->flags };
		SIZE_T size = 0;

		if (msg->args[0] == WSK_SET_STATIC_EVENT_CALLBACKS)
			msg->returned = provider.Dispatch->WskControlClient(provider.Client, msg->args[0], sizeof(control),
									    &control, 0, NULL, NULL, NULL);
		else
			msg->returned = provider.Dispatch->WskControlClient(provider.Client, msg->args[0], 0, NULL,
									    msg->args[1], msg->args[1] ? msg->data : NULL,
									    &size, NULL);
		msg->information = size;
		msg->size = (ULONG)min(size, msg->args[1]);
		return;
	}
	case OP_MODE:
		socket->bytes = msg->args[1];
		socket->mode = msg->args[0];
		break;
	case OP_STATE:
		KeAcquireSpinLock(&lock, &irql);
		RtlCopyMemory(msg->data, &socket->state, sizeof(socket->state));
		KeReleaseSpinLock(&lock, irql);
		msg->size = sizeof(socket->state);
		return;
	case OP_EVENTS:
		KeAcquireSpinLock(&lock, &irql);
		msg->args[0] = min(event_count, max_size / sizeof(*events));
		msg->size = msg->args[0] * sizeof(*events);
		RtlCopyMemory(msg->data, events, msg->size);
		event_count -= msg->args[0];
		RtlMoveMemory(events, events + msg->args[0], event_count * sizeof(*events));
		KeReleaseSpinLock(&lock, irql);
		return;
	case OP_RELEASE:
	{
		WSK_DATAGRAM_INDICATION *datagrams;
		WSK_DATA_INDICATION *data;

		KeAcquireSpinLock(&lock, &irql);
		datagrams = socket->datagrams;
		data = socket->data;
		socket->datagrams = NULL;
		socket->data = NULL;
		socket->state.kept = 0;
		KeReleaseSpinLock(&lock, irql);
		if (datagrams)
			msg->returned = ((const WSK_PROVIDER_DATAGRAM_DISPATCH *)socket->handle->Dispatch)->WskRelease(
					socket->handle, datagrams);
		if (data)
			msg->returned = ((const WSK_PROVIDER_CONNECTION_DISPATCH *)socket->handle->Dispatch)->WskRelease(
					socket->handle, data);
		break;
	}
	case OP_NO_IRP:
	{
		const WSK_PROVIDER_DATAGRAM_DISPATCH *datagram = socket->handle->Dispatch;
		SOCKADDR_INET addr;

		msg->args[0] = datagram->WskBind(socket->handle, to_inet(&msg->addr[0], &addr), 0, NULL);
		msg->args[1] = datagram->WskGetLocalAddress(socket->handle, (SOCKADDR *)&addr, NULL);
		msg->args[2] = datagram->Basic.WskCloseSocket(socket->handle, NULL);
		msg->args[3] = provider.Dispatch->WskSocket(provider.Client, AF_INET, SOCK_DGRAM, IPPROTO_UDP,
							    WSK_FLAG_DATAGRAM_SOCKET, NULL, NULL, NULL, NULL, NULL, NULL);
		break;
	}
	case OP_IF_ENTRY:
	{
		MIB_IF_ROW2 *row = allocate(sizeof(*row));

		row->InterfaceIndex = msg->args[0];
		msg->returned = GetIfEntry2(row);
		msg->args[0] = row->OperStatus;
		msg->args[1] = row->Mtu;
		msg->args[2] = row->InterfaceIndex;
		msg->args[3] = (ULONG)row->InterfaceLuid.Info.IfType;
		ExFreePoolWithTag(row, TAG);
		break;
	}
	case OP_BEST_ROUTE:
	{
		SOCKADDR_INET dst, src;
		MIB_IPFORWARD_ROW2 row;

		to_inet(&msg->addr[0], &dst);
		RtlZeroMemory(&src, sizeof(src));
		msg->returned = GetBestRoute2(NULL, 0, NULL, &dst, 0, &row, &src);
		from_inet((SOCKADDR *)&src, &msg->addr[1]);
		msg->args[0] = row.InterfaceIndex;
		break;
	}
	case OP_IF_TABLE:
	{
		MIB_IPFORWARD_TABLE2 *routes = NULL;
		MIB_IF_TABLE2 *table = NULL;

		msg->returned = GetIfTable2(&table);
		msg->args[0] = table ? table->NumEntries : 0;
		if (table)
			FreeMibTable(table);
		msg->args[2] = GetIpForwardTable2(AF_UNSPEC, &routes);
		msg->args[1] = routes ? routes->NumEntries : 0;
		if (routes)
			FreeMibTable(routes);
		msg->args[3] = GetIpForwardTable2(77, &routes);
		break;
	}
	case OP_NOTIFY:
		if (msg->args[0]) {
			msg->returned = NotifyIpInterfaceChange(AF_UNSPEC, (PIPINTERFACE_CHANGE_CALLBACK)interface_change,
								NULL, TRUE, &notification);
		} else {
			msg->returned = CancelMibChangeNotify2(notification);
			msg->args[1] = CancelMibChangeNotify2(notification);
			notification = NULL;
		}
		break;
	case OP_VERSION:
	{
		WSK_PROVIDER_CHARACTERISTICS characteristics = { 0 };

		msg->returned = WskQueryProviderCharacteristics(&registration, &characteristics);
		msg->args[0] = characteristics.LowestVersion;
		msg->args[1] = characteristics.HighestVersion;
		msg->args[2] = provider.Dispatch->Version;
		break;
	}
	default:
		msg->returned = STATUS_INVALID_DEVICE_REQUEST;
		break;
	}
	msg->size = 0;
}

static NTSTATUS NTAPI dispatch_ioctl(DEVICE_OBJECT *unused, IRP *irp)
{
	IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
	ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
	ULONG out = stack->Parameters.DeviceIoControl.OutputBufferLength;
	struct message *msg = irp->AssociatedIrp.SystemBuffer;
	NTSTATUS status = STATUS_SUCCESS;

	irp->IoStatus.Information = 0;
	if (stack->Parameters.DeviceIoControl.IoControlCode != IOCTL_COMMAND || in < MESSAGE_SIZE(0) ||
	    out < MESSAGE_SIZE(0) || msg->size > in - MESSAGE_SIZE(0)) {
		status = STATUS_INVALID_PARAMETER;
	} else {
		run_command(msg, out - MESSAGE_SIZE(0));
		irp->IoStatus.Information = min(out, MESSAGE_SIZE(msg->size));
	}
	irp->IoStatus.Status = status;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static NTSTATUS NTAPI dispatch_create(DEVICE_OBJECT *unused, IRP *irp)
{
	irp->IoStatus.Status = STATUS_SUCCESS;
	irp->IoStatus.Information = 0;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return STATUS_SUCCESS;
}

static void NTAPI unload(DRIVER_OBJECT *driver)
{
	if (notification)
		CancelMibChangeNotify2(notification);
	WskReleaseProviderNPI(&registration);
	WskDeregister(&registration);
	IoDeleteSymbolicLink(&link_name);
	IoDeleteDevice(device);
	ExFreePoolWithTag(events, TAG);
}

NTSTATUS NTAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
	static const WSK_CLIENT_DISPATCH dispatch = { MAKE_WSK_VERSION(1, 0), 0, NULL };
	WSK_CLIENT_NPI npi = { NULL, &dispatch };
	NTSTATUS status;

	KeInitializeSpinLock(&lock);
	if (!(events = allocate(MAX_EVENTS * sizeof(*events))))
		return STATUS_NO_MEMORY;
	if ((status = WskRegister(&npi, &registration)))
		return status;
	if ((status = WskCaptureProviderNPI(&registration, WSK_INFINITE_WAIT, &provider))) {
		WskDeregister(&registration);
		return status;
	}
	RtlInitUnicodeString(&device_name, L"\\Device\\" TESTWSK_NAME);
	RtlInitUnicodeString(&link_name, L"\\??\\" TESTWSK_NAME);
	status = IoCreateDevice(driver, 0, &device_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device);
	if (!status)
		status = IoCreateSymbolicLink(&link_name, &device_name);
	if (status)
		return status;
	driver->MajorFunction[IRP_MJ_CREATE] = dispatch_create;
	driver->MajorFunction[IRP_MJ_CLOSE] = dispatch_create;
	driver->MajorFunction[IRP_MJ_CLEANUP] = dispatch_create;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = dispatch_ioctl;
	driver->DriverUnload = unload;
	device->Flags &= ~DO_DEVICE_INITIALIZING;
	return STATUS_SUCCESS;
}
