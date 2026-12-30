// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Drivers that are a protocol for the network adapters below them, and adapters for what is above: testmux.sys has
 * two adapters that send and receive through the one that the test network has, or through another one.  On
 * Windows, a notify object writes what this program writes into the registry.
 *
 *     netmux64.exe bits near far [kind]	bits of the driver, addresses of both ends; 0 or 1, or both of them
 *
 * tests/net/protocol.py is the other end of the network.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <windows.h>
#include <winioctl.h>
#include <ntddndis.h>
#include <setupapi.h>
#include <newdev.h>
#include "wintest.h"
#include "testmux.h"
#include "farend.h"

#define ADAPTERS 2
#define SERVICES "System\\CurrentControlSet\\Services\\"

static const char hardware_id[] = "Root\\LswMux\0";
static const GUID class_net = { 0x4d36e972, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=Net\n"
	"ClassGUID={4D36E972-E325-11CE-BFC1-08002BE10318}\n"
	"Provider=%%Maker%%\n"
	"DriverVer=02/03/2026,1.0.0.%lu\n"
	"\n"
	"[Manufacturer]\n"
	"%%Maker%%=Models,NTx86,NTamd64\n"
	"\n"
	"[Models.NTx86]\n"
	"%%Name%%=Install,Root\\LswMux\n"
	"\n"
	"[Models.NTamd64]\n"
	"%%Name%%=Install,Root\\LswMux\n"
	"\n"
	"[Install]\n"
	"Characteristics=0x21\n"
	"AddReg=Settings\n"
	"CopyFiles=Driver\n"
	"\n"
	"[Settings]\n"
	"HKR,Ndi,Service,,\"testmux\"\n"
	"HKR,Ndi\\Interfaces,UpperRange,,\"ndis5\"\n"
	"HKR,Ndi\\Interfaces,LowerRange,,\"nolower\"\n"
	"\n"
	"[Install.Services]\n"
	"AddService=testmux,2,Service\n"
	"\n"
	"[Service]\n"
	"DisplayName=%%Name%%\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%%12%%\\testmux.sys\n"
	"AddReg=Parameters\n"
	"\n"
	"[Parameters]\n"
	"HKR,Parameters,Mode,0x10001,%lu\n"
	"\n"
	"[SourceDisksNames]\n"
	"1=\"files\"\n"
	"\n"
	"[SourceDisksFiles]\n"
	"testmux.sys=1\n"
	"\n"
	"[DestinationDirs]\n"
	"Driver=12\n"
	"\n"
	"[Driver]\n"
	"testmux.sys,,,2\n"
	"\n"
	"[Strings]\n"
	"Maker=\"LSW\"\n"
	"Name=\"LSW test multiplexer %lu\"\n";

struct adapter {
	SP_DEVINFO_DATA device;
	WCHAR guid[50];
	GUID id;
	NET_LUID luid;			/* while the driver has it */
	char own[20], peer[20];		/* addresses */
	int slot;			/* in the driver */
};

static int driver_bits;
static ULONG mode;
static HDEVINFO set;
static struct adapter adapters[ADAPTERS];
static WCHAR near_guid[50], other_guid[50];

/* --- the driver --- */

static BOOL ioctl(DWORD code, void *buffer, DWORD in, DWORD out)
{
	HANDLE file = CreateFileA("\\\\.\\" TESTMUX_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	DWORD size = 0;
	BOOL ret = file != INVALID_HANDLE_VALUE && DeviceIoControl(file, code, buffer, in, buffer, out, &size, NULL);

	if (ret)
		CHECK(size == out, "%lu", size);
	if (file != INVALID_HANDLE_VALUE)
		CloseHandle(file);
	return ret;
}

static struct mux_state *get_state(void)
{
	static struct mux_state state;

	memset(&state, 0, sizeof(state));
	CHECK(ioctl(IOCTL_MUX_STATE, &state, 0, sizeof(state)));
	return &state;
}

/* what the driver knows of an adapter */
static struct upper_info *find_info(struct adapter *a)
{
	struct mux_state *state = get_state();
	int i;

	for (i = 0; i < MAX_UPPER; i++) {
		if (!state->upper[i].used || wcslen(state->upper[i].name) < 38 ||
		    _wcsicmp(state->upper[i].name + wcslen(state->upper[i].name) - 38, a->guid))
			continue;
		a->slot = i;
		return &state->upper[i];
	}
	return NULL;
}

static LONG call(DWORD code, struct adapter *a)
{
	LONG value = a->slot;

	CHECK(ioctl(code, &value, sizeof(value), sizeof(value)));
	return value;
}

/* The adapters of this driver that are above another one.  NULL removes the value. */
static void write_bindings(const WCHAR *lower, struct adapter *a, struct adapter *b)
{
	WCHAR path[200], value[200], *p = value;
	HKEY key;

	swprintf(path, 200, L"System\\CurrentControlSet\\Services\\testmuxp\\Parameters\\Adapters\\%ls", lower);
	CHECK(!RegCreateKeyW(HKEY_LOCAL_MACHINE, path, &key));
	if (a)
		p += swprintf(p, 80, L"\\Device\\%ls", a->guid) + 1;
	if (b)
		p += swprintf(p, 80, L"\\Device\\%ls", b->guid) + 1;
	*p++ = 0;
	if (a || b)
		CHECK(!RegSetValueExW(key, L"UpperBindings", 0, REG_MULTI_SZ, (BYTE *)value, (char *)p - (char *)value));
	else
		RegDeleteValueW(key, L"UpperBindings");
	RegCloseKey(key);
}

/* --- the network --- */

static BOOL is_up(struct adapter *a)
{
	MIB_IF_ROW2 row = { 0 };

	if (ConvertInterfaceGuidToLuid(&a->id, &a->luid))
		return FALSE;
	row.InterfaceLuid = a->luid;
	return !GetIfEntry2(&row) && row.OperStatus == IfOperStatusUp;
}

static BOOL wait_up(struct adapter *a)
{
	double end = seconds() + 10;

	while (!is_up(a) && seconds() < end)
		Sleep(20);
	return is_up(a);
}

static BOOL wait_down(struct adapter *a)
{
	double end = seconds() + 10;

	while (is_up(a) && seconds() < end)
		Sleep(20);
	return !is_up(a);
}

static void set_address(struct adapter *a)
{
	MIB_UNICASTIPADDRESS_ROW row;
	double end = seconds() + 10;
	DWORD ret;

	InitializeUnicastIpAddressEntry(&row);
	row.InterfaceLuid = a->luid;
	row.Address.Ipv4.sin_family = AF_INET;
	row.Address.Ipv4.sin_addr.s_addr = inet_addr(a->own);
	row.OnLinkPrefixLength = 24;
	row.DadState = IpDadStatePreferred;
	ret = CreateUnicastIpAddressEntry(&row);
	CHECK(!ret || ret == ERROR_OBJECT_ALREADY_EXISTS, "%lu", ret);
	while (GetUnicastIpAddressEntry(&row) && seconds() < end)
		Sleep(20);
	CHECK(!GetUnicastIpAddressEntry(&row));
}

/* the far end answers in upper case */
static BOOL echo(struct adapter *a, int size, double time)
{
	struct sockaddr_in addr = { .sin_family = AF_INET };
	char data[1500], expect[1500];
	double end = seconds() + time;
	DWORD timeout = 200;
	SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
	int i, number = rand(), len = 0;

	addr.sin_addr.s_addr = inet_addr(a->own);
	CHECK(!bind(s, (struct sockaddr *)&addr, sizeof(addr)), "%s", a->own);
	addr.sin_addr.s_addr = inet_addr(a->peer);
	addr.sin_port = htons(7);
	CHECK(!connect(s, (struct sockaddr *)&addr, sizeof(addr)));
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	for (i = 0; i < size; i++) {
		data[i] = 'a' + (number + i) % 26;
		expect[i] = 'A' + (number + i) % 26;
	}
	do {
		if (send(s, data, size, 0) != size)
			Sleep(20);
		else
			len = recv(s, data, sizeof(data), 0);
		if (len == size && !memcmp(data, expect, size))
			break;
		for (i = 0; i < size; i++)
			data[i] = 'a' + (number + i) % 26;
	} while (seconds() < end);
	closesocket(s);
	return len == size && !memcmp(data, expect, size);
}

/* --- the tests --- */

static BOOL change_state(struct adapter *a, DWORD what)
{
	SP_PROPCHANGE_PARAMS params = { { sizeof(params.ClassInstallHeader), DIF_PROPERTYCHANGE }, what, DICS_FLAG_GLOBAL };

	return SetupDiSetClassInstallParamsA(set, &a->device, &params.ClassInstallHeader, sizeof(params)) &&
	       SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &a->device);
}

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

static void stop_service(const char *name, BOOL delete)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	SC_HANDLE service = OpenServiceA(manager, name, SERVICE_ALL_ACCESS);
	SERVICE_STATUS status = { .dwCurrentState = SERVICE_STOPPED };
	int i;

	if (service) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		for (i = 0; i < 200 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
			Sleep(50);
		CHECK(status.dwCurrentState == SERVICE_STOPPED, "%s: %lu", name, status.dwCurrentState);
		if (delete)
			CHECK(DeleteService(service));
		CloseServiceHandle(service);
	}
	CloseServiceHandle(manager);
}

static DWORD service_state(const char *name)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	SC_HANDLE service = OpenServiceA(manager, name, SERVICE_ALL_ACCESS);
	SERVICE_STATUS status = { 0 };

	QueryServiceStatus(service, &status);
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	return status.dwCurrentState;
}

/* The protocol of the driver has a service of its own, with the configuration. */
static void add_protocol_service(void)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), service;

	service = CreateServiceA(manager, TESTMUX_PROTOCOL, TESTMUX_PROTOCOL, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, "system32\\drivers\\testmux.sys", NULL, NULL, NULL,
				 NULL, NULL);
	CHECK(service != NULL);
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
}

static void install_adapter(struct adapter *a, const char *path)
{
	DWORD type, size = sizeof(a->guid);
	BOOL reboot;
	HKEY key;

	a->device.cbSize = sizeof(a->device);
	CHECK(SetupDiCreateDeviceInfoA(set, "NET", &class_net, NULL, NULL, DICD_GENERATE_ID, &a->device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(set, &a->device, SPDRP_HARDWAREID, (const BYTE *)hardware_id,
						sizeof(hardware_id)));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &a->device));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, path, INSTALLFLAG_FORCE, &reboot));
	key = SetupDiOpenDevRegKey(set, &a->device, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
	CHECK(key != INVALID_HANDLE_VALUE);
	CHECK(!RegQueryValueExW(key, L"NetCfgInstanceId", NULL, &type, (BYTE *)a->guid, &size));
	RegCloseKey(key);
	CLSIDFromString(a->guid, &a->id);
}

static void test_install(void)
{
	char dir[MAX_PATH], path[MAX_PATH], from[MAX_PATH];
	struct mux_state *state;
	FILE *f;
	int i;

	remove_leftovers();
	stop_service(TESTMUX_PROTOCOL, TRUE);
	stop_service(TESTMUX_NAME, TRUE);
	GetTempPathA(sizeof(dir), dir);
	strcat(dir, "lswmux");
	CreateDirectoryA(dir, NULL);
	GetModuleFileNameA(NULL, from, sizeof(from));
	sprintf(strrchr(from, '\\') + 1, "testmux%d.sys", driver_bits);
	snprintf(path, sizeof(path), "%s\\testmux.sys", dir);
	CHECK(CopyFileA(from, path, FALSE), "%s to %s", from, path);
	snprintf(path, sizeof(path), "%s\\testmux.inf", dir);
	f = fopen(path, "w");
	CHECK(f != NULL, "%s", path);
	if (!f)
		return;
	fprintf(f, inf, mode, mode, mode);
	fclose(f);

	add_protocol_service();
	set = SetupDiCreateDeviceInfoList(&class_net, NULL);
	CHECK(set != INVALID_HANDLE_VALUE);
	for (i = 0; i < ADAPTERS; i++) {
		sprintf(adapters[i].own, "10.213.%d.2", 21 + i);
		sprintf(adapters[i].peer, "10.213.%d.1", 21 + i);
		install_adapter(&adapters[i], path);
	}
	state = get_state();
	CHECK(state->mode == mode && state->loads == 1, "%lu %lu", state->mode, state->loads);
	CHECK(state->bound, "%lu", state->bound);

	/* the devices are there, but the driver hasn't asked for them */
	Sleep(500);
	for (i = 0; i < ADAPTERS; i++) {
		CHECK(!find_info(&adapters[i]), "%d", i);
		CHECK(!is_up(&adapters[i]), "%d", i);
	}
}

/* The image is loaded once, whichever of the services is started. */
static void test_services(void)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	SC_HANDLE service = OpenServiceA(manager, TESTMUX_PROTOCOL, SERVICE_ALL_ACCESS);

	CHECK(service != NULL);
	CHECK(service_state(TESTMUX_NAME) == SERVICE_RUNNING, "%lu", service_state(TESTMUX_NAME));
	SetLastError(0);
	CHECK(!StartServiceA(service, 0, NULL) && GetLastError() == ERROR_SERVICE_ALREADY_RUNNING);
	CHECK(service_state(TESTMUX_PROTOCOL) == SERVICE_STOPPED, "%lu", service_state(TESTMUX_PROTOCOL));
	CHECK(get_state()->loads == 1);
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
}

static void check_adapter(struct adapter *a, ULONG started)
{
	struct upper_info *info;
	MIB_IF_ROW2 row = { 0 };
	double end = seconds() + 10;

	CHECK(wait_up(a), "%ls", a->guid);
	info = find_info(a);
	CHECK(info != NULL, "%ls", a->guid);
	if (!info)
		return;
	CHECK(info->started == started && info->halted == started - 1, "%lu %lu", info->started, info->halted);
	CHECK(info->context);
	row.InterfaceLuid = a->luid;
	CHECK(!GetIfEntry2(&row));
	CHECK(row.PhysicalAddressLength == 6 && !memcmp(row.PhysicalAddress, info->mac, 6), "%s",
	      format_mac(row.PhysicalAddress));
	CHECK(row.TransmitLinkSpeed == 50000000, "%llu", row.TransmitLinkSpeed);
	if (mode == MODE_NDIS6)
		CHECK(info->index == row.InterfaceIndex, "%lu %lu", info->index, row.InterfaceIndex);
	/* the driver's other protocol sees it as well, and gets back what the driver knows of it */
	while (info && info->opened != 1 && seconds() < end) {
		Sleep(20);
		info = find_info(a);
	}
	CHECK(info && info->opened == 1);
	CHECK(info && info->binding_context);
	set_address(a);
	CHECK(echo(a, 100, 10), "%s", a->own);
	CHECK(echo(a, 1400, 3), "%s", a->own);
	CHECK(echo(a, 1, 3), "%s", a->own);
	info = find_info(a);
	CHECK(info && info->sent >= 3 && info->received >= 3);
}

static void test_bindings(void)
{
	int i;

	write_bindings(near_guid, &adapters[0], &adapters[1]);
	CHECK(ioctl(IOCTL_MUX_READ, NULL, 0, 0));
	for (i = 0; i < ADAPTERS; i++)
		check_adapter(&adapters[i], 1);
}

/* what the driver doesn't know itself goes to the adapter below */
static void test_requests(void)
{
	ULONG value = 0, before;
	struct upper_info *info = find_info(&adapters[0]);
	NDIS_OID oid;
	WCHAR path[80];
	HANDLE file;
	DWORD size = 0;

	swprintf(path, 80, L"\\\\.\\%ls", adapters[0].guid);
	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE);
	oid = OID_GEN_VENDOR_ID;
	before = info ? info->forwarded : 0;
	CHECK(DeviceIoControl(file, IOCTL_NDIS_QUERY_GLOBAL_STATS, &oid, sizeof(oid), &value, sizeof(value), &size, NULL));
	CHECK(size == 4 && value == 0xffffff, "%lu %lx", size, value);
	info = find_info(&adapters[0]);
	CHECK(info && info->forwarded == before);
	oid = OID_GEN_RCV_CRC_ERROR;
	value = 0xcccccccc;
	DeviceIoControl(file, IOCTL_NDIS_QUERY_GLOBAL_STATS, &oid, sizeof(oid), &value, sizeof(value), &size, NULL);
	info = find_info(&adapters[0]);
	CHECK(info && info->forwarded == before + 1, "%lu %lu", info ? info->forwarded : 0, before);
	CloseHandle(file);
}

/* the driver ends one of its adapters, and wants it again */
static void test_instances(void)
{
	struct adapter *a = &adapters[1];
	struct cancel_request cancel = { 1, 1, 1 };
	struct upper_info *info;
	LONG status;

	CHECK(ioctl(IOCTL_MUX_CANCEL, &cancel, 0, sizeof(cancel)));
	CHECK(!cancel.ask && !cancel.cancel, "%lx %lx", cancel.ask, cancel.cancel);
	CHECK(cancel.again == (LONG)0xc0000001, "%lx", cancel.again);

	if (!find_info(a))
		return;
	status = call(IOCTL_MUX_START, a);
	CHECK(status == 0x10003, "%lx", status);	/* NDIS_STATUS_NOT_ACCEPTED: it's there */
	status = call(IOCTL_MUX_HALT, a);
	CHECK(!status, "%lx", status);
	info = find_info(a);
	CHECK(info && info->halted == 1 && info->started == 1);
	CHECK(wait_down(a));
	CHECK(echo(&adapters[0], 100, 3));
	status = call(IOCTL_MUX_START, a);
	CHECK(!status, "%lx", status);
	check_adapter(a, 2);
	CHECK(echo(&adapters[0], 100, 3));
}

static void test_events(void)
{
	double end = seconds() + 5;
	struct upper_info *info = find_info(&adapters[0]);
	LONG status;

	CHECK(info && !info->events);
	status = call(IOCTL_MUX_NOTIFY, &adapters[0]);
	CHECK(!status, "%lx", status);
	while ((info = find_info(&adapters[0])) && !info->events && seconds() < end)
		Sleep(20);
	CHECK(info && info->events == 1, "%lu", info ? info->events : 0);
	info = find_info(&adapters[1]);
	CHECK(info && !info->events);
}

/* one of the adapters gets another one below it, which goes away later */
static void test_move(void)
{
	NET_LUID luid;
	GUID guid;
	struct upper_info *info;
	double end;
	int i;

	i = atoi(tell("add mux1"));
	tell("echo %s mux1x", "10.213.23.1");
	CHECK(!ConvertInterfaceIndexToLuid(i, &luid));
	CHECK(!ConvertInterfaceLuidToGuid(&luid, &guid));
	StringFromGUID2(&guid, other_guid, 50);
	_wcslwr(other_guid);
	Sleep(1000);

	write_bindings(near_guid, &adapters[0], NULL);
	write_bindings(other_guid, &adapters[1], NULL);
	CHECK(ioctl(IOCTL_MUX_READ, NULL, 0, 0));
	strcpy(adapters[1].own, "10.213.23.2");
	strcpy(adapters[1].peer, "10.213.23.1");
	check_adapter(&adapters[1], 1);
	CHECK(echo(&adapters[0], 100, 3));

	tell("remove mux1");
	CHECK(wait_down(&adapters[1]));
	for (end = seconds() + 10; (info = find_info(&adapters[1])) && seconds() < end;)
		Sleep(20);
	CHECK(!info);
	CHECK(echo(&adapters[0], 100, 3));
	write_bindings(other_guid, NULL, NULL);
	write_bindings(near_guid, &adapters[0], &adapters[1]);
	strcpy(adapters[1].own, "10.213.22.2");
	strcpy(adapters[1].peer, "10.213.22.1");
	CHECK(ioctl(IOCTL_MUX_READ, NULL, 0, 0));
	check_adapter(&adapters[1], 1);
}

/* It is halted for the device, and comes back when the driver asks. */
static void test_disable(void)
{
	struct upper_info *info = find_info(&adapters[1]);
	LONG status;

	CHECK(info && !info->halted);
	CHECK(change_state(&adapters[1], DICS_DISABLE));
	CHECK(wait_down(&adapters[1]));
	info = find_info(&adapters[1]);
	CHECK(info && info->halted == 1);
	/* a request that is there before the device is */
	status = call(IOCTL_MUX_START, &adapters[1]);
	CHECK(!status, "%lx", status);
	Sleep(300);
	CHECK(!is_up(&adapters[1]));
	info = find_info(&adapters[1]);
	CHECK(info && info->started == 1);
	CHECK(change_state(&adapters[1], DICS_ENABLE));
	check_adapter(&adapters[1], 2);
	info = find_info(&adapters[1]);
	CHECK(info && !info->enabled);

	/* without one, only NDIS 6 tells the driver that it's back */
	CHECK(change_state(&adapters[1], DICS_DISABLE));
	CHECK(wait_down(&adapters[1]));
	CHECK(change_state(&adapters[1], DICS_ENABLE));
	if (mode == MODE_NDIS5) {
		Sleep(300);
		CHECK(!is_up(&adapters[1]));
		status = call(IOCTL_MUX_START, &adapters[1]);
		CHECK(!status, "%lx", status);
	}
	check_adapter(&adapters[1], 3);
	info = find_info(&adapters[1]);
	CHECK(info && info->enabled == (mode == MODE_NDIS6), "%lu", info ? info->enabled : 0);
}

/* the configuration is there when the driver comes */
static void test_restart(void)
{
	struct mux_state *state = get_state();
	int i;

	CHECK(!state->bad, "%lu: %s", state->bad, state->bad_text);
	for (i = 0; i < ADAPTERS; i++)
		CHECK(change_state(&adapters[i], DICS_DISABLE));
	for (i = 0; i < ADAPTERS; i++)
		CHECK(wait_down(&adapters[i]));
	stop_service(TESTMUX_NAME, FALSE);
	for (i = 0; i < ADAPTERS; i++)
		CHECK(change_state(&adapters[i], DICS_ENABLE));
	for (i = 0; i < ADAPTERS; i++)
		check_adapter(&adapters[i], 1);
	CHECK(get_state()->loads == 1);
}

static void test_remove(void)
{
	char path[MAX_PATH], name[MAX_PATH], *p;
	struct mux_state *state = get_state();
	HANDLE file;
	int i;

	CHECK(!state->bad, "%lu: %s", state->bad, state->bad_text);
	CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &adapters[0].device));
	CHECK(wait_down(&adapters[0]));
	CHECK(echo(&adapters[1], 100, 10));
	CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &adapters[1].device));
	CHECK(wait_down(&adapters[1]));
	SetupDiDestroyDeviceInfoList(set);
	stop_service(TESTMUX_NAME, TRUE);
	stop_service(TESTMUX_PROTOCOL, TRUE);
	file = CreateFileA("\\\\.\\" TESTMUX_NAME, 0, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file == INVALID_HANDLE_VALUE);
	for (i = 0; i < ADAPTERS; i++)
		CHECK(!is_up(&adapters[i]));
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, SERVICES TESTMUX_PROTOCOL);

	GetTempPathA(sizeof(path), path);
	strcat(path, "lswmux\\testmux.inf");
	CHECK(!SetupCopyOEMInfA(path, NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, name, sizeof(name), NULL, &p) &&
	      GetLastError() == ERROR_FILE_EXISTS);
	CHECK(SetupUninstallOEMInfA(p, SUOI_FORCEDELETE, NULL), "%s", p);
}

int main(int argc, char **argv)
{
	static const char *names[MODES] = { "NDIS 5", "NDIS 6" };
	MIB_IF_ROW2 row = { 0 };
	NET_IFINDEX index;
	WSADATA data;
	int only;

	if (argc < 4) {
		printf("run tests/net/protocol.py\n");
		return 77;
	}
	test_name = "netmux";
	driver_bits = atoi(argv[1]);
	near_address = argv[2];
	far_address = argv[3];
	only = argc > 4 ? atoi(argv[4]) : -1;
	WSAStartup(0x202, &data);
	connect_control();
	CHECK(!GetBestInterface(inet_addr(far_address), &index));
	row.InterfaceIndex = index;
	CHECK(!GetIfEntry2(&row));
	StringFromGUID2(&row.InterfaceGuid, near_guid, 50);
	_wcslwr(near_guid);
	tell("echo 10.213.21.1 far");
	tell("echo 10.213.22.1 far");
	for (mode = 0; mode < MODES; mode++) {
		if (only >= 0 && mode != (ULONG)only)
			continue;
		printf("     driver for %s\n", names[mode]);
		RUN(test_install);
		RUN(test_services);
		RUN(test_bindings);
		RUN(test_requests);
		RUN(test_instances);
		RUN(test_events);
		RUN(test_move);
		RUN(test_disable);
		RUN(test_restart);
		RUN(test_remove);
	}
	return finish("netmux");
}
