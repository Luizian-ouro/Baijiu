// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * The network configuration: protocols, services and filter drivers that .inf
 * files describe, and what is bound to what.  testlwf.sys, testpass.sys and
 * testprot.sys are the drivers, and tests/net/protocol.py is the other end of
 * the network.
 *
 *     netconfig64.exe bits near far [test]	bits of the drivers, addresses of both ends
 *
 * The exit code RUN_AGAIN asks for another run with "again" as the test, after all processes have ended.
 */
#define COBJMACROS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <windows.h>
#include <winioctl.h>
#include <ntddndis.h>
#include <setupapi.h>
#include <initguid.h>
#include <netcfgx.h>
#include <netcfgn.h>
#include "wintest.h"
#include "testlwf.h"
#include "testpass.h"
#include "testprot.h"
#include "testnotify.h"
#include "farend.h"

DEFINE_GUID(class_adapter, 0x4d36e972, 0xe325, 0x11ce, 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18);
DEFINE_GUID(class_client, 0x4d36e973, 0xe325, 0x11ce, 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18);
DEFINE_GUID(class_service, 0x4d36e974, 0xe325, 0x11ce, 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18);
DEFINE_GUID(class_protocol, 0x4d36e975, 0xe325, 0x11ce, 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18);

#define RUN_AGAIN 126	/* more than the number of failures can be */

#define NETWORK "System\\CurrentControlSet\\Control\\Network\\"
#define SERVICES "System\\CurrentControlSet\\Services\\"
#define FILTER_GUID "{6fd3ba4e-93c2-4f83-8d6f-5a9a1c2b0a01}"	/* its driver has the same */

static int driver_bits;
static ULONG near_index;
static WCHAR near_guid[50];
static INetCfg *cfg;
static WCHAR filter_inf[MAX_PATH], protocol_inf[MAX_PATH], upper_inf[MAX_PATH], pass_inf[MAX_PATH];	/* in the INF directory */

/* --- what testnotify.dll has to say --- */

static char calls[60000];
static const char *refuse;	/* binding paths to this adapter */

__declspec(dllexport) HRESULT notify_call(const char *text)
{
	if (strlen(calls) + strlen(text) + 2 < sizeof(calls)) {
		strcat(calls, text);
		strcat(calls, "\n");
	}
	if (refuse && !strncmp(text, "Query", 5) && strlen(text) > 38 && !_stricmp(text + strlen(text) - 38, refuse))
		return NETCFG_S_DISABLE_QUERY;
	return S_OK;
}

/* what the driver is told through the callback for ApplyPnpChanges */
static struct reconfig {
	const WCHAR *protocol, *adapter;
	const char *data;
	DWORD size;
	NCPNP_RECONFIG_LAYER layer;
	HRESULT hr;
} *reconfigs;

__declspec(dllexport) void notify_reconfigure(INetCfgPnpReconfigCallback *callback)
{
	struct reconfig *r;

	for (r = reconfigs; r && r->protocol; r++)
		r->hr = INetCfgPnpReconfigCallback_SendPnpReconfig(callback, r->layer, r->protocol, r->adapter,
								   (void *)r->data, r->size);
}

/* where a call with this start is, or NULL; GUIDs can have letters of both kinds */
static const char *find_call(const char *text)
{
	const char *line = calls;
	size_t len = strlen(text);

	while (_strnicmp(line, text, len)) {
		if (!(line = strchr(line, '\n')) || !*++line)
			return NULL;
	}
	return line;
}

#define CHECK_CALL(text) CHECK(find_call(text) != NULL, "%s isn't in\n%s", text, calls)
#define CHECK_NO_CALL(text) CHECK(!find_call(text), "%s is in\n%s", text, calls)

/* --- files --- */

static const char version_text[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=%s\n"
	"ClassGUID={4D36E97%c-E325-11CE-BFC1-08002BE10318}\n"
	"Provider=%%Maker%%\n"
	"DriverVer=02/03/2026,1.2.3.4\n"
	"\n"
	"[Manufacturer]\n"
	"%%Maker%%=Models,NTx86,NTamd64\n"
	"\n"
	"[Models.NTx86]\n"
	"%%Name%%=Install,%s\n"
	"\n"
	"[Models.NTamd64]\n"
	"%%Name%%=Install,%s\n"
	"\n"
	"[Strings]\n"
	"Maker=\"LSW\"\n"
	"Name=\"LSW test %s\"\n"
	"Help=\"A %s for tests/win/netconfig.c.\"\n"
	"\n";

static const char files_text[] =
	"[SourceDisksNames]\n"
	"1=\"files\"\n"
	"\n"
	"[SourceDisksFiles]\n"
	"%s=1\n"
	"testnotify.dll=1\n"
	"\n"
	"[DestinationDirs]\n"
	"Driver=12\n"
	"Notify=11\n"
	"\n"
	"[Driver]\n"
	"%s,,,2\n"
	"\n"
	"[Notify]\n"
	"testnotify.dll,,,2\n"
	"\n"
	"[Install.Services]\n"
	"AddService=%s,,Service\n"
	"\n"
	"[Service]\n"
	"DisplayName=%%Name%%\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%%12%%\\%s\n"
	"LoadOrderGroup=NDIS\n"
	"AddReg=Parameters\n"
	"\n"
	"[Parameters]\n"
	"HKR,Parameters,TestNumber,0x10001,4711\n"
	"\n"
	"[Install.Remove]\n"
	"DelReg=Leave\n"
	"\n"
	"[Leave]\n"
	"HKLM,Software\\LSW test,%s\n"
	"\n"
	"[Install.Remove.Services]\n"
	"DelService=%s,0x200\n"
	"\n";

static const char filter_text[] =
	"[Install]\n"
	"AddReg=Ndi,Common\n"
	"Characteristics=0x40000\n"
	"NetCfgInstanceId=\"" FILTER_GUID "\"\n"
	"CopyFiles=Driver\n"
	"\n"
	"[Common]\n"
	"HKLM,Software\\LSW test,testlwf,,installed\n"
	"\n"
	"[Ndi]\n"
	"HKR,Ndi,Service,,\"testlwf\"\n"
	"HKR,Ndi,CoServices,0x10000,\"testlwf\"\n"
	"HKR,Ndi,HelpText,,%Help%\n"
	"HKR,Ndi,FilterClass,,compression\n"
	"HKR,Ndi,FilterType,0x10001,2\n"
	"HKR,Ndi\\Interfaces,UpperRange,,\"noupper\"\n"
	"HKR,Ndi\\Interfaces,LowerRange,,\"nolower\"\n"
	"HKR,Ndi\\Interfaces,FilterMediaTypes,,\"ethernet, wlan\"\n";

static const char protocol_text[] =
	"[Install]\n"
	"AddReg=Ndi\n"
	"Characteristics=0x80\n"
	"CopyFiles=Driver,Notify\n"
	"\n"
	"[Ndi]\n"
	"HKR,Ndi,ClsID,,\"" TESTNOTIFY_CLSID_TEXT "\"\n"
	"HKR,Ndi,ComponentDll,,testnotify.dll\n"
	"HKR,Ndi,Service,,\"testprot\"\n"
	"HKR,Ndi,HelpText,,%Help%\n"
	"HKR,Ndi\\Interfaces,UpperRange,,\"lsw_test\"\n"
	"HKR,Ndi\\Interfaces,LowerRange,,\"ndis4,ndis5\"\n";

/* A filter as they were before NDIS 6.  On Windows it needs another .inf file for the adapters that it makes. */
static const char pass_text[] =
	"[Install]\n"
	"AddReg=Ndi\n"
	"Characteristics=0x410\n"
	"CopyFiles=Driver\n"
	"\n"
	"[Ndi]\n"
	"HKR,Ndi,Service,,\"testpass\"\n"
	"HKR,Ndi,HelpText,,%Help%\n"
	"HKR,Ndi,FilterClass,,failover\n"
	"HKR,Ndi,FilterDeviceInfId,,\"LSW_TESTPASSM\"\n"
	"HKR,Ndi\\Interfaces,UpperRange,,\"noupper\"\n"
	"HKR,Ndi\\Interfaces,LowerRange,,\"nolower\"\n"
	"HKR,Ndi\\Interfaces,FilterMediaTypes,,\"ethernet, tokenring, fddi, wan\"\n";

/* has no driver, and needs the protocol */
static const char upper_text[] =
	"[Install]\n"
	"AddReg=Ndi\n"
	"CopyFiles=\n"
	"Characteristics=0x18\n"
	"\n"
	"[Ndi]\n"
	"HKR,Ndi,HelpText,,%Help%\n"
	"HKR,Ndi\\Interfaces,UpperRange,,\"noupper\"\n"
	"HKR,Ndi\\Interfaces,LowerRange,,\"other,lsw_test\"\n";

static void copy_file(const char *dir, const char *name, const char *source)
{
	char from[MAX_PATH], to[MAX_PATH];

	GetModuleFileNameA(NULL, from, sizeof(from));
	strcpy(strrchr(from, '\\') + 1, source);
	snprintf(to, sizeof(to), "%s\\%s", dir, name);
	CHECK(CopyFileA(from, to, FALSE), "%s to %s", from, to);
}

/* Makes the package for a component, and Windows takes it over. */
static void add_package(const char *class, char number, const char *id, const char *kind, const char *driver,
			const char *text, WCHAR *inf)
{
	char dir[MAX_PATH], path[MAX_PATH], source[MAX_PATH], file[40];
	FILE *f;

	GetTempPathA(sizeof(dir), dir);
	strcat(dir, "lswnetcfg");
	CreateDirectoryA(dir, NULL);
	sprintf(path, "%s\\%s.inf", dir, id);
	f = fopen(path, "w");
	CHECK(f != NULL, "%s", path);
	if (!f)
		return;
	fprintf(f, version_text, class, number, id, id, kind, kind);
	if (driver) {
		sprintf(file, "%s.sys", driver);
		sprintf(source, "%s%d.sys", driver, driver_bits);
		copy_file(dir, file, source);
		sprintf(source, "testnotify%d.dll", (int)sizeof(void *) * 8);
		copy_file(dir, "testnotify.dll", source);
		fprintf(f, files_text, file, file, driver, file, driver, driver);
	}
	fputs(text, f);
	fclose(f);
	MultiByteToWideChar(CP_ACP, 0, path, -1, inf, MAX_PATH);
	CHECK(SetupCopyOEMInfW(inf, NULL, SPOST_PATH, 0, inf, MAX_PATH, NULL, NULL));
	DeleteFileA(path);
}

static void remove_package(const WCHAR *inf)
{
	CHECK(SetupUninstallOEMInfW(wcsrchr(inf, '\\') + 1, SUOI_FORCEDELETE, NULL), "%ls", inf);
}

/* --- the configuration --- */

static INetCfg *create_config(void)
{
	INetCfg *ret = NULL;
	HRESULT hr = CoCreateInstance(&CLSID_CNetCfg, NULL, CLSCTX_INPROC_SERVER, &IID_INetCfg, (void **)&ret);

	CHECK(hr == S_OK, "%lx", hr);
	return ret;
}

static INetCfgLock *get_lock(INetCfg *config)
{
	INetCfgLock *lock = NULL;

	CHECK(INetCfg_QueryInterface(config, &IID_INetCfgLock, (void **)&lock) == S_OK);
	return lock;
}

static void open_config(void)
{
	INetCfgLock *lock;
	HRESULT hr;

	cfg = create_config();
	lock = get_lock(cfg);
	hr = INetCfgLock_AcquireWriteLock(lock, 5000, L"netconfig", NULL);
	CHECK(hr == S_OK, "%lx", hr);
	INetCfgLock_Release(lock);
	hr = INetCfg_Initialize(cfg, NULL);
	CHECK(hr == S_OK, "%lx", hr);
}

static void close_config(void)
{
	INetCfgLock *lock = get_lock(cfg);
	HRESULT hr;
	ULONG ref;

	hr = INetCfg_Uninitialize(cfg);
	CHECK(hr == S_OK, "%lx", hr);
	hr = INetCfgLock_ReleaseWriteLock(lock);
	CHECK(hr == S_OK, "%lx", hr);
	INetCfgLock_Release(lock);
	ref = INetCfg_Release(cfg);
	CHECK(!ref, "%lu", ref);
	cfg = NULL;
}

static void apply(void)
{
	HRESULT hr = INetCfg_Apply(cfg);

	CHECK(hr == S_OK, "%lx", hr);
}

static INetCfgComponent *find(const WCHAR *id)
{
	INetCfgComponent *ret = NULL;
	HRESULT hr = INetCfg_FindComponent(cfg, id, &ret);

	CHECK(hr == (ret ? S_OK : S_FALSE), "%lx", hr);
	return ret;
}

/* what the system calls the interface of this end */
static INetCfgComponent *find_adapter(const WCHAR *guid)
{
	IEnumNetCfgComponent *adapters;
	INetCfgComponent *ret = NULL;
	WCHAR *name;
	BOOL same;
	HRESULT hr;

	hr = INetCfg_EnumComponents(cfg, &class_adapter, &adapters);
	CHECK(hr == S_OK, "%lx", hr);
	while (IEnumNetCfgComponent_Next(adapters, 1, &ret, NULL) == S_OK) {
		CHECK(INetCfgComponent_GetBindName(ret, &name) == S_OK);
		same = !_wcsicmp(name, guid);
		CoTaskMemFree(name);
		if (same)
			break;
		INetCfgComponent_Release(ret);
		ret = NULL;
	}
	IEnumNetCfgComponent_Release(adapters);
	return ret;
}

static HRESULT install(const GUID *class, const WCHAR *id, OBO_TOKEN *token, INetCfgComponent **ret)
{
	OBO_TOKEN user = { OBO_USER };
	INetCfgClassSetup *setup;
	HRESULT hr;

	hr = INetCfg_QueryNetCfgClass(cfg, class, &IID_INetCfgClassSetup, (void **)&setup);
	CHECK(hr == S_OK, "%lx", hr);
	hr = INetCfgClassSetup_Install(setup, id, token ? token : &user, 0, 0, NULL, NULL, ret);
	INetCfgClassSetup_Release(setup);
	return hr;
}

static HRESULT deinstall(const GUID *class, const WCHAR *id, OBO_TOKEN *token, WCHAR **left)
{
	OBO_TOKEN user = { OBO_USER };
	INetCfgComponent *component = find(id);
	INetCfgClassSetup *setup;
	HRESULT hr;

	CHECK(component != NULL, "%ls", id);
	if (!component)
		return E_FAIL;
	hr = INetCfg_QueryNetCfgClass(cfg, class, &IID_INetCfgClassSetup, (void **)&setup);
	CHECK(hr == S_OK, "%lx", hr);
	hr = INetCfgClassSetup_DeInstall(setup, component, token ? token : &user, left);
	INetCfgClassSetup_Release(setup);
	INetCfgComponent_Release(component);
	return hr;
}

static INetCfgComponentBindings *get_bindings(const WCHAR *id)
{
	INetCfgComponentBindings *ret = NULL;
	INetCfgComponent *component = find(id);

	CHECK(component != NULL, "%ls", id);
	if (!component)
		return NULL;
	CHECK(INetCfgComponent_QueryInterface(component, &IID_INetCfgComponentBindings, (void **)&ret) == S_OK);
	INetCfgComponent_Release(component);
	return ret;
}

/* the path from a component to this end's adapter with a number of components */
static INetCfgBindingPath *find_path(const WCHAR *id, ULONG depth)
{
	INetCfgComponentBindings *bindings = get_bindings(id);
	INetCfgBindingPath *ret = NULL;
	IEnumNetCfgBindingPath *paths;
	WCHAR *token;
	ULONG count;
	BOOL same;
	HRESULT hr;

	if (!bindings)
		return NULL;
	hr = INetCfgComponentBindings_EnumBindingPaths(bindings, EBP_BELOW, &paths);
	CHECK(hr == S_OK, "%lx", hr);
	while (IEnumNetCfgBindingPath_Next(paths, 1, &ret, NULL) == S_OK) {
		CHECK(INetCfgBindingPath_GetPathToken(ret, &token) == S_OK);
		CHECK(INetCfgBindingPath_GetDepth(ret, &count) == S_OK);
		same = count == depth && wcslen(token) > 38 && !_wcsicmp(token + wcslen(token) - 38, near_guid);
		CoTaskMemFree(token);
		if (same)
			break;
		INetCfgBindingPath_Release(ret);
		ret = NULL;
	}
	IEnumNetCfgBindingPath_Release(paths);
	INetCfgComponentBindings_Release(bindings);
	return ret;
}

static void enable_path(const WCHAR *id, ULONG depth, BOOL enable)
{
	INetCfgBindingPath *path;
	HRESULT hr;

	path = find_path(id, depth);
	CHECK(path != NULL, "%ls", id);
	if (!path)
		return;
	hr = INetCfgBindingPath_IsEnabled(path);
	CHECK(hr == (enable ? S_FALSE : S_OK), "%lx", hr);
	hr = INetCfgBindingPath_Enable(path, enable);
	CHECK(hr == S_OK, "%lx", hr);
	hr = INetCfgBindingPath_IsEnabled(path);
	CHECK(hr == (enable ? S_OK : S_FALSE), "%lx", hr);
	INetCfgBindingPath_Release(path);
}

/* --- what is left of it --- */

static BOOL key_exists(const char *path)
{
	HKEY key;

	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &key))
		return FALSE;
	RegCloseKey(key);
	return TRUE;
}

/* the state of a service, or 0 */
static DWORD get_state(const char *name)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT), service;
	SERVICE_STATUS status = { 0 };

	if ((service = OpenServiceA(manager, name, SERVICE_QUERY_STATUS))) {
		QueryServiceStatus(service, &status);
		CloseServiceHandle(service);
	}
	CloseServiceHandle(manager);
	return status.dwCurrentState;
}

/* whether one of the strings of a value has the text in it */
static BOOL has_string(const char *path, const char *name, const WCHAR *text)
{
	static WCHAR data[20000];
	DWORD size = sizeof(data);
	WCHAR value[40], subkey[300], *ptr;

	swprintf(subkey, 300, L"%hs", path);
	swprintf(value, 40, L"%hs", name);
	if (RegGetValueW(HKEY_LOCAL_MACHINE, subkey, value, RRF_RT_REG_MULTI_SZ, NULL, data, &size))
		return FALSE;
	for (ptr = data; *ptr; ptr += wcslen(ptr) + 1) {
		_wcslwr(ptr);
		if (wcsstr(ptr, text))
			return TRUE;
	}
	return FALSE;
}

/* --- the drivers --- */

static HANDLE open_driver(const char *name)
{
	char path[40];
	HANDLE ret;

	sprintf(path, "\\\\.\\%s", name);
	ret = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(ret != INVALID_HANDLE_VALUE, "%s", name);
	return ret;
}

static int find_module(ULONG index)
{
	static struct module_info modules[MAX_MODULES];
	HANDLE device = open_driver("testlwf");
	int i, ret = -1;
	DWORD size;

	CHECK(DeviceIoControl(device, IOCTL_LWF_MODULES, NULL, 0, modules, sizeof(modules), &size, NULL));
	for (i = 0; i < MAX_MODULES; i++)
		if (modules[i].running && modules[i].base_index == index)
			ret = i;
	CloseHandle(device);
	return ret;
}

static BOOL is_bound(ULONG index)
{
	static struct binding_info bindings[MAX_BINDINGS];
	HANDLE device = open_driver("testprot");
	BOOL ret = FALSE;
	DWORD size;
	int i;

	CHECK(DeviceIoControl(device, IOCTL_PROT_BINDINGS, NULL, 0, bindings, sizeof(bindings), &size, NULL));
	for (i = 0; i < MAX_BINDINGS; i++)
		if (bindings[i].used && bindings[i].open && bindings[i].protocol == PROT_NDIS6 && bindings[i].index == index)
			ret = TRUE;
	CloseHandle(device);
	return ret;
}

/* NDIS does it a little later */
static BOOL wait_module(ULONG index, BOOL there)
{
	int i;

	for (i = 0; i < 100 && (find_module(index) >= 0) != there; i++)
		Sleep(50);
	return i < 100;
}

static BOOL wait_bound(ULONG index, BOOL there)
{
	int i;

	for (i = 0; i < 100 && is_bound(index) != there; i++)
		Sleep(50);
	return i < 100;
}

/* what the other end answers to a word, which it does in capital letters */
static const char *ask(const char *text)
{
	static char buffer[100];
	struct sockaddr_in addr = { AF_INET, htons(7) };
	SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
	DWORD timeout = 3000;
	int ret;

	addr.sin_addr.s_addr = inet_addr(far_address);
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	sendto(s, text, strlen(text), 0, (struct sockaddr *)&addr, sizeof(addr));
	ret = recv(s, buffer, sizeof(buffer) - 1, 0);
	closesocket(s);
	if (ret < 0)
		return "nothing";
	buffer[ret] = 0;
	return buffer;
}

/* whether the filter driver changes what programs send to port 7 */
static void check_filter(BOOL expected)
{
	struct lwf_rule rule = { 0, TRUE, RULE_CHANGE, 7, 'q' };
	HANDLE device = open_driver("testlwf");
	const char *text;
	DWORD size;
	int module;

	CHECK(wait_module(near_index, expected));
	if ((module = find_module(near_index)) >= 0) {
		rule.module = module;
		CHECK(DeviceIoControl(device, IOCTL_LWF_RULE, &rule, sizeof(rule), NULL, 0, &size, NULL));
	}
	text = ask("filtered");
	CHECK(!strcmp(text, expected ? "FILTEREQ" : "FILTERED"), "%s", text);
	if (module >= 0) {
		rule.action = RULE_PASS;
		CHECK(DeviceIoControl(device, IOCTL_LWF_RULE, &rule, sizeof(rule), NULL, 0, &size, NULL));
	}
	CloseHandle(device);
}

/* --- the tests --- */

static void test_objects(void)
{
	INetCfg *config = create_config(), *other;
	INetCfgLock *lock = get_lock(config), *other_lock;
	INetCfgComponentBindings *bindings;
	IEnumNetCfgComponent *components, *copy;
	INetCfgComponent *component, *all[50];
	INetCfgClassSetup *setup;
	INetCfgClass *class;
	WCHAR *text;
	DWORD flags;
	ULONG count, i;
	HRESULT hr;
	GUID guid;

	CHECK(INetCfg_Uninitialize(config) == NETCFG_E_NOT_INITIALIZED);
	CHECK(INetCfg_Apply(config) == NETCFG_E_NOT_INITIALIZED);
	CHECK(INetCfg_FindComponent(config, L"ms_tcpip", &component) == NETCFG_E_NOT_INITIALIZED && !component);
	CHECK(INetCfg_EnumComponents(config, &class_protocol, &components) == NETCFG_E_NOT_INITIALIZED && !components);
	CHECK(INetCfg_QueryNetCfgClass(config, &class_protocol, &IID_INetCfgClass, (void **)&class) == NETCFG_E_NOT_INITIALIZED && !class);

	/* only one can change it */
	hr = INetCfgLock_IsWriteLocked(lock, &text);
	CHECK(hr == S_FALSE && !text, "%lx", hr);
	hr = INetCfgLock_AcquireWriteLock(lock, 0, L"the first one", &text);
	CHECK(hr == S_OK && !text, "%lx", hr);
	other = create_config();
	other_lock = get_lock(other);
	hr = INetCfgLock_IsWriteLocked(other_lock, &text);
	CHECK(hr == S_OK && text && !wcscmp(text, L"the first one"), "%lx, %ls", hr, text);
	CoTaskMemFree(text);
	hr = INetCfgLock_AcquireWriteLock(other_lock, 100, L"the second one", &text);
	CHECK(hr == S_FALSE && text && !wcscmp(text, L"the first one"), "%lx, %ls", hr, text);
	CoTaskMemFree(text);
	/* the other one can look at it */
	hr = INetCfg_Initialize(other, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(INetCfg_Initialize(other, NULL) == NETCFG_E_ALREADY_INITIALIZED);
	hr = INetCfg_Apply(other);
	CHECK(hr == NETCFG_E_NO_WRITE_LOCK, "%lx", hr);
	hr = INetCfg_FindComponent(other, L"MS_TcpIp", NULL);
	CHECK(hr == S_OK, "%lx", hr);
	INetCfg_Uninitialize(other);
	INetCfgLock_ReleaseWriteLock(lock);
	hr = INetCfgLock_AcquireWriteLock(other_lock, 100, L"the second one", &text);
	CHECK(hr == S_OK && !text, "%lx", hr);
	INetCfgLock_ReleaseWriteLock(other_lock);
	INetCfgLock_Release(other_lock);
	CHECK(!INetCfg_Release(other));

	/* what is always there */
	hr = INetCfg_Initialize(config, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(INetCfg_EnumComponents(config, &CLSID_CNetCfg, &components) == E_INVALIDARG);
	CHECK(INetCfg_EnumComponents(config, &class_protocol, &components) == S_OK);
	hr = IEnumNetCfgComponent_Next(components, 50, all, &count);
	CHECK(hr == S_FALSE && count >= 2 && count < 50, "%lx, %lu", hr, count);
	for (i = 0; i < count; i++)
		INetCfgComponent_Release(all[i]);
	CHECK(IEnumNetCfgComponent_Reset(components) == S_OK);
	CHECK(IEnumNetCfgComponent_Skip(components, count - 1) == S_OK);
	CHECK(IEnumNetCfgComponent_Clone(components, &copy) == S_OK);
	CHECK(IEnumNetCfgComponent_Next(copy, 1, &component, NULL) == S_OK && component == all[count - 1]);
	INetCfgComponent_Release(component);
	CHECK(IEnumNetCfgComponent_Next(copy, 1, &component, NULL) == S_FALSE);
	CHECK(IEnumNetCfgComponent_Skip(components, 2) == S_FALSE);
	IEnumNetCfgComponent_Release(copy);
	IEnumNetCfgComponent_Release(components);

	CHECK(INetCfg_QueryNetCfgClass(config, &class_client, &IID_INetCfgClass, (void **)&class) == S_OK);
	CHECK(INetCfgClass_FindComponent(class, L"ms_tcpip", &component) == S_FALSE && !component);
	CHECK(INetCfgClass_FindComponent(class, L"ms_msclient", &component) == S_OK);
	CHECK(INetCfgComponent_GetClassGuid(component, &guid) == S_OK && IsEqualGUID(&guid, &class_client));
	INetCfgComponent_Release(component);
	CHECK(INetCfgClass_QueryInterface(class, &IID_INetCfgClassSetup, (void **)&setup) == S_OK);
	{
		OBO_TOKEN token = { OBO_USER };

		hr = INetCfgClassSetup_Install(setup, L"ms_msclient", &token, 0, 0, NULL, NULL, NULL);
		CHECK(hr == NETCFG_E_NO_WRITE_LOCK, "%lx", hr);
	}
	INetCfgClassSetup_Release(setup);
	INetCfgClass_Release(class);

	hr = INetCfg_FindComponent(config, L"ms_tcpip", &component);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(INetCfgComponent_GetId(component, &text) == S_OK && !wcscmp(text, L"ms_tcpip"), "%ls", text);
	CoTaskMemFree(text);
	CHECK(INetCfgComponent_GetDisplayName(component, &text) == S_OK && !wcscmp(text, L"Internet Protocol Version 4 (TCP/IPv4)"),
	      "%ls", text);
	CoTaskMemFree(text);
	CHECK(INetCfgComponent_GetBindName(component, &text) == S_OK && !_wcsicmp(text, L"Tcpip"), "%ls", text);
	CoTaskMemFree(text);
	CHECK(INetCfgComponent_GetCharacteristics(component, &flags) == S_OK && flags == (NCF_HAS_UI | NCF_NOT_USER_REMOVABLE),
	      "%lx", flags);
	CHECK(INetCfgComponent_SetDisplayName(component, L"x") == E_NOTIMPL);
	CHECK(INetCfgComponent_GetPnpDevNodeId(component, &text) == E_NOTIMPL);
	CHECK(INetCfgComponent_QueryInterface(component, &IID_INetCfgComponentBindings, (void **)&bindings) == S_OK);
	CHECK(INetCfgComponentBindings_SupportsBindingInterface(bindings, NCF_LOWER, L"ndis5") == S_OK);
	CHECK(INetCfgComponentBindings_SupportsBindingInterface(bindings, NCF_UPPER, L"ndis5") == S_FALSE);
	CHECK(INetCfgComponentBindings_SupportsBindingInterface(bindings, NCF_UPPER, L"tdi") == S_OK);
	INetCfgComponentBindings_Release(bindings);
	INetCfg_Uninitialize(config);
	/* it knows nothing any more */
	CHECK(INetCfgComponent_GetId(component, &text) == S_OK && !wcscmp(text, L"ms_tcpip"));
	CoTaskMemFree(text);
	INetCfgComponent_Release(component);
	INetCfgLock_Release(lock);
	CHECK(!INetCfg_Release(config));
}

static void test_adapters(void)
{
	INetCfgComponent *component;
	WCHAR guid[50], *text;
	NET_LUID luid;
	ULONG index, status;
	char name[20];
	GUID id;
	int i;

	open_config();
	component = find_adapter(near_guid);
	CHECK(component != NULL, "%ls", near_guid);
	if (component) {
		CHECK(INetCfgComponent_GetInstanceGuid(component, &id) == S_OK);
		StringFromGUID2(&id, guid, 50);
		CHECK(!_wcsicmp(guid, near_guid), "%ls", guid);
		CHECK(INetCfgComponent_GetClassGuid(component, &id) == S_OK && IsEqualGUID(&id, &class_adapter));
		CHECK(INetCfgComponent_GetDisplayName(component, &text) == S_OK && *text);
		CoTaskMemFree(text);
		CHECK(INetCfgComponent_GetDeviceStatus(component, &status) == S_OK && !status, "%lu", status);
		INetCfgComponent_Release(component);
	}
	close_config();

	/* one that comes and goes */
	sprintf(name, "cfg%lu", GetTickCount() % 1000);
	index = atoi(tell("add %s", name));
	CHECK(!ConvertInterfaceIndexToLuid(index, &luid) && !ConvertInterfaceLuidToGuid(&luid, &id));
	StringFromGUID2(&id, guid, 50);
	for (i = 0, component = NULL; i < 100 && !component; i++) {
		open_config();
		if ((component = find_adapter(guid)))
			INetCfgComponent_Release(component);
		close_config();
		Sleep(50);
	}
	CHECK(component != NULL, "%ls", guid);
	tell("remove %s", name);
}

static BOOL wait_interface(const GUID *id, BOOL there)
{
	NET_LUID luid;
	int i;

	for (i = 0; i < 100; i++) {
		if ((ConvertInterfaceGuidToLuid(id, &luid) == NO_ERROR) == there)
			return TRUE;
		Sleep(50);
	}
	return FALSE;
}

/* the interface of a driver whose process has just gone: what the installation of the adapter left has to stay */
static void test_leftover(void)
{
	static const GUID id = { 0x4c535754, 0x1234, 0x4321, { 0x80, 1, 2, 3, 4, 5, 6, 7 } };
	static const WCHAR network[] = L"System\\CurrentControlSet\\Control\\Network\\{4D36E972-E325-11CE-BFC1-08002BE10318}";
	WCHAR guid[50], path[200], name[20] = L"";
	DWORD size = sizeof(name);

	StringFromGUID2(&id, guid, 50);
	swprintf(path, 200, L"%ls\\%ls", network, guid);
	wcscat(path, L"\\Connection");
	CHECK(!RegSetKeyValueW(HKEY_LOCAL_MACHINE, path, L"Name", REG_SZ, L"lsw test", 18));
	CHECK(atoi(tell("add lsw97 LSW:%ls:6:0:0:other:test", guid)));
	CHECK(wait_interface(&id, TRUE));
	Sleep(500);
	CHECK(!RegGetValueW(HKEY_LOCAL_MACHINE, path, L"Name", RRF_RT_REG_SZ, NULL, name, &size) && !wcscmp(name, L"lsw test"),
	      "%ls", name);
	tell("remove lsw97");
	CHECK(wait_interface(&id, FALSE));
	Sleep(500);
	size = sizeof(name);
	CHECK(!RegGetValueW(HKEY_LOCAL_MACHINE, path, L"Name", RRF_RT_REG_SZ, NULL, name, &size) && !wcscmp(name, L"lsw test"),
	      "%ls", name);
	swprintf(path, 200, L"%ls\\%ls", network, guid);
	RegDeleteTreeW(HKEY_LOCAL_MACHINE, path);
}

static void test_missing(void)
{
	INetCfgComponent *component = (void *)1;
	HRESULT hr;

	open_config();
	hr = install(&class_service, L"LSW_NOT_THERE", NULL, &component);
	CHECK(hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || hr == SPAPI_E_NO_DRIVER_SELECTED, "%lx", hr);
	CHECK(!component);
	/* the class matters */
	hr = install(&class_protocol, L"LSW_TESTLWF", NULL, &component);
	CHECK(FAILED(hr) && !component, "%lx", hr);
	CHECK(!find(L"LSW_NOT_THERE"));
	close_config();
}

/* a filter driver */
static void test_filter(void)
{
	static const char key[] = NETWORK "{4D36E974-E325-11CE-BFC1-08002BE10318}\\" FILTER_GUID;
	INetCfgComponentBindings *bindings;
	INetCfgComponent *component, *adapter;
	INetCfgBindingPath *path;
	WCHAR *text;
	DWORD flags;
	HRESULT hr;
	GUID guid;
	HKEY param;

	CHECK(!strcmp(ask("before"), "BEFORE"));
	open_config();
	hr = install(&class_service, L"lsw_testlwf", NULL, &component);
	CHECK(hr == S_OK && component, "%lx", hr);
	if (!component) {
		close_config();
		return;
	}
	CHECK(key_exists(key) && key_exists(SERVICES "testlwf"));
	CHECK(get_state("testlwf") == SERVICE_STOPPED, "%lu", get_state("testlwf"));
	CHECK(INetCfgComponent_GetId(component, &text) == S_OK && !_wcsicmp(text, L"LSW_TESTLWF"), "%ls", text);
	CoTaskMemFree(text);
	CHECK(INetCfgComponent_GetDisplayName(component, &text) == S_OK && !wcscmp(text, L"LSW test filter"), "%ls", text);
	CoTaskMemFree(text);
	CHECK(INetCfgComponent_GetHelpText(component, &text) == S_OK && !wcscmp(text, L"A filter for tests/win/netconfig.c."),
	      "%ls", text);
	CoTaskMemFree(text);
	CHECK(INetCfgComponent_GetBindName(component, &text) == S_OK && !wcscmp(text, L"testlwf"), "%ls", text);
	CoTaskMemFree(text);
	CHECK(INetCfgComponent_GetCharacteristics(component, &flags) == S_OK && flags == NCF_LW_FILTER, "%lx", flags);
	CHECK(INetCfgComponent_GetInstanceGuid(component, &guid) == S_OK && guid.Data1 == 0x6fd3ba4e, "%lx", guid.Data1);
	hr = INetCfgComponent_RaisePropertyUi(component, NULL, NCRP_QUERY_PROPERTY_UI, NULL);
	CHECK(hr == S_FALSE, "%lx", hr);
	hr = INetCfgComponent_OpenParamKey(component, &param);
	CHECK(hr == S_OK, "%lx", hr);
	if (hr == S_OK) {
		DWORD value = 0, size = sizeof(value);

		CHECK(!RegQueryValueExA(param, "TestNumber", NULL, NULL, (BYTE *)&value, &size) && value == 4711, "%lu", value);
		RegCloseKey(param);
	}
	CHECK(INetCfgComponent_QueryInterface(component, &IID_INetCfgComponentBindings, (void **)&bindings) == S_OK);
	adapter = find_adapter(near_guid);
	CHECK(INetCfgComponentBindings_IsBindableTo(bindings, adapter) == S_OK);
	CHECK(INetCfgComponentBindings_IsBoundTo(bindings, adapter) == S_OK);
	path = find_path(L"LSW_TESTLWF", 2);
	CHECK(path != NULL);
	if (path) {
		CHECK(INetCfgBindingPath_IsEnabled(path) == S_OK);
		INetCfgBindingPath_Release(path);
	}
	apply();
	CHECK(get_state("testlwf") == SERVICE_RUNNING, "%lu", get_state("testlwf"));
	check_filter(TRUE);
	CHECK(has_string(SERVICES "testlwf\\Linkage", "Bind", near_guid));
	CHECK(!key_exists(SERVICES "testlwf\\Linkage\\Disabled"));

	/* not for this adapter */
	hr = INetCfgComponentBindings_UnbindFrom(bindings, adapter);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(INetCfgComponentBindings_IsBindableTo(bindings, adapter) == S_OK);
	CHECK(INetCfgComponentBindings_IsBoundTo(bindings, adapter) == S_FALSE);
	check_filter(TRUE);	/* not yet */
	apply();
	check_filter(FALSE);
	CHECK(!has_string(SERVICES "testlwf\\Linkage", "Bind", near_guid));
	CHECK(has_string(SERVICES "testlwf\\Linkage\\Disabled", "Bind", near_guid));
	INetCfgComponentBindings_Release(bindings);
	INetCfgComponent_Release(adapter);
	INetCfgComponent_Release(component);
	close_config();

	/* that stays so */
	open_config();
	path = find_path(L"LSW_TESTLWF", 2);
	CHECK(path && INetCfgBindingPath_IsEnabled(path) == S_FALSE);
	if (path)
		INetCfgBindingPath_Release(path);
	enable_path(L"LSW_TESTLWF", 2, TRUE);
	apply();
	check_filter(TRUE);
	enable_path(L"LSW_TESTLWF", 2, FALSE);
	CHECK(INetCfg_Cancel(cfg) == S_OK);
	apply();
	check_filter(TRUE);
	close_config();
}

/* a protocol with a notify object */
static void test_protocol(void)
{
	WCHAR text[200], *name;
	INetCfgComponent *component;
	INetCfgBindingPath *path;
	char expected[200];
	HRESULT hr;

	open_config();
	*calls = 0;
	refuse = NULL;
	hr = install(&class_protocol, L"LSW_TESTPROT", NULL, &component);
	CHECK(hr == S_OK && component, "%lx", hr);
	if (!component) {
		close_config();
		return;
	}
	CHECK(find_call("created") == calls, "%s", calls);
	CHECK_CALL("Initialize LSW_TESTPROT 1\n");
	CHECK_CALL("Install 0\n");
	sprintf(expected, "NotifyBindingPath 11 LSW_TESTPROT->%ls", near_guid);
	CHECK_CALL(expected);
	CHECK_NO_CALL("Apply");
	CHECK_NO_CALL("ReadAnswerFile");
	CHECK_NO_CALL("SysNotifyComponent");	/* not about itself */
	hr = INetCfgComponent_RaisePropertyUi(component, NULL, NCRP_QUERY_PROPERTY_UI, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK_CALL("QueryPropertyUi");
	CHECK(INetCfgComponent_GetBindName(component, &name) == S_OK && !wcscmp(name, L"testprot"), "%ls", name);
	CoTaskMemFree(name);
	INetCfgComponent_Release(component);

	apply();
	CHECK_CALL("ApplyRegistryChanges");
	CHECK_CALL("ApplyPnpChanges callback");
	CHECK(find_call("ApplyRegistryChanges") < find_call("ApplyPnpChanges"));
	CHECK(get_state("testprot") == SERVICE_RUNNING, "%lu", get_state("testprot"));
	CHECK(wait_bound(near_index, TRUE));

	/* the path */
	path = find_path(L"LSW_TESTPROT", 2);
	CHECK(path != NULL);
	if (path) {
		IEnumNetCfgBindingInterface *steps;
		INetCfgBindingInterface *step;
		INetCfgComponent *upper, *lower;
		ULONG count;

		CHECK(INetCfgBindingPath_GetPathToken(path, &name) == S_OK);
		swprintf(text, 200, L"LSW_TESTPROT->%ls", near_guid);
		CHECK(!_wcsicmp(name, text), "%ls", name);
		CoTaskMemFree(name);
		CHECK(INetCfgBindingPath_GetOwner(path, &component) == S_OK);
		CHECK(INetCfgBindingPath_EnumBindingInterfaces(path, &steps) == S_OK);
		CHECK(IEnumNetCfgBindingInterface_Next(steps, 1, &step, &count) == S_OK && count == 1);
		CHECK(INetCfgBindingInterface_GetName(step, &name) == S_OK && !wcscmp(name, L"ndis5"), "%ls", name);
		CoTaskMemFree(name);
		CHECK(INetCfgBindingInterface_GetUpperComponent(step, &upper) == S_OK && upper == component);
		CHECK(INetCfgBindingInterface_GetLowerComponent(step, &lower) == S_OK);
		CHECK(INetCfgComponent_GetBindName(lower, &name) == S_OK && !_wcsicmp(name, near_guid), "%ls", name);
		CoTaskMemFree(name);
		INetCfgComponent_Release(lower);
		INetCfgComponent_Release(upper);
		INetCfgBindingInterface_Release(step);
		CHECK(IEnumNetCfgBindingInterface_Next(steps, 1, &step, &count) == S_FALSE && !count);
		IEnumNetCfgBindingInterface_Release(steps);
		INetCfgComponent_Release(component);
		INetCfgBindingPath_Release(path);
	}

	/* the notify object hears of each change */
	*calls = 0;
	enable_path(L"LSW_TESTPROT", 2, FALSE);
	sprintf(expected, "NotifyBindingPath 20 LSW_TESTPROT->%ls", near_guid);
	CHECK_CALL(expected);
	CHECK(is_bound(near_index));
	apply();
	CHECK(wait_bound(near_index, FALSE));
	CHECK(!strcmp(ask("still there"), "STILL THERE"));
	close_config();
	CHECK_CALL("gone");

	/* also of another program */
	open_config();
	*calls = 0;
	enable_path(L"LSW_TESTPROT", 2, TRUE);
	CHECK_CALL("Initialize LSW_TESTPROT 0\n");
	sprintf(expected, "NotifyBindingPath 10 LSW_TESTPROT->%ls", near_guid);
	CHECK_CALL(expected);
	apply();
	CHECK(wait_bound(near_index, TRUE));
	close_config();
}

static struct driver_state *get_prot_state(void)
{
	static struct driver_state state;
	HANDLE device = open_driver("testprot");
	DWORD size;

	memset(&state, 0, sizeof(state));
	CHECK(DeviceIoControl(device, IOCTL_PROT_STATE, NULL, 0, &state, sizeof(state), &size, NULL));
	CloseHandle(device);
	return &state;
}

static HRESULT send_reconfig(const WCHAR *protocol, const WCHAR *adapter, const char *data, DWORD size)
{
	struct reconfig list[] = { { protocol, adapter, data, size, NCRL_NDIS, 0xdeadbeef }, { NULL } };

	reconfigs = list;
	apply();
	reconfigs = NULL;
	return list[0].hr;
}

/* the notify object has news for the driver */
static void test_reconfigure(void)
{
	static char big[20000];
	INetCfgComponent *component;
	struct driver_state *state;
	WCHAR device[100];
	ULONG count;
	HRESULT hr;

	open_config();
	/* like somebody who changes something in its dialog: until then its notify object isn't needed */
	CHECK(INetCfg_FindComponent(cfg, L"LSW_TESTPROT", &component) == S_OK);
	hr = INetCfgComponent_RaisePropertyUi(component, NULL, NCRP_QUERY_PROPERTY_UI, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	INetCfgComponent_Release(component);
	count = get_prot_state()->reconfigured;
	hr = send_reconfig(L"testprot", near_guid, "settings", 9);
	CHECK(hr == S_OK, "%lx", hr);
	state = get_prot_state();
	/* only for the protocol that has the adapter, but there are three in the driver */
	CHECK(state->reconfigured > count && state->reconfig_index == near_index, "%lu, %lu", state->reconfigured - count,
	      state->reconfig_index);
	CHECK(state->reconfig_size == 9 && !memcmp(state->reconfig_data, "settings", 9), "%lu", state->reconfig_size);

	/* for all adapters, and without data */
	count = state->reconfigured;
	hr = send_reconfig(L"TestProt", NULL, NULL, 0);
	CHECK(hr == S_OK, "%lx", hr);
	state = get_prot_state();
	CHECK(state->reconfigured > count && !state->reconfig_index && !state->reconfig_size, "%lu, %lu",
	      state->reconfig_index, state->reconfig_size);

	/* other ways to write the names, and more data than fits into the buffer of a pipe */
	swprintf(device, 100, L"\\Device\\%ls", near_guid);
	memset(big, 'b', sizeof(big));
	hr = send_reconfig(L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\testprot", device, big, sizeof(big));
	CHECK(hr == S_OK, "%lx", hr);
	state = get_prot_state();
	CHECK(state->reconfig_index == near_index && state->reconfig_size == sizeof(big) && state->reconfig_data[15] == 'b',
	      "%lu, %lu", state->reconfig_index, state->reconfig_size);

	/* the driver doesn't like it */
	hr = send_reconfig(L"testprot", near_guid, "\xff", 1);
	CHECK(FAILED(hr), "%lx", hr);

	/* nobody to tell */
	count = get_prot_state()->reconfigured;
	hr = send_reconfig(L"testnothing", NULL, NULL, 0);
	CHECK(FAILED(hr), "%lx", hr);
	hr = send_reconfig(L"testprot", L"{0c8bf6a1-1111-4222-8333-444455556666}", NULL, 0);
	CHECK(FAILED(hr), "%lx", hr);
	CHECK(get_prot_state()->reconfigured == count);
	close_config();
}

static void tell_prot(DWORD code, ULONG value)
{
	HANDLE device = open_driver("testprot");
	DWORD size;

	CHECK(DeviceIoControl(device, code, &value, sizeof(value), NULL, 0, &size, NULL), "%lx", code);
	CloseHandle(device);
}

static void unbind_prot(ULONG index)
{
	static struct binding_info bindings[MAX_BINDINGS];
	HANDLE device = open_driver("testprot");
	DWORD size;
	ULONG i;

	CHECK(DeviceIoControl(device, IOCTL_PROT_BINDINGS, NULL, 0, bindings, sizeof(bindings), &size, NULL));
	CloseHandle(device);
	for (i = 0; i < MAX_BINDINGS; i++)
		if (bindings[i].used && bindings[i].open && bindings[i].protocol == PROT_NDIS6 && bindings[i].index == index)
			tell_prot(IOCTL_PROT_UNBIND, i);
	CHECK(wait_bound(index, FALSE));
}

/* a driver that needs settings for an adapter is asked again when they can be there */
static void test_refused(void)
{
	ULONG count;
	int i;

	unbind_prot(near_index);
	tell_prot(IOCTL_PROT_REFUSE, TRUE);
	count = get_prot_state()->refused;
	tell_prot(IOCTL_PROT_REBIND, 0);
	for (i = 0; i < 100 && get_prot_state()->refused == count; i++)
		Sleep(50);
	CHECK(get_prot_state()->refused == count + 1, "%lu", get_prot_state()->refused - count);
	open_config();
	apply();
	close_config();
	CHECK(get_prot_state()->refused == count + 2, "%lu", get_prot_state()->refused - count);
	CHECK(!is_bound(near_index));
	tell_prot(IOCTL_PROT_REFUSE, FALSE);
	Sleep(300);
	CHECK(!is_bound(near_index));
	open_config();
	apply();
	/* not only later */
	CHECK(is_bound(near_index));
	close_config();

	/* but not if the driver itself has got rid of it */
	unbind_prot(near_index);
	open_config();
	apply();
	close_config();
	Sleep(300);
	CHECK(!is_bound(near_index));
	tell_prot(IOCTL_PROT_REBIND, 0);
	CHECK(wait_bound(near_index, TRUE));
}

/* --- a filter driver for NDIS 5 --- */

static struct pass_state *get_pass_state(void)
{
	static struct pass_state state;
	HANDLE device = open_driver("testpass");
	DWORD size;

	memset(&state, 0, sizeof(state));
	CHECK(DeviceIoControl(device, IOCTL_PASS_STATE, NULL, 0, &state, sizeof(state), &size, NULL));
	CloseHandle(device);
	return &state;
}

/* what the driver has for the adapter of this end, or another one */
static struct pass_info *find_pass(const WCHAR *guid, int *number)
{
	struct pass_state *state = get_pass_state();
	int i;

	for (i = 0; i < MAX_PASS; i++) {
		struct pass_info *info = &state->adapters[i];

		if (!info->used || wcslen(info->lower) < 38 || _wcsicmp(info->lower + wcslen(info->lower) - 38, guid))
			continue;
		if (number)
			*number = i;
		return info;
	}
	return NULL;
}

static BOOL wait_pass(const WCHAR *guid, BOOL there)
{
	int i;

	for (i = 0; i < 100; i++) {
		struct pass_info *info = find_pass(guid, NULL);

		if (there ? info && info->started : !info)
			return TRUE;
		Sleep(50);
	}
	return FALSE;
}

static void set_pass_rule(ULONG outgoing, ULONG action, USHORT port, UCHAR value)
{
	struct pass_rule rule = { outgoing, action, port, value };
	HANDLE device = open_driver("testpass");
	DWORD size;

	CHECK(DeviceIoControl(device, IOCTL_PASS_RULE, &rule, sizeof(rule), NULL, 0, &size, NULL));
	CloseHandle(device);
}

static LONG ask_pass(int number, ULONG oid, void *data, ULONG length, ULONG *done)
{
	struct pass_oid req = { number, oid, length };
	HANDLE device = open_driver("testpass");
	DWORD size;

	CHECK(DeviceIoControl(device, IOCTL_PASS_OID, &req, sizeof(req), &req, sizeof(req), &size, NULL));
	CloseHandle(device);
	memcpy(data, req.data, length);
	*done = req.done;
	return req.status;
}

/* a frame of the driver itself */
static void send_pass(int number, BOOL up, const UCHAR *to, const UCHAR *from, ULONG length, UCHAR tag)
{
	struct pass_send req = { number, up, length };
	HANDLE device = open_driver("testpass");
	DWORD size;
	ULONG i;

	memcpy(req.data, to, 6);
	memcpy(req.data + 6, from, 6);
	req.data[12] = 0x88;
	req.data[13] = 0xb5;
	req.data[14] = tag;
	for (i = 1; i < length - 14; i++)
		req.data[14 + i] = (UCHAR)(i * 3 + tag);
	CHECK(DeviceIoControl(device, IOCTL_PASS_SEND, &req, sizeof(req), &req, sizeof(req), &size, NULL));
	CHECK(!req.status, "%lx", req.status);
	CloseHandle(device);
}

/* What the protocol wants to have.  Its driver is in another process, so that this doesn't go through filters. */
static void set_filter_above(ULONG filter)
{
	static struct binding_info bindings[MAX_BINDINGS];
	static struct oid_request req;
	HANDLE device = open_driver("testprot");
	DWORD size;
	int i;

	memset(&req, 0, sizeof(req));
	CHECK(DeviceIoControl(device, IOCTL_PROT_BINDINGS, NULL, 0, bindings, sizeof(bindings), &size, NULL));
	for (i = 0; i < MAX_BINDINGS; i++)
		if (bindings[i].used && bindings[i].open && bindings[i].protocol == PROT_NDIS6 && bindings[i].index == near_index)
			break;
	CHECK(i < MAX_BINDINGS);
	req.adapter = i;
	req.set = TRUE;
	req.oid = OID_GEN_CURRENT_PACKET_FILTER;
	req.length = sizeof(filter);
	memcpy(req.data, &filter, sizeof(filter));
	CHECK(DeviceIoControl(device, IOCTL_PROT_OID, &req, sizeof(req), &req, sizeof(req), &size, NULL));
	CHECK(!req.status, "%lx", req.status);
	CloseHandle(device);
}

/* the frames that the protocol has got */
static ULONG count_above(void)
{
	return get_prot_state()->received[PROT_NDIS6];
}

static void check_pass_frames(void)
{
	static const UCHAR other[6] = { 2, 0x4c, 0x53, 0x57, 0x99, 1 };
	struct pass_info *info, before;
	ULONG count, i;
	int number = 0, frames;
	char text[20], *hex;
	UCHAR data[100];

	info = find_pass(near_guid, &number);
	CHECK(info != NULL);
	if (!info)
		return;
	before = *info;

	/* everything goes through it */
	CHECK(!strcmp(ask("filtered"), "FILTERED"));
	info = find_pass(near_guid, NULL);
	CHECK(info->frames[0] > before.frames[0] && info->frames[1] > before.frames[1], "%lu, %lu",
	      info->frames[0] - before.frames[0], info->frames[1] - before.frames[1]);
	set_pass_rule(1, PASS_CHANGE, 7, 'q');
	CHECK(!strcmp(ask("filtered"), "FILTEREQ"));
	set_pass_rule(1, PASS_DROP, 7, 0);
	CHECK(!strcmp(ask("filtered"), "nothing"));
	set_pass_rule(1, PASS_ALL, 7, 0);
	set_pass_rule(0, PASS_CHANGE, 7, 'x');
	CHECK(!strcmp(ask("filtered"), "FILTEREx"));
	set_pass_rule(0, PASS_DROP, 7, 0);
	CHECK(!strcmp(ask("filtered"), "nothing"));
	set_pass_rule(0, PASS_ALL, 7, 0);
	CHECK(!strcmp(ask("filtered"), "FILTERED"));

	/* and to protocols */
	set_filter_above(NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST);
	count = count_above();
	for (i = 0; i < 20; i++)
		tell("send 88b5 %s %lu %lu", format_mac(near_mac), 60 + i * 70, i);
	for (i = 0; i < 100 && count_above() < count + 20; i++)
		Sleep(20);
	CHECK(count_above() == count + 20, "%lu", count_above() - count);
	set_pass_rule(0, PASS_DROP, 7, 0);
	before = *find_pass(near_guid, NULL);
	tell("send 88b5 %s 100 1", format_mac(near_mac));
	for (i = 0; i < 100 && find_pass(near_guid, NULL)->tests[0] == before.tests[0]; i++)
		Sleep(20);
	Sleep(100);
	CHECK(find_pass(near_guid, NULL)->tests[0] == before.tests[0] + 1);
	CHECK(count_above() == count + 20, "%lu", count_above() - count);

	/* packets that it keeps for a while */
	set_pass_rule(0, PASS_KEEP, 7, 0);
	for (i = 0; i < 5; i++)
		tell("send 88b5 %s 200 %lu", format_mac(near_mac), i);
	for (i = 0; i < 100 && find_pass(near_guid, NULL)->kept < before.kept + 5; i++)
		Sleep(20);
	CHECK(find_pass(near_guid, NULL)->kept == before.kept + 5, "%lu", find_pass(near_guid, NULL)->kept - before.kept);
	set_pass_rule(0, PASS_ALL, 7, 0);
	CHECK(count_above() == count + 20, "%lu", count_above() - count);

	/* frames of its own, in both directions */
	for (i = 0; i < 10; i++)
		send_pass(number, TRUE, near_mac, other, 60 + i * 150, i);
	for (i = 0; i < 100 && count_above() < count + 30; i++)
		Sleep(20);
	CHECK(count_above() == count + 30, "%lu", count_above() - count);
	tell("received 88b5");
	for (i = 0; i < 10; i++)
		send_pass(number, FALSE, far_mac, other, 60 + i * 150, i);
	tell("received 88b5");
	frames = atoi(answer);
	CHECK(frames == 10, "%d", frames);
	for (i = 0, hex = strchr(answer, ' '); i < (ULONG)frames && hex; i++, hex = strchr(hex + 1, ' ')) {
		parse_bytes(hex + 1, data, 60);
		CHECK(!memcmp(data, far_mac, 6) && !memcmp(data + 6, other, 6) && data[14] == i &&
		      check_pattern(data + 14, 46), "%lu", i);
		CHECK(strcspn(hex + 1, " ") == (60 + i * 150) * 2, "%lu", i);
	}
	sprintf(text, "%lu", GetTickCount());
	CHECK(!strcmp(ask(text), text));
}

static void check_pass_requests(void)
{
	ULONG value = 0, done;
	struct pass_info before;
	int number = 0;
	UCHAR mac[6];

	before = *find_pass(near_guid, &number);
	/* what is above has said what it wants when all of this was started */
	CHECK(before.requests > 0);
	CHECK(!ask_pass(number, OID_802_3_CURRENT_ADDRESS, mac, 6, &done) && done == 6 && !memcmp(mac, near_mac, 6),
	      "%lu, %s", done, format_mac(mac));
	CHECK(!ask_pass(number, OID_GEN_MAXIMUM_FRAME_SIZE, &value, 4, &done) && done == 4 && value == 1500, "%lu", value);
	CHECK(ask_pass(number, 0xff123456, &value, 4, &done) != 0);
	CHECK(find_pass(near_guid, NULL)->requests == before.requests);
}

static void check_pass_link(void)
{
	struct pass_info before = *find_pass(near_guid, NULL);
	ULONG lost = get_prot_state()->disconnects[PROT_NDIS6], back = get_prot_state()->connects[PROT_NDIS6];
	int i;

	tell("link down");
	for (i = 0; i < 100 && find_pass(near_guid, NULL)->disconnects == before.disconnects; i++)
		Sleep(50);
	CHECK(find_pass(near_guid, NULL)->disconnects > before.disconnects);
	for (i = 0; i < 100 && get_prot_state()->disconnects[PROT_NDIS6] == lost; i++)
		Sleep(50);
	CHECK(get_prot_state()->disconnects[PROT_NDIS6] > lost);
	tell("link up");
	for (i = 0; i < 100 && find_pass(near_guid, NULL)->connects == before.connects; i++)
		Sleep(50);
	CHECK(find_pass(near_guid, NULL)->connects > before.connects);
	for (i = 0; i < 100 && get_prot_state()->connects[PROT_NDIS6] == back; i++)
		Sleep(50);
	CHECK(get_prot_state()->connects[PROT_NDIS6] > back);
	for (i = 0; i < 10 && strcmp(ask("connected"), "CONNECTED"); i++) {}
	CHECK(i < 10);
}

/* a protocol that makes an adapter above each one, and the system thinks that it's a filter */
static void test_old_filter(void)
{
	INetCfgComponentBindings *bindings;
	INetCfgComponent *component, *adapter;
	struct pass_state *state;
	struct pass_info *info;
	WCHAR upper[80], guid[50];
	NET_LUID luid;
	char name[20];
	ULONG index;
	DWORD flags;
	HRESULT hr;
	GUID id;

	open_config();
	hr = install(&class_service, L"LSW_TESTPASS", NULL, &component);
	CHECK(hr == S_OK && component, "%lx", hr);
	if (!component) {
		close_config();
		return;
	}
	CHECK(INetCfgComponent_GetCharacteristics(component, &flags) == S_OK && flags == (NCF_FILTER | NCF_NO_SERVICE), "%lx", flags);
	CHECK(INetCfgComponent_QueryInterface(component, &IID_INetCfgComponentBindings, (void **)&bindings) == S_OK);
	adapter = find_adapter(near_guid);
	CHECK(INetCfgComponentBindings_IsBindableTo(bindings, adapter) == S_OK);
	CHECK(INetCfgComponentBindings_IsBoundTo(bindings, adapter) == S_OK);
	apply();
	CHECK(get_state("testpass") == SERVICE_RUNNING, "%lu", get_state("testpass"));
	CHECK(wait_pass(near_guid, TRUE));
	if (!(info = find_pass(near_guid, NULL))) {
		close_config();
		return;
	}
	CHECK(info->started == 1 && !info->halted, "%lu, %lu", info->started, info->halted);
	CHECK(*info->description);
	CHECK(!wcsncmp(info->upper, L"\\Device\\{", 9) && wcslen(info->upper) == 46 && _wcsicmp(info->upper, info->lower), "%ls",
	      info->upper);
	wcscpy(upper, info->upper);
	/* this one is only for those above */
	wcscpy(guid, upper + 8);
	CHECK(!find_adapter(guid));
	CHECK(IIDFromString(guid, &id) == S_OK && ConvertInterfaceGuidToLuid(&id, &luid));
	CHECK(wait_bound(near_index, TRUE));
	check_pass_frames();
	check_pass_requests();
	check_pass_link();

	/* not for this adapter */
	CHECK(INetCfgComponentBindings_UnbindFrom(bindings, adapter) == S_OK);
	apply();
	CHECK(wait_pass(near_guid, FALSE));
	CHECK(!strcmp(ask("without"), "WITHOUT"));
	CHECK(INetCfgComponentBindings_BindTo(bindings, adapter) == S_OK);
	apply();
	CHECK(wait_pass(near_guid, TRUE));
	info = find_pass(near_guid, NULL);
	/* it has the same name as before */
	CHECK(info && !wcscmp(info->upper, upper), "%ls", info ? info->upper : NULL);
	CHECK(!strcmp(ask("again"), "AGAIN"));
	INetCfgComponentBindings_Release(bindings);
	INetCfgComponent_Release(adapter);
	INetCfgComponent_Release(component);
	close_config();

	/* one that comes and goes */
	sprintf(name, "cfg%lu", GetTickCount() % 1000);
	index = atoi(tell("add %s", name));
	CHECK(!ConvertInterfaceIndexToLuid(index, &luid) && !ConvertInterfaceLuidToGuid(&luid, &id));
	StringFromGUID2(&id, guid, 50);
	CHECK(wait_pass(guid, TRUE));
	tell("remove %s", name);
	CHECK(wait_pass(guid, FALSE));

	/* a driver that is stopped lets go of everything */
	state = get_pass_state();
	CHECK(!state->bad, "%lu, %s", state->bad, state->bad_text);
	CHECK(state->binds >= state->unbinds + 1, "%lu, %lu", state->binds, state->unbinds);
	open_config();
	hr = deinstall(&class_service, L"LSW_TESTPASS", NULL, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	apply();
	close_config();
	CHECK(!get_state("testpass") && !key_exists(SERVICES "testpass"), "%lu", get_state("testpass"));
	CHECK(!strcmp(ask("gone"), "GONE"));
	CHECK(is_bound(near_index));
}

/* a component above that protocol */
static void test_upper(void)
{
	OBO_TOKEN needed = { OBO_COMPONENT };
	INetCfgBindingPath *path, *lower;
	INetCfgComponentBindings *bindings;
	INetCfgComponent *component;
	WCHAR text[200], *name;
	ULONG depth;
	HRESULT hr;

	open_config();
	*calls = 0;
	hr = install(&class_service, L"LSW_TESTUPPER", NULL, &component);
	CHECK(hr == S_OK && component, "%lx", hr);
	if (!component) {
		close_config();
		return;
	}
	CHECK_CALL("SysNotifyComponent 1 LSW_TESTUPPER");
	CHECK_CALL("SysNotifyBindingPath 11 LSW_TESTUPPER->LSW_TESTPROT->");
	/* it needs the protocol, which is there already */
	needed.pncc = component;
	hr = install(&class_protocol, L"LSW_TESTPROT", &needed, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	INetCfgComponent_Release(component);

	path = find_path(L"LSW_TESTUPPER", 3);
	lower = find_path(L"LSW_TESTPROT", 2);
	CHECK(path && lower);
	if (path && lower) {
		CHECK(INetCfgBindingPath_GetPathToken(path, &name) == S_OK);
		swprintf(text, 200, L"LSW_TESTUPPER->LSW_TESTPROT->%ls", near_guid);
		CHECK(!_wcsicmp(name, text), "%ls", name);
		CoTaskMemFree(name);
		CHECK(INetCfgBindingPath_GetDepth(path, &depth) == S_OK && depth == 3, "%lu", depth);
		CHECK(INetCfgBindingPath_IsSubPathOf(lower, path) == S_OK);
		CHECK(INetCfgBindingPath_IsSubPathOf(path, lower) == S_FALSE);
		CHECK(INetCfgBindingPath_IsSamePathAs(path, lower) == S_FALSE);
		CHECK(INetCfgBindingPath_IsSamePathAs(path, path) == S_OK);
		INetCfgBindingPath_Release(path);
		INetCfgBindingPath_Release(lower);
	}
	apply();
	close_config();

	/* the protocol can't go while something needs it */
	open_config();
	hr = deinstall(&class_protocol, L"LSW_TESTPROT", NULL, &name);
	CHECK(hr == NETCFG_S_STILL_REFERENCED && name && !wcscmp(name, L"LSW test upper"), "%lx, %ls", hr, name);
	CoTaskMemFree(name);
	component = find(L"LSW_TESTUPPER");
	needed.pncc = component;
	hr = deinstall(&class_service, L"LSW_TESTUPPER", NULL, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(!find(L"LSW_TESTUPPER") && !find_path(L"LSW_TESTPROT", 3));
	bindings = get_bindings(L"LSW_TESTPROT");
	CHECK(INetCfgComponentBindings_IsBoundTo(bindings, component) == S_FALSE);
	INetCfgComponentBindings_Release(bindings);
	/* the user has given it back above, so this was the last one */
	hr = deinstall(&class_protocol, L"LSW_TESTPROT", &needed, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	INetCfgComponent_Release(component);
	CHECK_CALL("Removing");
	CHECK(INetCfg_Cancel(cfg) == S_OK);
	CHECK_CALL("CancelChanges");
	CHECK((component = find(L"LSW_TESTUPPER")) != NULL);
	if (component)
		INetCfgComponent_Release(component);
	hr = deinstall(&class_service, L"LSW_TESTUPPER", NULL, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	apply();
	close_config();
}

/* the notify object doesn't want to have the adapter */
static void test_refusal(void)
{
	char adapter[50];
	HRESULT hr;

	open_config();
	hr = deinstall(&class_protocol, L"LSW_TESTPROT", NULL, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	apply();
	CHECK(!key_exists(SERVICES "testprot"));
	CHECK(!get_state("testprot"), "%lu", get_state("testprot"));
	sprintf(adapter, "%ls", near_guid);
	refuse = adapter;
	hr = install(&class_protocol, L"LSW_TESTPROT", NULL, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	refuse = NULL;
	apply();
	Sleep(500);
	CHECK(!is_bound(near_index));
	enable_path(L"LSW_TESTPROT", 2, TRUE);
	apply();
	CHECK(wait_bound(near_index, TRUE));
	close_config();
}

/* the first path of a component */
static INetCfgBindingPath *first_path(const WCHAR *id, ULONG skip)
{
	INetCfgComponentBindings *bindings = get_bindings(id);
	INetCfgBindingPath *ret = NULL;
	IEnumNetCfgBindingPath *paths;

	CHECK(INetCfgComponentBindings_EnumBindingPaths(bindings, EBP_BELOW, &paths) == S_OK);
	if (skip)
		IEnumNetCfgBindingPath_Skip(paths, skip);
	IEnumNetCfgBindingPath_Next(paths, 1, &ret, NULL);
	IEnumNetCfgBindingPath_Release(paths);
	INetCfgComponentBindings_Release(bindings);
	return ret;
}

static void test_order(void)
{
	INetCfgComponentBindings *bindings;
	INetCfgBindingPath *one, *two;
	WCHAR *tokens[2], *name;
	char adapter[20];
	int i;

	/* two adapters at least */
	sprintf(adapter, "cfg%lu", GetTickCount() % 1000);
	CHECK(wait_bound(atoi(tell("add %s", adapter)), TRUE));
	for (i = 0; i < 2; i++) {
		open_config();
		one = first_path(L"LSW_TESTPROT", 0);
		two = first_path(L"LSW_TESTPROT", 1);
		CHECK(one && two);
		INetCfgBindingPath_GetPathToken(one, &tokens[0]);
		INetCfgBindingPath_GetPathToken(two, &tokens[1]);
		bindings = get_bindings(L"LSW_TESTPROT");
		if (i)
			CHECK(INetCfgComponentBindings_MoveAfter(bindings, one, two) == S_OK);
		else
			CHECK(INetCfgComponentBindings_MoveBefore(bindings, two, one) == S_OK);
		INetCfgComponentBindings_Release(bindings);
		INetCfgBindingPath_Release(one);
		INetCfgBindingPath_Release(two);
		apply();
		close_config();

		open_config();
		one = first_path(L"LSW_TESTPROT", 0);
		INetCfgBindingPath_GetPathToken(one, &name);
		CHECK(!wcscmp(name, tokens[1]), "%ls, %ls", name, tokens[1]);
		CoTaskMemFree(name);
		INetCfgBindingPath_Release(one);
		one = first_path(L"LSW_TESTPROT", 1);
		INetCfgBindingPath_GetPathToken(one, &name);
		CHECK(!wcscmp(name, tokens[0]), "%ls, %ls", name, tokens[0]);
		CoTaskMemFree(name);
		INetCfgBindingPath_Release(one);
		close_config();
		CoTaskMemFree(tokens[0]);
		CoTaskMemFree(tokens[1]);
	}
	tell("remove %s", adapter);
}

/* who needs the filter driver */
static void test_references(void)
{
	OBO_TOKEN one = { OBO_SOFTWARE, NULL, L"LSW", L"first", L"The first program" };
	OBO_TOKEN two = { OBO_SOFTWARE, NULL, L"LSW", L"second", L"The second program" };
	OBO_TOKEN wrong = { OBO_SOFTWARE, NULL, L"LSW", NULL, NULL };
	WCHAR *left;
	HRESULT hr;

	open_config();
	hr = install(&class_service, L"LSW_TESTLWF", &wrong, NULL);
	CHECK(hr == E_INVALIDARG, "%lx", hr);
	CHECK(install(&class_service, L"LSW_TESTLWF", &one, NULL) == S_OK);
	CHECK(install(&class_service, L"LSW_TESTLWF", &two, NULL) == S_OK);
	CHECK(install(&class_service, L"LSW_TESTLWF", &two, NULL) == S_OK);
	apply();
	close_config();
	open_config();
	hr = deinstall(&class_service, L"LSW_TESTLWF", NULL, &left);
	CHECK(hr == NETCFG_S_STILL_REFERENCED && left && !left[wcslen(left) + 1 + wcslen(left + wcslen(left) + 1) + 1], "%lx", hr);
	CoTaskMemFree(left);
	hr = deinstall(&class_service, L"LSW_TESTLWF", &two, &left);
	CHECK(hr == NETCFG_S_STILL_REFERENCED && left && !wcscmp(left, L"The first program"), "%lx, %ls", hr, left);
	CoTaskMemFree(left);
	apply();
	check_filter(TRUE);
	/* for a user who has changed their mind */
	CHECK(install(&class_service, L"LSW_TESTLWF", NULL, NULL) == S_OK);
	hr = deinstall(&class_service, L"LSW_TESTLWF", &one, NULL);
	CHECK(hr == NETCFG_S_STILL_REFERENCED, "%lx", hr);
	close_config();
}

static void test_update(void)
{
	INetCfgComponent *component;
	INetCfgClassSetup2 *setup;
	HRESULT hr;

	open_config();
	component = find(L"LSW_TESTLWF");
	hr = INetCfg_QueryNetCfgClass(cfg, &class_service, &IID_INetCfgClassSetup2, (void **)&setup);
	CHECK(hr == S_OK, "%lx", hr);
	if (setup) {
		hr = INetCfgClassSetup2_UpdateNonEnumeratedComponent(setup, component, 0, 0);
		CHECK(hr == S_OK, "%lx", hr);
		INetCfgClassSetup2_Release(setup);
	}
	INetCfgComponent_Release(component);
	apply();
	check_filter(TRUE);
	close_config();
}

/* runs netcfg.exe, and returns what it has written */
static const char *run_netcfg(const char *args, DWORD *code)
{
	static char output[30000];
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	char line[600];
	DWORD size = 0, ret;
	HANDLE read;

	sprintf(line, "netcfg.exe %s", args);
	CreatePipe(&read, &si.hStdOutput, &sa, 0);
	SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
	si.dwFlags = STARTF_USESTDHANDLES;
	*code = ~0u;
	CHECK(CreateProcessA(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi));
	CloseHandle(si.hStdOutput);
	while (ReadFile(read, output + size, sizeof(output) - 1 - size, &ret, NULL) && ret)
		size += ret;
	output[size] = 0;
	CloseHandle(read);
	WaitForSingleObject(pi.hProcess, 30000);
	GetExitCodeProcess(pi.hProcess, code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return output;
}

static void test_command(void)
{
	const char *output;
	DWORD code;

	output = run_netcfg("-q LSW_TESTLWF", &code);
	CHECK(!code && strstr(output, "LSW_TESTLWF is installed"), "%lu, %s", code, output);
	output = run_netcfg("/s n", &code);
	CHECK(!code && strstr(output, "LSW_TESTLWF") && strstr(output, "LSW_TESTPROT") && strstr(output, "ms_tcpip"),
	      "%lu, %s", code, output);
	output = run_netcfg("-s a", &code);
	CHECK(!code && !strstr(output, "LSW_TEST"), "%lu, %s", code, output);
	output = run_netcfg("-b LSW_TESTPROT", &code);
	CHECK(!code && strstr(output, "enabled   LSW_TESTPROT -> "), "%lu, %s", code, output);
	output = run_netcfg("-u LSW_TESTPROT", &code);
	CHECK(!code, "%lu, %s", code, output);
	CHECK(!key_exists(SERVICES "testprot"));
	output = run_netcfg("-q LSW_TESTPROT", &code);
	CHECK(code && strstr(output, "LSW_TESTPROT is not installed"), "%lu, %s", code, output);
	output = run_netcfg("-c p -i LSW_TESTPROT", &code);
	CHECK(!code, "%lu, %s", code, output);
	CHECK(get_state("testprot") == SERVICE_RUNNING, "%lu", get_state("testprot"));
	CHECK(wait_bound(near_index, TRUE));
	output = run_netcfg("-c s -i LSW_NOT_THERE", &code);
	CHECK(code != 0, "%lu, %s", code, output);
}

static void test_removal(void)
{
	static const char key[] = NETWORK "{4D36E974-E325-11CE-BFC1-08002BE10318}\\" FILTER_GUID;
	char value[20];
	DWORD size = sizeof(value);
	HRESULT hr;

	/* a new one that isn't wanted after all */
	open_config();
	hr = install(&class_service, L"LSW_TESTUPPER", NULL, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(INetCfg_Cancel(cfg) == S_OK);
	CHECK(!find(L"LSW_TESTUPPER"));
	apply();
	close_config();

	CHECK(!RegGetValueA(HKEY_LOCAL_MACHINE, "Software\\LSW test", "testlwf", RRF_RT_REG_SZ, NULL, value, &size));
	open_config();
	CHECK(!find(L"LSW_TESTUPPER"));
	hr = deinstall(&class_service, L"LSW_TESTLWF", NULL, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	CHECK(key_exists(key) && get_state("testlwf") == SERVICE_RUNNING);
	hr = deinstall(&class_protocol, L"LSW_TESTPROT", NULL, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	apply();
	close_config();
	CHECK(!key_exists(key));
	CHECK(!get_state("testlwf") && !get_state("testprot"), "%lu, %lu", get_state("testlwf"), get_state("testprot"));
	CHECK(!key_exists(SERVICES "testlwf") && !key_exists(SERVICES "testprot"));
	size = sizeof(value);
	CHECK(RegGetValueA(HKEY_LOCAL_MACHINE, "Software\\LSW test", "testlwf", RRF_RT_REG_SZ, NULL, value, &size) == ERROR_FILE_NOT_FOUND);
	CHECK(!strcmp(ask("without"), "WITHOUT"));
	open_config();
	CHECK(!find(L"LSW_TESTLWF") && !find(L"LSW_TESTPROT"));
	close_config();
}

/* what is there when the system starts the next time */
static void test_before_restart(void)
{
	HRESULT hr;

	open_config();
	hr = install(&class_service, L"LSW_TESTPASS", NULL, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	apply();
	close_config();
	CHECK(wait_pass(near_guid, TRUE));
}

/* The driver has been started before the one that knows the network interfaces. */
static void test_after_restart(void)
{
	HRESULT hr;

	CHECK(get_state("testpass") == SERVICE_RUNNING, "%lu", get_state("testpass"));
	CHECK(wait_pass(near_guid, TRUE));
	CHECK(!strcmp(ask("restarted"), "RESTARTED"));
	set_pass_rule(1, PASS_CHANGE, 7, 'q');
	CHECK(!strcmp(ask("filtered"), "FILTEREQ"));
	set_pass_rule(1, PASS_ALL, 7, 0);
	open_config();
	hr = deinstall(&class_service, L"LSW_TESTPASS", NULL, NULL);
	CHECK(hr == S_OK, "%lx", hr);
	apply();
	close_config();
	CHECK(!get_state("testpass"));
}

/* what a run that crashed has left behind */
static void clean_up(void)
{
	static const WCHAR *const ids[] = { L"LSW_TESTUPPER", L"LSW_TESTPROT", L"LSW_TESTLWF", L"LSW_TESTPASS" };
	INetCfgComponent *component;
	WCHAR *left;
	HRESULT hr;
	int i;

	open_config();
	for (i = 0; i < 4; i++) {
		if (!(component = find(ids[i])))
			continue;
		INetCfgComponent_Release(component);
		printf("%ls is still there\n", ids[i]);
		hr = deinstall(i == 1 ? &class_protocol : &class_service, ids[i], NULL, &left);
		CHECK(hr == S_OK, "%lx, %ls", hr, left);
		apply();
	}
	close_config();
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, "Software\\LSW test");
}

int main(int argc, char **argv)
{
#define TEST(name) { #name, name }
	static const struct {
		const char *name;
		void (*func)(void);
	} tests[] = {
		TEST(test_objects), TEST(test_adapters), TEST(test_leftover), TEST(test_missing), TEST(test_filter), TEST(test_protocol), TEST(test_reconfigure),
		TEST(test_refused), TEST(test_old_filter),
		TEST(test_upper), TEST(test_refusal), TEST(test_order), TEST(test_references), TEST(test_update),
		TEST(test_command), TEST(test_removal), TEST(test_before_restart),
	};
	BOOL again;
	MIB_IF_ROW2 row;
	NET_IFINDEX index;
	WSADATA data;
	int i;

	if (argc < 4) {
		printf("run tests/net/protocol.py\n");
		return 77;
	}
	test_name = "netconfig";
	driver_bits = atoi(argv[1]);
	near_address = argv[2];
	far_address = argv[3];
	WSAStartup(0x202, &data);
	CoInitialize(NULL);
	connect_control();
	CHECK(!GetBestInterface(inet_addr(far_address), &index));
	memset(&row, 0, sizeof(row));
	near_index = row.InterfaceIndex = index;
	CHECK(!GetIfEntry2(&row));
	StringFromGUID2(&row.InterfaceGuid, near_guid, 50);
	_wcslwr(near_guid);

	again = argc > 4 && !strcmp(argv[4], "again");
	if (!again)
		clean_up();
	add_package("NetService", '4', "LSW_TESTLWF", "filter", "testlwf", filter_text, filter_inf);
	add_package("NetTrans", '5', "LSW_TESTPROT", "protocol", "testprot", protocol_text, protocol_inf);
	add_package("NetService", '4', "LSW_TESTPASS", "old filter", "testpass", pass_text, pass_inf);
	add_package("NetService", '4', "LSW_TESTUPPER", "upper", NULL, upper_text, upper_inf);
	for (i = 0; i < (int)(sizeof(tests) / sizeof(tests[0])); i++) {
		LONG before = failures;

		/* the last one only if there is a next time */
		if (argc > 4 ? !strstr(tests[i].name, argv[4]) || tests[i].func == test_before_restart :
			       tests[i].func == test_before_restart && failures)
			continue;
		tests[i].func();
		printf("%-4s %s\n", failures == before ? "ok" : "FAIL", tests[i].name);
		fflush(stdout);
	}
	if (again)
		RUN(test_after_restart);
	if (argc == 4 && !failures) {
		finish("netconfig");
		return RUN_AGAIN;
	}
	remove_package(filter_inf);
	remove_package(protocol_inf);
	remove_package(upper_inf);
	remove_package(pass_inf);
	CoUninitialize();
	return finish("netconfig");
}
