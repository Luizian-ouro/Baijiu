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

/* the number of devices below the bus in the tree; the instance ID of the one with the serial number gets found */
static ULONG count_children(DEVINST bus, ULONG serial, char *found, ULONG *problems)
{
	ULONG n = 0, status, problem, depth;
	DEVINST child, parent;
	char id[200], *p;
	CONFIGRET ret;

	*problems = 0;
	for (ret = CM_Get_Child(&child, bus, 0); !ret; ret = CM_Get_Sibling(&child, child, 0)) {
		n++;
		CHECK(!CM_Get_Parent(&parent, child, 0) && parent == bus, "%lu %lu", parent, bus);
		CHECK(!CM_Get_Depth(&depth, child, 0) && depth == 2, "%lu", depth);
		CHECK(!CM_Get_Device_IDA(child, id, sizeof(id), 0) && !strnicmp(id, "LSWTEST\\CHILD\\", 14), "%s", id);
		CHECK(!CM_Get_DevNode_Status(&status, &problem, child, 0));
		if (status & DN_HAS_PROBLEM) {
			CHECK(problem == CM_PROB_FAILED_POST_START, "%lu", problem);
			CHECK(!(status & DN_STARTED), "%#lx", status);
			++*problems;
		} else {
			CHECK(!problem, "%lu", problem);
			CHECK((status & (DN_STARTED | DN_DRIVER_LOADED)) == (DN_STARTED | DN_DRIVER_LOADED), "%#lx", status);
		}
		p = strrchr(id, '&') ? strrchr(id, '&') + 1 : strrchr(id, '\\') + 1;
		if (found && strtoul(p, NULL, 10) == serial)
			strcpy(found, id);
	}
	CHECK(ret == CR_NO_SUCH_DEVNODE, "%#lx", ret);
	return n;
}

static void test_children(HANDLE bus, DEVINST bus_node)
{
	char child_id[200] = "";
	ULONG problems;
	DEVINST node;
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
	CHECK((n = count_children(bus_node, 17, child_id, &problems)) == 3 && !problems, "%lu %lu", n, problems);
	CHECK(child_id[0]);
	CHECK(!CM_Locate_DevNodeA(&node, child_id, CM_LOCATE_DEVNODE_NORMAL));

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
	CHECK((n = count_children(bus_node, 0, NULL, &problems)) == 2 && !problems, "%lu %lu", n, problems);
	CHECK((n = CM_Locate_DevNodeA(&node, child_id, CM_LOCATE_DEVNODE_NORMAL)) == CR_NO_SUCH_DEVNODE, "%#lx", n);
	CHECK((n = CM_Locate_DevNodeA(&node, child_id, CM_LOCATE_DEVNODE_PHANTOM)) == CR_SUCCESS, "%#lx", n);
	CHECK((n = CM_Get_DevNode_Status(&i, &serial, node, 0)) == CR_NO_SUCH_DEVNODE, "%#lx", n);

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
	/* it is still there, with a problem */
	for (i = 0; i < 50 && count_children(bus_node, 0, NULL, &problems) == 3 && !problems; i++)
		Sleep(50);
	CHECK((n = count_children(bus_node, 0, NULL, &problems)) == 3 && problems == 1, "%lu %lu", n, problems);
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

static int get_problem(DEVINST node)
{
	ULONG status = 0, problem = 0;

	if (CM_Get_DevNode_Status(&status, &problem, node, 0))
		return -1;
	return status & DN_HAS_PROBLEM ? problem : status & DN_STARTED ? 0 : -2;
}

static int child_works(ULONG expected)
{
	char paths[1][200];
	ULONG serial = 0;
	HANDLE child;
	DWORD n;

	if (find(&child_interface, paths, 1) != 1)
		return 0;
	child = open_path(paths[0], 0);
	CHECK(child != INVALID_HANDLE_VALUE, "%s", paths[0]);
	CHECK(DeviceIoControl(child, IOCTL_WDF_PNP_SERIAL, NULL, 0, &serial, sizeof(serial), &n, NULL));
	CloseHandle(child);
	return serial == expected;
}

/* devices of the bus that stop and start while they are plugged in */
static void test_restart(HANDLE bus, DEVINST bus_node)
{
	CONFIGRET (WINAPI *disable)(DEVINST, ULONG), (WINAPI *enable)(DEVINST, ULONG);
	CONFIGRET (WINAPI *reenumerate)(DEVINST, ULONG);
	CONFIGRET (WINAPI *remove_subtree)(DEVINST, PNP_VETO_TYPE *, WCHAR *, ULONG, ULONG);
	HMODULE mod = LoadLibraryA("cfgmgr32.dll");
	char paths[2][200], id[200] = "";
	PNP_VETO_TYPE veto = 0xcc;
	ULONG problems;
	WCHAR name[200] = L"";
	OVERLAPPED ov = { 0 };
	DEVINST node;
	HANDLE child;
	DWORD n;

	disable = (void *)GetProcAddress(mod, "CM_Disable_DevNode");
	enable = (void *)GetProcAddress(mod, "CM_Enable_DevNode");
	reenumerate = (void *)GetProcAddress(mod, "CM_Reenumerate_DevNode");
	remove_subtree = (void *)GetProcAddress(mod, "CM_Query_And_Remove_SubTreeW");

	CHECK(control(bus, IOCTL_WDF_PNP_PLUG, 9));
	CHECK((n = wait_for(&child_interface, paths, 2, 1)) == 1, "%lu", n);
	CHECK((n = count_children(bus_node, 9, id, &problems)) == 1 && id[0], "%lu", n);
	CHECK(!CM_Locate_DevNodeA(&node, id, 0));
	CHECK(!get_problem(node), "%d", get_problem(node));

	/* a program uses it */
	child = open_path(paths[0], FILE_FLAG_OVERLAPPED);
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	CHECK(!DeviceIoControl(child, IOCTL_WDF_PNP_WAIT, NULL, 0, NULL, 0, NULL, &ov) &&
	      GetLastError() == ERROR_IO_PENDING);
	CHECK((n = disable(node, 0)) == CR_REMOVE_VETOED, "%#lx", n);
	n = remove_subtree(node, &veto, name, 200, 0);
	CHECK(n == CR_REMOVE_VETOED && veto == PNP_VetoOutstandingOpen && name[0], "%#lx, %d", n, veto);
	CHECK(WaitForSingleObject(ov.hEvent, 100) == WAIT_TIMEOUT);
	CHECK(!get_problem(node), "%d", get_problem(node));
	CHECK(child_works(9));
	CHECK(CancelIo(child));
	CHECK(!GetOverlappedResult(child, &ov, &n, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED);
	CloseHandle(child);
	CloseHandle(ov.hEvent);

	CHECK(!(n = disable(node, 0)), "%#lx", n);
	CHECK(get_problem(node) == CM_PROB_DISABLED, "%d", get_problem(node));
	CHECK(!find(&child_interface, paths, 2));
	CHECK(!(n = reenumerate(bus_node, 0)), "%#lx", n);
	CHECK(get_problem(node) == CM_PROB_DISABLED, "%d", get_problem(node));
	CHECK(!(n = enable(node, 0)), "%#lx", n);
	CHECK(!get_problem(node), "%d", get_problem(node));
	CHECK(child_works(9));

	CHECK(!(n = remove_subtree(node, &veto, name, 200, 0)), "%#lx, %d", n, veto);
	CHECK(get_problem(node) == -1, "%d", get_problem(node));
	CHECK(!(n = reenumerate(bus_node, 0)), "%#lx", n);
	CHECK(!get_problem(node), "%d", get_problem(node));
	CHECK(child_works(9));

	/* unplugged while it's stopped */
	CHECK(!(n = disable(node, 0)), "%#lx", n);
	CHECK(control(bus, IOCTL_WDF_PNP_UNPLUG, 9));
	CHECK(get_state(bus, IOCTL_WDF_PNP_STATE));
	CHECK(!(n = reenumerate(bus_node, 0)), "%#lx", n);
	CHECK(get_problem(node) == -1, "%d", get_problem(node));
	CHECK(control(bus, IOCTL_WDF_PNP_PLUG, 9));
	CHECK((n = wait_for(&child_interface, paths, 2, 1)) == 1, "%lu", n);
	CHECK(child_works(9));
	CHECK(control(bus, IOCTL_WDF_PNP_UNPLUG, 9));
	CHECK((n = wait_for(&child_interface, paths, 2, 0)) == 0, "%lu", n);
}

int main(int argc, char **argv)
{
	static const char hardware_id[] = "Root\\LswWdfPnp\0";
	SP_DEVINFO_DATA device = { sizeof(device) };
	char path[MAX_PATH], dir[MAX_PATH], paths[2][200], text[200];
	SERVICE_STATUS status;
	SC_HANDLE manager, service;
	ULONG status_flags, problem;
	BOOL reboot = TRUE;
	HDEVINFO set;
	HANDLE bus;
	FILE *f;
	int i, n;
	char *name = "";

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
		CHECK(!CM_Get_DevNode_Status(&status_flags, &problem, device.DevInst, 0));
		CHECK((status_flags & (DN_STARTED | DN_ROOT_ENUMERATED)) == (DN_STARTED | DN_ROOT_ENUMERATED) && !problem,
		      "%#lx %lu", status_flags, problem);
		test_children(bus, device.DevInst);
		test_restart(bus, device.DevInst);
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
	CHECK((n = CM_Get_DevNode_Status(&status_flags, &problem, device.DevInst, 0)) == CR_NO_SUCH_DEVNODE, "%#x", n);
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

	/* others that look for a driver shouldn't find this one */
	CHECK(!SetupCopyOEMInfA("lswwdfpnp.inf", NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, path, sizeof(path), NULL, &name) &&
	      GetLastError() == ERROR_FILE_EXISTS);
	CHECK(SetupUninstallOEMInfA(name, SUOI_FORCEDELETE, NULL), "%s", name);
	return finish("wdfpnp");
}
