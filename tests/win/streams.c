// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Callouts of drivers for the data of connections, with teststm.sys.
 *
 *   streams64.exe [driver bits [test [number of times]]]
 *   streams64.exe <driver bits> hold <seconds> [action]	lets the driver see all connections, for tests with other programs
 *
 * Everything happens on the loopback interface.  One program has both ends of each connection, and the filters are for
 * one of them.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <mstcpip.h>
#include "wintest.h"
#include <winioctl.h>
#include <initguid.h>
#include <fwpmu.h>
#include "teststm.h"

/* fwpsk.h isn't for programs */
#define META_FLOW_HANDLE 0x2
#define RECEIVE 0x1
#define RECEIVE_EXPEDITED 0x2
#define RECEIVE_DISCONNECT 0x4
#define RECEIVE_ABORT 0x8
#define SEND 0x10000
#define SEND_EXPEDITED 0x20000
#define SEND_DISCONNECT 0x80000
#define SEND_ABORT 0x100000
#define OUT_NO_MORE_DATA 4

#define KEYS(layer) CALLOUT_KEY(layer), CALLOUT_KEY(layer + 1)
static const GUID callout_keys[LAYERS] = { KEYS(L_STREAM), KEYS(L_FLOW), KEYS(L_OTHER) };
/* heavier ones come first */
static const GUID sublayers[2] = {
	{ 0x6c737773, 0x7465, 0x7374, { 0x73, 0x74, 0x72, 0x6c, 0x61, 0x79, 0x72, 0 } },
	{ 0x6c737773, 0x7465, 0x7374, { 0x73, 0x74, 0x72, 0x6c, 0x61, 0x79, 0x72, 1 } },
};

static HANDLE device, engine;
static SC_HANDLE service;
static struct record records[MAX_RECORDS];
static int record_count;
static int v6;
static int address_size;

static int start_driver(int bits)
{
	char path[MAX_PATH];
	SERVICE_STATUS status;
	SC_HANDLE manager;

	GetModuleFileNameA(NULL, path, sizeof(path));
	sprintf(strrchr(path, '\\') + 1, "teststm%d.sys", bits);
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	CHECK(manager != NULL);
	/* left over from a run that crashed */
	if ((service = OpenServiceA(manager, "lswteststm", SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, "lswteststm", "lswteststm", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	CloseServiceHandle(manager);
	if (!service)
		return 0;
	CHECK(StartServiceA(service, 0, NULL));
	device = CreateFileW(L"\\\\.\\" TESTSTM_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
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

/* also checks that there wasn't an error in the driver */
static struct state get_state(void)
{
	struct state state = { { 0 } };

	CHECK(command(IOCTL_STATE, NULL, 0, &state, sizeof(state)) == sizeof(state));
	CHECK(!state.last_error, "%#lx, teststm.c:%lu, flags %#lx", state.last_error, state.line, state.stream_flags);
	return state;
}

/* waits until everything that the driver has injected is completed */
static void check_injections(void)
{
	struct state state;
	int i;

	for (i = 0; i < 300; i++) {
		state = get_state();
		if (state.injected == state.completed)
			break;
		Sleep(10);
	}
	CHECK(state.injected == state.completed, "%lu %lu", state.injected, state.completed);
}

static void set(struct settings settings)
{
	CHECK(!command(IOCTL_SETTINGS, &settings, sizeof(settings), NULL, 0));
}

static void get_more_records(void)
{
	DWORD size = command(IOCTL_RECORDS, NULL, 0, records + record_count, sizeof(records) - record_count * sizeof(*records));

	CHECK(size != ~0u && !(size % sizeof(*records)));
	if (size != ~0u)
		record_count += size / sizeof(*records);
}

static void forget_records(void)
{
	Sleep(30);
	command(IOCTL_RECORDS, NULL, 0, records, sizeof(records));
	record_count = 0;
}

/* the nth one of a callout with all of these flags */
static const struct record *find_record(int layer, ULONG flags, int index)
{
	static const struct record none;
	int i;

	for (i = 0; i < record_count; i++)
		if (records[i].layer == layer + v6 && (records[i].stream_flags & flags) == flags && !index--)
			return &records[i];
	return &none;
}

static const struct record *wait_record(int layer, ULONG flags, int index)
{
	const struct record *record;
	int i;

	for (i = 0; i < 300; i++) {
		record = find_record(layer, flags, index);
		if (record->filter)
			break;
		Sleep(10);
		get_more_records();
	}
	return record;
}

static int count_records(int layer, ULONG flags)
{
	int ret = 0;

	while (find_record(layer, flags, ret)->filter)
		ret++;
	return ret;
}

/* number of bytes that a callout has seen in one direction */
static ULONG count_bytes(int layer, ULONG flags)
{
	const struct record *record;
	ULONG ret = 0;
	int i;

	for (i = 0; (record = find_record(layer, flags, i))->filter; i++)
		ret += record->size;
	return ret;
}

/*
 * filters
 */

static const GUID *layer_key(int layer)
{
	static const GUID *const layers[LAYERS] = {
		&FWPM_LAYER_STREAM_V4, &FWPM_LAYER_STREAM_V6,
		&FWPM_LAYER_ALE_FLOW_ESTABLISHED_V4, &FWPM_LAYER_ALE_FLOW_ESTABLISHED_V6,
		&FWPM_LAYER_STREAM_V4, &FWPM_LAYER_STREAM_V6,
	};

	return layers[layer];
}

static void open_engine(void)
{
	FWPM_SESSION0 session = { .flags = FWPM_SESSION_FLAG_DYNAMIC };
	DWORD err;
	int i;

	err = FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, &session, &engine);
	CHECK(!err, "%lx", err);
	for (i = 0; i < 2; i++) {
		FWPM_SUBLAYER0 sublayer = { .subLayerKey = sublayers[i], .weight = 0x200 - i };

		sublayer.displayData.name = (WCHAR *)L"lsw test";
		err = FwpmSubLayerAdd0(engine, &sublayer, NULL);
		CHECK(!err, "%lx", err);
	}
	for (i = 0; i < LAYERS; i++) {
		FWPM_CALLOUT0 callout = { .calloutKey = callout_keys[i], .applicableLayer = *layer_key(i) };

		callout.displayData.name = (WCHAR *)L"lsw test";
		err = FwpmCalloutAdd0(engine, &callout, NULL, NULL);
		CHECK(!err, "layer %d: %lx", i, err);
	}
}

/* a filter for the side of a connection whose other end has this port, or, with a negative number, the other side, or for
 * everything */
static UINT64 add_filter_to(int sublayer, int layer, int weight, UINT32 type, ULONG action, int port, int direction)
{
	FWPM_FILTER_CONDITION0 conditions[2] = { { { 0 } } };
	FWPM_FILTER0 filter = { { 0 } };
	UINT64 ret = 0;
	DWORD err;

	conditions[0].fieldKey = port < 0 ? FWPM_CONDITION_IP_LOCAL_PORT : FWPM_CONDITION_IP_REMOTE_PORT;
	conditions[0].matchType = FWP_MATCH_EQUAL;
	conditions[0].conditionValue.type = FWP_UINT16;
	conditions[0].conditionValue.uint16 = abs(port);
	conditions[1].fieldKey = FWPM_CONDITION_DIRECTION;
	conditions[1].matchType = FWP_MATCH_EQUAL;
	conditions[1].conditionValue.type = FWP_UINT32;
	conditions[1].conditionValue.uint32 = direction;
	filter.displayData.name = (WCHAR *)L"lsw test";
	filter.layerKey = *layer_key(layer + v6);
	filter.subLayerKey = sublayers[sublayer];
	filter.weight.type = FWP_UINT8;
	filter.weight.uint8 = weight;
	filter.numFilterConditions = !port ? 0 : direction == -1 ? 1 : 2;
	filter.filterCondition = conditions;
	filter.action.type = type;
	if (type & FWP_ACTION_FLAG_CALLOUT)
		filter.action.calloutKey = callout_keys[layer + v6];
	filter.rawContext = action;
	err = FwpmFilterAdd0(engine, &filter, NULL, &ret);
	CHECK(!err, "layer %d: %lx", layer, err);
	return ret;
}

static UINT64 add_filter(ULONG action, int port)
{
	return add_filter_to(0, L_STREAM, 5, FWP_ACTION_CALLOUT_UNKNOWN, action, port, -1);
}

static UINT64 inspect(int port)
{
	return add_filter_to(0, L_STREAM, 9, FWP_ACTION_CALLOUT_INSPECTION, A_CONTINUE, port, -1);
}

static void delete_filter(UINT64 id)
{
	DWORD err = FwpmFilterDeleteById0(engine, id);

	CHECK(!err, "%lx", err);
}

/*
 * sockets
 */

static struct sockaddr_storage loopback(int port)
{
	struct sockaddr_storage ret = { 0 };

	if (v6) {
		struct sockaddr_in6 *addr = (struct sockaddr_in6 *)&ret;

		addr->sin6_family = AF_INET6;
		addr->sin6_addr.s6_addr[15] = 1;
		addr->sin6_port = htons(port);
	} else {
		struct sockaddr_in *addr = (struct sockaddr_in *)&ret;

		addr->sin_family = AF_INET;
		addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr->sin_port = htons(port);
	}
	return ret;
}

static int is_loopback(const UCHAR *address)
{
	struct sockaddr_storage addr = loopback(0);

	return v6 ? !memcmp(address, &((struct sockaddr_in6 *)&addr)->sin6_addr, 16)
		  : !memcmp(address, &((struct sockaddr_in *)&addr)->sin_addr, 4);
}

static void set_timeout(SOCKET s)
{
	DWORD timeout = 20000;

	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char *)&timeout, sizeof(timeout));
}

static int local_port(SOCKET s)
{
	struct sockaddr_storage addr;
	int len = sizeof(addr);

	return getsockname(s, (struct sockaddr *)&addr, &len) ? 0 : ntohs(((struct sockaddr_in *)&addr)->sin_port);
}

static int peer_port(SOCKET s)
{
	struct sockaddr_storage addr;
	int len = sizeof(addr);

	return getpeername(s, (struct sockaddr *)&addr, &len) ? 0 : ntohs(((struct sockaddr_in *)&addr)->sin_port);
}

static SOCKET make_listener(int *port)
{
	struct sockaddr_storage addr = loopback(0);
	SOCKET s = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);

	CHECK(s != INVALID_SOCKET);
	CHECK(!bind(s, (struct sockaddr *)&addr, address_size));
	CHECK(!listen(s, 5));
	*port = local_port(s);
	return s;
}

static SOCKET listener;
static int server_port;

/* a connection to our own listener */
static int make_connection(SOCKET *client, SOCKET *server)
{
	struct sockaddr_storage addr = loopback(server_port);

	*client = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
	CHECK(!connect(*client, (struct sockaddr *)&addr, address_size), "%d", WSAGetLastError());
	*server = accept(listener, NULL, NULL);
	CHECK(*server != INVALID_SOCKET, "%d", WSAGetLastError());
	set_timeout(*client);
	set_timeout(*server);
	return *server != INVALID_SOCKET;
}

static void send_text(SOCKET s, const char *text)
{
	int len = strlen(text), ret = send(s, text, len, 0);

	CHECK(ret == len, "%d %d", ret, WSAGetLastError());
}

/* reads until there is so much, or until the end if the text is shorter */
static void check_text(int line, SOCKET s, const char *expect, int is_end)
{
	char buffer[4096];
	int len = strlen(expect), pos = 0, ret = 1;

	while (pos < len && (ret = recv(s, buffer + pos, len - pos, 0)) > 0)
		pos += ret;
	buffer[max(pos, 0)] = 0;
	CHECK(pos == len && !strcmp(buffer, expect), "line %d: \"%.80s\" instead of \"%.80s\", error %d", line, buffer, expect,
	      ret < 0 ? WSAGetLastError() : 0);
	if (is_end) {
		ret = recv(s, buffer, sizeof(buffer), 0);
		CHECK(!ret, "line %d: %d %d", line, ret, ret < 0 ? WSAGetLastError() : 0);
	}
}
#define EXPECT(s, text) check_text(__LINE__, s, text, 0)
#define EXPECT_ALL(s, text) check_text(__LINE__, s, text, 1)

/* there is nothing to read for a while */
static int is_quiet(SOCKET s, int ms)
{
	struct timeval timeout = { 0, ms * 1000 };
	fd_set set;

	FD_ZERO(&set);
	FD_SET(s, &set);
	return !select(0, &set, NULL, NULL, &timeout);
}

static void check_reset(int line, SOCKET s)
{
	char buffer[4096];
	int ret, err;

	/* what has arrived before can be there */
	while ((ret = recv(s, buffer, sizeof(buffer), 0)) > 0) {}
	err = ret ? WSAGetLastError() : 0;
	CHECK(ret == -1 && (err == WSAECONNRESET || err == WSAECONNABORTED), "line %d: %d %d", line, ret, err);
}
#define EXPECT_RESET(s) check_reset(__LINE__, s)

static void close_hard(SOCKET s)
{
	struct linger linger = { 1, 0 };

	CHECK(!setsockopt(s, SOL_SOCKET, SO_LINGER, (char *)&linger, sizeof(linger)));
	closesocket(s);
}

/*
 * tests
 */

static void test_inspection(void)
{
	const struct record *record;
	struct state before, state;
	SOCKET client, server;
	UINT64 id, id2;
	int port;

	id = inspect(server_port);
	forget_records();
	before = get_state();
	if (!make_connection(&client, &server))
		return;
	port = local_port(client);
	CHECK(peer_port(client) == server_port && peer_port(server) == port);

	send_text(client, "hello");
	EXPECT(server, "hello");
	record = wait_record(L_STREAM, SEND, 0);
	CHECK(record->filter == id && record->flow, "%lld %lld", record->filter, record->flow);
	CHECK(record->metadata & META_FLOW_HANDLE, "%lx", record->metadata);
	CHECK(record->irql == 2, "%lu", record->irql);
	CHECK(record->stream_flags == SEND, "%lx", record->stream_flags);
	CHECK(record->size == 5 && record->chain_size == 5 && !memcmp(record->data, "hello", 5), "%lu %lu", record->size,
	      record->chain_size);
	CHECK(!record->missed && !record->context && !(record->out_flags & OUT_NO_MORE_DATA));
	CHECK(record->type_before == FWP_ACTION_CONTINUE && record->rights_before == 1, "%lx %lx", record->type_before,
	      record->rights_before);
	CHECK(record->local_port == (ULONG)port && record->remote_port == (ULONG)server_port, "%lu %lu", record->local_port,
	      record->remote_port);
	CHECK(is_loopback(record->local) && is_loopback(record->remote));
	CHECK(record->direction == FWP_DIRECTION_OUTBOUND && record->address_type == 1 && record->compartment == 1, "%lu %lu %lu",
	      record->direction, record->address_type, record->compartment);
	CHECK(record->flags & FWP_CONDITION_FLAG_IS_LOOPBACK, "%lx", record->flags);

	send_text(server, "welcome");
	EXPECT(client, "welcome");
	record = wait_record(L_STREAM, RECEIVE, 0);
	CHECK((record->stream_flags & ~0x10u) == RECEIVE && record->size == 7 && !memcmp(record->data, "welcome", 7), "%lx %lu",
	      record->stream_flags, record->size);
	CHECK(record->direction == FWP_DIRECTION_INBOUND && record->flow == find_record(L_STREAM, SEND, 0)->flow);
	CHECK(record->local_port == (ULONG)port && record->remote_port == (ULONG)server_port);

	/* one end after the other */
	shutdown(client, SD_SEND);
	EXPECT_ALL(server, "");
	record = wait_record(L_STREAM, SEND | SEND_DISCONNECT, 0);
	CHECK(record->stream_flags == (SEND | SEND_DISCONNECT) && !record->size, "%lx %lu", record->stream_flags, record->size);
	send_text(server, "still there");
	EXPECT(client, "still there");
	closesocket(server);
	EXPECT_ALL(client, "");
	record = wait_record(L_STREAM, RECEIVE | RECEIVE_DISCONNECT, 0);
	CHECK(record->filter && !record->size, "%lx %lu", record->stream_flags, record->size);
	closesocket(client);
	Sleep(50);
	get_more_records();
	CHECK(record_count == 5, "%d", record_count);
	state = get_state();
	CHECK(state.calls - before.calls == 5, "%lu", state.calls - before.calls);
	delete_filter(id);

	/* the other end, for only one direction */
	id = add_filter_to(0, L_STREAM, 9, FWP_ACTION_CALLOUT_INSPECTION, A_CONTINUE, -server_port, FWP_DIRECTION_INBOUND);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	port = local_port(client);
	CHECK(peer_port(server) == port && local_port(server) == server_port);
	send_text(server, "from server");
	EXPECT(client, "from server");
	send_text(client, "from client");
	EXPECT(server, "from client");
	record = wait_record(L_STREAM, RECEIVE, 0);
	CHECK(record->size == 11 && !memcmp(record->data, "from client", 11), "%lu", record->size);
	CHECK(record->local_port == (ULONG)server_port && record->remote_port == (ULONG)port);
	closesocket(client);
	EXPECT_ALL(server, "");
	closesocket(server);
	wait_record(L_STREAM, RECEIVE_DISCONNECT, 0);
	CHECK(!count_records(L_STREAM, SEND) && count_records(L_STREAM, RECEIVE) == 2);
	delete_filter(id);

	/* both ends have a driver */
	id = inspect(server_port);
	id2 = add_filter_to(0, L_OTHER, 9, FWP_ACTION_CALLOUT_INSPECTION, A_CONTINUE, -server_port, -1);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "one");
	EXPECT(server, "one");
	send_text(server, "two");
	EXPECT(client, "two");
	closesocket(client);
	EXPECT_ALL(server, "");
	closesocket(server);
	wait_record(L_OTHER, RECEIVE_DISCONNECT, 0);
	CHECK(count_bytes(L_STREAM, SEND) == 3 && count_bytes(L_STREAM, RECEIVE) == 3);
	CHECK(count_bytes(L_OTHER, SEND) == 3 && count_bytes(L_OTHER, RECEIVE) == 3);
	delete_filter(id);
	delete_filter(id2);

	/* no filter, no driver */
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "secret");
	EXPECT(server, "secret");
	closesocket(client);
	closesocket(server);
	Sleep(50);
	get_more_records();
	CHECK(!record_count, "%d", record_count);
}

/* lots of data in both directions at once */

#define BULK_SIZE 0x300000

struct bulk {
	SOCKET s;
	int is_client;
	int sent, received, errors, chunk;
	int send_error;
};

static BYTE bulk_byte(int is_client, int pos)
{
	return (pos * 7 + (pos >> 8) * 13 + (pos >> 16) * 31 + is_client) & 0xff;
}

static DWORD WINAPI bulk_sender(void *arg)
{
	struct bulk *bulk = arg;
	BYTE *buffer = malloc(bulk->chunk);
	int i, len, ret;

	while (bulk->sent < BULK_SIZE) {
		len = min(bulk->chunk, BULK_SIZE - bulk->sent);
		for (i = 0; i < len; i++)
			buffer[i] = bulk_byte(bulk->is_client, bulk->sent + i);
		if ((ret = send(bulk->s, (char *)buffer, len, 0)) <= 0) {
			bulk->send_error = ret ? WSAGetLastError() : -1;
			break;
		}
		bulk->sent += ret;
	}
	shutdown(bulk->s, SD_SEND);
	free(buffer);
	return 0;
}

static DWORD WINAPI bulk_receiver(void *arg)
{
	struct bulk *bulk = arg;
	static const int size = 50000;
	BYTE *buffer = malloc(size);
	int i, ret;

	while ((ret = recv(bulk->s, (char *)buffer, size, 0)) > 0) {
		for (i = 0; i < ret; i++)
			bulk->errors += buffer[i] != bulk_byte(!bulk->is_client, bulk->received + i);
		bulk->received += ret;
	}
	if (ret)
		bulk->errors++;
	free(buffer);
	return 0;
}

static void run_bulk(const char *name)
{
	struct bulk sides[2] = { { .is_client = 1, .chunk = 70000 }, { .is_client = 0, .chunk = 3000 } };
	HANDLE threads[4];
	DWORD ret;
	int i;

	if (!make_connection(&sides[0].s, &sides[1].s))
		return;
	for (i = 0; i < 2; i++) {
		threads[i] = CreateThread(NULL, 0, bulk_sender, &sides[i], 0, NULL);
		threads[i + 2] = CreateThread(NULL, 0, bulk_receiver, &sides[i], 0, NULL);
	}
	ret = WaitForMultipleObjects(4, threads, TRUE, 120000);
	CHECK(!ret, "%s: %lu", name, ret);
	for (i = 0; i < 2; i++) {
		CHECK(sides[i].sent == BULK_SIZE && sides[i].received == BULK_SIZE && !sides[i].errors, "%s: %d %d %d, send() %d", name,
		      sides[i].sent, sides[i].received, sides[i].errors, sides[i].send_error);
		closesocket(sides[i].s);
	}
	for (i = 0; i < 4; i++)
		CloseHandle(threads[i]);
}

static void test_bulk(void)
{
	struct state before, after;
	UINT64 id, id2;

	id = inspect(server_port);
	before = get_state();
	run_bulk("inspection");
	after = get_state();
	CHECK(after.bytes[0] - before.bytes[0] == BULK_SIZE && after.bytes[1] - before.bytes[1] == BULK_SIZE, "%lld %lld",
	      after.bytes[0] - before.bytes[0], after.bytes[1] - before.bytes[1]);

	set((struct settings){ .count = 12345 });
	id2 = add_filter(A_PIECES, server_port);
	run_bulk("pieces");
	delete_filter(id2);

	set((struct settings){ .count = 200000 });
	id2 = add_filter(A_NEED, server_port);
	run_bulk("need");
	delete_filter(id2);

	set((struct settings){ 0 });
	id2 = add_filter(A_LATER, server_port);
	run_bulk("later");
	check_injections();
	delete_filter(id2);
	delete_filter(id);

	/* text that isn't there */
	set((struct settings){ .find = "\1\2\3\4", .replace = "x" });
	id = add_filter(A_REPLACE, server_port);
	id2 = add_filter_to(1, L_OTHER, 5, FWP_ACTION_CALLOUT_TERMINATING, A_LATER, server_port, -1);
	run_bulk("replace and later");
	check_injections();
	delete_filter(id);
	delete_filter(id2);
}

/* A callout that has decided about a part sees exactly the rest next, even if there is more by then. */
static void test_rest(void)
{
	static const char text[] = "012345678901234567890123456789";
	const struct record *record;
	char expected[20 * 30 + 1] = "";
	SOCKET client, server;
	ULONG size, seen = 0;
	UINT64 id, id2;
	int i, merged = 0;

	/* the first callout collects something, and the second one gets it bit by bit while it is busy */
	set((struct settings){ .count = 3, .delay = 60, .gap = 5 });
	id = add_filter_to(0, L_OTHER, 5, FWP_ACTION_CALLOUT_TERMINATING, A_LATER, server_port, -1);
	id2 = add_filter_to(1, L_STREAM, 5, FWP_ACTION_CALLOUT_TERMINATING, A_SLOW_PIECES, server_port, -1);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	for (i = 0; i < 20; i++) {
		send_text(client, text);
		strcat(expected, text);
		Sleep(2);
	}
	shutdown(client, SD_SEND);
	EXPECT_ALL(server, expected);
	wait_record(L_STREAM, SEND_DISCONNECT, 0);
	for (i = 0, size = 0; (record = find_record(L_STREAM, SEND, i))->filter; i++) {
		if (size > 3) {
			CHECK(record->size == size - 3, "%d: %lu after %lu", i, record->size, size);
		} else if (record->size > 30) {
			merged++;
		}
		size = record->size;
		seen += min(size, 3);
	}
	CHECK(seen == strlen(expected), "%lu", seen);
	/* otherwise there never was more, and this says nothing */
	CHECK(merged, "%d", i);
	closesocket(client);
	closesocket(server);
	check_injections();
	delete_filter(id2);

	/* but it can ask for more */
	set((struct settings){ .count = 5 });
	id2 = add_filter_to(1, L_STREAM, 5, FWP_ACTION_CALLOUT_TERMINATING, A_NEED, server_port, -1);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "abc");
	CHECK(is_quiet(server, 50));
	send_text(client, "defg");
	EXPECT(server, "abcdefg");
	get_more_records();
	CHECK(count_records(L_STREAM, SEND) == 2, "%d", count_records(L_STREAM, SEND));
	CHECK(find_record(L_STREAM, SEND, 1)->size == 7, "%lu", find_record(L_STREAM, SEND, 1)->size);
	closesocket(client);
	closesocket(server);
	check_injections();
	delete_filter(id2);
	delete_filter(id);
}

static void test_changes(void)
{
	const struct record *record;
	SOCKET client, server;
	UINT64 id, id2;
	ULONG i, count, seen;

	/* the driver changes text while it is called */
	set((struct settings){ .find = "cat", .replace = "tiger" });
	id = add_filter(A_REPLACE, server_port);
	if (!make_connection(&client, &server))
		return;
	send_text(client, "cat, dog and cat.");
	EXPECT(server, "tiger, dog and tiger.");
	send_text(server, "a ca");
	EXPECT(client, "a ");
	CHECK(is_quiet(client, 100));
	send_text(server, "t and a ca");
	EXPECT(client, "tiger and a ");
	send_text(server, "r with a c");
	EXPECT(client, "car with a ");
	/* it doesn't get more */
	closesocket(server);
	EXPECT_ALL(client, "c");
	closesocket(client);
	check_injections();
	delete_filter(id);

	/* and later, from its own thread */
	set((struct settings){ .delay = 50 });
	id = add_filter(A_LATER, server_port);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "first ");
	send_text(client, "second");
	EXPECT(server, "first second");
	send_text(server, "back");
	shutdown(server, SD_SEND);
	EXPECT_ALL(client, "back");
	send_text(client, "last");
	closesocket(client);
	EXPECT_ALL(server, "last");
	closesocket(server);
	check_injections();
	get_more_records();
	/* it doesn't see its own data */
	CHECK(count_bytes(L_STREAM, SEND) == 16 && count_bytes(L_STREAM, RECEIVE) == 4, "%lu %lu", count_bytes(L_STREAM, SEND),
	      count_bytes(L_STREAM, RECEIVE));
	delete_filter(id);

	/* something in front of the data */
	set((struct settings){ .replace = "<start>" });
	id = add_filter(A_INSERT, server_port);
	if (!make_connection(&client, &server))
		return;
	send_text(client, "abc");
	EXPECT(server, "<start>abc");
	send_text(client, "def");
	EXPECT(server, "def");
	send_text(server, "ghi");
	EXPECT(client, "<start>ghi");
	closesocket(client);
	closesocket(server);
	check_injections();
	delete_filter(id);

	/* some of it gets lost, and a filter that comes later knows how much */
	set((struct settings){ .count = 4 });
	id = add_filter(A_BLOCK_SOME, server_port);
	id2 = add_filter_to(1, L_OTHER, 5, FWP_ACTION_CALLOUT_INSPECTION, A_CONTINUE, server_port, -1);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "0123456789");
	EXPECT(server, "456789");
	record = wait_record(L_OTHER, SEND, 0);
	CHECK(record->size == 6 && record->missed == 4 && !memcmp(record->data, "456789", 6), "%lu %lu", record->size,
	      record->missed);
	send_text(client, "abc");
	EXPECT(server, "abc");
	record = wait_record(L_OTHER, SEND, 1);
	CHECK(record->size == 3 && !record->missed, "%lu %lu", record->size, record->missed);
	CHECK(count_records(L_STREAM, SEND) == 3, "%d", count_records(L_STREAM, SEND));
	record = find_record(L_STREAM, SEND, 1);
	CHECK(record->size == 6 && !memcmp(record->data, "456789", 6), "%lu", record->size);
	closesocket(client);
	closesocket(server);
	delete_filter(id);
	delete_filter(id2);

	/* a request that never gets to the server */
	set((struct settings){ .find = "GET /bad", .replace = "403 no\n" });
	id = add_filter(A_ANSWER, server_port);
	if (!make_connection(&client, &server))
		return;
	send_text(client, "GET /good\n");
	EXPECT(server, "GET /good\n");
	send_text(server, "200 yes\n");
	EXPECT(client, "200 yes\n");
	send_text(client, "GET /bad\n");
	EXPECT(client, "403 no\n");
	CHECK(is_quiet(server, 100));
	closesocket(client);
	EXPECT_ALL(server, "");
	closesocket(server);
	delete_filter(id);

	/* the driver ends one direction */
	set((struct settings){ .find = "quit", .replace = "bye" });
	id = add_filter_to(0, L_STREAM, 5, FWP_ACTION_CALLOUT_TERMINATING, A_FINISH, server_port, FWP_DIRECTION_OUTBOUND);
	if (!make_connection(&client, &server))
		return;
	send_text(client, "abc");
	EXPECT(server, "abc");
	send_text(client, "quit");
	EXPECT_ALL(server, "bye");
	send_text(server, "so long");
	EXPECT(client, "so long");
	closesocket(server);
	EXPECT_ALL(client, "");
	closesocket(client);
	check_injections();
	delete_filter(id);

	/* it wants to see more at once */
	set((struct settings){ .count = 20 });
	id = add_filter(A_NEED, server_port);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	for (i = 0; i < 4; i++) {
		if (i)
			CHECK(is_quiet(server, 20));
		send_text(client, "12345");
	}
	EXPECT(server, "12345123451234512345");
	get_more_records();
	count = count_records(L_STREAM, SEND);
	CHECK(count >= 2 && find_record(L_STREAM, SEND, count - 1)->size == 20, "%lu %lu", count,
	      find_record(L_STREAM, SEND, count - 1)->size);
	/* and gets nothing before that */
	for (i = 1; i + 1 < count; i++)
		CHECK(find_record(L_STREAM, SEND, i)->size == 20, "%lu", find_record(L_STREAM, SEND, i)->size);
	send_text(client, "abc");
	CHECK(is_quiet(server, 50));
	shutdown(client, SD_SEND);
	EXPECT_ALL(server, "abc");
	get_more_records();
	for (i = seen = 0; i < (ULONG)count_records(L_STREAM, SEND); i++) {
		record = find_record(L_STREAM, SEND, i);
		if (record->size == 3 && (record->out_flags & OUT_NO_MORE_DATA))
			seen++;
	}
	CHECK(seen == 1, "%lu", seen);
	closesocket(client);
	closesocket(server);
	delete_filter(id);

	/* it wants to see data in small pieces */
	set((struct settings){ .count = 3 });
	id = add_filter(A_PIECES, server_port);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "0123456789");
	EXPECT(server, "0123456789");
	get_more_records();
	CHECK(count_records(L_STREAM, SEND) == 4, "%d", count_records(L_STREAM, SEND));
	for (i = 0; i < 4; i++)
		CHECK(find_record(L_STREAM, SEND, i)->size == 10 - i * 3, "%lu: %lu", i, find_record(L_STREAM, SEND, i)->size);
	closesocket(client);
	closesocket(server);
	delete_filter(id);
	test_rest();
}

static void test_decisions(void)
{
	const struct record *record;
	SOCKET client, server;
	UINT64 id, id2, id3;
	DWORD time;

	/* a break */
	set((struct settings){ .delay = 200 });
	id = add_filter(A_DEFER, server_port);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	time = GetTickCount();
	send_text(server, "one");
	CHECK(is_quiet(client, 50));
	send_text(server, "two");
	EXPECT(client, "onetwo");
	time = GetTickCount() - time;
	CHECK(time >= 150, "%lu", time);
	get_more_records();
	CHECK(find_record(L_STREAM, RECEIVE, 0)->size == 3 && find_record(L_STREAM, RECEIVE, 1)->size == 6, "%lu %lu",
	      find_record(L_STREAM, RECEIVE, 0)->size, find_record(L_STREAM, RECEIVE, 1)->size);
	/* only what is received has to wait */
	send_text(client, "three");
	EXPECT(server, "three");
	closesocket(client);
	closesocket(server);
	/* it doesn't lose data when the driver is very fast */
	set((struct settings){ 0 });
	if (!make_connection(&client, &server))
		return;
	send_text(server, "one");
	EXPECT(client, "one");
	closesocket(client);
	closesocket(server);
	delete_filter(id);

	/* the driver has seen enough */
	id = add_filter(A_ALLOW, server_port);
	id2 = add_filter_to(0, L_OTHER, 3, FWP_ACTION_CALLOUT_INSPECTION, A_CONTINUE, server_port, -1);
	id3 = add_filter_to(1, L_OTHER, 3, FWP_ACTION_CALLOUT_INSPECTION, A_CONTINUE, server_port, -1);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "one");
	EXPECT(server, "one");
	send_text(client, "two");
	EXPECT(server, "two");
	send_text(server, "three");
	EXPECT(client, "three");
	closesocket(client);
	EXPECT_ALL(server, "");
	closesocket(server);
	wait_record(L_OTHER, SEND_DISCONNECT, 0);
	CHECK(count_records(L_STREAM, 0) == 1, "%d", count_records(L_STREAM, 0));
	/* it has decided for its sublayer, but not for the other one */
	record = find_record(L_OTHER, SEND, 0);
	CHECK(record->filter == id3 && count_bytes(L_OTHER, 0) == 11, "%lu", count_bytes(L_OTHER, 0));
	delete_filter(id);
	delete_filter(id2);
	delete_filter(id3);

	/* that is also true for the end, which must not overtake what a driver still has */
	set((struct settings){ .delay = 100 });
	id = add_filter_to(0, L_OTHER, 5, FWP_ACTION_CALLOUT_TERMINATING, A_PERMIT, server_port, -1);
	id2 = add_filter_to(1, L_STREAM, 5, FWP_ACTION_CALLOUT_TERMINATING, A_LATER, server_port, -1);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "one");
	shutdown(client, SD_SEND);
	EXPECT_ALL(server, "one");
	get_more_records();
	CHECK(count_records(L_STREAM, SEND_DISCONNECT) == 1, "%d", count_records(L_STREAM, SEND_DISCONNECT));
	send_text(server, "two");
	shutdown(server, SD_SEND);
	EXPECT_ALL(client, "two");
	get_more_records();
	CHECK(count_records(L_STREAM, RECEIVE_DISCONNECT) == 1, "%d", count_records(L_STREAM, RECEIVE_DISCONNECT));
	closesocket(client);
	closesocket(server);
	check_injections();
	delete_filter(id);
	delete_filter(id2);
	set((struct settings){ 0 });

	/* the first one in a sublayer that has an opinion decides */
	id = add_filter(A_PERMIT, server_port);
	id2 = add_filter_to(0, L_OTHER, 3, FWP_ACTION_CALLOUT_UNKNOWN, A_CONTINUE, server_port, -1);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "one");
	EXPECT(server, "one");
	delete_filter(id);
	/* now it is the other one's turn */
	id = add_filter_to(1, L_STREAM, 5, FWP_ACTION_CALLOUT_UNKNOWN, A_HARD_PERMIT, server_port, -1);
	id3 = add_filter_to(1, L_OTHER, 3, FWP_ACTION_CALLOUT_INSPECTION, A_CONTINUE, server_port, -1);
	send_text(client, "two");
	EXPECT(server, "two");
	get_more_records();
	CHECK(count_records(L_OTHER, SEND) == 1 && !memcmp(find_record(L_OTHER, SEND, 0)->data, "two", 3), "%d",
	      count_records(L_OTHER, SEND));
	CHECK(find_record(L_OTHER, SEND, 0)->filter == id2 && find_record(L_OTHER, SEND, 0)->missed == 3, "%lu",
	      find_record(L_OTHER, SEND, 0)->missed);
	delete_filter(id2);
	delete_filter(id3);
	/* what a filter has let through for good looks like that to others */
	id2 = add_filter_to(0, L_STREAM, 5, FWP_ACTION_CALLOUT_UNKNOWN, A_HARD_PERMIT, server_port, -1);
	id3 = add_filter_to(1, L_OTHER, 7, FWP_ACTION_CALLOUT_INSPECTION, A_CONTINUE, server_port, -1);
	forget_records();
	send_text(client, "three");
	EXPECT(server, "three");
	get_more_records();
	record = find_record(L_OTHER, SEND, 0);
	CHECK(record->filter == id3 && record->type_before == FWP_ACTION_PERMIT && !record->rights_before, "%lx %lx",
	      record->type_before, record->rights_before);
	delete_filter(id);
	delete_filter(id2);
	delete_filter(id3);
	/* there is no filter any more, but still a connection */
	send_text(client, "four");
	EXPECT(server, "four");
	send_text(server, "five");
	EXPECT(client, "five");
	closesocket(client);
	EXPECT_ALL(server, "");
	closesocket(server);

	/* the connection is dropped */
	set((struct settings){ .find = "virus" });
	id = add_filter(A_DROP, server_port);
	if (!make_connection(&client, &server))
		return;
	send_text(client, "harmless");
	EXPECT(server, "harmless");
	send_text(client, "a virus!");
	EXPECT_RESET(server);
	EXPECT_RESET(client);
	closesocket(client);
	closesocket(server);
	delete_filter(id);
	/* one that only inspects can't do that */
	id = add_filter_to(0, L_STREAM, 5, FWP_ACTION_CALLOUT_INSPECTION, A_DROP, server_port, -1);
	if (!make_connection(&client, &server))
		return;
	send_text(client, "a virus!");
	EXPECT(server, "a virus!");
	closesocket(client);
	closesocket(server);
	delete_filter(id);
}

static void test_ends(void)
{
	SOCKET client, server;
	struct state before, after;
	struct flow flow;
	UINT64 id, id2;
	int i;

	id = inspect(server_port);

	/* the other side resets the connection */
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "abc");
	EXPECT(server, "abc");
	close_hard(server);
	EXPECT_RESET(client);
	closesocket(client);
	CHECK(wait_record(L_STREAM, RECEIVE_ABORT, 0)->filter == id);
	CHECK(!count_records(L_STREAM, RECEIVE_DISCONNECT) && !count_records(L_STREAM, SEND_ABORT));

	/* or we do */
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(server, "abc");
	EXPECT(client, "abc");
	close_hard(client);
	EXPECT_RESET(server);
	closesocket(server);
	CHECK(wait_record(L_STREAM, SEND_ABORT, 0)->filter == id);

	/* a program that has not read everything */
	if (!make_connection(&client, &server))
		return;
	send_text(server, "abc");
	CHECK(!is_quiet(client, 1000));
	closesocket(client);
	EXPECT_RESET(server);
	closesocket(server);

	/* data that arrives before the reset can still be read; everything is sent before the connection ends */
	if (!make_connection(&client, &server))
		return;
	send_text(client, "all of this");
	closesocket(client);
	EXPECT_ALL(server, "all of this");
	closesocket(server);

	/* sending to somebody who has gone */
	if (!make_connection(&client, &server))
		return;
	closesocket(server);
	EXPECT_ALL(client, "");
	for (i = 0; i < 100 && send(client, "abc", 3, 0) == 3; i++)
		Sleep(10);
	CHECK(i < 100 && (WSAGetLastError() == WSAECONNRESET || WSAGetLastError() == WSAECONNABORTED), "%d %d", i, WSAGetLastError());
	closesocket(client);

	/* the driver ends it for both */
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "abc");
	EXPECT(server, "abc");
	flow.id = wait_record(L_STREAM, SEND, 0)->flow;
	CHECK(!command(IOCTL_ABORT, &flow, sizeof(flow), NULL, 0), "%lu", GetLastError());
	EXPECT_RESET(client);
	EXPECT_RESET(server);
	closesocket(client);
	closesocket(server);
	delete_filter(id);

	/* a context belongs to a connection, and to the layer with the data */
	set((struct settings){ .context = 77, .delay = 100 });
	id = add_filter_to(0, L_FLOW, 5, FWP_ACTION_CALLOUT_TERMINATING, A_CONTEXT, server_port, -1);
	id2 = add_filter(A_LATER, server_port);
	forget_records();
	before = get_state();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "abc");
	closesocket(client);
	EXPECT_ALL(server, "abc");
	closesocket(server);
	CHECK(wait_record(L_STREAM, SEND_DISCONNECT, 0)->context == 77);
	CHECK(find_record(L_FLOW, 0, 0)->flow == find_record(L_STREAM, SEND, 0)->flow);
	for (i = 0; i < 200; i++) {
		after = get_state();
		if (after.deleted_contexts != before.deleted_contexts)
			break;
		Sleep(10);
	}
	CHECK(after.deleted_contexts - before.deleted_contexts == 1 && after.last_deleted == 77, "%lu %lu",
	      after.deleted_contexts - before.deleted_contexts, after.last_deleted);
	delete_filter(id);
	delete_filter(id2);
}

/* a program doesn't notice that its socket is a special one */
static void test_sockets(void)
{
	static const GUID connectex_guid = WSAID_CONNECTEX, acceptex_guid = WSAID_ACCEPTEX;
	struct sockaddr_storage addr = loopback(server_port), any = { 0 };
	LPFN_CONNECTEX connectex = NULL;
	LPFN_ACCEPTEX acceptex = NULL;
	struct tcp_keepalive keepalive = { 1, 60000, 1000 }, off = { 0 };
	WSANETWORKEVENTS events;
	SOCKET client, server;
	OVERLAPPED ov = { 0 }, ov2 = { 0 };
	char buffer[200], path[MAX_PATH];
	WSAPROTOCOL_INFOW info;
	struct linger linger;
	int value, len, ret;
	DWORD size, flags, i;
	WSABUF buf = { sizeof(buffer), buffer };
	HANDLE event, file;
	WSAPOLLFD pollfd;
	u_long avail;
	UINT64 id, id2;

	id = inspect(server_port);
	id2 = add_filter_to(0, L_OTHER, 5, FWP_ACTION_CALLOUT_INSPECTION, A_CONTINUE, -server_port, -1);
	forget_records();
	if (!make_connection(&client, &server))
		return;

#define GET(level, option) (len = sizeof(value), value = -1, getsockopt(client, level, option, (char *)&value, &len))
#define SET(level, option, new) (value = new, setsockopt(client, level, option, (char *)&value, sizeof(value)))
	CHECK(!GET(IPPROTO_TCP, TCP_NODELAY) && !(value & 0xff), "%d", value);
	CHECK(!SET(IPPROTO_TCP, TCP_NODELAY, 1), "%d", WSAGetLastError());
	CHECK(!GET(IPPROTO_TCP, TCP_NODELAY) && (value & 0xff), "%d", value);
	CHECK(!GET(SOL_SOCKET, SO_KEEPALIVE) && !(value & 0xff), "%d", value);
	CHECK(!SET(SOL_SOCKET, SO_KEEPALIVE, 1));
	CHECK(!GET(SOL_SOCKET, SO_KEEPALIVE) && (value & 0xff), "%d", value);
	CHECK(!SET(SOL_SOCKET, SO_RCVBUF, 30000));
	CHECK(!GET(SOL_SOCKET, SO_RCVBUF) && value == 30000, "%d", value);
	CHECK(!SET(SOL_SOCKET, SO_SNDBUF, 40000));
	CHECK(!GET(SOL_SOCKET, SO_SNDBUF) && value == 40000, "%d", value);
	CHECK(!GET(SOL_SOCKET, SO_ERROR) && !value, "%d", value);
	CHECK(!GET(SOL_SOCKET, SO_TYPE) && value == SOCK_STREAM, "%d", value);
	CHECK(!SET(v6 ? IPPROTO_IPV6 : IPPROTO_IP, v6 ? IPV6_UNICAST_HOPS : IP_TTL, 33), "%d", WSAGetLastError());
	CHECK(!GET(v6 ? IPPROTO_IPV6 : IPPROTO_IP, v6 ? IPV6_UNICAST_HOPS : IP_TTL) && value == 33, "%d", value);
	if (!v6) {
		CHECK(!SET(IPPROTO_IP, IP_DONTFRAGMENT, 1), "%d", WSAGetLastError());
		CHECK(!GET(IPPROTO_IP, IP_DONTFRAGMENT) && (value & 0xff) == 1, "%d", value);
	}
	CHECK(!WSAIoctl(client, SIO_KEEPALIVE_VALS, &keepalive, sizeof(keepalive), NULL, 0, &size, NULL, NULL), "%d",
	      WSAGetLastError());
	CHECK(!WSAIoctl(client, SIO_KEEPALIVE_VALS, &off, sizeof(off), NULL, 0, &size, NULL, NULL), "%d", WSAGetLastError());
	len = sizeof(info);
	CHECK(!getsockopt(client, SOL_SOCKET, SO_PROTOCOL_INFOW, (char *)&info, &len) && info.iProtocol == IPPROTO_TCP, "%d",
	      info.iProtocol);
	len = sizeof(linger);
	CHECK(!getsockopt(client, SOL_SOCKET, SO_LINGER, (char *)&linger, &len) && !linger.l_onoff);
	len = sizeof(any);
	CHECK(!getpeername(client, (struct sockaddr *)&any, &len) && len == address_size && !memcmp(&any, &addr, 8));
	ret = connect(client, (struct sockaddr *)&addr, address_size);
	CHECK(ret == -1 && WSAGetLastError() == WSAEISCONN, "%d %d", ret, WSAGetLastError());

	/* different ways to wait */
	pollfd.fd = client;
	pollfd.events = POLLIN | POLLOUT;
	CHECK(WSAPoll(&pollfd, 1, 0) == 1 && pollfd.revents == POLLOUT, "%x", pollfd.revents);
	event = WSACreateEvent();
	CHECK(!WSAEventSelect(client, event, FD_READ | FD_WRITE | FD_CLOSE));
	CHECK(!WaitForSingleObject(event, 1000));
	CHECK(!WSAEnumNetworkEvents(client, event, &events) && events.lNetworkEvents == FD_WRITE, "%lx", events.lNetworkEvents);
	send_text(server, "event");
	CHECK(!WaitForSingleObject(event, 5000));
	CHECK(!WSAEnumNetworkEvents(client, event, &events) && events.lNetworkEvents == FD_READ, "%lx", events.lNetworkEvents);
	CHECK(!ioctlsocket(client, FIONREAD, &avail) && avail == 5, "%lu", avail);
	ret = recv(client, buffer, sizeof(buffer), MSG_PEEK);
	CHECK(ret == 5, "%d", ret);
	ret = recv(client, buffer, sizeof(buffer), 0);
	CHECK(ret == 5 && !memcmp(buffer, "event", 5), "%d", ret);
	ret = recv(client, buffer, sizeof(buffer), 0);
	CHECK(ret == -1 && WSAGetLastError() == WSAEWOULDBLOCK, "%d %d", ret, WSAGetLastError());
	CHECK(!WSAEventSelect(client, event, 0));
	avail = 0;
	CHECK(!ioctlsocket(client, FIONBIO, &avail));

	/* asynchronous reading, and several buffers */
	ov.hEvent = event;
	ResetEvent(event);
	flags = 0;
	ret = WSARecv(client, &buf, 1, &size, &flags, &ov, NULL);
	CHECK(ret == -1 && WSAGetLastError() == WSA_IO_PENDING, "%d %d", ret, WSAGetLastError());
	{
		WSABUF parts[3] = { { 3, (char *)"abc" }, { 0, NULL }, { 4, (char *)"defg" } };

		CHECK(!WSASend(server, parts, 3, &size, 0, NULL, NULL) && size == 7, "%lu", size);
	}
	CHECK(!WaitForSingleObject(event, 5000));
	CHECK(WSAGetOverlappedResult(client, &ov, &size, FALSE, &flags) && size == 7 && !memcmp(buffer, "abcdefg", 7), "%lu", size);

	/* a file */
	GetTempPathA(sizeof(path), path);
	strcat(path, "lswstream.txt");
	file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
	for (i = 0; i < 5000; i++)
		WriteFile(file, "0123456789", 10, &size, NULL);
	SetFilePointer(file, 0, NULL, FILE_BEGIN);
	CHECK(TransmitFile(client, file, 0, 0, NULL, NULL, 0), "%d", WSAGetLastError());
	for (i = 0; i < 50000; i += ret) {
		if ((ret = recv(server, buffer, min(sizeof(buffer), 50000 - i), 0)) <= 0)
			break;
		CHECK(buffer[0] == (char)('0' + i % 10) && buffer[ret - 1] == (char)('0' + (i + ret - 1) % 10));
	}
	CHECK(i == 50000, "%lu", i);
	CloseHandle(file);

	/* urgent data */
	ret = send(server, "!", 1, MSG_OOB);
	CHECK(ret == 1, "%d", ret);
	CHECK(wait_record(L_STREAM, RECEIVE | RECEIVE_EXPEDITED, 0)->size == 1);
	for (i = 0; i < 200; i++) {
		if ((ret = recv(client, buffer, 1, MSG_OOB)) == 1)
			break;
		Sleep(10);
	}
	CHECK(ret == 1 && buffer[0] == '!', "%d %d", ret, WSAGetLastError());
	send_text(server, "after");
	EXPECT(client, "after");
	/* the end is a message as well */
	CHECK(!WSAEventSelect(client, event, FD_READ | FD_CLOSE));
	ResetEvent(event);
	closesocket(server);
	CHECK(!WaitForSingleObject(event, 5000));
	CHECK(!WSAEnumNetworkEvents(client, event, &events) && (events.lNetworkEvents & FD_CLOSE), "%lx", events.lNetworkEvents);
	closesocket(client);

	/* other ways to get a connection */
	client = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
	server = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
	WSAIoctl(client, SIO_GET_EXTENSION_FUNCTION_POINTER, (void *)&connectex_guid, sizeof(connectex_guid), &connectex,
		 sizeof(connectex), &size, NULL, NULL);
	WSAIoctl(client, SIO_GET_EXTENSION_FUNCTION_POINTER, (void *)&acceptex_guid, sizeof(acceptex_guid), &acceptex,
		 sizeof(acceptex), &size, NULL, NULL);
	any = loopback(0);
	CHECK(!bind(client, (struct sockaddr *)&any, address_size));
	forget_records();
	memset(&ov, 0, sizeof(ov));
	ov.hEvent = event;
	ResetEvent(event);
	ov2.hEvent = WSACreateEvent();
	ret = acceptex(listener, server, buffer, 5, 80, 80, &size, &ov);
	CHECK(!ret && WSAGetLastError() == ERROR_IO_PENDING, "%d %d", ret, WSAGetLastError());
	ret = connectex(client, (struct sockaddr *)&addr, address_size, (void *)"hello", 5, &size, &ov2);
	CHECK(ret || WSAGetLastError() == ERROR_IO_PENDING, "%d %d", ret, WSAGetLastError());
	CHECK(!WaitForSingleObject(ov2.hEvent, 5000) && !WaitForSingleObject(event, 5000));
	CHECK(WSAGetOverlappedResult(client, &ov2, &size, FALSE, &flags) && size == 5, "%lu", size);
	CHECK(WSAGetOverlappedResult(listener, &ov, &size, FALSE, &flags) && size == 5 && !memcmp(buffer, "hello", 5), "%lu", size);
	CHECK(!setsockopt(client, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0));
	CHECK(!setsockopt(server, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, (char *)&listener, sizeof(listener)));
	CHECK(peer_port(server) == local_port(client) && peer_port(client) == server_port);
	set_timeout(client);
	set_timeout(server);
	send_text(server, "ex");
	EXPECT(client, "ex");
	get_more_records();
	CHECK(count_bytes(L_STREAM, SEND) == 5 && count_bytes(L_STREAM, RECEIVE) == 2 && count_bytes(L_OTHER, RECEIVE) == 5 &&
	      count_bytes(L_OTHER, SEND) == 2);
	/* another handle for it */
	{
		SOCKET copy;

		CHECK(!WSADuplicateSocketW(client, GetCurrentProcessId(), &info), "%d", WSAGetLastError());
		copy = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0, 0);
		CHECK(copy != INVALID_SOCKET);
		closesocket(client);
		send_text(copy, "copy");
		EXPECT(server, "copy");
		closesocket(copy);
		EXPECT_ALL(server, "");
	}
	closesocket(server);

	/* one that doesn't wait */
	client = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
	CHECK(!WSAEventSelect(client, event, FD_CONNECT | FD_READ | FD_WRITE));
	ret = connect(client, (struct sockaddr *)&addr, address_size);
	CHECK(ret == -1 && WSAGetLastError() == WSAEWOULDBLOCK, "%d %d", ret, WSAGetLastError());
	CHECK(!WaitForSingleObject(event, 5000));
	WSAEnumNetworkEvents(client, event, &events);
	CHECK((events.lNetworkEvents & FD_CONNECT) && !events.iErrorCode[FD_CONNECT_BIT], "%lx", events.lNetworkEvents);
	server = accept(listener, NULL, NULL);
	set_timeout(server);
	forget_records();
	send_text(client, "nonblocking");
	EXPECT(server, "nonblocking");
	send_text(server, "ok");
	CHECK(!WaitForSingleObject(event, 5000));
	get_more_records();
	CHECK(count_bytes(L_STREAM, SEND) == 11 && count_bytes(L_STREAM, RECEIVE) == 2);
	closesocket(client);
	closesocket(server);

	WSACloseEvent(event);
	WSACloseEvent(ov2.hEvent);
	delete_filter(id);
	delete_filter(id2);
}

#define MANY 40

static void test_many(void)
{
	SOCKET clients[MANY], servers[MANY];
	char text[32], expect[32];
	UINT64 id;
	int i, round;

	set((struct settings){ .find = "cat", .replace = "tiger" });
	id = add_filter(A_REPLACE, server_port);
	for (i = 0; i < MANY; i++)
		if (!make_connection(&clients[i], &servers[i]))
			return;
	for (round = 0; round < 5; round++) {
		for (i = 0; i < MANY; i++) {
			sprintf(text, "%d: cat %d", i, round);
			send_text(clients[i], text);
			send_text(servers[i], text);
		}
		for (i = MANY - 1; i >= 0; i--) {
			sprintf(expect, "%d: tiger %d", i, round);
			EXPECT(clients[i], expect);
			EXPECT(servers[i], expect);
		}
	}
	/* they end while others are being used */
	for (i = 0; i < MANY; i++) {
		if (i & 1)
			close_hard(clients[i]);
		else
			closesocket(clients[i]);
	}
	for (i = 0; i < MANY; i++) {
		if (i & 1)
			EXPECT_RESET(servers[i]);
		else
			EXPECT_ALL(servers[i], "");
		closesocket(servers[i]);
	}
	check_injections();
	delete_filter(id);
}

static void test_errors(void)
{
	SOCKET client, server;
	struct errors errors = { 0 };
	UINT64 id;

	id = inspect(server_port);
	forget_records();
	if (!make_connection(&client, &server))
		return;
	send_text(client, "abc");
	EXPECT(server, "abc");
	errors.flow = wait_record(L_STREAM, SEND, 0)->flow;
	CHECK(command(IOCTL_ERRORS, &errors, sizeof(errors), &errors, sizeof(errors)) == sizeof(errors));
	CHECK(errors.no_list < 0 && errors.wrong_direction < 0 && errors.both_directions < 0 && errors.no_flow < 0 &&
	      errors.no_completion < 0 && errors.no_handle < 0 && errors.continue_no_flow < 0, "%lx %lx %lx %lx %lx %lx %lx",
	      errors.no_list, errors.wrong_direction, errors.both_directions, errors.no_flow, errors.no_completion,
	      errors.no_handle, errors.continue_no_flow);
	/* nothing has happened */
	send_text(client, "def");
	EXPECT(server, "def");
	CHECK(is_quiet(client, 50));
	closesocket(client);
	closesocket(server);
	delete_filter(id);
}

static void hold(int seconds, int action)
{
	struct state state;

	set((struct settings){ .find = "\1\2\3\4", .replace = "\1\2\3\4", .count = 1000 });
	for (v6 = 0; v6 < 2; v6++)
		add_filter(action, 0);
	printf("ready\n");
	fflush(stdout);
	Sleep(seconds * 1000);
	state = get_state();
	printf("%lu calls, %lld and %lld bytes, %lu injected, %lu completed\n", state.calls, state.bytes[0], state.bytes[1],
	       state.injected, state.completed);
	stop_driver();
	FwpmEngineClose0(engine);
}

static void test_driver(int bits, const char *only, int count, int action)
{
	int i;
	SOCKET clients[2], servers[2], plain[2];
	UINT64 id;
	char text[6];

	if (!start_driver(bits))
		return;
	CHECK(!command(IOCTL_REGISTER, NULL, 0, NULL, 0), "%lu", GetLastError());
	open_engine();
	if (only && !strcmp(only, "hold")) {
		hold(count, action);
		return;
	}
	for (v6 = 0; v6 < 2; v6++) {
		SOCKET s;

		if (v6) {
			struct sockaddr_storage addr = loopback(0);

			s = socket(AF_INET6, SOCK_STREAM, 0);
			if (s == INVALID_SOCKET || bind(s, (struct sockaddr *)&addr, sizeof(struct sockaddr_in6))) {
				printf("no IPv6 here\n");
				break;
			}
			closesocket(s);
		}
		address_size = v6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
		listener = make_listener(&server_port);
#define TEST(name) \
	for (i = 0; i < count && (!only || !strcmp(only, #name)); i++) { \
		printf("%s, IPv%d\n", #name, v6 ? 6 : 4); \
		fflush(stdout); \
		test_##name(); \
	}
		TEST(inspection);
		TEST(changes);
		TEST(decisions);
		TEST(ends);
		TEST(sockets);
		TEST(many);
		TEST(errors);
		TEST(bulk);
		closesocket(listener);
	}

	/* connections stay when the driver goes */
	v6 = 0;
	address_size = sizeof(struct sockaddr_in);
	listener = make_listener(&server_port);
	id = inspect(server_port);
	if (!make_connection(&clients[0], &servers[0]) || !make_connection(&clients[1], &servers[1]))
		return;
	send_text(clients[0], "before");
	EXPECT(servers[0], "before");
	delete_filter(id);
	CHECK(!command(IOCTL_UNREGISTER, NULL, 0, NULL, 0), "%lu", GetLastError());
	send_text(clients[0], "after");
	EXPECT(servers[0], "after");
	send_text(servers[1], "unread");
	stop_driver();
	Sleep(500);
	EXPECT(clients[1], "unread");
	send_text(servers[0], "without driver");
	EXPECT(clients[0], "without driver");
	closesocket(clients[0]);
	EXPECT_ALL(servers[0], "");
	closesocket(servers[0]);
	close_hard(servers[1]);
	/* there is nobody left who can tell a reset from an end */
	CHECK(recv(clients[1], text, sizeof(text), 0) <= 0);
	closesocket(clients[1]);
	/* new ones don't have anything to do with it */
	if (make_connection(&plain[0], &plain[1])) {
		send_text(plain[0], "plain");
		CHECK(recv(plain[1], text, sizeof(text), 0) == 5);
		closesocket(plain[0]);
		closesocket(plain[1]);
	}
	closesocket(listener);
	FwpmEngineClose0(engine);
}

int main(int argc, char **argv)
{
	WSADATA data;

	WSAStartup(MAKEWORD(2, 2), &data);
	test_driver(argc > 1 ? atoi(argv[1]) : (int)sizeof(void *) * 8, argc > 2 ? argv[2] : NULL, argc > 3 ? atoi(argv[3]) : 1,
		    argc > 4 ? atoi(argv[4]) : A_CONTINUE);
	return finish("streams");
}
