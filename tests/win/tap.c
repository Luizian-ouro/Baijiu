/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * A network driver and the network that belongs to it: the TAP adapter of OpenVPN, which has to be
 * installed.  This program is what is at the other end of the adapter, as OpenVPN would be, and a
 * normal program that uses the network, too.
 *
 * With "zttap300" as an argument, it's the adapter of ZeroTier, which has no DHCP server but tells
 * which groups the computer has joined, and with "NeoAdapter_VPN" that of SoftEther VPN.  With "keep",
 * it stays there as a network that answers.
 */
#include "network.h"

#define TAP_CODE(n) CTL_CODE(FILE_DEVICE_UNKNOWN, n, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define TAP_GET_MAC		TAP_CODE(1)
#define TAP_GET_VERSION		TAP_CODE(2)
#define TAP_GET_MTU		TAP_CODE(3)
#define TAP_SET_MEDIA_STATUS	TAP_CODE(6)
#define TAP_CONFIG_DHCP_MASQ	TAP_CODE(7)
#define TAP_CONFIG_DHCP_OPTIONS	TAP_CODE(9)
#define TAP_GET_MULTICAST	TAP_CODE(11)

#define CLASS_KEY "System\\CurrentControlSet\\Control\\Class\\{4D36E972-E325-11CE-BFC1-08002BE10318}"
#define NETWORK_KEY	"System\\CurrentControlSet\\Control\\Network\\{4D36E972-E325-11CE-BFC1-08002BE10318}"

#define OWN		"10.213.9.2"
#define PEER		"10.213.9.1"
#define DHCP_SERVER	"10.213.9.254"
#define SECOND		"10.213.10.2"
#define BEHIND		"198.51.100.7"

static HANDLE tap;
static GUID guid;
static char guid_str[64];
static const char *component = "tap0901";
static BOOL has_dhcp = TRUE;

/* SoftEther's driver reads and writes many packets at once, always in a buffer of this size */
#define NEO_PACKETS 256
struct neo_buffer {
	UINT count;
	struct {
		UINT size;	/* behind the last one: whether there are more */
		BYTE data[1600];
	} packets[NEO_PACKETS + 1];
	UINT unused;
};
static HANDLE neo_event;
static NET_IFINDEX if_index;
static LONG arp_count, echo_count, stop;
static HANDLE thread;

static BOOL find_adapter(void)
{
	char name[64], id[128], path[200];
	HKEY class, key;
	DWORD i, size;
	WCHAR str[64];
	BOOL ret = FALSE;

	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, CLASS_KEY, 0, KEY_READ, &class))
		return FALSE;
	for (i = 0; !ret; i++) {
		size = sizeof(name);
		if (RegEnumKeyExA(class, i, name, &size, NULL, NULL, NULL, NULL))
			break;
		size = sizeof(id);
		if (RegGetValueA(class, name, "ComponentId", RRF_RT_REG_SZ, NULL, id, &size) || !strstr(id, component))
			continue;
		size = sizeof(guid_str);
		if (RegOpenKeyExA(class, name, 0, KEY_READ, &key))
			continue;
		ret = !RegGetValueA(key, NULL, "NetCfgInstanceId", RRF_RT_REG_SZ, NULL, guid_str, &size);
		RegCloseKey(key);
		/* one that was removed has no connection any more */
		sprintf(path, NETWORK_KEY "\\%s\\Connection", guid_str);
		ret = ret && !RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &key) && !RegCloseKey(key);
	}
	RegCloseKey(class);
	if (!ret)
		return FALSE;
	MultiByteToWideChar(CP_ACP, 0, guid_str, -1, str, 64);
	return !CLSIDFromString(str, &guid);
}

static BOOL tap_ioctl(DWORD code, void *data, DWORD size)
{
	OVERLAPPED ovr = { .hEvent = CreateEventA(NULL, TRUE, FALSE, NULL) };
	BOOL ret = DeviceIoControl(tap, code, data, size, data, size, &size, &ovr);

	if (!ret && GetLastError() == ERROR_IO_PENDING)
		ret = GetOverlappedResult(tap, &ovr, &size, TRUE);
	CloseHandle(ovr.hEvent);
	return ret;
}

static BOOL neo_transfer(BOOL write, BYTE *data, DWORD *size)
{
	static struct neo_buffer *in, *out;
	static UINT pos;
	DWORD done;

	if (!in) {
		in = calloc(1, sizeof(*in));
		out = calloc(1, sizeof(*out));
	}
	if (write) {
		out->count = 1;
		out->packets[0].size = *size;
		memcpy(out->packets[0].data, data, *size);
		return WriteFile(tap, out, sizeof(*out), &done, NULL);
	}
	if (pos >= in->count) {
		if (!in->packets[NEO_PACKETS].size && WaitForSingleObject(neo_event, 100))
			return FALSE;
		pos = in->count = 0;
		if (!ReadFile(tap, in, sizeof(*in), &done, NULL) || !in->count)
			return FALSE;
	}
	*size = in->packets[pos].size;
	memcpy(data, in->packets[pos++].data, *size);
	return TRUE;
}

static BOOL tap_transfer(BOOL write, BYTE *data, DWORD *size)
{
	OVERLAPPED ovr = { 0 };
	BOOL ret;

	if (neo_event)
		return neo_transfer(write, data, size);
	ovr.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	ret = write ? WriteFile(tap, data, *size, size, &ovr) : ReadFile(tap, data, *size, size, &ovr);
	if (!ret && GetLastError() == ERROR_IO_PENDING)
		ret = GetOverlappedResult(tap, &ovr, size, TRUE);
	CloseHandle(ovr.hEvent);
	return ret;
}

/* the network: every address is there, and sends back what it gets */
static DWORD WINAPI network_thread(void *arg)
{
	static const BYTE mac[6] = { 2, 0, 0, 0x4c, 0x53, 0x57 };
	BYTE data[2000];
	DWORD size;

	while (!stop) {
		size = sizeof(data);
		if (!tap_transfer(FALSE, data, &size)) {
			/* there is no connection */
			Sleep(10);
			continue;
		}
		if (size >= 42 && data[12] == 8 && data[13] == 6 && data[21] == 1) {	/* ARP request */
			memcpy(data, data + 6, 6);
			memcpy(data + 6, mac, 6);
			data[21] = 2;
			swap_bytes(data + 22, data + 32, 10);
			memcpy(data + 22, mac, 6);
			InterlockedIncrement(&arp_count);
		} else if (size >= 42 && data[12] == 8 && !data[13] && data[14] == 0x45 &&
			   ((data[23] == 17 && data[36] == 0 && data[37] == 7) || (data[23] == 1 && data[34] == 8))) {
			swap_bytes(data, data + 6, 6);
			swap_bytes(data + 26, data + 30, 4);
			if (data[23] == 17) {
				swap_bytes(data + 34, data + 36, 2);
			} else {	/* echo request, and the checksum changes by as much */
				UINT sum = data[36] + 8;

				data[34] = 0;
				data[36] = sum;
				if (sum > 0xff && !++data[37])
					data[36]++;
			}
			InterlockedIncrement(&echo_count);
		} else {
			continue;
		}
		tap_transfer(TRUE, data, &size);
	}
	return 0;
}

static BOOL find_route(const char *dest, UINT len, MIB_IPFORWARD_ROW2 *ret)
{
	MIB_IPFORWARD_TABLE2 *table;
	SOCKADDR_INET addr;
	BOOL found = FALSE;
	ULONG i;

	set_address(&addr, dest);
	if (GetIpForwardTable2(AF_INET, &table))
		return FALSE;
	for (i = 0; i < table->NumEntries && !found; i++) {
		if (table->Table[i].DestinationPrefix.PrefixLength != len ||
		    table->Table[i].DestinationPrefix.Prefix.Ipv4.sin_addr.s_addr != addr.Ipv4.sin_addr.s_addr)
			continue;
		*ret = table->Table[i];
		found = TRUE;
	}
	FreeMibTable(table);
	return found;
}

static LONG changes[3][4];
static HANDLE changed;

static void CALLBACK address_change(void *context, MIB_UNICASTIPADDRESS_ROW *row, MIB_NOTIFICATION_TYPE type)
{
	CHECK(context == &guid);
	CHECK(!row == (type == MibInitialNotification));
	if (!row || row->InterfaceLuid.Value == luid.Value)
		InterlockedIncrement(&changes[0][type]);
	SetEvent(changed);
}

static void CALLBACK route_change(void *context, MIB_IPFORWARD_ROW2 *row, MIB_NOTIFICATION_TYPE type)
{
	CHECK(!row == (type == MibInitialNotification));
	if (!row || row->InterfaceLuid.Value == luid.Value)
		InterlockedIncrement(&changes[1][type]);
	SetEvent(changed);
}

static void CALLBACK interface_change(void *context, MIB_IPINTERFACE_ROW *row, MIB_NOTIFICATION_TYPE type)
{
	if (!row || row->InterfaceLuid.Value == luid.Value)
		InterlockedIncrement(&changes[2][type]);
	SetEvent(changed);
}

static BOOL wait_change(int which, MIB_NOTIFICATION_TYPE type)
{
	double end = seconds() + 10;

	while (seconds() < end) {
		if (InterlockedExchange(&changes[which][type], 0))
			return TRUE;
		WaitForSingleObject(changed, 100);
	}
	return FALSE;
}

static BOOL open_tap(void)
{
	char path[128];

	sprintf(path, "\\\\.\\Global\\%s.tap", guid_str);
	tap = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
			  FILE_ATTRIBUTE_SYSTEM | FILE_FLAG_OVERLAPPED, NULL);
	return tap != INVALID_HANDLE_VALUE;
}

static void start_network(void)
{
	stop = 0;
	thread = CreateThread(NULL, 0, network_thread, NULL, 0, NULL);
}

static void stop_network(void)
{
	int i;

	stop = 1;
	for (i = 0; i < 50; i++) {
		CancelIoEx(tap, NULL);
		if (!WaitForSingleObject(thread, 100))
			break;
	}
	CHECK(i < 50);
	CloseHandle(thread);
	CloseHandle(tap);
}

/* the driver answers DHCP requests itself */
static void connect_tap(void)
{
	ULONG masq[4] = { inet_addr(OWN), inet_addr("255.255.255.0"), inet_addr(DHCP_SERVER), 3600 }, on = 1;
	BYTE options[] = { 6, 4, 10, 213, 9, 1, 15, 11, 'l', 's', 'w', '.', 'e', 'x', 'a', 'm', 'p', 'l', 'e' };

	CHECK(tap_ioctl(TAP_CONFIG_DHCP_MASQ, masq, sizeof(masq)));
	CHECK(tap_ioctl(TAP_CONFIG_DHCP_OPTIONS, options, sizeof(options)));
	CHECK(tap_ioctl(TAP_SET_MEDIA_STATUS, &on, sizeof(on)));
	CHECK(get_address(OWN, 20000) == 24, "len %u", get_address(OWN, 0));
}

/* As a VPN program that connects again.  Old drivers refuse more than three DHCP requests until this happens. */
static void test_reconnect(void)
{
	double end = seconds() + 10;

	stop_network();
	while (get_address(OWN, 0) && seconds() < end)
		Sleep(20);
	CHECK(!get_address(OWN, 0));
	CHECK(open_tap());
	start_network();
	connect_tap();
	for (end = seconds() + 5; echo(PEER, 1, 100, NULL) != 1 && seconds() < end;)
		;
	CHECK(echo(PEER, 1, 1000, NULL) == 1);
}

static void test_dhcp(void)
{
	IP_ADAPTER_ADDRESSES *list, *ptr;
	ULONG size = 0x10000;
	BYTE mac[6];

	CHECK(tap_ioctl(TAP_GET_MAC, mac, sizeof(mac)));
	connect_tap();

	list = malloc(size);
	CHECK(!GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_GATEWAYS, NULL, list, &size));
	for (ptr = list; ptr && ptr->Luid.Value != luid.Value; ptr = ptr->Next)
		;
	CHECK(ptr != NULL);
	if (ptr) {
		CHECK(!strcmp(ptr->AdapterName, guid_str), "%s", ptr->AdapterName);
		CHECK(ptr->OperStatus == IfOperStatusUp, "status %d", ptr->OperStatus);
		CHECK(ptr->PhysicalAddressLength == 6 && !memcmp(ptr->PhysicalAddress, mac, 6));
		CHECK(ptr->Dhcpv4Enabled);
		CHECK(!wcscmp(ptr->DnsSuffix, L"lsw.example"), "%ls", ptr->DnsSuffix);
		CHECK(ptr->FirstDnsServerAddress && !ptr->FirstDnsServerAddress->Next &&
		      ((SOCKADDR_IN *)ptr->FirstDnsServerAddress->Address.lpSockaddr)->sin_addr.s_addr == inet_addr(PEER));
		CHECK(ptr->Dhcpv4Server.lpSockaddr &&
		      ((SOCKADDR_IN *)ptr->Dhcpv4Server.lpSockaddr)->sin_addr.s_addr == inet_addr(DHCP_SERVER));
	}
	free(list);
}

/* without DHCP, programs set the address */
static void test_static_address(void)
{
	MIB_UNICASTIPADDRESS_ROW row;
	ULONG on = 1, i;
	BYTE mac[6];
	DWORD ret;

	if (!neo_event) {
		CHECK(tap_ioctl(TAP_GET_MAC, mac, sizeof(mac)));
		for (i = 0; i < 6 && !mac[i]; i++)
			;
		CHECK(i < 6 && !(mac[0] & 1));
		CHECK(tap_ioctl(TAP_SET_MEDIA_STATUS, &on, sizeof(on)));
	}
	InitializeUnicastIpAddressEntry(&row);
	row.InterfaceLuid = luid;
	set_address(&row.Address, OWN);
	row.OnLinkPrefixLength = 24;
	row.DadState = IpDadStatePreferred;
	ret = CreateUnicastIpAddressEntry(&row);
	CHECK(!ret || ret == ERROR_OBJECT_ALREADY_EXISTS, "%lu", ret);
	CHECK(get_address(OWN, 20000) == 24, "len %u", get_address(OWN, 0));
}

static BOOL has_group(const BYTE *group)
{
	BYTE list[128 * 6];
	int i;

	memset(list, 0xcc, sizeof(list));
	CHECK(tap_ioctl(TAP_GET_MULTICAST, list, sizeof(list)));
	for (i = 0; i < sizeof(list); i += 6)
		if (!memcmp(list + i, group, 6))
			return TRUE;
	return FALSE;
}

static BOOL wait_group(const BYTE *group, BOOL there)
{
	double end = seconds() + 10;

	while (has_group(group) != there && seconds() < end)
		Sleep(20);
	return has_group(group) == there;
}

static void test_groups(void)
{
	static const BYTE all[6] = { 1, 0, 0x5e, 0, 0, 1 }, group[6] = { 1, 0, 0x5e, 0x57, 8, 9 };
	struct ip_mreq req = { .imr_multiaddr.s_addr = inet_addr("239.215.8.9"), .imr_interface.s_addr = inet_addr(OWN) };
	SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);

	CHECK(!has_group(group));
	CHECK(!setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, (char *)&req, sizeof(req)), "%d", WSAGetLastError());
	CHECK(wait_group(group, TRUE));
	CHECK(has_group(all));
	CHECK(!setsockopt(s, IPPROTO_IP, IP_DROP_MEMBERSHIP, (char *)&req, sizeof(req)));
	CHECK(wait_group(group, FALSE));
	closesocket(s);
}

static void test_traffic(void)
{
	HANDLE icmp = IcmpCreateFile();
	char own[32] = "", reply[256];
	double start;
	int count;

	count = echo(PEER, 1, 100, own);
	CHECK(count == 1, "%d", count);
	CHECK(!strcmp(own, OWN), "%s", own);
	CHECK(arp_count > 0);
	start = seconds();
	count = echo(PEER, 1000, 1400, NULL);
	CHECK(count == 1000, "%d", count);
	printf("     %.0f us for a datagram there and back\n", (seconds() - start) * 1000);

	count = IcmpSendEcho(icmp, inet_addr(PEER), "hello", 5, NULL, reply, sizeof(reply), 3000);
	CHECK(count == 1);
	CHECK(count != 1 || ((ICMP_ECHO_REPLY *)reply)->Status == IP_SUCCESS);
	IcmpCloseHandle(icmp);
}

static void test_address(void)
{
	ULONG context = 0, instance = 0;
	MIB_UNICASTIPADDRESS_ROW row;
	HANDLE handle = NULL;
	char own[32] = "";
	DWORD ret;

	InitializeUnicastIpAddressEntry(&row);
	CHECK(row.OnLinkPrefixLength == 255 && row.PreferredLifetime == INFINITE);
	CHECK(row.PrefixOrigin == IpPrefixOriginUnchanged && row.SuffixOrigin == IpSuffixOriginUnchanged);

	ret = NotifyUnicastIpAddressChange(AF_INET, address_change, &guid, TRUE, &handle);
	CHECK(!ret && handle, "%lu", ret);
	CHECK(wait_change(0, MibInitialNotification));

	ret = CreateUnicastIpAddressEntry(&row);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);
	set_address(&row.Address, SECOND);
	ret = CreateUnicastIpAddressEntry(&row);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);
	row.InterfaceIndex = 0x7ffffff0;
	ret = CreateUnicastIpAddressEntry(&row);
	CHECK(ret == ERROR_NOT_FOUND, "%lu", ret);
	row.InterfaceIndex = 0;
	row.InterfaceLuid = luid;
	row.OnLinkPrefixLength = 24;
	ret = CreateUnicastIpAddressEntry(&row);
	CHECK(!ret, "%lu", ret);
	CHECK(wait_change(0, MibAddInstance));
	CHECK(get_address(SECOND, 0) == 24);
	ret = CreateUnicastIpAddressEntry(&row);
	CHECK(ret == ERROR_OBJECT_ALREADY_EXISTS, "%lu", ret);
	CHECK(echo("10.213.10.77", 1, 100, own) == 1);
	CHECK(!strcmp(own, SECOND), "%s", own);

	row.OnLinkPrefixLength = 28;
	ret = SetUnicastIpAddressEntry(&row);
	CHECK(!ret, "%lu", ret);
	CHECK(get_address(SECOND, 0) == 28, "%u", get_address(SECOND, 0));

	ret = DeleteUnicastIpAddressEntry(&row);
	CHECK(!ret, "%lu", ret);
	CHECK(wait_change(0, MibDeleteInstance));
	CHECK(!get_address(SECOND, 0));
	ret = DeleteUnicastIpAddressEntry(&row);
	CHECK(ret == ERROR_NOT_FOUND, "%lu", ret);
	ret = CancelMibChangeNotify2(handle);
	CHECK(!ret, "%lu", ret);

	ret = AddIPAddress(inet_addr(SECOND), inet_addr("255.255.0.0"), if_index, &context, &instance);
	CHECK(!ret, "%lu", ret);
	CHECK(get_address(SECOND, 0) == 16);
	ret = DeleteIPAddress(context);
	CHECK(!ret, "%lu", ret);
	CHECK(!get_address(SECOND, 0));
}

/* the number of gateways that programs see */
static unsigned int count_gateways(void)
{
	ULONG size = 65536, ret;
	IP_ADAPTER_ADDRESSES *table = malloc(size), *aa;
	IP_ADAPTER_GATEWAY_ADDRESS *gateway;
	unsigned int count = 0;

	ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS, NULL, table, &size);
	CHECK(!ret, "%lu", ret);
	for (aa = ret ? NULL : table; aa; aa = aa->Next)
		if (aa->Luid.Value == luid.Value)
			for (gateway = aa->FirstGatewayAddress; gateway; gateway = gateway->Next)
				count++;
	free(table);
	return count;
}

static void test_route(void)
{
	unsigned int gateways = count_gateways();
	MIB_IPFORWARD_ROW2 row, found;
	MIB_IPFORWARDROW old = { 0 };
	HANDLE handle = NULL;
	char own[32] = "";
	DWORD ret, other;

	InitializeIpForwardEntry(&row);
	CHECK(row.Metric == ~0u && row.ValidLifetime == INFINITE && row.Immortal && row.Loopback);
	CHECK(row.SitePrefixLength == 255);
	ret = NotifyRouteChange2(AF_INET, route_change, NULL, TRUE, &handle);
	CHECK(!ret && handle, "%lu", ret);
	CHECK(wait_change(1, MibInitialNotification));

	row.InterfaceLuid = luid;
	set_address(&row.DestinationPrefix.Prefix, "198.51.100.0");
	row.DestinationPrefix.PrefixLength = 24;
	set_address(&row.NextHop, PEER);
	row.Metric = 0;
	row.Protocol = MIB_IPPROTO_NETMGMT;
	ret = CreateIpForwardEntry2(&row);
	CHECK(!ret, "%lu", ret);
	CHECK(wait_change(1, MibAddInstance));
	CHECK(find_route("198.51.100.0", 24, &found));
	CHECK(found.InterfaceIndex == if_index && found.NextHop.Ipv4.sin_addr.s_addr == inet_addr(PEER));
	ret = CreateIpForwardEntry2(&row);
	CHECK(ret == ERROR_OBJECT_ALREADY_EXISTS, "%lu", ret);
	CHECK(count_gateways() == gateways);	/* only those of default routes count */
	CHECK(echo(BEHIND, 10, 1000, own) == 10);
	CHECK(!strcmp(own, OWN), "%s", own);
	ret = DeleteIpForwardEntry2(&row);
	CHECK(!ret, "%lu", ret);
	CHECK(wait_change(1, MibDeleteInstance));
	CHECK(!find_route("198.51.100.0", 24, &found));
	ret = DeleteIpForwardEntry2(&row);
	CHECK(ret == ERROR_NOT_FOUND, "%lu", ret);
	ret = CancelMibChangeNotify2(handle);
	CHECK(!ret, "%lu", ret);

	/* a gateway that is the adapter itself */
	old.dwForwardDest = inet_addr("203.0.113.0");
	old.dwForwardMask = inet_addr("255.255.255.0");
	old.dwForwardNextHop = inet_addr(OWN);
	old.dwForwardIfIndex = if_index;
	old.dwForwardType = MIB_IPROUTE_TYPE_INDIRECT;
	old.dwForwardProto = MIB_IPPROTO_NETMGMT;
	old.dwForwardMetric1 = 30;
	ret = CreateIpForwardEntry(&old);
	CHECK(!ret, "%lu", ret);
	CHECK(echo("203.0.113.5", 1, 1000, own) == 1);

	/* a way around that, through whatever goes elsewhere */
	if (GetBestInterface(inet_addr("192.88.99.1"), &other) || other == if_index) {
		printf("     no other network, some checks skipped\n");
	} else {
		MIB_IPFORWARDROW way = old;

		way.dwForwardDest = inet_addr("203.0.113.9");
		way.dwForwardMask = ~0u;
		way.dwForwardIfIndex = other;
		way.dwForwardNextHop = 0;
		/* it takes the way that there is now */
		ret = DeleteIpForwardEntry(&old);
		CHECK(!ret, "%lu", ret);
		ret = CreateIpForwardEntry(&way);
		CHECK(!ret, "%lu", ret);
		ret = CreateIpForwardEntry(&old);
		CHECK(!ret, "%lu", ret);
		ret = GetBestInterface(inet_addr("203.0.113.9"), &ret) ? 0 : ret;
		CHECK(ret == other, "%lu, %lu", ret, other);
		GetBestInterface(inet_addr("203.0.113.10"), &ret);
		CHECK(ret == if_index, "%lu, %lu", ret, if_index);
		ret = DeleteIpForwardEntry(&way);
		CHECK(!ret, "%lu", ret);
	}
	ret = DeleteIpForwardEntry(&old);
	CHECK(!ret, "%lu", ret);
}

static void test_interface(void)
{
	MIB_IPINTERFACE_ROW row, saved;
	HANDLE handle = NULL;
	DWORD ret;

	ret = NotifyIpInterfaceChange(AF_INET, interface_change, NULL, FALSE, &handle);
	CHECK(!ret && handle, "%lu", ret);
	memset(&saved, 0, sizeof(saved));
	saved.Family = AF_INET;
	saved.InterfaceLuid = luid;
	ret = GetIpInterfaceEntry(&saved);
	CHECK(!ret, "%lu", ret);
	CHECK(saved.UseAutomaticMetric && saved.Metric, "%u %lu", saved.UseAutomaticMetric, saved.Metric);
	row = saved;
	row.SitePrefixLength = 0;
	row.NlMtu = 1300;
	row.UseAutomaticMetric = FALSE;
	row.Metric = 5;
	ret = SetIpInterfaceEntry(&row);
	CHECK(!ret, "%lu", ret);
	CHECK(wait_change(2, MibParameterNotification));
	memset(&row, 0, sizeof(row));
	row.Family = AF_INET;
	row.InterfaceIndex = if_index;
	ret = GetIpInterfaceEntry(&row);
	CHECK(!ret, "%lu", ret);
	CHECK(row.NlMtu == 1300 && row.Metric == 5 && !row.UseAutomaticMetric, "%lu %lu", row.NlMtu, row.Metric);
	CHECK(!CancelMibChangeNotify2(handle));

	InitializeIpInterfaceEntry(&row);
	row.Family = AF_INET;
	row.InterfaceLuid = luid;
	row.NlMtu = saved.NlMtu;
	row.UseAutomaticMetric = TRUE;
	ret = SetIpInterfaceEntry(&row);
	CHECK(!ret, "%lu", ret);
	ret = GetIpInterfaceEntry(&row);
	CHECK(!ret, "%lu", ret);
	CHECK(row.NlMtu == saved.NlMtu && row.UseAutomaticMetric, "%lu", row.NlMtu);
}

static void test_neighbour(void)
{
	MIB_IPNET_ROW2 row = { 0 };
	MIB_IPNETROW old = { 0 };
	DWORD ret;

	set_address(&row.Address, "10.213.9.99");
	row.InterfaceLuid = luid;
	row.PhysicalAddressLength = 6;
	memcpy(row.PhysicalAddress, "\2\0\0\0\0\x99", 6);
	ret = CreateIpNetEntry2(&row);
	CHECK(!ret, "%lu", ret);
	memset(row.PhysicalAddress, 0, sizeof(row.PhysicalAddress));
	ret = GetIpNetEntry2(&row);
	CHECK(!ret && row.PhysicalAddress[5] == 0x99, "%lu", ret);
	ret = DeleteIpNetEntry2(&row);
	CHECK(!ret, "%lu", ret);

	/* the functions of old */
	old.dwIndex = if_index;
	old.dwAddr = inet_addr("10.213.9.98");
	old.dwPhysAddrLen = 6;
	old.dwType = MIB_IPNET_TYPE_DYNAMIC;
	memcpy(old.bPhysAddr, "\2\0\0\0\0\x98", 6);
	ret = CreateIpNetEntry(&old);
	CHECK(!ret, "%lu", ret);
	set_address(&row.Address, "10.213.9.98");
	ret = GetIpNetEntry2(&row);
	CHECK(!ret && row.PhysicalAddress[5] == 0x98, "%lu", ret);
	old.bPhysAddr[5] = 0x97;
	ret = SetIpNetEntry(&old);
	CHECK(!ret, "%lu", ret);
	ret = GetIpNetEntry2(&row);
	CHECK(!ret && row.PhysicalAddress[5] == 0x97, "%lu", ret);
	ret = DeleteIpNetEntry(&old);
	CHECK(!ret, "%lu", ret);
	ret = FlushIpNetTable(if_index);
	CHECK(!ret, "%lu", ret);
	ret = FlushIpNetTable(0);
	CHECK(ret == ERROR_INVALID_PARAMETER, "%lu", ret);
	CHECK(echo(PEER, 1, 100, NULL) == 1);
}

static void test_release(void)
{
	IP_ADAPTER_INDEX_MAP map = { .Index = if_index };
	DWORD ret;

	ret = IpReleaseAddress(&map);
	CHECK(!ret, "%lu", ret);
	CHECK(!get_address(OWN, 0));
	ret = IpRenewAddress(&map);
	CHECK(!ret, "%lu", ret);
	CHECK(get_address(OWN, 0) == 24);
	CHECK(echo(PEER, 1, 100, NULL) == 1);
}

/* runs a program and returns what it printed */
static DWORD command(char *output, DWORD size, const char *format, ...)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	HANDLE read, write;
	DWORD ret = ~0u, len, pos = 0;
	char line[512];
	va_list args;

	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	output[0] = 0;
	if (!CreatePipe(&read, &write, &sa, 0))
		return ret;
	SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdOutput = si.hStdError = write;
	if (!CreateProcessA(NULL, line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
		CloseHandle(write);
		CloseHandle(read);
		return ret;
	}
	CloseHandle(write);
	while (pos < size - 1 && ReadFile(read, output + pos, size - 1 - pos, &len, NULL) && len)
		pos += len;
	output[pos] = 0;
	CloseHandle(read);
	WaitForSingleObject(pi.hProcess, 60000);
	GetExitCodeProcess(pi.hProcess, &ret);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return ret;
}

#define RUN_OK(...) do { \
	DWORD code = command(out, sizeof(out), __VA_ARGS__); \
	CHECK(!code, "%lu %s", code, out); \
} while (0)

/* some VPN clients set these in the registry, others with SetInterfaceDnsSettings() */
static void test_search_list(void)
{
	IP_ADAPTER_ADDRESSES *list, *ptr;
	IP_ADAPTER_DNS_SUFFIX *suffix;
	ULONG size = 0x10000;
	char path[200], out[8192];

	snprintf(path, sizeof(path), "System\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces\\%s", guid_str);
	CHECK(!RegSetKeyValueA(HKEY_LOCAL_MACHINE, path, "SearchList", REG_SZ, "one.lsw.test,two.lsw.test", 26));
	list = malloc(size);
	CHECK(!GetAdaptersAddresses(AF_UNSPEC, 0, NULL, list, &size));
	for (ptr = list; ptr && ptr->Luid.Value != luid.Value; ptr = ptr->Next)
		CHECK(!ptr->FirstDnsSuffix, "%s", ptr->AdapterName);
	CHECK(ptr != NULL);
	if (ptr) {
		CHECK(!wcscmp(ptr->DnsSuffix, L"lsw.example"), "%ls", ptr->DnsSuffix);
		suffix = ptr->FirstDnsSuffix;
		CHECK(suffix && !wcscmp(suffix->String, L"one.lsw.test"));
		CHECK(suffix && suffix->Next && !wcscmp(suffix->Next->String, L"two.lsw.test") && !suffix->Next->Next);
	}
	free(list);
	RUN_OK("ipconfig /all");
	CHECK(strstr(out, " one.lsw.test\r\n") && strstr(out, " two.lsw.test\r\n"), "%s", out);
	CHECK(!RegDeleteKeyValueA(HKEY_LOCAL_MACHINE, path, "SearchList"));
}

static BOOL has_dns_server(const char *addr)
{
	char value[128] = "", path[160];
	DWORD size = sizeof(value);

	sprintf(path, "System\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces\\%s", guid_str);
	RegGetValueA(HKEY_LOCAL_MACHINE, path, "NameServer", RRF_RT_REG_SZ, NULL, value, &size);
	return *addr ? !strcmp(value, addr) : !value[0];
}

/* run a VBScript that needs the index of the adapter */
static void run_script(const char *script, ULONG if_index, char *out, size_t size)
{
	char path[MAX_PATH], text[4096], cmd[MAX_PATH + 40];
	DWORD len, ret;
	HANDLE file;

	GetTempPathA(sizeof(path), path);
	strcat(path, "lswtap.vbs");
	len = snprintf(text, sizeof(text), script, if_index);
	file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, 0);
	CHECK(WriteFile(file, text, len, &len, NULL));
	CloseHandle(file);
	snprintf(cmd, sizeof(cmd), "cscript //nologo \"%s\"", path);
	ret = command(out, size, "%s", cmd);
	CHECK(!ret, "%lu %s", ret, out);
	DeleteFileA(path);
}

/* the commands that VPN programs and their scripts use */
static void test_commands(void)
{
	static char out[16384];
	char name[256], own[32] = "";
	MIB_IPFORWARD_ROW2 row;
	MIB_IPINTERFACE_ROW iface;
	WCHAR alias[256];
	DWORD ret;

	CHECK(!ConvertInterfaceLuidToAlias(&luid, alias, 256));
	WideCharToMultiByte(CP_ACP, 0, alias, -1, name, sizeof(name), NULL, NULL);

	RUN_OK("netsh interface ip set address name=\"%s\" static 10.213.7.5 255.255.255.0 none", name);
	CHECK(get_address("10.213.7.5", 0) == 24 && !get_address(OWN, 0));
	CHECK(echo("10.213.7.1", 1, 1000, own) == 1);
	CHECK(!strcmp(own, "10.213.7.5"), "%s", own);
	RUN_OK("netsh.exe int ipv4 add address %lu 10.213.8.5/28", if_index);
	CHECK(get_address("10.213.8.5", 0) == 28);
	ret = command(out, sizeof(out), "netsh interface ip add address \"%s\" 10.213.8.5 255.255.255.240", name);
	CHECK(ret == 1, "%lu %s", ret, out);
	RUN_OK("netsh interface ip show config name=\"%s\"", name);
	CHECK(strstr(out, "10.213.8.5") && strstr(out, "10.213.7.0/24 (mask 255.255.255.0)"), "%s", out);
	RUN_OK("netsh interface ip delete address \"%s\" 10.213.8.5", name);
	CHECK(!get_address("10.213.8.5", 0) && get_address("10.213.7.5", 0));

	/* These name servers go to the installed bju-net, which ignores LSW_NET_* under
	 * AT_SECURE: run this only in the VM of tests/qemu/run.sh.  On a host without
	 * systemd-resolved or openresolv, the helper's last resort writes a marked block of
	 * the host's /etc/resolv.conf with the test servers, and the host then asks
	 * 10.213.7.1 for names. */
	RUN_OK("netsh interface ip set dns \"%s\" static 10.213.7.1 register=none validate=no", name);
	RUN_OK("netsh interface ip add dnsservers name=%lu address=10.213.7.2 validate=no", if_index);
	CHECK(has_dns_server("10.213.7.1,10.213.7.2"));
	RUN_OK("netsh interface ip delete dns \"%s\" all", name);
	CHECK(has_dns_server(""));

	/* the methods of WMI that scripts and OpenVPN's service use */
	RUN_OK("wmic nicconfig where InterfaceIndex=%lu call SetDNSDomain \"lsw.test\"", if_index);
	CHECK(strstr(out, "ReturnValue = 0;") != NULL, "%s", out);
	run_script("Set config = GetObject(\"winmgmts:root\\cimv2\").Get(\"Win32_NetworkAdapterConfiguration.Index=%lu\")\r\n"
		"WScript.Echo config.DNSDomain\r\n"
		"WScript.Echo config.EnableStatic(Array(\"10.213.7.5\", \"10.213.8.5\"), Array(\"255.255.255.0\", \"255.255.255.240\"))\r\n"
		"WScript.Echo config.SetDNSServerSearchOrder(Array(\"10.213.7.2\", \"10.213.7.1\"))\r\n"
		"WScript.Echo config.SetIPConnectionMetric(9)\r\n"
		"WScript.Echo config.EnableStatic(Array(\"10.213.7\"), Array(\"255.255.255.0\"))\r\n"
		"WScript.Echo config.EnableStatic(Array(\"10.213.7.5\"), Array(\"\"))\r\n", if_index, out, sizeof(out));
	CHECK(!strcmp(out, "lsw.test\r\n0\r\n0\r\n0\r\n70\r\n66\r\n"), "%s", out);
	CHECK(get_address("10.213.7.5", 0) == 24 && get_address("10.213.8.5", 0) == 28);
	CHECK(has_dns_server("10.213.7.2,10.213.7.1"));
	run_script("Set config = GetObject(\"winmgmts:root\\cimv2\").Get(\"Win32_NetworkAdapterConfiguration.Index=%lu\")\r\n"
		"WScript.Echo Join(config.IPAddress, \",\") & \" \" & Join(config.DNSServerSearchOrder, \",\") & \" \" & config.IPConnectionMetric & \" \" & config.DHCPEnabled\r\n"
		"WScript.Echo config.SetDNSServerSearchOrder()\r\n"
		"WScript.Echo config.SetDNSDomain(\"\")\r\n"
		"WScript.Echo config.EnableStatic(Array(\"10.213.7.5\"), Array(\"255.255.255.0\"))\r\n", if_index, out, sizeof(out));
	CHECK(strstr(out, "10.213.7.5") && strstr(out, "10.213.8.5") && strstr(out, " 10.213.7.2,10.213.7.1 9 "), "%s", out);
	CHECK(strstr(out, "False\r\n0\r\n0\r\n0\r\n") != NULL, "%s", out);
	CHECK(has_dns_server("") && !get_address("10.213.8.5", 0) && get_address("10.213.7.5", 0));

	RUN_OK("netsh interface ipv4 set subinterface \"%s\" mtu=1380 store=active", name);
	RUN_OK("netsh interface ipv4 set interface \"%s\" metric=7", name);
	InitializeIpInterfaceEntry(&iface);
	iface.Family = AF_INET;
	iface.InterfaceLuid = luid;
	CHECK(!GetIpInterfaceEntry(&iface));
	CHECK(iface.NlMtu == 1380 && iface.Metric == 7, "%lu %lu", iface.NlMtu, iface.Metric);
	RUN_OK("netsh interface ipv4 set interface \"%s\" metric=automatic", name);
	RUN_OK("netsh interface ipv4 set subinterface \"%s\" mtu=1500 store=active", name);

	RUN_OK("netsh interface ipv4 add route 198.51.100.0/24 \"%s\" 10.213.7.1 metric=12 store=active", name);
	CHECK(find_route("198.51.100.0", 24, &row));
	CHECK(row.InterfaceIndex == if_index && row.Metric == 12, "%lu %lu", row.InterfaceIndex, row.Metric);
	CHECK(echo(BEHIND, 1, 1000, NULL) == 1);
	RUN_OK("route print 198.51.*");
	CHECK(strstr(out, "255.255.255.0       10.213.7.1       10.213.7.5") != NULL, "%s", out);
	RUN_OK("netsh interface ipv4 delete route 198.51.100.0/24 \"%s\"", name);
	CHECK(!find_route("198.51.100.0", 24, &row));

	RUN_OK("route.exe -p ADD 198.51.100.0 MASK 255.255.255.0 10.213.7.1 METRIC 3 IF %lu", if_index);
	CHECK(find_route("198.51.100.0", 24, &row));
	CHECK(row.Metric == 3, "%lu", row.Metric);
	/* it goes with the address and comes back with it */
	RUN_OK("netsh interface ip set address \"%s\" static 10.213.8.5 255.255.255.0", name);
	CHECK(!find_route("198.51.100.0", 24, &row));
	RUN_OK("netsh interface ip set address \"%s\" static 10.213.7.5 255.255.255.0", name);
	CHECK(find_route("198.51.100.0", 24, &row));
	CHECK(row.Metric == 3, "%lu", row.Metric);
	RUN_OK("route delete 198.51.100.0 mask 255.255.255.0 10.213.7.1");
	CHECK(!find_route("198.51.100.0", 24, &row));
	ret = command(out, sizeof(out), "route delete 198.51.100.0");
	CHECK(ret == 1 && strstr(out, "not found"), "%lu %s", ret, out);

	RUN_OK("arp -s 10.213.7.9 02-11-22-33-44-55");
	RUN_OK("arp -a 10.213.7.9");
	CHECK(strstr(out, "02-11-22-33-44-55     static") != NULL, "%s", out);
	RUN_OK("arp -d 10.213.7.9");

	RUN_OK("netsh interface set interface name=\"%s\" newname=\"LSW test\"", name);
	RUN_OK("netsh interface show interface");
	CHECK(strstr(out, "LSW test") != NULL, "%s", out);
	RUN_OK("netsh interface set interface name=\"LSW test\" newname=\"%s\"", name);

	if (!has_dhcp) {
		RUN_OK("netsh interface ip delete address \"%s\" 10.213.7.5", name);
		return;
	}
	RUN_OK("netsh interface ip set address \"%s\" dhcp", name);
	CHECK(get_address(OWN, 20000) == 24);
	CHECK(!get_address("10.213.7.5", 0));
	RUN_OK("ipconfig /release \"%s\"", name);
	CHECK(!get_address(OWN, 0));
	RUN_OK("ipconfig /renew \"%s\"", name);
	CHECK(get_address(OWN, 0) == 24);
	RUN_OK("ipconfig /flushdns");
}

/* an address that is given up when there is no connection */
static void test_disconnect(void)
{
	ULONG off = 0, on = 1;
	double end = seconds() + 10;

	CHECK(tap_ioctl(TAP_SET_MEDIA_STATUS, &off, sizeof(off)));
	while (get_address(OWN, 0) && seconds() < end)
		Sleep(20);
	CHECK(!get_address(OWN, 0));
	CHECK(tap_ioctl(TAP_SET_MEDIA_STATUS, &on, sizeof(on)));
	CHECK(get_address(OWN, 20000) == 24);
	/* Linux takes up to a second to notice */
	for (end = seconds() + 5; echo(PEER, 1, 100, NULL) != 1 && seconds() < end;)
		;
	CHECK(echo(PEER, 1, 100, NULL) == 1);
}

/* an adapter that is disabled still has a name */
static void test_disable(void)
{
	static char out[16384];
	char name[256], *line;
	WCHAR alias[256];

	CHECK(!ConvertInterfaceLuidToAlias(&luid, alias, 256));
	WideCharToMultiByte(CP_ACP, 0, alias, -1, name, sizeof(name), NULL, NULL);
	RUN_OK("netsh interface set interface name=\"%s\" admin=disabled", name);
	CHECK(ConvertInterfaceLuidToAlias(&luid, alias, 256) != 0 || !get_address(OWN, 0));
	RUN_OK("netsh interface set interface name=\"%s\" newname=\"LSW test\"", name);
	RUN_OK("netsh interface show interface");
	line = strstr(out, "Disabled       Disconnected   Dedicated        LSW test\r\n");
	CHECK(line != NULL, "%s", out);
	RUN_OK("netsh interface show interface \"LSW test\"");
	CHECK(strstr(out, "Administrative state: Disabled") != NULL, "%s", out);
	RUN_OK("netsh interface set interface name=\"LSW test\" newname=\"%s\"", name);
	RUN_OK("netsh interface set interface name=\"%s\" admin=enabled", name);
	RUN_OK("netsh interface show interface \"%s\"", name);
	CHECK(strstr(out, "Administrative state: Enabled") != NULL, "%s", out);
	CHECK(!ConvertInterfaceLuidToAlias(&luid, alias, 256));
	open_tap();
	CHECK(tap != INVALID_HANDLE_VALUE);
	CloseHandle(tap);
}

int main(int argc, char **argv)
{
	WSADATA data;
	ULONG version[3];

	if (argc > 1 && strcmp(argv[1], "keep")) {
		component = argv[1];
		has_dhcp = FALSE;
		argc--;
		argv++;
	}
	WSAStartup(0x202, &data);
	changed = CreateEventA(NULL, FALSE, FALSE, NULL);
	if (!find_adapter()) {
		printf("no TAP adapter\n");
		return 77;
	}
	if (strstr(component, "NeoAdapter")) {
		tap = CreateFileA("\\\\.\\NEO_NEOADAPTER_VPN_DEVICE", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
				  OPEN_EXISTING, 0, NULL);
		neo_event = OpenEventA(SYNCHRONIZE, FALSE, "Global\\NEO_EVENT_NEOADAPTER_VPN");
		CHECK(neo_event != NULL);
	} else {
		open_tap();
	}
	CHECK(tap != INVALID_HANDLE_VALUE, "%s", guid_str);
	if (tap == INVALID_HANDLE_VALUE)
		return finish("tap");
	if (neo_event) {
		printf("driver for SoftEther, %s\n", guid_str);
	} else {
		CHECK(tap_ioctl(TAP_GET_VERSION, version, sizeof(version)));
		printf("driver %lu.%lu, %s\n", version[0], version[1], guid_str);
	}
	CHECK(!ConvertInterfaceGuidToLuid(&guid, &luid));
	CHECK(!ConvertInterfaceLuidToIndex(&luid, &if_index));

	start_network();
	if (has_dhcp) {
		RUN(test_dhcp);
		RUN(test_search_list);
	} else {
		RUN(test_static_address);
		if (!neo_event) {
			RUN(test_groups);
		}
	}
	RUN(test_traffic);
	if (argc > 1 && !strcmp(argv[1], "keep"))
		WaitForSingleObject(thread, INFINITE);
	RUN(test_address);
	RUN(test_route);
	RUN(test_interface);
	RUN(test_neighbour);
	if (has_dhcp) {
		RUN(test_release);
		RUN(test_reconnect);
	}
	RUN(test_commands);
	if (has_dhcp) {
		RUN(test_reconnect);
		RUN(test_disconnect);
	}
	stop_network();
	if (!neo_event) {
		RUN(test_disable);
	}
	return finish("tap");
}
