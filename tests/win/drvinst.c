// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * What installers do with drivers: put them into the driver store, install
 * them for a device, replace them with newer ones, disable, restart and
 * remove the device.  The driver is testwdfpnp.sys, and runs from the driver
 * store.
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
	"%%Provider%%=Models,NTamd64\n"
	"[Models.NTamd64]\n"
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
	"[SourceDisksNames]\n"
	"1=%%DeviceName%%\n"
	"[SourceDisksFiles]\n"
	SERVICE ".sys=1\n"
	"[Strings]\n"
	"Provider=\"LSW\"\n"
	"DeviceName=\"LSW test driver %d\"\n"
	"OtherName=\"LSW other driver %d\"\n";

/* the import library of MinGW doesn't have these */
static BOOL (WINAPI *pDiInstallDriverA)(HWND, const char *, DWORD, BOOL *);
static BOOL (WINAPI *pDiInstallDevice)(HWND, HDEVINFO, SP_DEVINFO_DATA *, SP_DRVINFO_DATA_W *, DWORD, BOOL *);
static BOOL (WINAPI *pDiUninstallDevice)(HWND, HDEVINFO, SP_DEVINFO_DATA *, DWORD, BOOL *);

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

static void test_install(void)
{
	SP_DRVINFO_DATA_A driver = { sizeof(driver) }, selected = { sizeof(selected) };
	SP_DEVINFO_DATA other = { sizeof(other) };
	SYSTEMTIME date;
	BOOL reboot = 2;
	int n;

	set = SetupDiCreateDeviceInfoList(&test_class, NULL);
	CHECK(set != INVALID_HANDLE_VALUE);
	CHECK(SetupDiCreateDeviceInfoA(set, "LswTest", &test_class, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(set, &device, SPDRP_HARDWAREID, (const BYTE *)hardware_id,
						sizeof(hardware_id)));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &device));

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

static void test_remove(void)
{
	SC_HANDLE manager, service;
	SERVICE_STATUS status;
	char name[MAX_PATH];
	BOOL reboot = 2;
	int i, n;

	CHECK(pDiUninstallDevice(NULL, set, &device, 0, &reboot));
	CHECK(!reboot);
	CHECK((n = wait_for(&bus_interface, paths, 4, 0)) == 0, "%d", n);
	SetupDiDestroyDeviceInfoList(set);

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

	for (i = 1; i < 3; i++) {
		char *p;

		CHECK(!SetupCopyOEMInfA(infs[i], NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, name, sizeof(name), NULL, &p) &&
		      GetLastError() == ERROR_FILE_EXISTS);
		CHECK(SetupUninstallOEMInfA(p, SUOI_FORCEDELETE, NULL), "%s", p);
		CHECK(!SetupGetInfDriverStoreLocationA(infs[i], NULL, NULL, name, sizeof(name), NULL));
	}
}

int main(int argc, char **argv)
{
	HMODULE newdev = LoadLibraryA("newdev.dll");
	char path[MAX_PATH];
	BOOL reboot;
	FILE *f;
	int i;

	pDiInstallDriverA = (void *)GetProcAddress(newdev, "DiInstallDriverA");
	pDiInstallDevice = (void *)GetProcAddress(newdev, "DiInstallDevice");
	pDiUninstallDevice = (void *)GetProcAddress(newdev, "DiUninstallDevice");
	CHECK(pDiInstallDriverA && pDiInstallDevice && pDiUninstallDevice);

	if (sizeof(void *) == 4) {
		CHECK(!pDiInstallDriverA(NULL, "c:\\windows\\inf\\wine.inf", 0, &reboot) &&
		      GetLastError() == ERROR_IN_WOW64);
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

	RUN(test_errors);
	RUN(test_store);
	RUN(test_install);
	RUN(test_state);
	RUN(test_update);
	RUN(test_remove);
	return finish("drvinst");
}
