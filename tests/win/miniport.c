// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Drivers of network adapters for NDIS 4, 5.0 and 5.1, which are all testmini.sys: it is installed, gets traffic,
 * loses its connection, wants a reset, is restarted and removed.
 *
 *     miniport64.exe bits [...] [kind]		bits of the driver; 0 to 2, or all of them
 *
 * tests/net/protocol.py runs this in a network of its own.
 */
#define TEST_DRIVER "testmini"
#define TEST_DIR "lswmini"
#define HARDWARE_ID "Root\\LswMini"
#include "adapter.h"
#include "testmini.h"

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=Net\n"
	"ClassGUID={4D36E972-E325-11CE-BFC1-08002BE10318}\n"
	"Provider=%%Maker%%\n"
	"DriverVer=02/03/2026,1.0.0.0\n"
	"\n"
	"[Manufacturer]\n"
	"%%Maker%%=Models,NTx86,NTamd64\n"
	"\n"
	"[Models.NTx86]\n"
	"%%Name%%=Install,Root\\LswMini\n"
	"\n"
	"[Models.NTamd64]\n"
	"%%Name%%=Install,Root\\LswMini\n"
	"\n"
	"[Install]\n"
	"Characteristics=0x1\n"
	"AddReg=Settings\n"
	"CopyFiles=Driver\n"
	"\n"
	"[Settings]\n"
	"HKR,Ndi,Service,,\"testmini\"\n"
	"HKR,Ndi\\Interfaces,UpperRange,,\"ndis5\"\n"
	"HKR,Ndi\\Interfaces,LowerRange,,\"ethernet\"\n"
	"HKR,,TestNumber,,\"4711\"\n"
	"\n"
	"[Install.Services]\n"
	"AddService=testmini,2,Service\n"
	"\n"
	"[Service]\n"
	"DisplayName=%%Name%%\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%%12%%\\testmini.sys\n"
	"LoadOrderGroup=NDIS\n"
	"AddReg=Parameters\n"
	"\n"
	"[Parameters]\n"
	"HKR,Parameters,Mode,0x10001,%lu\n"
	"\n"
	"[SourceDisksNames]\n"
	"1=\"files\"\n"
	"\n"
	"[SourceDisksFiles]\n"
	"testmini.sys=1\n"
	"\n"
	"[DestinationDirs]\n"
	"Driver=12\n"
	"\n"
	"[Driver]\n"
	"testmini.sys,,,2\n"
	"\n"
	"[Strings]\n"
	"Maker=\"LSW\"\n"
	"Name=\"LSW test adapter %lu\"\n";

static ULONG mode;

static BOOL get_state(struct mini_state *state)
{
	HANDLE file = CreateFileA("\\\\.\\" TESTMINI_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	DWORD size = 0;
	BOOL ret = file != INVALID_HANDLE_VALUE &&
		   DeviceIoControl(file, IOCTL_MINI_STATE, NULL, 0, state, sizeof(*state), &size, NULL);

	CHECK(ret && size == sizeof(*state), "%lu", size);
	if (file != INVALID_HANDLE_VALUE)
		CloseHandle(file);
	return ret;
}

static void tell_driver(DWORD code, ULONG value)
{
	HANDLE file = CreateFileA("\\\\.\\" TESTMINI_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	DWORD size;

	CHECK(DeviceIoControl(file, code, &value, sizeof(value), NULL, 0, &size, NULL));
	CloseHandle(file);
}

/* --- the tests --- */

static NET_LUID added[8];
static LONG added_count;

static void CALLBACK interface_change(void *context, MIB_IPINTERFACE_ROW *row, MIB_NOTIFICATION_TYPE type)
{
	LONG i;

	if (type == MibAddInstance && (i = InterlockedIncrement(&added_count) - 1) < 8)
		added[i] = row->InterfaceLuid;
}

/* programs configure an adapter when IP has got to know it (WireGuard for Windows waits for that) */
static void test_unconfigured(HANDLE change)
{
	MIB_IPINTERFACE_ROW row = { .Family = AF_INET, .InterfaceLuid = luid };
	MIB_IPINTERFACE_TABLE *table;
	ULONG i, count = 0;
	int wait;

	for (wait = 0; wait < 50; wait++) {
		for (i = 0; i < 8 && added[i].Value != luid.Value; i++)
			;
		if (i < 8)
			break;
		Sleep(100);
	}
	CHECK(wait < 50, "%ld added", added_count);
	CHECK(!CancelMibChangeNotify2(change));
	CHECK(!GetIpInterfaceEntry(&row));
	CHECK(row.InterfaceIndex == if_index && row.NlMtu == 1500, "%lu %lu", row.InterfaceIndex, row.NlMtu);
	CHECK(!GetIpInterfaceTable(AF_INET, &table));
	for (i = 0; i < table->NumEntries; i++)
		count += table->Table[i].InterfaceLuid.Value == luid.Value;
	CHECK(count == 1, "%lu", count);
	FreeMibTable(table);
}

static void test_install(void)
{
	ULONG before = 0, after = 0;
	HANDLE change = NULL;
	char text[sizeof(inf) + 20];

	remove_leftovers();
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, MINI_KEY);
	snprintf(text, sizeof(text), inf, mode, mode);
	CHECK(!NotifyIpInterfaceChange(AF_INET, interface_change, NULL, FALSE, &change));
	install_adapter(text);
	test_unconfigured(change);
	/* programs ask for the size, and don't expect that the first address changes it */
	CHECK(GetAdaptersInfo(NULL, &before) == ERROR_BUFFER_OVERFLOW && before);
	set_address(&luid, OWN);
	CHECK(GetAdaptersInfo(NULL, &after) == ERROR_BUFFER_OVERFLOW && after == before, "%lu %lu", before, after);
	CHECK(wait_echo(10));
}

static BOOL query_oid(HANDLE file, NDIS_OID oid, void *buffer, DWORD size, DWORD *done)
{
	*done = 0;
	return DeviceIoControl(file, IOCTL_NDIS_QUERY_GLOBAL_STATS, &oid, sizeof(oid), buffer, size, done, NULL);
}

static void test_interface(void)
{
	static const BYTE mac[5] = { 2, 0x4c, 0x53, 0x57, 1 };
	MIB_IF_ROW2 row = { .InterfaceLuid = luid };
	struct mini_state state;
	char buffer[200];
	WCHAR path[80];
	ULONG value;
	HANDLE file;
	DWORD size;
	int i;

	if (!get_state(&state))
		return;
	CHECK(state.mode == mode && state.started == 1, "%lu %lu", state.mode, state.started);
	CHECK(state.number == 4711, "%ld", state.number);
	CHECK(!_wcsicmp(state.name, guid_str), "%ls", state.name);
	CHECK(state.lookahead == 128, "%lu", state.lookahead);
	value = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST | NDIS_PACKET_TYPE_BROADCAST;
	if (mode == MODE_DESERIALIZED)
		value |= NDIS_PACKET_TYPE_ALL_MULTICAST;
	CHECK(state.filter == value, "%lx", state.filter);
	CHECK(state.requests_later > 5 && state.requests > state.requests_later, "%lu %lu", state.requests,
	      state.requests_later);
	CHECK(state.power == (mode == MODE_DESERIALIZED ? 2 : 0), "%lu", state.power);

	CHECK(!GetIfEntry2(&row));
	CHECK(row.Mtu == 1500, "%lu", row.Mtu);
	CHECK(row.TransmitLinkSpeed == 100000000 && row.ReceiveLinkSpeed == 100000000, "%llu", row.TransmitLinkSpeed);
	CHECK(row.Type == IF_TYPE_ETHERNET_CSMACD, "%lu", row.Type);
	CHECK(row.MediaType == NdisMedium802_3, "%d", row.MediaType);
	CHECK(row.MediaConnectState == MediaConnectStateConnected);
	CHECK(row.PhysicalAddressLength == 6 && !memcmp(row.PhysicalAddress, mac, 5) && row.PhysicalAddress[5] == mode);
	CHECK(!wcsncmp(row.Description, L"LSW test adapter", 16), "%ls", row.Description);

	swprintf(path, 80, L"\\\\.\\%ls", guid_str);
	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE, "%ls", path);
	/* the driver gives every second answer later */
	for (i = 0; i < 4; i++) {
		CHECK(query_oid(file, OID_GEN_VENDOR_DESCRIPTION, buffer, sizeof(buffer), &size));
		CHECK(size == 17 && !strcmp(buffer, "LSW test adapter"), "%lu", size);
		CHECK(query_oid(file, OID_GEN_VENDOR_ID, &value, sizeof(value), &size));
		CHECK(size == 4 && value == 0x4c5357, "%lx", value);
		CHECK(!query_oid(file, 0xff123456, buffer, sizeof(buffer), &size));
	}
	CloseHandle(file);
}

static void test_traffic(void)
{
	struct mini_state before, after;
	DWORD total;

	get_state(&before);
	total = run_traffic();
	get_state(&after);
	CHECK(after.sent - before.sent >= total, "%lu", after.sent - before.sent);
	CHECK(after.received - before.received >= total, "%lu", after.received - before.received);
	CHECK(after.sent_later > before.sent_later);
	switch (mode) {
	case MODE_SEND:
		CHECK(after.refused > before.refused);
		CHECK(after.most == 1, "%lu", after.most);
		CHECK(after.transfers > before.transfers && after.transfers_later > before.transfers_later);
		break;
	case MODE_PACKETS:
		CHECK(after.refused > before.refused);
		/* fall through */
	default:
		CHECK(after.sent_inside > before.sent_inside);
		CHECK(after.most > 1, "%lu", after.most);
		CHECK(!after.transfers);
		break;
	}
	CHECK(mode == MODE_DESERIALIZED ? after.kept > before.kept : !after.kept, "%lu", after.kept);
	CHECK(!after.bad, "%lu: %s", after.bad, after.bad_text);
}

static BOOL has_group(const BYTE *group)
{
	struct mini_state state;
	ULONG i;

	if (!get_state(&state))
		return FALSE;
	for (i = 0; i < state.multicast_count; i++)
		if (!memcmp(state.multicast[i], group, 6))
			return TRUE;
	return FALSE;
}

static BOOL wait_group(const BYTE *group, BOOL there)
{
	double end = seconds() + 10;

	while (has_group(group) != there) {
		if (seconds() > end)
			return FALSE;
		Sleep(20);
	}
	return TRUE;
}

static SOCKET join(const char *group)
{
	struct ip_mreq req = { .imr_multiaddr.s_addr = inet_addr(group), .imr_interface.s_addr = inet_addr(OWN) };
	SOCKET s = open_socket();

	CHECK(!setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, (char *)&req, sizeof(req)));
	return s;
}

static void test_groups(void)
{
	static const BYTE group[] = { 1, 0, 0x5e, 0x4d, 0x53, 0x57 };
	SOCKET s;

	CHECK(!has_group(group));
	s = join("239.77.83.87");
	CHECK(wait_group(group, TRUE));
	closesocket(s);
	CHECK(wait_group(group, FALSE));
}

static void test_connection(void)
{
	MIB_IF_ROW2 row = { .InterfaceLuid = luid };

	tell_driver(IOCTL_MINI_CONNECT, 0);
	CHECK(wait_status(IfOperStatusDown));
	CHECK(!GetIfEntry2(&row) && row.MediaConnectState == MediaConnectStateDisconnected);
	tell_driver(IOCTL_MINI_CONNECT, 1);
	CHECK(wait_status(IfOperStatusUp));
	CHECK(wait_echo(10));
}

/* the driver has forgotten everything after a reset, and gets told again */
static void test_reset(void)
{
	static const BYTE group[] = { 1, 0, 0x5e, 0x4d, 0x53, 0x57 };
	struct mini_state before, after;
	SOCKET s = join("239.77.83.87");
	double end;
	int i;

	CHECK(wait_group(group, TRUE));
	get_state(&before);
	CHECK(before.hang_checks > 0);
	for (i = 1; i <= 2; i++) {
		tell_driver(IOCTL_MINI_HANG, 0);
		for (end = seconds() + 10; get_state(&after) && after.resets < before.resets + i && seconds() < end;)
			Sleep(20);
		CHECK(after.resets == before.resets + i, "%lu", after.resets);
		CHECK(wait_group(group, TRUE));
		for (end = seconds() + 10; get_state(&after) && !after.filter && seconds() < end;)
			Sleep(20);
		CHECK(after.filter == before.filter, "%lx %lx", after.filter, before.filter);
		CHECK(after.lookahead == before.lookahead, "%lu", after.lookahead);
		CHECK(wait_echo(5));
	}
	closesocket(s);
	CHECK(after.ticks > before.ticks);
	CHECK(!after.bad, "%lu: %s", after.bad, after.bad_text);
}

static void test_restart(void)
{
	double end = seconds() + 10;
	struct mini_state state;

	CHECK(change_state(DICS_DISABLE));
	while (!ConvertInterfaceLuidToIndex(&luid, &if_index) && seconds() < end)
		Sleep(20);
	CHECK(CreateFileA("\\\\.\\" TESTMINI_NAME, 0, 0, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE);
	CHECK(change_state(DICS_ENABLE));
	CHECK(wait_status(IfOperStatusUp));
	set_address(&luid, OWN);
	CHECK(wait_echo(10));
	if (get_state(&state))
		CHECK(!state.bad, "%lu: %s", state.bad, state.bad_text);
}

static void test_remove(void)
{
	struct mini_end result = { 0 };
	DWORD size = sizeof(result);
	char text[120] = "";
	HKEY key;

	remove_adapter();
	CHECK(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, MINI_KEY, 0, KEY_READ, &key));
	CHECK(!RegQueryValueExA(key, "testmini", NULL, NULL, (BYTE *)&result, &size));
	size = sizeof(text);
	RegQueryValueExA(key, "testmini text", NULL, NULL, (BYTE *)text, &size);
	RegCloseKey(key);
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, MINI_KEY);
	/* what the driver was before it was restarted may not have been unloaded */
	CHECK(result.unloaded && result.halted, "%lu %lu", result.unloaded, result.halted);
	CHECK(!result.bad && !result.out, "%lu: %s; %lu packets", result.bad, text, result.out);
	remove_package();
}

int main(int argc, char **argv)
{
	int only = argc > 2 && strlen(argv[argc - 1]) == 1 ? atoi(argv[argc - 1]) : -1;
	static const char *names[MODES] = { "NDIS 4", "NDIS 5", "NDIS 5.1, deserialized" };
	WSADATA data;

	driver_bits = argc > 1 ? atoi(argv[1]) : (int)sizeof(void *) * 8;
	WSAStartup(0x202, &data);
	for (mode = 0; mode < MODES; mode++) {
		if (only >= 0 && mode != only)
			continue;
		printf("     driver for %s\n", names[mode]);
		RUN(test_install);
		RUN(test_interface);
		RUN(test_sizes);
		RUN(test_traffic);
		RUN(test_ping);
		RUN(test_groups);
		RUN(test_filter);
		RUN(test_connection);
		RUN(test_reset);
		RUN(test_restart);
		RUN(test_remove);
	}
	return finish("miniport");
}
