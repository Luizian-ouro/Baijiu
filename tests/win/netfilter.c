// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Drivers that filter the frames of network adapters: testlwf.sys does what this
 * program says, and tests/net/protocol.py is the other end of the network.
 *
 *     netfilter64.exe bits near far [test]	bits of the driver, addresses of both ends
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <windows.h>
#include <winioctl.h>
#include <ntddndis.h>
#include "wintest.h"
#include "testlwf.h"
#include "testprot.h"
#include "farend.h"

#define S_NOT_SUPPORTED ((LONG)0xc00000bb)
#define S_INVALID_LENGTH ((LONG)0xc0010014)
#define S_BUFFER_TOO_SHORT ((LONG)0xc0010016)
#define S_INVALID_OID ((LONG)0xc0010017)

#define SECOND_NAME "testlwf2"

/* a test driver */
struct driver {
	const char *name;
	SC_HANDLE service;
	HANDLE device;
	char path[MAX_PATH];
	struct module_info modules[MAX_MODULES];
};

static struct driver first = { TESTLWF_NAME }, second = { SECOND_NAME };
static int driver_bits;
static ULONG near_index;
static MIB_IF_ROW2 near_row;
static ULONG number;		/* of the module of the first driver */
static struct lwf_frame frame;

static const UCHAR broadcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

/* --- the drivers --- */

static BOOL ioctl(struct driver *d, DWORD code, void *in, DWORD in_size, void *out, DWORD out_size)
{
	DWORD size = 0;
	BOOL ret = DeviceIoControl(d->device, code, in, in_size, out, out_size, &size, NULL);

	if (ret)
		CHECK(size == out_size, "%lx: %lu bytes instead of %lu", code, size, out_size);
	return ret;
}

static void delete_driver(SC_HANDLE service)
{
	SERVICE_STATUS status;
	int i;

	for (i = 0; i < 200 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED, "state %lu", status.dwCurrentState);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
}

static void stop_driver(struct driver *d)
{
	SERVICE_STATUS status;

	CloseHandle(d->device);
	CHECK(ControlService(d->service, SERVICE_CONTROL_STOP, &status));
	delete_driver(d->service);
	CHECK(DeleteFileA(d->path));
	d->device = NULL;
}

/* drivers of the same group are in the same process */
static BOOL start_driver(struct driver *d, const char *group, BOOL fail)
{
	char source[MAX_PATH], temp[MAX_PATH], name[100];
	SERVICE_STATUS status;
	SC_HANDLE manager;
	DWORD value = fail;
	HKEY key;

	/* two drivers can't have the same file */
	GetModuleFileNameA(NULL, source, sizeof(source));
	sprintf(strrchr(source, '\\') + 1, "testlwf%d.sys", driver_bits);
	GetTempPathA(sizeof(temp), temp);
	snprintf(d->path, sizeof(d->path), "%s%s.sys", temp, d->name);
	CHECK(CopyFileA(source, d->path, FALSE), "%s", d->path);

	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	CHECK(manager != NULL);
	/* left over from a run that crashed */
	if ((d->service = OpenServiceA(manager, d->name, SERVICE_ALL_ACCESS))) {
		ControlService(d->service, SERVICE_CONTROL_STOP, &status);
		delete_driver(d->service);
	}
	d->service = CreateServiceA(manager, d->name, d->name, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				    SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, d->path, group, NULL, NULL, NULL, NULL);
	CHECK(d->service != NULL);
	CloseServiceHandle(manager);
	if (!d->service)
		return FALSE;
	sprintf(name, "System\\CurrentControlSet\\Services\\%s\\Parameters", d->name);
	CHECK(!RegCreateKeyA(HKEY_LOCAL_MACHINE, name, &key));
	CHECK(!RegSetValueExA(key, "FailAttach", 0, REG_DWORD, (BYTE *)&value, sizeof(value)));
	RegCloseKey(key);
	CHECK(StartServiceA(d->service, 0, NULL));
	sprintf(name, "\\\\.\\%s", d->name);
	d->device = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(d->device != INVALID_HANDLE_VALUE);
	return d->device != INVALID_HANDLE_VALUE;
}

static int find_module(struct driver *d, ULONG index)
{
	int i;

	CHECK(ioctl(d, IOCTL_LWF_MODULES, NULL, 0, d->modules, sizeof(d->modules)));
	for (i = 0; i < MAX_MODULES; i++)
		if (d->modules[i].running && d->modules[i].base_index == index)
			return i;
	return -1;
}

static int wait_module(struct driver *d, ULONG index)
{
	int i, ret;

	for (i = 0; i < 200 && (ret = find_module(d, index)) < 0; i++)
		Sleep(50);
	CHECK(ret >= 0, "%s isn't attached to %lu", d->name, index);
	return ret;
}

static struct module_info *get_info(struct driver *d, ULONG module)
{
	CHECK(ioctl(d, IOCTL_LWF_MODULES, NULL, 0, d->modules, sizeof(d->modules)));
	return &d->modules[module];
}

static void set_rule(struct driver *d, ULONG module, BOOL outgoing, ULONG action, USHORT port, UCHAR value)
{
	struct lwf_rule rule = { module, outgoing, action, port, value };

	CHECK(ioctl(d, IOCTL_LWF_RULE, &rule, sizeof(rule), NULL, 0));
}

static void call_module(struct driver *d, DWORD code, ULONG module)
{
	CHECK(ioctl(d, code, &module, sizeof(module), NULL, 0), "%lx", code);
}

static void set_options(struct driver *d, ULONG module, ULONG flags)
{
	struct lwf_options options = { module, flags };

	CHECK(ioctl(d, IOCTL_LWF_OPTIONS, &options, sizeof(options), NULL, 0));
}

/* NDIS does it later */
static void restart_module(struct driver *d, ULONG module)
{
	ULONG i, count = get_info(d, module)->restarts;

	call_module(d, IOCTL_LWF_RESTART, module);
	for (i = 0; i < 200 && get_info(d, module)->restarts == count; i++)
		Sleep(20);
	CHECK(d->modules[module].restarts == count + 1, "%lu, %lu", d->modules[module].restarts, count);
	for (i = 0; i < 200 && !get_info(d, module)->running; i++)
		Sleep(20);
	Sleep(50);
}

static BOOL read_frame(struct driver *d, ULONG module)
{
	if (!ioctl(d, IOCTL_LWF_READ, &module, sizeof(module), &frame, sizeof(frame))) {
		CHECK(0, "reading from %lu", module);
		return FALSE;
	}
	return frame.length != 0;
}

static BOOL wait_frame(struct driver *d, ULONG module, DWORD timeout)
{
	DWORD start = GetTickCount();

	while (!read_frame(d, module)) {
		if (GetTickCount() - start > timeout)
			return FALSE;
		Sleep(5);
	}
	return TRUE;
}

static void drain(struct driver *d, ULONG module)
{
	Sleep(100);
	while (read_frame(d, module))
		;
}

static LONG oid(struct driver *d, ULONG module, ULONG type, ULONG id, void *data, ULONG length, ULONG *done, ULONG *needed)
{
	static struct lwf_oid req;

	memset(&req, 0, sizeof(req));
	req.module = module;
	req.type = type;
	req.oid = id;
	req.length = length;
	if ((type & 0xff) == NdisRequestSetInformation)
		memcpy(req.data, data, length);
	else
		memset(req.data, 0xcc, sizeof(req.data));
	if (!ioctl(d, IOCTL_LWF_OID, &req, sizeof(req), &req, sizeof(req))) {
		CHECK(0, "oid %lx", id);
		return -1;
	}
	if ((type & 0xff) != NdisRequestSetInformation)
		memcpy(data, req.data, length);
	if (done)
		*done = req.done;
	if (needed)
		*needed = req.needed;
	return req.status;
}

/* --- traffic of Linux and of programs --- */

static SOCKET udp_socket(USHORT *port)
{
	struct sockaddr_in addr = { AF_INET };
	int size = sizeof(addr);
	SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);

	addr.sin_addr.s_addr = inet_addr(near_address);
	CHECK(!bind(s, (struct sockaddr *)&addr, sizeof(addr)), "%d", WSAGetLastError());
	getsockname(s, (struct sockaddr *)&addr, &size);
	*port = ntohs(addr.sin_port);
	return s;
}

static void send_text(SOCKET s, const char *text, int size)
{
	struct sockaddr_in addr = { AF_INET, htons(7) };

	addr.sin_addr.s_addr = inet_addr(far_address);
	CHECK(sendto(s, text, size, 0, (struct sockaddr *)&addr, sizeof(addr)) == size, "%d", WSAGetLastError());
}

/* what comes within a time, or "nothing" */
static const char *receive_text(SOCKET s, DWORD timeout)
{
	static char buffer[70000];
	int ret;

	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	ret = recv(s, buffer, sizeof(buffer) - 1, 0);
	if (ret < 0)
		return "nothing";
	buffer[ret] = 0;
	return buffer;
}

/* the server at the other end answers in capital letters */
static const char *ask(SOCKET s, const char *text, DWORD timeout)
{
	send_text(s, text, strlen(text));
	return receive_text(s, timeout);
}

#define CHECK_TEXT(call, expect) do { \
	const char *ret_ = call; \
	CHECK(!strcmp(ret_, expect), "'%.40s' instead of '%.40s'", ret_, expect); \
} while (0)

/* a connection with data in both directions */
static void transfer(ULONG total)
{
	static char data[100000], back[100000];
	struct sockaddr_in addr = { AF_INET, htons(7) };
	ULONG i, sent = 0, done = 0, wrong = 0;
	DWORD timeout = 20000;
	SOCKET s;
	int ret;

	for (i = 0; i < sizeof(data); i++)
		data[i] = 'a' + i % 23;
	s = socket(AF_INET, SOCK_STREAM, 0);
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char *)&timeout, sizeof(timeout));
	addr.sin_addr.s_addr = inet_addr(far_address);
	CHECK(!connect(s, (struct sockaddr *)&addr, sizeof(addr)), "%d", WSAGetLastError());
	while (done < total) {
		if (sent < total && sent - done < 200000) {
			i = sent % sizeof(data);
			ret = send(s, data + i, min(min(30000, sizeof(data) - i), total - sent), 0);
			if (ret <= 0)
				break;
			sent += ret;
			continue;
		}
		if ((ret = recv(s, back, sizeof(back), 0)) <= 0)
			break;
		for (i = 0; i < (ULONG)ret; i++, done++)
			wrong += back[i] != data[done % sizeof(data)] - 32;
	}
	CHECK(sent == total && done == total, "%lu, %lu of %lu, %d", sent, done, total, WSAGetLastError());
	CHECK(!wrong, "%lu", wrong);
	closesocket(s);
}

/* the frames of ours that have arrived at the other end */
static ULONG far_frames(UCHAR data[][2048], ULONG *lengths, ULONG max)
{
	const char *ptr = tell("received %x", TYPE_TEST);
	ULONG i, count = strtoul(ptr, NULL, 10), length;

	for (i = 0; i < count && i < max; i++) {
		ptr = strchr(ptr, ' ') + 1;
		length = strcspn(ptr, " ") / 2;
		lengths[i] = length;
		parse_bytes(ptr, data[i], min(length, 2048));
	}
	return count;
}

/* --- tests --- */

static void test_functions(void)
{
	struct lwf_result result;

	CHECK(ioctl(&first, IOCTL_LWF_SELF_TEST, NULL, 0, &result, sizeof(result)));
	checks += result.checks;
	failures += result.failures;
	if (result.failures)
		printf("%s", result.report);
	CHECK(result.checks >= 9, "%lu", result.checks);
}

static void test_attach(void)
{
	WCHAR guid[50], text[120];
	struct module_info *info;

	info = get_info(&first, number);
	StringFromGUID2(&near_row.InterfaceGuid, guid, 50);
	swprintf(text, 120, L"\\Device\\%ls", guid);
	CHECK(!wcscmp(info->base_name, text), "%ls", info->base_name);
	swprintf(text, 120, L"%ls-{6fd3ba4e-93c2-4f83-8d6f-5a9a1c2b0a01}-0000", guid);
	CHECK(!_wcsicmp(info->name, text), "%ls", info->name);
	CHECK(!wcscmp(info->instance, near_row.Description), "%ls, %ls", info->instance, near_row.Description);
	CHECK(info->revision == 3 && info->size >= 100, "%lu, %lu", info->revision, info->size);
	CHECK(info->index && info->index != near_index, "%lu", info->index);
	CHECK(info->lower_index == near_index, "%lu", info->lower_index);
	CHECK(info->luid_index && info->base_luid_index == near_row.InterfaceLuid.Info.NetLuidIndex, "%lu, %lu",
	      info->luid_index, info->base_luid_index);
	CHECK(info->luid_type == near_row.Type, "%lu", info->luid_type);
	CHECK(info->media == NdisMedium802_3 && info->physical == NdisPhysicalMedium802_3, "%lu, %lu", info->media, info->physical);
	CHECK(info->connect_state == MediaConnectStateConnected && info->duplex == MediaDuplexStateFull, "%lu, %lu",
	      info->connect_state, info->duplex);
	CHECK(info->mac_length == 6 && !memcmp(info->mac, near_mac, 6), "%lu", info->mac_length);
	CHECK(info->xmit_speed == near_row.TransmitLinkSpeed, "%llu, %llu", info->xmit_speed, near_row.TransmitLinkSpeed);
	CHECK(info->connector == 1, "%lu", info->connector);

	CHECK(info->options_set && info->restarts && info->running);
	CHECK(info->attributes == 1 && info->mtu == near_row.Mtu && info->lookahead == near_row.Mtu, "%lu, %lu, %lu",
	      info->attributes, info->mtu, info->lookahead);
	CHECK(info->restart_speed == near_row.TransmitLinkSpeed, "%llu", info->restart_speed);
	CHECK((info->filters & 0x2f) == 0x2f && info->max_multicast >= 32 && info->oids > 20, "%lx, %lu, %lu",
	      info->filters, info->max_multicast, info->oids);
	/* what TCP/IP wants */
	CHECK(info->packet_filter == 0x0b, "%lx", info->packet_filter);
	CHECK(info->multicast_bytes && !(info->multicast_bytes % 6), "%lu", info->multicast_bytes);
}

static void test_requests(void)
{
	static const UCHAR groups[12] = { 1, 0, 0x5e, 1, 2, 3, 1, 0, 0x5e, 1, 2, 4 };
	ULONG value, done, needed;
	UCHAR data[600];
	LONG status;

	status = oid(&first, number, NdisRequestQueryInformation, OID_802_3_CURRENT_ADDRESS, data, 6, &done, &needed);
	CHECK(!status && done == 6 && !memcmp(data, near_mac, 6), "%lx, %lu", status, done);
	status = oid(&first, number, NdisRequestQueryInformation, OID_GEN_MAXIMUM_FRAME_SIZE, &value, 4, &done, &needed);
	CHECK(!status && done == 4 && value == near_row.Mtu, "%lx, %lu", status, value);
	status = oid(&first, number, NdisRequestQueryStatistics, OID_GEN_LINK_STATE, data, sizeof(data), &done, &needed);
	CHECK(!status && done >= NDIS_SIZEOF_LINK_STATE_REVISION_1, "%lx, %lu", status, done);
	status = oid(&first, number, NdisRequestQueryInformation, OID_GEN_CURRENT_PACKET_FILTER, &value, 4, &done, &needed);
	CHECK(!status && value == 0x0b, "%lx, %lx", status, value);
	status = oid(&first, number, NdisRequestQueryInformation, OID_GEN_STATISTICS, data, 10, &done, &needed);
	CHECK(status == S_BUFFER_TOO_SHORT && needed > 100, "%lx, %lu", status, needed);
	status = oid(&first, number, NdisRequestQueryInformation, 0xff123456, data, 4, &done, &needed);
	CHECK(status == S_NOT_SUPPORTED || status == S_INVALID_OID, "%lx", status);
	status = oid(&first, number, NdisRequestSetInformation, OID_802_3_MULTICAST_LIST, (void *)groups, 12, &done, &needed);
	CHECK(!status, "%lx", status);
	status = oid(&first, number, NdisRequestQueryInformation, OID_802_3_MULTICAST_LIST, data, sizeof(data), &done, &needed);
	CHECK(!status && done == 12 && !memcmp(data, groups, 12), "%lx, %lu", status, done);
	value = NDIS_PACKET_TYPE_DIRECTED;
	status = oid(&first, number, NdisRequestSetInformation, OID_GEN_CURRENT_PACKET_FILTER, &value, 4, &done, &needed);
	CHECK(!status, "%lx", status);
	value = 0x0b;
	status = oid(&first, number, NdisRequestSetInformation, OID_GEN_CURRENT_PACKET_FILTER, &value, 4, &done, &needed);
	CHECK(!status, "%lx", status);
	/* nobody below has a function for this */
	status = oid(&first, number, NdisRequestQueryInformation | OID_DIRECT, OID_GEN_MAXIMUM_FRAME_SIZE, &value, 4, &done, &needed);
	CHECK(status == S_NOT_SUPPORTED, "%lx", status);
}

static void test_configuration(void)
{
	struct lwf_config config = { number, FALSE, TRUE, 4711 }, instance = { number, TRUE, TRUE, 4712 };
	WCHAR guid[50], text[200];
	DWORD value, size;

	CHECK(ioctl(&first, IOCTL_LWF_CONFIG, &config, sizeof(config), &config, sizeof(config)) && !config.status, "%lx", config.status);
	CHECK(ioctl(&first, IOCTL_LWF_CONFIG, &instance, sizeof(instance), &instance, sizeof(instance)) && !instance.status,
	      "%lx", instance.status);
	config.set = config.value = 0;
	CHECK(ioctl(&first, IOCTL_LWF_CONFIG, &config, sizeof(config), &config, sizeof(config)) && !config.status, "%lx", config.status);
	CHECK(config.value == 4711, "%lu", config.value);
	StringFromGUID2(&near_row.InterfaceGuid, guid, 50);
	swprintf(text, 200, L"System\\CurrentControlSet\\Services\\testlwf\\Parameters\\Adapters\\%ls", guid);
	size = sizeof(value);
	CHECK(!RegGetValueW(HKEY_LOCAL_MACHINE, text, L"TestValue", RRF_RT_REG_DWORD, NULL, &value, &size) && value == 4711);
	wcscat(text, L"\\{6fd3ba4e-93c2-4f83-8d6f-5a9a1c2b0a01}-0000");
	size = sizeof(value);
	CHECK(!RegGetValueW(HKEY_LOCAL_MACHINE, text, L"TestValue", RRF_RT_REG_DWORD, NULL, &value, &size) && value == 4712);
}

/* frames that only pass */
static void test_pass(void)
{
	static char big[4001];
	struct module_info before;
	USHORT port;
	ULONG i;
	SOCKET s = udp_socket(&port);

	set_rule(&first, number, FALSE, RULE_PASS, port, 0);
	set_rule(&first, number, TRUE, RULE_PASS, port, 0);
	drain(&first, number);
	before = *get_info(&first, number);
	CHECK_TEXT(ask(s, "a small text", 3000), "A SMALL TEXT");
	CHECK(wait_frame(&first, number, 1000) && frame.outgoing && frame.length >= 42 + 12, "%lu, %lu", frame.outgoing, frame.length);
	CHECK(!memcmp(frame.data, far_mac, 6) && !memcmp(frame.data + 6, near_mac, 6) && !memcmp(frame.data + 42, "a small text", 12));
	CHECK(!checksum(frame.data + 14, 20, 0) &&
	      checksum(frame.data + 34, 20, checksum(frame.data + 26, 8, 0) ^ 0xffff) == (USHORT)(17 + 20));
	CHECK(wait_frame(&first, number, 1000) && !frame.outgoing && frame.length >= 42 + 12, "%lu, %lu", frame.outgoing, frame.length);
	CHECK(!memcmp(frame.data, near_mac, 6) && !memcmp(frame.data + 6, far_mac, 6) && !memcmp(frame.data + 42, "A SMALL TEXT", 12));
	CHECK(!checksum(frame.data + 14, 20, 0) &&
	      checksum(frame.data + 34, 20, checksum(frame.data + 26, 8, 0) ^ 0xffff) == (USHORT)(17 + 20));
	CHECK(frame.type == 8, "%lx", frame.type);

	/* in several frames */
	memset(big, 'x', sizeof(big) - 1);
	send_text(s, big, sizeof(big) - 1);
	CHECK(strlen(receive_text(s, 3000)) == sizeof(big) - 1);

	/* other kinds of frames, and all addresses */
	for (i = 0; i < 3; i++) {
		static const ULONG sizes[] = { 60, 333, 1514 };

		tell("send %x %s %lu %lu", TYPE_TEST, format_mac(i == 1 ? broadcast : near_mac), sizes[i], i + 5);
		drain(&first, number);
		tell("send %x %s %lu %lu", TYPE_TEST, format_mac(i == 1 ? broadcast : near_mac), sizes[i], i + 5);
		CHECK(wait_frame(&first, number, 3000) && !frame.outgoing && frame.length == sizes[i], "%lu", frame.length);
		CHECK(check_pattern(frame.data + 14, sizes[i] - 14) && frame.data[14] == i + 5 && frame.type == htons(TYPE_TEST));
	}
	/* with a tag for a VLAN, which the hardware takes out on Windows, too */
	drain(&first, number);
	get_info(&first, number);
	CHECK(first.modules[number].frames[0] > before.frames[0] + 8 && first.modules[number].frames[1] > before.frames[1] + 3);
	/* and all of them have been given back */
	CHECK(first.modules[number].frames[0] == first.modules[number].given_back[0] &&
	      first.modules[number].frames[1] == first.modules[number].given_back[1], "%lu, %lu, %lu, %lu",
	      first.modules[number].frames[0], first.modules[number].given_back[0], first.modules[number].frames[1],
	      first.modules[number].given_back[1]);
	closesocket(s);
	transfer(3000000);
}

static void test_change(void)
{
	USHORT port;
	SOCKET s = udp_socket(&port);

	set_rule(&first, number, FALSE, RULE_PASS, port, 0);
	set_rule(&first, number, TRUE, RULE_CHANGE, port, 'q');
	CHECK_TEXT(ask(s, "outgoing", 3000), "OUTGOINQ");
	set_rule(&first, number, FALSE, RULE_CHANGE, port, '!');
	CHECK_TEXT(ask(s, "both", 3000), "BOT!");
	drain(&first, number);
	CHECK_TEXT(ask(s, "both", 3000), "BOT!");
	/* the driver sees them before */
	CHECK(wait_frame(&first, number, 1000) && frame.outgoing && !memcmp(frame.data + 42, "both", 4));
	CHECK(wait_frame(&first, number, 1000) && !frame.outgoing && !memcmp(frame.data + 42, "BOTQ", 4));
	set_rule(&first, number, TRUE, RULE_PASS, port, 0);
	CHECK_TEXT(ask(s, "incoming", 3000), "INCOMIN!");

	set_rule(&first, number, TRUE, RULE_DROP, port, 0);
	CHECK_TEXT(ask(s, "drop", 300), "nothing");
	set_rule(&first, number, TRUE, RULE_PASS, port, 0);
	set_rule(&first, number, FALSE, RULE_DROP, port, 0);
	CHECK_TEXT(ask(s, "drop", 300), "nothing");
	/* others are not affected */
	transfer(200000);

	set_rule(&first, number, TRUE, RULE_COPY, port, 0);
	set_rule(&first, number, FALSE, RULE_COPY, port, 0);
	CHECK_TEXT(ask(s, "copy", 3000), "COPY");
	CHECK_TEXT(receive_text(s, 200), "nothing");
	set_rule(&first, number, TRUE, RULE_TWICE, port, 0);
	CHECK_TEXT(ask(s, "twice", 3000), "TWICE");
	CHECK_TEXT(receive_text(s, 1000), "TWICE");
	CHECK_TEXT(receive_text(s, 200), "nothing");
	set_rule(&first, number, FALSE, RULE_TWICE, port, 0);
	CHECK_TEXT(ask(s, "four", 3000), "FOUR");
	CHECK_TEXT(receive_text(s, 1000), "FOUR");
	CHECK_TEXT(receive_text(s, 1000), "FOUR");
	CHECK_TEXT(receive_text(s, 1000), "FOUR");
	CHECK_TEXT(receive_text(s, 200), "nothing");
	closesocket(s);
}

static void test_keep(void)
{
	USHORT port;
	SOCKET s = udp_socket(&port);
	int i;

	set_rule(&first, number, FALSE, RULE_PASS, port, 0);
	set_rule(&first, number, TRUE, RULE_KEEP, port, 0);
	CHECK_TEXT(ask(s, "later", 300), "nothing");
	CHECK(get_info(&first, number)->kept == 1, "%lu", first.modules[number].kept);
	transfer(100000);
	set_rule(&first, number, TRUE, RULE_PASS, port, 0);
	CHECK_TEXT(ask(s, "before", 3000), "BEFORE");
	call_module(&first, IOCTL_LWF_RELEASE, number);
	CHECK_TEXT(receive_text(s, 3000), "LATER");
	set_rule(&first, number, FALSE, RULE_KEEP, port, 0);
	for (i = 0; i < 20; i++)
		send_text(s, "incoming", 8);
	CHECK_TEXT(receive_text(s, 300), "nothing");
	CHECK(get_info(&first, number)->kept == 20, "%lu", first.modules[number].kept);
	set_rule(&first, number, FALSE, RULE_PASS, port, 0);
	call_module(&first, IOCTL_LWF_RELEASE, number);
	for (i = 0; i < 20; i++)
		CHECK_TEXT(receive_text(s, 3000), "INCOMING");
	CHECK(!get_info(&first, number)->kept);
	closesocket(s);
}

/* When a driver has too many frames, it can only get more as long as it is in its function. */
static void test_resources(void)
{
	static const int count = 2600;
	USHORT port;
	SOCKET s = udp_socket(&port);
	int i;

	set_rule(&first, number, TRUE, RULE_PASS, port, 0);
	set_rule(&first, number, FALSE, RULE_KEEP, port, 0);
	for (i = 0; i < count; i++)
		tell("send %x %s 60 1", TYPE_TEST, format_mac(near_mac));
	Sleep(200);
	get_info(&first, number);
	CHECK(first.modules[number].kept >= 2000 && first.modules[number].kept < 2100 && first.modules[number].resources >= 500,
	      "%lu, %lu", first.modules[number].kept, first.modules[number].resources);
	/* the driver has passed on copies */
	set_rule(&first, number, FALSE, RULE_CHANGE, port, '?');
	CHECK_TEXT(ask(s, "copies", 3000), "COPIE?");
	transfer(300000);
	set_rule(&first, number, FALSE, RULE_DROP, port, 0);
	CHECK_TEXT(ask(s, "drop", 300), "nothing");
	set_rule(&first, number, FALSE, RULE_PASS, port, 0);
	call_module(&first, IOCTL_LWF_RELEASE, number);
	i = get_info(&first, number)->resources;
	CHECK_TEXT(ask(s, "normal", 3000), "NORMAL");
	transfer(300000);
	CHECK(get_info(&first, number)->resources == (ULONG)i && !first.modules[number].kept);
	closesocket(s);
}

static struct lwf_send request;

static void send_frames(ULONG lists, ULONG buffers, ULONG parts, ULONG length, ULONG flags)
{
	request.module = number;
	request.lists = lists;
	request.buffers = buffers;
	request.parts = parts;
	request.length = length;
	request.flags = flags;
	CHECK(ioctl(&first, IOCTL_LWF_SEND, &request, sizeof(request), &request, sizeof(request)));
	CHECK(request.completed == lists * buffers, "%lu", request.completed);
}

static void make_test_frame(const UCHAR *to, const UCHAR *from, ULONG length)
{
	ULONG i;

	memcpy(request.data, to, 6);
	memcpy(request.data + 6, from, 6);
	request.data[12] = TYPE_TEST >> 8;
	request.data[13] = TYPE_TEST & 0xff;
	for (i = 14; i < length; i++)
		request.data[i] = i;
}

/* frames that the driver makes */
static void test_own_frames(void)
{
	static UCHAR data[64][2048];
	static const struct { ULONG lists, buffers, parts, length, flags; } sends[] = {
		{ 1, 1, 1, 60, 0 }, { 1, 1, 3, 1514, SEND_AT_DISPATCH }, { 10, 1, 2, 200, 0 }, { 1, 8, 1, 100, 0 },
		{ 5, 6, 3, 777, SEND_AT_DISPATCH },
	};
	ULONG i, j, count, lengths[64], length;
	USHORT port, sum;
	UCHAR *ip = request.data + 14, *udp = ip + 20;
	SOCKET s = udp_socket(&port);

	set_rule(&first, number, TRUE, RULE_PASS, port, 0);
	set_rule(&first, number, FALSE, RULE_PASS, port, 0);
	tell("received %x", TYPE_TEST);
	for (i = 0; i < sizeof(sends) / sizeof(sends[0]); i++) {
		make_test_frame(far_mac, near_mac, sends[i].length);
		send_frames(sends[i].lists, sends[i].buffers, sends[i].parts, sends[i].length, sends[i].flags);
		CHECK(!request.status && !request.failed, "%lx, %lu", request.status, request.failed);
		count = far_frames(data, lengths, 64);
		CHECK(count == sends[i].lists * sends[i].buffers, "%lu: %lu", i, count);
		for (j = 0; j < count; j++) {
			if (count > 1)
				request.data[14] = j;
			CHECK(lengths[j] == sends[i].length && !memcmp(data[j], request.data, lengths[j]), "%lu, %lu: %lu", i, j, lengths[j]);
		}
	}
	make_test_frame(far_mac, near_mac, 1600);
	send_frames(1, 1, 1, 1600, 0);
	CHECK(request.status && request.failed == 1, "%lx, %lu", request.status, request.failed);
	CHECK(!far_frames(data, lengths, 64));

	/* as if somebody had sent something to a program */
	for (i = 0; i < 6; i++) {
		length = 8 + 5;
		memset(request.data, 0, sizeof(request.data));
		memcpy(request.data, near_mac, 6);
		memcpy(request.data + 6, far_mac, 6);
		request.data[12] = 8;
		ip[0] = 0x45;
		ip[3] = 20 + length;
		ip[8] = 64;
		ip[9] = 17;
		*(ULONG *)(ip + 12) = inet_addr(far_address);
		*(ULONG *)(ip + 16) = inet_addr(near_address);
		sum = checksum(ip, 20, 0);
		ip[10] = sum >> 8;
		ip[11] = sum;
		udp[1] = 9;
		udp[2] = port >> 8;
		udp[3] = port;
		udp[5] = length;
		memcpy(udp + 8, "own 0", 5);
		udp[12] = '0' + i;
		sum = checksum(udp, length, (checksum(ip + 12, 8, 0) ^ 0xffff) + 17 + length);
		udp[6] = sum >> 8;
		udp[7] = sum;
		send_frames(1, 1, i % 3 + 1, 60, SEND_UP | (i & 1 ? SEND_AT_DISPATCH : 0) | (i >= 4 ? SEND_RESOURCES : 0));
		CHECK(!request.status, "%lx", request.status);
		CHECK_TEXT(receive_text(s, 3000), ((char []){ 'o', 'w', 'n', ' ', '0' + i, 0 }));
	}
	closesocket(s);

	/* the answer to a frame that Linux never sees */
	set_rule(&first, number, FALSE, RULE_ANSWER, 0, 0);
	for (i = 0; i < 5; i++)
		tell("send %x %s 100 %lu", TYPE_TEST, format_mac(near_mac), i + 1);
	count = far_frames(data, lengths, 64);
	CHECK(count == 5, "%lu", count);
	for (i = 0; i < count; i++)
		CHECK(lengths[i] == 100 && !memcmp(data[i], far_mac, 6) && !memcmp(data[i] + 6, near_mac, 6) &&
		      data[i][14] == i + 1 && check_pattern(data[i] + 14, 86));
	set_rule(&first, number, FALSE, RULE_PASS, 0, 0);
}

static LONG stop_traffic, traffic_count;

static DWORD WINAPI traffic(void *arg)
{
	while (!stop_traffic) {
		transfer(400000);
		InterlockedIncrement(&traffic_count);
	}
	return 0;
}

static void test_restart(void)
{
	static const ULONG options[] = { 0, OPT_PEND_PAUSE, OPT_PEND_RESTART, OPT_PEND_PAUSE | OPT_PEND_RESTART };
	struct module_info before;
	ULONG i, frames, last;
	HANDLE thread;
	USHORT port;
	SOCKET s = udp_socket(&port);

	/* the frames that it has are dropped, and those that arrive meanwhile are not */
	set_rule(&first, number, FALSE, RULE_KEEP, port, 0);
	CHECK_TEXT(ask(s, "kept", 300), "nothing");
	restart_module(&first, number);
	set_rule(&first, number, FALSE, RULE_PASS, port, 0);
	CHECK(!get_info(&first, number)->kept && first.modules[number].pauses && first.modules[number].pause_reason == 0x40, "%lx",
	      first.modules[number].pause_reason);
	CHECK_TEXT(ask(s, "again", 3000), "AGAIN");
	CHECK_TEXT(receive_text(s, 100), "nothing");

	stop_traffic = traffic_count = 0;
	thread = CreateThread(NULL, 0, traffic, NULL, 0, NULL);
	for (i = 0; i < 12; i++) {
		set_options(&first, number, options[i % 4]);
		restart_module(&first, number);
		Sleep(30);
	}
	last = traffic_count;
	for (i = 0; i < 500 && traffic_count == (LONG)last; i++)
		Sleep(20);
	stop_traffic = 1;
	CHECK(!WaitForSingleObject(thread, 30000) && traffic_count > 1, "%ld", traffic_count);
	CloseHandle(thread);

	/* without functions for some of the frames */
	set_options(&first, number, OPT_NO_RECEIVE);
	restart_module(&first, number);
	before = *get_info(&first, number);
	set_rule(&first, number, TRUE, RULE_CHANGE, port, '1');
	set_rule(&first, number, FALSE, RULE_CHANGE, port, '2');
	CHECK_TEXT(ask(s, "half", 3000), "HAL1");
	get_info(&first, number);
	CHECK(first.modules[number].frames[1] > before.frames[1] && first.modules[number].frames[0] == before.frames[0]);
	set_options(&first, number, OPT_NO_FRAMES);
	restart_module(&first, number);
	before = *get_info(&first, number);
	CHECK_TEXT(ask(s, "none", 3000), "NONE");
	transfer(200000);
	get_info(&first, number);
	CHECK(first.modules[number].frames[1] == before.frames[1] && first.modules[number].frames[0] == before.frames[0]);
	set_options(&first, number, 0);
	restart_module(&first, number);
	CHECK_TEXT(ask(s, "both", 3000), "BOT2");
	frames = get_info(&first, number)->frames[0];
	CHECK(frames > before.frames[0]);
	set_rule(&first, number, TRUE, RULE_PASS, 0, 0);
	set_rule(&first, number, FALSE, RULE_PASS, 0, 0);
	closesocket(s);
}

static void test_link(void)
{
	struct module_info before = *get_info(&first, number);
	int i;

	tell("link down");
	for (i = 0; i < 200 && get_info(&first, number)->disconnects == before.disconnects; i++)
		Sleep(20);
	CHECK(first.modules[number].disconnects == before.disconnects + 1 && first.modules[number].connects == before.connects);
	tell("link up");
	for (i = 0; i < 200 && get_info(&first, number)->connects == before.connects; i++)
		Sleep(20);
	CHECK(first.modules[number].disconnects == before.disconnects + 1 && first.modules[number].connects == before.connects + 1);
	CHECK(first.modules[number].speed == near_row.TransmitLinkSpeed, "%llu", first.modules[number].speed);
	Sleep(300);
	transfer(100000);
}

/* adapters that come and go */
static void test_adapters(void)
{
	ULONG index, i;
	int module;

	for (i = 0; i < 2; i++) {
		index = strtoul(tell("add third"), NULL, 10);
		CHECK(index != 0);
		module = wait_module(&first, index);
		if (module < 0)
			return;
		CHECK((ULONG)module != number && first.modules[module].lower_index == index);
		transfer(100000);
		tell("remove third");
		for (index = 0; index < 200 && get_info(&first, module)->used; index++)
			Sleep(20);
		CHECK(!first.modules[module].used);
		CHECK(get_info(&first, number)->running);
		transfer(100000);
	}
}

static void set_class(const char *guid, const char *class)
{
	char path[200];
	HKEY key;

	sprintf(path, "System\\CurrentControlSet\\Control\\Network\\{4d36e974-e325-11ce-bfc1-08002be10318}\\%s", guid);
	if (class) {
		strcat(path, "\\Ndi");
		CHECK(!RegCreateKeyA(HKEY_LOCAL_MACHINE, path, &key));
		CHECK(!RegSetValueExA(key, "FilterClass", 0, REG_SZ, (BYTE *)class, strlen(class) + 1));
		RegCloseKey(key);
	} else {
		CHECK(!RegDeleteTreeA(HKEY_LOCAL_MACHINE, path));
	}
}

/* two drivers in one process, or in two */
static void two_drivers(const char *group, BOOL above)
{
	static const char guid[] = "{6fd3ba4e-93c2-4f83-8d6f-5a9a1c2b0a02}";
	struct driver *upper = above ? &second : &first, *lower = above ? &first : &second;
	struct module_info before, upper_before;
	ULONG other, un, ln, done, needed;
	char text[100];
	USHORT port;
	SOCKET s = udp_socket(&port);
	LONG status;

	set_class(guid, above ? "encryption" : "provider_address");
	if (!start_driver(&second, group, FALSE))
		return;
	set_class(guid, NULL);
	other = wait_module(&second, near_index);
	if ((int)other < 0)
		return;
	CHECK(second.modules[other].revision == 1, "%lu", second.modules[other].revision);
	for (done = 0; done < 200 && !get_info(&first, number)->running; done++)
		Sleep(20);
	un = above ? other : number;
	ln = above ? number : other;

	set_rule(upper, un, TRUE, RULE_CHANGE, port, 'u');
	set_rule(upper, un, FALSE, RULE_CHANGE, port, '1');
	set_rule(lower, ln, TRUE, RULE_PASS, port, 0);
	set_rule(lower, ln, FALSE, RULE_PASS, port, 0);
	drain(&first, number);
	drain(&second, other);
	CHECK_TEXT(ask(s, "text0", 3000), "TEXT1");
	/* what one has done, the other one sees */
	CHECK(wait_frame(lower, ln, 1000) && frame.outgoing && !memcmp(frame.data + 42, "textu", 5), "%.5s", frame.data + 42);
	CHECK(wait_frame(lower, ln, 1000) && !frame.outgoing && !memcmp(frame.data + 42, "TEXTU", 5), "%.5s", frame.data + 42);
	CHECK(wait_frame(upper, un, 1000) && frame.outgoing && !memcmp(frame.data + 42, "text0", 5), "%.5s", frame.data + 42);
	CHECK(wait_frame(upper, un, 1000) && !frame.outgoing && !memcmp(frame.data + 42, "TEXTU", 5), "%.5s", frame.data + 42);
	set_rule(lower, ln, TRUE, RULE_CHANGE, port, 'l');
	set_rule(lower, ln, FALSE, RULE_CHANGE, port, '2');
	CHECK_TEXT(ask(s, "text0", 3000), "TEXT1");
	set_rule(upper, un, FALSE, RULE_PASS, port, 0);
	CHECK_TEXT(ask(s, "text0", 3000), "TEXT2");
	/* the frames that one sends go to the other */
	set_rule(lower, ln, TRUE, RULE_TWICE, port, 0);
	set_rule(upper, un, FALSE, RULE_COPY, port, 0);
	CHECK_TEXT(ask(s, "text0", 3000), "TEXT2");
	CHECK_TEXT(receive_text(s, 1000), "TEXT2");
	CHECK_TEXT(receive_text(s, 100), "nothing");
	set_rule(lower, ln, TRUE, RULE_KEEP, port, 0);
	set_rule(lower, ln, FALSE, RULE_PASS, port, 0);
	CHECK_TEXT(ask(s, "text0", 200), "nothing");
	call_module(lower, IOCTL_LWF_RELEASE, ln);
	CHECK_TEXT(receive_text(s, 1000), "TEXTU");
	set_rule(lower, ln, TRUE, RULE_PASS, port, 0);
	transfer(2000000);

	if (group) {
		CHECK(get_info(lower, ln)->lower_index == near_index, "%lu", lower->modules[ln].lower_index);
		CHECK(get_info(upper, un)->lower_index == lower->modules[ln].index, "%lu", upper->modules[un].lower_index);
		/* requests go down */
		set_options(lower, ln, OPT_ANSWER_OID);
		status = oid(upper, un, NdisRequestQueryInformation, OID_GEN_VENDOR_DESCRIPTION, text, sizeof(text), &done, &needed);
		CHECK(!status && !strcmp(text, "answer of testlwf") && done == strlen(text) + 1, "%lx, %lu, %.20s", status, done, text);
		status = oid(upper, un, NdisRequestQueryInformation, OID_GEN_VENDOR_DESCRIPTION, text, 5, &done, &needed);
		CHECK(status == S_INVALID_LENGTH && needed == strlen("answer of testlwf") + 1, "%lx, %lu", status, needed);
		status = oid(lower, ln, NdisRequestQueryInformation, OID_GEN_VENDOR_DESCRIPTION, text, sizeof(text), &done, &needed);
		CHECK(!status && strcmp(text, "answer of testlwf"), "%lx", status);
		set_options(lower, ln, OPT_PEND_OID);
		status = oid(upper, un, NdisRequestQueryInformation, OID_802_3_CURRENT_ADDRESS, text, sizeof(text), &done, &needed);
		CHECK(!status && done == 6 && !memcmp(text, near_mac, 6), "%lx, %lu", status, done);
		status = oid(upper, un, NdisRequestQueryInformation, OID_GEN_STATISTICS, text, 10, &done, &needed);
		CHECK(status == S_BUFFER_TOO_SHORT && needed > 100, "%lx, %lu", status, needed);

		/* events of one for the other */
		before = *get_info(lower, ln);
		upper_before = *get_info(upper, un);
		call_module(lower, IOCTL_LWF_EVENTS, ln);
		get_info(lower, ln);
		get_info(upper, un);
		CHECK(upper->modules[un].events == upper_before.events + 2 && lower->modules[ln].events == before.events, "%lu",
		      upper->modules[un].events);
		CHECK(upper->modules[un].cancels == upper_before.cancels &&
		      upper->modules[un].device_events == upper_before.device_events);
		call_module(upper, IOCTL_LWF_EVENTS, un);
		get_info(lower, ln);
		get_info(upper, un);
		CHECK(upper->modules[un].events == upper_before.events + 2 && lower->modules[ln].events == before.events);
		CHECK(lower->modules[ln].cancels == before.cancels + 1 &&
		      lower->modules[ln].cancelled_oids == before.cancelled_oids + 1 &&
		      lower->modules[ln].device_events == before.device_events + 1, "%lu, %lu, %lu", lower->modules[ln].cancels,
		      lower->modules[ln].cancelled_oids, lower->modules[ln].device_events);
		/* with a request that waits when they start */
		restart_module(upper, un);
		CHECK(get_info(lower, ln)->packet_filter == 0x0b);
		set_options(lower, ln, 0);
	} else {
		/* they don't know of each other */
		CHECK(get_info(lower, ln)->lower_index == near_index && get_info(upper, un)->lower_index == near_index);
	}

	/* one restarts, both see all */
	set_rule(lower, ln, FALSE, RULE_CHANGE, port, '3');
	restart_module(lower, ln);
	CHECK_TEXT(ask(s, "text0", 3000), "TEXT3");
	restart_module(upper, un);
	CHECK_TEXT(ask(s, "text0", 3000), "TEXT3");
	set_rule(lower, ln, FALSE, RULE_PASS, port, 0);

	CHECK(!get_info(&second, other)->bad, "%s", second.modules[other].bad_text);
	stop_driver(&second);
	set_rule(&first, number, TRUE, RULE_CHANGE, port, 'f');
	set_rule(&first, number, FALSE, RULE_PASS, port, 0);
	CHECK_TEXT(ask(s, "text0", 3000), "TEXTF");
	set_rule(&first, number, TRUE, RULE_PASS, 0, 0);
	transfer(200000);
	closesocket(s);
}

static void test_two(void)
{
	two_drivers("NDIS", TRUE);
	two_drivers("NDIS", FALSE);
}

static void test_two_processes(void)
{
	/* what comes later is above the others, whatever it says */
	two_drivers(NULL, TRUE);
}

/* a driver that doesn't like the adapter, or doesn't start */
static void test_failures(void)
{
	USHORT port;
	SOCKET s = udp_socket(&port);
	int other;

	if (start_driver(&second, "NDIS", TRUE)) {
		Sleep(500);
		CHECK(find_module(&second, near_index) < 0);
		CHECK_TEXT(ask(s, "fail", 3000), "FAIL");
		stop_driver(&second);
	}
	if (start_driver(&second, "NDIS", FALSE) && (other = wait_module(&second, near_index)) >= 0) {
		set_options(&second, other, OPT_FAIL_RESTART);
		call_module(&second, IOCTL_LWF_RESTART, other);
		for (port = 0; port < 200 && get_info(&second, other)->used; port++)
			Sleep(20);
		CHECK(!second.modules[other].used);
		CHECK_TEXT(ask(s, "fail", 3000), "FAIL");
		CHECK(get_info(&first, number)->running);
		stop_driver(&second);
	}
	transfer(200000);
	closesocket(s);
}

/* protocol drivers get what filter drivers pass on */
static void test_protocol(void)
{
	static struct binding_info bindings[MAX_BINDINGS];
	static struct frame_info info;
	static struct oid_request req;
	char path[MAX_PATH];
	struct driver protocol = { TESTPROT_NAME };
	SERVICE_STATUS status;
	SC_HANDLE manager;
	ULONG i, count = 0, adapter = 0;

	GetModuleFileNameA(NULL, path, sizeof(path));
	sprintf(strrchr(path, '\\') + 1, "testprot%d.sys", driver_bits);
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	protocol.service = CreateServiceA(manager, TESTPROT_NAME, TESTPROT_NAME, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
					  SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	CloseServiceHandle(manager);
	CHECK(protocol.service != NULL);
	CHECK(StartServiceA(protocol.service, 0, NULL));
	protocol.device = CreateFileA("\\\\.\\" TESTPROT_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(protocol.device != INVALID_HANDLE_VALUE);
	for (i = 0; i < 200 && !count; i++) {
		CHECK(ioctl(&protocol, IOCTL_PROT_BINDINGS, NULL, 0, bindings, sizeof(bindings)));
		for (adapter = 0; adapter < MAX_BINDINGS && !count; adapter++)
			if (bindings[adapter].open && bindings[adapter].protocol == PROT_NDIS6 && bindings[adapter].index == near_index)
				count++;
		Sleep(20);
	}
	CHECK(count == 1);
	adapter--;
	req.adapter = adapter;
	req.oid = OID_GEN_CURRENT_PACKET_FILTER;
	req.set = TRUE;
	req.length = 4;
	*(ULONG *)req.data = NDIS_PACKET_TYPE_DIRECTED;
	CHECK(ioctl(&protocol, IOCTL_PROT_OID, &req, sizeof(req), &req, sizeof(req)) && !req.status, "%lx", req.status);

	/* with the driver, without it for these frames, and with it again */
	for (i = 0; i < 3; i++) {
		set_rule(&first, number, FALSE, RULE_CHANGE, 0, 200 + i);
		set_options(&first, number, i == 1 ? OPT_NO_FRAMES : 0);
		restart_module(&first, number);
		Sleep(700);
		tell("send %x %s 100 %lu", TYPE_TEST, format_mac(near_mac), i + 1);
		Sleep(200);
		for (count = 0;;) {
			*(ULONG *)&info = adapter;
			CHECK(ioctl(&protocol, IOCTL_PROT_READ, &info, sizeof(info), &info, sizeof(info)));
			if (!info.length)
				break;
			if (info.data[12] != TYPE_TEST >> 8 || info.data[13] != (TYPE_TEST & 0xff))
				continue;
			count++;
			CHECK(info.length == 100 && info.data[14] == i + 1, "%lu, %u", info.length, info.data[14]);
			CHECK(info.data[99] == (i == 1 ? (UCHAR)(85 * 3 + 2) : 200 + i), "%lu: %u", i, info.data[99]);
		}
		CHECK(count == 1, "%lu: %lu", i, count);
	}
	set_rule(&first, number, FALSE, RULE_DROP, 0, 0);
	tell("send %x %s 100 1", TYPE_TEST, format_mac(near_mac));
	Sleep(200);
	do {
		*(ULONG *)&info = adapter;
		CHECK(ioctl(&protocol, IOCTL_PROT_READ, &info, sizeof(info), &info, sizeof(info)));
		CHECK(!info.length || info.data[12] != TYPE_TEST >> 8 || info.data[13] != (TYPE_TEST & 0xff));
	} while (info.length);
	set_rule(&first, number, FALSE, RULE_PASS, 0, 0);
	CloseHandle(protocol.device);
	CHECK(ControlService(protocol.service, SERVICE_CONTROL_STOP, &status));
	delete_driver(protocol.service);
}

/* stopped with frames that it has, and started again */
static void test_stop(void)
{
	USHORT port;
	SOCKET s = udp_socket(&port);
	int round;

	for (round = 0; round < 3; round++) {
		set_rule(&first, number, FALSE, RULE_KEEP, port, 0);
		CHECK_TEXT(ask(s, "stop", 200), "nothing");
		CHECK(!get_info(&first, number)->bad, "%s", first.modules[number].bad_text);
		stop_driver(&first);
		CHECK_TEXT(ask(s, "without", 3000), "WITHOUT");
		transfer(200000);
		if (!start_driver(&first, round ? "NDIS" : NULL, FALSE) || (int)(number = wait_module(&first, near_index)) < 0)
			exit(finish("netfilter"));
		CHECK_TEXT(ask(s, "with", 3000), "WITH");
	}
	closesocket(s);
}

int main(int argc, char **argv)
{
#define TEST(name) { #name, name }
	static const struct {
		const char *name;
		void (*func)(void);
	} tests[] = {
		TEST(test_functions), TEST(test_attach), TEST(test_requests), TEST(test_configuration), TEST(test_pass),
		TEST(test_change), TEST(test_keep), TEST(test_resources), TEST(test_own_frames), TEST(test_restart),
		TEST(test_link), TEST(test_adapters), TEST(test_two), TEST(test_two_processes), TEST(test_failures),
		TEST(test_protocol), TEST(test_stop),
	};
	NET_IFINDEX index;
	WSADATA data;
	int i;

	if (argc < 4) {
		printf("run tests/net/protocol.py\n");
		return 77;
	}
	test_name = "netfilter";
	driver_bits = atoi(argv[1]);
	near_address = argv[2];
	far_address = argv[3];
	WSAStartup(0x202, &data);
	connect_control();
	CHECK(!GetBestInterface(inet_addr(far_address), &index));
	near_index = near_row.InterfaceIndex = index;
	CHECK(!GetIfEntry2(&near_row));
	if (!start_driver(&first, "NDIS", FALSE) || (int)(number = wait_module(&first, near_index)) < 0)
		return finish("netfilter");
	for (i = 0; i < (int)(sizeof(tests) / sizeof(tests[0])); i++) {
		LONG before = failures;

		if (argc > 4 && !strstr(tests[i].name, argv[4]))
			continue;
		tests[i].func();
		CHECK(!get_info(&first, number)->bad, "%s", first.modules[number].bad_text);
		printf("%-4s %s\n", failures == before ? "ok" : "FAIL", tests[i].name);
		fflush(stdout);
	}
	stop_driver(&first);
	transfer(200000);
	return finish("netfilter");
}
