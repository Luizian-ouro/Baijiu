// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Sockets of drivers (Winsock Kernel): testwsk.sys does what this program says,
 * and the program is the other side of its connections.
 *
 *     wsk64.exe [32|64]	bits of the driver
 *     wsk64.exe [32|64] bench
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <mstcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include "wintest.h"
/* the types of drivers that wsk.h has */
typedef void *PMDL, *PEPROCESS, *PETHREAD;
typedef void IRP;
typedef ULONG_PTR KSPIN_LOCK;
typedef WSACMSGHDR CMSGHDR, *PCMSGHDR;
#include "wsk.h"
#include "testwsk.h"

#define STATUS_SUCCESS_ 0
#define S_PENDING 0x103
#define S_BUFFER_OVERFLOW ((LONG)0x80000005)
#define S_NO_MORE_FILES ((LONG)0x80000006)
#define S_UNSUCCESSFUL ((LONG)0xc0000001)
#define S_INVALID_HANDLE ((LONG)0xc0000008)
#define S_INVALID_PARAMETER ((LONG)0xc000000d)
#define S_BUFFER_TOO_SMALL ((LONG)0xc0000023)
#define S_NOT_SUPPORTED ((LONG)0xc00000bb)
#define S_CANCELLED ((LONG)0xc0000120)
#define S_CONNECTION_RESET ((LONG)0xc000020d)
#define S_CONNECTION_REFUSED ((LONG)0xc0000236)
#define S_INVALID_DEVICE_STATE ((LONG)0xc0000184)
#define S_INVALID_DEVICE_REQUEST ((LONG)0xc0000010)
#define S_ADDRESS_ALREADY_ASSOCIATED ((LONG)0xc0000238)
#define S_CONNECTION_ABORTED ((LONG)0xc0000241)
#define S_NOT_FOUND ((LONG)0xc0000225)
#define S_EVENT_PENDING 0x40000013

#ifndef TCP_KEEPALIVE
#define TCP_KEEPALIVE 3
#endif
#ifndef IP_ECN
#define IP_ECN 50
#endif

static HANDLE device;
static SC_HANDLE service;
static int driver_bits;
static struct message *msg;
static struct event events[MAX_EVENTS];
static int event_count;

static int start_driver(int bits)
{
	char path[MAX_PATH];
	SERVICE_STATUS status;
	SC_HANDLE manager;

	GetModuleFileNameA(NULL, path, sizeof(path));
	sprintf(strrchr(path, '\\') + 1, "testwsk%d.sys", bits);
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	CHECK(manager != NULL);
	/* left over from a run that crashed */
	if ((service = OpenServiceA(manager, TESTWSK_NAME, SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, TESTWSK_NAME, TESTWSK_NAME, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	CloseServiceHandle(manager);
	if (!service)
		return 0;
	CHECK(StartServiceA(service, 0, NULL));
	device = CreateFileA("\\\\.\\" TESTWSK_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(device != INVALID_HANDLE_VALUE);
	return device != INVALID_HANDLE_VALUE;
}

static void stop_driver(void)
{
	SERVICE_STATUS status;
	int i;

	CloseHandle(device);
	CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status));
	for (i = 0; i < 100 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED, "state %lu", status.dwCurrentState);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
}

/*
 * commands; msg has the answer
 */

static LONG run(int op, int sock, int slot)
{
	DWORD size;

	msg->op = op;
	msg->socket = sock;
	msg->slot = slot;
	size = MESSAGE_SIZE(msg->size);
	if (!DeviceIoControl(device, IOCTL_COMMAND, msg, size, msg, MESSAGE_SIZE(MAX_DATA + 256), &size, NULL)) {
		CHECK(0, "op %d", op);
		return -1;
	}
	return msg->returned;
}

static void clear(void)
{
	memset(msg, 0, MESSAGE_SIZE(0));
}

/* The request in a slot must end now. */
static LONG wait_slot(int slot, int ms)
{
	clear();
	msg->args[0] = ms;
	run(OP_WAIT, -1, slot);
	return msg->completed ? msg->status : S_PENDING;
}

#define SLOT_SYNC (MAX_SLOTS - 1)

/* runs a request until it's done; the arguments are in msg */
static LONG finish_op(int op, int sock)
{
	LONG returned = run(op, sock, SLOT_SYNC), status = wait_slot(SLOT_SYNC, 10000);

	CHECK(returned == S_PENDING || returned == status, "op %d returned %lx, status %lx", op, returned, status);
	return status;
}

static struct address make_addr(const struct sockaddr_storage *sa)
{
	struct address ret;

	memset(&ret, 0, sizeof(ret));
	ret.family = sa->ss_family;
	if (sa->ss_family == AF_INET) {
		ret.port = ((struct sockaddr_in *)sa)->sin_port;
		memcpy(&ret.u.v4, &((struct sockaddr_in *)sa)->sin_addr, 4);
	} else {
		ret.port = ((struct sockaddr_in6 *)sa)->sin6_port;
		memcpy(ret.u.v6.addr, &((struct sockaddr_in6 *)sa)->sin6_addr, 16);
		ret.u.v6.scope = ((struct sockaddr_in6 *)sa)->sin6_scope_id;
	}
	return ret;
}

static int to_sockaddr(const struct address *addr, struct sockaddr_storage *sa)
{
	memset(sa, 0, sizeof(*sa));
	sa->ss_family = addr->family;
	if (addr->family == AF_INET) {
		((struct sockaddr_in *)sa)->sin_port = addr->port;
		memcpy(&((struct sockaddr_in *)sa)->sin_addr, &addr->u.v4, 4);
		return sizeof(struct sockaddr_in);
	}
	((struct sockaddr_in6 *)sa)->sin6_port = addr->port;
	memcpy(&((struct sockaddr_in6 *)sa)->sin6_addr, addr->u.v6.addr, 16);
	return sizeof(struct sockaddr_in6);
}

static struct address loopback(int family, USHORT port)
{
	struct address ret;

	memset(&ret, 0, sizeof(ret));
	ret.family = family;
	ret.port = port;
	if (family == AF_INET)
		ret.u.v4 = htonl(INADDR_LOOPBACK);
	else
		ret.u.v6.addr[15] = 1;
	return ret;
}

static struct address any(int family)
{
	struct address ret;

	memset(&ret, 0, sizeof(ret));
	ret.family = family;
	return ret;
}

static int same(const struct address *a, const struct address *b)
{
	return a->family == b->family && a->port == b->port &&
	       (a->family == AF_INET ? a->u.v4 == b->u.v4 : !memcmp(a->u.v6.addr, b->u.v6.addr, 16));
}

static const char *show(const struct address *a)
{
	static char buffer[4][80];
	static int next;
	char *ret = buffer[next++ % 4], text[64] = "?";

	inet_ntop(a->family, a->family == AF_INET ? (void *)&a->u.v4 : (void *)a->u.v6.addr, text, sizeof(text));
	sprintf(ret, "%d %s:%u", a->family, text, ntohs(a->port));
	return ret;
}

static int k_socket(int category, int family)
{
	int stream = category != WSK_FLAG_DATAGRAM_SOCKET;
	LONG status;

	clear();
	msg->args[0] = category;
	msg->args[1] = family;
	msg->args[2] = stream ? SOCK_STREAM : SOCK_DGRAM;
	msg->args[3] = stream ? IPPROTO_TCP : IPPROTO_UDP;
	status = finish_op(OP_SOCKET, -1);
	CHECK(!status, "status %lx", status);
	CHECK(msg->information != 0);
	return msg->socket;
}

static LONG k_bind(int sock, struct address addr)
{
	clear();
	msg->addr[0] = addr;
	return finish_op(OP_BIND, sock);
}

static struct address k_local(int sock, int category)
{
	LONG status;

	clear();
	msg->args[0] = category;
	status = finish_op(OP_LOCAL, sock);
	CHECK(!status, "status %lx", status);
	return msg->addr[0];
}

static void k_close(int sock)
{
	LONG status;

	clear();
	status = finish_op(OP_CLOSE, sock);
	CHECK(!status && !msg->information, "status %lx", status);
}

static LONG k_events(int sock, ULONG mask)
{
	clear();
	msg->flags = mask;
	return run(OP_CONTROL_NOW, sock, -1);
}

static void k_mode(int sock, int mode, int bytes)
{
	clear();
	msg->args[0] = mode;
	msg->args[1] = bytes;
	run(OP_MODE, sock, -1);
}

static struct socket_state k_state(int sock)
{
	clear();
	run(OP_STATE, sock, -1);
	return *(struct socket_state *)msg->data;
}

static void get_events(void)
{
	clear();
	run(OP_EVENTS, -1, -1);
	event_count = msg->args[0];
	memcpy(events, msg->data, event_count * sizeof(*events));
}

static const struct event *find_event(ULONG type)
{
	int i;

	for (i = 0; i < event_count; i++)
		if (events[i].type == type)
			return &events[i];
	return NULL;
}

/* waits until the condition holds */
#define UNTIL(cond) do { \
	double end = seconds() + 10; \
	while (!(cond) && seconds() < end) \
		Sleep(5); \
	CHECK(cond); \
} while (0)

static LONG k_set(int sock, int level, int option, const void *value, int size)
{
	LONG now, later;

	clear();
	msg->args[0] = WskSetOption;
	msg->args[1] = option;
	msg->args[2] = level;
	msg->size = size;
	memcpy(msg->data, value, size);
	now = run(OP_CONTROL_NOW, sock, -1);

	clear();
	msg->args[0] = WskSetOption;
	msg->args[1] = option;
	msg->args[2] = level;
	msg->size = size;
	memcpy(msg->data, value, size);
	later = finish_op(OP_CONTROL, sock);
	CHECK(now == later, "level %x option %x: %lx and %lx", level, option, now, later);
	return now;
}

static LONG k_set_int(int sock, int level, int option, int value)
{
	return k_set(sock, level, option, &value, sizeof(value));
}

static LONG k_get(int sock, int level, int option, void *value, int size, int *ret_size)
{
	LONG status;

	clear();
	msg->args[0] = WskGetOption;
	msg->args[1] = option;
	msg->args[2] = level;
	msg->args[3] = size;
	status = run(OP_CONTROL_NOW, sock, -1);
	if (!status)
		memcpy(value, msg->data, min(size, (int)msg->size));
	if (ret_size)
		*ret_size = msg->size;
	return status;
}

static int k_get_int(int sock, int level, int option)
{
	int value = -1, size;
	LONG status = k_get(sock, level, option, &value, sizeof(value), &size);

	CHECK(!status && size == 4, "level %x option %x: status %lx, size %d", level, option, status, size);
	return value;
}

static LONG k_ioctl(int sock, ULONG code, const void *in, int size, void *out, int out_size)
{
	LONG status;

	clear();
	msg->args[0] = WskIoctl;
	msg->args[1] = code;
	msg->args[3] = out_size;
	msg->size = size;
	if (size)
		memcpy(msg->data, in, size);
	status = finish_op(OP_CONTROL, sock);
	if (!status && out_size)
		memcpy(out, msg->data, out_size);
	return status;
}

/*
 * the program's own sockets
 */

static SOCKET w_socket(int family, int type, struct address *local)
{
	struct address addr = loopback(family, 0);
	struct sockaddr_storage sa;
	SOCKET s = socket(family, type, 0);
	DWORD timeout = 10000;
	int len = to_sockaddr(&addr, &sa);

	CHECK(s != INVALID_SOCKET);
	CHECK(!bind(s, (struct sockaddr *)&sa, len), "error %d", WSAGetLastError());
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char *)&timeout, sizeof(timeout));
	len = sizeof(sa);
	getsockname(s, (struct sockaddr *)&sa, &len);
	*local = make_addr(&sa);
	return s;
}

static int w_send_to(SOCKET s, const void *data, int size, const struct address *addr)
{
	struct sockaddr_storage sa;
	int len = to_sockaddr(addr, &sa);

	return sendto(s, data, size, 0, (struct sockaddr *)&sa, len);
}

static int w_connect(SOCKET s, const struct address *addr)
{
	struct sockaddr_storage sa;
	int len = to_sockaddr(addr, &sa);

	return connect(s, (struct sockaddr *)&sa, len) ? WSAGetLastError() : 0;
}

static int recv_all(SOCKET s, void *data, int size)
{
	int pos = 0, ret;

	while (pos < size && (ret = recv(s, (char *)data + pos, size - pos, 0)) > 0)
		pos += ret;
	return pos;
}

static SOCKET w_accept(SOCKET s)
{
	SOCKET ret = accept(s, NULL, NULL);
	DWORD timeout = 10000;

	CHECK(ret != INVALID_SOCKET, "error %d", WSAGetLastError());
	setsockopt(ret, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	return ret;
}

/*
 * tests
 */

static int family;	/* of the current test */

static void test_provider(void)
{
	WSK_TRANSPORT *list = (WSK_TRANSPORT *)msg->data;
	int i, udp = 0, tcp = 0, size;
	LONG status;

	clear();
	CHECK(!run(OP_VERSION, -1, -1));
	CHECK(msg->args[0] <= MAKE_WSK_VERSION(1, 0) && msg->args[1] >= MAKE_WSK_VERSION(1, 0), "%lx %lx", msg->args[0],
	      msg->args[1]);
	CHECK(msg->args[2] >= MAKE_WSK_VERSION(1, 0));

	clear();
	msg->args[0] = WSK_TRANSPORT_LIST_QUERY;
	status = run(OP_CLIENT, -1, -1);
	size = (int)msg->information;
	CHECK(status == S_BUFFER_OVERFLOW, "status %lx", status);
	CHECK(size >= 2 * (int)sizeof(*list) && !(size % sizeof(*list)), "size %d", size);

	clear();
	msg->args[0] = WSK_TRANSPORT_LIST_QUERY;
	msg->args[1] = size + 1000;
	status = run(OP_CLIENT, -1, -1);
	CHECK(!status && (int)msg->information == size, "status %lx, size %llu", status, msg->information);
	for (i = 0; i < size / (int)sizeof(*list); i++) {
		if (list[i].AddressFamily == AF_INET && list[i].SocketType == SOCK_DGRAM && list[i].Protocol == IPPROTO_UDP)
			udp++;
		if (list[i].AddressFamily == AF_INET && list[i].SocketType == SOCK_STREAM && list[i].Protocol == IPPROTO_TCP)
			tcp++;
		CHECK(list[i].Version >= MAKE_WSK_VERSION(1, 0));
	}
	CHECK(udp == 1 && tcp == 1, "%d %d", udp, tcp);

	/* doesn't change until we cancel it */
	clear();
	status = run(OP_LIST_CHANGE, -1, 0);
	CHECK(status == S_PENDING, "status %lx", status);
	CHECK(wait_slot(0, 50) == S_PENDING);
	run(OP_CANCEL, -1, 0);
	CHECK(msg->returned == 1);
	CHECK(wait_slot(0, 5000) == S_CANCELLED);

	clear();
	msg->args[0] = 77;
	status = run(OP_CLIENT, -1, -1);
	CHECK(status == S_INVALID_PARAMETER, "status %lx", status);

	/* sockets that don't exist */
	clear();
	msg->args[0] = WSK_FLAG_DATAGRAM_SOCKET;
	msg->args[1] = 99;
	msg->args[2] = SOCK_DGRAM;
	msg->args[3] = IPPROTO_UDP;
	status = finish_op(OP_SOCKET, -1);
	CHECK(status < 0 && !msg->information, "status %lx", status);
}

static void fill(UCHAR *data, int size, ULONGLONG pos)
{
	int i;

	for (i = 0; i < size; i++)
		data[i] = pattern(pos + i);
}

static int wrong(const UCHAR *data, int size, ULONGLONG pos)
{
	int i, ret = 0;

	for (i = 0; i < size; i++)
		ret += data[i] != pattern(pos + i);
	return ret;
}

/* a bound socket for datagrams */
static int datagram_socket(struct address *addr)
{
	int sock = k_socket(WSK_FLAG_DATAGRAM_SOCKET, family);
	LONG status = k_bind(sock, loopback(family, 0));

	CHECK(!status, "status %lx", status);
	*addr = k_local(sock, WSK_FLAG_DATAGRAM_SOCKET);
	CHECK(addr->family == family && addr->port != 0, "%s", show(addr));
	return sock;
}

static void start_receive_from(int sock, int slot, int size, int control)
{
	LONG status;

	clear();
	msg->size = 0;
	msg->args[0] = 1;
	msg->control_length = control;
	/* the size of the buffer comes with the data */
	msg->size = size;
	status = run(OP_RECEIVE_FROM, sock, slot);
	CHECK(status == S_PENDING, "status %lx", status);
}

static LONG send_to(int sock, const void *data, int size, const struct address *to, const struct address *from, int control)
{
	clear();
	msg->args[0] = control;
	if (to)
		msg->addr[0] = *to;
	if (from)
		msg->addr[1] = *from;
	else
		msg->addr[1].family = family;
	msg->size = size;
	memcpy(msg->data, data, size);
	return finish_op(OP_SEND_TO, sock);
}

static void test_datagrams(void)
{
	struct address own, peer, from, nobody;
	SOCKET s = w_socket(family, SOCK_DGRAM, &peer);
	int sock = datagram_socket(&own), second, i, len, size;
	struct sockaddr_storage sa;
	char buffer[2000];
	LONG status;

	/* to the program */
	status = send_to(sock, "hello", 5, &peer, NULL, 0);
	CHECK(!status && msg->information == 5, "status %lx, %llu bytes", status, msg->information);
	len = sizeof(sa);
	size = recvfrom(s, buffer, sizeof(buffer), 0, (struct sockaddr *)&sa, &len);
	from = make_addr(&sa);
	CHECK(size == 5 && !memcmp(buffer, "hello", 5), "size %d", size);
	CHECK(same(&from, &own), "%s, %s", show(&from), show(&own));

	/* an empty one */
	status = send_to(sock, "", 0, &peer, NULL, 0);
	CHECK(!status && !msg->information, "status %lx", status);
	size = recv(s, buffer, sizeof(buffer), 0);
	CHECK(size == 0, "size %d", size);

	/* and back, before the driver wants it */
	CHECK(w_send_to(s, "first", 5, &own) == 5);
	start_receive_from(sock, 0, 100, 0);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 5 && !memcmp(msg->data, "first", 5), "status %lx, %llu bytes", status,
	      msg->information);
	CHECK(same(&msg->addr[0], &peer), "%s, %s", show(&msg->addr[0]), show(&peer));
	CHECK(!msg->control_flags, "flags %lx", msg->control_flags);
	CHECK(msg->data[5] == 0xcc);

	/* and after that, in the right order */
	for (i = 0; i < 3; i++)
		start_receive_from(sock, i, 100, 0);
	CHECK(wait_slot(0, 50) == S_PENDING);
	run(OP_CANCEL, -1, 1);
	CHECK(msg->returned == 1);
	status = wait_slot(1, 5000);
	CHECK(status == S_CANCELLED && !msg->information, "status %lx", status);
	CHECK(w_send_to(s, "one", 3, &own) == 3);
	CHECK(w_send_to(s, "three", 5, &own) == 5);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 3 && !memcmp(msg->data, "one", 3), "status %lx", status);
	status = wait_slot(2, 5000);
	CHECK(!status && msg->information == 5 && !memcmp(msg->data, "three", 5), "status %lx", status);

	/* buffers that are too small */
	CHECK(w_send_to(s, "too long", 8, &own) == 8);
	start_receive_from(sock, 0, 3, 0);
	status = wait_slot(0, 5000);
	CHECK(status == S_BUFFER_OVERFLOW && msg->information == 3 && !memcmp(msg->data, "too", 3), "status %lx, %llu bytes",
	      status, msg->information);
	CHECK(msg->control_flags & MSG_TRUNC, "flags %lx", msg->control_flags);

	/* nobody is there: the driver doesn't get to know */
	second = datagram_socket(&nobody);
	k_close(second);
	status = send_to(sock, "nobody", 6, &nobody, NULL, 0);
	CHECK(!status, "status %lx", status);
	status = send_to(sock, "nobody", 6, &nobody, NULL, 0);
	CHECK(!status, "status %lx", status);
	start_receive_from(sock, 0, 100, 0);
	CHECK(wait_slot(0, 100) == S_PENDING);
	CHECK(w_send_to(s, "still", 5, &own) == 5);
	CHECK(!wait_slot(0, 5000) && msg->information == 5);

	/* addresses */
	second = k_socket(WSK_FLAG_DATAGRAM_SOCKET, family);
	status = k_bind(second, own);
	CHECK(status == S_ADDRESS_ALREADY_ASSOCIATED, "status %lx", status);
	status = send_to(second, "unbound", 7, &peer, NULL, 0);
	CHECK(!status, "status %lx", status);
	CHECK(recv(s, buffer, sizeof(buffer), 0) == 7);
	k_close(second);

	/* without an IRP */
	clear();
	msg->addr[0] = own;
	run(OP_NO_IRP, sock, -1);
	for (i = 0; i < 4; i++)
		CHECK((LONG)msg->args[i] == S_INVALID_PARAMETER, "%d: status %lx", i, msg->args[i]);

	/* closing cancels everything */
	start_receive_from(sock, 0, 100, 0);
	start_receive_from(sock, 1, 100, 0);
	k_close(sock);
	CHECK(wait_slot(0, 5000) == S_CANCELLED);
	CHECK(wait_slot(1, 5000) == S_CANCELLED);
	closesocket(s);
}

static LPFN_WSARECVMSG get_recvmsg(SOCKET s)
{
	GUID guid = WSAID_WSARECVMSG;
	LPFN_WSARECVMSG ret = NULL;
	DWORD size;

	WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid), &ret, sizeof(ret), &size, NULL, NULL);
	return ret;
}

static void test_control(void)
{
	int v4 = family == AF_INET, level = v4 ? IPPROTO_IP : IPPROTO_IPV6, on = 1, sock, size, i, ttl = 0, tos = -1;
	LPFN_WSARECVMSG recvmsg;
	struct address own, peer, local;
	SOCKET s = w_socket(family, SOCK_DGRAM, &peer);
	char buffer[100], control[256];
	struct sockaddr_storage sa;
	WSABUF buf = { sizeof(buffer), buffer };
	WSAMSG wsamsg;
	WSACMSGHDR *hdr;
	const UCHAR *data;
	DWORD done;
	LONG status;

	sock = k_socket(WSK_FLAG_DATAGRAM_SOCKET, family);
	CHECK(!k_set_int(sock, level, v4 ? IP_PKTINFO : IPV6_PKTINFO, 1));
	CHECK(k_get_int(sock, level, v4 ? IP_PKTINFO : IPV6_PKTINFO) == 1);
	CHECK(!k_bind(sock, any(family)));
	own = k_local(sock, WSK_FLAG_DATAGRAM_SOCKET);
	local = loopback(family, own.port);

	/* where did it go to? */
	CHECK(w_send_to(s, "info", 4, &local) == 4);
	start_receive_from(sock, 0, 10, 200);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 4, "status %lx", status);
	CHECK(msg->control_length != 0);
	data = msg->data + 10;
	size = driver_bits / 8;		/* of cmsg_len */
	CHECK(*(int *)(data + size) == level && *(int *)(data + size + 4) == (v4 ? IP_PKTINFO : IPV6_PKTINFO), "%d %d",
	      *(int *)(data + size), *(int *)(data + size + 4));
	data += size + 8;
	CHECK(!memcmp(data, v4 ? (void *)&local.u.v4 : (void *)local.u.v6.addr, v4 ? 4 : 16));
	CHECK(*(ULONG *)(data + (v4 ? 4 : 16)) != 0);

	/* there's no place for it */
	CHECK(w_send_to(s, "info", 4, &local) == 4);
	start_receive_from(sock, 0, 10, 8);
	status = wait_slot(0, 5000);
	CHECK(!status && !msg->control_length && (msg->control_flags & MSG_CTRUNC), "status %lx, %lu bytes, flags %lx",
	      status, msg->control_length, msg->control_flags);

	/* the driver says what the datagram looks like */
	recvmsg = get_recvmsg(s);
	CHECK(recvmsg != NULL);
	CHECK(!setsockopt(s, level, v4 ? IP_PKTINFO : IPV6_PKTINFO, (char *)&on, sizeof(on)));
	CHECK(!setsockopt(s, level, v4 ? IP_RECVTTL : IPV6_HOPLIMIT, (char *)&on, sizeof(on)));
	CHECK(!setsockopt(s, level, v4 ? IP_RECVTOS : IPV6_RECVTCLASS, (char *)&on, sizeof(on)));
	local = loopback(family, 0);
	if (v4)
		local.u.v4 = htonl(0x7f000005);		/* not the usual one */
	status = send_to(sock, "marked", 6, &peer, &local, CONTROL_ADDRESS | CONTROL_TTL | CONTROL_TOS | CONTROL_EMPTY);
	CHECK(!status, "status %lx", status);
	memset(&wsamsg, 0, sizeof(wsamsg));
	wsamsg.name = (struct sockaddr *)&sa;
	wsamsg.namelen = sizeof(sa);
	wsamsg.lpBuffers = &buf;
	wsamsg.dwBufferCount = 1;
	wsamsg.Control.buf = control;
	wsamsg.Control.len = sizeof(control);
	CHECK(!recvmsg(s, &wsamsg, &done, NULL, NULL) && done == 6, "error %d", WSAGetLastError());
	peer = make_addr(&sa);
	local.port = own.port;
	CHECK(same(&peer, &local), "%s, %s", show(&peer), show(&local));
	for (hdr = WSA_CMSG_FIRSTHDR(&wsamsg); hdr; hdr = WSA_CMSG_NXTHDR(&wsamsg, hdr)) {
		if (hdr->cmsg_type == (v4 ? IP_HOPLIMIT : IPV6_HOPLIMIT) || (v4 && hdr->cmsg_type == IP_TTL))
			ttl = *(int *)WSA_CMSG_DATA(hdr);
		if (hdr->cmsg_type == (v4 ? IP_TOS : IPV6_TCLASS))
			tos = *(int *)WSA_CMSG_DATA(hdr);
	}
	CHECK(ttl == 77, "ttl %d", ttl);
	CHECK(tos == 0x28, "tos %x", tos);

	/* only the empty option, and an address that isn't ours */
	peer = loopback(family, 0);
	i = sizeof(sa);
	getsockname(s, (struct sockaddr *)&sa, &i);
	peer = make_addr(&sa);
	status = send_to(sock, "empty", 5, &peer, NULL, CONTROL_EMPTY);
	CHECK(!status, "status %lx", status);
	CHECK(recv(s, buffer, sizeof(buffer), 0) == 5);
	if (v4) {
		local.u.v4 = htonl(0x08080808);
		status = send_to(sock, "foreign", 7, &peer, &local, CONTROL_ADDRESS);
		CHECK(status < 0, "status %lx", status);
	}
	k_close(sock);
	closesocket(s);
}

static void test_messages(void)
{
	static const struct { int size, each, count; } tests[] = {
		{ 10000, 1000, 10 }, { 10100, 1000, 11 }, { 1400 * 100, 1400, 100 }, { 1400 * 99 + 3, 1400, 100 },
		{ 100, 100, 1 }, { 9000, 100, 5 }, { 64, 1, 64 }, { 130, 1, 130 }, { 200000, 60000, 4 }, { 30, 10, 4 },
	};
	struct address own, peer;
	SOCKET s = w_socket(family, SOCK_DGRAM, &peer);
	int sock = datagram_socket(&own), i, j, value = 1 << 20;
	static UCHAR buffer[70000];
	LONG status;

	setsockopt(s, SOL_SOCKET, SO_RCVBUF, (char *)&value, sizeof(value));
	for (i = 0; i < ARRAYSIZE(tests); i++) {
		int last = tests[i].size - (tests[i].count - 1) * tests[i].each;

		clear();
		msg->addr[0] = peer;
		msg->addr[1].family = family;
		msg->args[2] = tests[i].each;
		msg->args[3] = tests[i].count;
		msg->size = tests[i].size;
		fill(msg->data, msg->size, i);
		status = finish_op(OP_SEND_MESSAGES, sock);
		if (last > 65507) {
			CHECK(status < 0, "test %d: status %lx", i, status);
			continue;
		}
		CHECK(!status && msg->information == tests[i].size, "test %d: status %lx, %llu bytes", i, status,
		      msg->information);
		for (j = 0; j < tests[i].count; j++) {
			int expect = j < tests[i].count - 1 ? tests[i].each : last;
			int size = recv(s, (char *)buffer, sizeof(buffer), 0);

			CHECK(size == expect && !wrong(buffer, size, i + (ULONGLONG)j * tests[i].each),
			      "test %d datagram %d: size %d, expected %d", i, j, size, expect);
			if (size != expect)
				break;
		}
	}
	k_close(sock);
	closesocket(s);
}

static void test_datagram_events(void)
{
	struct address own, peer;
	SOCKET s = w_socket(family, SOCK_DGRAM, &peer);
	int sock = datagram_socket(&own), i, count;
	const struct event *event;
	char text[20];
	ULONG value;
	LONG status;

	get_events();

	/* arrives before the driver has any interest */
	CHECK(w_send_to(s, "early", 5, &own) == 5);
	Sleep(50);
	get_events();
	CHECK(!event_count, "%d events", event_count);
	CHECK(!k_events(sock, WSK_EVENT_RECEIVE_FROM));
	UNTIL(k_state(sock).datagrams == 1);
	get_events();
	CHECK(event_count == 1);
	event = find_event(EVENT_DATAGRAM);
	CHECK(event && event->size == 5 && !memcmp(event->data, "early", 5));
	CHECK(event && same(&event->remote, &peer), "%s", show(&event->remote));
	CHECK(event && !event->control_length && !event->flags);

	/* many */
	for (i = 0; i < 200; i++) {
		sprintf(text, "number %d", i);
		CHECK(w_send_to(s, text, (int)strlen(text), &own) == (int)strlen(text));
	}
	UNTIL(k_state(sock).datagrams == 201);
	get_events();
	CHECK(event_count == 200, "%d events", event_count);
	for (i = 0; i < event_count; i++) {
		sprintf(text, "number %d", i);
		if (events[i].size != strlen(text) || memcmp(events[i].data, text, strlen(text)))
			break;
	}
	CHECK(i == 200, "event %d: %.20s", i, events[i].data);

	/* The driver keeps them. */
	k_mode(sock, MODE_KEEP, 0);
	for (i = 0; i < 50; i++)
		w_send_to(s, "kept", 4, &own);
	UNTIL(k_state(sock).datagrams == 251);
	CHECK(k_state(sock).kept == 50, "%lu kept", k_state(sock).kept);
	clear();
	status = run(OP_RELEASE, sock, -1);
	CHECK(!status, "status %lx", status);

	/* a request comes first */
	k_mode(sock, MODE_TAKE, 0);
	start_receive_from(sock, 0, 100, 0);
	CHECK(w_send_to(s, "wanted", 6, &own) == 6);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 6 && !memcmp(msg->data, "wanted", 6), "status %lx", status);
	CHECK(k_state(sock).datagrams == 251);

	/* the driver doesn't want them: nothing gets lost, but it has to say that it wants more */
	get_events();
	k_mode(sock, MODE_REFUSE, 0);
	count = k_state(sock).receive_events;
	CHECK(w_send_to(s, "refused", 7, &own) == 7);
	UNTIL(k_state(sock).receive_events == count + 1);
	CHECK(w_send_to(s, "waits", 5, &own) == 5);
	Sleep(50);
	CHECK(k_state(sock).receive_events == count + 1);
	start_receive_from(sock, 0, 100, 0);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 7 && !memcmp(msg->data, "refused", 7), "status %lx", status);
	CHECK(same(&msg->addr[0], &peer), "%s", show(&msg->addr[0]));
	k_mode(sock, MODE_TAKE, 0);
	CHECK(!k_events(sock, WSK_EVENT_RECEIVE_FROM));
	UNTIL(k_state(sock).datagrams == 252);
	get_events();
	event = find_event(EVENT_DATAGRAM);
	CHECK(event && event->size == 5 && !memcmp(event->data, "waits", 5));

	/* off, while nothing happens */
	CHECK(!k_events(sock, WSK_EVENT_RECEIVE_FROM | WSK_EVENT_DISABLE));
	w_send_to(s, "off", 3, &own);
	Sleep(50);
	CHECK(k_state(sock).datagrams == 252);
	start_receive_from(sock, 0, 100, 0);
	CHECK(!wait_slot(0, 5000) && msg->information == 3);

	/* off, while the callback runs */
	k_mode(sock, MODE_SLEEP, 0);
	CHECK(!k_events(sock, WSK_EVENT_RECEIVE_FROM));
	w_send_to(s, "slow", 4, &own);
	UNTIL(k_state(sock).datagrams == 253);
	status = k_events(sock, WSK_EVENT_RECEIVE_FROM | WSK_EVENT_DISABLE);
	CHECK(status == S_EVENT_PENDING, "status %lx", status);
	clear();
	msg->flags = WSK_EVENT_RECEIVE_FROM | WSK_EVENT_DISABLE;
	status = run(OP_CONTROL, sock, 0);
	CHECK(status == S_PENDING, "status %lx", status);
	CHECK(wait_slot(0, 50) == S_PENDING);
	CHECK(wait_slot(0, 5000) == 0);

	/* closing waits for the callback, too */
	CHECK(!k_events(sock, WSK_EVENT_RECEIVE_FROM));
	w_send_to(s, "slow", 4, &own);
	UNTIL(k_state(sock).datagrams == 254);
	clear();
	status = run(OP_CLOSE, sock, 0);
	CHECK(status == S_PENDING, "status %lx", status);
	CHECK(wait_slot(0, 50) == S_PENDING);
	CHECK(wait_slot(0, 5000) == 0);

	/* events that this kind of socket doesn't have, and more than one to disable */
	sock = datagram_socket(&own);
	CHECK(k_events(sock, WSK_EVENT_ACCEPT) == S_INVALID_PARAMETER);
	value = 0;
	CHECK(k_get(sock, SOL_SOCKET, SO_TYPE, &value, 4, NULL) == 0 && value == SOCK_DGRAM);
	k_close(sock);
	closesocket(s);
}

/* for all sockets, as WireGuard does it */
static void test_static_events(void)
{
	struct address own, peer;
	SOCKET s;
	int sock;

	clear();
	msg->args[0] = WSK_SET_STATIC_EVENT_CALLBACKS;
	msg->flags = WSK_EVENT_RECEIVE_FROM;
	CHECK(!run(OP_CLIENT, -1, -1));

	s = w_socket(family, SOCK_DGRAM, &peer);
	sock = datagram_socket(&own);
	CHECK(w_send_to(s, "static", 6, &own) == 6);
	UNTIL(k_state(sock).datagrams == 1);
	/* these are gone */
	k_mode(sock, MODE_REFUSE, 0);
	CHECK(w_send_to(s, "no", 2, &own) == 2);
	UNTIL(k_state(sock).receive_events == 2);
	k_mode(sock, MODE_TAKE, 0);
	CHECK(w_send_to(s, "yes", 3, &own) == 3);
	UNTIL(k_state(sock).datagrams == 2);
	CHECK(k_state(sock).received == 9, "%llu bytes", k_state(sock).received);
	k_close(sock);
	closesocket(s);

	clear();
	msg->args[0] = WSK_SET_STATIC_EVENT_CALLBACKS;
	CHECK(!run(OP_CLIENT, -1, -1));
}

static void test_destinations(void)
{
	struct address own, peer, other;
	SOCKET s = w_socket(family, SOCK_DGRAM, &peer), s2 = w_socket(family, SOCK_DGRAM, &other);
	int sock = datagram_socket(&own), len;
	struct sockaddr_storage sa;
	char buffer[100];
	LONG status;

	status = send_to(sock, "nowhere", 7, NULL, NULL, 0);
	CHECK(status < 0, "status %lx", status);
	len = to_sockaddr(&peer, &sa);
	status = k_ioctl(sock, SIO_WSK_SET_SENDTO_ADDRESS, &sa, len, NULL, 0);
	CHECK(!status, "status %lx", status);
	status = send_to(sock, "usual", 5, NULL, NULL, 0);
	CHECK(!status, "status %lx", status);
	CHECK(recv(s, buffer, sizeof(buffer), 0) == 5);
	status = send_to(sock, "other", 5, &other, NULL, 0);
	CHECK(!status, "status %lx", status);
	CHECK(recv(s2, buffer, sizeof(buffer), 0) == 5);

	/* only this one */
	status = k_ioctl(sock, SIO_WSK_SET_REMOTE_ADDRESS, &sa, len, NULL, 0);
	CHECK(!status, "status %lx", status);
	CHECK(w_send_to(s2, "stranger", 8, &own) == 8);
	CHECK(w_send_to(s, "friend", 6, &own) == 6);
	start_receive_from(sock, 0, 100, 0);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 6, "status %lx, %llu bytes", status, msg->information);
	k_close(sock);
	closesocket(s);
	closesocket(s2);
}

/* streams */

static int connected_socket(SOCKET *peer, struct address *own)
{
	int sock = k_socket(WSK_FLAG_CONNECTION_SOCKET, family);
	struct address addr;
	SOCKET s = w_socket(family, SOCK_STREAM, &addr);
	LONG status;

	CHECK(!listen(s, 5));
	status = k_bind(sock, any(family));
	CHECK(!status, "status %lx", status);
	clear();
	msg->addr[0] = addr;
	status = finish_op(OP_CONNECT, sock);
	CHECK(!status, "status %lx", status);
	*peer = w_accept(s);
	closesocket(s);
	if (own)
		*own = k_local(sock, WSK_FLAG_CONNECTION_SOCKET);
	return sock;
}

static LONG k_send(int sock, int stream, const void *data, int size, int mdls)
{
	clear();
	msg->control_flags = stream;
	msg->args[0] = mdls;
	msg->size = size;
	memcpy(msg->data, data, size);
	return finish_op(OP_SEND, sock);
}

static void start_receive(int sock, int stream, int slot, int size, ULONG flags, int mdls)
{
	LONG status;

	clear();
	msg->control_flags = stream;
	msg->args[0] = mdls;
	msg->flags = flags;
	msg->size = size;
	status = run(OP_RECEIVE, sock, slot);
	CHECK(status == S_PENDING, "status %lx", status);
}

static LONG k_disconnect(int sock, int stream, const char *text, ULONG flags)
{
	clear();
	msg->control_flags = stream;
	msg->flags = flags;
	if (text) {
		msg->size = (ULONG)strlen(text);
		memcpy(msg->data, text, msg->size);
	}
	return finish_op(OP_DISCONNECT, sock);
}

static void test_connect(void)
{
	struct address addr, own, nobody;
	SOCKET s = w_socket(family, SOCK_STREAM, &addr), c;
	struct sockaddr_storage sa;
	int sock, len;
	char buffer[100];
	LONG status;

	/* not bound yet */
	CHECK(!listen(s, 5));
	sock = k_socket(WSK_FLAG_CONNECTION_SOCKET, family);
	clear();
	msg->addr[0] = addr;
	status = finish_op(OP_CONNECT, sock);
	CHECK(status == S_INVALID_DEVICE_STATE, "status %lx", status);
	start_receive(sock, 0, 0, 10, 0, 1);
	CHECK(wait_slot(0, 1000) == S_INVALID_DEVICE_STATE);

	CHECK(!k_bind(sock, any(family)));
	clear();
	msg->addr[0] = addr;
	status = finish_op(OP_CONNECT, sock);
	CHECK(!status && !msg->information, "status %lx", status);
	len = sizeof(sa);
	c = accept(s, (struct sockaddr *)&sa, &len);
	CHECK(c != INVALID_SOCKET);
	nobody = make_addr(&sa);
	own = k_local(sock, WSK_FLAG_CONNECTION_SOCKET);
	CHECK(same(&nobody, &own), "%s, %s", show(&nobody), show(&own));
	clear();
	status = finish_op(OP_REMOTE, sock);
	CHECK(!status && same(&msg->addr[0], &addr), "status %lx, %s", status, show(&msg->addr[0]));
	/* once is enough */
	clear();
	msg->addr[0] = addr;
	status = finish_op(OP_CONNECT, sock);
	CHECK(status == S_INVALID_DEVICE_STATE, "status %lx", status);
	k_close(sock);
	closesocket(c);

	/* everything at once */
	clear();
	msg->addr[0] = any(family);
	msg->addr[1] = addr;
	msg->args[2] = SOCK_STREAM;
	msg->args[3] = IPPROTO_TCP;
	status = finish_op(OP_SOCKET_CONNECT, -1);
	sock = msg->socket;
	CHECK(!status && msg->information, "status %lx", status);
	c = w_accept(s);
	CHECK(!k_send(sock, 0, "text", 4, 1));
	CHECK(recv(c, buffer, sizeof(buffer), 0) == 4);
	k_close(sock);
	closesocket(c);

	/* with data */
	sock = k_socket(WSK_FLAG_CONNECTION_SOCKET, family);
	CHECK(!k_bind(sock, any(family)));
	clear();
	msg->addr[0] = addr;
	msg->size = 5;
	memcpy(msg->data, "early", 5);
	status = finish_op(OP_CONNECT_EX, sock);
	CHECK(!status && msg->information == 5, "status %lx, %llu bytes", status, msg->information);
	c = w_accept(s);
	CHECK(recv(c, buffer, sizeof(buffer), 0) == 5 && !memcmp(buffer, "early", 5));
	k_close(sock);
	closesocket(c);
	closesocket(s);

	/* nobody there */
	sock = k_socket(WSK_FLAG_CONNECTION_SOCKET, family);
	CHECK(!k_bind(sock, any(family)));
	clear();
	msg->addr[0] = addr;
	status = finish_op(OP_CONNECT, sock);
	CHECK(status == S_CONNECTION_REFUSED, "status %lx", status);
	k_close(sock);
	clear();
	msg->addr[0] = any(family);
	msg->addr[1] = addr;
	msg->args[2] = SOCK_STREAM;
	msg->args[3] = IPPROTO_TCP;
	status = finish_op(OP_SOCKET_CONNECT, -1);
	CHECK(status == S_CONNECTION_REFUSED && !msg->information, "status %lx", status);
}

/* Nobody answers: the queue of the other side is full. */
static void test_connect_cancel(void)
{
	struct address addr;
	SOCKET s = w_socket(family, SOCK_STREAM, &addr);
	int socks[8], count, i, waiting = -1;
	LONG status;

	CHECK(!listen(s, 1));
	for (count = 0; count < ARRAYSIZE(socks) && waiting == -1; count++) {
		socks[count] = k_socket(WSK_FLAG_CONNECTION_SOCKET, family);
		CHECK(!k_bind(socks[count], any(family)));
		clear();
		msg->addr[0] = addr;
		status = run(OP_CONNECT, socks[count], count);
		CHECK(status == S_PENDING, "status %lx", status);
		status = wait_slot(count, 200);
		if (status == S_PENDING)
			waiting = count;
		else
			CHECK(!status, "status %lx", status);
	}
	CHECK(waiting != -1);
	if (waiting != -1) {
		clear();
		run(OP_CANCEL, -1, waiting);
		CHECK(msg->returned == 1);
		status = wait_slot(waiting, 5000);
		CHECK(status == S_CANCELLED, "status %lx", status);
		/* the same without a socket that one could close (the driver can't be stopped if it still exists) */
		clear();
		msg->addr[0] = any(family);
		msg->addr[1] = addr;
		msg->args[2] = SOCK_STREAM;
		msg->args[3] = IPPROTO_TCP;
		CHECK(run(OP_SOCKET_CONNECT, -1, waiting) == S_PENDING);
		CHECK(wait_slot(waiting, 100) == S_PENDING);
		clear();
		run(OP_CANCEL, -1, waiting);
		CHECK(msg->returned == 1);
		status = wait_slot(waiting, 5000);
		CHECK(status == S_CANCELLED && msg->socket == -1, "status %lx", status);
		/* and by closing it */
		k_close(socks[waiting]);
		socks[waiting] = k_socket(WSK_FLAG_CONNECTION_SOCKET, family);
		CHECK(!k_bind(socks[waiting], any(family)));
		clear();
		msg->addr[0] = addr;
		run(OP_CONNECT, socks[waiting], waiting);
		CHECK(wait_slot(waiting, 100) == S_PENDING);
	}
	for (i = 0; i < count; i++)
		k_close(socks[i]);
	if (waiting != -1)
		CHECK(wait_slot(waiting, 1000) == S_CANCELLED);
	closesocket(s);
}

static void test_stream(void)
{
	SOCKET s;
	int sock = connected_socket(&s, NULL), i, size;
	static UCHAR buffer[MAX_DATA];
	LONG status;

	/* both directions, and MDLs in pieces */
	fill(buffer, 100000, 0);
	status = k_send(sock, 0, buffer, 100000, 7);
	CHECK(!status && msg->information == 100000, "status %lx, %llu bytes", status, msg->information);
	memset(buffer, 0, 100000);
	size = recv_all(s, buffer, 100000);
	CHECK(size == 100000 && !wrong(buffer, size, 0), "size %d", size);

	CHECK(send(s, "abcdefgh", 8, 0) == 8);
	Sleep(20);
	start_receive(sock, 0, 0, 5, 0, 2);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 5 && !memcmp(msg->data, "abcde", 5), "status %lx, %llu bytes", status,
	      msg->information);
	start_receive(sock, 0, 0, 5, 0, 1);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 3 && !memcmp(msg->data, "fgh", 3), "status %lx, %llu bytes", status,
	      msg->information);

	/* all or nothing */
	start_receive(sock, 0, 0, 10, WSK_FLAG_WAITALL, 3);
	start_receive(sock, 0, 1, 10, 0, 1);
	CHECK(send(s, "12345", 5, 0) == 5);
	CHECK(wait_slot(0, 50) == S_PENDING);
	CHECK(send(s, "67890xyz", 8, 0) == 8);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 10 && !memcmp(msg->data, "1234567890", 10), "status %lx, %llu bytes", status,
	      msg->information);
	status = wait_slot(1, 5000);
	CHECK(!status && msg->information == 3 && !memcmp(msg->data, "xyz", 3), "status %lx, %llu bytes", status,
	      msg->information);

	/* nothing arrives */
	start_receive(sock, 0, 0, 10, 0, 1);
	CHECK(wait_slot(0, 50) == S_PENDING);
	run(OP_CANCEL, -1, 0);
	CHECK(wait_slot(0, 5000) == S_CANCELLED);
	CHECK(send(s, "after", 5, 0) == 5);
	start_receive(sock, 0, 0, 10, 0, 1);
	CHECK(!wait_slot(0, 5000) && msg->information == 5);

	/* more than fits: the other side doesn't read yet */
	for (i = 0; i < 40; i++) {
		clear();
		msg->args[0] = 1;
		msg->size = MAX_DATA;
		fill(msg->data, MAX_DATA, (ULONGLONG)i * MAX_DATA);
		status = run(OP_SEND, sock, i);
		CHECK(status == S_PENDING, "status %lx", status);
	}
	CHECK(wait_slot(39, 100) == S_PENDING);
	for (i = 0; i < 40; i++) {
		size = recv_all(s, buffer, MAX_DATA);
		CHECK(size == MAX_DATA && !wrong(buffer, size, (ULONGLONG)i * MAX_DATA), "%d: size %d", i, size);
	}
	for (i = 0; i < 40; i++) {
		status = wait_slot(i, 5000);
		CHECK(!status && msg->information == MAX_DATA, "%d: status %lx, %llu bytes", i, status, msg->information);
	}
	k_close(sock);
	closesocket(s);
}

static void test_disconnect(void)
{
	SOCKET s;
	char buffer[100];
	int sock, size, stream;
	LONG status;

	/* we first, with some last words */
	sock = connected_socket(&s, NULL);
	status = k_disconnect(sock, 0, "bye", 0);
	CHECK(!status, "status %lx", status);
	size = recv(s, buffer, sizeof(buffer), 0);
	CHECK(size == 3 && !memcmp(buffer, "bye", 3), "size %d", size);
	size = recv(s, buffer, sizeof(buffer), 0);
	CHECK(size == 0, "size %d", size);
	status = k_send(sock, 0, "more", 4, 1);
	CHECK(status < 0, "status %lx", status);
	/* the other direction still works */
	CHECK(send(s, "answer", 6, 0) == 6);
	start_receive(sock, 0, 0, 10, 0, 1);
	CHECK(!wait_slot(0, 5000) && msg->information == 6);
	closesocket(s);
	start_receive(sock, 0, 0, 10, 0, 1);
	status = wait_slot(0, 5000);
	CHECK(!status && !msg->information, "status %lx, %llu bytes", status, msg->information);
	k_close(sock);

	/* the other side first */
	sock = connected_socket(&s, NULL);
	start_receive(sock, 0, 0, 10, 0, 1);
	start_receive(sock, 0, 1, 0, WSK_FLAG_DRAIN, 1);
	CHECK(send(s, "last", 4, 0) == 4);
	CHECK(!wait_slot(0, 5000) && msg->information == 4);
	CHECK(send(s, "ignored", 7, 0) == 7);
	CHECK(wait_slot(1, 50) == S_PENDING);
	CHECK(!shutdown(s, SD_SEND));
	status = wait_slot(1, 5000);
	CHECK(!status && !msg->information, "status %lx", status);
	status = k_send(sock, 0, "reply", 5, 1);
	CHECK(!status, "status %lx", status);
	CHECK(recv(s, buffer, sizeof(buffer), 0) == 5);
	CHECK(!k_disconnect(sock, 0, NULL, 0));
	CHECK(recv(s, buffer, sizeof(buffer), 0) == 0);
	k_close(sock);
	closesocket(s);

	/* not all has arrived */
	sock = connected_socket(&s, NULL);
	start_receive(sock, 0, 0, 10, WSK_FLAG_WAITALL, 1);
	CHECK(send(s, "part", 4, 0) == 4);
	closesocket(s);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 4, "status %lx, %llu bytes", status, msg->information);
	k_close(sock);

	/* the hard way */
	for (stream = 0; stream < 2; stream++) {
		sock = connected_socket(&s, NULL);
		start_receive(sock, 0, 0, 10, 0, 1);
		if (stream) {
			k_close(sock);
			CHECK(wait_slot(0, 5000) == S_CANCELLED);
		} else {
			status = k_disconnect(sock, 0, NULL, WSK_FLAG_ABORTIVE);
			CHECK(!status, "status %lx", status);
			status = wait_slot(0, 5000);
			CHECK(status < 0, "status %lx", status);
		}
		size = recv(s, buffer, sizeof(buffer), 0);
		CHECK(size == -1 && WSAGetLastError() == WSAECONNRESET, "size %d, error %d", size, WSAGetLastError());
		closesocket(s);
		if (!stream) {
			CHECK(k_send(sock, 0, "text", 4, 1) < 0);
			k_close(sock);
		}
	}

	/* and from the other side */
	sock = connected_socket(&s, NULL);
	start_receive(sock, 0, 0, 10, 0, 1);
	{
		struct linger linger = { 1, 0 };

		setsockopt(s, SOL_SOCKET, SO_LINGER, (char *)&linger, sizeof(linger));
		closesocket(s);
	}
	status = wait_slot(0, 5000);
	CHECK(status == S_CONNECTION_RESET, "status %lx", status);
	status = k_send(sock, 0, "text", 4, 1);
	CHECK(status == S_CONNECTION_RESET, "status %lx", status);
	k_close(sock);
}

static void send_pattern(SOCKET s, int size, ULONGLONG pos)
{
	static UCHAR buffer[65536];

	while (size) {
		int len = min(size, (int)sizeof(buffer));

		fill(buffer, len, pos);
		if (send(s, (char *)buffer, len, 0) != len) {
			CHECK(0, "error %d", WSAGetLastError());
			return;
		}
		size -= len;
		pos += len;
	}
}

static void test_stream_events(void)
{
	static const int size = 4000000;
	struct socket_state state;
	SOCKET s;
	int sock = connected_socket(&s, NULL), count;
	LONG status;

	get_events();
	/* they don't go with this kind of socket */
	CHECK(k_events(sock, WSK_EVENT_RECEIVE_FROM) == S_INVALID_PARAMETER);
	send_pattern(s, 10, 0);
	CHECK(!k_events(sock, WSK_EVENT_RECEIVE | WSK_EVENT_DISCONNECT));
	UNTIL(k_state(sock).received == 10);

	send_pattern(s, size, 10);
	UNTIL(k_state(sock).received == size + 10);
	state = k_state(sock);
	CHECK(!state.wrong, "%llu, the first at %llu", state.wrong, state.first_wrong);

	/* the driver keeps the data; we don't give it all that comes */
	k_mode(sock, MODE_KEEP, 0);
	send_pattern(s, size, size + 10);
	UNTIL(k_state(sock).received == 2 * size + 10);
	CHECK(k_state(sock).kept > 0);
	clear();
	CHECK(!run(OP_RELEASE, sock, -1));

	/* only a part of it: the rest comes with a request, and after that events again */
	k_mode(sock, MODE_PART, 100);
	send_pattern(s, 1000, 2 * size + 10);
	UNTIL(k_state(sock).received == 2 * size + 110);
	count = k_state(sock).receive_events;
	Sleep(50);
	CHECK(k_state(sock).receive_events == count);
	k_mode(sock, MODE_TAKE, 0);
	start_receive(sock, 0, 0, 0, 0, 1);
	status = wait_slot(0, 5000);
	CHECK(!status && !msg->information, "status %lx", status);
	UNTIL(k_state(sock).received == 2 * size + 1010);

	k_mode(sock, MODE_REFUSE, 0);
	count = k_state(sock).receive_events;
	CHECK(send(s, "refused", 7, 0) == 7);
	UNTIL(k_state(sock).receive_events == count + 1);
	k_mode(sock, MODE_TAKE, 0);
	start_receive(sock, 0, 0, 100, 0, 1);
	status = wait_slot(0, 5000);
	CHECK(!status && msg->information == 7 && !memcmp(msg->data, "refused", 7), "status %lx, %llu bytes", status,
	      msg->information);

	/* a pending request comes first */
	start_receive(sock, 0, 0, 100, 0, 1);
	count = k_state(sock).receive_events;
	CHECK(send(s, "request", 7, 0) == 7);
	CHECK(!wait_slot(0, 5000) && msg->information == 7);
	CHECK(k_state(sock).receive_events == count);
	CHECK(!k_state(sock).disconnect_events);

	/* data that nobody has read yet comes before the end */
	k_mode(sock, MODE_TAKE, 0);
	send_pattern(s, 5000, 2 * size + 1010);
	shutdown(s, SD_SEND);
	UNTIL(k_state(sock).disconnect_events == 1);
	state = k_state(sock);
	CHECK(state.received == 2 * size + 6010 && !state.wrong && !state.disconnect_flags, "%llu, %llu wrong, flags %lx",
	      state.received, state.wrong, state.disconnect_flags);
	Sleep(50);
	CHECK(k_state(sock).disconnect_events == 1);
	CHECK(!k_disconnect(sock, 0, NULL, 0));
	k_close(sock);
	closesocket(s);

	/* only the end is of interest */
	sock = connected_socket(&s, NULL);
	CHECK(!k_events(sock, WSK_EVENT_DISCONNECT));
	CHECK(send(s, "data", 4, 0) == 4);
	Sleep(20);
	CHECK(!k_state(sock).disconnect_events);
	shutdown(s, SD_SEND);
	UNTIL(k_state(sock).disconnect_events == 1);
	start_receive(sock, 0, 0, 100, 0, 1);
	CHECK(!wait_slot(0, 5000) && msg->information == 4);
	k_close(sock);
	closesocket(s);

	/* the hard end */
	sock = connected_socket(&s, NULL);
	CHECK(!k_events(sock, WSK_EVENT_DISCONNECT | WSK_EVENT_RECEIVE));
	{
		struct linger linger = { 1, 0 };

		setsockopt(s, SOL_SOCKET, SO_LINGER, (char *)&linger, sizeof(linger));
		closesocket(s);
	}
	UNTIL(k_state(sock).disconnect_events == 1);
	CHECK(k_state(sock).disconnect_flags & WSK_FLAG_ABORTIVE);
	k_close(sock);
}

static int listening_socket(int category, struct address *addr, int conditional)
{
	int sock = k_socket(category, family);
	LONG status;

	if (conditional)
		CHECK(!k_set_int(sock, SOL_SOCKET, SO_CONDITIONAL_ACCEPT, 1));
	status = k_bind(sock, loopback(family, 0));
	CHECK(!status, "status %lx", status);
	if (category == WSK_FLAG_STREAM_SOCKET) {
		clear();
		status = finish_op(OP_LISTEN, sock);
		CHECK(!status, "status %lx", status);
	}
	*addr = k_local(sock, category);
	CHECK(addr->port != 0);
	return sock;
}

static void test_listen(void)
{
	struct address addr, local;
	int stream, sock, accepted, i, size;
	char buffer[100];
	SOCKET s, s2;
	LONG status;

	for (stream = 0; stream < 2; stream++) {
		sock = listening_socket(stream ? WSK_FLAG_STREAM_SOCKET : WSK_FLAG_LISTEN_SOCKET, &addr, 0);

		clear();
		msg->control_flags = stream;
		status = run(OP_ACCEPT, sock, 0);
		CHECK(status == S_PENDING, "status %lx", status);
		clear();
		msg->control_flags = stream;
		run(OP_ACCEPT, sock, 1);
		CHECK(wait_slot(0, 50) == S_PENDING);
		s = w_socket(family, SOCK_STREAM, &local);
		CHECK(!w_connect(s, &addr));
		status = wait_slot(0, 5000);
		accepted = msg->socket;
		CHECK(!status && msg->information, "status %lx", status);
		CHECK(same(&msg->addr[0], &addr), "%s, %s", show(&msg->addr[0]), show(&addr));
		CHECK(same(&msg->addr[1], &local), "%s, %s", show(&msg->addr[1]), show(&local));
		CHECK(!k_send(accepted, stream, "welcome", 7, 1));
		CHECK(recv(s, buffer, sizeof(buffer), 0) == 7);
		start_receive(accepted, stream, 0, 100, 0, 1);
		CHECK(send(s, "thanks", 6, 0) == 6);
		CHECK(!wait_slot(0, 5000) && msg->information == 6);
		CHECK(!k_disconnect(accepted, stream, NULL, 0));
		CHECK(recv(s, buffer, sizeof(buffer), 0) == 0);
		k_close(accepted);
		closesocket(s);

		/* cancelled, and with a connection that waits already */
		CHECK(wait_slot(1, 50) == S_PENDING);
		run(OP_CANCEL, -1, 1);
		status = wait_slot(1, 5000);
		CHECK(status == S_CANCELLED && !msg->information, "status %lx", status);
		s = w_socket(family, SOCK_STREAM, &local);
		CHECK(!w_connect(s, &addr));
		clear();
		msg->control_flags = stream;
		status = finish_op(OP_ACCEPT, sock);
		accepted = msg->socket;
		CHECK(!status, "status %lx", status);

		/* sockets don't depend on the one that listened */
		clear();
		msg->control_flags = stream;
		run(OP_ACCEPT, sock, 1);
		k_close(sock);
		CHECK(wait_slot(1, 5000) == S_CANCELLED);
		CHECK(!k_send(accepted, stream, "still", 5, 1));
		CHECK(recv(s, buffer, sizeof(buffer), 0) == 5);
		k_close(accepted);
		size = recv(s, buffer, sizeof(buffer), 0);
		CHECK(size == -1 && WSAGetLastError() == WSAECONNRESET, "size %d, error %d", size, WSAGetLastError());
		closesocket(s);

		/* the port can be used again at once */
		sock = k_socket(stream ? WSK_FLAG_STREAM_SOCKET : WSK_FLAG_LISTEN_SOCKET, family);
		status = k_bind(sock, addr);
		CHECK(!status, "status %lx", status);
		k_close(sock);
	}

	/* connections come with events */
	sock = listening_socket(WSK_FLAG_LISTEN_SOCKET, &addr, 0);
	CHECK(!k_events(sock, WSK_EVENT_ACCEPT | WSK_EVENT_RECEIVE | WSK_EVENT_DISCONNECT));
	get_events();
	for (i = 0; i < 10; i++) {
		const struct event *event;

		s = w_socket(family, SOCK_STREAM, &local);
		CHECK(!w_connect(s, &addr));
		send_pattern(s, 1000, 0);
		UNTIL(k_state(sock).accept_events == i + 1);
		get_events();
		event = find_event(EVENT_ACCEPT);
		CHECK(event != NULL);
		if (!event)
			break;
		accepted = event->accepted;
		CHECK(same(&event->local, &addr) && same(&event->remote, &local), "%s, %s", show(&event->local),
		      show(&event->remote));
		UNTIL(k_state(accepted).received == 1000);
		CHECK(!k_state(accepted).wrong);
		closesocket(s);
		UNTIL(k_state(accepted).disconnect_events == 1);
		k_close(accepted);
	}

	/* The driver doesn't want it. */
	k_mode(sock, MODE_REFUSE, 0);
	s = w_socket(family, SOCK_STREAM, &local);
	if (!w_connect(s, &addr)) {
		size = recv(s, buffer, sizeof(buffer), 0);
		CHECK(size <= 0, "size %d", size);
	}
	closesocket(s);

	/* a request comes first */
	k_mode(sock, MODE_TAKE, 0);
	i = k_state(sock).accept_events;
	clear();
	run(OP_ACCEPT, sock, 0);
	s = w_socket(family, SOCK_STREAM, &local);
	CHECK(!w_connect(s, &addr));
	status = wait_slot(0, 5000);
	accepted = msg->socket;
	CHECK(!status, "status %lx", status);
	CHECK((int)k_state(sock).accept_events == i);
	k_close(accepted);
	closesocket(s);

	/* more than one at a time */
	get_events();
	s = w_socket(family, SOCK_STREAM, &local);
	s2 = w_socket(family, SOCK_STREAM, &local);
	CHECK(!w_connect(s, &addr) && !w_connect(s2, &addr));
	UNTIL((int)k_state(sock).accept_events == i + 2);
	CHECK(!k_events(sock, WSK_EVENT_ACCEPT | WSK_EVENT_DISABLE));
	get_events();
	for (i = 0; i < event_count; i++)
		if (events[i].type == EVENT_ACCEPT && events[i].accepted >= 0) {
			accepted = events[i].accepted;
			k_close(accepted);
		}
	closesocket(s);
	closesocket(s2);
	k_close(sock);
}

static void test_inspect(void)
{
	struct address addr, local;
	char id[16];		/* WSK_INSPECT_ID of the driver */
	int sock = listening_socket(WSK_FLAG_LISTEN_SOCKET, &addr, 1), accepted, size;
	const struct event *event;
	char buffer[100];
	LONG status;
	SOCKET s;

	/* accepted at once */
	get_events();
	clear();
	run(OP_ACCEPT, sock, 0);
	s = w_socket(family, SOCK_STREAM, &local);
	CHECK(!w_connect(s, &addr));
	status = wait_slot(0, 5000);
	accepted = msg->socket;
	CHECK(!status, "status %lx", status);
	get_events();
	event = find_event(EVENT_INSPECT);
	CHECK(event && same(&event->remote, &local) && same(&event->local, &addr));
	CHECK(!k_ioctl(accepted, SIO_WSK_QUERY_INSPECT_ID, NULL, 0, id, sizeof(id)));
	CHECK(k_ioctl(sock, SIO_WSK_QUERY_INSPECT_ID, NULL, 0, id, sizeof(id)) == S_INVALID_DEVICE_REQUEST);
	k_close(accepted);
	closesocket(s);

	/* not wanted */
	k_mode(sock, MODE_INSPECT_REJECT, 0);
	clear();
	run(OP_ACCEPT, sock, 0);
	s = w_socket(family, SOCK_STREAM, &local);
	if (!w_connect(s, &addr)) {
		size = recv(s, buffer, sizeof(buffer), 0);
		CHECK(size <= 0, "size %d", size);
	}
	closesocket(s);
	CHECK(wait_slot(0, 50) == S_PENDING);

	/* later */
	k_mode(sock, MODE_INSPECT_PEND, 0);
	s = w_socket(family, SOCK_STREAM, &local);
	CHECK(!w_connect(s, &addr));
	UNTIL(k_state(sock).inspect_events == 3);
	CHECK(wait_slot(0, 50) == S_PENDING);
	clear();
	msg->args[0] = WskInspectAccept;
	msg->flags = 5;		/* another number */
	status = finish_op(OP_INSPECT, sock);
	CHECK(status < 0, "status %lx", status);
	clear();
	msg->args[0] = WskInspectAccept;
	status = finish_op(OP_INSPECT, sock);
	CHECK(!status, "status %lx", status);
	status = wait_slot(0, 5000);
	accepted = msg->socket;
	CHECK(!status, "status %lx", status);
	k_close(accepted);
	closesocket(s);

	s = w_socket(family, SOCK_STREAM, &local);
	CHECK(!w_connect(s, &addr));
	UNTIL(k_state(sock).inspect_events == 4);
	clear();
	msg->args[0] = WskInspectReject;
	status = finish_op(OP_INSPECT, sock);
	CHECK(!status, "status %lx", status);
	size = recv(s, buffer, sizeof(buffer), 0);
	CHECK(size <= 0, "size %d", size);
	closesocket(s);
	k_close(sock);
}

static void test_options(void)
{
	struct tcp_keepalive keepalive = { 1, 5000, 1000 };
	struct linger linger = { 1, 7 };
	SOCKET s;
	int sock = connected_socket(&s, NULL), size;
	ULONGLONG backlog = 0;
	struct address own;
	LONG status;
	char byte;

	CHECK(k_get_int(sock, SOL_SOCKET, SO_TYPE) == SOCK_STREAM);
	CHECK(k_get_int(sock, SOL_SOCKET, SO_ERROR) == 0);
	CHECK(!k_get_int(sock, SOL_SOCKET, SO_KEEPALIVE));
	CHECK(!k_set_int(sock, SOL_SOCKET, SO_KEEPALIVE, 5));
	CHECK(k_get_int(sock, SOL_SOCKET, SO_KEEPALIVE) == 1);
	CHECK(!k_get_int(sock, IPPROTO_TCP, TCP_NODELAY));
	CHECK(!k_set(sock, IPPROTO_TCP, TCP_NODELAY, "\1", 1));
	CHECK(!k_get(sock, IPPROTO_TCP, TCP_NODELAY, &byte, 1, &size) && byte == 1 && size == 1);
	CHECK(!k_set(sock, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger)));
	memset(&linger, 0, sizeof(linger));
	CHECK(!k_get(sock, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger), NULL));
	CHECK(linger.l_onoff == 1 && linger.l_linger == 7, "%d %d", linger.l_onoff, linger.l_linger);
	CHECK(!k_ioctl(sock, SIO_KEEPALIVE_VALS, &keepalive, sizeof(keepalive), NULL, 0));
	CHECK(k_get_int(sock, IPPROTO_TCP, TCP_KEEPALIVE) == 5);
	status = k_ioctl(sock, SIO_WSK_QUERY_IDEAL_SEND_BACKLOG, NULL, 0, &backlog, driver_bits / 8);
	CHECK(!status && backlog > 1000, "status %lx, %llu", status, backlog);
	status = k_ioctl(sock, 0x12345678, NULL, 0, NULL, 0);
	CHECK(status < 0, "status %lx", status);
	status = k_set_int(sock, SOL_SOCKET, 0x7777, 1);
	CHECK(status < 0, "status %lx", status);
	status = k_get(sock, SOL_SOCKET, SO_KEEPALIVE, &size, 0, NULL);
	CHECK(status < 0, "status %lx", status);
	k_close(sock);
	closesocket(s);

	sock = datagram_socket(&own);
	CHECK(!k_set_int(sock, SOL_SOCKET, SO_RCVBUF, 300000));
	CHECK(k_get_int(sock, SOL_SOCKET, SO_RCVBUF) == 300000, "%d", k_get_int(sock, SOL_SOCKET, SO_RCVBUF));
	CHECK(!k_set_int(sock, SOL_SOCKET, SO_BROADCAST, 1));
	CHECK(!k_set_int(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1));
	if (family == AF_INET) {
		CHECK(!k_get_int(sock, IPPROTO_IP, IP_DONTFRAGMENT));
		CHECK(!k_set_int(sock, IPPROTO_IP, IP_DONTFRAGMENT, 1));
		CHECK(k_get_int(sock, IPPROTO_IP, IP_DONTFRAGMENT) == 1);
		CHECK(!k_set_int(sock, IPPROTO_IP, IP_TTL, 33));
		CHECK(k_get_int(sock, IPPROTO_IP, IP_TTL) == 33);
		CHECK(!k_set_int(sock, IPPROTO_IP, IP_ECN, 1));
	} else {
		CHECK(!k_set_int(sock, IPPROTO_IPV6, IPV6_UNICAST_HOPS, 33));
		CHECK(k_get_int(sock, IPPROTO_IPV6, IPV6_UNICAST_HOPS) == 33);
	}
	k_close(sock);

	if (family == AF_INET6) {
		/* only this family by default, but one can have both */
		sock = k_socket(WSK_FLAG_DATAGRAM_SOCKET, family);
		CHECK(k_get_int(sock, IPPROTO_IPV6, IPV6_V6ONLY) == 1);
		CHECK(!k_set_int(sock, IPPROTO_IPV6, IPV6_V6ONLY, 0));
		CHECK(!k_get_int(sock, IPPROTO_IPV6, IPV6_V6ONLY));
		k_close(sock);
	}
}

static LONG lookup(const WCHAR *name)
{
	clear();
	msg->size = (ULONG)wcslen(name) * sizeof(WCHAR);
	memcpy(msg->data, name, msg->size);
	return finish_op(OP_ADDRESS_INFO, -1);
}

static void test_names(void)
{
	struct address *addr = (struct address *)msg->data;
	LONG status;

	status = lookup(L"127.0.0.1");
	CHECK(!status && !msg->information, "status %lx", status);
	CHECK(msg->size && addr->family == AF_INET && addr->u.v4 == htonl(INADDR_LOOPBACK), "%s", show(addr));
	status = lookup(L"localhost");
	CHECK(!status && msg->size, "status %lx", status);
	status = lookup(L"nosuchhost.invalid");
	CHECK(status < 0, "status %lx", status);

	clear();
	msg->addr[0] = loopback(AF_INET, htons(80));
	msg->flags = NI_NUMERICHOST | NI_NUMERICSERV;
	status = finish_op(OP_NAME_INFO, -1);
	CHECK(!status, "status %lx", status);
	CHECK(!wcscmp((WCHAR *)msg->data, L"127.0.0.1") && msg->args[0] == 18, "%ls, %lu", (WCHAR *)msg->data, msg->args[0]);
	CHECK(!wcscmp((WCHAR *)(msg->data + 256), L"80") && msg->args[1] == 4, "%ls, %lu", (WCHAR *)(msg->data + 256),
	      msg->args[1]);
}

static void test_ip_helper(void)
{
	MIB_IF_TABLE2 *table;
	const struct event *event;
	MIB_IPINTERFACE_ROW row;
	ULONG index, metric;
	DWORD err;
	LONG status;
	int i;

	CHECK(!GetIfTable2(&table));
	clear();
	status = run(OP_IF_TABLE, -1, -1);
	CHECK(!status && msg->args[0] == table->NumEntries, "status %lx, %lu, %lu interfaces", status, msg->args[0],
	      table->NumEntries);
	CHECK(!msg->args[2] && msg->args[1] > 0, "status %lx, %lu routes", msg->args[2], msg->args[1]);
	CHECK((LONG)msg->args[3] < 0, "status %lx", msg->args[3]);
	for (i = 0; i < (int)table->NumEntries; i++) {
		clear();
		msg->args[0] = table->Table[i].InterfaceIndex;
		status = run(OP_IF_ENTRY, -1, -1);
		CHECK(!status && msg->args[1] == table->Table[i].Mtu && msg->args[3] == table->Table[i].Type,
		      "status %lx, mtu %lu, type %lu", status, msg->args[1], msg->args[3]);
	}
	clear();
	msg->args[0] = 99999;
	status = run(OP_IF_ENTRY, -1, -1);
	CHECK(status == S_NOT_FOUND || status == (LONG)0xc0000034 || status == (LONG)0xc000000f, "status %lx", status);

	clear();
	msg->addr[0] = loopback(AF_INET, 0);
	status = run(OP_BEST_ROUTE, -1, -1);
	index = msg->args[0];
	CHECK(!status && msg->addr[1].u.v4 == htonl(INADDR_LOOPBACK), "status %lx, %s", status, show(&msg->addr[1]));

	/* notifications: the first one comes at once */
	get_events();
	clear();
	msg->args[0] = 1;
	CHECK(!run(OP_NOTIFY, -1, -1));
	get_events();
	event = find_event(EVENT_CHANGE);
	CHECK(event_count == 1 && event && event->flags == MibInitialNotification && !event->size);
	memset(&row, 0, sizeof(row));
	row.Family = AF_INET;
	row.InterfaceIndex = index;
	err = GetIpInterfaceEntry(&row);
	CHECK(!err, "error %lu", err);
	metric = row.Metric;
	row.SitePrefixLength = 0;
	row.UseAutomaticMetric = FALSE;
	row.Metric = metric + 7;
	if (!err && !SetIpInterfaceEntry(&row)) {
		for (i = 0; i < 100 && !(event = find_event(EVENT_CHANGE)); i++) {
			Sleep(20);
			get_events();
		}
		if (event)
			CHECK(event->flags == MibParameterNotification && event->ifindex == index && event->size == 1);
		row.Metric = metric;
		SetIpInterfaceEntry(&row);
	}
	clear();
	CHECK(!run(OP_NOTIFY, -1, -1));
	CHECK((LONG)msg->args[1] < 0, "status %lx", msg->args[1]);
	FreeMibTable(table);
}

/* What the driver leaves open is closed by nobody: it has to do so before it can be unloaded. */
static void test_leftovers(void)
{
	struct address own;
	int i, used = 0;

	for (i = 0; i < 20; i++) {
		int sock = k_socket(i % 2 ? WSK_FLAG_DATAGRAM_SOCKET : WSK_FLAG_LISTEN_SOCKET, AF_INET);

		CHECK(!k_bind(sock, loopback(AF_INET, 0)));
		own = k_local(sock, i % 2 ? WSK_FLAG_DATAGRAM_SOCKET : WSK_FLAG_LISTEN_SOCKET);
		used = max(used, sock);
		k_close(sock);
	}
	CHECK(used == 0, "socket %d is still in use", used);
	(void)own;
}

/*
 * measurements
 */

static volatile LONG stop_echo;

static DWORD WINAPI sink_thread(void *arg)
{
	static char buffer[1 << 20];
	SOCKET s = (SOCKET)arg;
	int size;
	double total = 0;

	while ((size = recv(s, buffer, sizeof(buffer), 0)) > 0)
		total += size;
	return (DWORD)(total / 1e6);
}

static void bench(void)
{
	static UCHAR data[MAX_DATA];
	struct address own, peer;
	double start, time;
	HANDLE thread;
	int sock, i, count, value = 4 << 20;
	SOCKET s;
	LONG status = 0;

	family = AF_INET;
	fill(data, sizeof(data), 0);

	/* from the driver: 100 datagrams with each call */
	s = w_socket(AF_INET, SOCK_DGRAM, &peer);
	setsockopt(s, SOL_SOCKET, SO_RCVBUF, (char *)&value, sizeof(value));
	sock = datagram_socket(&own);
	start = seconds();
	for (count = 0; seconds() - start < 2; count++) {
		clear();
		msg->addr[0] = peer;
		msg->addr[1].family = AF_INET;
		msg->args[2] = 1400;
		msg->args[3] = 100;
		msg->size = 140000;
		status |= finish_op(OP_SEND_MESSAGES, sock);
	}
	time = seconds() - start;
	printf("datagrams sent by the driver: %.0f/s, %.0f MB/s, status %lx\n", count * 100 / time, count * 0.14 / time, status);
	start = seconds();
	for (count = 0; seconds() - start < 2; count++)
		send_to(sock, data, 1400, &peer, NULL, 0);
	time = seconds() - start;
	printf("one at a time: %.0f/s\n", count / time);

	/* to the driver */
	CHECK(!k_events(sock, WSK_EVENT_RECEIVE_FROM));
	start = seconds();
	for (count = 0; seconds() - start < 2; count++)
		w_send_to(s, data, 1400, &own);
	time = seconds() - start;
	Sleep(100);
	printf("datagrams sent by the program: %.0f/s, %.1f%% arrive with %lu events\n", count / time,
	       k_state(sock).datagrams * 100.0 / count, k_state(sock).receive_events);
	k_close(sock);
	closesocket(s);

	/* a stream */
	sock = connected_socket(&s, NULL);
	thread = CreateThread(NULL, 0, sink_thread, (void *)s, 0, NULL);
	start = seconds();
	for (count = 0; seconds() - start < 2; count++) {
		clear();
		msg->args[0] = 1;
		msg->size = MAX_DATA;
		finish_op(OP_SEND, sock);
	}
	time = seconds() - start;
	printf("stream from the driver: %.0f MB/s\n", count * (double)MAX_DATA / 1e6 / time);
	k_disconnect(sock, 0, NULL, 0);
	WaitForSingleObject(thread, 10000);
	CloseHandle(thread);
	CHECK(!k_events(sock, WSK_EVENT_RECEIVE));
	start = seconds();
	for (i = 0; seconds() - start < 2; i++)
		send(s, (char *)data, sizeof(data), 0);
	time = seconds() - start;
	printf("stream to the driver: %.0f MB/s\n", i * (double)sizeof(data) / 1e6 / time);
	closesocket(s);
	k_close(sock);
	fflush(stdout);
}

static int has_ipv6(void)
{
	SOCKET s = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 addr = { AF_INET6 };
	int ret;

	addr.sin6_addr.s6_addr[15] = 1;
	ret = s != INVALID_SOCKET && !bind(s, (struct sockaddr *)&addr, sizeof(addr));
	closesocket(s);
	return ret;
}

int main(int argc, char **argv)
{
	WSADATA data;

	driver_bits = argc > 1 ? atoi(argv[1]) : sizeof(void *) * 8;
	msg = malloc(MESSAGE_SIZE(MAX_DATA + 256));
	WSAStartup(0x202, &data);
	if (!start_driver(driver_bits))
		return finish("wsk");
	if (argc > 2) {
		bench();
	} else {
		RUN(test_provider);
		for (family = AF_INET; ; family = AF_INET6) {
			RUN(test_datagrams);
			RUN(test_control);
			RUN(test_messages);
			RUN(test_datagram_events);
			RUN(test_static_events);
			RUN(test_destinations);
			RUN(test_connect);
			RUN(test_connect_cancel);
			RUN(test_stream);
			RUN(test_disconnect);
			RUN(test_stream_events);
			RUN(test_listen);
			RUN(test_inspect);
			RUN(test_options);
			if (family == AF_INET6 || !has_ipv6())
				break;
			printf("the same with IPv6\n");
		}
		RUN(test_names);
		RUN(test_ip_helper);
		RUN(test_leftovers);
	}
	stop_driver();
	return finish("wsk");
}
