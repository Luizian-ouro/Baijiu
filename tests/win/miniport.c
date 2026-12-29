// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Drivers of network adapters for NDIS 4, 5.0 and 5.1, which are all testmini.sys: it is installed, gets traffic,
 * loses its connection, wants a reset, is restarted and removed.
 *
 *     miniport64.exe bits [...] [kind]		bits of the driver; 0 to 2, or all of them
 *
 * tests/net/protocol.py runs this in a network of its own.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <netioapi.h>
#include <windows.h>
#include <winioctl.h>
#include <ntddndis.h>
#include <setupapi.h>
#include <newdev.h>
#include "wintest.h"
#include "testmini.h"

#define OWN "10.213.20.2"
#define PEER "10.213.20.1"
#define THREADS 4

static const char hardware_id[] = "Root\\LswMini\0";
static const GUID class_net = { 0x4d36e972, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };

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

static int driver_bits;
static ULONG mode;
static SP_DEVINFO_DATA device = { sizeof(device) };
static HDEVINFO set;
static GUID guid;
static WCHAR guid_str[50];
static NET_LUID luid;
static NET_IFINDEX if_index;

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

/* --- sockets --- */

static SOCKET open_socket(void)
{
	struct sockaddr_in addr = { .sin_family = AF_INET };
	DWORD timeout = 3000;
	int space = 1 << 20;
	SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);

	addr.sin_addr.s_addr = inet_addr(OWN);
	CHECK(!bind(s, (struct sockaddr *)&addr, sizeof(addr)));
	addr.sin_addr.s_addr = inet_addr(PEER);
	addr.sin_port = htons(7);
	CHECK(!connect(s, (struct sockaddr *)&addr, sizeof(addr)));
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	setsockopt(s, SOL_SOCKET, SO_RCVBUF, (char *)&space, sizeof(space));
	return s;
}

static void fill(char *data, int size, int number)
{
	int i;

	for (i = 0; i < size; i++)
		data[i] = 'a' + (number + i) % 26;
	if (size >= 8)
		sprintf(data, "%07d", number);
}

/* it comes back in upper case */
static BOOL is_answer(const char *data, int size, int number)
{
	char expect[1500];
	int i;

	fill(expect, size, number);
	for (i = 0; i < size; i++)
		if (expect[i] >= 'a' && expect[i] <= 'z')
			expect[i] -= 'a' - 'A';
	return !memcmp(expect, data, size);
}

static BOOL echo(SOCKET s, int size, int number)
{
	char data[1500];
	int len;

	fill(data, size, number);
	if (send(s, data, size, 0) != size)
		return FALSE;
	len = recv(s, data, sizeof(data), 0);
	return len == size && is_answer(data, size, number);
}

static BOOL wait_echo(double time)
{
	double end = seconds() + time;
	DWORD timeout = 200;
	SOCKET s = open_socket();
	BOOL ret;

	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	while (!(ret = echo(s, 100, rand())) && seconds() < end)
		;
	closesocket(s);
	return ret;
}

/* --- the tests --- */

static BOOL wait_status(IF_OPER_STATUS status)
{
	MIB_IF_ROW2 row = { .InterfaceLuid = luid };
	double end = seconds() + 10;

	do {
		if (!GetIfEntry2(&row) && row.OperStatus == status)
			return TRUE;
		Sleep(20);
	} while (seconds() < end);
	return FALSE;
}

static void set_address(void)
{
	MIB_UNICASTIPADDRESS_ROW row;
	double end = seconds() + 10;
	DWORD ret;

	InitializeUnicastIpAddressEntry(&row);
	row.InterfaceLuid = luid;
	row.Address.Ipv4.sin_family = AF_INET;
	row.Address.Ipv4.sin_addr.s_addr = inet_addr(OWN);
	row.OnLinkPrefixLength = 24;
	row.DadState = IpDadStatePreferred;
	ret = CreateUnicastIpAddressEntry(&row);
	CHECK(!ret || ret == ERROR_OBJECT_ALREADY_EXISTS, "%lu", ret);
	while (GetUnicastIpAddressEntry(&row) && seconds() < end)
		Sleep(20);
	CHECK(!GetUnicastIpAddressEntry(&row));
}

/* The driver can only have one adapter, so that of a test that was stopped has to go. */
static void remove_leftovers(void)
{
	HDEVINFO set = SetupDiGetClassDevsA(&class_net, NULL, NULL, 0);
	SP_DEVINFO_DATA device = { sizeof(device) };
	char id[256];
	DWORD i;

	for (i = 0; SetupDiEnumDeviceInfo(set, i, &device); i++)
		if (SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_HARDWAREID, NULL, (BYTE *)id, sizeof(id), NULL) &&
		    !_stricmp(id, hardware_id))
			SetupDiCallClassInstaller(DIF_REMOVE, set, &device);
	SetupDiDestroyDeviceInfoList(set);
}

static void test_install(void)
{
	char dir[MAX_PATH], path[MAX_PATH], from[MAX_PATH], name[200];
	DWORD type, size = sizeof(guid_str);
	ULONG before = 0, after = 0;
	BOOL reboot;
	HKEY key;
	FILE *f;

	remove_leftovers();
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, MINI_KEY);
	GetTempPathA(sizeof(dir), dir);
	strcat(dir, "lswmini");
	CreateDirectoryA(dir, NULL);
	GetModuleFileNameA(NULL, from, sizeof(from));
	sprintf(strrchr(from, '\\') + 1, "testmini%d.sys", driver_bits);
	snprintf(path, sizeof(path), "%s\\testmini.sys", dir);
	CHECK(CopyFileA(from, path, FALSE), "%s to %s", from, path);
	snprintf(path, sizeof(path), "%s\\testmini.inf", dir);
	f = fopen(path, "w");
	CHECK(f != NULL, "%s", path);
	if (!f)
		return;
	fprintf(f, inf, mode, mode);
	fclose(f);

	set = SetupDiCreateDeviceInfoList(&class_net, NULL);
	CHECK(set != INVALID_HANDLE_VALUE);
	CHECK(SetupDiCreateDeviceInfoA(set, "NET", &class_net, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(set, &device, SPDRP_HARDWAREID, (const BYTE *)hardware_id,
						sizeof(hardware_id)));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &device));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, path, INSTALLFLAG_FORCE, &reboot));

	key = SetupDiOpenDevRegKey(set, &device, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
	CHECK(key != INVALID_HANDLE_VALUE);
	CHECK(!RegQueryValueExW(key, L"NetCfgInstanceId", NULL, &type, (BYTE *)guid_str, &size));
	RegCloseKey(key);
	CLSIDFromString(guid_str, &guid);
	CHECK(!ConvertInterfaceGuidToLuid(&guid, &luid), "%ls", guid_str);
	CHECK(!ConvertInterfaceLuidToIndex(&luid, &if_index));
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_FRIENDLYNAME, NULL, (BYTE *)name, sizeof(name), NULL) ||
	      SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_DEVICEDESC, NULL, (BYTE *)name, sizeof(name), NULL));
	CHECK(!strncmp(name, "LSW test adapter", 16), "%s", name);
	CHECK(wait_status(IfOperStatusUp));
	/* programs ask for the size, and don't expect that the first address changes it */
	CHECK(GetAdaptersInfo(NULL, &before) == ERROR_BUFFER_OVERFLOW && before);
	set_address();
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

static void test_sizes(void)
{
	SOCKET s = open_socket();
	int size, wrong = 0;
	double start = seconds();

	for (size = 0; size <= 1472; size++)
		if (!echo(s, size, size))
			wrong++;
	CHECK(!wrong, "%d", wrong);
	printf("     %.0f us for a datagram there and back\n", (seconds() - start) * 1e6 / 1473);
	closesocket(s);
}

static DWORD WINAPI traffic_thread(void *arg)
{
	int base = (int)(INT_PTR)arg * 100000, i, j, size, number, good = 0;
	SOCKET s = open_socket();
	char data[1500];

	for (i = 0; i < 100; i++) {
		/* more than the driver takes at once */
		for (j = 0; j < 16; j++) {
			size = 8 + (i * 97 + j * 61) % 1465;
			fill(data, size, base + i * 16 + j);
			send(s, data, size, 0);
		}
		for (j = 0; j < 16; j++) {
			if ((size = recv(s, data, sizeof(data) - 1, 0)) < 8)
				break;
			data[size] = 0;
			number = atoi(data);
			if (number / 100000 == base / 100000 && is_answer(data, size, number))
				good++;
		}
	}
	closesocket(s);
	return good;
}

static void test_traffic(void)
{
	struct mini_state before, after;
	HANDLE threads[THREADS];
	DWORD good, total = 0;
	int i;

	get_state(&before);
	for (i = 0; i < THREADS; i++)
		threads[i] = CreateThread(NULL, 0, traffic_thread, (void *)(INT_PTR)(i + 1), 0, NULL);
	for (i = 0; i < THREADS; i++) {
		CHECK(!WaitForSingleObject(threads[i], 60000));
		GetExitCodeThread(threads[i], &good);
		CloseHandle(threads[i]);
		total += good;
	}
	CHECK(total == THREADS * 1600, "%lu", total);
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

static void test_ping(void)
{
	char data[1000], reply[1200];
	HANDLE icmp = IcmpCreateFile();
	int i;

	for (i = 0; i < sizeof(data); i++)
		data[i] = (char)(i * 7);
	for (i = 1; i <= sizeof(data); i += 333) {
		memset(reply, 0, sizeof(reply));
		CHECK(IcmpSendEcho(icmp, inet_addr(PEER), data, i, NULL, reply, sizeof(reply), 3000) == 1, "size %d", i);
		CHECK(((ICMP_ECHO_REPLY *)reply)->DataSize == i, "%d", ((ICMP_ECHO_REPLY *)reply)->DataSize);
	}
	IcmpCloseHandle(icmp);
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

static BOOL change_state(DWORD state)
{
	SP_PROPCHANGE_PARAMS params = { { sizeof(SP_CLASSINSTALL_HEADER), DIF_PROPERTYCHANGE }, state, DICS_FLAG_GLOBAL };

	return SetupDiSetClassInstallParamsA(set, &device, &params.ClassInstallHeader, sizeof(params)) &&
	       SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &device);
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
	set_address();
	CHECK(wait_echo(10));
	if (get_state(&state))
		CHECK(!state.bad, "%lu: %s", state.bad, state.bad_text);
}

/* while packets are on their way */
static void test_remove(void)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), service;
	struct mini_end result = { 0 };
	char text[120] = "", path[MAX_PATH], name[MAX_PATH], *p;
	DWORD size = sizeof(result);
	SERVICE_STATUS status;
	double end;
	SOCKET s = open_socket();
	int i;
	HKEY key;

	for (i = 0; i < 50; i++)
		send(s, "abc", 3, 0);
	CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &device));
	closesocket(s);
	for (end = seconds() + 10; !ConvertInterfaceLuidToIndex(&luid, &if_index) && seconds() < end;)
		Sleep(20);
	CHECK(ConvertInterfaceLuidToIndex(&luid, &if_index));
	SetupDiDestroyDeviceInfoList(set);

	service = OpenServiceA(manager, "testmini", SERVICE_ALL_ACCESS);
	CHECK(service != NULL);
	ControlService(service, SERVICE_CONTROL_STOP, &status);
	for (i = 0; i < 200 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED, "%lu", status.dwCurrentState);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	CloseServiceHandle(manager);

	CHECK(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, MINI_KEY, 0, KEY_READ, &key));
	CHECK(!RegQueryValueExA(key, "testmini", NULL, NULL, (BYTE *)&result, &size));
	size = sizeof(text);
	RegQueryValueExA(key, "testmini text", NULL, NULL, (BYTE *)text, &size);
	RegCloseKey(key);
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, MINI_KEY);
	/* what the driver was before it was restarted may not have been unloaded */
	CHECK(result.unloaded && result.halted, "%lu %lu", result.unloaded, result.halted);
	CHECK(!result.bad && !result.out, "%lu: %s; %lu packets", result.bad, text, result.out);

	GetTempPathA(sizeof(path), path);
	strcat(path, "lswmini\\testmini.inf");
	CHECK(!SetupCopyOEMInfA(path, NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, name, sizeof(name), NULL, &p) &&
	      GetLastError() == ERROR_FILE_EXISTS);
	CHECK(SetupUninstallOEMInfA(p, SUOI_FORCEDELETE, NULL), "%s", p);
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
		RUN(test_connection);
		RUN(test_reset);
		RUN(test_restart);
		RUN(test_remove);
	}
	return finish("miniport");
}
