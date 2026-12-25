// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Install a plug and play device whose driver uses Microsoft's driver
 * framework, testwdfpnp.sys, from an .inf file.  Plug other devices into it,
 * and remove everything again.
 *
 *	wdfpnp.exe [driver]
 */
#include "wdfpnp.h"

DEFINE_GUID(child_interface, 0x3b5a52a1, 0x6d41, 0x4e4a, 0x9c, 0x59, 0x0e, 0x1d, 0x3a, 0x2b, 0x77, 0x02);

static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=LswTest\n"
	"ClassGuid={3b5a52a1-6d41-4e4a-9c59-0e1d3a2b7704}\n"
	"Provider=%Provider%\n"
	"DriverVer=12/25/2026,1.2.3.4\n"
	"[ClassInstall32]\n"
	"AddReg=ClassReg\n"
	"[ClassReg]\n"
	"HKR,,,,\"LSW test devices\"\n"
	"[Manufacturer]\n"
	"%Provider%=Models,NTamd64,NTx86\n"
	"[Models.NTamd64]\n"
	"%DeviceName%=Install,Root\\LswWdfPnp\n"
	"[Models.NTx86]\n"
	"%DeviceName%=Install,Root\\LswWdfPnp\n"
	"[DestinationDirs]\n"
	"DefaultDestDir=12\n"
	"[Install.NT]\n"
	"CopyFiles=Files\n"
	"[Files]\n"
	"lswwdfpnp.sys\n"
	"[Install.NT.HW]\n"
	"AddReg=DeviceReg\n"
	"[DeviceReg]\n"
	"HKR,,FromInf,0x00010001,1234\n"
	"[Install.NT.Services]\n"
	"AddService=lswwdfpnp,2,Service\n"
	"[Service]\n"
	"DisplayName=%DeviceName%\n"
	"ServiceType=1\n"
	"StartType=3\n"
	"ErrorControl=1\n"
	"ServiceBinary=%12%\\lswwdfpnp.sys\n"
	"[SourceDisksNames]\n"
	"1=%DeviceName%\n"
	"[SourceDisksFiles]\n"
	"lswwdfpnp.sys=1\n"
	"[Strings]\n"
	"Provider=\"LSW\"\n"
	"DeviceName=\"LSW test bus\"\n";

static struct pnp_state state;

static int get_state(HANDLE bus, DWORD code)
{
	DWORD n = 0;

	return DeviceIoControl(bus, code, NULL, 0, &state, sizeof(state), &n, NULL) && n == sizeof(state);
}

static int control(HANDLE bus, DWORD code, ULONG serial)
{
	DWORD n;

	SetLastError(0);
	return DeviceIoControl(bus, code, &serial, sizeof(serial), NULL, 0, &n, NULL);
}

static void test_power(HANDLE bus)
{
	ULONG entries;
	int i;

	CHECK(get_state(bus, IOCTL_WDF_PNP_WAKE));
	CHECK(state.prepared == 1 && !state.released);
	CHECK(state.powered && state.io_started == 1);
	entries = state.d0_entries;
	CHECK(entries >= 1);
	/* falls asleep */
	for (i = 0; i < 100; i++) {
		CHECK(get_state(bus, IOCTL_WDF_PNP_STATE));
		if (!state.powered)
			break;
		Sleep(50);
	}
	CHECK(!state.powered && state.d0_exits == state.d0_entries, "%lu %lu", state.d0_entries, state.d0_exits);
	CHECK(state.io_suspended == state.d0_exits);
	entries = state.d0_entries;
	/* and wakes up for a request */
	CHECK(get_state(bus, IOCTL_WDF_PNP_WAKE));
	CHECK(state.powered && state.d0_entries == entries + 1, "%lu, %lu before", state.d0_entries, entries);
	/* the queues work again before this part is told */
	for (i = 0; i < 100 && state.io_restarted != state.d0_entries - 1; i++) {
		Sleep(20);
		CHECK(get_state(bus, IOCTL_WDF_PNP_STATE));
	}
	CHECK(state.io_restarted == state.d0_entries - 1, "%lu %lu", state.io_restarted, state.d0_entries);
	CHECK(state.prepared == 1 && !state.released);
}

static void test_children(HANDLE bus)
{
	char paths[4][200], path[200], text[200];
	SP_DEVINFO_DATA device = { sizeof(device) };
	OVERLAPPED ov = { 0 };
	HANDLE child, waiting;
	ULONG serial, i, seen;
	HDEVINFO set;
	DWORD n;

	CHECK(find(&child_interface, paths, 4) == 0);
	CHECK(control(bus, IOCTL_WDF_PNP_PLUG, 1));
	CHECK(control(bus, IOCTL_WDF_PNP_PLUG, 2));
	CHECK(control(bus, IOCTL_WDF_PNP_PLUG, 17));
	CHECK(!control(bus, IOCTL_WDF_PNP_PLUG, 2) && GetLastError() == ERROR_ALREADY_EXISTS);
	CHECK((n = wait_for(&child_interface, paths, 4, 3)) == 3, "%lu", n);
	for (i = seen = 0; i < 3; i++) {
		child = open_path(paths[i], 0);
		CHECK(child != INVALID_HANDLE_VALUE, "%s", paths[i]);
		serial = 0;
		CHECK(DeviceIoControl(child, IOCTL_WDF_PNP_SERIAL, NULL, 0, &serial, sizeof(serial), &n, NULL));
		seen |= 1u << serial;
		if (serial == 17)
			strcpy(path, paths[i]);
		CloseHandle(child);
	}
	CHECK(seen == (1 << 1 | 1 << 2 | 1 << 17), "%#lx", seen);

	/* what is known about one of them */
	set = SetupDiGetClassDevsA(NULL, "LSWTEST", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
	for (i = 0; SetupDiEnumDeviceInfo(set, i, &device); i++) {
		if (!SetupDiGetDeviceInstanceIdA(set, &device, text, sizeof(text), NULL) || !strstr(text, "17"))
			continue;
		CHECK(!strnicmp(text, "LSWTEST\\CHILD\\", 14), "%s", text);
		CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_HARDWAREID, NULL, (BYTE *)text,
							sizeof(text), NULL) && !strcmp(text, "LSWTEST\\Child"), "%s", text);
		CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_COMPATIBLEIDS, NULL, (BYTE *)text,
							sizeof(text), NULL) && !strcmp(text, "LSWTEST\\Thing"), "%s", text);
		CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_LOCATION_INFORMATION, NULL, (BYTE *)text,
							sizeof(text), NULL) && !strcmp(text, "Test bus"), "%s", text);
	}
	CHECK(i == 3, "%lu", i);
	SetupDiDestroyDeviceInfoList(set);

	/* unplug it while it is in use */
	waiting = open_path(path, FILE_FLAG_OVERLAPPED);
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	CHECK(!DeviceIoControl(waiting, IOCTL_WDF_PNP_WAIT, NULL, 0, NULL, 0, NULL, &ov) &&
	      GetLastError() == ERROR_IO_PENDING);
	CHECK(control(bus, IOCTL_WDF_PNP_UNPLUG, 17));
	CHECK((n = wait_for(&child_interface, paths, 4, 2)) == 2, "%lu", n);
	CHECK(WaitForSingleObject(ov.hEvent, 5000) == WAIT_OBJECT_0);
	SetLastError(0);
	CHECK(!GetOverlappedResult(waiting, &ov, &n, FALSE) && GetLastError() == ERROR_OPERATION_ABORTED);
	CHECK(!DeviceIoControl(waiting, IOCTL_WDF_PNP_SERIAL, NULL, 0, &serial, sizeof(serial), &n, &ov));
	child = open_path(path, 0);
	CHECK(child == INVALID_HANDLE_VALUE);
	CloseHandle(waiting);
	CloseHandle(ov.hEvent);
	/* the bus driver forgets it a little later */
	for (i = 0; i < 100 && control(bus, IOCTL_WDF_PNP_UNPLUG, 17); i++)
		Sleep(50);
	CHECK(!control(bus, IOCTL_WDF_PNP_UNPLUG, 17));

	/* one says that it doesn't work any more, and loses its driver */
	CHECK(control(bus, IOCTL_WDF_PNP_PLUG, 3));
	CHECK((n = wait_for(&child_interface, paths, 4, 3)) == 3, "%lu", n);
	for (i = 0; i < 3; i++) {
		child = open_path(paths[i], 0);
		if (DeviceIoControl(child, IOCTL_WDF_PNP_SERIAL, NULL, 0, &serial, sizeof(serial), &n, NULL) &&
		    serial == 3)
			CHECK(DeviceIoControl(child, IOCTL_WDF_PNP_BREAK, NULL, 0, NULL, 0, &n, NULL));
		CloseHandle(child);
	}
	CHECK((n = wait_for(&child_interface, paths, 4, 2)) == 2, "%lu", n);
	CHECK(control(bus, IOCTL_WDF_PNP_UNPLUG, 3));

	/* and another one with the same name */
	CHECK(control(bus, IOCTL_WDF_PNP_PLUG, 17));
	CHECK((n = wait_for(&child_interface, paths, 4, 3)) == 3, "%lu", n);
	child = open_path(path, 0);
	CHECK(child != INVALID_HANDLE_VALUE);
	CloseHandle(child);

	for (i = 0; i < 3; i++)
		CHECK(control(bus, IOCTL_WDF_PNP_UNPLUG, i == 2 ? 17 : i + 1));
	CHECK((n = wait_for(&child_interface, paths, 4, 0)) == 0, "%lu", n);
	for (i = 0; i < 50; i++) {
		CHECK(get_state(bus, IOCTL_WDF_PNP_STATE));
		if (state.children_gone == state.children_created)
			break;
		Sleep(100);
	}
	CHECK(state.children_created == 5 && state.children_gone == 5, "%lu %lu", state.children_created,
	      state.children_gone);
}

int main(int argc, char **argv)
{
	static const char hardware_id[] = "Root\\LswWdfPnp\0";
	SP_DEVINFO_DATA device = { sizeof(device) };
	char path[MAX_PATH], dir[MAX_PATH], paths[2][200], text[200];
	SERVICE_STATUS status;
	SC_HANDLE manager, service;
	BOOL reboot = TRUE;
	HDEVINFO set;
	HANDLE bus;
	FILE *f;
	int i, n;

	if (argc > 1) {
		strcpy(path, argv[1]);
	} else {
		GetModuleFileNameA(NULL, path, sizeof(path));
		sprintf(strrchr(path, '\\') + 1, "testwdfpnp%d.sys", (int)sizeof(void *) * 8);
	}
	GetTempPathA(sizeof(dir) - 20, dir);
	strcat(dir, "lswwdfpnp");
	CreateDirectoryA(dir, NULL);
	SetCurrentDirectoryA(dir);
	CHECK(CopyFileA(path, "lswwdfpnp.sys", FALSE), "%s", path);
	f = fopen("lswwdfpnp.inf", "w");
	CHECK(f != NULL);
	if (!f)
		return finish("wdfpnp");
	fputs(inf, f);
	fclose(f);
	GetFullPathNameA("lswwdfpnp.inf", sizeof(path), path, NULL);

	/* what "devcon install" does */
	set = SetupDiCreateDeviceInfoList(&test_class, NULL);
	CHECK(set != INVALID_HANDLE_VALUE);
	CHECK(SetupDiCreateDeviceInfoA(set, "LswTest", &test_class, NULL, NULL, DICD_GENERATE_ID, &device));
	CHECK(SetupDiSetDeviceRegistryPropertyA(set, &device, SPDRP_HARDWAREID, (const BYTE *)hardware_id,
						sizeof(hardware_id)));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &device));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, path, INSTALLFLAG_FORCE, &reboot));
	CHECK(!reboot);
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &device, SPDRP_DEVICEDESC, NULL, (BYTE *)text, sizeof(text),
						NULL) && !strcmp(text, "LSW test bus"), "%s", text);

	CHECK((n = wait_for(&bus_interface, paths, 2, 1)) == 1, "%d", n);
	bus = open_path(paths[0], 0);
	CHECK(bus != INVALID_HANDLE_VALUE, "%s", paths[0]);
	if (bus != INVALID_HANDLE_VALUE) {
		test_power(bus);
		test_children(bus);
		/* some that are still there when the bus is removed */
		CHECK(control(bus, IOCTL_WDF_PNP_PLUG, 5));
		CHECK((n = wait_for(&child_interface, paths, 1, 1)) == 1, "%d", n);
		CHECK(get_state(bus, IOCTL_WDF_PNP_STATE));
		checks += state.report.checks;
		failures += state.report.failures;
		if (state.report.failures)
			printf("in the driver:\n%s", state.report.text);
		CHECK(state.report.checks > 50, "%lu", state.report.checks);
		CloseHandle(bus);
	}

	CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &device));
	CHECK((n = wait_for(&bus_interface, paths, 2, 0)) == 0, "%d", n);
	CHECK((n = wait_for(&child_interface, paths, 2, 0)) == 0, "%d", n);
	SetupDiDestroyDeviceInfoList(set);
	set = SetupDiGetClassDevsA(NULL, "LSWTEST", NULL, DIGCF_ALLCLASSES);
	for (i = 0; SetupDiEnumDeviceInfo(set, i, &device); i++)
		SetupDiCallClassInstaller(DIF_REMOVE, set, &device);
	SetupDiDestroyDeviceInfoList(set);

	manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	service = OpenServiceA(manager, "lswwdfpnp", SERVICE_ALL_ACCESS);
	CHECK(service != NULL);
	ControlService(service, SERVICE_CONTROL_STOP, &status);
	for (i = 0; i < 100 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; i++)
		Sleep(50);
	CHECK(status.dwCurrentState == SERVICE_STOPPED, "%lu", status.dwCurrentState);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	return finish("wdfpnp");
}
