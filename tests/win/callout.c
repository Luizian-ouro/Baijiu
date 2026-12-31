// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Callouts of drivers for packets, with testwfp.sys.
 *
 *   callout64.exe [driver bits [local address, address of the other end]...]
 *
 * Without addresses this tests what is possible without a network.  With them,
 * tests/net/callout.py is at the other end: it sends back what it gets at
 * port 7, in upper case, for UDP and TCP.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include "wintest.h"
#include <winioctl.h>
#include <initguid.h>
#include <fwpmu.h>
#include "testwfp.h"

#define META_IP_HEADER_SIZE 0x4
#define META_COMPARTMENT_ID 0x800
#define META_FLOW_HANDLE 0x2
#define META_TRANSPORT_HEADER_SIZE 0x400
#define META_TRANSPORT_ENDPOINT_HANDLE 0x8000
#define META_ICMP_ID_AND_SEQUENCE 0x8000000

enum { NOT_INJECTED, INJECTED_BY_SELF, INJECTED_BY_OTHER, PREVIOUSLY_INJECTED_BY_SELF };

static const GUID callout_keys[LAYERS] = {
	CALLOUT_KEY(L_IN4), CALLOUT_KEY(L_IN6), CALLOUT_KEY(L_OUT4), CALLOUT_KEY(L_OUT6),
	CALLOUT_KEY(L_TRANSPORT_IN4), CALLOUT_KEY(L_TRANSPORT_IN6),
	CALLOUT_KEY(L_TRANSPORT_OUT4), CALLOUT_KEY(L_TRANSPORT_OUT6),
	CALLOUT_KEY(L_DATAGRAM4), CALLOUT_KEY(L_DATAGRAM6), CALLOUT_KEY(L_FLOW4), CALLOUT_KEY(L_FLOW6)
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
static UCHAR protocol = IPPROTO_UDP;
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

static void register_callouts(ULONG version, ULONG flags, ULONG conditional)
{
	struct registration r = { version, flags, conditional };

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
	int outbound = r->outbound, header = v6 ? 40 : 20;
	const UCHAR *udp = r->data + (outbound ? header : 0);

	if ((r->layer & 1) != v6)
		return 0;
	if (r->layer >= L_TRANSPORT_IN4)
		return r->protocol == protocol && (r->local_port == port || r->remote_port == port || !port);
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
	case L_OUT6: return &FWPM_LAYER_OUTBOUND_IPPACKET_V6;
	case L_TRANSPORT_IN4: return &FWPM_LAYER_INBOUND_TRANSPORT_V4;
	case L_TRANSPORT_IN6: return &FWPM_LAYER_INBOUND_TRANSPORT_V6;
	case L_TRANSPORT_OUT4: return &FWPM_LAYER_OUTBOUND_TRANSPORT_V4;
	case L_TRANSPORT_OUT6: return &FWPM_LAYER_OUTBOUND_TRANSPORT_V6;
	case L_DATAGRAM4: return &FWPM_LAYER_DATAGRAM_DATA_V4;
	case L_DATAGRAM6: return &FWPM_LAYER_DATAGRAM_DATA_V6;
	case L_FLOW4: return &FWPM_LAYER_ALE_FLOW_ESTABLISHED_V4;
	default: return &FWPM_LAYER_ALE_FLOW_ESTABLISHED_V6;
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

/* a filter for packets from or to the other end, which have to meet another condition as well if there is one */
static UINT64 add_layer_filter(int layer, int sublayer, int weight, UINT32 type, ULONG action, UINT32 flags,
			       const FWPM_FILTER_CONDITION0 *more)
{
	FWPM_FILTER_CONDITION0 conditions[2] = { { FWPM_CONDITION_IP_REMOTE_ADDRESS, FWP_MATCH_EQUAL } };
	FWPM_FILTER_CONDITION0 *condition = &conditions[0];
	FWPM_FILTER0 filter = { { 0 } };
	FWP_BYTE_ARRAY16 address;
	UINT64 id = 0;
	DWORD err;

	if (v6) {
		memcpy(&address, &((struct sockaddr_in6 *)&remote)->sin6_addr, 16);
		condition->conditionValue.type = FWP_BYTE_ARRAY16_TYPE;
		condition->conditionValue.byteArray16 = &address;
	} else {
		condition->conditionValue.type = FWP_UINT32;
		condition->conditionValue.uint32 = ntohl(((struct sockaddr_in *)&remote)->sin_addr.s_addr);
	}
	if (more)
		conditions[1] = *more;
	filter.displayData.name = (WCHAR *)L"lsw test";
	filter.flags = flags;
	filter.layerKey = *layer_key(layer);
	filter.subLayerKey = sublayers[sublayer];
	filter.weight.type = FWP_UINT8;
	filter.weight.uint8 = weight;
	filter.numFilterConditions = more ? 2 : 1;
	filter.filterCondition = conditions;
	filter.action.type = type;
	if (type & FWP_ACTION_FLAG_CALLOUT)
		filter.action.calloutKey = callout_keys[layer];
	filter.rawContext = action;
	err = FwpmFilterAdd0(engine, &filter, NULL, &id);
	CHECK(!err, "%lx", err);
	return id;
}

static UINT64 add_filter(int outbound, int sublayer, int weight, UINT32 type, ULONG action, UINT32 flags)
{
	return add_layer_filter((outbound ? L_OUT4 : L_IN4) + v6, sublayer, weight, type, action, flags, NULL);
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
		ret += records[i].outbound == (ULONG)outbound;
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
		int outbound = r->outbound;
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
	register_callouts(2, 0, 0);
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

/*
 * transport protocols and datagrams
 */

static const char *layer_name(int layer)
{
	static const char *const names[] = { "in", "out", "transport in", "transport out", "datagram", "flow" };

	return names[layer / 2];
}

static UINT64 add_transport_filter(int layer, UINT32 type, ULONG action)
{
	return add_layer_filter(layer + v6, 0, 5, type, action, 0, NULL);
}

/* everything that is the same for each packet */
static void check_transport(const struct record *r, const struct sockaddr_storage *remote_address)
{
	ULONG metadata = META_COMPARTMENT_ID | META_TRANSPORT_HEADER_SIZE | META_TRANSPORT_ENDPOINT_HANDLE;
	const char *name = layer_name(r->layer);
	NET_LUID luid;

	CHECK((r->metadata & metadata) == metadata, "%s: %lx", name, r->metadata);
	CHECK(r->compartment == 1, "%s: %lu", name, r->compartment);
	CHECK(r->endpoint, "%s", name);
	CHECK(same_address(remote_address, r->remote, r->remote6), "%s: %lx", name, r->remote);
	CHECK(r->address_type == 1, "%s: %lu", name, r->address_type);
	CHECK(!ConvertInterfaceIndexToLuid(r->interface_index, &luid));
	CHECK(r->luid == luid.Value, "%s: %llx, not %llx", name, r->luid, luid.Value);
	CHECK(r->interface_type == luid.Info.IfType, "%s: %lu", name, r->interface_type);
	CHECK(r->buffers == 1, "%s: %lu", name, r->buffers);
	CHECK(r->rights_before & 1, "%s: %lx", name, r->rights_before);
	if (r->outbound) {
		CHECK(!(r->metadata & META_IP_HEADER_SIZE), "%s: %lx", name, r->metadata);
		CHECK(!r->scope, "%s: %lx", name, r->scope);
	} else {
		CHECK(r->metadata & META_IP_HEADER_SIZE, "%s: %lx", name, r->metadata);
		CHECK(r->header_size == (v6 ? 40 : 20), "%s: %lu", name, r->header_size);
		CHECK(r->whole == r->size + r->header_size + r->transport_header_size, "%s: %lu", name, r->whole);
		CHECK(r->first >> 4 == (v6 ? 6 : 4), "%s: %x", name, r->first);
	}
}

static void test_transport_values(void)
{
	static const int layers[] = { L_DATAGRAM4, L_TRANSPORT_OUT4, L_OUT4, L_IN4, L_TRANSPORT_IN4, L_DATAGRAM4 };
	UINT64 ids[5], flow = 0, endpoint = 0;
	int i, round;

	for (i = 0; i < 5; i++)
		ids[i] = add_transport_filter(layers[i], FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);
	for (round = 0; round < 3; round++) {
		EXPECT("hello", "HELLO");
		CHECK(record_count == 6, "%d", record_count);
		for (i = 0; i < record_count; i++) {
			const struct record *r = &records[i];
			const char *name = layer_name(r->layer);
			int outbound = i < 3;

			CHECK(r->layer == (ULONG)layers[i % 6] + v6, "%d: %s", i, name);
			CHECK(r->outbound == (ULONG)outbound, "%s: %lu", name, r->outbound);
			CHECK(r->filter == ids[i % 5], "%s: %llx", name, r->filter);
			CHECK(r->state == NOT_INJECTED, "%s: %lu", name, r->state);
			if (r->layer < L_TRANSPORT_IN4) {
				CHECK(r->size == (ULONG)(outbound ? v6 ? 40 : 20 : 0) + 8 + 5, "%s: %lu", name, r->size);
				continue;
			}
			check_transport(r, &remote);
			CHECK(same_address(&local, r->local, r->local6), "%s: %lx", name, r->local);
			CHECK(r->interface_index == interface_index, "%s: %lu", name, r->interface_index);
			CHECK(r->type_before == FWP_ACTION_CONTINUE, "%s: %lx", name, r->type_before);
			CHECK(!(r->flags & FWP_CONDITION_FLAG_IS_LOOPBACK), "%s: %lx", name, r->flags);
			CHECK(r->local_port == port, "%s: %lu", name, r->local_port);
			CHECK(r->remote_port == 7, "%s: %lu", name, r->remote_port);
			CHECK(r->transport_header_size == 8, "%s: %lu", name, r->transport_header_size);
			/* what is sent starts with the header of UDP, and what arrives after it */
			CHECK(r->size == (ULONG)(outbound ? 8 : 0) + 5, "%s: %lu", name, r->size);
			CHECK(!memcmp(r->data + r->size - 5, outbound ? "hello" : "HELLO", 5), "%s", name);
			/* one conversation of one socket */
			CHECK(r->metadata & META_FLOW_HANDLE, "%s: %lx", name, r->metadata);
			CHECK(r->flow && !r->flow_context, "%s: %llx %llx", name, r->flow, r->flow_context);
			if (!flow) {
				flow = r->flow;
				endpoint = r->endpoint;
			}
			CHECK(r->flow == flow, "%s: %llx, not %llx", name, r->flow, flow);
			CHECK(r->endpoint == endpoint, "%s: %llx, not %llx", name, r->endpoint, endpoint);
		}
	}
	for (i = 0; i < 5; i++)
		delete_filter(ids[i]);
	EXPECT("again", "AGAIN");
	CHECK(!record_count, "%d", record_count);
}

static void test_transport_block(void)
{
	static const int layers[] = { L_TRANSPORT_OUT4, L_TRANSPORT_IN4, L_DATAGRAM4 };
	FWPM_FILTER_CONDITION0 condition = { FWPM_CONDITION_IP_REMOTE_PORT, FWP_MATCH_EQUAL };
	UINT64 id, id2;
	int i;

	for (i = 0; i < 3; i++) {
		id = add_transport_filter(layers[i], FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK);
		EXPECT("blocked", "nothing");
		CHECK(record_count == 1, "%s: %d", layer_name(layers[i]), record_count);
		delete_filter(id);
		/* without a callout */
		id = add_transport_filter(layers[i], FWP_ACTION_BLOCK, 0);
		EXPECT("blocked too", "nothing");
		delete_filter(id);
		EXPECT("free", "FREE");

		condition.fieldKey = FWPM_CONDITION_IP_REMOTE_PORT;
		condition.conditionValue.type = FWP_UINT16;
		condition.conditionValue.uint16 = 8;
		id = add_layer_filter(layers[i] + v6, 0, 5, FWP_ACTION_BLOCK, 0, 0, &condition);
		EXPECT("other port", "OTHER PORT");
		condition.conditionValue.uint16 = 7;
		id2 = add_layer_filter(layers[i] + v6, 0, 5, FWP_ACTION_BLOCK, 0, 0, &condition);
		EXPECT("this port", "nothing");
		delete_filter(id);
		delete_filter(id2);

		condition.fieldKey = FWPM_CONDITION_IP_PROTOCOL;
		condition.conditionValue.type = FWP_UINT8;
		condition.conditionValue.uint8 = IPPROTO_TCP;
		id = add_layer_filter(layers[i] + v6, 0, 5, FWP_ACTION_BLOCK, 0, 0, &condition);
		EXPECT("other protocol", "OTHER PROTOCOL");
		delete_filter(id);
	}

	/* what one layer stops doesn't get to the next one */
	id = add_transport_filter(L_DATAGRAM4, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);
	id2 = add_transport_filter(L_TRANSPORT_IN4, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK);
	EXPECT("half way", "nothing");
	CHECK(record_count == 2 && records[0].outbound && records[1].layer == (ULONG)L_TRANSPORT_IN4 + v6, "%d", record_count);
	delete_filter(id);
	delete_filter(id2);

	/* one direction of datagrams */
	condition.fieldKey = FWPM_CONDITION_DIRECTION;
	condition.conditionValue.type = FWP_UINT32;
	condition.conditionValue.uint32 = FWP_DIRECTION_INBOUND;
	id = add_layer_filter(L_DATAGRAM4 + v6, 0, 5, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT, 0, &condition);
	EXPECT("inbound", "INBOUND");
	CHECK(record_count == 1 && !records[0].outbound, "%d", record_count);
	delete_filter(id);
}

static void test_transport_replace(void)
{
	static const int layers[] = { L_TRANSPORT_OUT4, L_TRANSPORT_IN4, L_DATAGRAM4 };
	static const char *const names[] = { "changed", "clone", "deep clone" };
	unsigned int action;
	int i, k;

	for (i = 0; i < 3; i++) {
		for (action = A_CHANGE; action <= A_DEEP_CLONE; action++) {
			const char *name = names[action - A_CHANGE], *got;
			/* datagrams are changed in both directions */
			int twice = layers[i] == L_DATAGRAM4;
			struct state before = get_state();
			UINT64 id = add_transport_filter(layers[i], FWP_ACTION_CALLOUT_TERMINATING, action);

			EXPECT("abcdef", action == A_CHANGE && !twice ? "CDABEF" : "ABCDEF");
			CHECK(record_count == (twice ? 4 : 2), "%s, %s: %d", layer_name(layers[i]), name, record_count);
			for (k = 0; k + 1 < record_count; k += 2) {
				const struct record *a = &records[k], *b = &records[k + 1];

				CHECK(a->state == NOT_INJECTED, "%s: %lu", name, a->state);
				CHECK(b->state == INJECTED_BY_SELF, "%s: %lu", name, b->state);
				CHECK(b->context == ((ULONG)v6 << 16 | (0x100 + action)), "%s: %lx", name, b->context);
				CHECK(b->size == a->size, "%s: %lu, not %lu", name, b->size, a->size);
				CHECK(b->outbound == a->outbound, "%s: %lu", name, b->outbound);
				CHECK(b->flow == a->flow, "%s: %llx, not %llx", name, b->flow, a->flow);
				CHECK(b->endpoint == a->endpoint, "%s: %llx, not %llx", name, b->endpoint, a->endpoint);
				check_transport(b, &remote);
			}
			got = receive(200);
			CHECK(!strcmp(got, "nothing"), "%s: twice: %s", name, got);

			for (k = 0; k < 30; k++) {
				char text[30], answer[30];

				sprintf(text, "ab%s%04d", action == A_CHANGE ? "ab" : "cd", k);
				strcpy(answer, text);
				CharUpperA(answer);
				send_text(text);
				got = receive(5000);
				CHECK(!strcmp(got, answer), "%s: %s, not %s", name, got, answer);
			}
			check_sent(name, &before, twice ? 62 : 31);
			delete_filter(id);
		}
	}
}

/* contexts for conversations, which the driver sets when they start */
static void test_flows(void)
{
	UINT64 datagram, flow, out;
	struct state before, state;
	SOCKET old = sock;
	ULONGLONG context;
	int i, len = address_size;
	USHORT old_port = port;

	CHECK(!command(IOCTL_UNREGISTER, NULL, 0, NULL, 0));
	register_callouts(2, 0, 1 << (L_DATAGRAM4 + v6));
	before = get_state();
	datagram = add_transport_filter(L_DATAGRAM4, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);
	out = add_transport_filter(L_TRANSPORT_OUT4, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);

	/* a callout that wants to have a context isn't called without one */
	EXPECT("no context", "NO CONTEXT");
	CHECK(record_count == 1 && records[0].layer == (ULONG)L_TRANSPORT_OUT4 + v6, "%d", record_count);

	flow = add_transport_filter(L_FLOW4, FWP_ACTION_CALLOUT_INSPECTION, 0);
	for (i = 0; i < 3; i++) {
		sock = socket(remote.ss_family, SOCK_DGRAM, 0);
		len = address_size;
		((struct sockaddr_in *)&local)->sin_port = 0;
		CHECK(!bind(sock, (struct sockaddr *)&local, len));
		CHECK(!getsockname(sock, (struct sockaddr *)&local, &len));
		port = ntohs(((struct sockaddr_in *)&local)->sin_port);

		/* already with the first packet */
		EXPECT("new flow", "NEW FLOW");
		CHECK(record_count == 3, "%d", record_count);
		if (record_count != 3)
			break;
		context = records[0].flow_context;
		CHECK(records[0].layer == (ULONG)L_DATAGRAM4 + v6 && records[0].outbound);
		CHECK(records[1].layer == (ULONG)L_TRANSPORT_OUT4 + v6);
		CHECK(records[2].layer == (ULONG)L_DATAGRAM4 + v6 && !records[2].outbound);
		CHECK(context > 0xf100, "%llx", context);
		CHECK(records[2].flow_context == context, "%llx, not %llx", records[2].flow_context, context);
		CHECK(records[1].flow_context > 0xf100 && records[1].flow_context != context, "%llx", records[1].flow_context);
		CHECK(records[1].flow == records[0].flow && records[2].flow == records[0].flow);
		EXPECT("same flow", "SAME FLOW");
		CHECK(record_count == 3 && records[0].flow_context == context, "%d", record_count);

		state = get_state();
		CHECK(state.flows - before.flows == 2 * (ULONG)(i + 1), "%lu", state.flows - before.flows);
		closesocket(sock);
		for (len = 0; len < 200 && state.flows_deleted - before.flows_deleted < 2 * (ULONG)(i + 1); len++) {
			Sleep(20);
			state = get_state();
		}
		CHECK(state.flows_deleted - before.flows_deleted == 2 * (ULONG)(i + 1), "%lu",
		      state.flows_deleted - before.flows_deleted);
	}
	CHECK(get_state().failed == before.failed, "last error %lx", get_state().last_error);
	delete_filter(flow);
	delete_filter(out);
	delete_filter(datagram);
	CHECK(!command(IOCTL_UNREGISTER, NULL, 0, NULL, 0));
	register_callouts(1, 0, 0);
	sock = old;
	port = old_port;
	((struct sockaddr_in *)&local)->sin_port = htons(port);
	EXPECT("old socket", "OLD SOCKET");
}

/* one round trip with a new connection; returns the error of connect() */
static int use_connection(const char *text, char *answer, int size)
{
	SOCKET s = socket(remote.ss_family, SOCK_STREAM, 0);
	struct timeval tv = { 1, 500000 };
	struct sockaddr_storage addr;
	int len = sizeof(addr), ret;
	u_long on = 1;
	fd_set set, error;

	answer[0] = 0;
	port = 0;
	forget_records();
	ioctlsocket(s, FIONBIO, &on);
	ret = connect(s, (struct sockaddr *)&remote, address_size) ? WSAGetLastError() : 0;
	if (ret == WSAEWOULDBLOCK) {
		FD_ZERO(&set);
		FD_SET(s, &set);
		error = set;
		ret = select(0, NULL, &set, &error, &tv);
		ret = !ret ? WSAETIMEDOUT : FD_ISSET(s, &set) ? 0 : WSAECONNREFUSED;
	}
	if (!getsockname(s, (struct sockaddr *)&addr, &len))
		port = ntohs(((struct sockaddr_in *)&addr)->sin_port);
	if (!ret) {
		on = 0;
		ioctlsocket(s, FIONBIO, &on);
		send(s, text, (int)strlen(text), 0);
		FD_ZERO(&set);
		FD_SET(s, &set);
		tv.tv_sec = 5;
		if (select(0, &set, NULL, NULL, &tv) == 1 && (len = recv(s, answer, size - 1, 0)) > 0)
			answer[len] = 0;
	}
	closesocket(s);
	return ret;
}

static void test_connection(void)
{
	static const int layers[] = { L_TRANSPORT_OUT4, L_TRANSPORT_IN4, L_DATAGRAM4 };
	int i, ret, data_in = 0, data_out = 0;
	USHORT old_port = port;
	ULONGLONG flow = 0;
	char answer[100];
	UINT64 ids[3];

	protocol = IPPROTO_TCP;
	for (i = 0; i < 3; i++)
		ids[i] = add_transport_filter(layers[i], FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);
	ret = use_connection("a connection", answer, sizeof(answer));
	CHECK(!ret && !strcmp(answer, "A CONNECTION"), "%d: %s", ret, answer);
	Sleep(100);
	get_records();
	/* at least the handshake and the data */
	CHECK(count_records(1) >= 3, "%d", count_records(1));
	CHECK(count_records(0) >= 2, "%d", count_records(0));
	for (i = 0; i < record_count; i++) {
		const struct record *r = &records[i];
		const char *name = layer_name(r->layer);

		/* these packets are not datagrams */
		CHECK(r->layer < L_DATAGRAM4, "%s", name);
		check_transport(r, &remote);
		CHECK(r->local_port == port && r->remote_port == 7, "%s: %lu %lu", name, r->local_port, r->remote_port);
		CHECK(r->transport_header_size >= 20 && r->transport_header_size <= 60, "%s: %lu", name,
		      r->transport_header_size);
		/* also after it has been closed */
		CHECK(r->flow, "%s, %d of %d", name, i, record_count);
		if (!flow)
			flow = r->flow;
		CHECK(r->flow == flow, "%s: %llx, not %llx", name, r->flow, flow);
		if (r->outbound && r->size == r->transport_header_size + 12 &&
		    !memcmp(r->data + r->transport_header_size, "a connection", 12))
			data_out++;
		if (!r->outbound && r->size == 12 && !memcmp(r->data, "A CONNECTION", 12))
			data_in++;
	}
	CHECK(data_out >= 1, "%d", data_out);
	CHECK(data_in >= 1, "%d", data_in);
	delete_filter(ids[2]);

	for (i = 0; i < 2; i++) {
		UINT64 id = add_layer_filter(layers[i] + v6, 0, 9, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK, 0, NULL);

		ret = use_connection("blocked", answer, sizeof(answer));
		CHECK(ret == WSAETIMEDOUT, "%s: %d: %s", layer_name(layers[i]), ret, answer);
		delete_filter(id);
	}
	/* a driver that sends all of it itself */
	for (i = A_CLONE; i <= A_DEEP_CLONE; i++) {
		UINT64 a = add_layer_filter(L_TRANSPORT_OUT4 + v6, 0, 9, FWP_ACTION_CALLOUT_TERMINATING, i, 0, NULL);
		UINT64 b = add_layer_filter(L_TRANSPORT_IN4 + v6, 0, 9, FWP_ACTION_CALLOUT_TERMINATING, i, 0, NULL);
		struct state before = get_state();

		ret = use_connection("through the driver", answer, sizeof(answer));
		CHECK(!ret && !strcmp(answer, "THROUGH THE DRIVER"), "%d: %s", ret, answer);
		Sleep(100);
		CHECK(get_state().injected - before.injected >= 5, "%lu", get_state().injected - before.injected);
		CHECK(get_state().failed == before.failed, "%lu, last error %lx", get_state().failed, get_state().last_error);
		delete_filter(a);
		delete_filter(b);
	}
	delete_filter(ids[0]);
	delete_filter(ids[1]);
	protocol = IPPROTO_UDP;
	port = old_port;
}

static void test_ping(void)
{
	HANDLE handle = v6 ? Icmp6CreateFile() : IcmpCreateFile();
	UINT64 in = add_transport_filter(L_TRANSPORT_IN4, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);
	UINT64 out = add_transport_filter(L_TRANSPORT_OUT4, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);
	UINT64 datagram = add_transport_filter(L_DATAGRAM4, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);
	USHORT old_port = port;
	char reply[500];
	DWORD count;
	int i, k;

	CHECK(handle != INVALID_HANDLE_VALUE);
	forget_records();
	if (v6) {
		struct sockaddr_in6 source = *(struct sockaddr_in6 *)&local, dest = *(struct sockaddr_in6 *)&remote;

		source.sin6_port = dest.sin6_port = 0;
		count = Icmp6SendEcho2(handle, NULL, NULL, NULL, &source, &dest, "ping data", 9, NULL, reply,
				       sizeof(reply), 5000);
	} else {
		count = IcmpSendEcho(handle, ((struct sockaddr_in *)&remote)->sin_addr.s_addr, "ping data", 9, NULL,
				     reply, sizeof(reply), 5000);
	}
	CHECK(count == 1, "%lu, %lu", count, GetLastError());
	IcmpCloseHandle(handle);
	protocol = v6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP;
	port = 0;
	get_records();
	/* neighbour discovery is there too */
	for (i = k = 0; i < record_count; i++)
		if (!v6 || records[i].local_port == 128 || records[i].local_port == 129)
			records[k++] = records[i];
	CHECK(k == 4, "%d", k);
	for (i = 0; i < k; i++) {
		const struct record *r = &records[i];
		const char *name = layer_name(r->layer);

		CHECK(r->outbound == (i < 2), "%s: %lu", name, r->outbound);
		CHECK(r->layer == (ULONG)(i == 1 ? L_TRANSPORT_OUT4 : i == 2 ? L_TRANSPORT_IN4 : L_DATAGRAM4) + v6, "%s", name);
		check_transport(r, &remote);
		/* the type and the code take the place of ports, and no header is taken off */
		CHECK(r->local_port == (ULONG)(v6 ? r->outbound ? 128 : 129 : r->outbound ? 8 : 0), "%s: %lu", name,
		      r->local_port);
		CHECK(!r->remote_port, "%s: %lu", name, r->remote_port);
		CHECK(!r->transport_header_size, "%s: %lu", name, r->transport_header_size);
		CHECK(r->size == 8 + 9 && !memcmp(r->data + 8, "ping data", 9), "%s: %lu", name, r->size);
		if (!v6) {
			CHECK(r->metadata & META_ICMP_ID_AND_SEQUENCE, "%s: %lx", name, r->metadata);
			CHECK(r->icmp == records[0].icmp, "%s: %lx, not %lx", name, r->icmp, records[0].icmp);
		}
	}
	delete_filter(in);
	delete_filter(out);
	delete_filter(datagram);
	protocol = IPPROTO_UDP;
	port = old_port;
}

/* packets that don't leave the machine */
static void test_loopback(void)
{
	SOCKET s = socket(remote.ss_family, SOCK_DGRAM, 0), old_sock = sock;
	struct sockaddr_storage old_remote = remote, self = { 0 };
	int len = address_size, i, layer;
	USHORT old_port = port;
	UINT64 ids[3], id;

	self.ss_family = remote.ss_family;
	if (v6)
		((struct sockaddr_in6 *)&self)->sin6_addr = in6addr_loopback;
	else
		((struct sockaddr_in *)&self)->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	CHECK(!bind(s, (struct sockaddr *)&self, len));
	CHECK(!getsockname(s, (struct sockaddr *)&self, &len));
	remote = self;
	sock = s;
	port = ntohs(((struct sockaddr_in *)&self)->sin_port);

	EXPECT("to itself", "to itself");
	ids[0] = add_transport_filter(L_TRANSPORT_OUT4, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);
	ids[1] = add_transport_filter(L_TRANSPORT_IN4, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);
	ids[2] = add_transport_filter(L_DATAGRAM4, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT);
	EXPECT("abcdef", "abcdef");
	CHECK(record_count == 4, "%d", record_count);
	for (i = 0; i < record_count; i++) {
		const struct record *r = &records[i];
		const char *name = layer_name(r->layer);

		CHECK(r->outbound == (i < 2), "%s: %lu", name, r->outbound);
		check_transport(r, &self);
		CHECK(r->flags & FWP_CONDITION_FLAG_IS_LOOPBACK, "%s: %lx", name, r->flags);
		CHECK(r->local_port == port && r->remote_port == port, "%s: %lu %lu", name, r->local_port, r->remote_port);
		CHECK(r->endpoint == records[0].endpoint, "%s", name);
	}
	for (i = 0; i < 3; i++)
		delete_filter(ids[i]);
	for (layer = L_TRANSPORT_IN4; layer <= L_TRANSPORT_OUT4; layer += 2) {
		id = add_transport_filter(layer, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK);
		EXPECT("blocked", "nothing");
		delete_filter(id);
		for (i = A_CHANGE; i <= A_DEEP_CLONE; i++) {
			struct state before = get_state();

			id = add_transport_filter(layer, FWP_ACTION_CALLOUT_TERMINATING, i);
			/* these actions absorb the original packet and inject another one, and what a
			 * driver injects into the loopback interface is dropped: see the callouts row of
			 * docs/STATUS.md.  The records and what was sent are still there to be looked at. */
			EXPECT("abcdef", "nothing");
			CHECK(record_count == 2 && records[1].state == INJECTED_BY_SELF, "%s, %d: %d", layer_name(layer), i,
			      record_count);
			CHECK(!strcmp(receive(100), "nothing"), "%s, %d: twice", layer_name(layer), i);
			check_sent("loopback", &before, 1);
			delete_filter(id);
		}
	}
	closesocket(s);
	remote = old_remote;
	sock = old_sock;
	port = old_port;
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
	RUN(test_transport_values);
	RUN(test_transport_block);
	RUN(test_transport_replace);
	RUN(test_flows);
	RUN(test_connection);
	RUN(test_ping);
	RUN(test_loopback);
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
		register_callouts(version, version == 2 ? FWP_CALLOUT_FLAG_ENABLE_COMMIT_ADD_NOTIFY : 0, 0);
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
			register_callouts(1, 0, 0);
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
