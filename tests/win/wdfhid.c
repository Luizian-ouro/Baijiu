/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * HID minidrivers for the frameworks: installs testhid.dll (UMDF) and
 * testhid.sys (KMDF) below the pass-through drivers of Windows, with
 * numbered reports and without, and uses the devices with the functions of
 * hid.dll.  The 64-bit program starts the 32-bit one for the same devices.
 */
#include "wintest.h"
#include <initguid.h>
#include <sddl.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <devpkey.h>
#include <hidsdi.h>
#include "testhid.h"

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=HIDClass\n"
	"ClassGuid={745a17a0-74d3-11d0-b6fe-00a0c90f57da}\n"
	"Provider=%Provider%\n"
	"DriverVer=12/25/2026,1.0.0.0\n"
	"[Manufacturer]\n"
	"%Provider%=Models,NTamd64,NTx86\n"
	"[Models.NTamd64]\n"
	"%DeviceName%=Numbered,Root\\LswHid1\n"
	"%DeviceName%=Plain,Root\\LswHid0\n"
	"[Models.NTx86]\n"
	"%DeviceName%=Numbered,Root\\LswHid1\n"
	"%DeviceName%=Plain,Root\\LswHid0\n"
	"[Numbered.NT]\n"
	"Include=$1\n"
	"Needs=$2\n"
	"CopyFiles=Files\n"
	"DelProperty=OldProperties\n"
	"AddProperty=Properties,MoreProperties\n"
	"[Numbered.NT.HW]\n"
	"Include=$1\n"
	"Needs=$3\n"
	"AddReg=NumberedReg,DeviceReg$4\n"
	"[Numbered.NT.Services]\n"
	"Include=$1\n"
	"Needs=$5\n"
	"$6"
	"[Numbered.NT.Wdf]\n"
	"$7"
	"[OldProperties]\n"
	"$P,20\n"
	"$P,21,1,TWO\n"
	"[Properties]\n"
	"DeviceModel,,,,\"Model 5\"\n"
	"$P,2,18,,%DeviceName%\n"
	"$P,3,0x2012,,one,two\n"
	"$P,4,0x1003,,01,fe\n"
	"$P,5,17,,1\n"
	"$P,6,7,0,0xfffffff0\n"
	"[MoreProperties]\n"
	"$P,2,18,1,no\n"		/* exists already */
	"$P,7,7,1,7\n"
	"$P,9,3,1,5\n"			/* not in the documentation, but in packages */
	"$P,8,7,2,8\n"		/* only if it exists */
	"$P,3,0x2012,4,TWO,three\n"
	"$P,6,7,8,1\n"
	"$P,6,7,0x10,0xf0000011\n"
	"$P,1,7,,1\n"			/* the numbers begin with 2 */
	"[Plain.NT]\n"
	"Include=$1\n"
	"Needs=$2\n"
	"CopyFiles=Files\n"
	"[Plain.NT.HW]\n"
	"Include=$1\n"
	"Needs=$3\n"
	"AddReg=PlainReg\n"
	"[Plain.NT.Services]\n"
	"Include=$1\n"
	"Needs=$5\n"
	"$6"
	"[Plain.NT.Filters]\n"
	"AddFilter=$A,,Filter\n"
	"[Filter]\n"
	"FilterPosition=Lower\n"
	"[Plain.NT.Wdf]\n"
	"$7"
	"[NumberedReg]\n"
	"HKR,,NumberedReports,0x00010001,1\n"
	"[DeviceReg]\n"
	"HKR,,DeviceCharacteristics,0x00010001,0x100\n"
	"HKR,,Security,,\"D:P(A;;GA;;;SY)(A;;GA;;;BA)\"\n"
	"[PlainReg]\n"
	"HKR,,NumberedReports,0x00010001,0\n"
	"$8"
	"[DestinationDirs]\n"
	"DefaultDestDir=13\n"
	"[Files]\n"
	"$9\n"
	"[SourceDisksNames]\n"
	"1=%DeviceName%\n"
	"[SourceDisksFiles]\n"
	"$9=1\n"
	"[Strings]\n"
	"Provider=\"LSW\"\n"
	"DeviceName=\"LSW test HID device\"\n";

#define PROPERTIES "{3a1b9a5e-7c0f-4b52-9d0c-6f1f1f2c7a11}"
DEFINE_GUID(GUID_properties, 0x3a1b9a5e, 0x7c0f, 0x4b52, 0x9d, 0x0c, 0x6f, 0x1f, 0x1f, 0x2c, 0x7a, 0x11);

/* what goes into it for $1 to $9, and $A; $P is the GUID */
static const char *const parts[2][10] = {
	{
		"mshidumdf.inf,wudfrd.inf",
		"MsHidUmdf.NT,WUDFRD_LowerFilter.NT",
		"MsHidUmdf.NT.HW,WUDFRD_LowerFilter.NT.HW",
		"",
		"MsHidUmdf.NT.Services,WUDFRD_LowerFilter.NT.Services",
		"",
		"UmdfService=lswhidum,Driver\n"
		"UmdfServiceOrder=lswhidum\n"
		"UmdfKernelModeClientPolicy=AllowKernelModeClients\n"
		"UmdfFileObjectPolicy=AllowNullAndUnknownFileObjects\n"
		"UmdfMethodNeitherAction=Copy\n"
		"UmdfFsContextUsePolicy=CanUseFsContext2\n",
		"[Driver]\n"
		"UmdfLibraryVersion=2.15.0\n"
		"ServiceBinary=%13%\\lswhidum.dll\n",
		"lswhidum.dll",
		"WUDFRd"
	}, {
		"mshidkmdf.inf",
		"MsHidKmdf.NT",
		"MsHidKmdf.NT.HW",
		",FilterReg",
		"MsHidKmdf.NT.Services",
		"AddService=lswhidkm,,Service\n",
		"KmdfService=lswhidkm,Driver\n",
		"[FilterReg]\n"
		"HKR,,LowerFilters,0x00010008,lswhidkm\n"
		"[Service]\n"
		"ServiceType=1\n"
		"StartType=3\n"
		"ErrorControl=1\n"
		"ServiceBinary=%13%\\lswhidkm.sys\n"
		"[Driver]\n"
		"KmdfLibraryVersion=1.15\n",
		"lswhidkm.sys",
		"lswhidkm"
	}
};
static const USHORT versions[] = { TESTHID_VERSION_UM, TESTHID_VERSION_KM };

/***** programs that use the device, 32-bit ones too *****/

static void test_strings(HANDLE dev)
{
	WCHAR text[128];

	CHECK(HidD_GetManufacturerString(dev, text, sizeof(text)) && !wcscmp(text, L"LSW"));
	CHECK(HidD_GetProductString(dev, text, sizeof(text)) && !wcscmp(text, L"Test device"));
	CHECK(HidD_GetSerialNumberString(dev, text, sizeof(text)) && !wcscmp(text, L"0815"));
	CHECK(!HidD_GetSerialNumberString(dev, text, 2 * sizeof(WCHAR)));
	CHECK(HidD_GetIndexedString(dev, TESTHID_STRING, text, sizeof(text)) && !wcscmp(text, L"Five"),
	      "error %lu", GetLastError());
	CHECK(!HidD_GetIndexedString(dev, TESTHID_STRING, text, 2 * sizeof(WCHAR)));
	CHECK(!HidD_GetIndexedString(dev, TESTHID_STRING + 1, text, sizeof(text)));
}

static void test_reports(HANDLE dev, int kernel, int numbered)
{
	/* of the control codes that the driver gets */
	const int set_output = kernel ? 101 : 22;
	BYTE out[1 + TESTHID_FEATURE_SIZE], in[1 + TESTHID_FEATURE_SIZE];
	struct testhid_last *last = (struct testhid_last *)(in + 1);
	OVERLAPPED ov = { 0 };
	DWORD size;
	int i, id;

	for (id = numbered; id <= 2 * numbered; id++) {
		for (i = 0; i < sizeof(out); i++)
			out[i] = i ? id * 16 + i : id;
		CHECK(HidD_SetFeature(dev, out, sizeof(out)), "report %d, error %lu", id, GetLastError());
	}
	for (id = numbered; id <= 2 * numbered; id++) {
		memset(in, 0xcc, sizeof(in));
		in[0] = id;
		CHECK(HidD_GetFeature(dev, in, sizeof(in)), "report %d, error %lu", id, GetLastError());
		for (i = 1; i < sizeof(in) && in[i] == (BYTE)(id * 16 + i); i++)
			;
		CHECK(in[0] == id && i == sizeof(in), "report %d: byte %d is %#x", id, i, in[i % sizeof(in)]);
	}
	if (numbered) {
		in[0] = 3;
		CHECK(!HidD_GetFeature(dev, in, sizeof(in)));
	}

	for (i = 1; i <= TESTHID_REPORT_SIZE; i++)
		out[i] = 0x40 + i;
	out[0] = numbered;
	CHECK(HidD_SetOutputReport(dev, out, 1 + TESTHID_REPORT_SIZE), "error %lu", GetLastError());
	memset(in, 0xcc, sizeof(in));
	in[0] = numbered;
	CHECK(HidD_GetInputReport(dev, in, 1 + TESTHID_REPORT_SIZE), "error %lu", GetLastError());
	CHECK(in[0] == numbered && last->function == set_output && last->id == numbered &&
	      last->size == TESTHID_REPORT_SIZE + numbered && last->first == 0x41 && last->last == 0x48,
	      "id %u, function %u, id %u, size %u, data %#x, %#x", in[0], last->function, last->id, last->size,
	      last->first, last->last);

	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	for (id = 0; id < 20; id++) {
		for (i = 1; i <= TESTHID_REPORT_SIZE; i++)
			out[i] = id * 8 + i;
		/* the program may be waiting for the report already */
		memset(in, 0xcc, sizeof(in));
		if (id % 2)
			CHECK(!ReadFile(dev, in, 1 + TESTHID_REPORT_SIZE, NULL, &ov) &&
			      GetLastError() == ERROR_IO_PENDING, "error %lu", GetLastError());
		{
			OVERLAPPED write = { .hEvent = CreateEventA(NULL, TRUE, FALSE, NULL) };

			size = 0;
			CHECK((WriteFile(dev, out, 1 + TESTHID_REPORT_SIZE, NULL, &write) ||
			       GetLastError() == ERROR_IO_PENDING) && GetOverlappedResult(dev, &write, &size, TRUE) &&
			      size == 1 + TESTHID_REPORT_SIZE, "size %lu, error %lu", size, GetLastError());
			CloseHandle(write.hEvent);
		}
		if (!(id % 2))
			CHECK(ReadFile(dev, in, 1 + TESTHID_REPORT_SIZE, NULL, &ov) ||
			      GetLastError() == ERROR_IO_PENDING, "error %lu", GetLastError());
		CHECK(!WaitForSingleObject(ov.hEvent, 5000));
		size = 0;
		if (!GetOverlappedResult(dev, &ov, &size, FALSE)) {
			CHECK(0, "no report %d, error %lu", id, GetLastError());
			CancelIo(dev);
			GetOverlappedResult(dev, &ov, &size, TRUE);
			break;
		}
		for (i = 1; i <= TESTHID_REPORT_SIZE && in[i] == (BYTE)~out[i]; i++)
			;
		CHECK(size == 1 + TESTHID_REPORT_SIZE && in[0] == numbered && i > TESTHID_REPORT_SIZE,
		      "size %lu, id %u, byte %d is %#x", size, in[0], i, in[i % sizeof(in)]);
	}
	CloseHandle(ov.hEvent);
}

static HANDLE open_device(const char *path)
{
	return CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
			   FILE_FLAG_OVERLAPPED, NULL);
}

static void test_device(const char *path, int kernel, int numbered)
{
	HIDD_ATTRIBUTES attributes = { sizeof(attributes) };
	PHIDP_PREPARSED_DATA data;
	HANDLE dev = open_device(path);
	HIDP_CAPS caps;

	CHECK(dev != INVALID_HANDLE_VALUE, "%s: error %lu", path, GetLastError());
	if (dev == INVALID_HANDLE_VALUE)
		return;
	CHECK(HidD_GetAttributes(dev, &attributes) && attributes.VendorID == TESTHID_VENDOR &&
	      attributes.ProductID == TESTHID_PRODUCT && attributes.VersionNumber == versions[kernel], "%04x:%04x, %#x",
	      attributes.VendorID, attributes.ProductID, attributes.VersionNumber);
	CHECK(HidD_GetPreparsedData(dev, &data));
	CHECK(HidP_GetCaps(data, &caps) == HIDP_STATUS_SUCCESS);
	HidD_FreePreparsedData(data);
	CHECK(caps.UsagePage == 0xff00 && caps.Usage == 1, "%#x:%#x", caps.UsagePage, caps.Usage);
	CHECK(caps.InputReportByteLength == 1 + TESTHID_REPORT_SIZE &&
	      caps.OutputReportByteLength == 1 + TESTHID_REPORT_SIZE &&
	      caps.FeatureReportByteLength == 1 + TESTHID_FEATURE_SIZE, "%u, %u, %u", caps.InputReportByteLength,
	      caps.OutputReportByteLength, caps.FeatureReportByteLength);
	CHECK(caps.NumberFeatureValueCaps == 1 + numbered, "%u", caps.NumberFeatureValueCaps);

	test_strings(dev);
	test_reports(dev, kernel, numbered);
	CloseHandle(dev);
}

static void test_32bit(const char *path, int kernel, int numbered)
{
	PROCESS_INFORMATION process;
	STARTUPINFOA startup = { sizeof(startup) };
	char command[MAX_PATH + 300], *name;
	DWORD ret = ~0u;

	GetModuleFileNameA(NULL, command, MAX_PATH);
	name = strstr(command, "wdfhid64.exe");
	if (sizeof(void *) == 4 || !name)
		return;
	sprintf(name, "wdfhid32.exe client %s %d %d", path, kernel, numbered);
	CHECK(CreateProcessA(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process),
	      "error %lu", GetLastError());
	CHECK(!WaitForSingleObject(process.hProcess, 60000));
	CHECK(GetExitCodeProcess(process.hProcess, &ret) && !ret, "%lu", ret);
	CloseHandle(process.hProcess);
	CloseHandle(process.hThread);
}

/***** the driver and its device *****/

static int find(char *path, size_t path_size)
{
	char buffer[sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A) + 500];
	SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (void *)buffer;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	int i, count = 0;
	HDEVINFO set;
	GUID guid;

	HidD_GetHidGuid(&guid);
	set = SetupDiGetClassDevsA(&guid, NULL, NULL, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
	for (i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &iface); i++) {
		detail->cbSize = sizeof(*detail);
		if (!SetupDiGetDeviceInterfaceDetailA(set, &iface, detail, sizeof(buffer), NULL, NULL))
			continue;
		strlwr(detail->DevicePath);
		if (!strstr(detail->DevicePath, "hid#lswhid"))
			continue;
		snprintf(path, path_size, "%s", detail->DevicePath);
		count++;
	}
	SetupDiDestroyDeviceInfoList(set);
	return count;
}

static int wait_for(int count, char *path, size_t path_size)
{
	int i, n;

	for (i = 0; (n = find(path, path_size)) != count && i < 100; i++)
		Sleep(100);
	return n;
}

/* mingw-w64 only has it in the library */
WINSETUPAPI BOOL WINAPI SetupDiSetDevicePropertyW(HDEVINFO set, SP_DEVINFO_DATA *device, const DEVPROPKEY *key,
						  DEVPROPTYPE type, const BYTE *buffer, DWORD size, DWORD flags);

static void set_property(HDEVINFO set, SP_DEVINFO_DATA *device, ULONG pid, DEVPROPTYPE type, const void *data,
			 DWORD size)
{
	DEVPROPKEY key = { GUID_properties, pid };

	CHECK(SetupDiSetDevicePropertyW(set, device, &key, type, data, size, 0), "%lu: error %lu", pid, GetLastError());
}

#define STR(s) s, sizeof(s)

static void check_properties(HDEVINFO set, SP_DEVINFO_DATA *device, int numbered)
{
	static const struct {
		ULONG pid;
		DEVPROPTYPE type;
		const void *data;
		DWORD size;
	} values[] = {
		{ 2, DEVPROP_TYPE_STRING, STR(L"LSW test HID device") },
		{ 3, DEVPROP_TYPE_STRING_LIST, STR(L"one\0two\0three\0") },
		{ 4, DEVPROP_TYPE_BINARY, "\x01\xfe", 2 },
		{ 5, DEVPROP_TYPE_BOOLEAN, "\xff", 1 },
		{ 6, DEVPROP_TYPE_UINT32, "\x11\x00\x00\xf0", 4 },
		{ 7, DEVPROP_TYPE_UINT32, "\x07\x00\x00\x00", 4 },
		{ 9, DEVPROP_TYPE_BYTE, "\x05", 1 },
		{ 1 }, { 8 }, { 20 },
		{ 21, DEVPROP_TYPE_STRING_LIST, STR(L"one\0three\0") },
	};
	DEVPROPTYPE type;
	WCHAR buffer[64];
	DWORD size, i;
	BOOL ret;

	for (i = 0; i < ARRAYSIZE(values); i++) {
		DEVPROPKEY key = { GUID_properties, values[i].pid };

		size = type = 0;
		ret = SetupDiGetDevicePropertyW(set, device, &key, &type, (BYTE *)buffer, sizeof(buffer), &size, 0);
		if (!numbered || !values[i].size) {
			CHECK(!ret && GetLastError() == ERROR_NOT_FOUND, "%lu: error %lu", values[i].pid,
			      GetLastError());
			continue;
		}
		CHECK(ret && type == values[i].type && size == values[i].size && !memcmp(buffer, values[i].data, size),
		      "%lu: error %lu, type %#lx, size %lu", values[i].pid, GetLastError(), type, size);
	}
	ret = SetupDiGetDevicePropertyW(set, device, &DEVPKEY_DrvPkg_Model, &type, (BYTE *)buffer, sizeof(buffer),
					NULL, 0);
	CHECK(numbered ? ret && type == DEVPROP_TYPE_STRING && !wcscmp(buffer, L"Model 5") : !ret, "%d", ret);
}

static void test_driver(int kernel, int numbered)
{
	/* the service of the first one doesn't exist */
	static const char filters[2][23] = { "lswhidnone\0WUDFRd\0", "lswhidnone\0lswhidkm\0" };
	SP_DEVINFO_DATA device = { sizeof(device) };
	char path[MAX_PATH], text[MAX_PATH + 20], *name = "", *sddl, hardware_id[] = "Root\\LswHid0\0";
	BYTE report[1 + TESTHID_REPORT_SIZE];
	OVERLAPPED ov = { 0 };
	const char *p;
	BOOL reboot = TRUE;
	HANDLE dev;
	HDEVINFO set;
	DWORD size, value;
	FILE *f;
	HKEY key;
	BOOL ret;
	int n;

	snprintf(text, sizeof(text), "lswhid%d%d.inf", kernel, numbered);
	f = fopen(text, "w");
	CHECK(f != NULL);
	if (!f)
		return;
	for (p = inf; *p; p++) {
		if (*p == '$' && (p[1] == 'A' || (p[1] >= '1' && p[1] <= '9')))
			fputs(parts[kernel][*++p == 'A' ? 9 : *p - '1'], f);
		else if (*p == '$' && p[1] == 'P')
			fputs(PROPERTIES, f), p++;
		else
			fputc(*p, f);
	}
	fclose(f);
	GetFullPathNameA(text, sizeof(path), path, NULL);

	hardware_id[11] += numbered;
	set = SetupDiCreateDeviceInfoList(&GUID_DEVCLASS_HIDCLASS, NULL);
	CHECK(set != INVALID_HANDLE_VALUE);
	CHECK(SetupDiCreateDeviceInfoA(set, "LswHid", &GUID_DEVCLASS_HIDCLASS, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(set, &device, SPDRP_HARDWAREID, (const BYTE *)hardware_id,
						sizeof(hardware_id)));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &device));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, path, INSTALLFLAG_FORCE, &reboot), "error %#lx",
	      GetLastError());
	CHECK(!reboot);
	/* a second time, when the device has the filter already, and one of somebody else */
	if (numbered) {
		set_property(set, &device, 20, DEVPROP_TYPE_UINT32, &numbered, sizeof(numbered));
		set_property(set, &device, 21, DEVPROP_TYPE_STRING_LIST, STR(L"one\0two\0three\0"));
	}
	CHECK(SetupDiSetDeviceRegistryPropertyA(set, &device, SPDRP_LOWERFILTERS, (const BYTE *)filters[kernel],
						sizeof(filters[kernel])));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, path, INSTALLFLAG_FORCE, &reboot), "error %#lx",
	      GetLastError());
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_SERVICE, NULL, (BYTE *)text, sizeof(text), NULL) &&
	      !stricmp(text, kernel ? "mshidkmdf" : "mshidumdf"), "%s", text);
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_LOWERFILTERS, NULL, (BYTE *)text, sizeof(text),
						NULL) &&
	      !memicmp(text, filters[kernel], sizeof(filters[kernel])), "%s", text);

	check_properties(set, &device, numbered);
	/* these values of the .HW section are properties, the others are in the device's key */
	size = 0;
	ret = SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_CHARACTERISTICS, NULL, (BYTE *)&size,
						sizeof(size), NULL);
	CHECK(numbered ? ret && size == 0x100 : !ret, "%d, %#lx", ret, size);
	ret = SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_SECURITY, NULL, (BYTE *)text, sizeof(text), NULL);
	CHECK(ret == numbered, "%d", ret);
	if (ret) {
		CHECK(ConvertSecurityDescriptorToStringSecurityDescriptorA(text, SDDL_REVISION_1,
									   DACL_SECURITY_INFORMATION, &sddl, NULL));
		CHECK(!strcmp(sddl, "D:P(A;;GA;;;SY)(A;;GA;;;BA)"), "%s", sddl);
		LocalFree(sddl);
	}
	key = SetupDiOpenDevRegKey(set, &device, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
	CHECK(key != INVALID_HANDLE_VALUE);
	size = sizeof(value);
	CHECK(!RegQueryValueExA(key, "NumberedReports", NULL, NULL, (BYTE *)&value, &size) && value == numbered);
	CHECK(RegQueryValueExA(key, "Security", NULL, NULL, NULL, NULL) == ERROR_FILE_NOT_FOUND);
	CHECK(RegQueryValueExA(key, "LowerFilters", NULL, NULL, NULL, NULL) == ERROR_FILE_NOT_FOUND);
	RegCloseKey(key);

	CHECK((n = wait_for(1, text, sizeof(text))) == 1, "%d", n);
	if (n == 1) {
		test_device(text, kernel, numbered);
		test_32bit(text, kernel, numbered);
		/* somebody waits for a report when the device goes away */
		dev = open_device(text);
		ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		CHECK(!ReadFile(dev, report, sizeof(report), NULL, &ov) && GetLastError() == ERROR_IO_PENDING);
		CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &device));
		CHECK(!WaitForSingleObject(ov.hEvent, 5000));
		CHECK(!GetOverlappedResult(dev, &ov, &size, FALSE) && GetLastError() == ERROR_DEVICE_NOT_CONNECTED,
		      "error %lu", GetLastError());
		CloseHandle(ov.hEvent);
		CloseHandle(dev);
	} else {
		CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &device));
	}
	CHECK((n = wait_for(0, text, sizeof(text))) == 0, "%d", n);
	SetupDiDestroyDeviceInfoList(set);

	CHECK(!SetupCopyOEMInfA(path, NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, text, sizeof(text), NULL, &name) &&
	      GetLastError() == ERROR_FILE_EXISTS);
	CHECK(SetupUninstallOEMInfA(name, SUOI_FORCEDELETE, NULL), "%s", name);
	DeleteFileA(path);
}

int main(int argc, char **argv)
{
	char path[MAX_PATH], dir[MAX_PATH];
	BOOL wow64 = FALSE;
	int kernel;

	if (argc > 4 && !strcmp(argv[1], "client")) {
		test_device(argv[2], atoi(argv[3]), atoi(argv[4]));
		return finish("wdfhid client");
	}
	if (IsWow64Process(GetCurrentProcess(), &wow64) && wow64) {
		printf("wdfhid64.exe installs the drivers, and starts this program for the 32-bit part\n");
		return finish("wdfhid");
	}

	GetTempPathA(sizeof(dir) - 20, dir);
	strcat(dir, "lswhid");
	CreateDirectoryA(dir, NULL);
	for (kernel = 0; kernel < 2; kernel++) {
		GetModuleFileNameA(NULL, path, sizeof(path));
		sprintf(strrchr(path, '\\') + 1, "testhid%d.%s", (int)sizeof(void *) * 8, kernel ? "sys" : "dll");
		SetCurrentDirectoryA(dir);
		CHECK(CopyFileA(path, parts[kernel][8], FALSE), "%s", path);
		test_driver(kernel, 1);
		test_driver(kernel, 0);
	}
	return finish("wdfhid");
}
