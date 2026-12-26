// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Local message ports (ALPC): connecting, requests and answers, messages
 * without an answer, handles and views that go with a message, completion
 * ports, and what happens when one side goes away.  The client is a thread, a
 * process, and a process with the other word size.
 */
#include "wintest.h"
#include <sddl.h>

#define ST(x) ((NTSTATUS)(x))
#define OK ST(0)
#define TIMEOUT_ ST(0x102)
#define PENDING_ ST(0x103)
#define BUFFER_TOO_SMALL ST(0xc0000023)
#define NAME_NOT_FOUND ST(0xc0000034)
#define NAME_COLLISION ST(0xc0000035)
#define PORT_DISCONNECTED ST(0xc0000037)
#define PORT_REFUSED ST(0xc0000041)
#define SID_MISMATCH ST(0xc00002a0)
#define MESSAGE_TOO_LONG ST(0xc000002f)
#define UNSUCCESSFUL ST(0xc0000001)

#define TYPE_REQUEST 1
#define TYPE_REPLY 2
#define TYPE_DATAGRAM 3
#define TYPE_CLOSED 5
#define TYPE_CONNECT 10
#define TYPE_CONNECT_REPLY 11
#define NEEDS_REPLY 0x2000

#define RELEASE_MESSAGE 0x10000
#define SYNC_REQUEST 0x20000

#define ATTR_HANDLE 0x10000000u
#define ATTR_CONTEXT 0x20000000u
#define ATTR_VIEW 0x40000000u
#define ATTR_SECURITY 0x80000000u
#define ATTRS (ATTR_HANDLE | ATTR_CONTEXT | ATTR_VIEW)

/* the header is the same for 32-bit programs on 64-bit Windows */
struct message {
	SHORT data_len, total_len, type, info_offset;
	ULONGLONG pid, tid;
	ULONG id, pad;
	ULONG callback_id, pad2;
	char data[472];
};

struct port_attr {
	ULONG flags;
	SECURITY_QUALITY_OF_SERVICE qos;
	SIZE_T max_len, bandwidth, pool, section, view, total;
	ULONG types;
#ifdef _WIN64
	ULONG reserved;
#endif
};

struct attrs {
	ULONG allocated, valid;
	char data[248];
};

struct context_attr {
	void *port, *message;
	ULONG sequence, id, callback_id;
};

struct handle_attr {
	ULONG flags;
	HANDLE handle;
	ULONG type, access;
};

struct view_attr {
	ULONG flags;
	HANDLE section;
	void *base;
	SIZE_T size;
};

struct assoc {
	void *key;
	HANDLE port;
};

struct basic {
	ULONG flags, sequence;
	void *context;
};

#define FUNCS \
	X(NTSTATUS, NtAlpcCreatePort, (HANDLE *, OBJECT_ATTRIBUTES *, struct port_attr *)) \
	X(NTSTATUS, NtAlpcConnectPort, (HANDLE *, UNICODE_STRING *, OBJECT_ATTRIBUTES *, struct port_attr *, \
		ULONG, SID *, struct message *, SIZE_T *, struct attrs *, struct attrs *, LARGE_INTEGER *)) \
	X(NTSTATUS, NtAlpcAcceptConnectPort, (HANDLE *, HANDLE, ULONG, OBJECT_ATTRIBUTES *, struct port_attr *, \
		void *, struct message *, struct attrs *, BOOLEAN)) \
	X(NTSTATUS, NtAlpcSendWaitReceivePort, (HANDLE, ULONG, struct message *, struct attrs *, struct message *, \
		SIZE_T *, struct attrs *, LARGE_INTEGER *)) \
	X(NTSTATUS, NtAlpcDisconnectPort, (HANDLE, ULONG)) \
	X(NTSTATUS, NtAlpcCancelMessage, (HANDLE, ULONG, struct context_attr *)) \
	X(NTSTATUS, NtAlpcSetInformation, (HANDLE, ULONG, void *, ULONG)) \
	X(NTSTATUS, NtAlpcQueryInformation, (HANDLE, ULONG, void *, ULONG, ULONG *)) \
	X(NTSTATUS, NtAlpcOpenSenderProcess, (HANDLE *, HANDLE, struct message *, ULONG, ACCESS_MASK, OBJECT_ATTRIBUTES *)) \
	X(NTSTATUS, NtAlpcOpenSenderThread, (HANDLE *, HANDLE, struct message *, ULONG, ACCESS_MASK, OBJECT_ATTRIBUTES *)) \
	X(NTSTATUS, NtAlpcImpersonateClientOfPort, (HANDLE, struct message *, void *)) \
	X(NTSTATUS, NtAlpcCreatePortSection, (HANDLE, ULONG, HANDLE, SIZE_T, HANDLE *, SIZE_T *)) \
	X(NTSTATUS, NtAlpcDeletePortSection, (HANDLE, ULONG, HANDLE)) \
	X(NTSTATUS, NtAlpcCreateSectionView, (HANDLE, ULONG, struct view_attr *)) \
	X(NTSTATUS, NtAlpcDeleteSectionView, (HANDLE, ULONG, void *)) \
	X(NTSTATUS, AlpcInitializeMessageAttribute, (ULONG, struct attrs *, SIZE_T, SIZE_T *)) \
	X(void *, AlpcGetMessageAttribute, (struct attrs *, ULONG)) \
	X(ULONG, AlpcMaxAllowedMessageLength, (void)) \
	X(NTSTATUS, NtClose, (HANDLE)) \
	X(void, RtlInitUnicodeString, (UNICODE_STRING *, const WCHAR *))
#define X(ret, name, args) static ret (WINAPI *p##name) args;
FUNCS
#undef X

static WCHAR port_name[64];
static const BOOL is_64 = sizeof(void *) == 8;

static LARGE_INTEGER *ms(LARGE_INTEGER *t, int n)
{
	t->QuadPart = n * -10000ll;
	return t;
}

static struct message *fill(struct message *msg, const char *text)
{
	memset(msg, 0, sizeof(*msg));
	if (text)
		strcpy(msg->data, text);
	msg->data_len = text ? strlen(text) + 1 : 0;
	msg->total_len = 40 + msg->data_len;
	return msg;
}

/* the answer to a message is a message with the same id */
static struct message *answer(struct message *msg, const struct message *to, const char *text)
{
	fill(msg, text);
	msg->id = to->id;
	return msg;
}

static struct attrs *init_attrs(struct attrs *a, ULONG flags)
{
	SIZE_T need = 0;

	memset(a, 0, sizeof(*a));
	CHECK(pAlpcInitializeMessageAttribute(flags, a, sizeof(*a), &need) == OK);
	return a;
}

static NTSTATUS create(HANDLE *port, const WCHAR *name, SIZE_T max_len)
{
	struct port_attr attr = { 0 };
	OBJECT_ATTRIBUTES oa;
	UNICODE_STRING str;

	pRtlInitUnicodeString(&str, name);
	InitializeObjectAttributes(&oa, &str, OBJ_CASE_INSENSITIVE, 0, NULL);
	attr.flags = 0x10000 | 0x80000;	/* impersonation, handles */
	attr.qos.Length = sizeof(attr.qos);
	attr.qos.ImpersonationLevel = SecurityImpersonation;
	attr.max_len = max_len;
	attr.types = 0xffd;
	return pNtAlpcCreatePort(port, &oa, &attr);
}

static NTSTATUS connect_to(HANDLE *port, const WCHAR *name, ULONG flags, SID *sid, struct message *msg,
			SIZE_T *len, struct attrs *in, struct attrs *out, LARGE_INTEGER *timeout)
{
	struct port_attr attr = { 0 };
	UNICODE_STRING str;

	pRtlInitUnicodeString(&str, name);
	attr.flags = 0x10000 | 0x80000;
	attr.qos.Length = sizeof(attr.qos);
	attr.qos.ImpersonationLevel = SecurityImpersonation;
	attr.max_len = sizeof(struct message);
	attr.types = 0xffd;
	return pNtAlpcConnectPort(port, &str, NULL, &attr, flags, sid, msg, len, in, out, timeout);
}

static NTSTATUS receive(HANDLE port, struct message *msg, struct attrs *a, int timeout)
{
	SIZE_T len = sizeof(*msg);
	LARGE_INTEGER t;

	memset(msg, 0xcc, sizeof(*msg));
	return pNtAlpcSendWaitReceivePort(port, 0, NULL, NULL, msg, &len, a, ms(&t, timeout));
}

static NTSTATUS request(HANDLE port, const char *text, struct attrs *in, struct message *reply, struct attrs *out)
{
	struct message msg;
	SIZE_T len = sizeof(*reply);

	memset(reply, 0xcc, sizeof(*reply));
	return pNtAlpcSendWaitReceivePort(port, SYNC_REQUEST, fill(&msg, text), in, reply, &len, out, NULL);
}

static void test_attributes(void)
{
	static const struct { ULONG flags, size32, size64; } sizes[] = {
		{ 0, 8, 8 }, { ATTR_SECURITY, 20, 32 }, { ATTR_VIEW, 24, 40 }, { ATTR_CONTEXT, 28, 40 },
		{ ATTR_HANDLE, 24, 32 }, { 0x08000000, 32, 32 }, { 0x04000000, 12, 16 }, { 0x02000000, 16, 16 },
	};
	struct attrs a;
	SIZE_T need;
	int i;

	for (i = 0; i < ARRAYSIZE(sizes); i++) {
		ULONG want = is_64 ? sizes[i].size64 : sizes[i].size32;

		need = 0;
		CHECK(pAlpcInitializeMessageAttribute(sizes[i].flags, NULL, 0, &need) == BUFFER_TOO_SMALL);
		CHECK(need == want, "%lx: %lu, not %lu", sizes[i].flags, (ULONG)need, want);
	}
	init_attrs(&a, ATTRS);
	CHECK(a.allocated == ATTRS && !a.valid);
	CHECK(pAlpcGetMessageAttribute(&a, ATTR_VIEW) == a.data);
	CHECK(pAlpcGetMessageAttribute(&a, ATTR_CONTEXT) == a.data + (is_64 ? 32 : 16));
	CHECK(pAlpcGetMessageAttribute(&a, ATTR_HANDLE) == a.data + (is_64 ? 64 : 36));
	CHECK(!pAlpcGetMessageAttribute(&a, ATTR_SECURITY));
	CHECK(pAlpcMaxAllowedMessageLength() == 0xffef);
}

static void test_create(void)
{
	HANDLE port, other;
	struct message msg;
	struct attrs a;
	NTSTATUS status;
	DWORD start;

	status = create(&port, L"\\RPC Control\\lsw-test-create", 0x1000);
	CHECK(status == OK, "%lx", status);
	CHECK(create(&other, L"\\RPC Control\\lsw-test-create", 0x1000) == NAME_COLLISION);
	CHECK(create(&other, L"\\BaseNamedObjects\\lsw-test-create", 0x20000) == ST(0xc000000d));
	start = GetTickCount();
	CHECK(receive(port, &msg, NULL, 50) == TIMEOUT_);
	CHECK(GetTickCount() - start >= 30);
	CHECK(receive(port, &msg, NULL, 0) == TIMEOUT_);
	CHECK(WaitForSingleObject(port, 0) == WAIT_TIMEOUT);
	/* what a server sends to its connection port arrives there */
	status = pNtAlpcSendWaitReceivePort(port, RELEASE_MESSAGE, fill(&msg, "wake up"), NULL, NULL, NULL, NULL, NULL);
	CHECK(status == OK, "%lx", status);
	CHECK(WaitForSingleObject(port, 0) == WAIT_OBJECT_0);
	status = receive(port, &msg, init_attrs(&a, ATTRS), 0);
	CHECK(status == OK && !strcmp(msg.data, "wake up"), "%lx", status);
	CHECK((USHORT)msg.type == TYPE_DATAGRAM, "%x", msg.type);
	CHECK(a.valid == ATTR_CONTEXT && !*(void **)pAlpcGetMessageAttribute(&a, ATTR_CONTEXT));
	/* this one is still there when the port goes away */
	status = pNtAlpcSendWaitReceivePort(port, 0, fill(&msg, "wake up"), NULL, NULL, NULL, NULL, NULL);
	CHECK(status == OK, "%lx", status);
	CHECK(pNtClose(port) == OK);
	CHECK(connect_to(&port, L"\\RPC Control\\lsw-test-create", SYNC_REQUEST, NULL, NULL, NULL, NULL, NULL, NULL)
	      == NAME_NOT_FOUND);
	/* the name is free again */
	CHECK(create(&port, L"\\RPC Control\\lsw-test-create", 0x1000) == OK);
	CHECK(pNtClose(port) == OK);
	/* a port without a name */
	{
		OBJECT_ATTRIBUTES oa;

		InitializeObjectAttributes(&oa, NULL, 0, 0, NULL);
		CHECK(pNtAlpcCreatePort(&port, &oa, NULL) == OK);
		CHECK(pNtClose(port) == OK);
	}
}

/* the owner of a waitable port waits for the port itself; asking an empty one for a message never blocks */
static void test_waitable(void)
{
	struct port_attr attr = { 0 };
	OBJECT_ATTRIBUTES oa;
	struct message msg;
	HANDLE port;
	int i;

	InitializeObjectAttributes(&oa, NULL, 0, 0, NULL);
	attr.flags = 0x10000 | 0x20000 | 0x40000;
	attr.qos.Length = sizeof(attr.qos);
	attr.max_len = 0x1000;
	CHECK(pNtAlpcCreatePort(&port, &oa, &attr) == OK);
	CHECK(WaitForSingleObject(port, 0) == WAIT_TIMEOUT);
	CHECK(receive(port, &msg, NULL, 1000) == UNSUCCESSFUL);
	for (i = 0; i < 2; i++)
		CHECK(pNtAlpcSendWaitReceivePort(port, RELEASE_MESSAGE, fill(&msg, "wake up"), NULL, NULL, NULL, NULL, NULL)
		      == OK);
	for (i = 0; i < 2; i++) {
		CHECK(WaitForSingleObject(port, 1000) == WAIT_OBJECT_0);
		CHECK(receive(port, &msg, NULL, 1000) == OK && !strcmp(msg.data, "wake up"));
	}
	CHECK(WaitForSingleObject(port, 0) == WAIT_TIMEOUT);
	CHECK(receive(port, &msg, NULL, 1000) == UNSUCCESSFUL);
	CHECK(pNtClose(port) == OK);
}

/* what the client does; the server is run_server */
static int client(DWORD server_pid)
{
	struct message msg, reply;
	struct attrs in, out;
	struct context_attr *ctx;
	struct handle_attr *h;
	struct view_attr *v;
	HANDLE port, port2, event, ev2, section;
	SIZE_T len, size;
	NTSTATUS status;
	LARGE_INTEGER t;
	ULONG first_id;
	void *base;
	int i;

	/* refused */
	port = (HANDLE)0xdead;
	status = connect_to(&port, port_name, SYNC_REQUEST, NULL, fill(&msg, "refuse me"), NULL, NULL, NULL, NULL);
	CHECK(status == PORT_REFUSED, "%lx", status);
	CHECK(!port);

	/* the wrong kind of server */
	{
		PSID sid;

		ConvertStringSidToSidW(L"S-1-5-21-1-2-3-4", &sid);
		status = connect_to(&port, port_name, SYNC_REQUEST, sid, fill(&msg, "x"), NULL, NULL, NULL, NULL);
		CHECK(status == SID_MISMATCH, "%lx", status);
		LocalFree(sid);
	}

	/* nobody answers in time */
	status = connect_to(&port, port_name, SYNC_REQUEST, NULL, fill(&msg, "ignore me"), NULL, NULL, NULL, ms(&t, 50));
	CHECK(status == TIMEOUT_, "%lx", status);
	CHECK(!port);

	/* accepted */
	fill(&msg, "hello");
	msg.id = 77;
	len = sizeof(msg);
	status = connect_to(&port, port_name, SYNC_REQUEST, NULL, &msg, &len, NULL, init_attrs(&out, ATTRS), NULL);
	CHECK(status == OK, "%lx", status);
	CHECK((msg.type & 0xff) == TYPE_CONNECT_REPLY, "%x", msg.type);
	CHECK(!strcmp(msg.data, "welcome") && msg.data_len == 8 && msg.total_len == 48, "%d %d", msg.data_len, msg.total_len);
	CHECK(len == 48, "%lu", (ULONG)len);
	CHECK(msg.pid == server_pid);

	/* request and answer */
	status = request(port, "echo one", NULL, &reply, init_attrs(&out, ATTRS));
	CHECK(status == OK, "%lx", status);
	CHECK((reply.type & 0xff) == TYPE_REPLY, "%x", reply.type);
	CHECK(!strcmp(reply.data, "echo one!"), "%.20s", reply.data);
	CHECK(!(out.valid & (ATTR_HANDLE | ATTR_VIEW)), "%lx", out.valid);
	first_id = reply.id;
	for (i = 0; i < 200; i++) {
		char text[32];

		sprintf(text, "echo %d", i);
		status = request(port, text, NULL, &reply, NULL);
		strcat(text, "!");
		if (status || strcmp(reply.data, text) || reply.id == first_id)
			break;
	}
	CHECK(i == 200, "%d %lx", i, status);

	/* the answer doesn't fit */
	len = 44;
	memset(&reply, 0xcc, sizeof(reply));
	status = pNtAlpcSendWaitReceivePort(port, SYNC_REQUEST, fill(&msg, "echo long answer"), NULL, &reply, &len, NULL, NULL);
	CHECK(status == BUFFER_TOO_SMALL, "%lx", status);
	CHECK(len == 40 + 18, "%lu", (ULONG)len);
	/* more than the server allows */
	fill(&msg, "x");
	msg.data_len = sizeof(msg.data);
	msg.total_len = sizeof(msg);
	status = pNtAlpcSendWaitReceivePort(port, 0, &msg, NULL, NULL, NULL, NULL, NULL);
	CHECK(status == OK, "%lx", status);
	{
		static struct { struct message m; char more[600]; } big;

		big.m.data_len = sizeof(big) - 40;
		big.m.total_len = sizeof(big);
		status = pNtAlpcSendWaitReceivePort(port, 0, &big.m, NULL, NULL, NULL, NULL, NULL);
		CHECK(status == MESSAGE_TOO_LONG, "%lx", status);
	}
	/* no answer in time */
	len = sizeof(reply);
	status = pNtAlpcSendWaitReceivePort(port, SYNC_REQUEST, fill(&msg, "slow"), NULL, &reply, &len, NULL, ms(&t, 50));
	CHECK(status == TIMEOUT_, "%lx", status);

	/* the server knows about the client, and gets contexts back */
	status = request(port, "who", NULL, &reply, NULL);
	CHECK(status == OK, "%lx", status);
	{
		DWORD pid, tid;

		CHECK(sscanf(reply.data, "%lu %lu", &pid, &tid) == 2);
		CHECK(pid == GetCurrentProcessId() && tid == GetCurrentThreadId());
	}
	init_attrs(&in, ATTR_CONTEXT);
	ctx = pAlpcGetMessageAttribute(&in, ATTR_CONTEXT);
	ctx->message = (void *)0x12345678;
	in.valid = ATTR_CONTEXT;
	status = request(port, "echo context", &in, &reply, init_attrs(&out, ATTR_CONTEXT));
	CHECK(status == OK, "%lx", status);
	CHECK(ctx->id == reply.id, "%lx %lx", ctx->id, reply.id);
	CHECK(out.valid == ATTR_CONTEXT);
	ctx = pAlpcGetMessageAttribute(&out, ATTR_CONTEXT);
	CHECK(ctx->message == (void *)0x12345678 && ctx->id == reply.id, "%p", ctx->message);

	/* messages without an answer arrive in order; the server's too */
	for (i = 0; i < 10; i++) {
		char text[32];

		sprintf(text, "count %d", i);
		status = pNtAlpcSendWaitReceivePort(port, RELEASE_MESSAGE, fill(&msg, text), NULL, NULL, NULL, NULL, NULL);
		CHECK(status == OK, "%lx", status);
	}
	status = request(port, "counted", NULL, &reply, NULL);
	CHECK(status == OK && !strcmp(reply.data, "10"), "%lx %.20s", status, reply.data);
	CHECK(WaitForSingleObject(port, 0) == WAIT_TIMEOUT);
	status = request(port, "send 3", NULL, &reply, NULL);
	CHECK(status == OK, "%lx", status);
	CHECK(WaitForSingleObject(port, 0) == WAIT_OBJECT_0);
	for (i = 0; i < 3; i++) {
		status = receive(port, &msg, NULL, 0);
		CHECK(status == OK && msg.data[0] == 'a' + i, "%lx %.10s", status, msg.data);
		CHECK((msg.type & 0xff) == TYPE_DATAGRAM, "%x", msg.type);
	}
	CHECK(receive(port, &msg, NULL, 0) == TIMEOUT_);
	CHECK(WaitForSingleObject(port, 0) == WAIT_TIMEOUT);

	/* a message that is answered later, while the client does something else */
	status = pNtAlpcSendWaitReceivePort(port, 0, fill(&msg, "echo later"), NULL, NULL, NULL, NULL, NULL);
	CHECK(status == OK, "%lx", status);
	status = receive(port, &msg, NULL, 10000);
	CHECK(status == OK && !strcmp(msg.data, "echo later!"), "%lx %.20s", status, msg.data);
	CHECK((msg.type & 0xff) == TYPE_REPLY, "%x", msg.type);

	/* the server calls back while it handles a request */
	status = request(port, "call me", NULL, &reply, NULL);
	CHECK(status == OK && !strcmp(reply.data, "question") && (reply.type & 0xff) == TYPE_REQUEST,
	      "%lx %x %.20s", status, reply.type, reply.data);
	if (!status) {
		answer(&msg, &reply, "42");
		len = sizeof(reply);
		status = pNtAlpcSendWaitReceivePort(port, SYNC_REQUEST, &msg, NULL, &reply, &len, NULL, NULL);
		CHECK(status == OK && !strcmp(reply.data, "thanks for 42"), "%lx %.20s", status, reply.data);
	}

	/* handles, both ways */
	event = CreateEventW(NULL, FALSE, FALSE, NULL);
	init_attrs(&in, ATTR_HANDLE);
	h = pAlpcGetMessageAttribute(&in, ATTR_HANDLE);
	h->flags = 0x10000;	/* same access */
	h->handle = event;
	h->type = 0x10;
	in.valid = ATTR_HANDLE;
	status = request(port, "signal", &in, &reply, init_attrs(&out, ATTR_HANDLE));
	CHECK(status == OK, "%lx", status);
	CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
	CHECK(out.valid == ATTR_HANDLE, "%lx", out.valid);
	h = pAlpcGetMessageAttribute(&out, ATTR_HANDLE);
	ev2 = h->handle;
	CHECK(ev2 && ev2 != event && h->type == 0x10, "%p %lx", ev2, h->type);
	CHECK(WaitForSingleObject(ev2, 0) == WAIT_TIMEOUT);
	CHECK(SetEvent(ev2));
	CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
	CloseHandle(ev2);
	CloseHandle(event);
	h = pAlpcGetMessageAttribute(&in, ATTR_HANDLE);
	h->handle = (HANDLE)0xabcd0;
	status = request(port, "signal", &in, &reply, NULL);
	CHECK(status == ST(0xc0000008), "%lx", status);
	/* there is an attribute, but no handle */
	h->handle = NULL;
	status = request(port, "echo nothing", &in, &reply, NULL);
	CHECK(status == OK, "%lx", status);

	/* data in shared memory */
	size = 0;
	status = pNtAlpcCreatePortSection(port, 0, NULL, 0x20000, &section, &size);
	CHECK(status == OK && size == 0x20000, "%lx %lx", status, (ULONG)size);
	init_attrs(&in, ATTR_VIEW);
	v = pAlpcGetMessageAttribute(&in, ATTR_VIEW);
	v->section = section;
	v->size = 0x3000;
	status = pNtAlpcCreateSectionView(port, 0, v);
	CHECK(status == OK && v->base && v->size == 0x3000, "%lx %p %lx", status, v->base, (ULONG)v->size);
	if (!status) {
		base = v->base;
		strcpy((char *)base + 0x2f00, "from the client");
		in.valid = ATTR_VIEW;
		status = request(port, "view", &in, &reply, NULL);
		CHECK(status == OK && !strcmp(reply.data, "from the client"), "%lx %.20s", status, reply.data);
		CHECK(!strcmp((char *)base + 0x2f00, "from the server"), "%.20s", (char *)base + 0x2f00);
		v->base = (char *)base + 0x10000;
		status = request(port, "view", &in, &reply, NULL);
		CHECK(status == ST(0xc000000d), "%lx", status);
		status = pNtAlpcDeleteSectionView(port, 0, base);
		CHECK(status == OK, "%lx", status);
		CHECK(IsBadReadPtr(base, 1));
	}
	status = pNtAlpcDeletePortSection(port, 0, section);
	CHECK(status == OK, "%lx", status);
	CHECK(pNtAlpcDeletePortSection(port, 0, section) == ST(0xc0000008));

	/* a second connection at the same time; the server ends this one */
	len = sizeof(msg);
	status = connect_to(&port2, port_name, SYNC_REQUEST, NULL, fill(&msg, "hello"), &len, NULL, NULL, NULL);
	CHECK(status == OK, "%lx", status);
	status = request(port2, "echo two", NULL, &reply, NULL);
	CHECK(status == OK && !strcmp(reply.data, "echo two!"), "%lx", status);
	status = request(port2, "disconnect", NULL, &reply, NULL);
	CHECK(status == PORT_DISCONNECTED, "%lx", status);
	CHECK(WaitForSingleObject(port2, 0) == WAIT_OBJECT_0);
	CHECK(receive(port2, &msg, NULL, 0) == PORT_DISCONNECTED);
	CHECK(request(port2, "echo", NULL, &reply, NULL) == PORT_DISCONNECTED);
	CHECK(pNtClose(port2) == OK);
	CHECK(request(port, "echo again", NULL, &reply, NULL) == OK);

	/* connecting without waiting: the answer is a message */
	status = connect_to(&port2, port_name, 0, NULL, fill(&msg, "hello"), NULL, NULL, NULL, NULL);
	CHECK(status == OK && port2, "%lx", status);
	status = receive(port2, &msg, NULL, 10000);
	CHECK(status == OK && (msg.type & 0xff) == TYPE_CONNECT_REPLY && !strcmp(msg.data, "welcome"),
	      "%lx %x", status, msg.type);
	CHECK(request(port2, "echo two", NULL, &reply, NULL) == OK);
	CHECK(pNtAlpcDisconnectPort(port2, 0) == OK);
	CHECK(request(port2, "echo", NULL, &reply, NULL) == PORT_DISCONNECTED);
	CHECK(pNtClose(port2) == OK);

	status = request(port, "end", NULL, &reply, NULL);
	CHECK(status == OK, "%lx", status);
	if (GetCurrentProcessId() == server_pid)
		CHECK(pNtClose(port) == OK);	/* or the end of the process does it */
	return failures;
}

static DWORD WINAPI client_thread(void *arg)
{
	client(GetCurrentProcessId());
	return 0;
}

struct connection {
	HANDLE port;
	int count, closed, open;
	ULONG client_pid;
};

/* waits for messages directly, or for packets of a completion port */
static void run_server(HANDLE who, DWORD client_pid, int use_completion)
{
	static int ids;
	struct connection conns[4] = { { 0 } }, *c;
	struct message msg, reply, back;
	struct attrs in, out;
	struct context_attr *ctx;
	struct handle_attr *h;
	struct view_attr *v;
	int n = 0, closed = 0, ended = 0, done, refused = 0, ignored = 0;
	ULONG slow_id = 0, code = 1, sequence = 0;
	HANDLE port, comp = NULL, p;
	NTSTATUS status;
	SIZE_T len;

	status = create(&port, port_name, sizeof(struct message));
	CHECK(status == OK, "%lx", status);
	if (use_completion) {
		struct assoc assoc;

		comp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
		assoc.key = (void *)0x4321;
		assoc.port = comp;
		status = pNtAlpcSetInformation(port, 2, &assoc, sizeof(assoc));
		CHECK(status == OK, "%lx", status);
	}
	ResumeThread(who);
	while (!ended || closed < 3) {
		if (use_completion) {
			OVERLAPPED *ov;
			ULONG_PTR key;
			DWORD bytes;

			if (!GetQueuedCompletionStatus(comp, &bytes, &key, &ov, 60000)) {
				CHECK(0, "no packet, %lu", GetLastError());
				break;
			}
			CHECK(key == 0x4321);
			status = receive(port, &msg, init_attrs(&in, ATTRS), 0);
			if (status == TIMEOUT_)
				continue;	/* the client didn't wait for its connection */
		} else {
			status = receive(port, &msg, init_attrs(&in, ATTRS), 60000);
		}
		CHECK(status == OK, "%lx", status);
		if (status)
			break;
		CHECK(in.valid & ATTR_CONTEXT);
		CHECK(msg.pid == client_pid);
		CHECK(msg.total_len == msg.data_len + 40);
		ctx = pAlpcGetMessageAttribute(&in, ATTR_CONTEXT);
		CHECK(ctx->sequence == ++sequence || ctx->sequence > sequence, "%lu %lu", ctx->sequence, sequence);
		sequence = ctx->sequence;
		c = ctx->port;
		done = 0;

		switch (msg.type & 0xff) {
		case TYPE_CONNECT:
			CHECK(!c);
			CHECK(msg.type & NEEDS_REPLY, "%x", msg.type);
			if (!strcmp(msg.data, "ignore me")) {
				ignored++;
				Sleep(150);
				status = pNtAlpcAcceptConnectPort(&p, port, 0, NULL, NULL, NULL,
								  answer(&reply, &msg, NULL), NULL, TRUE);
				CHECK(status < 0, "%lx", status);
				break;
			}
			if (!strcmp(msg.data, "refuse me")) {
				refused++;
				p = (HANDLE)0xdead;
				status = pNtAlpcAcceptConnectPort(&p, port, 0, NULL, NULL, NULL,
								  answer(&reply, &msg, NULL), NULL, FALSE);
				CHECK(status == OK, "%lx", status);
				CHECK(!p);
				break;
			}
			CHECK(!strcmp(msg.data, "hello") && n < 4, "%.20s", msg.data);
			c = &conns[n++];
			c->client_pid = msg.pid;
			status = pNtAlpcAcceptConnectPort(&c->port, port, 0, NULL, NULL, c,
							  answer(&reply, &msg, "welcome"), NULL, TRUE);
			CHECK(status == OK && c->port, "%lx", status);
			c->open = 1;
			break;

		case TYPE_CLOSED:
			CHECK(c >= conns && c < conns + n && c->open);
			CHECK(!(msg.type & NEEDS_REPLY), "%x", msg.type);
			c->open = 0;
			closed++;
			CHECK(pNtAlpcSendWaitReceivePort(c->port, RELEASE_MESSAGE, fill(&reply, "x"), NULL,
							 NULL, NULL, NULL, NULL) == PORT_DISCONNECTED);
			CHECK(pNtClose(c->port) == OK);
			break;

		case TYPE_DATAGRAM:
		case TYPE_REQUEST:
			CHECK(c >= conns && c < conns + n && c->open);
			fill(&reply, NULL);
			init_attrs(&out, ATTRS);
			if (!strncmp(msg.data, "count ", 6)) {
				CHECK((msg.type & 0xffff) == TYPE_DATAGRAM, "%x", msg.type);
				CHECK(atoi(msg.data + 6) == c->count, "%.20s", msg.data);
				c->count++;
				break;
			}
			CHECK(msg.type & NEEDS_REPLY, "%x", msg.type);
			if (!strncmp(msg.data, "echo", 4)) {
				strcat(msg.data, "!");
				answer(&reply, &msg, msg.data);
			} else if (!strcmp(msg.data, "x")) {
				/* no answer; forget it */
				status = pNtAlpcCancelMessage(port, 0, ctx);
				CHECK(status == OK, "%lx", status);
				break;
			} else if (!strcmp(msg.data, "slow")) {
				slow_id = msg.id;
				Sleep(150);
				status = pNtAlpcSendWaitReceivePort(port, RELEASE_MESSAGE, answer(&reply, &msg, "late"),
								    NULL, NULL, NULL, NULL, NULL);
				CHECK(status < 0, "%lx", status);
				break;
			} else if (!strcmp(msg.data, "counted")) {
				sprintf(msg.data, "%d", c->count);
				answer(&reply, &msg, msg.data);
			} else if (!strcmp(msg.data, "who")) {
				HANDLE process, thread;
				OBJECT_ATTRIBUTES oa;
				char text[32];

				InitializeObjectAttributes(&oa, NULL, 0, 0, NULL);
				status = pNtAlpcOpenSenderProcess(&process, port, &msg, 0, PROCESS_QUERY_LIMITED_INFORMATION, &oa);
				CHECK(status == OK, "%lx", status);
				status = pNtAlpcOpenSenderThread(&thread, port, &msg, 0, THREAD_QUERY_LIMITED_INFORMATION, &oa);
				CHECK(status == OK, "%lx", status);
				sprintf(text, "%lu %lu", GetProcessId(process), GetThreadId(thread));
				CloseHandle(process);
				CloseHandle(thread);
				answer(&reply, &msg, text);

				CHECK(!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &thread) &&
				      GetLastError() == ERROR_NO_TOKEN);
				status = pNtAlpcImpersonateClientOfPort(port, &msg, NULL);
				CHECK(status == OK, "%lx", status);
				CHECK(OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &thread));
				CloseHandle(thread);
				RevertToSelf();
			} else if (!strncmp(msg.data, "send ", 5)) {
				struct message m;
				int i;

				for (i = 0; i < atoi(msg.data + 5); i++) {
					char text[2] = { 'a' + i, 0 };

					status = pNtAlpcSendWaitReceivePort(c->port, RELEASE_MESSAGE, fill(&m, text),
									    NULL, NULL, NULL, NULL, NULL);
					CHECK(status == OK, "%lx", status);
				}
				answer(&reply, &msg, NULL);
			} else if (!strcmp(msg.data, "call me")) {
				answer(&reply, &msg, "question");
				len = sizeof(back);
				status = pNtAlpcSendWaitReceivePort(c->port, SYNC_REQUEST, &reply, NULL, &back, &len, NULL, NULL);
				CHECK(status == OK && !strcmp(back.data, "42"), "%lx %.20s", status, back.data);
				answer(&reply, &back, "thanks for 42");
			} else if (!strcmp(msg.data, "signal")) {
				CHECK(in.valid & ATTR_HANDLE);
				h = pAlpcGetMessageAttribute(&in, ATTR_HANDLE);
				CHECK(h->type == 0x10 && h->handle, "%lx", h->type);
				CHECK(SetEvent(h->handle));
				*(struct handle_attr *)pAlpcGetMessageAttribute(&out, ATTR_HANDLE) = *h;
				h = pAlpcGetMessageAttribute(&out, ATTR_HANDLE);
				h->flags = 0x10000;
				out.valid = ATTR_HANDLE;
				answer(&reply, &msg, NULL);
			} else if (!strcmp(msg.data, "view")) {
				CHECK(in.valid & ATTR_VIEW);
				v = pAlpcGetMessageAttribute(&in, ATTR_VIEW);
				CHECK(v->size == 0x3000 && v->base, "%lx", (ULONG)v->size);
				answer(&reply, &msg, (char *)v->base + 0x2f00);
				strcpy((char *)v->base + 0x2f00, "from the server");
				status = pNtAlpcDeleteSectionView(port, 0, v->base);
				CHECK(status == OK, "%lx", status);
			} else if (!strcmp(msg.data, "disconnect")) {
				CHECK(pNtAlpcDisconnectPort(c->port, 0) == OK);
				CHECK(pNtClose(c->port) == OK);
				c->open = 0;
				closed++;
				break;
			} else if (!strcmp(msg.data, "end")) {
				ended = done = 1;
				answer(&reply, &msg, NULL);
			} else {
				CHECK(0, "unknown message %.20s", msg.data);
				break;
			}
			if (ids++ & 1)	/* both ports will do */
				p = port;
			else
				p = c->port;
			status = pNtAlpcSendWaitReceivePort(p, RELEASE_MESSAGE, &reply, out.valid ? &out : NULL,
							    NULL, NULL, NULL, NULL);
			CHECK(status == OK, "%lx for %.20s", status, msg.data);
			if (out.valid & ATTR_HANDLE)
				CloseHandle(((struct handle_attr *)pAlpcGetMessageAttribute(&out, ATTR_HANDLE))->handle);
			/* once is enough */
			CHECK(pNtAlpcSendWaitReceivePort(p, RELEASE_MESSAGE, &reply, NULL, NULL, NULL, NULL, NULL) < 0);
			break;

		default:
			CHECK(0, "message type %x", msg.type);
		}
		(void)done;
	}
	CHECK(refused == 1 && ignored == 1 && slow_id && n == 3, "%d %d %lx %d", refused, ignored, slow_id, n);
	{
		struct basic basic = { 0 };

		status = pNtAlpcQueryInformation(port, 0, &basic, sizeof(basic), NULL);
		CHECK(status == OK && basic.sequence == sequence, "%lx %lu %lu", status, basic.sequence, sequence);
	}
	if (client_pid != GetCurrentProcessId()) {
		CHECK(!GetExitCodeProcess(who, &code) || code == STILL_ACTIVE || !code, "%lu", code);
	}
	CHECK(pNtClose(port) == OK);
	if (comp)
		CloseHandle(comp);
}

static void test_thread(int use_completion)
{
	HANDLE thread = CreateThread(NULL, 0, client_thread, NULL, CREATE_SUSPENDED, NULL);

	run_server(thread, GetCurrentProcessId(), use_completion);
	CHECK(WaitForSingleObject(thread, 60000) == WAIT_OBJECT_0);
	CloseHandle(thread);
}

static void test_process(const char *exe)
{
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	char cmd[MAX_PATH + 100];
	DWORD code = 1;

	sprintf(cmd, "\"%s\" client %lu \"%ls\"", exe, GetCurrentProcessId(), port_name);
	if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
		CHECK(0, "can't start %s", exe);
		return;
	}
	run_server(pi.hThread, pi.dwProcessId, 0);
	CHECK(WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0);
	GetExitCodeProcess(pi.hProcess, &code);
	CHECK(!code, "%lu", code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
}

/* many threads talk to a few server threads at the same time */
static HANDLE stress_port;
static LONG stress_errors, stress_done;

static DWORD WINAPI stress_server(void *arg)
{
	struct message msg, reply, *send = NULL;
	struct attrs in;
	NTSTATUS status;
	HANDLE p;
	SIZE_T len;

	for (;;) {
		len = sizeof(msg);
		init_attrs(&in, ATTR_CONTEXT);
		status = pNtAlpcSendWaitReceivePort(stress_port, send ? RELEASE_MESSAGE : 0, send, NULL, &msg, &len, &in, NULL);
		send = NULL;
		if (status) {
			InterlockedIncrement(&stress_errors);
			return 1;
		}
		switch (msg.type & 0xff) {
		case TYPE_CONNECT:
			if (pNtAlpcAcceptConnectPort(&p, stress_port, 0, NULL, NULL, NULL, answer(&reply, &msg, NULL), NULL, TRUE))
				InterlockedIncrement(&stress_errors);
			break;
		case TYPE_CLOSED:
			break;
		default:
			if (!strcmp(msg.data, "quit"))
				return 0;
			send = answer(&reply, &msg, msg.data);
		}
	}
}

static DWORD WINAPI stress_client(void *arg)
{
	struct message reply;
	HANDLE port;
	int i;

	if (connect_to(&port, port_name, SYNC_REQUEST, NULL, NULL, NULL, NULL, NULL, NULL)) {
		InterlockedIncrement(&stress_errors);
		return 1;
	}
	for (i = 0; i < 300; i++) {
		char text[32];

		sprintf(text, "%lu %d", GetCurrentThreadId(), i);
		if (request(port, text, NULL, &reply, NULL) || strcmp(reply.data, text)) {
			InterlockedIncrement(&stress_errors);
			break;
		}
		InterlockedIncrement(&stress_done);
	}
	pNtClose(port);
	return 0;
}

static void test_stress(void)
{
	HANDLE s[3], c[8], port;
	struct message msg;
	int i;

	CHECK(create(&stress_port, port_name, sizeof(struct message)) == OK);
	for (i = 0; i < 3; i++)
		s[i] = CreateThread(NULL, 0, stress_server, NULL, 0, NULL);
	for (i = 0; i < 8; i++)
		c[i] = CreateThread(NULL, 0, stress_client, NULL, 0, NULL);
	CHECK(WaitForMultipleObjects(8, c, TRUE, 120000) == WAIT_OBJECT_0);
	CHECK(!stress_errors && stress_done == 2400, "%ld errors, %ld done", stress_errors, stress_done);
	CHECK(connect_to(&port, port_name, SYNC_REQUEST, NULL, NULL, NULL, NULL, NULL, NULL) == OK);
	for (i = 0; i < 3; i++)
		CHECK(pNtAlpcSendWaitReceivePort(port, RELEASE_MESSAGE, fill(&msg, "quit"), NULL, NULL, NULL, NULL, NULL) == OK);
	CHECK(WaitForMultipleObjects(3, s, TRUE, 60000) == WAIT_OBJECT_0);
	pNtClose(stress_port);
	CHECK(WaitForSingleObject(port, 10000) == WAIT_OBJECT_0);
	pNtClose(port);
	for (i = 0; i < 3; i++)
		CloseHandle(s[i]);
	for (i = 0; i < 8; i++)
		CloseHandle(c[i]);
}

int main(int argc, char **argv)
{
	HMODULE ntdll = GetModuleHandleA("ntdll.dll");
	char exe[MAX_PATH], *p;

#define X(ret, name, args) if (!(p##name = (void *)GetProcAddress(ntdll, #name))) { printf("no " #name "\n"); return 1; }
	FUNCS
#undef X
	if (argc > 3 && !strcmp(argv[1], "client")) {
		MultiByteToWideChar(CP_ACP, 0, argv[3], -1, port_name, ARRAYSIZE(port_name));
		return client(atoi(argv[2])) ? 1 : 0;
	}
	swprintf(port_name, ARRAYSIZE(port_name), L"\\RPC Control\\lsw-test-%lu", GetCurrentProcessId());
	RUN(test_attributes);
	RUN(test_create);
	RUN(test_waitable);
	test_thread(0);
	test_thread(1);
	GetModuleFileNameA(NULL, exe, sizeof(exe));
	test_process(exe);
	/* the same program with the other word size, if it is there */
	if ((p = strrchr(exe, '.')) && p - exe > 2 && (!memcmp(p - 2, "64", 2) || !memcmp(p - 2, "32", 2))) {
		memcpy(p - 2, is_64 ? "32" : "64", 2);
		if (GetFileAttributesA(exe) != INVALID_FILE_ATTRIBUTES)
			test_process(exe);
	}
	RUN(test_stress);
	return finish("alpc");
}
