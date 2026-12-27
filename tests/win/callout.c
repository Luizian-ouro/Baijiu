// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Callouts of drivers for packets, with testwfp.sys.
 *
 *   callout64.exe [driver bits [local address, address of the other end]...]
 *
 * Without addresses this tests what is possible without a network.  With them,
 * tests/net/callout.py is at the other end: it sends back what it gets at
 * port 7, in upper case.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include "wintest.h"
#include <winioctl.h>
#include <initguid.h>
#include <fwpmu.h>
#include "testwfp.h"

#define META_IP_HEADER_SIZE 0x4
#define META_COMPARTMENT_ID 0x800

enum { NOT_INJECTED, INJECTED_BY_SELF, INJECTED_BY_OTHER, PREVIOUSLY_INJECTED_BY_SELF };

static const GUID callout_keys[LAYERS] = {
	CALLOUT_KEY(L_IN4), CALLOUT_KEY(L_IN6), CALLOUT_KEY(L_OUT4), CALLOUT_KEY(L_OUT6)
};
/* heavier ones come first */
static const GUID sublayers[2] = {
	{ 0x6c737766, 0x7465, 0x7374, { 0x73, 0x75, 0x62, 0x6c, 0x61, 0x79, 0x72, 0 } },
	{ 0x6c737766, 0x7465, 0x7374, { 0x73, 0x75, 0x62, 0x6c, 0x61, 0x79, 0x72, 1 } },
};

static HANDLE device, engine;
static SC_HANDLE service;
static struct record records[MAX_RECORDS];
static int record_count;

/* one of the two protocols */
static int v6;
static struct sockaddr_storage local, remote;
static int address_size;
static SOCKET sock;
static USHORT port;		/* of the socket */
static ULONG interface_index;

static int start_driver(int bits)
{
	char path[MAX_PATH];
	SERVICE_STATUS status;
	SC_HANDLE manager;

	GetModuleFileNameA(NULL, path, sizeof(path));
	sprintf(strrchr(path, '\\') + 1, "testwfp%d.sys", bits);
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	CHECK(manager != NULL);
	/* left over from a run that crashed */
	if ((service = OpenServiceA(manager, "lswtestwfp", SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, "lswtestwfp", "lswtestwfp", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	CloseServiceHandle(manager);
	if (!service)
		return 0;
	CHECK(StartServiceA(service, 0, NULL));
	device = CreateFileW(L"\\\\.\\" TESTWFP_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(device != INVALID_HANDLE_VALUE);
	return device != INVALID_HANDLE_VALUE;
}

static void stop_driver(void)
{
	SERVICE_STATUS status;

	CloseHandle(device);
	CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status));
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
}

static DWORD command(DWORD code, const void *in, DWORD in_size, void *out, DWORD out_size)
{
	DWORD size;

	return DeviceIoControl(device, code, (void *)in, in_size, out, out_size, &size, NULL) ? size : ~0u;
}

static void register_callouts(ULONG version, ULONG flags)
{
	struct registration r = { version, flags };

	CHECK(!command(IOCTL_REGISTER, &r, sizeof(r), NULL, 0));
}

static struct state get_state(void)
{
	struct state state = { { 0 } };

	CHECK(command(IOCTL_STATE, NULL, 0, &state, sizeof(state)) == sizeof(state));
	return state;
}

/* Packets of other programs and neighbour discovery can be there too. */
static int is_ours(const struct record *r)
{
	int outbound = r->layer >= L_OUT4, header = v6 ? 40 : 20;
	const UCHAR *udp = r->data + (outbound ? header : 0);

	if ((r->layer & 1) != v6)
		return 0;
	if (outbound && r->data[v6 ? 6 : 9] != IPPROTO_UDP)
		return 0;
	return (udp[outbound ? 0 : 2] << 8 | udp[outbound ? 1 : 3]) == port;
}

static void get_records(void)
{
	DWORD size = command(IOCTL_RECORDS, NULL, 0, records, sizeof(records));
	int i, count;

	CHECK(size != ~0u && !(size % sizeof(*records)));
	if (size == ~0u)
		size = 0;
	count = size / sizeof(*records);
	for (i = record_count = 0; i < count; i++)
		if (is_ours(&records[i]))
			records[record_count++] = records[i];
}

static void forget_records(void)
{
	command(IOCTL_RECORDS, NULL, 0, records, sizeof(records));
	record_count = 0;
}

/*
 * filters
 */

static HANDLE open_engine(void)
{
	FWPM_SESSION0 session = { .flags = FWPM_SESSION_FLAG_DYNAMIC };
	HANDLE handle = NULL;
	DWORD err;
	int i;

	err = FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, &session, &handle);
	CHECK(!err, "%lx", err);
	for (i = 0; i < 2; i++) {
		FWPM_SUBLAYER0 sublayer = { .subLayerKey = sublayers[i], .weight = 0x200 - i };

		sublayer.displayData.name = (WCHAR *)L"lsw test";
		err = FwpmSubLayerAdd0(handle, &sublayer, NULL);
		CHECK(!err, "%lx", err);
	}
	return handle;
}

static const GUID *layer_key(int layer)
{
	switch (layer) {
	case L_IN4: return &FWPM_LAYER_INBOUND_IPPACKET_V4;
	case L_IN6: return &FWPM_LAYER_INBOUND_IPPACKET_V6;
	case L_OUT4: return &FWPM_LAYER_OUTBOUND_IPPACKET_V4;
	default: return &FWPM_LAYER_OUTBOUND_IPPACKET_V6;
	}
}

static void add_callouts(HANDLE handle)
{
	int i;

	for (i = 0; i < LAYERS; i++) {
		FWPM_CALLOUT0 callout = { .calloutKey = callout_keys[i], .applicableLayer = *layer_key(i) };
		DWORD err;

		callout.displayData.name = (WCHAR *)L"lsw test";
		err = FwpmCalloutAdd0(handle, &callout, NULL, NULL);
		CHECK(!err, "%lx", err);
	}
}

/* a filter for packets from or to the other end */
static UINT64 add_filter(int outbound, int sublayer, int weight, UINT32 type, ULONG action, UINT32 flags)
{
	int layer = (outbound ? L_OUT4 : L_IN4) + v6;
	FWPM_FILTER_CONDITION0 condition = { FWPM_CONDITION_IP_REMOTE_ADDRESS, FWP_MATCH_EQUAL };
	FWPM_FILTER0 filter = { { 0 } };
	FWP_BYTE_ARRAY16 address;
	UINT64 id = 0;
	DWORD err;

	if (v6) {
		memcpy(&address, &((struct sockaddr_in6 *)&remote)->sin6_addr, 16);
		condition.conditionValue.type = FWP_BYTE_ARRAY16_TYPE;
		condition.conditionValue.byteArray16 = &address;
	} else {
		condition.conditionValue.type = FWP_UINT32;
		condition.conditionValue.uint32 = ntohl(((struct sockaddr_in *)&remote)->sin_addr.s_addr);
	}
	filter.displayData.name = (WCHAR *)L"lsw test";
	filter.flags = flags;
	filter.layerKey = *layer_key(layer);
	filter.subLayerKey = sublayers[sublayer];
	filter.weight.type = FWP_UINT8;
	filter.weight.uint8 = weight;
	filter.numFilterConditions = 1;
	filter.filterCondition = &condition;
	filter.action.type = type;
	if (type & FWP_ACTION_FLAG_CALLOUT)
		filter.action.calloutKey = callout_keys[layer];
	filter.rawContext = action;
	err = FwpmFilterAdd0(engine, &filter, NULL, &id);
	CHECK(!err, "%lx", err);
	return id;
}

static void delete_filter(UINT64 id)
{
	DWORD err = FwpmFilterDeleteById0(engine, id);

	CHECK(!err, "%lx", err);
}

/*
 * packets
 */

static int send_text(const char *text)
{
	forget_records();
	return sendto(sock, text, (int)strlen(text), 0, (struct sockaddr *)&remote, address_size);
}

static const char *receive(int timeout)
{
	static char buffer[2000];
	struct timeval tv = { timeout / 1000, timeout % 1000 * 1000 };
	fd_set set;
	int len;

	FD_ZERO(&set);
	FD_SET(sock, &set);
	if (select(0, &set, NULL, NULL, &tv) != 1)
		return "nothing";
	len = recvfrom(sock, buffer, sizeof(buffer) - 1, 0, NULL, NULL);
	if (len < 0)
		return "error";
	buffer[len] = 0;
	return buffer;
}

/* one round trip */
#define EXPECT(text, answer) do { \
	const char *got; \
	int sent = send_text(text); \
	CHECK(sent == (int)strlen(text), "%d", sent); \
	got = receive(strcmp(answer, "nothing") ? 5000 : 400); \
	CHECK(!strcmp(got, answer), "%s", got); \
	get_records(); \
} while (0)

static int same_address(const struct sockaddr_storage *addr, ULONG v4, const UCHAR *bytes)
{
	if (v6)
		return !memcmp(&((const struct sockaddr_in6 *)addr)->sin6_addr, bytes, 16);
	return ntohl(((const struct sockaddr_in *)addr)->sin_addr.s_addr) == v4;
}

static int count_records(int outbound)
{
	int i, ret = 0;

	for (i = 0; i < record_count; i++)
		ret += (records[i].layer >= L_OUT4) == outbound;
	return ret;
}

static void test_values(void)
{
	UINT64 out = add_filter(1, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT, 0);
	UINT64 in = add_filter(0, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT, 0);
	ULONG header = v6 ? 40 : 20;
	int i;

	EXPECT("hello", "HELLO");
	CHECK(record_count == 2, "%d", record_count);
	for (i = 0; i < record_count; i++) {
		const struct record *r = &records[i];
		int outbound = r->layer >= L_OUT4;
		NET_LUID luid;

		CHECK(outbound == !i);
		CHECK(r->filter == (outbound ? out : in), "%llx", r->filter);
		CHECK((r->metadata & (META_IP_HEADER_SIZE | META_COMPARTMENT_ID)) ==
		      (META_IP_HEADER_SIZE | META_COMPARTMENT_ID), "%lx", r->metadata);
		CHECK(r->header_size == header, "%lu", r->header_size);
		CHECK(r->compartment == 1, "%lu", r->compartment);
		CHECK(same_address(&local, r->local, r->local6), "%lx", r->local);
		CHECK(same_address(&remote, r->remote, r->remote6), "%lx", r->remote);
		CHECK(r->address_type == 1, "%lu", r->address_type);	/* unicast */
		CHECK(r->interface_index == interface_index, "%lu, not %lu", r->interface_index, interface_index);
		CHECK(!ConvertInterfaceIndexToLuid(interface_index, &luid));
		CHECK(r->luid == luid.Value, "%llx, not %llx", r->luid, luid.Value);
		CHECK(r->interface_type == luid.Info.IfType, "%lu", r->interface_type);
		CHECK(!(r->flags & FWP_CONDITION_FLAG_IS_LOOPBACK), "%lx", r->flags);
		CHECK(r->state == NOT_INJECTED, "%lu", r->state);
		CHECK(r->rights_before & 1, "%lx", r->rights_before);
		CHECK(r->type_before == FWP_ACTION_CONTINUE, "%lx", r->type_before);
		CHECK(r->buffers == 1, "%lu", r->buffers);
		/* what arrives starts after the header of IP */
		CHECK(r->size == (outbound ? header : 0) + 8 + 5, "%lu", r->size);
		CHECK(!memcmp(r->data + r->size - 5, outbound ? "hello" : "HELLO", 5));
		if (outbound)
			CHECK(r->data[0] >> 4 == (v6 ? 6 : 4), "%x", r->data[0]);
	}
	delete_filter(out);
	delete_filter(in);

	/* and nothing without filters */
	EXPECT("again", "AGAIN");
	CHECK(!record_count, "%d", record_count);
}

static void test_block(void)
{
	UINT64 id = add_filter(1, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK, 0);

	EXPECT("blocked out", "nothing");
	CHECK(record_count == 1, "%d", record_count);
	delete_filter(id);
	id = add_filter(0, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK, 0);
	EXPECT("blocked in", "nothing");
	CHECK(record_count == 1 && !count_records(1), "%d", record_count);
	delete_filter(id);
	EXPECT("free", "FREE");
}

/* who decides, with more than one filter */
static void test_arbitration(void)
{
	UINT64 a, b, c;

	/* the next one in the sublayer is asked when a callout doesn't know */
	a = add_filter(1, 0, 9, FWP_ACTION_CALLOUT_UNKNOWN, A_CONTINUE, 0);
	b = add_filter(1, 0, 8, FWP_ACTION_CALLOUT_UNKNOWN, A_PERMIT, 0);
	c = add_filter(1, 0, 7, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK, 0);
	EXPECT("one", "ONE");
	CHECK(record_count == 2, "%d", record_count);
	CHECK(records[0].filter == a && records[1].filter == b);
	delete_filter(b);
	EXPECT("two", "nothing");
	CHECK(record_count == 2, "%d", record_count);
	CHECK(records[0].filter == a && records[1].filter == c);
	delete_filter(a);
	delete_filter(c);

	/* a block of one sublayer wins over a permit of another */
	a = add_filter(1, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT, 0);
	b = add_filter(1, 1, 5, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK, 0);
	EXPECT("three", "nothing");
	CHECK(record_count == 2, "%d", record_count);
	delete_filter(a);
	/* unless it was a permit that cannot be overridden */
	a = add_filter(1, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_HARD_PERMIT, 0);
	EXPECT("four", "FOUR");
	CHECK(record_count == 2, "%d", record_count);
	CHECK(!(records[1].rights_before & 1), "%lx", records[1].rights_before);
	CHECK(records[1].type_before == FWP_ACTION_PERMIT, "%lx", records[1].type_before);
	delete_filter(b);
	/* and that can be vetoed */
	b = add_filter(1, 1, 5, FWP_ACTION_CALLOUT_TERMINATING, A_HARD_BLOCK, 0);
	EXPECT("five", "nothing");
	delete_filter(a);
	delete_filter(b);

	/* an inspection sees what is blocked later, and doesn't decide */
	a = add_filter(1, 0, 9, FWP_ACTION_CALLOUT_INSPECTION, A_BLOCK, 0);
	EXPECT("six", "SIX");
	CHECK(record_count == 1, "%d", record_count);
	b = add_filter(1, 0, 5, FWP_ACTION_BLOCK, 0, 0);
	EXPECT("seven", "nothing");
	CHECK(record_count == 1, "%d", record_count);
	delete_filter(a);
	delete_filter(b);

	/* filters without a callout are for these layers too */
	a = add_filter(1, 0, 5, FWP_ACTION_PERMIT, 0, 0);
	b = add_filter(1, 0, 4, FWP_ACTION_BLOCK, 0, 0);
	EXPECT("eight", "EIGHT");
	delete_filter(a);
	EXPECT("nine", "nothing");
	delete_filter(b);
}

static void check_sent(const char *name, const struct state *before, int count)
{
	struct state state;
	int i;

	/* the completion can come after the packet */
	for (i = 0; i < 100; i++) {
		state = get_state();
		if (state.completed + state.failed - before->completed - before->failed >= (ULONG)count)
			break;
		Sleep(20);
	}
	CHECK(state.injected - before->injected == (ULONG)count, "%s: %lu", name, state.injected - before->injected);
	CHECK(state.completed - before->completed == (ULONG)count, "%s: %lu", name, state.completed - before->completed);
	CHECK(state.failed == before->failed, "%s: %lu, last error %lx", name, state.failed - before->failed,
	      state.last_error);
}

/* packets that the driver sends in place of the ones that it has got */
static void test_replace(void)
{
	static const struct {
		const char *name;
		ULONG action;
		const char *out_answer, *in_answer;
	} tests[] = {
		{ "changed", A_CHANGE, "CDABEF", "CDABEF" },
		{ "clone", A_CLONE, "ABCDEF", "ABCDEF" },
		{ "deep clone", A_DEEP_CLONE, "ABCDEF", "ABCDEF" },
	};
	unsigned int i;
	int outbound, k;

	for (i = 0; i < ARRAYSIZE(tests); i++) {
		for (outbound = 1; outbound >= 0; outbound--) {
			struct state before = get_state();
			UINT64 id = add_filter(outbound, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, tests[i].action, 0);
			const char *got;

			EXPECT("abcdef", outbound ? tests[i].out_answer : tests[i].in_answer);
			CHECK(record_count == 2, "%s: %d", tests[i].name, record_count);
			CHECK(records[0].state == NOT_INJECTED, "%s: %lu", tests[i].name, records[0].state);
			CHECK(records[1].state == INJECTED_BY_SELF, "%s: %lu", tests[i].name, records[1].state);
			CHECK(records[1].context == ((ULONG)v6 << 16 | (0x100 + tests[i].action)), "%s: %lx",
			      tests[i].name, records[1].context);
			CHECK(records[1].size == records[0].size, "%s: %lu", tests[i].name, records[1].size);
			got = receive(200);
			CHECK(!strcmp(got, "nothing"), "%s: twice: %s", tests[i].name, got);

			for (k = 0; k < 50; k++) {
				char text[30], answer[30];

				sprintf(text, "ab%s%04d", tests[i].action == A_CHANGE ? "ab" : "cd", k);
				strcpy(answer, text);
				CharUpperA(answer);
				send_text(text);
				got = receive(5000);
				CHECK(!strcmp(got, answer), "%s: %s, not %s", tests[i].name, got, answer);
			}
			check_sent(tests[i].name, &before, 51);
			delete_filter(id);
		}
	}
}

static USHORT add_checksum(ULONG sum, const UCHAR *data, int size)
{
	int i;

	for (i = 0; i < size; i += 2)
		sum += data[i] << 8 | (i + 1 < size ? data[i + 1] : 0);
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (USHORT)sum;
}

static void put16(UCHAR *p, ULONG value)
{
	p[0] = (UCHAR)(value >> 8);
	p[1] = (UCHAR)value;
}

/* a UDP packet with IP header; returns its size */
static int make_packet(UCHAR *p, int inbound, const char *text)
{
	const struct sockaddr_storage *src = inbound ? &remote : &local, *dst = inbound ? &local : &remote;
	int size = 8 + (int)strlen(text), header = v6 ? 40 : 20;
	UCHAR *udp = p + header;
	USHORT sum;

	memset(p, 0, header);
	if (v6) {
		p[0] = 0x60;
		put16(p + 4, size);
		p[6] = IPPROTO_UDP;
		p[7] = 64;
		memcpy(p + 8, &((const struct sockaddr_in6 *)src)->sin6_addr, 16);
		memcpy(p + 24, &((const struct sockaddr_in6 *)dst)->sin6_addr, 16);
		sum = add_checksum(IPPROTO_UDP + size, p + 8, 32);
	} else {
		p[0] = 0x45;
		put16(p + 2, header + size);
		put16(p + 4, 0x1234);
		p[8] = 64;
		p[9] = IPPROTO_UDP;
		memcpy(p + 12, &((const struct sockaddr_in *)src)->sin_addr, 4);
		memcpy(p + 16, &((const struct sockaddr_in *)dst)->sin_addr, 4);
		put16(p + 10, (USHORT)~add_checksum(0, p, 20));
		sum = add_checksum(IPPROTO_UDP + size, p + 12, 8);
	}
	put16(udp, inbound ? 7 : port);
	put16(udp + 2, inbound ? port : 7);
	put16(udp + 4, size);
	put16(udp + 6, 0);
	memcpy(udp + 8, text, size - 8);
	sum = ~add_checksum(sum, udp, size);
	put16(udp + 6, sum ? sum : 0xffff);
	return header + size;
}

/* packets that no program has sent */
static void test_inject(void)
{
	UINT64 out = add_filter(1, 0, 5, FWP_ACTION_CALLOUT_INSPECTION, 0, 0);
	UINT64 in = add_filter(0, 0, 5, FWP_ACTION_CALLOUT_INSPECTION, 0, 0);
	struct state before = get_state();
	struct injection injection;
	const char *got;
	int inbound;

	for (inbound = 0; inbound < 2; inbound++) {
		forget_records();
		injection.inbound = inbound;
		injection.interface_index = interface_index;
		injection.size = make_packet(injection.data, inbound, "from the driver");
		CHECK(!command(IOCTL_INJECT, &injection, sizeof(injection), NULL, 0));
		got = receive(5000);
		CHECK(!strcmp(got, inbound ? "from the driver" : "FROM THE DRIVER"), "%s", got);
		get_records();
		CHECK(record_count == (inbound ? 1 : 2), "%d", record_count);
		CHECK(records[0].state == INJECTED_BY_SELF, "%lu", records[0].state);
		CHECK(records[0].context == 0x55, "%lx", records[0].context);
		if (record_count == 2)
			CHECK(records[1].state == NOT_INJECTED, "%lu", records[1].state);
	}
	check_sent("from user", &before, 2);

	/* not a packet at all */
	memset(injection.data + 1, 0, sizeof(injection.data) - 1);
	injection.data[0] = 0x45;
	injection.size = 10;
	injection.inbound = 0;
	command(IOCTL_INJECT, &injection, sizeof(injection), NULL, 0);
	delete_filter(out);
	delete_filter(in);
	EXPECT("still there", "STILL THERE");
}

/* what happens without the driver's part */
static void test_unregistered(void)
{
	UINT64 a = add_filter(1, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT, 0), b;
	ULONG mask = 1 << L_OUT4 | 1 << L_OUT6;

	EXPECT("registered", "REGISTERED");
	CHECK(!command(IOCTL_UNREGISTER, &mask, sizeof(mask), NULL, 0));
	EXPECT("not registered", "nothing");
	delete_filter(a);
	a = add_filter(1, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT, FWPM_FILTER_FLAG_PERMIT_IF_CALLOUT_UNREGISTERED);
	b = add_filter(1, 1, 5, FWP_ACTION_CALLOUT_INSPECTION, 0, 0);
	EXPECT("allowed", "ALLOWED");
	CHECK(!command(IOCTL_UNREGISTER, NULL, 0, NULL, 0));
	EXPECT("all gone", "ALL GONE");
	register_callouts(2, 0);
	EXPECT("back", "BACK");
	CHECK(record_count == 2, "%d", record_count);
	delete_filter(a);
	delete_filter(b);
	EXPECT("without filters", "WITHOUT FILTERS");
}

static void test_transaction(void)
{
	UINT64 id;
	DWORD err;

	CHECK(!(err = FwpmTransactionBegin0(engine, 0)), "%lx", err);
	id = add_filter(1, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK, 0);
	EXPECT("not yet", "NOT YET");
	CHECK(!(err = FwpmTransactionAbort0(engine)), "%lx", err);
	EXPECT("not at all", "NOT AT ALL");
	CHECK(!(err = FwpmTransactionBegin0(engine, 0)), "%lx", err);
	id = add_filter(1, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK, 0);
	CHECK(!(err = FwpmTransactionCommit0(engine)), "%lx", err);
	EXPECT("now", "nothing");
	delete_filter(id);

	/* the filters of a session go with it */
	add_filter(1, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK, 0);
	EXPECT("blocked", "nothing");
	FwpmEngineClose0(engine);
	EXPECT("free again", "FREE AGAIN");
	engine = open_engine();
	add_callouts(engine);
}

static void test_network(const char *near_end, const char *far_end)
{
	int len;

	v6 = strchr(near_end, ':') != NULL;
	memset(&local, 0, sizeof(local));
	memset(&remote, 0, sizeof(remote));
	address_size = v6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
	if (v6) {
		local.ss_family = remote.ss_family = AF_INET6;
		inet_pton(AF_INET6, near_end, &((struct sockaddr_in6 *)&local)->sin6_addr);
		inet_pton(AF_INET6, far_end, &((struct sockaddr_in6 *)&remote)->sin6_addr);
		((struct sockaddr_in6 *)&remote)->sin6_port = htons(7);
	} else {
		local.ss_family = remote.ss_family = AF_INET;
		inet_pton(AF_INET, near_end, &((struct sockaddr_in *)&local)->sin_addr);
		inet_pton(AF_INET, far_end, &((struct sockaddr_in *)&remote)->sin_addr);
		((struct sockaddr_in *)&remote)->sin_port = htons(7);
	}
	sock = socket(remote.ss_family, SOCK_DGRAM, 0);
	CHECK(sock != INVALID_SOCKET);
	len = address_size;
	CHECK(!bind(sock, (struct sockaddr *)&local, len));
	CHECK(!getsockname(sock, (struct sockaddr *)&local, &len));
	port = ntohs(((struct sockaddr_in *)&local)->sin_port);
	CHECK(!GetBestInterfaceEx((struct sockaddr *)&remote, &interface_index));
	EXPECT("first", "FIRST");

	printf("     %s, interface %lu\n", near_end, interface_index);
	RUN(test_values);
	RUN(test_block);
	RUN(test_arbitration);
	RUN(test_replace);
	RUN(test_inject);
	RUN(test_transaction);
	RUN(test_unregistered);
	closesocket(sock);
}

static void test_self(void)
{
	static struct selftest result;

	CHECK(command(IOCTL_SELFTEST, NULL, 0, &result, sizeof(result)) == sizeof(result));
	CHECK(result.checks > 30, "%lu", result.checks);
	CHECK(!result.failures, "in the driver:\n%s", result.text);
	checks += result.checks;
}

/* the driver is told about filters, also without any packet */
static void test_notify(void)
{
	struct state state;
	FWPM_CALLOUT0 *callout;
	UINT64 id;
	DWORD err;
	int i, version;

	remote.ss_family = AF_INET;
	((struct sockaddr_in *)&remote)->sin_addr.s_addr = htonl(0xc6336401);
	for (version = 0; version < 3; version++) {
		register_callouts(version, version == 2 ? FWP_CALLOUT_FLAG_ENABLE_COMMIT_ADD_NOTIFY : 0);
		state = get_state();
		for (i = 0; i < LAYERS; i++) {
			err = FwpmCalloutGetByKey0(engine, &callout_keys[i], &callout);
			CHECK(!err, "%lx", err);
			if (err)
				continue;
			CHECK(state.ids[i] == callout->calloutId, "%lu, not %u", state.ids[i], callout->calloutId);
			CHECK(callout->flags & FWPM_CALLOUT_FLAG_REGISTERED, "%x", callout->flags);
			FwpmFreeMemory0((void **)&callout);
		}
		id = add_filter(1, 0, 5, FWP_ACTION_CALLOUT_INSPECTION, 0, 0);
		add_filter(0, 0, 5, FWP_ACTION_CALLOUT_INSPECTION, 0, 0);
		for (i = 0; i < 100 && (state = get_state()).added < 2; i++)
			Sleep(20);
		CHECK(state.added == 2, "%lu", state.added);
		CHECK(!state.deleted, "%lu", state.deleted);
		CHECK(state.committed == (version == 2 ? 2 : 0), "%lu", state.committed);
		delete_filter(id);
		for (i = 0; i < 100 && (state = get_state()).deleted < 1; i++)
			Sleep(20);
		CHECK(state.added == 2 && state.deleted == 1, "%lu %lu", state.added, state.deleted);
		CHECK(!command(IOCTL_UNREGISTER, NULL, 0, NULL, 0));
		FwpmEngineClose0(engine);
		engine = open_engine();
		add_callouts(engine);
	}
}

int main(int argc, char **argv)
{
	WSADATA data;
	BOOL wow64 = FALSE;
	int bits, i;

	WSAStartup(0x202, &data);
	IsWow64Process(GetCurrentProcess(), &wow64);
	bits = argc > 1 ? atoi(argv[1]) : sizeof(void *) * 8;
	engine = open_engine();
	add_callouts(engine);
	if (start_driver(bits)) {
		RUN(test_self);
		RUN(test_notify);
		if (argc > 3) {
			register_callouts(1, 0);
			for (i = 2; i + 1 < argc; i += 2)
				test_network(argv[i], argv[i + 1]);
			CHECK(!command(IOCTL_UNREGISTER, NULL, 0, NULL, 0));
		}
		CHECK(!get_state().lost);
		stop_driver();
	}
	FwpmEngineClose0(engine);
	return finish("callout");
}
