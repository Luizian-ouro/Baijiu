/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Drivers of others for USB devices: a filter that is installed for the class USB and attaches itself to
 * what root hubs report, and a function driver without a framework.  testusb.c has both.  The device comes
 * from tests/usb/device.c as in usb.c, LSW_USB_DEVICE has its Unix path.
 */
#define INITGUID
#include "wintest.h"
#include <setupapi.h>
#include <cfgmgr32.h>
#include <usbiodef.h>
#include <usbioctl.h>
#include <winusb.h>
#include "../usb/device.h"
#include "testusb.h"

#define FILTER "lswusbflt"
#define DRIVER "lswusbdrv"

#ifndef ERROR_NO_SUCH_DEVICE
#define ERROR_NO_SUCH_DEVICE 433
#endif
#ifndef STATUS_CANCELLED
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120)
#endif

DEFINE_GUID(GUID_test, 0x6b1f7ac5, 0x53a8, 0x4a0f, 0x9d, 0x0e, 0x5c, 0x1e, 0x0a, 0x7d, 0x9f, 0x21);
DEFINE_GUID(GUID_driver, 0x6b1f7ac5, 0x53a8, 0x4a0f, 0x9d, 0x0e, 0x5c, 0x1e, 0x0a, 0x7d, 0x9f, 0x31);
DEFINE_GUID(GUID_usb_class, 0x36fc9e60, 0xc465, 0x11cf, 0x80, 0x56, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);

static const char class_key[] = "System\\CurrentControlSet\\Control\\Class\\{36FC9E60-C465-11CF-8056-444553540000}";

static char source_path[MAX_PATH];	/* testusb.c */
static HANDLE filter = INVALID_HANDLE_VALUE, device = INVALID_HANDLE_VALUE;
static struct urb_record records[MAX_RECORDS];
static BYTE data[1000000];

static BOOL plug(const char *command)
{
	char program[MAX_PATH], line[MAX_PATH * 2];
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;

	GetEnvironmentVariableA("LSW_USB_DEVICE", program, sizeof(program));
	snprintf(line, sizeof(line), "\"\\\\?\\unix%s\" %s", program, command);
	if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
		return FALSE;
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return TRUE;
}

static BOOL find_device(const GUID *guid, WCHAR *path, DEVINST *node)
{
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; char buf[1024]; } detail;
	SP_DEVINFO_DATA info = { sizeof(info) };
	HDEVINFO set = SetupDiGetClassDevsW(guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	BOOL found;

	detail.d.cbSize = sizeof(detail.d);
	found = SetupDiEnumDeviceInterfaces(set, NULL, guid, 0, &iface) &&
		SetupDiGetDeviceInterfaceDetailW(set, &iface, &detail.d, sizeof(detail), NULL, &info);
	if (found && path)
		wcscpy(path, detail.d.DevicePath);
	if (found && node)
		*node = info.DevInst;
	SetupDiDestroyDeviceInfoList(set);
	return found;
}

static BOOL wait_device(const GUID *guid, BOOL present)
{
	int i;

	for (i = 0; i < 600; i++) {
		if (find_device(guid, NULL, NULL) == present)
			return TRUE;
		Sleep(50);
	}
	return FALSE;
}

static HANDLE open_device(const GUID *guid)
{
	WCHAR path[512];

	if (!find_device(guid, path, NULL))
		return INVALID_HANDLE_VALUE;
	return CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
			   OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
}

static BOOL is_sequence(const BYTE *buf, ULONG size, BYTE start, BYTE mask)
{
	ULONG i;

	for (i = 0; i < size; i++)
		if ((buf[i] ^ mask) != (BYTE)(start + i))
			return FALSE;
	return TRUE;
}

/* the filter */

static BOOL filter_ioctl(DWORD code, const void *in, DWORD in_size, void *out, DWORD out_size, DWORD *size)
{
	DWORD count;

	return DeviceIoControl(filter, code, (void *)in, in_size, out, out_size, size ? size : &count, NULL);
}

static struct filter_state get_state(void)
{
	struct filter_state state = { 0 };

	CHECK(filter_ioctl(FILTER_GET_STATE, NULL, 0, &state, sizeof(state), NULL));
	return state;
}

static void run_checks(void)
{
	char text[4096] = "";

	CHECK(filter_ioctl(FILTER_GET_REPORT, NULL, 0, text, sizeof(text), NULL));
	CHECK(!text[0], "\n%s", text);
}

static void set_mode(ULONG mode)
{
	CHECK(filter_ioctl(FILTER_SET_MODE, &mode, sizeof(mode), NULL, 0, NULL));
}

static ULONG get_log(void)
{
	DWORD size;

	CHECK(filter_ioctl(FILTER_GET_LOG, NULL, 0, records, sizeof(records), &size));
	return size / sizeof(records[0]);
}

/* the number of requests with these properties since the last get_log(), and the sum of their bytes */
static ULONG count_urbs(ULONG count, USHORT function, BYTE endpoint, LONG status, ULONG *bytes)
{
	ULONG i, found = 0, sum = 0;

	for (i = 0; i < count; i++) {
		if (records[i].function != function || records[i].endpoint != endpoint || records[i].status != status ||
		    records[i].product != TEST_PID_SINGLE)
			continue;
		found++;
		sum += records[i].done;
	}
	if (bytes)
		*bytes = sum;
	return found;
}

/* each service has its own copy, they can't share what is in one */
static void get_driver_path(const char *name, char *path)
{
	GetTempPathA(MAX_PATH, path);
	strcat(path, name);
	strcat(path, ".sys");
}

static void create_driver_service(const char *name)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), service;
	char driver_path[MAX_PATH];

	get_driver_path(name, driver_path);
	CHECK(CopyFileA(source_path, driver_path, FALSE), "%s", source_path);
	service = CreateServiceA(manager, name, name, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START,
				 SERVICE_ERROR_NORMAL, driver_path, NULL, NULL, NULL, NULL, NULL);
	if (!service && GetLastError() == ERROR_SERVICE_EXISTS) {
		service = OpenServiceA(manager, name, SERVICE_ALL_ACCESS);
		ChangeServiceConfigA(service, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, driver_path, NULL,
				     NULL, NULL, NULL, NULL, NULL);
	}
	CHECK(service != NULL);
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
}

static void delete_driver_service(const char *name)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), service;
	char driver_path[MAX_PATH];
	int i;

	service = OpenServiceA(manager, name, SERVICE_ALL_ACCESS);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	/* nothing uses it any more */
	get_driver_path(name, driver_path);
	for (i = 0; i < 50 && !DeleteFileA(driver_path); i++)
		Sleep(100);
	CHECK(GetFileAttributesA(driver_path) == INVALID_FILE_ATTRIBUTES, "%s", driver_path);
}

/* restart the controllers and hubs, so that the filters of their class are there */
static void restart_buses(void)
{
	SP_PROPCHANGE_PARAMS params = { { sizeof(params.ClassInstallHeader), DIF_PROPERTYCHANGE }, DICS_PROPCHANGE,
					DICS_FLAG_GLOBAL };
	SP_DEVINFO_DATA info = { sizeof(info) };
	HDEVINFO set = SetupDiGetClassDevsA(&GUID_usb_class, NULL, NULL, DIGCF_PRESENT);
	int i;

	for (i = 0; SetupDiEnumDeviceInfo(set, i, &info); i++)
		CHECK(SetupDiSetClassInstallParamsA(set, &info, &params.ClassInstallHeader, sizeof(params)) &&
		      SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &info), "%d", i);
	CHECK(i >= 2, "%d controllers and hubs", i);
	SetupDiDestroyDeviceInfoList(set);
}

static void install_filter(void)
{
	static const char value[] = FILTER "\0";
	struct filter_state state;
	HKEY key;
	int i;

	create_driver_service(FILTER);
	CHECK(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, class_key, 0, KEY_ALL_ACCESS | KEY_WOW64_64KEY, &key));
	CHECK(RegQueryValueExA(key, "UpperFilters", NULL, NULL, NULL, NULL) == ERROR_FILE_NOT_FOUND);
	CHECK(!RegSetValueExA(key, "UpperFilters", 0, REG_MULTI_SZ, (const BYTE *)value, sizeof(value)));
	RegCloseKey(key);
	restart_buses();
	for (i = 0; i < 100 && filter == INVALID_HANDLE_VALUE; i++) {
		filter = CreateFileA("\\\\.\\LswUsbFilter", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
		if (filter == INVALID_HANDLE_VALUE)
			Sleep(100);
	}
	CHECK(filter != INVALID_HANDLE_VALUE);
	if (filter == INVALID_HANDLE_VALUE)
		return;
	for (i = 0; i < 100 && !(state = get_state()).root_hubs; i++)
		Sleep(100);
	CHECK(state.root_hubs, "%lu root hubs", state.root_hubs);
	CHECK(!state.children && !state.attached, "%lu, %lu", state.children, state.attached);
	run_checks();
}

/* what the root hub says about itself to drivers is what it says to programs */
static void test_hub(void)
{
	struct filter_state state = get_state();
	USB_NODE_INFORMATION node = { 0 };
	WCHAR path[200];
	HANDLE hub;
	DWORD size;

	CHECK(!wcsnicmp(state.hub_name, L"USB#ROOT_HUB", 12), "%ls", state.hub_name);
	CHECK(!wcsnicmp(state.controller_name, L"\\Device\\USBHCD-", 15), "%ls", state.controller_name);
	CHECK(state.bandwidth == 400000 || state.bandwidth == 12000, "%lu", state.bandwidth);
	swprintf(path, ARRAYSIZE(path), L"\\\\.\\%ls", state.hub_name);
	hub = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(hub != INVALID_HANDLE_VALUE, "%ls", path);
	CHECK(DeviceIoControl(hub, IOCTL_USB_GET_NODE_INFORMATION, &node, sizeof(node), &node, sizeof(node), &size, NULL));
	CHECK(node.u.HubInformation.HubDescriptor.bNumberOfPorts == state.ports && state.ports, "%d, %lu",
	      node.u.HubInformation.HubDescriptor.bNumberOfPorts, state.ports);
	CloseHandle(hub);
	run_checks();
}

static WINUSB_INTERFACE_HANDLE usb;

static BOOL usb_control(BOOL in, BYTE request, WORD value, void *buf, ULONG size)
{
	WINUSB_SETUP_PACKET setup = { in ? 0xc1 : 0x41, request, value, 0, size };
	ULONG count;

	return WinUsb_ControlTransfer(usb, setup, buf, size, &count, NULL) && count == size;
}

static void usb_queue(BYTE request, ULONG size)
{
	CHECK(usb_control(FALSE, request, 0, &size, sizeof(size)));
}

/* another driver uses the device, and the filter sees all of it */
static void test_filter(void)
{
	struct filter_state state;
	ULONG count, bytes, n, timeout = 200;
	BYTE echo[8];

	CHECK(plug("single"));
	CHECK(wait_device(&GUID_test, TRUE));
	state = get_state();
	CHECK(state.children == 1 && state.attached == 1 && state.started == 1, "%lu, %lu, %lu",
	      state.children, state.attached, state.started);
	CHECK(!state.surprised && !state.removed, "%lu, %lu", state.surprised, state.removed);
	run_checks();
	n = get_log();
	CHECK(count_urbs(n, URB_FUNCTION_SELECT_CONFIGURATION, 0, 0, NULL) == 1, "%lu records", n);
	CHECK(count_urbs(n, URB_FUNCTION_GET_DESCRIPTOR_FROM_DEVICE, 0, 0, NULL) >= 1, "%lu records", n);

	device = open_device(&GUID_test);
	CHECK(device != INVALID_HANDLE_VALUE);
	CHECK(WinUsb_Initialize(device, &usb));
	CHECK(usb_control(FALSE, REQUEST_RESTART, 0, NULL, 0));
	get_log();

	/* it sees how much there was */
	usb_queue(REQUEST_SEND_BULK, 3000);
	CHECK(WinUsb_ReadPipe(usb, 0x82, data, 4096, &count, NULL) && count == 3000 && is_sequence(data, 3000, 0, 0));
	CHECK(WinUsb_WritePipe(usb, 0x01, data, 5000, &count, NULL) && count == 5000);
	n = get_log();
	CHECK(count_urbs(n, URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER, 0x82, 0, &bytes) && bytes == 3000, "%lu", bytes);
	CHECK(count_urbs(n, URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER, 0x01, 0, &bytes) && bytes == 5000, "%lu", bytes);
	count = count_urbs(n, URB_FUNCTION_CONTROL_TRANSFER, 0, 0, &bytes);
	if (!count)
		count = count_urbs(n, URB_FUNCTION_CONTROL_TRANSFER_EX, 0, 0, &bytes);
	if (!count)
		count = count_urbs(n, URB_FUNCTION_VENDOR_INTERFACE, 0, 0, &bytes);
	CHECK(count == 1 && bytes == 4, "%lu requests, %lu bytes", count, bytes);

	/* transfers that have been cancelled, too */
	CHECK(WinUsb_SetPipePolicy(usb, 0x82, PIPE_TRANSFER_TIMEOUT, sizeof(timeout), &timeout));
	CHECK(!WinUsb_ReadPipe(usb, 0x82, data, 512, &count, NULL) && GetLastError() == ERROR_SEM_TIMEOUT);
	n = get_log();
	CHECK(count_urbs(n, URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER, 0x82, STATUS_CANCELLED, NULL) == 1, "%lu records", n);
	timeout = 5000;
	CHECK(WinUsb_SetPipePolicy(usb, 0x82, PIPE_TRANSFER_TIMEOUT, sizeof(timeout), &timeout));

	/* what it changes gets to the program */
	set_mode(MODE_CHANGE);
	usb_queue(REQUEST_SEND_BULK, 1000);
	CHECK(WinUsb_ReadPipe(usb, 0x82, data, 4096, &count, NULL) && count == 1000);
	CHECK(is_sequence(data, 1000, (BYTE)3000, 0xff), "%#x %#x", data[0], data[1]);

	/* and what it refuses doesn't get to the device */
	set_mode(MODE_FAIL);
	CHECK(!WinUsb_WritePipe(usb, 0x01, data, 100, &count, NULL) && GetLastError() == ERROR_GEN_FAILURE);
	set_mode(MODE_PASS);
	CHECK(WinUsb_ResetPipe(usb, 0x01));
	CHECK(WinUsb_WritePipe(usb, 0x01, data, 10, &count, NULL) && count == 10);
	{
		struct test_log log = { 0 };

		CHECK(usb_control(TRUE, REQUEST_LOG, 0, &log, sizeof(log)));
		CHECK(log.total == 5010 && log.last_size == 10, "%u bytes, the last %u", log.total, log.last_size);
	}

	/* its own requests, while others use the device */
	CHECK(filter_ioctl(FILTER_ECHO, NULL, 0, echo, sizeof(echo), &count) && count == sizeof(echo), "%lu", count);
	CHECK(echo[0] == 0xc1 && echo[1] == REQUEST_ECHO && echo[2] == sizeof(echo), "%#x %#x", echo[0], echo[1]);

	CHECK(WinUsb_Free(usb));
	CloseHandle(device);
	device = INVALID_HANDLE_VALUE;
	run_checks();

	CHECK(plug("stop"));
	CHECK(wait_device(&GUID_test, FALSE));
	for (n = 0; n < 50 && (state = get_state()).children; n++)
		Sleep(100);
	CHECK(!state.children && !state.pending, "%lu devices, %lu requests", state.children, state.pending);
	CHECK(state.surprised == 1 && state.removed == 1, "%lu, %lu", state.surprised, state.removed);
	run_checks();
}

static void remove_filter(void)
{
	HKEY key;

	CloseHandle(filter);
	CHECK(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, class_key, 0, KEY_ALL_ACCESS | KEY_WOW64_64KEY, &key));
	CHECK(!RegDeleteValueA(key, "UpperFilters"));
	RegCloseKey(key);
	restart_buses();
	filter = CreateFileA("\\\\.\\LswUsbFilter", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(filter == INVALID_HANDLE_VALUE);
	delete_driver_service(FILTER);
}

/* the function driver */

static WCHAR inf_name[MAX_PATH];

static BOOL install_driver(void)
{
	static const char format[] =
		"[Version]\r\nSignature=\"$Windows NT$\"\r\nClass=USBDevice\r\n"
		"ClassGuid={88BAE032-5A81-49f0-BC3D-A4FF138216D6}\r\nProvider=\"LSW\"\r\nDriverVer=01/02/2026,1.2.3.4\r\n"
		"[Manufacturer]\r\n\"LSW\"=Devices,NTx86,NTamd64\r\n"
		"[Devices.NTx86]\r\n\"LSW test device\"=Install,USB\\VID_1209&PID_0001\r\n"
		"[Devices.NTamd64]\r\n\"LSW test device\"=Install,USB\\VID_1209&PID_0001\r\n"
		"[Install]\r\n"
		"[Install.Services]\r\nAddService=" DRIVER ",2,Service\r\n"
		"[Service]\r\nServiceType=1\r\nStartType=3\r\nErrorControl=1\r\nServiceBinary=\"%s\"\r\n";
	WCHAR path[MAX_PATH], *name;
	char inf[2048], driver_path[MAX_PATH];
	HANDLE file;
	DWORD size;
	BOOL ret;

	get_driver_path(DRIVER, driver_path);
	CHECK(CopyFileA(source_path, driver_path, FALSE), "%s", source_path);
	snprintf(inf, sizeof(inf), format, driver_path);
	GetTempPathW(MAX_PATH, path);
	wcscat(path, L"lswusbdrv.inf");
	file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	WriteFile(file, inf, strlen(inf), &size, NULL);
	CloseHandle(file);
	ret = SetupCopyOEMInfW(path, NULL, SPOST_NONE, 0, inf_name, MAX_PATH, NULL, &name);
	CHECK(ret);
	if (ret)
		memmove(inf_name, name, (wcslen(name) + 1) * sizeof(WCHAR));
	DeleteFileW(path);
	return ret;
}

/* so that it's new the next time and gets the best driver */
static void forget_device(void)
{
	CONFIGRET (WINAPI *uninstall_devnode)(DEVINST, ULONG);
	CONFIGRET ret;
	DEVINST node;

	uninstall_devnode = (void *)GetProcAddress(LoadLibraryA("cfgmgr32.dll"), "CM_Uninstall_DevNode");
	ret = CM_Locate_DevNodeW(&node, (WCHAR *)L"USB\\VID_1209&PID_0001\\LSW0001", CM_LOCATE_DEVNODE_PHANTOM);
	if (!ret)
		ret = uninstall_devnode(node, 0);
	CHECK(!ret || ret == CR_NO_SUCH_DEVNODE, "%#lx", ret);
}

static BOOL wait_for(OVERLAPPED *ov, BOOL ret, DWORD *count)
{
	if (!ret && GetLastError() == ERROR_IO_PENDING) {
		if (WaitForSingleObject(ov->hEvent, 10000)) {
			CancelIoEx(device, ov);
			GetOverlappedResult(device, ov, count, TRUE);
			SetLastError(ERROR_TIMEOUT);
			return FALSE;
		}
		return GetOverlappedResult(device, ov, count, FALSE);
	}
	return ret && GetOverlappedResult(device, ov, count, FALSE);
}

static BOOL driver_ioctl(DWORD code, void *in, DWORD in_size, void *out, DWORD out_size, DWORD *count)
{
	OVERLAPPED ov = { .hEvent = CreateEventA(NULL, TRUE, FALSE, NULL) };
	DWORD error, size = 0;
	BOOL ret;

	ret = wait_for(&ov, DeviceIoControl(device, code, in, in_size, out, out_size, NULL, &ov), &size);
	error = GetLastError();
	CloseHandle(ov.hEvent);
	SetLastError(error);
	if (count)
		*count = size;
	return ret;
}

static BOOL transfer(BOOL read, void *buf, DWORD size, DWORD *count)
{
	OVERLAPPED ov = { .hEvent = CreateEventA(NULL, TRUE, FALSE, NULL) };
	DWORD error;
	BOOL ret;

	*count = 0;
	ret = wait_for(&ov, read ? ReadFile(device, buf, size, NULL, &ov) : WriteFile(device, buf, size, NULL, &ov), count);
	error = GetLastError();
	CloseHandle(ov.hEvent);
	SetLastError(error);
	return ret;
}

static BOOL driver_control(BOOL in, BYTE request, WORD value, void *buf, DWORD size, DWORD *count)
{
	struct usb_control req = { 0x41, request, value, 0, 2000 };

	return driver_ioctl(in ? USB_CONTROL_IN : USB_CONTROL_OUT, &req, sizeof(req), buf, size, count);
}

static void queue_data(BYTE request, ULONG size)
{
	DWORD count;

	CHECK(driver_control(FALSE, request, 0, &size, sizeof(size), &count) && count == 4, "%lu bytes", count);
}

static void restart_data(void)
{
	CHECK(driver_control(FALSE, REQUEST_RESTART, 0, NULL, 0, NULL));
}

static void test_info(void)
{
	struct usb_info info = { 0 };
	DWORD count;

	CHECK(driver_ioctl(USB_GET_INFO, NULL, 0, &info, sizeof(info), &count) && count == sizeof(info));
	CHECK(info.vendor == TEST_VID && info.product == TEST_PID_SINGLE, "%04x:%04x", info.vendor, info.product);
	CHECK(info.configurations == 1 && info.interfaces == 1, "%u, %u", info.configurations, info.interfaces);
	CHECK(info.pipes == 3, "%u", info.pipes);
	CHECK(info.endpoints[0] == 0x01 && info.endpoints[1] == 0x82 && info.endpoints[2] == 0x83, "%#x %#x %#x",
	      info.endpoints[0], info.endpoints[1], info.endpoints[2]);
	CHECK(info.types[0] == UsbdPipeTypeBulk && info.types[1] == UsbdPipeTypeBulk &&
	      info.types[2] == UsbdPipeTypeInterrupt, "%u %u %u", info.types[0], info.types[1], info.types[2]);
	CHECK(info.packet_sizes[0] == 512 && info.packet_sizes[1] == 512, "%u %u", info.packet_sizes[0], info.packet_sizes[1]);
	CHECK(!wcscmp(info.serial, L"LSW0001"), "%ls", info.serial);
	CHECK(info.usbdi_version >= 0x500, "%#lx", info.usbdi_version);
	CHECK(info.port_status == (USBD_PORT_ENABLED | USBD_PORT_CONNECTED), "%#lx", info.port_status);
	CHECK(info.hubs == 1, "%lu", info.hubs);
	CHECK(info.address == 1, "port %lu", info.address);
	CHECK(info.high_speed == 1, "%u", info.high_speed);
	CHECK(info.second_frame - info.first_frame >= 18 && info.second_frame - info.first_frame < 2000, "%lu, %lu",
	      info.first_frame, info.second_frame);
}

static void test_control(void)
{
	struct usb_control delay = { 0x41, REQUEST_DELAY, 3000, 0, 300 };
	BYTE buf[256], echo[64] = { 0 };
	DWORD count, time;
	int i;

	for (i = 0; i < 256; i++)
		buf[i] = i * 3;
	CHECK(driver_control(FALSE, REQUEST_STORE, 0, buf, sizeof(buf), &count) && count == 256, "%lu", count);
	memset(buf, 0, sizeof(buf));
	CHECK(driver_control(TRUE, REQUEST_LOAD, 0, buf, sizeof(buf), &count) && count == 256, "%lu", count);
	for (i = 0; i < 256 && buf[i] == (BYTE)(i * 3); i++)
		;
	CHECK(i == 256, "%d", i);
	/* less than there is room for */
	CHECK(driver_control(TRUE, REQUEST_ECHO, 20, echo, sizeof(echo), &count) && count == 20, "%lu", count);
	CHECK(echo[0] == 0xc1 && echo[1] == REQUEST_ECHO && echo[2] == 20 && echo[6] == sizeof(echo), "%#x %#x", echo[0], echo[1]);
	/* an unknown request */
	CHECK(!driver_control(TRUE, 0x77, 0, buf, 10, &count) && GetLastError() == ERROR_GEN_FAILURE);

	/* the driver doesn't wait for ever */
	time = GetTickCount();
	CHECK(!driver_ioctl(USB_CONTROL_IN, &delay, sizeof(delay), buf, 4, &count) && GetLastError() == ERROR_SEM_TIMEOUT);
	time = GetTickCount() - time;
	CHECK(time >= 250 && time < 2500, "%lu ms", time);
	CHECK(driver_control(TRUE, REQUEST_ECHO, 20, echo, sizeof(echo), &count) && count == 20, "%lu", count);
}

static void test_pipes(void)
{
	struct test_log log = { 0 }, sum = { 0 };
	DWORD count;
	int i;

	restart_data();
	driver_control(TRUE, REQUEST_LOG, 0, &log, sizeof(log), NULL);

	/* the driver needs several transfers for this */
	queue_data(REQUEST_SEND_BULK, 300000);
	memset(data, 0, sizeof(data));
	CHECK(transfer(TRUE, data, sizeof(data), &count) && count == 300000, "%lu", count);
	CHECK(is_sequence(data, 300000, 0, 0));
	queue_data(REQUEST_SEND_BULK, 131072);
	CHECK(transfer(TRUE, data, 131072, &count) && count == 131072, "%lu", count);
	CHECK(is_sequence(data, 131072, (BYTE)300000, 0));

	for (i = 0; i < 200000; i++)
		data[i] = i;
	CHECK(transfer(FALSE, data, 200000, &count) && count == 200000, "%lu", count);
	for (i = 0; i < 40 && sum.total < 200000; i++) {
		CHECK(driver_control(TRUE, REQUEST_LOG, 0, &log, sizeof(log), NULL));
		sum.total += log.total;
		sum.count += log.count;
		Sleep(25);
	}
	CHECK(sum.total == 200000 && sum.count == 4, "%u bytes, %u transfers", sum.total, sum.count);

	queue_data(REQUEST_SEND_INTERRUPT, 20);
	CHECK(driver_ioctl(USB_READ_INTERRUPT, NULL, 0, data, 64, &count) && count == 20, "%lu", count);
}

#define READS 8

static void start_reads(OVERLAPPED *ov, HANDLE *events)
{
	int i;

	for (i = 0; i < READS; i++) {
		memset(&ov[i], 0, sizeof(ov[i]));
		ov[i].hEvent = events[i] = CreateEventA(NULL, TRUE, FALSE, NULL);
		CHECK(!ReadFile(device, data + i * 4096, 4096, NULL, &ov[i]) && GetLastError() == ERROR_IO_PENDING, "%d", i);
	}
}

static void end_reads(OVERLAPPED *ov, HANDLE *events, DWORD error, DWORD other)
{
	DWORD count, ret;
	int i;

	ret = WaitForMultipleObjects(READS, events, TRUE, 10000);
	CHECK(!ret, "%lu", ret);
	for (i = 0; i < READS; i++) {
		SetLastError(0);
		CHECK(!GetOverlappedResult(device, &ov[i], &count, FALSE) &&
		      (GetLastError() == error || GetLastError() == other), "%d", i);
		CloseHandle(events[i]);
	}
}

static void test_cancel(void)
{
	HANDLE events[READS];
	OVERLAPPED ov[READS];
	DWORD left, i, count;

	restart_data();
	/* when the request to abort a pipe is done, its transfers are, too */
	for (i = 0; i < 20; i++) {
		start_reads(ov, events);
		left = ~0u;
		CHECK(driver_ioctl(USB_ABORT_READS, NULL, 0, &left, sizeof(left), NULL));
		CHECK(!left, "%lu reads are left", left);
		end_reads(ov, events, ERROR_OPERATION_ABORTED, 0);
	}

	/* the program doesn't want them any more */
	start_reads(ov, events);
	CHECK(CancelIoEx(device, &ov[3]));
	CHECK(!WaitForSingleObject(events[3], 5000));
	CHECK(WaitForSingleObject(events[2], 0) == WAIT_TIMEOUT && WaitForSingleObject(events[4], 0) == WAIT_TIMEOUT);
	CHECK(CancelIo(device));
	end_reads(ov, events, ERROR_OPERATION_ABORTED, 0);

	/* the pipe still works, and in order */
	start_reads(ov, events);
	for (i = 0; i < READS; i++)
		queue_data(REQUEST_SEND_BULK, 700);
	CHECK(!WaitForMultipleObjects(READS, events, TRUE, 10000));
	for (i = 0; i < READS; i++) {
		CHECK(GetOverlappedResult(device, &ov[i], &count, FALSE) && count == 700, "%lu: %lu bytes", i, count);
		CHECK(is_sequence(data + i * 4096, 700, (BYTE)(i * 700), 0), "%lu", i);
		CloseHandle(events[i]);
	}
}

static void test_stall(void)
{
	DWORD count;

	restart_data();
	queue_data(REQUEST_HALT_BULK, 0);
	Sleep(100);
	CHECK(!transfer(TRUE, data, 512, &count) && GetLastError() == ERROR_GEN_FAILURE);
	CHECK(!transfer(TRUE, data, 512, &count) && GetLastError() == ERROR_GEN_FAILURE);
	CHECK(driver_ioctl(USB_RESET_IN_PIPE, NULL, 0, NULL, 0, NULL));
	queue_data(REQUEST_SEND_BULK, 10);
	CHECK(transfer(TRUE, data, 512, &count) && count == 10, "%lu", count);
}

static void test_configuration(void)
{
	ULONG on = 0;
	HANDLE events[READS];
	OVERLAPPED ov[READS];
	DWORD count;

	/* without a configuration there are no pipes */
	start_reads(ov, events);
	CHECK(driver_ioctl(USB_CONFIGURE, &on, sizeof(on), NULL, 0, NULL));
	end_reads(ov, events, ERROR_OPERATION_ABORTED, 0);
	CHECK(!transfer(TRUE, data, 512, &count));
	on = 1;
	CHECK(driver_ioctl(USB_CONFIGURE, &on, sizeof(on), NULL, 0, NULL));
	restart_data();
	queue_data(REQUEST_SEND_BULK, 100);
	CHECK(transfer(TRUE, data, 512, &count) && count == 100, "%lu", count);

	/* the configuration is still there after a reset */
	start_reads(ov, events);
	CHECK(driver_ioctl(USB_RESET_DEVICE, NULL, 0, NULL, 0, NULL));
	end_reads(ov, events, ERROR_OPERATION_ABORTED, 0);
	restart_data();
	queue_data(REQUEST_SEND_BULK, 100);
	CHECK(transfer(TRUE, data, 512, &count) && count == 100, "%lu", count);
}

static void test_function(BOOL filtered)
{
	struct filter_state before = { 0 }, state;
	HANDLE events[READS];
	OVERLAPPED ov[READS];
	ULONG n, bytes;
	DWORD count;

	if (filtered)
		before = get_state();
	CHECK(plug("single"));
	CHECK(wait_device(&GUID_driver, TRUE));
	CHECK(!find_device(&GUID_test, NULL, NULL));
	device = open_device(&GUID_driver);
	CHECK(device != INVALID_HANDLE_VALUE);
	if (device == INVALID_HANDLE_VALUE) {
		plug("stop");
		return;
	}
	RUN(test_info);
	RUN(test_control);
	RUN(test_pipes);
	RUN(test_cancel);
	RUN(test_stall);
	RUN(test_configuration);

	if (filtered) {
		get_log();
		restart_data();
		queue_data(REQUEST_SEND_BULK, 100000);
		CHECK(transfer(TRUE, data, sizeof(data), &count) && count == 100000, "%lu", count);
		n = get_log();
		CHECK(count_urbs(n, URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER, 0x82, 0, &bytes) == 2 && bytes == 100000,
		      "%lu records, %lu bytes", n, bytes);
		run_checks();
	}

	/* pulled out while programs use it */
	start_reads(ov, events);
	CHECK(plug("stop"));
	end_reads(ov, events, ERROR_NO_SUCH_DEVICE, ERROR_OPERATION_ABORTED);
	CHECK(wait_device(&GUID_driver, FALSE));
	CHECK(!transfer(TRUE, data, 512, &count));
	CloseHandle(device);
	device = INVALID_HANDLE_VALUE;
	if (filtered) {
		for (n = 0; n < 50 && (state = get_state()).children; n++)
			Sleep(100);
		CHECK(!state.children && !state.pending, "%lu devices, %lu requests", state.children, state.pending);
		CHECK(state.removed == before.removed + 1, "%lu, %lu", state.removed, before.removed);
		run_checks();
	}
}

static void test_function_filtered(void)
{
	test_function(TRUE);
}

static void test_function_alone(void)
{
	test_function(FALSE);
}

static void remove_driver(void)
{
	forget_device();
	CHECK(SetupUninstallOEMInfW(inf_name, SUOI_FORCEDELETE, NULL), "%ls", inf_name);
	delete_driver_service(DRIVER);
}

int main(int argc, char **argv)
{
	BOOL wow64 = FALSE;
	char *p;

	if (!GetEnvironmentVariableA("LSW_USB_DEVICE", source_path, sizeof(source_path))) {
		printf("skipped: LSW_USB_DEVICE isn't set\n");
		return 0;
	}
	IsWow64Process(GetCurrentProcess(), &wow64);
	GetFullPathNameA(argv[0], sizeof(source_path), source_path, NULL);
	p = strrchr(source_path, '\\');
	strcpy(p + 1, wow64 || sizeof(void *) == 8 ? "testusb64.sys" : "testusb32.sys");

	forget_device();
	RUN(install_filter);
	if (filter != INVALID_HANDLE_VALUE) {
		RUN(test_hub);
		RUN(test_filter);
	}
	forget_device();
	if (install_driver()) {
		if (filter != INVALID_HANDLE_VALUE)
			RUN(test_function_filtered);
		RUN(remove_filter);
		RUN(test_function_alone);
		RUN(remove_driver);
	} else {
		RUN(remove_filter);
	}
	plug("stop");
	return finish("usbdrv");
}
