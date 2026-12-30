// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * What installers do with drivers: put them into the driver store, install
 * them for a device, replace them with newer ones, disable, restart and
 * remove the device, with the functions for it and with pnputil.  The driver is
 * testwdfpnp.sys, and runs from the driver store.
 *
 *	drvinst.exe [driver]
 */
#include "wdfpnp.h"

BOOL WINAPI SetupGetInfDriverStoreLocationA(PCSTR, PSP_ALTPLATFORM_INFO, PCSTR, PSTR, DWORD, PDWORD);

/* the driver has a look at this, and at what the .inf file puts into the registry */
static const char hardware_id[] = "Root\\LswWdfPnp\0";
#define SERVICE "lswdrvinst"

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=LswTest\n"
	"ClassGuid={3b5a52a1-6d41-4e4a-9c59-0e1d3a2b7704}\n"
	"Provider=%%Provider%%\n"
	"DriverVer=12/2%d/2026,%d.2.3.4\n"
	"[ClassInstall32]\n"
	"AddReg=ClassReg\n"
	"[ClassReg]\n"
	"HKR,,,,\"LSW test devices\"\n"
	"[Manufacturer]\n"
	"%%Provider%%=Models,NTx86,NTamd64,NTamd64.6.1,NTamd64.6.1...99999,NTamd64.99.0\n"
	"[Models.NTamd64]\n"
	"%%DeviceName%% for older systems=Install,Root\\LswWdfPnp\n"
	"[Models.NTamd64.99.0]\n"
	"%%DeviceName%% for newer systems=Install,Root\\LswWdfPnp\n"
	"[Models.NTamd64.6.1]\n"
	"%%DeviceName%%=Install,Root\\LswWdfPnp\n"
	"%%OtherName%%=Install,Root\\LswDrvInstOther,Root\\LswWdfPnp\n"
	"[DestinationDirs]\n"
	"DefaultDestDir=13\n"
	"[Install.NT]\n"
	"CopyFiles=Files\n"
	"[Files]\n"
	SERVICE ".sys\n"
	"[Install.NT.HW]\n"
	"AddReg=DeviceReg\n"
	"[DeviceReg]\n"
	"HKR,,FromInf,0x00010001,1234\n"
	"[Install.NT.Services]\n"
	"AddService=" SERVICE ",2,Service\n"
	"[Service]\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%%13%%\\" SERVICE ".sys\n"
	"Dependencies=LswNobody,+LswGroup\n"
	"[SourceDisksNames]\n"
	"1=%%DeviceName%%\n"
	"[SourceDisksFiles]\n"
	SERVICE ".sys=1\n"
	"[Strings]\n"
	"Provider=\"LSW\"\n"
	"DeviceName=\"LSW test driver %d\"\n"
	"OtherName=\"LSW other driver %d\"\n";

#ifndef DNF_INSTALLEDDRIVER
#define DNF_INSTALLEDDRIVER 0x00040000
#endif

/* missing in the headers of MinGW */
struct platform {
	DWORD cbSize;
	DWORD Platform;
	DWORD MajorVersion;
	DWORD MinorVersion;
	WORD ProcessorArchitecture;
	WORD Flags;
	DWORD FirstValidatedMajorVersion;
	DWORD FirstValidatedMinorVersion;
	BYTE ProductType;
	WORD SuiteMask;
	DWORD BuildNumber;
};

/* the import library of MinGW doesn't have these */
static BOOL (WINAPI *pSetupDiGetActualModelsSectionA)(INFCONTEXT *, struct platform *, char *, DWORD, DWORD *, void *);
static BOOL (WINAPI *pSetupDiGetActualModelsSectionW)(INFCONTEXT *, struct platform *, WCHAR *, DWORD, DWORD *, void *);
static BOOL (WINAPI *pDiInstallDriverA)(HWND, const char *, DWORD, BOOL *);
static BOOL (WINAPI *pDiInstallDevice)(HWND, HDEVINFO, SP_DEVINFO_DATA *, SP_DRVINFO_DATA_W *, DWORD, BOOL *);
static BOOL (WINAPI *pDiUninstallDevice)(HWND, HDEVINFO, SP_DEVINFO_DATA *, DWORD, BOOL *);
static BOOL (WINAPI *pDiUninstallDriverA)(HWND, const char *, DWORD, BOOL *);
static BOOL (WINAPI *pSetupDiGetDriverInstallParamsA)(HDEVINFO, SP_DEVINFO_DATA *, SP_DRVINFO_DATA_A *,
						      SP_DRVINSTALL_PARAMS *);
static BOOL (WINAPI *pSetupDiSetDriverInstallParamsA)(HDEVINFO, SP_DEVINFO_DATA *, SP_DRVINFO_DATA_A *,
						      SP_DRVINSTALL_PARAMS *);

static char dir[MAX_PATH], infs[3][MAX_PATH], paths[4][200];
static SP_DEVINFO_DATA device = { sizeof(device) };
static HDEVINFO set;

static const char *description(void)
{
	static char text[200];

	text[0] = 0;
	SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_DEVICEDESC, NULL, (BYTE *)text, sizeof(text), NULL);
	return text;
}

/* where the service has its driver */
static const char *service_path(void)
{
	static struct { QUERY_SERVICE_CONFIGA config; char space[2000]; } buffer;
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
	SC_HANDLE service = OpenServiceA(manager, SERVICE, SERVICE_QUERY_CONFIG);
	DWORD n;
	BOOL ret = service && QueryServiceConfigA(service, &buffer.config, sizeof(buffer), &n);

	if (service)
		CloseServiceHandle(service);
	CloseServiceHandle(manager);
	return ret ? strlwr(buffer.config.lpBinaryPathName) : "";
}

/* what the service needs, separated by spaces */
static const char *dependencies(void)
{
	static struct { QUERY_SERVICE_CONFIGA config; char space[2000]; } buffer;
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
	SC_HANDLE service = OpenServiceA(manager, SERVICE, SERVICE_QUERY_CONFIG);
	DWORD n;
	char *p;

	if (service && QueryServiceConfigA(service, &buffer.config, sizeof(buffer), &n)) {
		for (p = buffer.config.lpDependencies; *p; p += strlen(p) + 1)
			if (p > buffer.config.lpDependencies)
				p[-1] = ' ';
	}
	if (service)
		CloseServiceHandle(service);
	CloseServiceHandle(manager);
	return service ? buffer.config.lpDependencies : "";
}

static BOOL set_state(DWORD state)
{
	SP_PROPCHANGE_PARAMS params = { { sizeof(params.ClassInstallHeader), DIF_PROPERTYCHANGE }, state,
					DICS_FLAG_GLOBAL };

	return SetupDiSetClassInstallParamsA(set, &device, &params.ClassInstallHeader, sizeof(params)) &&
	       SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &device);
}

/* how often the device has been powered up since it was started */
static ULONG starts(void)
{
	HANDLE bus = open_path(paths[0], 0);
	struct pnp_state state = { 0 };
	DWORD n;

	CHECK(bus != INVALID_HANDLE_VALUE, "%s", paths[0]);
	CHECK(DeviceIoControl(bus, IOCTL_WDF_PNP_STATE, NULL, 0, &state, sizeof(state), &n, NULL));
	CloseHandle(bus);
	CHECK(!state.report.failures, "%s", state.report.text);
	return state.d0_entries;
}

static void wake(void)
{
	HANDLE bus = open_path(paths[0], 0);
	struct pnp_state state;
	DWORD n;

	/* it falls asleep, and wakes up again */
	Sleep(1500);
	CHECK(DeviceIoControl(bus, IOCTL_WDF_PNP_WAKE, NULL, 0, &state, sizeof(state), &n, NULL));
	CloseHandle(bus);
}

static void test_errors(void)
{
	BOOL reboot = 2;

	SetLastError(0);
	CHECK(!pDiInstallDriverA(NULL, "c:\\no\\such.inf", 0, &reboot));
	CHECK(GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND);
	SetLastError(0);
	CHECK(!pDiInstallDriverA(NULL, infs[1], 0x80000000, &reboot) && GetLastError() == ERROR_INVALID_FLAGS);
	SetLastError(0);
	CHECK(!UpdateDriverForPlugAndPlayDevicesA(NULL, "Root\\LswNobody", infs[1], INSTALLFLAG_FORCE, &reboot));
	CHECK(GetLastError() == ERROR_NO_SUCH_DEVINST);
	SetLastError(0);
	CHECK(!UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, "c:\\no\\such.inf", INSTALLFLAG_FORCE, &reboot));
	CHECK(GetLastError() == ERROR_FILE_NOT_FOUND);
}

/* which models of an .inf file are for which version of Windows */
static void test_models(void)
{
	static const char text[] =
		"[Version]\n"
		"Signature=\"$Windows NT$\"\n"
		"[Manufacturer]\n"
		"none=None\n"
		"plain=Plain,NTamd64\n"
		"build=Build,NTamd64.10.0...17763\n"
		"many=Many,NTx86,NTamd64.6.1,NTamd64.6.3,NTamd64.10.0...17763,NTamd64.10.0...22000\n"
		"arch=Arch,NT,NTamd64,NTarm64\n"
		"product=Product,NTamd64...1,NTamd64...3\n"
		"suite=Suite,NTamd64,NTamd64.6.1..0x80,NTamd64.10.0..0x80\n"
		"hex=Hex,NTamd64.0xA.0x0...0x4000\n"
		"missing=Missing,NTamd64.10.0\n"
		"onlyname\n"
		"[None]\n[Plain.NTamd64]\n"
		"[Build.NTamd64.10.0...17763]\n"
		"[Many.NTx86]\n[Many.NTamd64.6.1]\n[Many.NTamd64.6.3]\n"
		"[Many.NTamd64.10.0...17763]\n[Many.NTamd64.10.0...22000]\n"
		"[Arch.NT]\n[Arch.NTamd64]\n[Arch.NTarm64]\n"
		"[Product.NTamd64...1]\n[Product.NTamd64...3]\n"
		"[Suite.NTamd64]\n[Suite.NTamd64.6.1..0x80]\n[Suite.NTamd64.10.0..0x80]\n"
		"[Hex.NTamd64.0xA.0x0...0x4000]\n"
		"[Missing]\n[onlyname]\n";
	static const struct {
		const char *name;
		WORD arch, major, minor, build, product, suite;
		const char *section;
	} tests[] = {
		{ "none", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 19045, 1, 0, "None" },
		{ "none", PROCESSOR_ARCHITECTURE_INTEL, 6, 1, 7601, 1, 0, "None" },
		{ "plain", PROCESSOR_ARCHITECTURE_AMD64, 6, 1, 7601, 1, 0, "Plain.NTamd64" },
		{ "plain", PROCESSOR_ARCHITECTURE_INTEL, 6, 1, 7601, 1, 0, NULL },
		{ "build", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 17763, 1, 0, "Build.NTamd64.10.0...17763" },
		{ "build", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 17762, 1, 0, NULL },
		{ "build", PROCESSOR_ARCHITECTURE_AMD64, 6, 3, 17763, 1, 0, NULL },
		{ "build", PROCESSOR_ARCHITECTURE_AMD64, 11, 0, 1, 1, 0, "Build.NTamd64.10.0...17763" },
		{ "build", PROCESSOR_ARCHITECTURE_ARM64, 10, 0, 19045, 1, 0, NULL },
		{ "many", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 26100, 1, 0, "Many.NTamd64.10.0...22000" },
		{ "many", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 19045, 1, 0, "Many.NTamd64.10.0...17763" },
		{ "many", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 10240, 1, 0, "Many.NTamd64.6.3" },
		{ "many", PROCESSOR_ARCHITECTURE_AMD64, 6, 2, 9200, 1, 0, "Many.NTamd64.6.1" },
		{ "many", PROCESSOR_ARCHITECTURE_AMD64, 6, 0, 6002, 1, 0, NULL },
		{ "many", PROCESSOR_ARCHITECTURE_INTEL, 10, 0, 19045, 1, 0, "Many.NTx86" },
		{ "arch", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 19045, 1, 0, "Arch.NTamd64" },
		{ "arch", PROCESSOR_ARCHITECTURE_ARM64, 10, 0, 19045, 1, 0, "Arch.NTarm64" },
		{ "arch", PROCESSOR_ARCHITECTURE_INTEL, 10, 0, 19045, 1, 0, "Arch.NT" },
		{ "product", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 19045, 1, 0, "Product.NTamd64...1" },
		{ "product", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 17763, 3, 0, "Product.NTamd64...3" },
		{ "product", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 17763, 2, 0, NULL },
		{ "suite", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 17763, 3, 0x80, "Suite.NTamd64.10.0..0x80" },
		{ "suite", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 17763, 3, 0x40, "Suite.NTamd64" },
		{ "hex", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 16384, 1, 0, "Hex.NTamd64.0xA.0x0...0x4000" },
		{ "hex", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 16383, 1, 0, NULL },
		{ "missing", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 19045, 1, 0, "Missing" },
		{ "onlyname", PROCESSOR_ARCHITECTURE_AMD64, 10, 0, 19045, 1, 0, "onlyname" },
	};
	struct platform platform = { sizeof(platform), VER_PLATFORM_WIN32_NT };
	char path[MAX_PATH], str[100];
	WCHAR strW[100];
	INFCONTEXT ctx;
	unsigned int i;
	DWORD n;
	HINF inf;
	FILE *f;

	GetFullPathNameA("models.inf", MAX_PATH, path, NULL);
	f = fopen(path, "w");
	CHECK(f != NULL);
	if (!f)
		return;
	fputs(text, f);
	fclose(f);
	inf = SetupOpenInfFileA(path, NULL, INF_STYLE_WIN4, NULL);
	CHECK(inf != INVALID_HANDLE_VALUE, "%lu", GetLastError());
	for (i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
		CHECK(SetupFindFirstLineA(inf, "Manufacturer", tests[i].name, &ctx) ||
		      (!strcmp(tests[i].name, "onlyname") && SetupGetLineByIndexA(inf, "Manufacturer", 8, &ctx)),
		      "%s", tests[i].name);
		platform.ProcessorArchitecture = tests[i].arch;
		platform.MajorVersion = tests[i].major;
		platform.MinorVersion = tests[i].minor;
		platform.BuildNumber = tests[i].build;
		platform.ProductType = tests[i].product;
		platform.SuiteMask = tests[i].suite;
		strcpy(str, "?");
		n = 0;
		SetLastError(0);
		if (!tests[i].section) {
			CHECK(!pSetupDiGetActualModelsSectionA(&ctx, &platform, str, sizeof(str), &n, NULL), "%u: %s", i, str);
			CHECK(GetLastError() == ERROR_NO_COMPAT_DRIVERS, "%u: %#lx", i, GetLastError());
			continue;
		}
		CHECK(pSetupDiGetActualModelsSectionA(&ctx, &platform, str, sizeof(str), &n, NULL), "%u: %lu", i,
		      GetLastError());
		CHECK(!strcmp(str, tests[i].section), "%u: %s", i, str);
		CHECK(n == strlen(str) + 1, "%u: %lu", i, n);
	}

	/* without a platform it's the one of this system */
	CHECK(SetupFindFirstLineA(inf, "Manufacturer", "many", &ctx));
	CHECK(pSetupDiGetActualModelsSectionW(&ctx, NULL, strW, 100, &n, NULL), "%lu", GetLastError());
	CHECK(!wcsncmp(strW, L"Many.NTamd64.", 13), "%ls", strW);
	n = 0;
	SetLastError(0);
	CHECK(!pSetupDiGetActualModelsSectionW(&ctx, NULL, strW, 5, &n, NULL) &&
	      GetLastError() == ERROR_INSUFFICIENT_BUFFER && n > 13, "%lu", n);
	platform.cbSize--;
	SetLastError(0);
	CHECK(!pSetupDiGetActualModelsSectionW(&ctx, &platform, strW, 100, &n, NULL) &&
	      GetLastError() == ERROR_INVALID_USER_BUFFER, "%lu", GetLastError());
	SetupCloseInfFile(inf);
	DeleteFileA(path);
}

static void test_store(void)
{
	char store[MAX_PATH] = "", *p;
	BOOL reboot = 2;
	DWORD n = 0;

	SetLastError(0);
	CHECK(!SetupGetInfDriverStoreLocationA(infs[1], NULL, NULL, store, sizeof(store), &n));
	/* no device has it, but it's there for later */
	CHECK(pDiInstallDriverA(NULL, infs[1], 0, &reboot));
	CHECK(!reboot);
	CHECK(SetupGetInfDriverStoreLocationA(infs[1], NULL, NULL, store, sizeof(store), &n));
	CHECK(n == strlen(store) + 1, "%lu", n);
	CHECK(strstr(strlwr(store), "\\filerepository\\"), "%s", store);
	p = strrchr(store, '\\');
	CHECK(p && !strcmp(p, "\\drvinst1.inf"), "%s", store);
	if (p)
		strcpy(p, "\\" SERVICE ".sys");
	CHECK(GetFileAttributesA(store) != INVALID_FILE_ATTRIBUTES, "%s", store);
	SetLastError(0);
	CHECK(!SetupGetInfDriverStoreLocationA(infs[1], NULL, NULL, store, 5, &n));
	CHECK(GetLastError() == ERROR_INSUFFICIENT_BUFFER);
}

static void create_device(void)
{
	set = SetupDiCreateDeviceInfoList(&test_class, NULL);
	CHECK(set != INVALID_HANDLE_VALUE);
	CHECK(SetupDiCreateDeviceInfoA(set, "LswTest", &test_class, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(set, &device, SPDRP_HARDWAREID, (const BYTE *)hardware_id,
						sizeof(hardware_id)));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &device));
}

static void test_install(void)
{
	SP_DRVINFO_DATA_A driver = { sizeof(driver) }, selected = { sizeof(selected) };
	SP_DRVINSTALL_PARAMS params = { sizeof(params) };
	SP_DEVINFO_DATA other = { sizeof(other) };
	SYSTEMTIME date;
	BOOL reboot = 2;
	DWORD rank;
	int n;

	create_device();

	SetLastError(0);
	CHECK(!SetupDiGetSelectedDevice(set, &other) && GetLastError() == ERROR_NO_DEVICE_SELECTED);
	CHECK(SetupDiSetSelectedDevice(set, &device));
	CHECK(SetupDiGetSelectedDevice(set, &other) && other.DevInst == device.DevInst);

	/* finds it in the driver store */
	CHECK(pDiInstallDevice(NULL, set, &device, NULL, 0, &reboot));
	CHECK(!reboot);
	CHECK(!strcmp(description(), "LSW test driver 1"), "%s", description());
	CHECK((n = wait_for(&bus_interface, paths, 4, 1)) == 1, "%d", n);
	CHECK(strstr(service_path(), "\\drvinst1.inf_") && strstr(service_path(), "\\" SERVICE ".sys"), "%s",
	      service_path());

	CHECK(!strcmp(dependencies(), "LswNobody +LswGroup"), "%s", dependencies());

	/* both drivers fit, one of them better */
	CHECK(SetupDiGetSelectedDriverA(set, &device, &selected));
	CHECK(!strcmp(selected.Description, "LSW test driver 1") && !strcmp(selected.ProviderName, "LSW"));
	CHECK(selected.DriverVersion == 0x0001000200030004ull, "%llx", selected.DriverVersion);
	CHECK(FileTimeToSystemTime(&selected.DriverDate, &date) && date.wYear == 2026 && date.wMonth == 12 &&
	      date.wDay == 21, "%u-%u-%u", date.wYear, date.wMonth, date.wDay);
	driver.DriverType = SPDIT_COMPATDRIVER;
	strcpy(driver.Description, "LSW other driver 1");
	CHECK(SetupDiSetSelectedDriverA(set, &device, &driver));
	CHECK(driver.Reserved != 0 && driver.Reserved != selected.Reserved);
	CHECK(SetupDiGetSelectedDriverA(set, &device, &selected) &&
	      !strcmp(selected.Description, "LSW other driver 1"), "%s", selected.Description);
	driver.Reserved = 0;
	strcpy(driver.Description, "LSW no driver");
	CHECK(!SetupDiSetSelectedDriverA(set, &device, &driver));

	/* how good they are */
	CHECK(pSetupDiGetDriverInstallParamsA(set, &device, &selected, &params));
	CHECK(params.Flags & DNF_COMPATIBLE_DRIVER, "%#lx", params.Flags);
	rank = params.Rank;
	CHECK(SetupDiCallClassInstaller(DIF_SELECTBESTCOMPATDRV, set, &device));
	CHECK(SetupDiGetSelectedDriverA(set, &device, &selected));
	CHECK(!strcmp(selected.Description, "LSW test driver 1"), "%s", selected.Description);
	CHECK(pSetupDiGetDriverInstallParamsA(set, &device, &selected, &params));
	CHECK(params.Rank < rank, "%#lx %#lx", params.Rank, rank);
	CHECK((params.Flags & (DNF_COMPATIBLE_DRIVER | DNF_INSTALLEDDRIVER)) ==
	      (DNF_COMPATIBLE_DRIVER | DNF_INSTALLEDDRIVER), "%#lx", params.Flags);
	/* the best one of the others */
	params.Flags |= DNF_BAD_DRIVER;
	params.PrivateData = 1234;
	CHECK(pSetupDiSetDriverInstallParamsA(set, &device, &selected, &params));
	memset(&params, 0xcc, sizeof(params));
	params.cbSize = sizeof(params);
	CHECK(pSetupDiGetDriverInstallParamsA(set, &device, &selected, &params));
	CHECK((params.Flags & DNF_BAD_DRIVER) && params.PrivateData == 1234, "%#lx", params.Flags);
	CHECK(SetupDiCallClassInstaller(DIF_SELECTBESTCOMPATDRV, set, &device));
	CHECK(SetupDiGetSelectedDriverA(set, &device, &selected));
	CHECK(!strcmp(selected.Description, "LSW other driver 1"), "%s", selected.Description);
	params.cbSize--;
	SetLastError(0);
	CHECK(!pSetupDiGetDriverInstallParamsA(set, &device, &selected, &params) &&
	      GetLastError() == ERROR_INVALID_USER_BUFFER);
	params.cbSize = sizeof(params);
	selected.Reserved = 0;
	SetLastError(0);
	CHECK(!pSetupDiGetDriverInstallParamsA(set, &device, &selected, &params) &&
	      GetLastError() == ERROR_INVALID_PARAMETER);
}

static void test_state(void)
{
	SP_PROPCHANGE_PARAMS params = { { sizeof(params.ClassInstallHeader) } };
	DWORD size, flags;
	int n;

	SetupDiSetClassInstallParamsA(set, &device, NULL, 0);
	SetLastError(0);
	CHECK(!SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &device) &&
	      GetLastError() == ERROR_NO_CLASSINSTALL_PARAMS);
	SetLastError(0);
	CHECK(!SetupDiGetClassInstallParamsA(set, &device, &params.ClassInstallHeader, sizeof(params), &size) &&
	      GetLastError() == ERROR_NO_CLASSINSTALL_PARAMS);

	CHECK(set_state(DICS_DISABLE));
	CHECK((n = wait_for(&bus_interface, paths, 4, 0)) == 0, "%d", n);
	CHECK(SetupDiGetClassInstallParamsA(set, &device, &params.ClassInstallHeader, sizeof(params), &size));
	CHECK(size == sizeof(params) && params.StateChange == DICS_DISABLE);
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_CONFIGFLAGS, NULL, (BYTE *)&flags, sizeof(flags),
						NULL) && (flags & 1));
	CHECK(set_state(DICS_PROPCHANGE));
	Sleep(300);
	CHECK((n = find(&bus_interface, paths, 4)) == 0, "%d", n);
	CHECK(set_state(DICS_ENABLE));
	CHECK((n = wait_for(&bus_interface, paths, 4, 1)) == 1, "%d", n);
	CHECK(starts() == 1);
	wake();
	CHECK(starts() > 1);
	/* nothing to do */
	CHECK(set_state(DICS_ENABLE));
	CHECK(starts() > 1);
	/* starts from the beginning */
	CHECK(set_state(DICS_PROPCHANGE));
	CHECK((n = wait_for(&bus_interface, paths, 4, 1)) == 1, "%d", n);
	CHECK(starts() == 1);
	wake();
	CHECK(SetupDiRestartDevices(set, &device));
	CHECK((n = wait_for(&bus_interface, paths, 4, 1)) == 1, "%d", n);
	CHECK(starts() == 1);
}

static void test_update(void)
{
	BOOL reboot = 2;
	int n;

	/* the device has this one already */
	wake();
	CHECK(pDiInstallDriverA(NULL, infs[1], 0, &reboot));
	CHECK(!reboot);
	CHECK(starts() > 1);

	CHECK(pDiInstallDriverA(NULL, infs[2], 0, &reboot));
	CHECK(!reboot);
	CHECK(!strcmp(description(), "LSW test driver 2"), "%s", description());
	CHECK((n = wait_for(&bus_interface, paths, 4, 1)) == 1, "%d", n);
	CHECK(strstr(service_path(), "\\drvinst2.inf_"), "%s", service_path());
	CHECK(starts() == 1);
}

static void remove_service(void)
{
	SC_HANDLE manager, service;
	SERVICE_STATUS status;
	int i;

	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	service = OpenServiceA(manager, SERVICE, SERVICE_ALL_ACCESS);
	CHECK(service != NULL);
	ControlService(service, SERVICE_CONTROL_STOP, &status);
	for (i = 0; i < 100 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED, "%lu", status.dwCurrentState);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
}

static void test_remove(void)
{
	char name[MAX_PATH], path[200] = "System\\CurrentControlSet\\Control\\Class\\";
	BOOL reboot = 2;
	HKEY key, sub;
	int i, n;

	/* its driver's key goes with everything that is in there */
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_DRIVER, NULL, (BYTE *)path + strlen(path), 100, NULL));
	key = SetupDiOpenDevRegKey(set, &device, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_ALL_ACCESS);
	CHECK(key != INVALID_HANDLE_VALUE);
	CHECK(!RegCreateKeyExA(key, "one\\two", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sub, NULL));
	RegCloseKey(sub);
	RegCloseKey(key);
	CHECK(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &key), "%s", path);
	RegCloseKey(key);

	CHECK(pDiUninstallDevice(NULL, set, &device, 0, &reboot));
	CHECK(!reboot);
	CHECK(RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &key) == ERROR_FILE_NOT_FOUND, "%s", path);
	CHECK((n = wait_for(&bus_interface, paths, 4, 0)) == 0, "%d", n);
	SetupDiDestroyDeviceInfoList(set);

	remove_service();
	for (i = 1; i < 3; i++) {
		char *p;

		CHECK(!SetupCopyOEMInfA(infs[i], NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, name, sizeof(name), NULL, &p) &&
		      GetLastError() == ERROR_FILE_EXISTS);
		CHECK(SetupUninstallOEMInfA(p, SUOI_FORCEDELETE, NULL), "%s", p);
		CHECK(!SetupGetInfDriverStoreLocationA(infs[i], NULL, NULL, name, sizeof(name), NULL));
	}
}

/* does the driver that this handle belongs to still run? */
static BOOL is_same_driver(HANDLE bus)
{
	struct pnp_state state;
	DWORD n;

	return DeviceIoControl(bus, IOCTL_WDF_PNP_STATE, NULL, 0, &state, sizeof(state), &n, NULL);
}

/* two devices that share a driver */
static void test_several(void)
{
	SP_DEVINFO_DATA devices[2];
	HDEVINFO sets[2];
	HANDLE bus;
	SC_HANDLE manager, service;
	SERVICE_STATUS status;
	BOOL reboot = 2;
	FILE *f;
	int i, n;

	for (i = 0; i < 2; i++) {
		create_device();
		sets[i] = set;
		devices[i] = device;
	}
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, infs[1], INSTALLFLAG_FORCE, &reboot));
	CHECK(!reboot);
	CHECK((n = wait_for(&bus_interface, paths, 4, 2)) == 2, "%d", n);
	bus = open_path(paths[0], 0);
	CHECK(bus != INVALID_HANDLE_VALUE);

	/* it is needed, however often somebody tries */
	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
	service = OpenServiceA(manager, SERVICE, SERVICE_STOP | SERVICE_QUERY_STATUS);
	CHECK(service != NULL);
	for (i = 0; i < 3; i++) {
		CHECK(!ControlService(service, SERVICE_CONTROL_STOP, &status) || status.dwCurrentState != SERVICE_STOPPED);
		CHECK(QueryServiceStatus(service, &status) && status.dwCurrentState == SERVICE_RUNNING, "%lu",
		      status.dwCurrentState);
	}
	CHECK((n = find(&bus_interface, paths, 4)) == 2, "%d", n);
	CHECK(is_same_driver(bus));
	CloseHandle(bus);

	/* a new version for both of them */
	f = fopen(SERVICE ".sys", "ab");
	CHECK(f && fwrite("a new version...", 1, 16, f) == 16);
	fclose(f);
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, infs[2], INSTALLFLAG_FORCE, &reboot));
	CHECK(!reboot);
	CHECK((n = wait_for(&bus_interface, paths, 4, 2)) == 2, "%d", n);
	CHECK(strstr(service_path(), "\\drvinst2.inf_"), "%s", service_path());
	for (i = 0; i < 2; i++) {
		set = sets[i];
		device = devices[i];
		CHECK(!strcmp(description(), "LSW test driver 2"), "%s", description());
	}
	CHECK(QueryServiceStatus(service, &status) && status.dwCurrentState == SERVICE_RUNNING);

	/* one of them goes, the other one stays */
	for (i = 0; i < 2; i++) {
		CHECK(pDiUninstallDevice(NULL, sets[i], &devices[i], 0, &reboot));
		CHECK((n = wait_for(&bus_interface, paths, 4, 1 - i)) == 1 - i, "%d", n);
		SetupDiDestroyDeviceInfoList(sets[i]);
	}
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	remove_service();
	for (i = 1; i < 3; i++)
		CHECK(pDiUninstallDriverA(NULL, infs[i], 0, NULL));
}

static char output[65536];

/* returns the exit code; what it wrote is in 'output' */
static DWORD pnputil(const char *format, ...)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	DWORD code = ~0u, size = 0, n;
	char line[1000] = "pnputil.exe ";
	HANDLE read;
	va_list args;

	va_start(args, format);
	vsprintf(line + strlen(line), format, args);
	va_end(args);

	CHECK(CreatePipe(&read, &si.hStdOutput, &sa, 0));
	SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
	si.hStdError = si.hStdOutput;
	si.dwFlags = STARTF_USESTDHANDLES;
	CHECK(CreateProcessA(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi), "%s", line);
	CloseHandle(si.hStdOutput);
	while (size < sizeof(output) - 1 && ReadFile(read, output + size, sizeof(output) - 1 - size, &n, NULL) && n)
		size += n;
	output[size] = 0;
	CloseHandle(read);
	WaitForSingleObject(pi.hProcess, INFINITE);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	if (getenv("SHOW"))
		printf("> %s\n%s> %lu\n", line, output, code);
	return code;
}

/* how often is that in the output? */
static int count(const char *str)
{
	const char *p;
	int ret = 0;

	for (p = output; (p = strstr(p, str)); p += strlen(str))
		ret++;
	return ret;
}

/* the name of a driver in the directory of .inf files */
static BOOL get_name(char *name)
{
	const char *p = strstr(output, "Published Name:");

	*name = 0;
	return p && sscanf(p + 15, " %99s", name) == 1 && !strncmp(name, "oem", 3);
}

static void test_pnputil(void)
{
	char id[200], first[100], second[100], text[300], path[MAX_PATH];
	DWORD ret;
	int n;

	CHECK(!pnputil("/?") && count("/add-driver"));
	CHECK(pnputil("/no-such-command") == ERROR_INVALID_PARAMETER);
	CHECK(pnputil("/add-driver") == ERROR_INVALID_PARAMETER);
	CHECK(!pnputil("/enum-drivers"));
	CHECK(!count("drvinst1.inf"));
	CHECK(pnputil("/add-driver no-such.inf") == ERROR_FILE_NOT_FOUND);

	create_device();
	CHECK(SetupDiGetDeviceInstanceIdA(set, &device, id, sizeof(id), NULL));
	CHECK(!pnputil("/enum-devices /instanceid %s /deviceids", id));
	CHECK(count(id) == 1 && count("Root\\LswWdfPnp") == 1 && !count("Driver Name:"));

	/* only into the store */
	CHECK(!(ret = pnputil("/add-driver %s", infs[1])), "%lu", ret);
	CHECK(count("Added driver packages:  1"));
	CHECK(get_name(first), "%s", output);
	CHECK((n = find(&bus_interface, paths, 4)) == 0, "%d", n);
	CHECK(!(ret = pnputil("/add-driver \"%s\"", infs[1])) && count("Already exists"), "%lu", ret);
	CHECK(get_name(text) && !strcmp(first, text));

	/* the commands of Windows 7 have an output of their own, which programs read */
	CHECK(!(ret = pnputil("-a \"%s\"", infs[1])), "%lu", ret);
	sprintf(text, "Published name :            %s\r\n", first);
	CHECK(count(text) == 1 && count("Processing inf :            drvinst1.inf\r\n") == 1 &&
	      count("Number successfully imported: 1\r\n") == 1, "%s", output);
	CHECK(!pnputil("-e") && count(text) == 1 && !count("Original Name") &&
	      count("Driver date and version :   12/21/2026 1.2.3.4\r\n") == 1, "%s", output);
	CHECK(count("Published name :") == count("Class :") && count("Class :") == count("Signer name :"), "%s", output);
	CHECK((ret = pnputil("-a no-such.inf")) == ERROR_FILE_NOT_FOUND && count("Number successfully imported: 0"), "%lu", ret);
	CHECK((ret = pnputil("-d no-such.inf")) && count("Deleting the driver package failed : "), "%lu", ret);
	CHECK(!pnputil("/enum-drivers /class LswTest /files"));
	CHECK(count("Published Name:") == 1 && count(first) == 1 && count("drvinst1.inf") == 2 &&
	      count(SERVICE ".sys") == 1 && count("12/21/2026 1.2.3.4") == 1, "%s", output);
	CHECK(!pnputil("/enum-drivers /class Net") && !count(first));

	/* for the device */
	ret = pnputil("/add-driver %s /install", infs[1]);
	CHECK(!ret, "%lu", ret);
	sprintf(text, "Driver package installed on device: %s", id);
	CHECK(count(text) == 1, "%s", output);
	CHECK((n = wait_for(&bus_interface, paths, 4, 1)) == 1, "%d", n);
	CHECK(starts() == 1);
	wake();
	ret = pnputil("/add-driver %s /install", infs[1]);
	CHECK(ret == ERROR_NO_MORE_ITEMS && count("up-to-date") == 1, "%lu", ret);
	CHECK(starts() > 1);
	CHECK(!pnputil("/enum-devices /instanceid %s /services /drivers /interfaces", id));
	CHECK(count("Started") == 1 && count(first) == 3 && count(SERVICE) && count("Matching Drivers:") == 1 &&
	      count("Best Ranked / Installed") == 1 && count("Outranked") == 1, "%s", output);
	CHECK(!pnputil("/enum-devices /class LswTest /connected") && count("Instance ID:") == 1);
	CHECK(!pnputil("/enum-devices /class LswTest /disconnected") && !count("Instance ID:"));
	CHECK(!pnputil("/enum-devices /deviceid \"Root\\LswWdfPnp\"") && count(id) == 1);
	CHECK(!pnputil("/enum-classes /class LswTest") && count("LSW test devices") == 1, "%s", output);
	CHECK(!pnputil("/enum-interfaces /class {5e9f1bd2-47b6-4c71-9b0e-3f0c8d2a6e13}") && !count("Interface Path"));
	CHECK(!pnputil("/enum-interfaces /enabled") && count(id));
	CHECK(!pnputil("/enum-devicetree") && count(id) == 1);

	CHECK(!pnputil("/disable-device %s", id));
	CHECK((n = wait_for(&bus_interface, paths, 4, 0)) == 0, "%d", n);
	CHECK(!pnputil("/enum-devices /instanceid %s", id) && count("Disabled") == 1, "%s", output);
	CHECK(!pnputil("/enum-devices /problem 22") && count(id) == 1, "%s", output);
	CHECK(!pnputil("/enable-device /deviceid Root\\LswWdfPnp"));
	CHECK((n = wait_for(&bus_interface, paths, 4, 1)) == 1, "%d", n);
	wake();
	CHECK(!pnputil("/restart-device %s", id));
	CHECK((n = wait_for(&bus_interface, paths, 4, 1)) == 1, "%d", n);
	CHECK(starts() == 1);
	CHECK(!pnputil("/scan-devices"));
	CHECK(pnputil("/restart-device Root\\LswNobody\\0000") == ERROR_NO_SUCH_DEVINST);

	/* a newer one */
	ret = pnputil("/add-driver drvinst*.inf /install");
	CHECK(ret == ERROR_NO_MORE_ITEMS && count("Added driver packages:  2"), "%lu %s", ret, output);
	CHECK(!pnputil("/enum-devices /instanceid %s", id) && !count(first));
	CHECK(count("Driver Name:") == 1 && sscanf(strstr(output, "Driver Name:") + 12, " %99s", second) == 1);
	CHECK((n = wait_for(&bus_interface, paths, 4, 1)) == 1, "%d", n);
	CHECK(!strcmp(description(), "LSW test driver 2"), "%s", description());

	SetLastError(0);
	CHECK(!SetupUninstallOEMInfA(second, 0, NULL) && GetLastError() == ERROR_INF_IN_USE_BY_DEVICES);
	CHECK(pnputil("/delete-driver %s", second) == ERROR_INF_IN_USE_BY_DEVICES);
	CHECK(pnputil("/delete-driver usb.inf /force") != 0);
	sprintf(path, "%s\\export", dir);
	CreateDirectoryA(path, NULL);
	CHECK(!pnputil("/export-driver %s %s", second, path));
	CHECK(DeleteFileA("export\\drvinst2.inf") && DeleteFileA("export\\" SERVICE ".sys"));
	CHECK(RemoveDirectoryA(path));

	/* the older one is still there */
	CHECK(!(ret = pnputil("/delete-driver %s /uninstall", second)), "%lu", ret);
	CHECK((n = wait_for(&bus_interface, paths, 4, 1)) == 1, "%d", n);
	CHECK(!pnputil("/enum-devices /instanceid %s", id) && count(first) == 1, "%s", output);
	CHECK(!strcmp(description(), "LSW test driver 1"), "%s", description());
	CHECK(starts() == 1);
	CHECK(!pnputil("/enum-drivers") && !count("drvinst2.inf") && count("drvinst1.inf") == 1);
	SetLastError(0);
	CHECK(!pDiUninstallDriverA(NULL, infs[1], 0x100, NULL) && GetLastError() == ERROR_INVALID_FLAGS);
	CHECK(pDiUninstallDriverA(NULL, infs[1], 0, NULL));
	CHECK((n = wait_for(&bus_interface, paths, 4, 0)) == 0, "%d", n);
	CHECK(!pnputil("/enum-devices /instanceid %s", id) && !count("Driver Name:") && count(id) == 1 &&
	      count("28 (0x1C) [CM_PROB_FAILED_INSTALL]") == 1, "%s", output);
	CHECK(!pnputil("/enum-drivers") && !count("drvinst1.inf"));
	CHECK(pnputil("-d %s", first) != 0);

	CHECK(!pnputil("/remove-device %s", id));
	CHECK(pnputil("/remove-device %s", id) == ERROR_NO_SUCH_DEVINST);
	SetupDiDestroyDeviceInfoList(set);
	CHECK(!pnputil("/enum-devices /class LswTest") && !count("Instance ID:"));
	remove_service();
}

int main(int argc, char **argv)
{
	HMODULE newdev = LoadLibraryA("newdev.dll"), setupapi = GetModuleHandleA("setupapi.dll");
	char path[MAX_PATH];
	BOOL reboot;
	FILE *f;
	int i;

	pDiInstallDriverA = (void *)GetProcAddress(newdev, "DiInstallDriverA");
	pDiInstallDevice = (void *)GetProcAddress(newdev, "DiInstallDevice");
	pDiUninstallDevice = (void *)GetProcAddress(newdev, "DiUninstallDevice");
	pDiUninstallDriverA = (void *)GetProcAddress(newdev, "DiUninstallDriverA");
	pSetupDiGetDriverInstallParamsA = (void *)GetProcAddress(setupapi, "SetupDiGetDriverInstallParamsA");
	pSetupDiSetDriverInstallParamsA = (void *)GetProcAddress(setupapi, "SetupDiSetDriverInstallParamsA");
	pSetupDiGetActualModelsSectionA = (void *)GetProcAddress(setupapi, "SetupDiGetActualModelsSectionA");
	pSetupDiGetActualModelsSectionW = (void *)GetProcAddress(setupapi, "SetupDiGetActualModelsSectionW");
	CHECK(pSetupDiGetActualModelsSectionA && pSetupDiGetActualModelsSectionW);
	CHECK(pDiInstallDriverA && pDiInstallDevice && pDiUninstallDevice && pDiUninstallDriverA &&
	      pSetupDiGetDriverInstallParamsA && pSetupDiSetDriverInstallParamsA);

	if (sizeof(void *) == 4) {
		CHECK(!pDiInstallDriverA(NULL, "c:\\windows\\inf\\wine.inf", 0, &reboot) &&
		      GetLastError() == ERROR_IN_WOW64);
		CHECK(!pDiUninstallDriverA(NULL, "c:\\windows\\inf\\wine.inf", 0, &reboot) &&
		      GetLastError() == ERROR_IN_WOW64);
		CHECK(!pnputil("/enum-classes /class System") && count("Class Name:") == 1);
		return finish("drvinst");
	}

	if (argc > 1) {
		strcpy(path, argv[1]);
	} else {
		GetModuleFileNameA(NULL, path, sizeof(path));
		strcpy(strrchr(path, '\\') + 1, "testwdfpnp64.sys");
	}
	GetTempPathA(sizeof(dir) - 20, dir);
	strcat(dir, "lswdrvinst");
	CreateDirectoryA(dir, NULL);
	SetCurrentDirectoryA(dir);
	CHECK(CopyFileA(path, SERVICE ".sys", FALSE), "%s", path);
	for (i = 1; i < 3; i++) {
		sprintf(path, "drvinst%d.inf", i);
		GetFullPathNameA(path, MAX_PATH, infs[i], NULL);
		f = fopen(path, "w");
		CHECK(f != NULL);
		if (!f)
			return finish("drvinst");
		fprintf(f, inf, i, i, i, i);
		fclose(f);
	}

	/* tests that didn't end may have left a driver for the same device there */
	SetupUninstallOEMInfA("lswwdfpnp.inf", SUOI_FORCEDELETE, NULL);
	set = SetupDiGetClassDevsA(NULL, "ROOT\\LSWTEST", NULL, DIGCF_ALLCLASSES);
	for (i = 0; SetupDiEnumDeviceInfo(set, i, &device); i++)
		SetupDiCallClassInstaller(DIF_REMOVE, set, &device);
	SetupDiDestroyDeviceInfoList(set);
	for (i = 1; i < 3; i++)
		pDiUninstallDriverA(NULL, infs[i], 0, NULL);

	RUN(test_errors);
	RUN(test_models);
	RUN(test_store);
	RUN(test_install);
	RUN(test_state);
	RUN(test_update);
	RUN(test_remove);
	RUN(test_several);
	RUN(test_pnputil);
	return finish("drvinst");
}
