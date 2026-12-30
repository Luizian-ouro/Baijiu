// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Drivers of network adapters for the framework's extension NetAdapterCx, which are all testnetcx.sys: it is installed,
 * gets traffic, changes its adapter, is restarted and removed.
 *
 *     netcx64.exe bits [...] [kind]		bits of the driver; 0 or 1, or both of them
 *
 * tests/net/protocol.py runs this in a network of its own.
 */
#define TEST_DRIVER "testnetcx"
#define TEST_DIR "lswnetcx"
#define HARDWARE_ID "Root\\LswNetCx"
#include "adapter.h"
#include "testnetcx.h"

#define OWN2 "10.213.21.2"
#define PEER2 "10.213.21.1"

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=Net\n"
	"ClassGUID={4D36E972-E325-11CE-BFC1-08002BE10318}\n"
	"Provider=%%Maker%%\n"
	"DriverVer=12/20/2026,1.0.0.0\n"
	"\n"
	"[Manufacturer]\n"
	"%%Maker%%=Models,NTx86,NTamd64\n"
	"\n"
	"[Models.NTx86]\n"
	"%%Name%%=Install,Root\\LswNetCx\n"
	"\n"
	"[Models.NTamd64]\n"
	"%%Name%%=Install,Root\\LswNetCx\n"
	"\n"
	"[Install]\n"
	"Characteristics=0x1\n"
	"*IfType=%u\n"
	"*MediaType=%u\n"
	"*PhysicalMediaType=%u\n"
	"AddReg=Settings\n"
	"CopyFiles=Driver\n"
	"\n"
	"[Settings]\n"
	"HKR,Ndi,Service,,\"testnetcx\"\n"
	"HKR,Ndi\\Interfaces,UpperRange,,\"ndis5\"\n"
	"HKR,Ndi\\Interfaces,LowerRange,,\"ethernet\"\n"
	"HKR,,TestNumber,,\"4711\"\n"
	"HKR,,TestHex,,\"beef\"\n"
	"\n"
	"[Install.Services]\n"
	"AddService=testnetcx,2,Service\n"
	"\n"
	"[Service]\n"
	"DisplayName=%%Name%%\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%%12%%\\testnetcx.sys\n"
	"LoadOrderGroup=NDIS\n"
	"AddReg=Parameters\n"
	"\n"
	"[Install.Wdf]\n"
	"KmdfService=testnetcx,Framework\n"
	"\n"
	"[Framework]\n"
	"KmdfLibraryVersion=1.15\n"
	"\n"
	"[Parameters]\n"
	"HKR,Parameters,Mode,0x10001,%lu\n"
	"\n"
	"[SourceDisksNames]\n"
	"1=\"files\"\n"
	"\n"
	"[SourceDisksFiles]\n"
	"testnetcx.sys=1\n"
	"\n"
	"[DestinationDirs]\n"
	"Driver=12\n"
	"\n"
	"[Driver]\n"
	"testnetcx.sys,,,2\n"
	"\n"
	"[Strings]\n"
	"Maker=\"LSW\"\n"
	"Name=\"LSW test adapter with NetAdapterCx %lu\"\n";

static const BYTE default_address[6] = { 2, 0x4c, 0x53, 0x57, 2, 0 };
static ULONG mode;
static NET_LUID luid2;

static BOOL call_driver(DWORD code, const void *in, DWORD in_size, void *out, DWORD out_size)
{
	HANDLE file = CreateFileA("\\\\.\\" TESTNETCX_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	DWORD size = 0;
	BOOL ret = file != INVALID_HANDLE_VALUE &&
		   DeviceIoControl(file, code, (void *)in, in_size, out, out_size, &size, NULL);

	CHECK(ret && size == out_size, "%lu", size);
	if (file != INVALID_HANDLE_VALUE)
		CloseHandle(file);
	return ret;
}

static BOOL get_state(struct netcx_state *state)
{
	return call_driver(IOCTL_NETCX_STATE, NULL, 0, state, sizeof(*state));
}

static void check_report(const struct netcx_state *state)
{
	CHECK(!state->report.failures, "%lu of %lu\n%s", state->report.failures, state->report.checks, state->report.text);
}

/* what an adapter after the first has for itself is in a key below that of the device */
static void find_second_adapter(void)
{
	WCHAR str[50] = L"";
	DWORD size = sizeof(str);
	GUID guid;
	HKEY key;

	key = SetupDiOpenDevRegKey(set, &device, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
	CHECK(!RegGetValueW(key, L"Adapter1", L"NetCfgInstanceId", RRF_RT_REG_SZ, NULL, str, &size));
	RegCloseKey(key);
	CLSIDFromString(str, &guid);
	CHECK(!ConvertInterfaceGuidToLuid(&guid, &luid2), "%ls", str);
	CHECK(luid2.Value != luid.Value);
}

static BOOL echo_second(void)
{
	struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = inet_addr(OWN2) };
	SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
	double end = seconds() + 10;
	DWORD timeout = 200;
	BOOL ret;

	CHECK(!bind(s, (struct sockaddr *)&addr, sizeof(addr)));
	addr.sin_addr.s_addr = inet_addr(PEER2);
	addr.sin_port = htons(7);
	CHECK(!connect(s, (struct sockaddr *)&addr, sizeof(addr)));
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	while (!(ret = echo(s, 100, rand())) && seconds() < end)
		;
	closesocket(s);
	return ret;
}

static void test_install(void)
{
	struct netcx_state state;
	char text[sizeof(inf) + 50];

	remove_leftovers();
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, NETCX_KEY);
	if (mode == MODE_ETHERNET)
		snprintf(text, sizeof(text), inf, IF_TYPE_ETHERNET_CSMACD, NdisMedium802_3, NdisPhysicalMedium802_3, mode, mode);
	else
		snprintf(text, sizeof(text), inf, IF_TYPE_PROP_VIRTUAL, NdisMediumIP, NdisPhysicalMediumUnspecified, mode, mode);
	install_adapter(text);
	set_address(&luid, OWN);
	CHECK(wait_echo(10));
	if (get_state(&state))
		check_report(&state);
	if (mode != MODE_IP)
		return;
	find_second_adapter();
	set_address(&luid2, OWN2);
	CHECK(echo_second());
}

static void check_queues(const struct netcx_queues *queues, ULONG running)
{
	CHECK(queues->created == queues->started, "%lu %lu", queues->created, queues->started);
	CHECK(queues->created == queues->deleted + running, "%lu %lu", queues->created, queues->deleted);
	CHECK(queues->canceled <= queues->deleted && queues->stopped == queues->deleted, "%lu %lu %lu", queues->canceled,
	      queues->stopped, queues->deleted);
}

static void test_interface(void)
{
	MIB_IF_ROW2 row = { .InterfaceLuid = luid };
	struct netcx_state state;
	WCHAR path[80];
	HANDLE file;
	ULONG value;

	if (!get_state(&state))
		return;
	CHECK(state.mode == mode && state.adapters == (mode == MODE_IP ? 2 : 1), "%lu %lu", state.mode, state.adapters);
	CHECK(state.prepared == 1 && state.d0_entries == 1 && !state.released && !state.d0_exits, "%lu %lu %lu %lu",
	      state.prepared, state.d0_entries, state.released, state.d0_exits);
	check_queues(&state.tx, state.adapters);
	check_queues(&state.rx, state.adapters);
	CHECK(state.checksums_set == state.adapters, "%lu", state.checksums_set);
	CHECK(state.luid.Value == luid.Value, "%llx %llx", state.luid.Value, luid.Value);
	value = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST | NDIS_PACKET_TYPE_BROADCAST;
	if (mode == MODE_ETHERNET)
		CHECK((state.filter & value) == value, "%lx", state.filter);

	CHECK(!GetIfEntry2(&row));
	CHECK(row.Mtu == (mode == MODE_ETHERNET ? 1500 : 1400), "%lu", row.Mtu);
	CHECK(row.TransmitLinkSpeed == 2000000000 && row.ReceiveLinkSpeed == 2000000000, "%llu", row.TransmitLinkSpeed);
	CHECK(row.Type == (mode == MODE_ETHERNET ? IF_TYPE_ETHERNET_CSMACD : IF_TYPE_PROP_VIRTUAL), "%lu", row.Type);
	CHECK(row.MediaType == (mode == MODE_ETHERNET ? NdisMedium802_3 : NdisMediumIP), "%d", row.MediaType);
	CHECK(row.MediaConnectState == MediaConnectStateConnected);
	if (mode == MODE_ETHERNET)
		CHECK(row.PhysicalAddressLength == 6 && !memcmp(row.PhysicalAddress, default_address, 6));
	else
		CHECK(!row.PhysicalAddressLength, "%lu", row.PhysicalAddressLength);
	CHECK(!wcsncmp(row.Description, L"LSW test adapter", 16), "%ls", row.Description);

	swprintf(path, 80, L"\\\\.\\%ls", guid_str);
	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE, "%ls", path);
	CloseHandle(file);
}

static void test_traffic(void)
{
	struct netcx_state before, after;
	MIB_IF_ROW2 row = { .InterfaceLuid = luid };
	DWORD total;

	get_state(&before);
	total = run_traffic();
	get_state(&after);
	CHECK(after.sent - before.sent >= total, "%lu", after.sent - before.sent);
	CHECK(after.received - before.received >= total, "%lu", after.received - before.received);
	CHECK(after.ignored > before.ignored);
	if (mode == MODE_IP) {
		CHECK(after.sent_later > before.sent_later);
		CHECK(after.fragments > before.fragments);
		CHECK(after.buffers_returned > before.buffers_returned);
	}
	CHECK(!GetIfEntry2(&row) && row.OutUcastPkts >= total && row.InUcastPkts >= total, "%llu %llu", row.OutUcastPkts,
	      row.InUcastPkts);
	check_report(&after);
}

static BOOL wait_group(const BYTE *group, BOOL there)
{
	double end = seconds() + 10;
	struct netcx_state state;
	BOOL found;
	ULONG i;

	for (;;) {
		if (!get_state(&state))
			return FALSE;
		for (i = 0, found = FALSE; i < state.multicast_count; i++)
			if (!memcmp(state.multicast[i], group, 6))
				found = TRUE;
		if (found == there)
			return TRUE;
		if (seconds() > end)
			return FALSE;
		Sleep(20);
	}
}

static void test_groups(void)
{
	static const BYTE group[] = { 1, 0, 0x5e, 0x4d, 0x53, 0x57 };
	struct ip_mreq req = { .imr_multiaddr.s_addr = inet_addr("239.77.83.87"), .imr_interface.s_addr = inet_addr(OWN) };
	SOCKET s = open_socket();

	CHECK(wait_group(group, FALSE));
	CHECK(!setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, (char *)&req, sizeof(req)));
	CHECK(wait_group(group, TRUE));
	closesocket(s);
	CHECK(wait_group(group, FALSE));
}

static void tell_driver(DWORD code, ULONG value)
{
	call_driver(code, &value, sizeof(value), NULL, 0);
}

static void test_changes(void)
{
	static const BYTE address[6] = { 2, 0x4c, 0x53, 0x57, 3, 1 };
	MIB_IF_ROW2 row = { .InterfaceLuid = luid };
	struct netcx_state state;
	double end;

	tell_driver(IOCTL_NETCX_CONNECT, 0);
	CHECK(wait_status(IfOperStatusDown));
	CHECK(!GetIfEntry2(&row) && row.MediaConnectState == MediaConnectStateDisconnected);
	tell_driver(IOCTL_NETCX_CONNECT, 1);
	CHECK(wait_status(IfOperStatusUp));
	CHECK(wait_echo(10));

	tell_driver(IOCTL_NETCX_MTU, 1300);
	for (end = seconds() + 5; !GetIfEntry2(&row) && row.Mtu != 1300 && seconds() < end;)
		Sleep(20);
	CHECK(row.Mtu == 1300, "%lu", row.Mtu);
	tell_driver(IOCTL_NETCX_MTU, mode == MODE_ETHERNET ? 1500 : 1400);
	CHECK(wait_echo(10));

	if (mode == MODE_ETHERNET) {
		call_driver(IOCTL_NETCX_ADDRESS, address, 6, NULL, 0);
		CHECK(!GetIfEntry2(&row) && !memcmp(row.PhysicalAddress, address, 6), "%02x%02x", row.PhysicalAddress[4],
		      row.PhysicalAddress[5]);
		CHECK(!memcmp(row.PermanentPhysicalAddress, default_address, 6));
		CHECK(wait_echo(10));
		call_driver(IOCTL_NETCX_ADDRESS, default_address, 6, NULL, 0);
		CHECK(wait_echo(10));
	}

	/* the adapter goes, and the device stays */
	tell_driver(IOCTL_NETCX_STOP, 1);
	for (end = seconds() + 10; !ConvertInterfaceLuidToIndex(&luid, &if_index) && seconds() < end;)
		Sleep(20);
	get_state(&state);
	check_queues(&state.tx, state.adapters - 1);
	check_queues(&state.rx, state.adapters - 1);
	CHECK(!state.d0_exits && !state.released);
	tell_driver(IOCTL_NETCX_STOP, 0);
	CHECK(wait_status(IfOperStatusUp));
	set_address(&luid, OWN);
	CHECK(wait_echo(10));
	get_state(&state);
	check_report(&state);
}

static void test_restart(void)
{
	static const BYTE address[6] = { 2, 0x4c, 0x53, 0x57, 4, 1 };
	MIB_IF_ROW2 row = { .InterfaceLuid = luid };
	double end = seconds() + 10;
	struct netcx_state state;
	HKEY key;

	CHECK(change_state(DICS_DISABLE));
	while (!ConvertInterfaceLuidToIndex(&luid, &if_index) && seconds() < end)
		Sleep(20);
	CHECK(CreateFileA("\\\\.\\" TESTNETCX_NAME, 0, 0, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE);
	key = SetupDiOpenDevRegKey(set, &device, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_ALL_ACCESS);
	CHECK(!RegSetValueExA(key, "NetworkAddress", 0, REG_SZ, (const BYTE *)"024C53570401", 13));
	RegCloseKey(key);
	CHECK(change_state(DICS_ENABLE));
	CHECK(wait_status(IfOperStatusUp));
	set_address(&luid, OWN);
	CHECK(wait_echo(10));
	if (mode == MODE_ETHERNET)
		CHECK(!GetIfEntry2(&row) && !memcmp(row.PhysicalAddress, address, 6), "%02x%02x", row.PhysicalAddress[4],
		      row.PhysicalAddress[5]);
	if (get_state(&state))
		check_report(&state);
}

static void test_remove(void)
{
	struct netcx_state state = { 0 };
	DWORD size = sizeof(state);
	HKEY key;

	remove_adapter();
	CHECK(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, NETCX_KEY, 0, KEY_READ, &key));
	CHECK(!RegQueryValueExA(key, TEST_DRIVER, NULL, NULL, (BYTE *)&state, &size) && size == sizeof(state));
	RegCloseKey(key);
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, NETCX_KEY);
	check_queues(&state.tx, 0);
	check_queues(&state.rx, 0);
	CHECK(state.prepared == 1 && state.released == 1, "%lu %lu", state.prepared, state.released);
	CHECK(state.d0_entries == 1 && state.d0_exits == 1, "%lu %lu", state.d0_entries, state.d0_exits);
	CHECK(state.buffers == state.buffers_returned, "%lu %lu", state.buffers, state.buffers_returned);
	check_report(&state);
	remove_package();
}

int main(int argc, char **argv)
{
	int only = argc > 2 && strlen(argv[argc - 1]) == 1 ? atoi(argv[argc - 1]) : -1;
	static const char *names[MODES] = { "Ethernet, memory of the system", "IP, memory of the driver" };
	WSADATA data;

	driver_bits = argc > 1 ? atoi(argv[1]) : (int)sizeof(void *) * 8;
	WSAStartup(0x202, &data);
	for (mode = 0; mode < MODES; mode++) {
		if (only >= 0 && mode != only)
			continue;
		printf("     %s\n", names[mode]);
		max_datagram = mode == MODE_ETHERNET ? 1472 : 1372;
		RUN(test_install);
		if (ConvertInterfaceLuidToIndex(&luid, &if_index)) {
			RUN(test_remove);
			continue;
		}
		RUN(test_interface);
		RUN(test_sizes);
		RUN(test_traffic);
		RUN(test_ping);
		if (mode == MODE_ETHERNET) {
			RUN(test_groups);
			RUN(test_filter);
		}
		RUN(test_changes);
		RUN(test_restart);
		RUN(test_remove);
	}
	return finish("netcx");
}
