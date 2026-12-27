/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * A network driver and the network that belongs to it: the TAP adapter of OpenVPN, which has to be
 * installed.  This program is what is at the other end of the adapter, as OpenVPN would be, and a
 * normal program that uses the network, too.
 *
 * With "keep" as an argument, it stays there as a network that answers.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <winioctl.h>
#include <icmpapi.h>
#include "wintest.h"

#define TAP_CODE(n) CTL_CODE(FILE_DEVICE_UNKNOWN, n, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define TAP_GET_MAC		TAP_CODE(1)
#define TAP_GET_VERSION		TAP_CODE(2)
#define TAP_GET_MTU		TAP_CODE(3)
#define TAP_SET_MEDIA_STATUS	TAP_CODE(6)
#define TAP_CONFIG_DHCP_MASQ	TAP_CODE(7)
#define TAP_CONFIG_DHCP_OPTIONS	TAP_CODE(9)

#define CLASS_KEY "System\\CurrentControlSet\\Control\\Class\\{4D36E972-E325-11CE-BFC1-08002BE10318}"

#define OWN		"10.213.9.2"
#define PEER		"10.213.9.1"
#define SECOND		"10.213.10.2"
#define BEHIND		"198.51.100.7"

static HANDLE tap;
static GUID guid;
static char guid_str[64];
static NET_LUID luid;
static NET_IFINDEX if_index;
static LONG arp_count, echo_count, stop;

static BOOL find_adapter(void)
{
	char name[64], id[128];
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
		if (RegGetValueA(class, name, "ComponentId", RRF_RT_REG_SZ, NULL, id, &size) || !strstr(id, "tap0901"))
			continue;
		size = sizeof(guid_str);
		if (RegOpenKeyExA(class, name, 0, KEY_READ, &key))
			continue;
		ret = !RegGetValueA(key, NULL, "NetCfgInstanceId", RRF_RT_REG_SZ, NULL, guid_str, &size);
		RegCloseKey(key);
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

static BOOL tap_transfer(BOOL write, BYTE *data, DWORD *size)
{
	OVERLAPPED ovr = { .hEvent = CreateEventA(NULL, TRUE, FALSE, NULL) };
	BOOL ret = write ? WriteFile(tap, data, *size, size, &ovr) : ReadFile(tap, data, *size, size, &ovr);

	if (!ret && GetLastError() == ERROR_IO_PENDING)
		ret = GetOverlappedResult(tap, &ovr, size, TRUE);
	CloseHandle(ovr.hEvent);
	return ret;
}

static void swap_bytes(BYTE *a, BYTE *b, UINT count)
{
	BYTE tmp;

	while (count--) {
		tmp = a[count];
		a[count] = b[count];
		b[count] = tmp;
	}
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

static void set_address(SOCKADDR_INET *addr, const char *str)
{
	memset(addr, 0, sizeof(*addr));
	addr->si_family = AF_INET;
	addr->Ipv4.sin_addr.s_addr = inet_addr(str);
}

/* the prefix length, or 0 if the adapter doesn't have it */
static UINT get_address(const char *str, UINT ms)
{
	MIB_UNICASTIPADDRESS_TABLE *table;
	double end = seconds() + ms / 1000.0;
	SOCKADDR_INET addr;
	UINT len = 0;
	ULONG i;

	set_address(&addr, str);
	for (;;) {
		if (GetUnicastIpAddressTable(AF_INET, &table))
			return 0;
		for (i = 0; i < table->NumEntries; i++)
			if (table->Table[i].InterfaceLuid.Value == luid.Value &&
			    table->Table[i].Address.Ipv4.sin_addr.s_addr == addr.Ipv4.sin_addr.s_addr)
				len = table->Table[i].OnLinkPrefixLength;
		FreeMibTable(table);
		if (len || seconds() > end)
			return len;
		Sleep(50);
	}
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

/* Sends datagrams, returns how many came back.  The address that they came from goes to own. */
static int echo(const char *str, int count, int size, char *own)
{
	SOCKADDR_IN addr = { .sin_family = AF_INET, .sin_port = htons(7), .sin_addr.s_addr = inet_addr(str) }, name;
	SOCKET sock = socket(AF_INET, SOCK_DGRAM, 0);
	char data[2000], reply[2000];
	int i, j, good = 0, len = sizeof(name);
	DWORD timeout = 3000;

	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	if (connect(sock, (struct sockaddr *)&addr, sizeof(addr))) {
		closesocket(sock);
		return -1;
	}
	getsockname(sock, (struct sockaddr *)&name, &len);
	if (own)
		strcpy(own, inet_ntoa(name.sin_addr));
	for (i = 0; i < count; i++) {
		for (j = 0; j < size; j++)
			data[j] = i + j;
		if (send(sock, data, size, 0) != size)
			break;
		if (recv(sock, reply, sizeof(reply), 0) != size)
			break;
		if (!memcmp(data, reply, size))
			good++;
	}
	closesocket(sock);
	return good;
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

/* the driver answers DHCP requests itself */
static void test_dhcp(void)
{
	ULONG masq[4] = { inet_addr(OWN), inet_addr("255.255.255.0"), inet_addr("10.213.9.254"), 3600 }, on = 1;
	BYTE options[] = { 6, 4, 10, 213, 9, 1, 15, 11, 'l', 's', 'w', '.', 'e', 'x', 'a', 'm', 'p', 'l', 'e' };
	IP_ADAPTER_ADDRESSES *list, *ptr;
	ULONG size = 0x10000;
	BYTE mac[6];

	CHECK(tap_ioctl(TAP_GET_MAC, mac, sizeof(mac)));
	CHECK(tap_ioctl(TAP_CONFIG_DHCP_MASQ, masq, sizeof(masq)));
	CHECK(tap_ioctl(TAP_CONFIG_DHCP_OPTIONS, options, sizeof(options)));
	CHECK(tap_ioctl(TAP_SET_MEDIA_STATUS, &on, sizeof(on)));
	CHECK(get_address(OWN, 20000) == 24, "len %u", get_address(OWN, 0));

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
		      ((SOCKADDR_IN *)ptr->Dhcpv4Server.lpSockaddr)->sin_addr.s_addr == masq[2]);
	}
	free(list);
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

static void test_route(void)
{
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

int main(int argc, char **argv)
{
	char path[128];
	WSADATA data;
	HANDLE thread;
	ULONG version[3];

	WSAStartup(0x202, &data);
	changed = CreateEventA(NULL, FALSE, FALSE, NULL);
	if (!find_adapter()) {
		printf("no TAP adapter\n");
		return 77;
	}
	sprintf(path, "\\\\.\\Global\\%s.tap", guid_str);
	tap = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
			  FILE_ATTRIBUTE_SYSTEM | FILE_FLAG_OVERLAPPED, NULL);
	CHECK(tap != INVALID_HANDLE_VALUE, "%s", path);
	if (tap == INVALID_HANDLE_VALUE)
		return finish("tap");
	CHECK(tap_ioctl(TAP_GET_VERSION, version, sizeof(version)));
	printf("driver %lu.%lu, %s\n", version[0], version[1], guid_str);
	CHECK(!ConvertInterfaceGuidToLuid(&guid, &luid));
	CHECK(!ConvertInterfaceLuidToIndex(&luid, &if_index));

	thread = CreateThread(NULL, 0, network_thread, NULL, 0, NULL);
	RUN(test_dhcp);
	RUN(test_traffic);
	if (argc > 1 && !strcmp(argv[1], "keep"))
		WaitForSingleObject(thread, INFINITE);
	RUN(test_address);
	RUN(test_route);
	RUN(test_interface);
	RUN(test_neighbour);
	RUN(test_release);
	RUN(test_disconnect);
	stop = 1;
	CancelIoEx(tap, NULL);
	CloseHandle(tap);
	WaitForSingleObject(thread, 5000);
	return finish("tap");
}
