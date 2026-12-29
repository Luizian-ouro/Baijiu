// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Drivers that bind to network adapters: testprot.sys does what this program
 * says, and tests/net/protocol.py is the other end of the network.
 *
 *     protocol64.exe bits near far [test]	bits of the driver, addresses of both ends
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <windows.h>
#include <winioctl.h>
#include <ntddndis.h>
#include "wintest.h"
#include "testprot.h"

#define S_NOT_SUPPORTED ((LONG)0xc00000bb)
#define S_INVALID_LENGTH ((LONG)0xc0010014)
#define S_BUFFER_TOO_SHORT ((LONG)0xc0010016)
#define S_INVALID_OID ((LONG)0xc0010017)

#define LOOPBACK_TYPE 24

static const char *const names[PROTOCOLS] = { "NDIS 6", "NDIS 5", "NDIS 4" };
static HANDLE device;
static SC_HANDLE service;
static int driver_bits;
static const char *near_address, *far_address;
static SOCKET control = INVALID_SOCKET;
static UCHAR near_mac[6], far_mac[6];
static ULONG near_index;
static struct binding_info bindings[MAX_BINDINGS];
static struct driver_state state;
static struct frame_info frame;
static ULONG opens[PROTOCOLS];	/* numbers of the adapters */

/* --- the other end --- */

static char answer[600000];

static char *tell(const char *format, ...)
{
	char line[200];
	int size = 0, ret;
	va_list args;

	va_start(args, format);
	vsprintf(line, format, args);
	va_end(args);
	strcat(line, "\n");
	if (send(control, line, strlen(line), 0) != (int)strlen(line)) {
		CHECK(0, "no connection to protocol.py");
		exit(finish("protocol"));
	}
	do {
		ret = recv(control, answer + size, sizeof(answer) - 1 - size, 0);
		if (ret <= 0) {
			CHECK(0, "no answer from protocol.py");
			exit(finish("protocol"));
		}
		size += ret;
	} while (answer[size - 1] != '\n');
	answer[size - 1] = 0;
	CHECK(strncmp(answer, "error", 5), "%s", line);
	return answer;
}

static void parse_bytes(const char *hex, UCHAR *data, int count)
{
	unsigned int value;

	while (count--) {
		sscanf(hex, "%2x", &value);
		*data++ = value;
		hex += 2;
	}
}

static const char *format_mac(const UCHAR *mac)
{
	static char buffer[4][20];
	static int next;
	char *ret = buffer[next++ & 3];

	sprintf(ret, "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	return ret;
}

static void connect_control(void)
{
	struct sockaddr_in addr = { AF_INET, htons(99) };

	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	control = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(!connect(control, (struct sockaddr *)&addr, sizeof(addr)), "protocol.py isn't there: %d", WSAGetLastError());
	tell("addresses");
	parse_bytes(answer, near_mac, 6);
	parse_bytes(answer + 13, far_mac, 6);
}

/* --- the driver --- */

static BOOL ioctl(DWORD code, void *in, DWORD in_size, void *out, DWORD out_size)
{
	DWORD size = 0;
	BOOL ret = DeviceIoControl(device, code, in, in_size, out, out_size, &size, NULL);

	if (ret)
		CHECK(size == out_size, "%lx: %lu bytes instead of %lu", code, size, out_size);
	return ret;
}

static void get_state(void)
{
	CHECK(ioctl(IOCTL_PROT_STATE, NULL, 0, &state, sizeof(state)));
}

static BOOL start_driver(void)
{
	char path[MAX_PATH];
	SERVICE_STATUS status;
	SC_HANDLE manager;
	DWORD value = 4711;
	HKEY key;

	GetModuleFileNameA(NULL, path, sizeof(path));
	sprintf(strrchr(path, '\\') + 1, "testprot%d.sys", driver_bits);
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	CHECK(manager != NULL);
	/* left over from a run that crashed */
	if ((service = OpenServiceA(manager, TESTPROT_NAME, SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, TESTPROT_NAME, TESTPROT_NAME, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	CHECK(service != NULL);
	CloseServiceHandle(manager);
	if (!service)
		return FALSE;
	CHECK(!RegCreateKeyA(HKEY_LOCAL_MACHINE, "System\\CurrentControlSet\\Services\\" TESTPROT_NAME "\\Parameters", &key));
	CHECK(!RegSetValueExA(key, "TestNumber", 0, REG_DWORD, (BYTE *)&value, sizeof(value)));
	RegCloseKey(key);
	CHECK(StartServiceA(service, 0, NULL));
	device = CreateFileA("\\\\.\\" TESTPROT_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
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

static int find_binding(ULONG protocol, ULONG index)
{
	WCHAR name[80] = L"";
	int i;

	CHECK(ioctl(IOCTL_PROT_BINDINGS, NULL, 0, bindings, sizeof(bindings)));
	for (i = 0; i < MAX_BINDINGS; i++)
		if (bindings[i].used && bindings[i].protocol == PROT_NDIS6 && bindings[i].index == index)
			wcscpy(name, bindings[i].name);
	if (!name[0])	/* the others don't know the index */
		return -1;
	for (i = 0; i < MAX_BINDINGS; i++)
		if (bindings[i].used && bindings[i].open && bindings[i].protocol == protocol && !wcscmp(bindings[i].name, name))
			return i;
	return -1;
}

static int wait_binding(ULONG protocol, ULONG index)
{
	int i, ret;

	for (i = 0; i < 200 && (ret = find_binding(protocol, index)) < 0; i++)
		Sleep(50);
	return ret;
}

static LONG oid(ULONG adapter, ULONG id, BOOL set, void *data, ULONG length, ULONG *done, ULONG *needed)
{
	static struct oid_request req;

	memset(&req, 0, sizeof(req));
	req.adapter = adapter;
	req.oid = id;
	req.set = set;
	req.length = length;
	if (set)
		memcpy(req.data, data, length);
	else
		memset(req.data, 0xcc, sizeof(req.data));
	if (!ioctl(IOCTL_PROT_OID, &req, sizeof(req), &req, sizeof(req))) {
		CHECK(0, "oid %lx", id);
		return -1;
	}
	if (!set)
		memcpy(data, req.data, length);
	if (done)
		*done = req.done;
	if (needed)
		*needed = req.needed;
	return req.status;
}

static LONG set_filter(ULONG adapter, ULONG filter)
{
	return oid(adapter, OID_GEN_CURRENT_PACKET_FILTER, TRUE, &filter, sizeof(filter), NULL, NULL);
}

static void set_mode(ULONG adapter, ULONG mode)
{
	struct mode_request req = { adapter, mode };

	CHECK(ioctl(IOCTL_PROT_MODE, &req, sizeof(req), NULL, 0));
}

static BOOL read_frame(ULONG adapter)
{
	static struct frame_info info;

	*(ULONG *)&info = adapter;
	if (!ioctl(IOCTL_PROT_READ, &info, sizeof(info), &frame, sizeof(frame))) {
		CHECK(0, "reading from %lu", adapter);
		return FALSE;
	}
	return frame.length != 0;
}

/* one of ours, not something that Linux sends now and then */
static BOOL read_test_frame(ULONG adapter)
{
	while (read_frame(adapter))
		if (frame.data[12] == 0x88 && (frame.data[13] == (TYPE_TEST & 0xff) || frame.data[13] == (TYPE_OTHER & 0xff)))
			return TRUE;
	return FALSE;
}

static BOOL wait_frame(ULONG adapter, DWORD timeout)
{
	DWORD start = GetTickCount();

	while (!read_test_frame(adapter)) {
		if (GetTickCount() - start > timeout)
			return FALSE;
		Sleep(5);
	}
	return TRUE;
}

static void drain(ULONG adapter)
{
	Sleep(100);
	while (read_frame(adapter))
		;
}

/* what protocol.py sends */
static BOOL check_pattern(const UCHAR *data, ULONG size)
{
	ULONG i;

	for (i = 1; i < size; i++)
		if (data[i] != (UCHAR)(i * 3 + data[0]))
			return FALSE;
	return TRUE;
}

/* --- tests --- */

static void test_functions(void)
{
	struct test_result result;

	CHECK(ioctl(IOCTL_PROT_SELF_TEST, NULL, 0, &result, sizeof(result)));
	checks += result.checks;
	failures += result.failures;
	if (result.failures)
		printf("%s", result.report);
	CHECK(result.checks > 40, "%lu", result.checks);
}

static void test_reinitialization(void)
{
	int i;

	for (i = 0; i < 100; i++) {
		get_state();
		if (state.reinit == 3)
			break;
		Sleep(20);
	}
	CHECK(state.reinit == 3 && state.reinit_count == 3, "%lu, %lu", state.reinit, state.reinit_count);
	CHECK(!state.reinit_early);
}

static void test_bindings(void)
{
	MIB_IF_ROW2 row = {{ 0 }};
	NET_IFINDEX index;
	WCHAR guid[50];
	int i, p, found;

	CHECK(!GetBestInterface(inet_addr(far_address), &index));
	near_index = index;
	row.InterfaceIndex = index;
	CHECK(!GetIfEntry2(&row));
	CHECK(!memcmp(row.PhysicalAddress, near_mac, 6));

	/* one adapter for each protocol that wants to know, and the driver opens another one with the third */
	for (p = PROT_NDIS6; p <= PROT_NDIS5; p++) {
		found = wait_binding(p, near_index);
		CHECK(found >= 0, "%s", names[p]);
		opens[p] = found;
	}
	if ((int)opens[PROT_NDIS6] < 0 || (int)opens[PROT_NDIS5] < 0) {
		stop_driver();
		exit(finish("protocol"));
	}
	opens[PROT_NDIS4] = opens[PROT_NDIS5];
	CHECK(ioctl(IOCTL_PROT_OPEN, &opens[PROT_NDIS4], sizeof(ULONG), &opens[PROT_NDIS4], sizeof(ULONG)));
	CHECK(find_binding(PROT_NDIS4, near_index) == opens[PROT_NDIS4], "%lu", opens[PROT_NDIS4]);

	StringFromGUID2(&row.InterfaceGuid, guid, 50);
	for (p = 0; p < PROTOCOLS; p++) {
		struct binding_info *info = &bindings[opens[p]];

		CHECK(!wcsncmp(info->name, L"\\Device\\{", 9) && !wcsicmp(info->name + 8, guid), "%s: %ls, not %ls", names[p],
		      info->name, guid);
		CHECK(!info->status, "%s: status %lx", names[p], info->status);
		CHECK(info->selected_medium == 1, "%s: medium %lu", names[p], info->selected_medium);
		for (i = found = 0; i < MAX_BINDINGS; i++)
			found += bindings[i].used && bindings[i].protocol == p && !wcscmp(bindings[i].name, info->name);
		CHECK(found == 1, "%s: %d bindings", names[p], found);
	}
	for (p = PROT_NDIS6; p <= PROT_NDIS5; p++) {
		static const WCHAR prefix[] = L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\testprot\\Parameters\\Adapters\\";
		struct binding_info *info = &bindings[opens[p]];

		CHECK(!wcsnicmp(info->section, prefix, wcslen(prefix)) && !wcsicmp(info->section + wcslen(prefix), guid),
		      "%s: %ls", names[p], info->section);
	}
	for (i = 0; i < MAX_BINDINGS; i++) {
		struct binding_info *info = &bindings[i];

		if (!info->used || info->protocol != PROT_NDIS6)
			continue;
		CHECK(info->type != LOOPBACK_TYPE, "%ls", info->name);
		if (info->index != near_index)
			continue;
		CHECK(info->luid_index == row.InterfaceLuid.Info.NetLuidIndex && info->luid_type == row.InterfaceLuid.Info.IfType);
		CHECK(info->mtu == 1500 && row.Mtu == 1500, "%lu, %lu", info->mtu, row.Mtu);
		CHECK(info->medium == NdisMedium802_3, "%lu", info->medium);
		CHECK(info->connected == MediaConnectStateConnected, "%lu", info->connected);
		CHECK((info->filters & 0x2f) == 0x2f, "%lx", info->filters);
		CHECK(info->max_multicast >= 32, "%lu", info->max_multicast);
		CHECK(info->mac_length == 6 && !memcmp(info->mac, near_mac, 6), "%lu, %s", info->mac_length, format_mac(info->mac));
		CHECK(info->type == IF_TYPE_ETHERNET_CSMACD && info->connector, "%lu", info->type);
		CHECK(info->xmit_speed == row.TransmitLinkSpeed && info->xmit_speed, "%llu", info->xmit_speed);
		CHECK(!wcscmp(info->bound_name, info->name), "%ls", info->bound_name);
		CHECK(!wcscmp(info->instance, row.Description), "%ls, not %ls", info->instance, row.Description);
	}
	get_state();
	CHECK(state.opens[PROT_NDIS6] >= 1 && state.opens[PROT_NDIS5] >= 1 && state.opens[PROT_NDIS4] == 1);
	CHECK(state.binds_complete >= 2, "%lu", state.binds_complete);
	CHECK(state.restarts >= 1, "%lu", state.restarts);
}

static void test_requests(void)
{
	UCHAR data[2048], list[4 * 6];
	ULONG value, done, needed, *oids = (ULONG *)data;
	int i, p;

	for (p = 0; p < PROTOCOLS; p++) {
		ULONG a = opens[p], has = 0;
		LONG status;

		status = oid(a, OID_GEN_SUPPORTED_LIST, FALSE, data, sizeof(data), &done, &needed);
		CHECK(!status && done > 20 * 4 && !(done & 3), "%s: %lx, %lu", names[p], status, done);
		for (i = 0; i < (int)done / 4; i++)
			if (oids[i] == OID_GEN_CURRENT_PACKET_FILTER || oids[i] == OID_802_3_CURRENT_ADDRESS || oids[i] == OID_GEN_XMIT_OK)
				has++;
		CHECK(has == 3, "%s: %lu", names[p], has);
		status = oid(a, OID_GEN_SUPPORTED_LIST, FALSE, data, 8, NULL, &needed);
		CHECK((status == S_BUFFER_TOO_SHORT || status == S_INVALID_LENGTH) && needed == done, "%s: %lx, %lu", names[p], status, needed);
		status = oid(a, OID_802_3_CURRENT_ADDRESS, FALSE, data, 6, &done, NULL);
		CHECK(!status && done == 6 && !memcmp(data, near_mac, 6), "%s: %lx, %lu", names[p], status, done);
		status = oid(a, OID_802_3_PERMANENT_ADDRESS, FALSE, data, 100, &done, NULL);
		CHECK(!status && done == 6 && !memcmp(data, near_mac, 6), "%s: %lx, %lu", names[p], status, done);
		status = oid(a, OID_802_3_CURRENT_ADDRESS, FALSE, data, 5, NULL, &needed);
		CHECK((status == S_BUFFER_TOO_SHORT || status == S_INVALID_LENGTH) && needed == 6, "%s: %lx, %lu", names[p], status, needed);
		status = oid(a, OID_GEN_MAXIMUM_FRAME_SIZE, FALSE, &value, 4, NULL, NULL);
		CHECK(!status && value == 1500, "%s: %lx, %lu", names[p], status, value);
		status = oid(a, OID_GEN_MAXIMUM_TOTAL_SIZE, FALSE, &value, 4, NULL, NULL);
		CHECK(!status && value == 1514, "%s: %lx, %lu", names[p], status, value);
		status = oid(a, OID_GEN_MEDIA_IN_USE, FALSE, &value, 4, NULL, NULL);
		CHECK(!status && value == NdisMedium802_3, "%s: %lx, %lu", names[p], status, value);
		status = oid(a, OID_GEN_MEDIA_CONNECT_STATUS, FALSE, &value, 4, NULL, NULL);
		CHECK(!status && value == NdisMediaStateConnected, "%s: %lx, %lu", names[p], status, value);
		status = oid(a, OID_GEN_LINK_SPEED, FALSE, &value, 4, NULL, NULL);
		CHECK(!status && value, "%s: %lx, %lu", names[p], status, value);
		status = oid(a, OID_GEN_VENDOR_DESCRIPTION, FALSE, data, 200, &done, NULL);
		CHECK(!status && done > 1 && done < 200 && !data[done - 1] && strlen((char *)data) == done - 1,
		      "%s: %lx, %lu", names[p], status, done);
		status = oid(a, OID_GEN_XMIT_OK, FALSE, &value, 4, NULL, NULL);
		CHECK(!status, "%s: %lx", names[p], status);
		/* there is nothing to set there */
		status = oid(a, OID_GEN_XMIT_OK, TRUE, &value, 4, NULL, NULL);
		CHECK(status == S_NOT_SUPPORTED || status == S_INVALID_OID, "%s: %lx", names[p], status);
		status = oid(a, 0xff123456, FALSE, &value, 4, NULL, NULL);
		CHECK(status == S_NOT_SUPPORTED || status == S_INVALID_OID, "%s: %lx", names[p], status);

		/* each has a filter of its own */
		status = oid(a, OID_GEN_CURRENT_PACKET_FILTER, FALSE, &value, 4, NULL, NULL);
		CHECK(!status && !value, "%s: %lx, %lx", names[p], status, value);
		status = set_filter(a, NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST);
		CHECK(!status, "%s: %lx", names[p], status);
		status = oid(a, OID_GEN_CURRENT_PACKET_FILTER, FALSE, &value, 4, NULL, NULL);
		CHECK(!status && value == (NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST), "%s: %lx, %lx", names[p], status, value);
		status = set_filter(a, NDIS_PACKET_TYPE_SMT);
		CHECK(status == S_NOT_SUPPORTED, "%s: %lx", names[p], status);
		value = 0;
		status = oid(a, OID_GEN_CURRENT_PACKET_FILTER, TRUE, &value, 3, NULL, NULL);
		CHECK(status == S_INVALID_LENGTH || status == S_BUFFER_TOO_SHORT, "%s: %lx", names[p], status);
		status = set_filter(a, 0);
		CHECK(!status, "%s: %lx", names[p], status);

		memset(list, 0x01, sizeof(list));
		list[11] = 2;
		list[17] = 3;
		status = oid(a, OID_802_3_MULTICAST_LIST, TRUE, list, 18, &done, NULL);
		CHECK(!status && done == 18, "%s: %lx, %lu", names[p], status, done);
		status = oid(a, OID_802_3_MULTICAST_LIST, FALSE, data, sizeof(data), &done, NULL);
		CHECK(!status && done == 18 && !memcmp(data, list, 18), "%s: %lx, %lu", names[p], status, done);
		status = oid(a, OID_802_3_MULTICAST_LIST, TRUE, list, 17, NULL, NULL);
		CHECK(status == S_INVALID_LENGTH, "%s: %lx", names[p], status);
		status = oid(a, OID_802_3_MULTICAST_LIST, TRUE, list, 0, NULL, NULL);
		CHECK(!status, "%s: %lx", names[p], status);
		status = oid(a, OID_802_3_MULTICAST_LIST, FALSE, data, sizeof(data), &done, NULL);
		CHECK(!status && !done, "%s: %lx, %lu", names[p], status, done);
	}
}

static const UCHAR broadcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const UCHAR group1[6] = { 0x03, 0x00, 0x5e, 0x11, 0x11, 0x01 }, group2[6] = { 0x03, 0x00, 0x5e, 0x11, 0x11, 0x02 };
static const UCHAR other_mac[6] = { 0x02, 0x33, 0x44, 0x55, 0x66, 0x77 };

/* the bits are those of the frames in that order */
static ULONG receive_kinds(int p)
{
	const UCHAR *to[5] = { near_mac, broadcast, group1, group2, other_mac };
	ULONG i, tag, ret = 0;

	drain(opens[p]);
	for (i = 0; i < 5; i++)
		tell("send %x %s 100 %lu", TYPE_TEST, format_mac(to[i]), i + 1);
	Sleep(150);
	while (read_test_frame(opens[p])) {
		tag = frame.data[14];
		CHECK(tag >= 1 && tag <= 5, "%s: tag %lu", names[p], tag);
		if (tag < 1 || tag > 5)
			break;
		CHECK(!(ret & (1 << (tag - 1))), "%s: frame %lu twice", names[p], tag);
		ret |= 1 << (tag - 1);
		CHECK(frame.length == 100, "%s: length %lu", names[p], frame.length);
		CHECK(!memcmp(frame.data, to[tag - 1], 6) && !memcmp(frame.data + 6, far_mac, 6) &&
		      check_pattern(frame.data + 14, 86), "%s: frame %lu", names[p], tag);
		CHECK(!frame.loopback, "%s", names[p]);
		if (p == PROT_NDIS6)
			CHECK(frame.type == htons(TYPE_TEST), "%lx", frame.type);
		else
			CHECK(frame.header == 14, "%s: header %lu", names[p], frame.header);
	}
	return ret;
}

static void test_receive(void)
{
	static const struct {
		ULONG filter, expect;
	} filters[] = {
		{ 0, 0 },
		{ NDIS_PACKET_TYPE_DIRECTED, 1 },
		{ NDIS_PACKET_TYPE_BROADCAST, 2 },
		{ NDIS_PACKET_TYPE_MULTICAST, 4 },
		{ NDIS_PACKET_TYPE_ALL_MULTICAST, 4 | 8 },
		{ NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST | NDIS_PACKET_TYPE_MULTICAST, 7 },
		{ NDIS_PACKET_TYPE_PROMISCUOUS, 31 },
	};
	ULONG i, got;
	int p;

	for (p = 0; p < PROTOCOLS; p++) {
		CHECK(!oid(opens[p], OID_802_3_MULTICAST_LIST, TRUE, (void *)group1, 6, NULL, NULL));
		for (i = 0; i < sizeof(filters) / sizeof(filters[0]); i++) {
			CHECK(!set_filter(opens[p], filters[i].filter));
			got = receive_kinds(p);
			CHECK(got == filters[i].expect, "%s, filter %lx: %lx", names[p], filters[i].filter, got);
		}
	}

	/* all at once, each frame goes to those that want it */
	CHECK(!set_filter(opens[PROT_NDIS6], NDIS_PACKET_TYPE_DIRECTED));
	CHECK(!set_filter(opens[PROT_NDIS5], NDIS_PACKET_TYPE_BROADCAST));
	CHECK(!set_filter(opens[PROT_NDIS4], NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST));
	for (p = 0; p < PROTOCOLS; p++)
		drain(opens[p]);
	got = receive_kinds(PROT_NDIS6);
	CHECK(got == 1, "%lx", got);
	CHECK(read_test_frame(opens[PROT_NDIS5]) && frame.data[14] == 2 && !read_test_frame(opens[PROT_NDIS5]));
	CHECK(read_test_frame(opens[PROT_NDIS4]) && frame.data[14] == 1 && read_test_frame(opens[PROT_NDIS4]) &&
	      frame.data[14] == 2 && !read_test_frame(opens[PROT_NDIS4]));

	/* the first one has said which types it wants */
	for (p = 0; p < PROTOCOLS; p++)
		CHECK(!set_filter(opens[p], NDIS_PACKET_TYPE_PROMISCUOUS));
	tell("send %x %s 100 9", TYPE_OTHER, format_mac(near_mac));
	CHECK(wait_frame(opens[PROT_NDIS5], 3000) && frame.data[14] == 9);
	CHECK(wait_frame(opens[PROT_NDIS4], 3000) && frame.data[14] == 9);
	CHECK(!wait_frame(opens[PROT_NDIS6], 100));

	/* sizes */
	for (i = 0; i < 6; i++) {
		static const ULONG sizes[] = { 15, 19, 60, 1000, 1513, 1514 };

		tell("send %x %s %lu 77", TYPE_TEST, format_mac(near_mac), sizes[i]);
		for (p = 0; p < PROTOCOLS; p++) {
			CHECK(wait_frame(opens[p], 3000), "%s: %lu", names[p], sizes[i]);
			CHECK(frame.length == sizes[i], "%s: %lu, not %lu", names[p], frame.length, sizes[i]);
			CHECK(check_pattern(frame.data + 14, sizes[i] - 14), "%s: %lu", names[p], sizes[i]);
		}
	}

	/* one in a VLAN has its tag, for those that want this type */
	tell("send %x %s 100 78 5", TYPE_TEST, format_mac(near_mac));
	for (p = 0; p < PROTOCOLS; p++) {
		static const UCHAR tag[] = { 0x81, 0x00, 0x00, 0x05, TYPE_TEST >> 8, TYPE_TEST & 0xff };
		BOOL found = FALSE;

		for (i = 0; i < 100 && !found; i++) {
			while (!found && read_frame(opens[p]))
				found = !memcmp(frame.data + 12, tag, sizeof(tag));
			if (!found)
				Sleep(20);
		}
		CHECK(found && frame.length == 104 && check_pattern(frame.data + 18, 86), "%s: %d, %lu", names[p], found, frame.length);
	}
	get_state();
	CHECK(!state.bad, "%s", state.bad_text);
}

/* the driver asks for a part of the data */
static void test_transfer(void)
{
	ULONG before, i;

	get_state();
	before = state.transferred;
	set_mode(opens[PROT_NDIS4], MODE_TRANSFER);
	CHECK(!set_filter(opens[PROT_NDIS4], NDIS_PACKET_TYPE_DIRECTED));
	drain(opens[PROT_NDIS4]);
	for (i = 0; i < 5; i++) {
		tell("send %x %s %lu %lu", TYPE_TEST, format_mac(near_mac), 30 + i * 371, i + 1);
		CHECK(wait_frame(opens[PROT_NDIS4], 3000), "%lu", i);
		CHECK(frame.length == 30 + i * 371 && frame.data[14] == i + 1 && frame.parts == 2 &&
		      check_pattern(frame.data + 14, frame.length - 14), "%lu: %lu, %lu", i, frame.length, frame.parts);
	}
	set_mode(opens[PROT_NDIS4], 0);
	get_state();
	CHECK(state.transferred >= before + 5, "%lu", state.transferred - before);
	CHECK(state.receive_complete, "nothing has said that all frames were received");
	CHECK(!state.bad, "%s", state.bad_text);
}

/* the driver has frames for a while before it gives them back */
static void test_keep(void)
{
	ULONG i, before;
	int p;

	for (p = PROT_NDIS6; p <= PROT_NDIS5; p++) {
		CHECK(!set_filter(opens[p], NDIS_PACKET_TYPE_DIRECTED));
		get_state();
		before = state.kept;
		drain(opens[p]);
		set_mode(opens[p], MODE_KEEP);
		for (i = 0; i < 60; i++)
			tell("send %x %s 200 %lu", TYPE_TEST, format_mac(near_mac), i);
		for (i = 0; i < 60; i++)
			CHECK(wait_frame(opens[p], 3000) && frame.data[14] == i, "%s: %lu", names[p], i);
		get_state();
		CHECK(state.kept >= before + 60, "%s: %lu", names[p], state.kept - before);
		set_mode(opens[p], 0);
		tell("send %x %s 200 99", TYPE_TEST, format_mac(near_mac));
		CHECK(wait_frame(opens[p], 3000) && frame.data[14] == 99, "%s", names[p]);
	}
	CHECK(!state.bad, "%s", state.bad_text);
}

static struct send_request request;

static void send_frames(int p, ULONG lists, ULONG buffers, ULONG parts, ULONG length, ULONG flags, const UCHAR *to)
{
	ULONG i;

	memset(&request, 0, sizeof(request));
	request.adapter = opens[p];
	request.lists = lists;
	request.buffers = buffers;
	request.parts = parts;
	request.length = length;
	request.flags = flags;
	memcpy(request.data, to, 6);
	memcpy(request.data + 6, near_mac, 6);
	request.data[12] = TYPE_TEST >> 8;
	request.data[13] = TYPE_TEST & 0xff;
	for (i = 14; i < min(length, sizeof(request.data)); i++)
		request.data[i] = i * 5 + length;
	if (length > 14 && lists * buffers > 1)
		request.data[14] = 0;
	CHECK(ioctl(IOCTL_PROT_SEND, &request, sizeof(request), &request, sizeof(request)));
}

static void test_send(void)
{
	static const struct {
		ULONG lists, buffers, parts, length, flags;
	} tests[] = {
		{ 1, 1, 1, 60, 0 }, { 1, 1, 1, 1514, 0 }, { 1, 1, 3, 1000, 0 }, { 1, 1, 7, 61, SEND_AT_DISPATCH },
		{ 1, 1, 1, 15, 0 }, { 10, 1, 2, 300, 0 }, { 40, 1, 1, 1514, SEND_AT_DISPATCH }, { 100, 1, 2, 100, 0 },
		/* for NDIS 6 */
		{ 1, 5, 2, 400, 0 }, { 6, 7, 3, 1200, 0 },
		/* for the others */
		{ 30, 1, 2, 500, SEND_PACKETS }, { 1, 1, 1, 99, SEND_PACKETS | SEND_AT_DISPATCH },
	};
	static UCHAR data[2048];
	ULONG i, j, count, before, after;
	char *pos;
	int p;

	for (p = 0; p < PROTOCOLS; p++) {
		CHECK(!set_filter(opens[p], 0));
		CHECK(!oid(opens[p], OID_GEN_XMIT_OK, FALSE, &before, 4, NULL, NULL));
		for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
			ULONG total = tests[i].lists * tests[i].buffers;

			if (p == PROT_NDIS6 ? tests[i].flags & SEND_PACKETS : tests[i].buffers > 1)
				continue;
			tell("received %x", TYPE_TEST);
			send_frames(p, tests[i].lists, tests[i].buffers, tests[i].parts, tests[i].length, tests[i].flags, far_mac);
			CHECK(!request.status && request.completed == total && !request.failed, "%s, %lu: %lx, %lu, %lu", names[p], i,
			      request.status, request.completed, request.failed);
			tell("received %x", TYPE_TEST);
			count = strtoul(answer, &pos, 10);
			CHECK(count == total, "%s, %lu: %lu frames", names[p], i, count);
			for (j = 0; j < count && j < total; j++) {
				ULONG size;

				pos++;
				size = strcspn(pos, " ") / 2;
				CHECK(size == tests[i].length, "%s, %lu: length %lu", names[p], i, size);
				if (size != tests[i].length)
					break;
				parse_bytes(pos, data, size);
				if (total > 1)
					request.data[14] = j;
				CHECK(!memcmp(data, request.data, size), "%s, %lu: frame %lu", names[p], i, j);
				pos += 2 * size;
			}
		}
		CHECK(!oid(opens[p], OID_GEN_XMIT_OK, FALSE, &after, 4, NULL, NULL));
		CHECK(after >= before + 151, "%s: %lu", names[p], after - before);

		/* larger than the adapter can send */
		send_frames(p, 1, 1, 1, 1600, 0, far_mac);
		CHECK(request.completed == 1 && request.failed == 1, "%s: %lx", names[p], request.status);
		/* no frame at all */
		send_frames(p, 1, 1, 1, 10, 0, far_mac);
		CHECK(request.completed == 1 && request.failed == 1, "%s: %lx", names[p], request.status);
	}
	get_state();
	CHECK(!state.bad, "%s", state.bad_text);
}

/* what is sent also goes to the other protocols, and back if the driver wants that */
static void test_loopback(void)
{
	int p, q;

	for (p = 0; p < PROTOCOLS; p++) {
		CHECK(!set_filter(opens[p], NDIS_PACKET_TYPE_PROMISCUOUS));
		drain(opens[p]);
	}
	for (p = 0; p < PROTOCOLS; p++) {
		send_frames(p, 1, 1, 2, 200, 0, far_mac);
		for (q = 0; q < PROTOCOLS; q++) {
			BOOL found = wait_frame(opens[q], p == q ? 200 : 3000);

			/* NDIS 5 has no other way than to ask for none at all */
			if (p == q) {
				CHECK(!found, "%s", names[p]);
			} else if (p == PROT_NDIS6) {
				CHECK(found && frame.length == 200 && !memcmp(frame.data, request.data, 200), "%s to %s: %d", names[p],
				      names[q], found);
				if (q != PROT_NDIS4)	/* it isn't told */
					CHECK(frame.loopback, "%s to %s", names[p], names[q]);
			}
		}
		for (q = 0; q < PROTOCOLS; q++)
			drain(opens[q]);
		send_frames(p, 1, 1, 2, 200, SEND_LOOPBACK, far_mac);
		for (q = 0; q < PROTOCOLS; q++) {
			CHECK(wait_frame(opens[q], 3000) && frame.length == 200 && !memcmp(frame.data, request.data, 200),
			      "%s to %s", names[p], names[q]);
			CHECK(frame.loopback || q == PROT_NDIS4, "%s to %s", names[p], names[q]);
			CHECK(!wait_frame(opens[q], 50), "%s to %s: twice", names[p], names[q]);
		}
	}
	/* a filter matters for these frames, too */
	for (p = 0; p < PROTOCOLS; p++)
		CHECK(!set_filter(opens[p], NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST));
	send_frames(PROT_NDIS6, 1, 1, 1, 100, SEND_LOOPBACK, far_mac);
	for (q = 0; q < PROTOCOLS; q++)
		CHECK(!wait_frame(opens[q], 100), "%s", names[q]);
	send_frames(PROT_NDIS6, 1, 1, 1, 100, SEND_LOOPBACK, broadcast);
	for (q = 0; q < PROTOCOLS; q++)
		CHECK(wait_frame(opens[q], 3000), "%s", names[q]);
}

static USHORT checksum(const UCHAR *data, ULONG size, ULONG sum)
{
	ULONG i;

	for (i = 0; i + 1 < size; i += 2)
		sum += data[i] << 8 | data[i + 1];
	if (size & 1)
		sum += data[size - 1] << 8;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return ~sum;
}

/* Linux joins the segments of connections and leaves the checksums to the hardware.  Drivers must not see that. */
static void test_connection(void)
{
	static char data[300000], back[sizeof(data)];
	struct sockaddr_in addr = { AF_INET, htons(7) }, own;
	ULONG i, sum[PROTOCOLS][2] = {{ 0 }}, bad_frames = 0;
	int p, size, sent, done, ret;
	SOCKET s;

	for (p = 0; p < PROTOCOLS; p++) {
		CHECK(!set_filter(opens[p], NDIS_PACKET_TYPE_PROMISCUOUS));
		drain(opens[p]);
	}
	for (i = 0; i < sizeof(data); i++)
		data[i] = 'a' + i % 26;
	s = socket(AF_INET, SOCK_STREAM, 0);
	addr.sin_addr.s_addr = inet_addr(far_address);
	CHECK(!connect(s, (struct sockaddr *)&addr, sizeof(addr)), "%d", WSAGetLastError());
	size = sizeof(own);
	getsockname(s, (struct sockaddr *)&own, &size);
	for (sent = done = 0; done < (int)sizeof(data);) {
		if (sent < (int)sizeof(data) && sent - done < 100000) {
			ret = send(s, data + sent, min(30000, (int)sizeof(data) - sent), 0);
			if (ret <= 0)
				break;
			sent += ret;
			continue;
		}
		if ((ret = recv(s, back + done, sizeof(back) - done, 0)) <= 0)
			break;
		done += ret;
	}
	CHECK(sent == sizeof(data) && done == sizeof(data), "%d, %d", sent, done);
	closesocket(s);
	Sleep(500);
	get_state();
	CHECK(!state.dropped, "%lu", state.dropped);
	for (p = 0; p < PROTOCOLS; p++) {
		while (read_frame(opens[p])) {
			const UCHAR *ip = frame.data + 14, *tcp = ip + 20;
			ULONG total = ip[2] << 8 | ip[3], outgoing;

			if (frame.data[12] != 0x08 || frame.data[13] || ip[9] != IPPROTO_TCP || ip[0] != 0x45)
				continue;
			outgoing = !memcmp(tcp, &own.sin_port, 2);
			if (!outgoing && memcmp(tcp + 2, &own.sin_port, 2))
				continue;
			if (frame.length > 1514 || total + 14 > frame.length || checksum(ip, 20, 0) ||
			    checksum(tcp, total - 20, checksum(ip + 12, 8, 0) ^ 0xffff) !=
			    (USHORT)(IPPROTO_TCP + total - 20) || (frame.loopback != outgoing && p != PROT_NDIS4)) {
				if (bad_frames++ < 5)
					printf("%s: length %lu, %lu, checksums %04x, %04x, outgoing %lu, %lu\n", names[p], frame.length, total,
					       checksum(ip, 20, 0), checksum(tcp, total - 20, checksum(ip + 12, 8, 0) ^ 0xffff), outgoing,
					       frame.loopback);
			}
			sum[p][outgoing] += total - 20 - (tcp[12] >> 4) * 4;
		}
		/* there may be some twice */
		CHECK(sum[p][0] >= sizeof(data) && sum[p][1] >= sizeof(data), "%s: %lu, %lu", names[p], sum[p][0], sum[p][1]);
	}
	CHECK(!bad_frames, "%lu", bad_frames);
}

static void test_link(void)
{
	struct driver_state before;
	ULONG value;
	int p, i;

	get_state();
	before = state;
	tell("link down");
	for (i = 0; i < 100; i++) {
		get_state();
		if (state.disconnects[0] > before.disconnects[0] && state.disconnects[1] > before.disconnects[1] &&
		    state.disconnects[2] > before.disconnects[2])
			break;
		Sleep(50);
	}
	for (p = 0; p < PROTOCOLS; p++) {
		CHECK(state.disconnects[p] == before.disconnects[p] + 1, "%s: %lu, %lu", names[p], before.disconnects[p], state.disconnects[p]);
		CHECK(!oid(opens[p], OID_GEN_MEDIA_CONNECT_STATUS, FALSE, &value, 4, NULL, NULL) && value == NdisMediaStateDisconnected,
		      "%s: %lu", names[p], value);
	}
	CHECK(state.last_connect_state == MediaConnectStateDisconnected, "%lu", state.last_connect_state);
	tell("link up");
	for (i = 0; i < 100; i++) {
		get_state();
		if (state.connects[0] > before.connects[0] && state.connects[1] > before.connects[1] &&
		    state.connects[2] > before.connects[2])
			break;
		Sleep(50);
	}
	for (p = 0; p < PROTOCOLS; p++) {
		CHECK(state.connects[p] == before.connects[p] + 1, "%s: %lu, %lu", names[p], before.connects[p], state.connects[p]);
		CHECK(!oid(opens[p], OID_GEN_MEDIA_CONNECT_STATUS, FALSE, &value, 4, NULL, NULL) && value == NdisMediaStateConnected,
		      "%s: %lu", names[p], value);
	}
	CHECK(state.last_connect_state == MediaConnectStateConnected && state.last_speed, "%lu", state.last_connect_state);
	CHECK(state.status_complete >= 4, "%lu", state.status_complete);
	/* and it works as before */
	for (p = 0; p < PROTOCOLS; p++) {
		CHECK(!set_filter(opens[p], NDIS_PACKET_TYPE_DIRECTED));
		drain(opens[p]);
	}
	tell("send %x %s 100 50", TYPE_TEST, format_mac(near_mac));
	for (p = 0; p < PROTOCOLS; p++)
		CHECK(wait_frame(opens[p], 3000), "%s", names[p]);
}

/* an adapter that comes and goes */
static void test_adapters(void)
{
	struct driver_state before;
	ULONG index, by_name;
	int round, i, p, found[2];

	for (round = 0; round < 3; round++) {
		get_state();
		before = state;
		index = atoi(tell("add near%d", round + 2));
		for (p = PROT_NDIS6; p <= PROT_NDIS5; p++) {
			found[p] = wait_binding(p, index);
			CHECK(found[p] >= 0, "%d: %s", round, names[p]);
			if (found[p] < 0)
				return;
			CHECK(found[p] != opens[p]);
			CHECK(!set_filter(found[p], NDIS_PACKET_TYPE_PROMISCUOUS), "%s", names[p]);
		}
		by_name = found[PROT_NDIS5];
		CHECK(ioctl(IOCTL_PROT_OPEN, &by_name, sizeof(by_name), &by_name, sizeof(by_name)));
		get_state();
		CHECK(state.binds[0] == before.binds[0] + 1 && state.binds[1] == before.binds[1] + 1, "%lu, %lu",
		      state.binds[0] - before.binds[0], state.binds[1] - before.binds[1]);
		/* once also with frames that the driver still has */
		if (round == 1)
			for (p = PROT_NDIS6; p <= PROT_NDIS5; p++)
				set_mode(found[p], MODE_KEEP);
		/* close it before or after the adapter has gone */
		if (round != 2)
			CHECK(ioctl(IOCTL_PROT_CLOSE, &by_name, sizeof(by_name), NULL, 0));
		tell("remove near%d", round + 2);
		for (i = 0; i < 200 && (find_binding(PROT_NDIS6, index) >= 0 || find_binding(PROT_NDIS5, index) >= 0 ||
					bindings[found[0]].used || bindings[found[1]].used); i++)
			Sleep(50);
		CHECK(!bindings[found[0]].used && !bindings[found[1]].used, "%d", round);
		get_state();
		CHECK(state.unbinds[0] == before.unbinds[0] + 1 && state.unbinds[1] == before.unbinds[1] + 1, "%lu, %lu",
		      state.unbinds[0] - before.unbinds[0], state.unbinds[1] - before.unbinds[1]);
		if (round == 2) {
			ULONG first = opens[PROT_NDIS4];

			opens[PROT_NDIS4] = by_name;
			send_frames(PROT_NDIS4, 1, 1, 1, 100, 0, far_mac);
			CHECK(request.completed == 1 && request.failed == 1, "%lx", request.status);
			opens[PROT_NDIS4] = first;
			CHECK(ioctl(IOCTL_PROT_CLOSE, &by_name, sizeof(by_name), NULL, 0));
		}
		CHECK(!state.bad, "%s", state.bad_text);
	}
	/* the first one is still there */
	for (p = 0; p < PROTOCOLS; p++)
		CHECK(find_binding(p, near_index) == opens[p], "%s", names[p]);
}

/* the driver asks for being unbound, and for being bound again */
static void test_rebind(void)
{
	struct driver_state before;
	int i;

	get_state();
	before = state;
	CHECK(ioctl(IOCTL_PROT_UNBIND, &opens[PROT_NDIS6], sizeof(ULONG), NULL, 0));
	for (i = 0; i < 100 && find_binding(PROT_NDIS6, near_index) >= 0; i++)
		Sleep(50);
	get_state();
	CHECK(state.unbinds[0] == before.unbinds[0] + 1, "%lu", state.unbinds[0] - before.unbinds[0]);
	CHECK(state.unbinds[1] == before.unbinds[1], "%lu", state.unbinds[1] - before.unbinds[1]);
	/* it stays like that */
	Sleep(300);
	CHECK(find_binding(PROT_NDIS6, near_index) < 0);
	CHECK(ioctl(IOCTL_PROT_REBIND, NULL, 0, NULL, 0));
	i = wait_binding(PROT_NDIS6, near_index);
	CHECK(i >= 0);
	if (i < 0)
		return;
	opens[PROT_NDIS6] = i;
	CHECK(!set_filter(i, NDIS_PACKET_TYPE_DIRECTED));
	tell("send %x %s 100 51", TYPE_TEST, format_mac(near_mac));
	CHECK(wait_frame(i, 3000) && frame.data[14] == 51);
	get_state();
	CHECK(state.binds[1] == before.binds[1], "%lu", state.binds[1] - before.binds[1]);
	CHECK(!state.bad, "%s", state.bad_text);
}

/* stopped while it has frames and adapters open, and started again */
static void test_restart(void)
{
	int p, round;

	for (round = 0; round < 2; round++) {
		for (p = 0; p < PROTOCOLS; p++) {
			set_mode(opens[p], MODE_KEEP);
			CHECK(!set_filter(opens[p], NDIS_PACKET_TYPE_PROMISCUOUS));
		}
		tell("send %x %s 100 52", TYPE_TEST, format_mac(near_mac));
		for (p = 0; p < PROTOCOLS; p++)
			CHECK(wait_frame(opens[p], 3000), "%s", names[p]);
		stop_driver();
		if (!start_driver())
			return;
		for (p = PROT_NDIS6; p <= PROT_NDIS5; p++)
			opens[p] = wait_binding(p, near_index);
		CHECK((int)opens[0] >= 0 && (int)opens[1] >= 0);
		if ((int)opens[0] < 0 || (int)opens[1] < 0)
			return;
		opens[PROT_NDIS4] = opens[PROT_NDIS5];
		CHECK(ioctl(IOCTL_PROT_OPEN, &opens[PROT_NDIS4], sizeof(ULONG), &opens[PROT_NDIS4], sizeof(ULONG)));
	}
	get_state();
	CHECK(!state.bad, "%s", state.bad_text);
}

int main(int argc, char **argv)
{
#define TEST(name) { #name, name }
	static const struct {
		const char *name;
		void (*func)(void);
	} tests[] = {
		TEST(test_functions), TEST(test_requests), TEST(test_receive), TEST(test_transfer),
		TEST(test_keep), TEST(test_send), TEST(test_loopback), TEST(test_connection),
		TEST(test_link), TEST(test_adapters), TEST(test_rebind), TEST(test_restart),
	};
	WSADATA data;
	int i;

	if (argc < 4) {
		printf("run tests/net/protocol.py\n");
		return 77;
	}
	driver_bits = atoi(argv[1]);
	near_address = argv[2];
	far_address = argv[3];
	WSAStartup(0x202, &data);
	connect_control();
	if (!start_driver())
		return finish("protocol");
	RUN(test_reinitialization);
	RUN(test_bindings);
	for (i = 0; i < (int)(sizeof(tests) / sizeof(tests[0])); i++) {
		LONG before = failures;

		if (argc > 4 && !strstr(tests[i].name, argv[4]))
			continue;
		tests[i].func();
		printf("%-4s %s\n", failures == before ? "ok" : "FAIL", tests[i].name);
		fflush(stdout);
	}
	stop_driver();
	return finish("protocol");
}
