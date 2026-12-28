// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Callouts of drivers for sockets and connections, with testale.sys.
 *
 *   connections64.exe [driver bits]
 *
 * Everything happens on the loopback interface.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include "wintest.h"
#include <winioctl.h>
#include <initguid.h>
#include <fwpmu.h>
#include "testale.h"

#define META_FLOW_HANDLE 0x2
#define META_IP_HEADER_SIZE 0x4
#define META_PROCESS_PATH 0x8
#define META_TOKEN 0x10
#define META_PROCESS_ID 0x20
#define META_COMPLETION_HANDLE 0x4000
#define META_ENDPOINT 0x8000

enum { NOT_REDIRECTED, REDIRECTED_BY_SELF, REDIRECTED_BY_OTHER, PREVIOUSLY_REDIRECTED_BY_SELF };

/* of mstcpip.h, for programs that get redirected connections */
#define QUERY_REDIRECT_RECORDS _WSAIOW(IOC_VENDOR, 220)
#define QUERY_REDIRECT_CONTEXT _WSAIOW(IOC_VENDOR, 221)
#define SET_REDIRECT_RECORDS _WSAIOW(IOC_VENDOR, 222)

#define KEYS(layer) CALLOUT_KEY(layer), CALLOUT_KEY(layer + 1)
static const GUID callout_keys[LAYERS] = {
	KEYS(L_BIND), KEYS(L_LISTEN), KEYS(L_ACCEPT), KEYS(L_CONNECT), KEYS(L_BIND_REDIRECT), KEYS(L_CONNECT_REDIRECT),
	KEYS(L_FLOW), KEYS(L_RELEASE), KEYS(L_CLOSE)
};
/* heavier ones come first */
static const GUID sublayers[2] = {
	{ 0x6c737766, 0x7465, 0x7374, { 0x61, 0x6c, 0x65, 0x6c, 0x61, 0x79, 0x72, 0 } },
	{ 0x6c737766, 0x7465, 0x7374, { 0x61, 0x6c, 0x65, 0x6c, 0x61, 0x79, 0x72, 1 } },
};

static HANDLE device, engine;
static SC_HANDLE service;
static struct record records[MAX_RECORDS];
static int record_count;
static WCHAR program[MAX_PATH];	/* the end of its name */

static int v6;
static int address_size;

static int start_driver(int bits)
{
	char path[MAX_PATH];
	SERVICE_STATUS status;
	SC_HANDLE manager;

	GetModuleFileNameA(NULL, path, sizeof(path));
	sprintf(strrchr(path, '\\') + 1, "testale%d.sys", bits);
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	CHECK(manager != NULL);
	/* left over from a run that crashed */
	if ((service = OpenServiceA(manager, "lswtestale", SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, "lswtestale", "lswtestale", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	CloseServiceHandle(manager);
	if (!service)
		return 0;
	CHECK(StartServiceA(service, 0, NULL));
	device = CreateFileW(L"\\\\.\\" TESTALE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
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
	CHECK(!state.last_error, "%#lx", state.last_error);
	return state;
}

static void set(struct settings settings)
{
	CHECK(!command(IOCTL_SETTINGS, &settings, sizeof(settings), NULL, 0));
}

/* waits for things that are reported later */
static void get_records(int expect)
{
	DWORD size;
	int i;

	record_count = 0;
	for (i = 0; i < 200; i++) {
		size = command(IOCTL_RECORDS, NULL, 0, records + record_count, sizeof(records) - record_count * sizeof(*records));
		CHECK(size != ~0u && !(size % sizeof(*records)));
		if (size != ~0u)
			record_count += size / sizeof(*records);
		if (record_count >= expect)
			break;
		Sleep(10);
	}
}

static void forget_records(void)
{
	Sleep(50);
	command(IOCTL_RECORDS, NULL, 0, records, sizeof(records));
	record_count = 0;
}

/* the nth one of a layer */
static const struct record *find_record(int layer, int index)
{
	static const struct record none;
	int i;

	for (i = 0; i < record_count; i++)
		if (records[i].layer == layer + v6 && !index--)
			return &records[i];
	return &none;
}

static int count_records(int layer)
{
	int i, ret = 0;

	for (i = 0; i < record_count; i++)
		ret += records[i].layer == layer + v6;
	return ret;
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
	static const GUID *const layers[LAYERS] = {
		&FWPM_LAYER_ALE_RESOURCE_ASSIGNMENT_V4, &FWPM_LAYER_ALE_RESOURCE_ASSIGNMENT_V6,
		&FWPM_LAYER_ALE_AUTH_LISTEN_V4, &FWPM_LAYER_ALE_AUTH_LISTEN_V6,
		&FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V4, &FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V6,
		&FWPM_LAYER_ALE_AUTH_CONNECT_V4, &FWPM_LAYER_ALE_AUTH_CONNECT_V6,
		&FWPM_LAYER_ALE_BIND_REDIRECT_V4, &FWPM_LAYER_ALE_BIND_REDIRECT_V6,
		&FWPM_LAYER_ALE_CONNECT_REDIRECT_V4, &FWPM_LAYER_ALE_CONNECT_REDIRECT_V6,
		&FWPM_LAYER_ALE_FLOW_ESTABLISHED_V4, &FWPM_LAYER_ALE_FLOW_ESTABLISHED_V6,
		&FWPM_LAYER_ALE_RESOURCE_RELEASE_V4, &FWPM_LAYER_ALE_RESOURCE_RELEASE_V6,
		&FWPM_LAYER_ALE_ENDPOINT_CLOSURE_V4, &FWPM_LAYER_ALE_ENDPOINT_CLOSURE_V6,
	};

	return layers[layer];
}

static void add_callouts(HANDLE handle)
{
	int i;

	for (i = 0; i < LAYERS; i++) {
		FWPM_CALLOUT0 callout = { .calloutKey = callout_keys[i], .applicableLayer = *layer_key(i) };
		DWORD err;

		callout.displayData.name = (WCHAR *)L"lsw test";
		err = FwpmCalloutAdd0(handle, &callout, NULL, NULL);
		CHECK(!err, "layer %d: %lx", i, err);
	}
}

/* a filter for this program */
static UINT64 add_filter_to(int sublayer, int layer, int weight, UINT32 type, ULONG action, UINT32 flags)
{
	FWPM_FILTER_CONDITION0 condition = { FWPM_CONDITION_ALE_APP_ID, FWP_MATCH_EQUAL };
	FWPM_FILTER0 filter = { { 0 } };
	WCHAR name[MAX_PATH];
	FWP_BYTE_BLOB *id;
	UINT64 ret = 0;
	DWORD err;

	GetModuleFileNameW(NULL, name, MAX_PATH);
	err = FwpmGetAppIdFromFileName0(name, &id);
	CHECK(!err, "%lx", err);
	condition.conditionValue.type = FWP_BYTE_BLOB_TYPE;
	condition.conditionValue.byteBlob = id;
	filter.displayData.name = (WCHAR *)L"lsw test";
	filter.flags = flags;
	filter.layerKey = *layer_key(layer + v6);
	filter.subLayerKey = sublayers[sublayer];
	filter.weight.type = FWP_UINT8;
	filter.weight.uint8 = weight;
	filter.numFilterConditions = 1;
	filter.filterCondition = &condition;
	filter.action.type = type;
	if (type & FWP_ACTION_FLAG_CALLOUT)
		filter.action.calloutKey = callout_keys[layer + v6];
	filter.rawContext = action;
	err = FwpmFilterAdd0(engine, &filter, NULL, &ret);
	CHECK(!err, "layer %d: %lx", layer, err);
	FwpmFreeMemory0((void **)&id);
	return ret;
}

static UINT64 add_filter(int layer, ULONG action)
{
	return add_filter_to(0, layer, 5, FWP_ACTION_CALLOUT_TERMINATING, action, 0);
}

static UINT64 inspect(int layer)
{
	return add_filter_to(0, layer, 9, FWP_ACTION_CALLOUT_INSPECTION, 0, 0);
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

static int get_port(const struct sockaddr_storage *addr)
{
	return ntohs(((const struct sockaddr_in *)addr)->sin_port);
}

static int is_loopback(const UCHAR *address)
{
	struct sockaddr_storage addr = loopback(0);

	return v6 ? !memcmp(address, &((struct sockaddr_in6 *)&addr)->sin6_addr, 16)
		  : !memcmp(address, &((struct sockaddr_in *)&addr)->sin_addr, 4);
}

static SOCKET make_socket(int type)
{
	SOCKET s = socket(v6 ? AF_INET6 : AF_INET, type, 0);

	CHECK(s != INVALID_SOCKET);
	return s;
}

static int bind_to(SOCKET s, int port)
{
	struct sockaddr_storage addr = loopback(port);

	return bind(s, (struct sockaddr *)&addr, address_size) ? WSAGetLastError() : 0;
}

static int local_port(SOCKET s)
{
	struct sockaddr_storage addr;
	int len = sizeof(addr);

	return getsockname(s, (struct sockaddr *)&addr, &len) ? 0 : get_port(&addr);
}

static int peer_port(SOCKET s)
{
	struct sockaddr_storage addr;
	int len = sizeof(addr);

	return getpeername(s, (struct sockaddr *)&addr, &len) ? 0 : get_port(&addr);
}

static SOCKET make_listener(int *port)
{
	SOCKET s = make_socket(SOCK_STREAM);

	CHECK(!bind_to(s, 0));
	CHECK(!listen(s, 5), "%d", WSAGetLastError());
	*port = local_port(s);
	return s;
}

static int connect_to(SOCKET s, int port)
{
	struct sockaddr_storage addr = loopback(port);

	return connect(s, (struct sockaddr *)&addr, address_size) ? WSAGetLastError() : 0;
}

static int is_readable(SOCKET s, int timeout)
{
	struct timeval tv = { timeout / 1000, timeout % 1000 * 1000 };
	fd_set set;

	FD_ZERO(&set);
	FD_SET(s, &set);
	return select(0, &set, NULL, NULL, &tv) == 1;
}

/* is there a connection that can be used? */
static int is_connected(SOCKET client, SOCKET server)
{
	char buffer[8] = { 0 };

	if (send(client, "hello", 5, 0) != 5 || !is_readable(server, 2000) || recv(server, buffer, 8, 0) != 5)
		return 0;
	if (strcmp(buffer, "hello") || send(server, "world", 5, 0) != 5 || !is_readable(client, 2000))
		return 0;
	return recv(client, buffer, 8, 0) == 5 && !strcmp(buffer, "world");
}

static SOCKET accept_one(SOCKET listener, int timeout)
{
	return is_readable(listener, timeout) ? accept(listener, NULL, NULL) : INVALID_SOCKET;
}

static void check_connection(int port, SOCKET listener)
{
	SOCKET client = make_socket(SOCK_STREAM), server;
	int err = connect_to(client, port);

	CHECK(!err, "%d", err);
	server = accept_one(listener, 5000);
	CHECK(server != INVALID_SOCKET && is_connected(client, server));
	closesocket(client);
	closesocket(server);
}

/*
 * tests
 */

static void check_common(const struct record *r, int layer, UINT64 filter, int protocol)
{
	SIZE_T len = wcslen(r->app), len2 = wcslen(program);

	CHECK(r->layer == layer + v6, "%lu, not %d", r->layer, layer);
	CHECK(r->filter == filter, "%llx, not %llx", r->filter, filter);
	CHECK(r->metadata & META_PROCESS_ID, "%lx", r->metadata);
	CHECK(r->pid == GetCurrentProcessId(), "%lx, not %lx", r->pid, GetCurrentProcessId());
	CHECK(r->metadata & META_TOKEN, "%lx", r->metadata);
	CHECK(r->token_ok && r->user_ok, "%lu %lu", r->token_ok, r->user_ok);
	CHECK(r->metadata & META_ENDPOINT && r->endpoint, "%lx %llx", r->metadata, r->endpoint);
	CHECK(!wcsncmp(r->app, L"\\device\\harddiskvolume", 22) && len > len2 && !wcscmp(r->app + len - len2, program),
	      "%ls, not %ls", r->app, program);
	CHECK(is_loopback(r->local));
	CHECK(r->address_type == 1, "%lu", r->address_type);	/* unicast */
	CHECK(r->protocol == protocol, "%lu, not %d", r->protocol, protocol);
	if (layer == L_ACCEPT || layer == L_CONNECT || layer == L_FLOW)
		CHECK(r->flags & FWP_CONDITION_FLAG_IS_LOOPBACK, "%lx", r->flags);
	CHECK(r->type_before == FWP_ACTION_CONTINUE && r->rights_before == 1, "%lx %lx", r->type_before, r->rights_before);
	CHECK(r->irql == (layer == L_ACCEPT ? 2 : 0), "%lu", r->irql);
}

/* everything that happens in the life of a connection */
static void test_values(void)
{
	static const int layers[] = { L_BIND, L_LISTEN, L_ACCEPT, L_CONNECT, L_BIND_REDIRECT, L_CONNECT_REDIRECT, L_FLOW,
				      L_RELEASE, L_CLOSE };
	UINT64 ids[LAYERS] = { 0 };
	const struct record *r, *r2;
	ULONGLONG listening, connecting, accepted;
	SOCKET listener, client, server;
	int i, port, port2;

	for (i = 0; i < 9; i++)
		ids[layers[i]] = inspect(layers[i]);
	forget_records();

	listener = make_listener(&port);
	get_records(3);
	CHECK(record_count == 3, "%d", record_count);
	r = find_record(L_BIND_REDIRECT, 0);
	check_common(r, L_BIND_REDIRECT, ids[L_BIND_REDIRECT], IPPROTO_TCP);
	listening = r->endpoint;
	CHECK(!r->local_port, "%lu", r->local_port);
	CHECK(r->versions == 2 && !r->last_port && r->modifiers == 1, "%lu %lu %lu", r->versions, r->last_port, r->modifiers);
	r = find_record(L_BIND, 0);
	check_common(r, L_BIND, ids[L_BIND], IPPROTO_TCP);
	CHECK(r->endpoint == listening);
	CHECK(r->local_port == port || !r->local_port, "%lu, not %d", r->local_port, port);
	CHECK(r->metadata & META_COMPLETION_HANDLE && r->metadata & META_PROCESS_PATH, "%lx", r->metadata);
	r = find_record(L_LISTEN, 0);
	check_common(r, L_LISTEN, ids[L_LISTEN], 0);
	CHECK(r->endpoint == listening);
	CHECK(r->local_port == port, "%lu, not %d", r->local_port, port);

	client = make_socket(SOCK_STREAM);
	CHECK(!connect_to(client, port));
	server = accept_one(listener, 5000);
	CHECK(server != INVALID_SOCKET && is_connected(client, server));
	port2 = local_port(client);
	get_records(7);
	CHECK(record_count == 7, "%d", record_count);
	CHECK(count_records(L_BIND) == 1 && count_records(L_BIND_REDIRECT) == 1, "%d", count_records(L_BIND));
	CHECK(find_record(L_BIND, 0)->flags & FWP_CONDITION_FLAG_IS_IMPLICIT_BIND, "%lx", find_record(L_BIND, 0)->flags);
	CHECK(count_records(L_CONNECT_REDIRECT) == 1, "%d", count_records(L_CONNECT_REDIRECT));
	CHECK(count_records(L_CONNECT) == 1, "%d", count_records(L_CONNECT));
	CHECK(count_records(L_ACCEPT) == 1, "%d", count_records(L_ACCEPT));
	CHECK(count_records(L_FLOW) == 2, "%d", count_records(L_FLOW));
	r = find_record(L_CONNECT_REDIRECT, 0);
	check_common(r, L_CONNECT_REDIRECT, ids[L_CONNECT_REDIRECT], IPPROTO_TCP);
	CHECK(r->remote_port == port && is_loopback(r->remote), "%lu, not %d", r->remote_port, port);
	CHECK(r->versions == 2 && r->last_port == port && r->first_port == port, "%lu %lu %lu", r->versions, r->first_port,
	      r->last_port);
	CHECK(r->redirect_state == NOT_REDIRECTED, "%lu", r->redirect_state);
	connecting = r->endpoint;
	CHECK(connecting != listening);
	r = find_record(L_CONNECT, 0);
	check_common(r, L_CONNECT, ids[L_CONNECT], IPPROTO_TCP);
	CHECK(r->endpoint == connecting);
	CHECK(r->remote_port == port && is_loopback(r->remote), "%lu, not %d", r->remote_port, port);
	CHECK(r->local_port == port2, "%lu, not %d", r->local_port, port2);
	CHECK(r->metadata & META_COMPLETION_HANDLE, "%lx", r->metadata);
	r2 = find_record(L_FLOW, 0)->endpoint == connecting ? find_record(L_FLOW, 0) : find_record(L_FLOW, 1);
	check_common(r2, L_FLOW, ids[L_FLOW], IPPROTO_TCP);
	CHECK(r2->metadata & META_FLOW_HANDLE && r2->flow, "%lx", r2->metadata);
	CHECK(r2->flow == r->flow, "%llx, not %llx", r2->flow, r->flow);
	CHECK(r2->endpoint == connecting);
	CHECK(r2->direction == FWP_DIRECTION_OUTBOUND, "%lu", r2->direction);
	CHECK(r2->local_port == port2 && r2->remote_port == port, "%lu %lu", r2->local_port, r2->remote_port);

	r = find_record(L_ACCEPT, 0);
	check_common(r, L_ACCEPT, ids[L_ACCEPT], IPPROTO_TCP);
	accepted = r->endpoint;
	CHECK(r->local_port == port && r->remote_port == port2 && is_loopback(r->remote), "%lu %lu", r->local_port, r->remote_port);
	CHECK(r->header_size == (v6 ? 40 : 20) && r->transport_size == 20, "%lu %lu", r->header_size, r->transport_size);
	CHECK(r->packet_size == r->header_size + 20, "%lu", r->packet_size);
	CHECK(r->packet[0] >> 4 == (v6 ? 6 : 4) && r->packet[r->header_size + 13] == 2, "%x %x", r->packet[0],
	      r->packet[r->header_size + 13]);
	CHECK((r->packet[r->header_size] << 8 | r->packet[r->header_size + 1]) == port2);
	CHECK((r->packet[r->header_size + 2] << 8 | r->packet[r->header_size + 3]) == port);
	CHECK(!r->injection_state, "%lu", r->injection_state);
	r2 = find_record(L_FLOW, 0)->endpoint == connecting ? find_record(L_FLOW, 1) : find_record(L_FLOW, 0);
	check_common(r2, L_FLOW, ids[L_FLOW], IPPROTO_TCP);
	CHECK(r2->flow == r->flow, "%llx, not %llx", r2->flow, r->flow);
	CHECK(r2->endpoint != listening && r2->endpoint != connecting, "%llx", r2->endpoint);
	CHECK(r2->parent == listening, "%llx, not %llx", r2->parent, listening);
	CHECK(r2->direction == FWP_DIRECTION_INBOUND, "%lu", r2->direction);
	CHECK(r2->local_port == port && r2->remote_port == port2, "%lu %lu", r2->local_port, r2->remote_port);
	(void)accepted;

	closesocket(client);
	closesocket(server);
	get_records(3);
	CHECK(count_records(L_CLOSE) == 2, "%d", count_records(L_CLOSE));
	CHECK(count_records(L_RELEASE) == 1, "%d", count_records(L_RELEASE));
	r = find_record(L_CLOSE, 0);
	check_common(r, L_CLOSE, ids[L_CLOSE], IPPROTO_TCP);
	CHECK(r->endpoint == connecting, "%llx, not %llx", r->endpoint, connecting);
	CHECK(r->local_port == port2 && r->remote_port == port, "%lu %lu", r->local_port, r->remote_port);
	r = find_record(L_RELEASE, 0);
	check_common(r, L_RELEASE, ids[L_RELEASE], IPPROTO_TCP);
	CHECK(r->endpoint == connecting, "%llx, not %llx", r->endpoint, connecting);
	closesocket(listener);
	get_records(2);
	CHECK(count_records(L_CLOSE) == 1 && count_records(L_RELEASE) == 1, "%d", record_count);
	CHECK(find_record(L_CLOSE, 0)->endpoint == listening && find_record(L_RELEASE, 0)->endpoint == listening);
	CHECK(find_record(L_RELEASE, 0)->local_port == port, "%lu", find_record(L_RELEASE, 0)->local_port);

	/* datagrams */
	client = make_socket(SOCK_DGRAM);
	server = make_socket(SOCK_DGRAM);
	CHECK(!bind_to(server, 0));
	port = local_port(server);
	CHECK(!bind_to(client, 0));
	port2 = local_port(client);
	forget_records();
	for (i = 0; i < 3; i++) {
		struct sockaddr_storage addr = loopback(port);
		char buffer[8];

		CHECK(sendto(client, "data", 4, 0, (struct sockaddr *)&addr, address_size) == 4);
		CHECK(is_readable(server, 2000) && recv(server, buffer, 8, 0) == 4);
	}
	get_records(4);
	CHECK(count_records(L_CONNECT) == 1 && count_records(L_ACCEPT) == 1, "%d %d", count_records(L_CONNECT), count_records(L_ACCEPT));
	CHECK(count_records(L_FLOW) == 2, "%d", count_records(L_FLOW));
	r = find_record(L_CONNECT, 0);
	check_common(r, L_CONNECT, ids[L_CONNECT], IPPROTO_UDP);
	CHECK(r->local_port == port2 && r->remote_port == port, "%lu %lu", r->local_port, r->remote_port);
	r = find_record(L_ACCEPT, 0);
	check_common(r, L_ACCEPT, ids[L_ACCEPT], IPPROTO_UDP);
	CHECK(r->local_port == port && r->remote_port == port2, "%lu %lu", r->local_port, r->remote_port);
	CHECK(r->transport_size == 8 && r->packet_size == r->header_size + 8, "%lu %lu", r->transport_size, r->packet_size);
	closesocket(client);
	closesocket(server);
	get_records(4);
	CHECK(count_records(L_CLOSE) == 2 && count_records(L_RELEASE) == 2, "%d %d", count_records(L_CLOSE), count_records(L_RELEASE));

	for (i = 0; i < 9; i++)
		delete_filter(ids[layers[i]]);
	get_state();
}

static void test_block(void)
{
	SOCKET listener, client, server;
	UINT64 id;
	int port, err;

	id = add_filter(L_BIND, A_BLOCK);
	client = make_socket(SOCK_STREAM);
	err = bind_to(client, 0);
	CHECK(err == WSAEACCES, "%d", err);
	delete_filter(id);
	CHECK(!bind_to(client, 0));

	id = add_filter(L_LISTEN, A_BLOCK);
	CHECK(listen(client, 5) == -1 && WSAGetLastError() == WSAEACCES, "%d", WSAGetLastError());
	delete_filter(id);
	CHECK(!listen(client, 5));
	closesocket(client);

	listener = make_listener(&port);
	id = add_filter(L_CONNECT, A_BLOCK);
	client = make_socket(SOCK_STREAM);
	err = connect_to(client, port);
	CHECK(err == WSAEACCES, "%d", err);
	closesocket(client);
	delete_filter(id);
	check_connection(port, listener);

	/* the other end doesn't see anything of it */
	id = add_filter(L_ACCEPT, A_BLOCK);
	client = make_socket(SOCK_STREAM);
	connect_to(client, port);
	server = accept_one(listener, 700);
	CHECK(server == INVALID_SOCKET);
	closesocket(client);
	delete_filter(id);
	check_connection(port, listener);
	closesocket(listener);
	get_state();
}

/* who decides, with more than one filter */
static void test_arbitration(void)
{
	static const struct { ULONG first, second; UINT32 type; int expect; ULONG before, rights; } tests[] = {
		/* a filter without a callout in the second sublayer */
		{ A_PERMIT, 0, FWP_ACTION_BLOCK, WSAEACCES },
		{ A_HARD_PERMIT, 0, FWP_ACTION_BLOCK, 0 },
		{ A_BLOCK, 0, FWP_ACTION_PERMIT, WSAEACCES },
		{ A_CONTINUE, 0, FWP_ACTION_PERMIT, 0 },
		/* and one with */
		{ A_PERMIT, A_BLOCK, FWP_ACTION_CALLOUT_TERMINATING, WSAEACCES, FWP_ACTION_CONTINUE, 1 },
		{ A_HARD_PERMIT, A_BLOCK, FWP_ACTION_CALLOUT_TERMINATING, 0, FWP_ACTION_PERMIT, 0 },
		{ A_HARD_PERMIT, A_HARD_BLOCK, FWP_ACTION_CALLOUT_TERMINATING, WSAEACCES, FWP_ACTION_PERMIT, 0 },
		{ A_CONTINUE, A_BLOCK, FWP_ACTION_CALLOUT_TERMINATING, WSAEACCES, FWP_ACTION_CONTINUE, 1 },
	};
	SOCKET listener, client;
	int port, err, i;

	listener = make_listener(&port);
	for (i = 0; i < ARRAYSIZE(tests); i++) {
		UINT64 a = add_filter(L_CONNECT, tests[i].first);
		UINT64 b = add_filter_to(1, L_CONNECT, 5, tests[i].type, tests[i].second, 0);

		forget_records();
		client = make_socket(SOCK_STREAM);
		err = connect_to(client, port);
		CHECK(err == tests[i].expect, "%d: %d", i, err);
		get_records(tests[i].before ? 2 : 1);
		CHECK(record_count == (tests[i].before ? 2 : 1), "%d: %d", i, record_count);
		if (tests[i].before) {
			CHECK(records[1].filter == b, "%d: %llx", i, records[1].filter);
			CHECK(records[1].type_before == tests[i].before && records[1].rights_before == tests[i].rights,
			      "%d: %lx %lx", i, records[1].type_before, records[1].rights_before);
		}
		closesocket(client);
		delete_filter(a);
		delete_filter(b);
		if (!err)
			closesocket(accept_one(listener, 5000));
	}
	closesocket(listener);
	get_state();
}

/* the driver takes its time */
static void test_pend(void)
{
	static const struct { int layer; ULONG action; } tests[] = {
		{ L_BIND, A_PEND }, { L_LISTEN, A_PEND }, { L_CONNECT, A_PEND }, { L_ACCEPT, A_PEND },
		{ L_CONNECT, A_PEND_CLASSIFY }, { L_ACCEPT, A_PEND_CLASSIFY },
	};
	const struct record *r;
	SOCKET listener, client, server;
	int port, port2, i, block, err;
	double start;

	listener = make_listener(&port);
	for (i = 0; i < 2 * ARRAYSIZE(tests); i++) {
		int layer = tests[i / 2].layer, expect = tests[i / 2].action == A_PEND ? 2 : 1;
		UINT64 id;

		block = i & 1;
		set((struct settings){ .delay = 200, .answer = block ? A_BLOCK : A_PERMIT });
		client = make_socket(SOCK_STREAM);
		if (layer == L_LISTEN)
			CHECK(!bind_to(client, 0));
		id = add_filter(layer, tests[i / 2].action);
		forget_records();
		start = seconds();
		if (layer == L_BIND)
			err = bind_to(client, 0);
		else if (layer == L_LISTEN)
			err = listen(client, 5) ? WSAGetLastError() : 0;
		else
			err = connect_to(client, port);
		if (layer != L_ACCEPT) {
			CHECK(err == (block ? WSAEACCES : 0), "%d: %d", i, err);
			CHECK(seconds() - start > 0.18, "%d: %f", i, seconds() - start);
		}
		if (layer == L_CONNECT || layer == L_ACCEPT) {
			server = accept_one(listener, block ? 700 : 5000);
			CHECK((server != INVALID_SOCKET) == !block, "%d", i);
			if (server != INVALID_SOCKET) {
				CHECK(is_connected(client, server), "%d", i);
				CHECK(seconds() - start > 0.18 && seconds() - start < 1.9, "%d: %f", i, seconds() - start);
			}
			closesocket(server);
		}
		get_records(expect);
		CHECK(record_count == expect, "%d: %d", i, record_count);
		if (expect == 2) {
			CHECK(!(records[0].flags & FWP_CONDITION_FLAG_IS_REAUTHORIZE), "%d: %lx", i, records[0].flags);
			if (layer == L_ACCEPT)	/* it's a new packet */
				CHECK(!records[0].injection_state && records[1].injection_state == 1, "%d: %lu %lu", i,
				      records[0].injection_state, records[1].injection_state);
			else
				CHECK(records[1].flags & FWP_CONDITION_FLAG_IS_REAUTHORIZE, "%d: %lx", i, records[1].flags);
			CHECK(records[0].endpoint == records[1].endpoint && records[0].flow == records[1].flow, "%d", i);
		}
		closesocket(client);
		delete_filter(id);
	}

	/* without blocking */
	{
		UINT64 id = add_filter(L_CONNECT, A_PEND);
		WSAEVENT event = WSACreateEvent();
		WSANETWORKEVENTS events;

		set((struct settings){ .delay = 200, .answer = A_PERMIT });
		client = make_socket(SOCK_STREAM);
		CHECK(!WSAEventSelect(client, event, FD_CONNECT));
		err = connect_to(client, port);
		CHECK(err == WSAEWOULDBLOCK, "%d", err);
		CHECK(WaitForSingleObject(event, 50) == WAIT_TIMEOUT);
		CHECK(!WaitForSingleObject(event, 5000));
		CHECK(!WSAEnumNetworkEvents(client, event, &events) && events.lNetworkEvents == FD_CONNECT &&
		      !events.iErrorCode[FD_CONNECT_BIT], "%lx %d", events.lNetworkEvents, events.iErrorCode[FD_CONNECT_BIT]);
		server = accept_one(listener, 5000);
		closesocket(server);
		closesocket(client);

		/* the program gives up */
		set((struct settings){ .delay = 300, .answer = A_PERMIT });
		client = make_socket(SOCK_STREAM);
		CHECK(!WSAEventSelect(client, event, FD_CONNECT));
		CHECK(connect_to(client, port) == WSAEWOULDBLOCK);
		closesocket(client);
		Sleep(500);
		CHECK(accept_one(listener, 0) == INVALID_SOCKET);
		WSACloseEvent(event);
		delete_filter(id);
	}

	/* the driver doesn't give the first packet back, so it comes again, and then the connection isn't accepted */
	{
		UINT64 id = add_filter(L_ACCEPT, A_PEND_LOST);

		set((struct settings){ .delay = 0, .answer = A_PERMIT });
		forget_records();
		client = make_socket(SOCK_STREAM);
		connect_to(client, port);
		CHECK(accept_one(listener, 8000) == INVALID_SOCKET);
		get_records(3);
		CHECK(record_count == 3 && !records[2].injection_state, "%d", record_count);
		closesocket(client);
		delete_filter(id);
		check_connection(port, listener);
	}

	/* datagrams wait, too, and stay in order */
	client = make_socket(SOCK_DGRAM);
	server = make_socket(SOCK_DGRAM);
	CHECK(!bind_to(server, 0));
	port2 = local_port(server);
	for (i = 0; i < 2; i++) {
		int layer = i ? L_ACCEPT : L_CONNECT, j;
		UINT64 id = add_filter(layer, A_PEND);
		struct sockaddr_storage addr = loopback(port2);
		char buffer[8];

		set((struct settings){ .delay = 200, .answer = A_PERMIT });
		forget_records();
		start = seconds();
		for (j = 0; j < 4; j++) {
			buffer[0] = '0' + j;
			CHECK(sendto(client, buffer, 1, 0, (struct sockaddr *)&addr, address_size) == 1, "%d", WSAGetLastError());
		}
		for (j = 0; j < 4; j++) {
			CHECK(is_readable(server, 5000) && recv(server, buffer, 8, 0) == 1 && buffer[0] == '0' + j, "%d %d", i, j);
			if (!j)
				CHECK(seconds() - start > 0.18, "%d: %f", i, seconds() - start);
		}
		get_records(2);
		CHECK(count_records(layer) == 2, "%d: %d", i, count_records(layer));
		r = find_record(layer, 1);
		CHECK(i || r->flags & FWP_CONDITION_FLAG_IS_REAUTHORIZE, "%lx", r->flags);
		delete_filter(id);
		closesocket(client);
		client = make_socket(SOCK_DGRAM);
	}
	closesocket(client);
	closesocket(server);
	closesocket(listener);
	get_state();
}

/* something else gets the connection */
static void test_redirect(void)
{
	SOCKET listener, other, client, server, second;
	const struct record *r;
	BYTE redirect_records[1000];
	DWORD size, size2, context;
	int port, port2, port3, i, err;
	UINT64 id, watch;

	listener = make_listener(&port);
	other = make_listener(&port2);
	watch = inspect(L_CONNECT);
	for (i = 0; i < 2; i++) {
		id = add_filter(L_CONNECT_REDIRECT, i ? A_REDIRECT_LATER : A_REDIRECT);
		set((struct settings){ .delay = 100, .port = port2, .target_pid = GetCurrentProcessId(), .context = 0x1234 + i,
				       .use_handle = 1 });
		forget_records();
		client = make_socket(SOCK_STREAM);
		err = connect_to(client, port);
		CHECK(!err, "%d: %d", i, err);
		CHECK(accept_one(listener, 100) == INVALID_SOCKET, "%d", i);
		server = accept_one(other, 5000);
		CHECK(server != INVALID_SOCKET && is_connected(client, server), "%d", i);
		/* the program doesn't notice */
		CHECK(peer_port(client) == port, "%d: %d, not %d", i, peer_port(client), port);
		get_records(2);
		r = find_record(L_CONNECT, 0);
		CHECK(r->remote_port == port2, "%d: %lu, not %d", i, r->remote_port, port2);
		CHECK(r->target_pid == GetCurrentProcessId(), "%d: %lx", i, r->target_pid);
		CHECK(r->original_port == port, "%d: %lu, not %d", i, r->original_port, port);
		CHECK(r->flags & FWP_CONDITION_FLAG_IS_CONNECTION_REDIRECTED, "%d: %lx", i, r->flags);

		/* what the proxy can find out */
		size = context = 0;
		CHECK(!WSAIoctl(server, QUERY_REDIRECT_CONTEXT, NULL, 0, &context, sizeof(context), &size, NULL, NULL), "%d",
		      WSAGetLastError());
		CHECK(size == 4 && context == 0x1234 + i, "%d: %lu %lx", i, size, context);
		CHECK(!WSAIoctl(server, QUERY_REDIRECT_RECORDS, NULL, 0, redirect_records, sizeof(redirect_records), &size, NULL,
				NULL), "%d", WSAGetLastError());
		CHECK(size && size < sizeof(redirect_records), "%lu", size);
		CHECK(WSAIoctl(server, QUERY_REDIRECT_RECORDS, NULL, 0, redirect_records, size - 1, &size2, NULL, NULL) == -1);

		/* its own connection isn't redirected again when it says where that comes from */
		second = make_socket(SOCK_STREAM);
		CHECK(!WSAIoctl(second, SET_REDIRECT_RECORDS, redirect_records, size, NULL, 0, &size2, NULL, NULL), "%d",
		      WSAGetLastError());
		forget_records();
		CHECK(!connect_to(second, port));
		closesocket(server);
		server = accept_one(listener, 5000);
		CHECK(server != INVALID_SOCKET && is_connected(second, server), "%d", i);
		get_records(2);
		r = find_record(L_CONNECT_REDIRECT, 0);
		CHECK(r->redirect_state == REDIRECTED_BY_SELF, "%d: %lu", i, r->redirect_state);
		CHECK(r->redirect_context == 0x1234 + i, "%d: %lx", i, r->redirect_context);
		closesocket(second);
		closesocket(server);
		closesocket(client);
		delete_filter(id);
	}

	/* a connection that wasn't */
	client = make_socket(SOCK_STREAM);
	CHECK(!connect_to(client, port));
	server = accept_one(listener, 5000);
	CHECK(WSAIoctl(server, QUERY_REDIRECT_CONTEXT, NULL, 0, &context, sizeof(context), &size, NULL, NULL) == -1);
	closesocket(client);
	closesocket(server);

	/* another port for a socket */
	server = make_socket(SOCK_STREAM);
	CHECK(!bind_to(server, 0));
	port3 = local_port(server);
	closesocket(server);
	id = add_filter(L_BIND_REDIRECT, A_REDIRECT);
	set((struct settings){ .port = port3 });
	server = make_socket(SOCK_STREAM);
	CHECK(!bind_to(server, 0));
	CHECK(local_port(server) == port3, "%d, not %d", local_port(server), port3);
	closesocket(server);
	delete_filter(id);

	/* another address of ours for a connection */
	if (!v6) {
		struct sockaddr_in addr;
		int len = sizeof(addr);

		id = add_filter(L_CONNECT_REDIRECT, A_REDIRECT);
		set((struct settings){ .change_address = 1, .change_local = 1, .address = { 127, 0, 0, 3 } });
		client = make_socket(SOCK_STREAM);
		CHECK(!connect_to(client, port));
		server = accept_one(listener, 5000);
		CHECK(server != INVALID_SOCKET && is_connected(client, server));
		CHECK(!getpeername(server, (struct sockaddr *)&addr, &len) && addr.sin_addr.s_addr == htonl(0x7f000003), "%lx",
		      ntohl(addr.sin_addr.s_addr));
		CHECK(!getsockname(client, (struct sockaddr *)&addr, &len) && addr.sin_addr.s_addr == htonl(0x7f000003), "%lx",
		      ntohl(addr.sin_addr.s_addr));
		closesocket(client);
		closesocket(server);

		/* and another one for the other end */
		set((struct settings){ .port = port2, .change_address = 1, .address = { 127, 0, 0, 1 } });
		client = make_socket(SOCK_STREAM);
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(0xc6336407);
		addr.sin_port = htons(80);
		CHECK(!connect(client, (struct sockaddr *)&addr, sizeof(addr)), "%d", WSAGetLastError());
		server = accept_one(other, 5000);
		CHECK(server != INVALID_SOCKET && is_connected(client, server));
		CHECK(!getpeername(client, (struct sockaddr *)&addr, &len) && addr.sin_addr.s_addr == htonl(0xc6336407), "%lx",
		      ntohl(addr.sin_addr.s_addr));
		closesocket(client);
		closesocket(server);
		delete_filter(id);
	}

	/* two drivers' worth of it */
	id = add_filter(L_CONNECT_REDIRECT, A_REDIRECT);
	{
		UINT64 b = add_filter_to(1, L_CONNECT_REDIRECT, 5, FWP_ACTION_CALLOUT_TERMINATING, A_CONTINUE, 0);

		set((struct settings){ .port = port2, .target_pid = GetCurrentProcessId() });
		forget_records();
		client = make_socket(SOCK_STREAM);
		CHECK(!connect_to(client, port));
		server = accept_one(other, 5000);
		CHECK(server != INVALID_SOCKET);
		get_records(3);
		CHECK(count_records(L_CONNECT_REDIRECT) == 2, "%d", count_records(L_CONNECT_REDIRECT));
		r = find_record(L_CONNECT_REDIRECT, 1);
		CHECK(r->filter == b && r->versions == 3 && r->first_port == port2 && r->last_port == port && r->modifiers == 2,
		      "%lu %lu %lu %lu", r->versions, r->first_port, r->last_port, r->modifiers);
		closesocket(client);
		closesocket(server);
		delete_filter(b);
	}
	delete_filter(id);
	delete_filter(watch);
	check_connection(port, listener);
	closesocket(listener);
	closesocket(other);
	get_state();
}

/* things that belong to connections */
static void test_flows(void)
{
	SOCKET listener = make_listener(&(int){ 0 }), client, server;
	UINT64 id = add_filter_to(0, L_FLOW, 5, FWP_ACTION_CALLOUT_INSPECTION, A_CONTEXT, 0);
	struct flow flow = { 0 };
	const struct record *r;
	struct state state;
	int i, port = local_port(listener);

	for (i = 0; i < 3; i++) {
		forget_records();
		state = get_state();
		CHECK(state.deleted_contexts == 2 * i, "%d: %lu", i, state.deleted_contexts);
		client = make_socket(SOCK_STREAM);
		CHECK(!connect_to(client, port));
		server = accept_one(listener, 5000);
		CHECK(server != INVALID_SOCKET && is_connected(client, server));
		get_records(2);
		CHECK(record_count == 2, "%d: %d", i, record_count);
		r = find_record(L_FLOW, 0);
		if (r->direction != FWP_DIRECTION_OUTBOUND)
			r = find_record(L_FLOW, 1);
		CHECK((r == find_record(L_FLOW, 0) ? find_record(L_FLOW, 1) : find_record(L_FLOW, 0))->parent);
		flow.id = r->flow;
		flow.layer = L_FLOW + v6;
		if (i == 1) {
			CHECK(!command(IOCTL_REMOVE, &flow, sizeof(flow), NULL, 0));
			state = get_state();
			CHECK(state.deleted_contexts == 3, "%lu", state.deleted_contexts);
			CHECK(command(IOCTL_REMOVE, &flow, sizeof(flow), NULL, 0) == ~0u);
			CHECK(is_connected(client, server));
		}
		if (i == 2) {
			char buffer[8];

			CHECK(!command(IOCTL_ABORT, &flow, sizeof(flow), NULL, 0), "%lu", GetLastError());
			CHECK(is_readable(client, 5000) && recv(client, buffer, 8, 0) <= 0);
			CHECK(is_readable(server, 5000) && recv(server, buffer, 8, 0) <= 0);
		}
		closesocket(client);
		closesocket(server);
		for (port = local_port(listener); port && (state = get_state()).deleted_contexts < 2 * (i + 1); Sleep(10))
			if (!--port)
				break;
		port = local_port(listener);
		CHECK(state.deleted_contexts == 2 * (i + 1), "%d: %lu", i, state.deleted_contexts);
		CHECK(state.last_deleted == 0x1000 + GetCurrentProcessId(), "%lx", state.last_deleted);
	}

	/* the callouts can't go before them */
	client = make_socket(SOCK_STREAM);
	CHECK(!connect_to(client, port));
	server = accept_one(listener, 5000);
	get_records(2);
	SetLastError(0);
	CHECK(command(IOCTL_UNREGISTER, NULL, 0, NULL, 0) == ~0u && GetLastError() == ERROR_BUSY, "%lu", GetLastError());
	closesocket(client);
	closesocket(server);
	for (i = 0; i < 200 && command(IOCTL_UNREGISTER, NULL, 0, NULL, 0) == ~0u; i++)
		Sleep(10);
	CHECK(i < 200);
	CHECK(!command(IOCTL_REGISTER, NULL, 0, NULL, 0));
	delete_filter(id);
	closesocket(listener);
	get_state();
}

/* what happens without the driver's part */
static void test_unregistered(void)
{
	SOCKET listener, client;
	int port, err;
	UINT64 id;

	listener = make_listener(&port);
	id = add_filter(L_CONNECT, A_PERMIT);
	check_connection(port, listener);
	CHECK(!command(IOCTL_UNREGISTER, NULL, 0, NULL, 0));
	client = make_socket(SOCK_STREAM);
	err = connect_to(client, port);
	CHECK(err == WSAEACCES, "%d", err);
	closesocket(client);
	delete_filter(id);
	id = add_filter_to(0, L_CONNECT, 5, FWP_ACTION_CALLOUT_TERMINATING, A_BLOCK, FWPM_FILTER_FLAG_PERMIT_IF_CALLOUT_UNREGISTERED);
	check_connection(port, listener);
	CHECK(!command(IOCTL_REGISTER, NULL, 0, NULL, 0));
	client = make_socket(SOCK_STREAM);
	err = connect_to(client, port);
	CHECK(err == WSAEACCES, "%d", err);
	closesocket(client);
	delete_filter(id);
	check_connection(port, listener);
	closesocket(listener);
	get_state();
}

static int stress_port;

static DWORD WINAPI stress_thread(void *arg)
{
	int i, bad = 0;

	for (i = 0; i < 40; i++) {
		SOCKET s = make_socket(SOCK_STREAM);

		bad += connect_to(s, stress_port) != 0;
		closesocket(s);
	}
	return bad;
}

/* many at once */
static void test_threads(void)
{
	UINT64 a = add_filter(L_CONNECT, A_PEND), b = add_filter(L_ACCEPT, A_PERMIT);
	SOCKET listener = make_listener(&stress_port), s;
	HANDLE threads[4];
	DWORD bad;
	int i, accepted = 0;

	set((struct settings){ .delay = 0, .answer = A_PERMIT });
	for (i = 0; i < 4; i++)
		threads[i] = CreateThread(NULL, 0, stress_thread, NULL, 0, NULL);
	while (accepted < 160 && (s = accept_one(listener, 5000)) != INVALID_SOCKET) {
		accepted++;
		closesocket(s);
		command(IOCTL_RECORDS, NULL, 0, records, sizeof(records));
	}
	CHECK(accepted == 160, "%d", accepted);
	for (i = 0; i < 4; i++) {
		CHECK(!WaitForSingleObject(threads[i], 30000));
		CHECK(GetExitCodeThread(threads[i], &bad) && !bad, "%lu", bad);
		CloseHandle(threads[i]);
	}
	delete_filter(a);
	delete_filter(b);
	closesocket(listener);
	forget_records();
	get_state();
}

int main(int argc, char **argv)
{
	WCHAR name[MAX_PATH];
	WSADATA data;
	SOCKET s;
	int bits;

	WSAStartup(0x202, &data);
	bits = argc > 1 ? atoi(argv[1]) : sizeof(void *) * 8;
	GetModuleFileNameW(NULL, name, MAX_PATH);
	lstrcpyW(program, wcsrchr(name, '\\'));
	CharLowerW(program);
	engine = open_engine();
	add_callouts(engine);
	if (start_driver(bits)) {
		CHECK(!command(IOCTL_REGISTER, NULL, 0, NULL, 0), "%lu", GetLastError());
		for (v6 = 0; v6 < 2; v6++) {
			address_size = v6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
			s = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
			if (s == INVALID_SOCKET || bind_to(s, 0)) {
				printf("     no IPv%d\n", v6 ? 6 : 4);
				continue;
			}
			closesocket(s);
			RUN(test_values);
			RUN(test_block);
			RUN(test_arbitration);
			RUN(test_pend);
			RUN(test_redirect);
			RUN(test_flows);
			RUN(test_unregistered);
			RUN(test_threads);
		}
		CHECK(!get_state().lost);
		CHECK(!command(IOCTL_UNREGISTER, NULL, 0, NULL, 0));
		stop_driver();
	}
	FwpmEngineClose0(engine);
	return finish("connections");
}
