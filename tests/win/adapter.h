/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * What programs do that test the driver of a network adapter with the network of echonet.h behind it.  They define
 *
 *     TEST_DRIVER	the driver's name without the bits and .sys
 *     TEST_DIR		a directory for its files
 *     HARDWARE_ID	of its device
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
#include "testlwf.h"

#define OWN "10.213.20.2"
#define PEER "10.213.20.1"
#define THREADS 4

static const char hardware_id[] = HARDWARE_ID "\0";
static const GUID class_net = { 0x4d36e972, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };

static int driver_bits;
static SP_DEVINFO_DATA device = { sizeof(device) };
static HDEVINFO set;
static GUID guid;
static WCHAR guid_str[50];
static NET_LUID luid;
static NET_IFINDEX if_index;
static int max_datagram = 1472;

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

/* --- the interface --- */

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

static void set_address(const NET_LUID *luid, const char *address)
{
	MIB_UNICASTIPADDRESS_ROW row;
	double end = seconds() + 10;
	DWORD ret;

	InitializeUnicastIpAddressEntry(&row);
	row.InterfaceLuid = *luid;
	row.Address.Ipv4.sin_family = AF_INET;
	row.Address.Ipv4.sin_addr.s_addr = inet_addr(address);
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

/* installs the driver TEST_DRIVER for a new device */
static void install_adapter(const char *inf)
{
	char dir[MAX_PATH], path[MAX_PATH], from[MAX_PATH], name[200];
	DWORD type, size = sizeof(guid_str);
	BOOL reboot;
	HKEY key;
	FILE *f;

	GetTempPathA(sizeof(dir), dir);
	strcat(dir, TEST_DIR);
	CreateDirectoryA(dir, NULL);
	GetModuleFileNameA(NULL, from, sizeof(from));
	sprintf(strrchr(from, '\\') + 1, TEST_DRIVER "%d.sys", driver_bits);
	snprintf(path, sizeof(path), "%s\\" TEST_DRIVER ".sys", dir);
	CHECK(CopyFileA(from, path, FALSE), "%s to %s", from, path);
	snprintf(path, sizeof(path), "%s\\" TEST_DRIVER ".inf", dir);
	f = fopen(path, "w");
	CHECK(f != NULL, "%s", path);
	if (!f)
		return;
	fputs(inf, f);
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
}

/* while packets are on their way, and unloads the driver */
static void remove_adapter(void)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), service;
	SERVICE_STATUS status;
	SOCKET s = open_socket();
	double end;
	int i;

	for (i = 0; i < 50; i++)
		send(s, "abc", 3, 0);
	CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &device));
	closesocket(s);
	for (end = seconds() + 10; !ConvertInterfaceLuidToIndex(&luid, &if_index) && seconds() < end;)
		Sleep(20);
	CHECK(ConvertInterfaceLuidToIndex(&luid, &if_index));
	SetupDiDestroyDeviceInfoList(set);

	service = OpenServiceA(manager, TEST_DRIVER, SERVICE_ALL_ACCESS);
	CHECK(service != NULL);
	ControlService(service, SERVICE_CONTROL_STOP, &status);
	for (i = 0; i < 200 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED, "%lu", status.dwCurrentState);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
}

static void remove_package(void)
{
	char path[MAX_PATH], name[MAX_PATH], *p;

	GetTempPathA(sizeof(path), path);
	strcat(path, TEST_DIR "\\" TEST_DRIVER ".inf");
	CHECK(!SetupCopyOEMInfA(path, NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, name, sizeof(name), NULL, &p) &&
	      GetLastError() == ERROR_FILE_EXISTS);
	CHECK(SetupUninstallOEMInfA(p, SUOI_FORCEDELETE, NULL), "%s", p);
}

static BOOL change_state(DWORD state)
{
	SP_PROPCHANGE_PARAMS params = { { sizeof(SP_CLASSINSTALL_HEADER), DIF_PROPERTYCHANGE }, state, DICS_FLAG_GLOBAL };

	return SetupDiSetClassInstallParamsA(set, &device, &params.ClassInstallHeader, sizeof(params)) &&
	       SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &device);
}

/* --- what all of them have to pass --- */

static void test_sizes(void)
{
	SOCKET s = open_socket();
	int size, wrong = 0;
	double start = seconds();

	for (size = 0; size <= max_datagram; size++)
		if (!echo(s, size, size))
			wrong++;
	CHECK(!wrong, "%d", wrong);
	printf("     %.0f us for a datagram there and back\n", (seconds() - start) * 1e6 / size);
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
			size = 8 + (i * 97 + j * 61) % (max_datagram - 7);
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

/* returns how many datagrams have come back */
static DWORD run_traffic(void)
{
	HANDLE threads[THREADS];
	DWORD good, total = 0;
	int i;

	for (i = 0; i < THREADS; i++)
		threads[i] = CreateThread(NULL, 0, traffic_thread, (void *)(INT_PTR)(i + 1), 0, NULL);
	for (i = 0; i < THREADS; i++) {
		CHECK(!WaitForSingleObject(threads[i], 60000));
		GetExitCodeThread(threads[i], &good);
		CloseHandle(threads[i]);
		total += good;
	}
	CHECK(total == THREADS * 1600, "%lu", total);
	return total;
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

/* --- a filter above the adapter, which must be one for Ethernet --- */

static HANDLE filter;
static SC_HANDLE filter_service;
static char filter_path[MAX_PATH];

static BOOL call_filter(DWORD code, void *in, DWORD in_size, void *out, DWORD out_size)
{
	DWORD size;

	return DeviceIoControl(filter, code, in, in_size, out, out_size, &size, NULL) && size == out_size;
}

/* drivers of the same group are in the same process */
static BOOL start_filter(const char *group)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	char source[MAX_PATH];

	GetModuleFileNameA(NULL, source, sizeof(source));
	sprintf(strrchr(source, '\\') + 1, TESTLWF_NAME "%d.sys", driver_bits);
	GetTempPathA(sizeof(filter_path), filter_path);
	strcat(filter_path, TESTLWF_NAME ".sys");
	CHECK(CopyFileA(source, filter_path, FALSE), "%s", filter_path);
	filter_service = CreateServiceA(manager, TESTLWF_NAME, TESTLWF_NAME, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
					SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, filter_path, group, NULL, NULL, NULL, NULL);
	CHECK(filter_service != NULL);
	CHECK(StartServiceA(filter_service, 0, NULL));
	filter = CreateFileA("\\\\.\\" TESTLWF_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(filter != INVALID_HANDLE_VALUE);
	CloseServiceHandle(manager);
	return filter != INVALID_HANDLE_VALUE;
}

static void stop_filter(void)
{
	SERVICE_STATUS status;
	int i;

	CloseHandle(filter);
	CHECK(ControlService(filter_service, SERVICE_CONTROL_STOP, &status));
	for (i = 0; i < 200 && QueryServiceStatus(filter_service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED, "%lu", status.dwCurrentState);
	CHECK(DeleteService(filter_service));
	CloseServiceHandle(filter_service);
	CHECK(DeleteFileA(filter_path));
}

/* returns the number of what the filter has above the adapter, or -1 */
static int find_module(struct module_info *info)
{
	static struct module_info modules[MAX_MODULES];
	double end = seconds() + 10;
	int i;

	do {
		CHECK(call_filter(IOCTL_LWF_MODULES, NULL, 0, modules, sizeof(modules)));
		for (i = 0; i < MAX_MODULES; i++) {
			if (!modules[i].running || modules[i].base_index != if_index)
				continue;
			*info = modules[i];
			return i;
		}
		Sleep(20);
	} while (seconds() < end);
	return -1;
}

static void set_rule(ULONG module, BOOL outgoing, ULONG action, USHORT port, UCHAR value)
{
	struct lwf_rule rule = { module, outgoing, action, port, value };

	CHECK(call_filter(IOCTL_LWF_RULE, &rule, sizeof(rule), NULL, 0));
}

/* what comes back for some letters, or nothing */
static const char *ask(SOCKET s)
{
	static char data[100];
	int len;

	send(s, "letters", 7, 0);
	len = recv(s, data, sizeof(data) - 1, 0);
	data[max(len, 0)] = 0;
	return data;
}

static void test_filter(void)
{
	static struct lwf_oid req;
	struct sockaddr_in addr;
	struct module_info before, after;
	MIB_IF_ROW2 row = { .InterfaceLuid = luid };
	int i, number, size = sizeof(addr);
	DWORD timeout = 300;
	const char *text;
	USHORT port;
	SOCKET s;

	for (i = 0; i < 2; i++) {
		if (!start_filter(i ? "NDIS" : NULL))
			return;
		number = find_module(&before);
		CHECK(number >= 0);
		if (number < 0) {
			stop_filter();
			continue;
		}
		CHECK(!GetIfEntry2(&row));
		CHECK(before.media == NdisMedium802_3 && before.physical == NdisPhysicalMedium802_3, "%lu %lu", before.media,
		      before.physical);
		CHECK(before.mac_length == 6 && !memcmp(before.mac, row.PhysicalAddress, 6));
		CHECK(before.mtu == row.Mtu, "%lu %lu", before.mtu, row.Mtu);
		CHECK(before.xmit_speed == row.TransmitLinkSpeed, "%llu %llu", before.xmit_speed, row.TransmitLinkSpeed);

		CHECK(wait_echo(10));
		run_traffic();
		find_module(&after);
		CHECK(after.frames[0] - before.frames[0] >= THREADS * 1600, "%lu", after.frames[0] - before.frames[0]);
		CHECK(after.frames[1] - before.frames[1] >= THREADS * 1600, "%lu", after.frames[1] - before.frames[1]);

		s = open_socket();
		setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
		getsockname(s, (struct sockaddr *)&addr, &size);
		port = ntohs(addr.sin_port);
		text = ask(s);
		CHECK(!strcmp(text, "LETTERS"), "%s", text);
		set_rule(number, TRUE, RULE_CHANGE, port, 'x');
		text = ask(s);
		CHECK(!strcmp(text, "LETTERX"), "%s", text);
		set_rule(number, FALSE, RULE_CHANGE, port, '!');
		text = ask(s);
		CHECK(!strcmp(text, "LETTER!"), "%s", text);
		set_rule(number, TRUE, RULE_PASS, port, 0);
		set_rule(number, FALSE, RULE_DROP, port, 0);
		text = ask(s);
		CHECK(!*text, "%s", text);
		set_rule(number, FALSE, RULE_PASS, port, 0);
		text = ask(s);
		CHECK(!strcmp(text, "LETTERS"), "%s", text);
		closesocket(s);

		memset(&req, 0, sizeof(req));
		req.module = number;
		req.type = NdisRequestQueryInformation;
		req.oid = OID_802_3_CURRENT_ADDRESS;
		req.length = 6;
		CHECK(call_filter(IOCTL_LWF_OID, &req, sizeof(req), &req, sizeof(req)));
		CHECK(!req.status && req.done == 6 && !memcmp(req.data, row.PhysicalAddress, 6), "%lx %lu", req.status, req.done);
		find_module(&after);
		CHECK(!after.bad, "%lu: %s", after.bad, after.bad_text);
		stop_filter();
		CHECK(wait_echo(10));
	}
}
