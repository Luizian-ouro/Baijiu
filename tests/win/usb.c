/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * USB devices, as programs that use WinUSB see them.  The devices come from tests/usb/device.c, whose Unix
 * path is in the variable LSW_USB_DEVICE.
 */
#define INITGUID
#include "wintest.h"
#include <setupapi.h>
#include <cfgmgr32.h>
#include <usbiodef.h>
#include <usbioctl.h>	/* before winusb.h, which defines LowSpeed */
#include <winusb.h>
#include <newdev.h>
#include <devpkey.h>
#include "../usb/device.h"

DEFINE_GUID(GUID_test, 0x6b1f7ac5, 0x53a8, 0x4a0f, 0x9d, 0x0e, 0x5c, 0x1e, 0x0a, 0x7d, 0x9f, 0x21);
DEFINE_GUID(GUID_source, 0x6b1f7ac5, 0x53a8, 0x4a0f, 0x9d, 0x0e, 0x5c, 0x1e, 0x0a, 0x7d, 0x9f, 0x22);
DEFINE_GUID(GUID_pair, 0x6b1f7ac5, 0x53a8, 0x4a0f, 0x9d, 0x0e, 0x5c, 0x1e, 0x0a, 0x7d, 0x9f, 0x23);
DEFINE_GUID(GUID_late, 0x6b1f7ac5, 0x53a8, 0x4a0f, 0x9d, 0x0e, 0x5c, 0x1e, 0x0a, 0x7d, 0x9f, 0x24);
DEFINE_GUID(GUID_usbdevice_class, 0x88bae032, 0x5a81, 0x49f0, 0xbc, 0x3d, 0xa4, 0xff, 0x13, 0x82, 0x16, 0xd6);

static WINUSB_INTERFACE_HANDLE usb;
static HANDLE device;
static ULONG packet_size;	/* of the bulk pipes */
static BYTE pipes[3];
#define PIPE_OUT pipes[0]
#define PIPE_IN  pipes[1]
#define PIPE_INT pipes[2]

static BOOL plug(const char *command)
{
	char program[MAX_PATH], line[MAX_PATH * 2];
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;

	if (!GetEnvironmentVariableA("LSW_USB_DEVICE", program, sizeof(program)))
		return FALSE;
	snprintf(line, sizeof(line), "\"\\\\?\\unix%s\" %s", program, command);
	if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		printf("can't run %s, error %lu\n", line, GetLastError());
		return FALSE;
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return TRUE;
}

static BOOL find_device(const GUID *guid, WCHAR *path, SP_DEVINFO_DATA *info, HDEVINFO *ret)
{
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; char buf[1024]; } detail;
	SP_DEVINFO_DATA data = { sizeof(data) };
	HDEVINFO set = SetupDiGetClassDevsW(guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	BOOL found;

	detail.d.cbSize = sizeof(detail.d);
	found = SetupDiEnumDeviceInterfaces(set, NULL, guid, 0, &iface) &&
		SetupDiGetDeviceInterfaceDetailW(set, &iface, &detail.d, sizeof(detail), NULL, &data);
	if (found && path)
		wcscpy(path, detail.d.DevicePath);
	if (found && info)
		*info = data;
	if (found && ret)
		*ret = set;
	else
		SetupDiDestroyDeviceInfoList(set);
	return found;
}

static BOOL wait_device(const GUID *guid, BOOL present)
{
	int i;

	for (i = 0; i < 600; i++) {
		if (find_device(guid, NULL, NULL, NULL) == present)
			return TRUE;
		Sleep(50);
	}
	return FALSE;
}

static HANDLE open_path(const WCHAR *path)
{
	return CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
			   OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
}

static BOOL open_usb(const GUID *guid)
{
	WCHAR path[512];
	int i;

	if (!find_device(guid, path, NULL, NULL))
		return FALSE;
	device = open_path(path);
	CHECK(device != INVALID_HANDLE_VALUE);
	if (device == INVALID_HANDLE_VALUE)
		return FALSE;
	usb = NULL;
	CHECK(WinUsb_Initialize(device, &usb));
	if (!usb || guid != &GUID_test)
		return usb != NULL;
	for (i = 0; i < 3; i++) {
		WINUSB_PIPE_INFORMATION pipe = { 0 };

		CHECK(WinUsb_QueryPipe(usb, 0, i, &pipe), "%d", i);
		pipes[i] = pipe.PipeId;
		if (!i)
			packet_size = pipe.MaximumPacketSize;
	}
	return TRUE;
}

static void close_usb(void)
{
	CHECK(WinUsb_Free(usb));
	CloseHandle(device);
}

/* requests for the test device */

static WINUSB_SETUP_PACKET setup_packet(BOOL in, BYTE request, WORD value, WORD length)
{
	WINUSB_SETUP_PACKET setup = { in ? 0xc1 : 0x41, request, value, 0, length };
	return setup;
}

static BOOL control(BOOL in, BYTE request, WORD value, void *buf, ULONG size, ULONG *done)
{
	ULONG count;

	return WinUsb_ControlTransfer(usb, setup_packet(in, request, value, size), buf, size,
				      done ? done : &count, NULL);
}

static void restart(void)
{
	CHECK(control(FALSE, REQUEST_RESTART, 0, NULL, 0, NULL));
}

static void queue_data(BYTE request, ULONG size)
{
	CHECK(control(FALSE, request, 0, &size, sizeof(size), NULL));
}

static struct test_log get_log(unsigned int total)
{
	struct test_log log, sum = { 0 };
	int i;

	for (i = 0; i < 40; i++) {
		CHECK(control(TRUE, REQUEST_LOG, 0, &log, sizeof(log), NULL));
		sum.count += log.count;
		sum.total += log.total;
		if (log.count) {
			sum.last_size = log.last_size;
			sum.sum = log.sum;
		}
		if (sum.total >= total)
			break;
		Sleep(25);
	}
	return sum;
}

static void set_policy(BYTE pipe, ULONG type, ULONG value)
{
	UCHAR byte = value;

	if (type == PIPE_TRANSFER_TIMEOUT)
		CHECK(WinUsb_SetPipePolicy(usb, pipe, type, sizeof(value), &value), "pipe %#x", pipe);
	else
		CHECK(WinUsb_SetPipePolicy(usb, pipe, type, sizeof(byte), &byte), "pipe %#x, policy %lu", pipe, type);
}

static BOOL is_sequence(const BYTE *buf, ULONG size, BYTE start)
{
	ULONG i;

	for (i = 0; i < size; i++)
		if (buf[i] != (BYTE)(start + i))
			return FALSE;
	return TRUE;
}

/* tests */

static BOOL has_string(const WCHAR *list, const WCHAR *str)
{
	for (; *list; list += wcslen(list) + 1)
		if (!wcsicmp(list, str))
			return TRUE;
	return FALSE;
}

static void test_properties(void)
{
	WCHAR buf[1024], path[512], name[64];
	SP_DEVINFO_DATA info;
	DWORD value, type, size;
	DEVINST parent;
	HDEVINFO set;
	char bufA[64];
	HKEY key;

	if (!find_device(&GUID_test, path, &info, &set)) {
		CHECK(0, "no device");
		return;
	}
	CHECK(!wcsnicmp(path, L"\\\\?\\usb#vid_1209&pid_0001#lsw0001#{", 34), "%ls", path);
	CHECK(IsEqualGUID(&info.ClassGuid, &GUID_usbdevice_class));

	CHECK(SetupDiGetDeviceInstanceIdW(set, &info, buf, ARRAYSIZE(buf), NULL));
	CHECK(!wcsicmp(buf, L"USB\\VID_1209&PID_0001\\LSW0001"), "%ls", buf);

	memset(buf, 0, sizeof(buf));
	CHECK(SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_HARDWAREID, &type, (BYTE *)buf, sizeof(buf), NULL));
	CHECK(type == REG_MULTI_SZ, "%lu", type);
	CHECK(has_string(buf, L"USB\\VID_1209&PID_0001&REV_0123") && has_string(buf, L"USB\\VID_1209&PID_0001"));
	memset(buf, 0, sizeof(buf));
	CHECK(SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_COMPATIBLEIDS, &type, (BYTE *)buf, sizeof(buf), NULL));
	CHECK(has_string(buf, L"USB\\MS_COMP_WINUSB"));
	CHECK(has_string(buf, L"USB\\Class_FF&SubClass_00&Prot_00") && has_string(buf, L"USB\\Class_FF"));
	CHECK(SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_SERVICE, &type, (BYTE *)buf, sizeof(buf), NULL));
	CHECK(!wcsicmp(buf, L"WinUSB"), "%ls", buf);

	size = 0;
	CHECK(SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_ENUMERATOR_NAME, &type, (BYTE *)buf, sizeof(buf), &size));
	CHECK(!wcscmp(buf, L"USB") && type == REG_SZ && size == 8, "%ls, type %lu, size %lu", buf, type, size);
	CHECK(SetupDiGetDeviceRegistryPropertyA(set, &info, SPDRP_ENUMERATOR_NAME, &type, (BYTE *)bufA, sizeof(bufA), &size));
	CHECK(!strcmp(bufA, "USB") && size == 4, "%s, size %lu", bufA, size);
	CHECK(!SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_ENUMERATOR_NAME, &type, NULL, 0, &size));
	CHECK(GetLastError() == ERROR_INSUFFICIENT_BUFFER && size == 8, "size %lu", size);

	CHECK(SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_INSTALL_STATE, &type, (BYTE *)&value, sizeof(value), NULL));
	CHECK(!value && type == REG_DWORD, "%lu, type %lu", value, type);
	CHECK(SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_ADDRESS, &type, (BYTE *)&value, sizeof(value), NULL));
	CHECK(value >= 1 && value <= 127 && type == REG_DWORD, "%lu, type %lu", value, type);
	CHECK(SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_LOCATION_INFORMATION, &type, (BYTE *)buf, sizeof(buf), NULL));
	swprintf(name, ARRAYSIZE(name), L"Port_#%04lu.Hub_#", value);
	CHECK(!wcsncmp(buf, name, wcslen(name)), "%ls", buf);

	/* the same in other words */
	size = sizeof(value);
	CHECK(!CM_Get_DevNode_Registry_PropertyW(info.DevInst, CM_DRP_INSTALL_STATE, &type, &value, &size, 0));
	CHECK(!value && size == 4, "%lu, size %lu", value, size);
	size = 0;
	CHECK(CM_Get_DevNode_Registry_PropertyW(info.DevInst, CM_DRP_SERVICE, &type, NULL, &size, 0) == CR_BUFFER_SMALL);
	CHECK(size == 14 && type == REG_SZ, "size %lu, type %lu", size, type);
	size = sizeof(bufA);
	CHECK(!CM_Get_DevNode_Registry_PropertyA(info.DevInst, CM_DRP_SERVICE, &type, bufA, &size, 0));
	CHECK(!stricmp(bufA, "WinUSB") && size == 7, "%s, size %lu", bufA, size);
	size = sizeof(bufA);
	CHECK(CM_Get_DevNode_Registry_PropertyA(info.DevInst, CM_DRP_FRIENDLYNAME, &type, bufA, &size, 0) == CR_NO_SUCH_VALUE);

	key = SetupDiOpenDevRegKey(set, &info, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
	CHECK(key != INVALID_HANDLE_VALUE);
	size = sizeof(buf);
	CHECK(!RegQueryValueExW(key, L"DeviceInterfaceGUID", NULL, &type, (BYTE *)buf, &size));
	CHECK(type == REG_SZ && !wcsicmp(buf, L"" TEST_GUID), "type %lu", type);
	RegCloseKey(key);

	/* there is a hub, and a controller above it */
	CHECK(!CM_Get_Parent(&parent, info.DevInst, 0));
	CHECK(!CM_Get_Device_IDW(parent, buf, ARRAYSIZE(buf), 0));
	CHECK(!wcsnicmp(buf, L"USB\\ROOT_HUB", 12), "%ls", buf);
	size = sizeof(buf);
	CHECK(!CM_Get_DevNode_Registry_PropertyW(parent, CM_DRP_CLASS, &type, buf, &size, 0));
	CHECK(!wcsicmp(buf, L"USB"), "%ls", buf);
	CHECK(!CM_Get_Parent(&parent, parent, 0));
	CHECK(!CM_Get_Device_IDW(parent, buf, ARRAYSIZE(buf), 0));
	CHECK(!wcsnicmp(buf, L"PCI\\VEN_", 8) || !wcsnicmp(buf, L"ACPI\\", 5), "%ls", buf);
	SetupDiDestroyDeviceInfoList(set);
}

/* ask the hub about its ports */
static void test_hub(void)
{
	struct { USB_NODE_CONNECTION_INFORMATION_EX info; USB_PIPE_INFO pipes[30]; } conn;
	struct { USB_DESCRIPTOR_REQUEST req; BYTE data[1024]; } desc;
	USB_NODE_INFORMATION node = { UsbHub };
	const USB_DEVICE_DESCRIPTOR *dev = &conn.info.DeviceDescriptor;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; char buf[1024]; } detail;
	HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_USB_HUB, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	DWORD i, port, size, hubs = 0, found = 0;
	HANDLE hub;

	for (i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &GUID_DEVINTERFACE_USB_HUB, i, &iface); i++) {
		detail.d.cbSize = sizeof(detail.d);
		CHECK(SetupDiGetDeviceInterfaceDetailW(set, &iface, &detail.d, sizeof(detail), NULL, NULL));
		hub = CreateFileW(detail.d.DevicePath, GENERIC_WRITE, FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(hub != INVALID_HANDLE_VALUE, "%ls", detail.d.DevicePath);
		hubs++;
		CHECK(DeviceIoControl(hub, IOCTL_USB_GET_NODE_INFORMATION, &node, sizeof(node), &node, sizeof(node), &size, NULL));
		CHECK(node.u.HubInformation.HubDescriptor.bNumberOfPorts, "no ports");
		for (port = 1; port <= node.u.HubInformation.HubDescriptor.bNumberOfPorts; port++) {
			memset(&conn, 0, sizeof(conn));
			conn.info.ConnectionIndex = port;
			CHECK(DeviceIoControl(hub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX, &conn, sizeof(conn),
					      &conn, sizeof(conn), &size, NULL), "port %lu", port);
			if (conn.info.ConnectionStatus != DeviceConnected || dev->idVendor != TEST_VID)
				continue;
			found++;
			CHECK(dev->idProduct == TEST_PID_SINGLE && dev->bcdDevice == 0x123, "%#x", dev->idProduct);
			CHECK(conn.info.CurrentConfigurationValue == 1, "%u", conn.info.CurrentConfigurationValue);
			CHECK(conn.info.DeviceAddress && !conn.info.DeviceIsHub, "address %u", conn.info.DeviceAddress);

			memset(&desc, 0, sizeof(desc));
			desc.req.ConnectionIndex = port;
			desc.req.SetupPacket.wValue = USB_CONFIGURATION_DESCRIPTOR_TYPE << 8;
			desc.req.SetupPacket.wLength = sizeof(desc.data);
			CHECK(DeviceIoControl(hub, IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION, &desc, sizeof(desc),
					      &desc, sizeof(desc), &size, NULL));
			CHECK(size > sizeof(desc.req) + 9 && desc.data[0] == 9 && desc.data[1] == USB_CONFIGURATION_DESCRIPTOR_TYPE,
			      "size %lu, %02x %02x", size, desc.data[0], desc.data[1]);
		}
		CloseHandle(hub);
	}
	CHECK(hubs && found == 1, "%lu hubs, found %lu times", hubs, found);
	SetupDiDestroyDeviceInfoList(set);
}

static void test_open(void)
{
	WINUSB_INTERFACE_HANDLE handle;
	WCHAR path[512];
	HANDLE other;

	CHECK(find_device(&GUID_test, path, NULL, NULL));
	device = open_path(path);
	CHECK(device != INVALID_HANDLE_VALUE);
	/* only one program can have it */
	other = open_path(path);
	CHECK(other == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);

	CHECK(!WinUsb_Initialize(INVALID_HANDLE_VALUE, &handle) && GetLastError() == ERROR_INVALID_HANDLE);
	CHECK(WinUsb_Initialize(device, &handle));
	CHECK(!WinUsb_GetAssociatedInterface(handle, 0, &usb) && GetLastError() == ERROR_NO_MORE_ITEMS);
	CHECK(WinUsb_Free(handle));
	CHECK(!WinUsb_Free(NULL) && GetLastError() == ERROR_INVALID_HANDLE);
	CloseHandle(device);

	other = open_path(path);
	CHECK(other != INVALID_HANDLE_VALUE);
	CloseHandle(other);
}

static void test_descriptors(void)
{
	USB_CONFIGURATION_DESCRIPTOR *config;
	USB_INTERFACE_DESCRIPTOR iface, *ptr;
	USB_DEVICE_DESCRIPTOR dev;
	WINUSB_PIPE_INFORMATION pipe;
	ULONG size;
	BYTE buf[512];
	UCHAR speed, setting;

	CHECK(WinUsb_GetDescriptor(usb, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, (BYTE *)&dev, sizeof(dev), &size));
	CHECK(size == 18 && dev.idVendor == TEST_VID && dev.idProduct == TEST_PID_SINGLE, "size %lu", size);
	CHECK(WinUsb_GetDescriptor(usb, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, buf, sizeof(buf), &size));
	config = (USB_CONFIGURATION_DESCRIPTOR *)buf;
	CHECK(size == config->wTotalLength && config->bNumInterfaces == 1, "size %lu", size);
	ptr = WinUsb_ParseConfigurationDescriptor(config, config, 0, 0, -1, -1, -1);
	CHECK(ptr && ptr->bNumEndpoints == 3);
	ptr = WinUsb_ParseConfigurationDescriptor(config, config, 1, -1, -1, -1, -1);
	CHECK(!ptr);
	ptr = (void *)WinUsb_ParseDescriptors(config, config->wTotalLength, config, USB_ENDPOINT_DESCRIPTOR_TYPE);
	CHECK(ptr && ((USB_ENDPOINT_DESCRIPTOR *)ptr)->bEndpointAddress == PIPE_OUT);

	CHECK(WinUsb_GetDescriptor(usb, USB_STRING_DESCRIPTOR_TYPE, dev.iSerialNumber, 0x409, buf, sizeof(buf), &size));
	CHECK(size == 16 && !memcmp(buf + 2, L"" TEST_SERIAL, 14), "size %lu", size);
	CHECK(!WinUsb_GetDescriptor(usb, USB_STRING_DESCRIPTOR_TYPE, 99, 0x409, buf, sizeof(buf), &size));
	CHECK(GetLastError() == ERROR_GEN_FAILURE);

	CHECK(WinUsb_QueryInterfaceSettings(usb, 0, &iface));
	CHECK(iface.bNumEndpoints == 3 && iface.bInterfaceClass == 0xff, "%u endpoints", iface.bNumEndpoints);
	CHECK(!WinUsb_QueryInterfaceSettings(usb, 1, &iface) && GetLastError() == ERROR_NO_MORE_ITEMS);
	CHECK(WinUsb_GetCurrentAlternateSetting(usb, &setting) && !setting);
	CHECK(WinUsb_SetCurrentAlternateSetting(usb, 0));

	CHECK(WinUsb_QueryPipe(usb, 0, 0, &pipe));
	CHECK(!(pipe.PipeId & 0x80) && pipe.PipeType == UsbdPipeTypeBulk, "%#x, type %d", pipe.PipeId, pipe.PipeType);
	CHECK(WinUsb_QueryPipe(usb, 0, 1, &pipe));
	CHECK((pipe.PipeId & 0x80) && pipe.PipeType == UsbdPipeTypeBulk, "%#x, type %d", pipe.PipeId, pipe.PipeType);
	CHECK(WinUsb_QueryPipe(usb, 0, 2, &pipe));
	CHECK((pipe.PipeId & 0x80) && pipe.PipeType == UsbdPipeTypeInterrupt && pipe.MaximumPacketSize == 32,
	      "%#x, type %d, size %u", pipe.PipeId, pipe.PipeType, pipe.MaximumPacketSize);
	CHECK(!WinUsb_QueryPipe(usb, 0, 3, &pipe) && GetLastError() == ERROR_NO_MORE_ITEMS);

	size = sizeof(speed);
	CHECK(WinUsb_QueryDeviceInformation(usb, DEVICE_SPEED, &size, &speed));
	CHECK(speed == (packet_size >= 512 ? HighSpeed : LowSpeed), "speed %u", speed);
}

static void test_policies(void)
{
	const struct { BYTE pipe; ULONG type, value; } defaults[] = {
		{ 0, PIPE_TRANSFER_TIMEOUT, 5000 }, { PIPE_IN, PIPE_TRANSFER_TIMEOUT, 0 }, { PIPE_IN, SHORT_PACKET_TERMINATE, 0 },
		{ PIPE_IN, AUTO_CLEAR_STALL, 0 }, { PIPE_IN, IGNORE_SHORT_PACKETS, 0 }, { PIPE_IN, ALLOW_PARTIAL_READS, 1 },
		{ PIPE_IN, AUTO_FLUSH, 0 }, { PIPE_IN, RAW_IO, 0 }, { PIPE_OUT, SHORT_PACKET_TERMINATE, 0 },
	};
	ULONG i, value, size;
	UCHAR byte;

	for (i = 0; i < ARRAYSIZE(defaults); i++) {
		value = 0;
		size = defaults[i].type == PIPE_TRANSFER_TIMEOUT ? sizeof(ULONG) : sizeof(UCHAR);
		CHECK(WinUsb_GetPipePolicy(usb, defaults[i].pipe, defaults[i].type, &size, &value), "%lu", i);
		CHECK(value == defaults[i].value, "%lu: %lu", i, value);
	}
	size = 4;
	CHECK(WinUsb_GetPipePolicy(usb, PIPE_IN, MAXIMUM_TRANSFER_SIZE, &size, &value));
	CHECK(value >= 65536 && !(value % packet_size), "%lu", value);
	size = 1;
	CHECK(!WinUsb_GetPipePolicy(usb, PIPE_IN, PIPE_TRANSFER_TIMEOUT, &size, &value) && GetLastError() == ERROR_INSUFFICIENT_BUFFER);
	CHECK(!WinUsb_GetPipePolicy(usb, 0x99, RAW_IO, &size, &value) && GetLastError() == ERROR_INVALID_PARAMETER);
	byte = 1;
	CHECK(!WinUsb_SetPipePolicy(usb, 0x99, RAW_IO, 1, &byte) && GetLastError() == ERROR_INVALID_PARAMETER);

	size = 1;
	CHECK(WinUsb_GetPowerPolicy(usb, AUTO_SUSPEND, &size, &byte));
	byte = 0;
	CHECK(WinUsb_SetPowerPolicy(usb, AUTO_SUSPEND, 1, &byte));
	byte = 1;
	CHECK(WinUsb_GetPowerPolicy(usb, AUTO_SUSPEND, &size, &byte) && !byte);
}

static void test_control(void)
{
	ULONG i, count, size;
	OVERLAPPED ov = { 0 };
	BYTE buf[4096], in[4096];
	double start;

	for (size = 8; size <= 1024; size += 61) {
		memset(buf, 0xcc, sizeof(buf));
		CHECK(control(TRUE, REQUEST_ECHO, size, buf, 2048, &count), "size %lu", size);
		CHECK(count == size, "size %lu, got %lu", size, count);
		CHECK(buf[0] == 0xc1 && buf[1] == REQUEST_ECHO && *(WORD *)(buf + 2) == size && !buf[4] && *(WORD *)(buf + 6) == 2048,
		      "%02x %02x", buf[0], buf[1]);
		CHECK(is_sequence(buf + 8, size - 8, 8) && buf[size] == 0xcc, "size %lu", size);
	}

	for (i = 0; i < sizeof(buf); i++)
		buf[i] = i * 7;
	CHECK(control(FALSE, REQUEST_STORE, 0, buf, 3000, &count));
	CHECK(count == 3000, "%lu", count);
	memset(in, 0, sizeof(in));
	CHECK(control(TRUE, REQUEST_LOAD, 0, in, sizeof(in), &count));
	CHECK(count == 3000 && !memcmp(buf, in, count), "%lu", count);

	/* requests that the device doesn't know */
	CHECK(!control(TRUE, 0x77, 0, buf, 16, &count) && GetLastError() == ERROR_GEN_FAILURE);
	CHECK(!control(FALSE, 0x77, 0, NULL, 0, &count) && GetLastError() == ERROR_GEN_FAILURE);
	CHECK(control(TRUE, REQUEST_ECHO, 8, buf, 8, &count) && count == 8);

	ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	start = seconds();
	CHECK(!WinUsb_ControlTransfer(usb, setup_packet(TRUE, REQUEST_DELAY, 300, 64), buf, 64, NULL, &ov));
	CHECK(GetLastError() == ERROR_IO_PENDING);
	CHECK(seconds() - start < 0.25, "%.3f s", seconds() - start);
	CHECK(WinUsb_GetOverlappedResult(usb, &ov, &count, TRUE));
	CHECK(count == 64 && buf[0] == 0x5a && buf[63] == 0x5a, "%lu", count);
	CHECK(seconds() - start > 0.28, "%.3f s", seconds() - start);
	CloseHandle(ov.hEvent);

	set_policy(0, PIPE_TRANSFER_TIMEOUT, 200);
	start = seconds();
	CHECK(!control(TRUE, REQUEST_DELAY, 1500, buf, 64, &count) && GetLastError() == ERROR_SEM_TIMEOUT);
	CHECK(seconds() - start > 0.18 && seconds() - start < 1.2, "%.3f s", seconds() - start);
	set_policy(0, PIPE_TRANSFER_TIMEOUT, 5000);
	Sleep(1500);
	CHECK(control(TRUE, REQUEST_ECHO, 8, buf, 8, &count) && count == 8);
}

static void test_read(void)
{
	static BYTE buf[300000];
	OVERLAPPED ov[8];
	ULONG count, i;
	double start;

	restart();
	set_policy(PIPE_IN, PIPE_TRANSFER_TIMEOUT, 5000);

	queue_data(REQUEST_SEND_BULK, 100);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL));
	CHECK(count == 100 && is_sequence(buf, 100, 0), "%lu", count);

	/* what the program has no room for is for the next request */
	queue_data(REQUEST_SEND_BULK, 100);
	memset(buf, 0xcc, 200);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 30, &count, NULL));
	CHECK(count == 30 && is_sequence(buf, 30, 100) && buf[30] == 0xcc, "%lu", count);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 30, &count, NULL));
	CHECK(count == 30 && is_sequence(buf, 30, 130) && buf[30] == 0xcc, "%lu", count);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 200, &count, NULL));
	CHECK(count == 40 && is_sequence(buf, 40, 160) && buf[40] == 0xcc, "%lu", count);

	queue_data(REQUEST_SEND_BULK, 100);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 30, &count, NULL) && count == 30);
	CHECK(WinUsb_FlushPipe(usb, PIPE_IN));
	queue_data(REQUEST_SEND_BULK, 10);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL));
	CHECK(count == 10 && is_sequence(buf, 10, 44), "%lu, %u", count, buf[0]);

	set_policy(PIPE_IN, AUTO_FLUSH, 1);
	queue_data(REQUEST_SEND_BULK, 100);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 30, &count, NULL) && count == 30);
	queue_data(REQUEST_SEND_BULK, 10);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL));
	CHECK(count == 10 && is_sequence(buf, 10, 154), "%lu, %u", count, buf[0]);
	set_policy(PIPE_IN, AUTO_FLUSH, 0);

	/* or it is an error */
	set_policy(PIPE_IN, ALLOW_PARTIAL_READS, 0);
	queue_data(REQUEST_SEND_BULK, 100);
	CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf, 30, &count, NULL));
	set_policy(PIPE_IN, ALLOW_PARTIAL_READS, 1);

	restart();
	set_policy(PIPE_IN, IGNORE_SHORT_PACKETS, 1);
	queue_data(REQUEST_SEND_BULK, 100);
	queue_data(REQUEST_SEND_BULK, 300);
	queue_data(REQUEST_SEND_BULK, 700);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 1100, &count, NULL));
	CHECK(count == 1100 && is_sequence(buf, 1100, 0), "%lu", count);
	set_policy(PIPE_IN, IGNORE_SHORT_PACKETS, 0);

	restart();
	queue_data(REQUEST_SEND_BULK, 250000);
	memset(buf, 0, sizeof(buf));
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, sizeof(buf), &count, NULL));
	CHECK(count == 250000 && is_sequence(buf, count, 0), "%lu", count);

	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 0, &count, NULL) && !count);

	/* nothing comes */
	set_policy(PIPE_IN, PIPE_TRANSFER_TIMEOUT, 200);
	start = seconds();
	CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL) && GetLastError() == ERROR_SEM_TIMEOUT);
	CHECK(seconds() - start > 0.18 && seconds() - start < 2, "%.3f s", seconds() - start);
	set_policy(PIPE_IN, PIPE_TRANSFER_TIMEOUT, 0);

	/* several requests at the same time */
	restart();
	memset(ov, 0, sizeof(ov));
	memset(buf, 0, sizeof(buf));
	for (i = 0; i < 8; i++) {
		ov[i].hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
		CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf + i * packet_size, packet_size - (i & 1), NULL, &ov[i]), "%lu", i);
		CHECK(GetLastError() == ERROR_IO_PENDING, "%lu", i);
	}
	for (i = 0; i < 8; i++)
		queue_data(REQUEST_SEND_BULK, 60);
	for (i = 0; i < 8; i++) {
		CHECK(WinUsb_GetOverlappedResult(usb, &ov[i], &count, TRUE), "%lu", i);
		CHECK(count == 60 && is_sequence(buf + i * packet_size, 60, i * 60), "%lu: %lu", i, count);
	}

	/* cancel them */
	for (i = 0; i < 8; i++)
		CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf + i * packet_size, packet_size - (i & 1), NULL, &ov[i]), "%lu", i);
	CHECK(CancelIoEx(device, &ov[5]));
	CHECK(!WinUsb_GetOverlappedResult(usb, &ov[5], &count, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED);
	CHECK(CancelIoEx(device, &ov[0]));
	CHECK(!WinUsb_GetOverlappedResult(usb, &ov[0], &count, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED);
	CHECK(!WinUsb_GetOverlappedResult(usb, &ov[1], &count, FALSE) && GetLastError() == ERROR_IO_INCOMPLETE);
	CHECK(WinUsb_AbortPipe(usb, PIPE_IN));
	for (i = 1; i < 8; i++) {
		if (i == 5)
			continue;
		CHECK(!WinUsb_GetOverlappedResult(usb, &ov[i], &count, FALSE) && GetLastError() == ERROR_OPERATION_ABORTED, "%lu", i);
	}
	restart();
	queue_data(REQUEST_SEND_BULK, 60);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL));
	CHECK(count == 60 && is_sequence(buf, 60, 0), "%lu, %u", count, buf[0]);
	for (i = 0; i < 8; i++)
		CloseHandle(ov[i].hEvent);
}

static void test_raw(void)
{
	static BYTE buf[65536];
	OVERLAPPED ov[4] = { { 0 } };
	ULONG count, i;

	restart();
	set_policy(PIPE_IN, RAW_IO, 1);
	CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf, 100, &count, NULL) && GetLastError() == ERROR_INVALID_PARAMETER);
	for (i = 0; i < 4; i++) {
		ov[i].hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
		CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf + i * 16384, 16384, NULL, &ov[i]) && GetLastError() == ERROR_IO_PENDING, "%lu", i);
	}
	queue_data(REQUEST_SEND_BULK, 65536);
	for (i = 0; i < 4; i++) {
		CHECK(WinUsb_GetOverlappedResult(usb, &ov[i], &count, TRUE), "%lu", i);
		CHECK(count == 16384, "%lu: %lu", i, count);
		CloseHandle(ov[i].hEvent);
	}
	CHECK(is_sequence(buf, sizeof(buf), 0));
	set_policy(PIPE_IN, RAW_IO, 0);
}

static void test_write(void)
{
	static BYTE buf[200000];
	struct test_log log;
	ULONG count, i, sum;

	for (i = 0; i < sizeof(buf); i++)
		buf[i] = i ^ (i >> 8);
	get_log(0);

	CHECK(WinUsb_WritePipe(usb, PIPE_OUT, buf, 100, &count, NULL) && count == 100, "%lu", count);
	log = get_log(100);
	for (i = sum = 0; i < 100; i++)
		sum = sum * 31 + buf[i];
	CHECK(log.count == 1 && log.last_size == 100 && log.sum == sum, "%u transfers, size %u", log.count, log.last_size);

	/* the device can't know that this is the end */
	CHECK(WinUsb_WritePipe(usb, PIPE_OUT, buf, packet_size, &count, NULL) && count == packet_size, "%lu", count);
	Sleep(200);
	log = get_log(0);
	CHECK(!log.count, "%u transfers, size %u", log.count, log.last_size);
	CHECK(WinUsb_WritePipe(usb, PIPE_OUT, buf, 10, &count, NULL) && count == 10, "%lu", count);
	log = get_log(packet_size + 10);
	CHECK(log.count == 1 && log.last_size == packet_size + 10, "%u transfers, size %u", log.count, log.last_size);

	set_policy(PIPE_OUT, SHORT_PACKET_TERMINATE, 1);
	CHECK(WinUsb_WritePipe(usb, PIPE_OUT, buf, packet_size, &count, NULL) && count == packet_size, "%lu", count);
	log = get_log(packet_size);
	CHECK(log.count == 1 && log.last_size == packet_size, "%u transfers, size %u", log.count, log.last_size);
	CHECK(WinUsb_WritePipe(usb, PIPE_OUT, buf, packet_size - 1, &count, NULL) && count == packet_size - 1, "%lu", count);
	log = get_log(packet_size - 1);
	CHECK(log.count == 1 && log.last_size == packet_size - 1, "%u transfers, size %u", log.count, log.last_size);
	set_policy(PIPE_OUT, SHORT_PACKET_TERMINATE, 0);

	CHECK(WinUsb_WritePipe(usb, PIPE_OUT, buf, sizeof(buf), &count, NULL) && count == sizeof(buf), "%lu", count);
	log = get_log(sizeof(buf));
	CHECK(log.total == sizeof(buf) && log.count == 4, "%u transfers, %u bytes", log.count, log.total);
}

static void test_interrupt(void)
{
	BYTE buf[64];
	ULONG count;

	restart();
	set_policy(PIPE_INT, PIPE_TRANSFER_TIMEOUT, 5000);
	queue_data(REQUEST_SEND_INTERRUPT, 20);
	CHECK(WinUsb_ReadPipe(usb, PIPE_INT, buf, 32, &count, NULL));
	CHECK(count == 20 && is_sequence(buf, 20, 0), "%lu", count);
	queue_data(REQUEST_SEND_INTERRUPT, 40);
	CHECK(WinUsb_ReadPipe(usb, PIPE_INT, buf, 64, &count, NULL));
	CHECK(count == 40 && is_sequence(buf, 40, 20), "%lu", count);
}

static void test_stall(void)
{
	BYTE buf[512];
	ULONG count;

	restart();
	set_policy(PIPE_IN, PIPE_TRANSFER_TIMEOUT, 3000);
	queue_data(REQUEST_HALT_BULK, 0);
	Sleep(100);
	CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL) && GetLastError() == ERROR_GEN_FAILURE);
	CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL) && GetLastError() == ERROR_GEN_FAILURE);
	CHECK(WinUsb_ResetPipe(usb, PIPE_IN));
	queue_data(REQUEST_SEND_BULK, 10);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL) && count == 10);

	set_policy(PIPE_IN, AUTO_CLEAR_STALL, 1);
	queue_data(REQUEST_HALT_BULK, 0);
	Sleep(100);
	CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL) && GetLastError() == ERROR_GEN_FAILURE);
	queue_data(REQUEST_SEND_BULK, 10);
	CHECK(WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL) && count == 10);
	set_policy(PIPE_IN, AUTO_CLEAR_STALL, 0);
}

/* a program that ends without cleaning up */
static void test_close_pending(void)
{
	OVERLAPPED ov[4] = { { 0 } };
	static BYTE buf[4][512];
	ULONG i;

	CHECK(open_usb(&GUID_test));
	for (i = 0; i < 4; i++)
		CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf[i], 512, NULL, &ov[i]) && GetLastError() == ERROR_IO_PENDING, "%lu", i);
	CloseHandle(device);
	CHECK(open_usb(&GUID_test));
	close_usb();
}

/* devices that stop and start while they are plugged in */

static CONFIGRET (WINAPI *disable_devnode)(DEVINST, ULONG);
static CONFIGRET (WINAPI *enable_devnode)(DEVINST, ULONG);
static CONFIGRET (WINAPI *remove_subtree)(DEVINST, PNP_VETO_TYPE *, WCHAR *, ULONG, ULONG);
static CONFIGRET (WINAPI *setup_devnode)(DEVINST, ULONG);
static CONFIGRET (WINAPI *reenumerate)(DEVINST, ULONG);
static CONFIGRET (WINAPI *request_eject)(DEVINST, PNP_VETO_TYPE *, WCHAR *, ULONG, ULONG);
static CONFIGRET (WINAPI *uninstall_devnode)(DEVINST, ULONG);

static void load_cfgmgr(void)
{
	HMODULE mod = LoadLibraryA("cfgmgr32.dll");

	disable_devnode = (void *)GetProcAddress(mod, "CM_Disable_DevNode");
	enable_devnode = (void *)GetProcAddress(mod, "CM_Enable_DevNode");
	remove_subtree = (void *)GetProcAddress(mod, "CM_Query_And_Remove_SubTreeW");
	setup_devnode = (void *)GetProcAddress(mod, "CM_Setup_DevNode");
	reenumerate = (void *)GetProcAddress(mod, "CM_Reenumerate_DevNode");
	request_eject = (void *)GetProcAddress(mod, "CM_Request_Device_EjectW");
	uninstall_devnode = (void *)GetProcAddress(mod, "CM_Uninstall_DevNode");
}

/* the problem of a device, 0 if it works, -1 if it isn't there */
static int get_problem(DEVINST node)
{
	ULONG status = 0, problem = 0;

	if (CM_Get_DevNode_Status(&status, &problem, node, 0))
		return -1;
	return status & DN_HAS_PROBLEM ? problem : status & DN_STARTED ? 0 : -2;
}

static BOOL can_open(const GUID *guid)
{
	if (!open_usb(guid))
		return FALSE;
	close_usb();
	return TRUE;
}

static DEVINST find_node(const GUID *guid)
{
	SP_DEVINFO_DATA data;

	return find_device(guid, NULL, &data, NULL) ? data.DevInst : 0;
}

static const GUID *guid;	/* for the next two */

static void test_disable(void)
{
	WCHAR name[MAX_PATH], id[MAX_PATH];
	PNP_VETO_TYPE veto;
	DEVINST node, parent;
	BYTE buf[64];
	ULONG count;
	CONFIGRET ret;

	node = find_node(guid);
	CHECK(node);
	CHECK(!CM_Get_Parent(&parent, node, 0));
	CHECK(!CM_Get_Device_IDW(node, id, MAX_PATH, 0));
	CHECK(!get_problem(node), "%d", get_problem(node));

	/* not while somebody uses it, and that doesn't disturb them */
	CHECK(open_usb(guid));
	ret = disable_devnode(node, 0);
	CHECK(ret == CR_REMOVE_VETOED, "%#lx", ret);
	veto = 0xcc;
	name[0] = 0;
	ret = remove_subtree(node, &veto, name, MAX_PATH, 0);
	CHECK(ret == CR_REMOVE_VETOED && veto == PNP_VetoOutstandingOpen, "%#lx, %d", ret, veto);
	CHECK(!wcsicmp(name, id), "%ls", name);
	CHECK(!get_problem(node), "%d", get_problem(node));
	CHECK(WinUsb_GetDescriptor(usb, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, buf, sizeof(buf), &count) && count == 18);
	close_usb();
	CHECK(can_open(guid));

	ret = disable_devnode(node, 0);
	CHECK(!ret, "%#lx", ret);
	CHECK(get_problem(node) == CM_PROB_DISABLED, "%d", get_problem(node));
	CHECK(!find_device(guid, NULL, NULL, NULL));
	ret = disable_devnode(node, 0);
	CHECK(!ret, "%#lx", ret);
	ret = reenumerate(parent, 0);	/* it isn't new */
	CHECK(!ret, "%#lx", ret);
	CHECK(get_problem(node) == CM_PROB_DISABLED, "%d", get_problem(node));
	ret = enable_devnode(node, 0);
	CHECK(!ret, "%#lx", ret);
	CHECK(!get_problem(node), "%d", get_problem(node));
	CHECK(can_open(guid));

	/* out of the tree and back */
	veto = 0xcc;
	ret = remove_subtree(node, &veto, name, MAX_PATH, 0);
	CHECK(!ret, "%#lx, %d", ret, veto);
	CHECK(get_problem(node) == -1, "%d", get_problem(node));
	CHECK(!find_device(guid, NULL, NULL, NULL));
	ret = reenumerate(parent, CM_REENUMERATE_SYNCHRONOUS);
	CHECK(!ret, "%#lx", ret);
	CHECK(!get_problem(node), "%d", get_problem(node));
	CHECK(can_open(guid));

	ret = remove_subtree(node, NULL, NULL, 0, CM_REMOVE_NO_RESTART);
	CHECK(!ret, "%#lx", ret);
	CHECK(get_problem(node) == CM_PROB_WILL_BE_REMOVED, "%d", get_problem(node));
	CHECK(!find_device(guid, NULL, NULL, NULL));
	CHECK(!reenumerate(parent, 0));
	CHECK(get_problem(node) == CM_PROB_WILL_BE_REMOVED, "%d", get_problem(node));
	ret = setup_devnode(node, CM_SETUP_DEVNODE_RESET);
	CHECK(!ret, "%#lx", ret);
	ret = setup_devnode(node, CM_SETUP_DEVNODE_READY);
	CHECK(!ret, "%#lx", ret);
	CHECK(!get_problem(node), "%d", get_problem(node));
	CHECK(can_open(guid));
}

static void test_change_state(void)
{
	SP_PROPCHANGE_PARAMS params = { { sizeof(SP_CLASSINSTALL_HEADER), DIF_PROPERTYCHANGE } };
	static const DWORD states[] = { DICS_PROPCHANGE, DICS_DISABLE, DICS_ENABLE, DICS_STOP, DICS_START };
	SP_DEVINSTALL_PARAMS_W install = { sizeof(install) };
	SP_DEVINFO_DATA data;
	unsigned int i;
	BOOL works;
	HDEVINFO set;

	CHECK(find_device(guid, NULL, &data, &set));
	params.Scope = DICS_FLAG_GLOBAL;
	for (i = 0; i < ARRAYSIZE(states); i++) {
		params.StateChange = states[i];
		CHECK(SetupDiSetClassInstallParamsW(set, &data, &params.ClassInstallHeader, sizeof(params)));
		CHECK(SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &data), "%u: error %lu", i, GetLastError());
		CHECK(SetupDiGetDeviceInstallParamsW(set, &data, &install));
		CHECK(!(install.Flags & (DI_NEEDREBOOT | DI_NEEDRESTART)), "%u: %#lx", i, install.Flags);
		works = states[i] != DICS_DISABLE && states[i] != DICS_STOP;
		CHECK((get_problem(data.DevInst) == 0) == works, "%u: %d", i, get_problem(data.DevInst));
		CHECK(find_device(guid, NULL, NULL, NULL) == works, "%u", i);
	}
	CHECK(can_open(guid));

	/* a program that uses it would have to end */
	CHECK(open_usb(guid));
	params.StateChange = DICS_PROPCHANGE;
	CHECK(SetupDiSetClassInstallParamsW(set, &data, &params.ClassInstallHeader, sizeof(params)));
	CHECK(SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &data), "error %lu", GetLastError());
	CHECK(SetupDiGetDeviceInstallParamsW(set, &data, &install));
	CHECK(install.Flags & DI_NEEDREBOOT, "%#lx", install.Flags);
	CHECK(!get_problem(data.DevInst), "%d", get_problem(data.DevInst));
	close_usb();
	SetupDiDestroyDeviceInfoList(set);
}

static LONG arrivals, removals;

static DWORD CALLBACK notify(HCMNOTIFICATION handle, void *context, CM_NOTIFY_ACTION action, CM_NOTIFY_EVENT_DATA *data, DWORD size)
{
	if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL)
		InterlockedIncrement(&arrivals);
	else if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL)
		InterlockedIncrement(&removals);
	return ERROR_SUCCESS;
}

static CONFIGRET (WINAPI *register_notification)(CM_NOTIFY_FILTER *, void *, PCM_NOTIFY_CALLBACK, HCMNOTIFICATION *);
static CONFIGRET (WINAPI *unregister_notification)(HCMNOTIFICATION);

/* a program uses the device while somebody pulls it out */
static void test_unplug(void)
{
	OVERLAPPED ov = { 0 };
	BYTE buf[512];
	ULONG count;

	CHECK(open_usb(&GUID_test));
	ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, NULL, &ov) && GetLastError() == ERROR_IO_PENDING);
	CHECK(plug("stop"));
	CHECK(!WaitForSingleObject(ov.hEvent, 30000));
	CHECK(!WinUsb_GetOverlappedResult(usb, &ov, &count, FALSE) && GetLastError() != ERROR_IO_INCOMPLETE);
	printf("     the read ended with error %lu\n", GetLastError());
	CHECK(wait_device(&GUID_test, FALSE));
	CHECK(!WinUsb_ReadPipe(usb, PIPE_IN, buf, 512, &count, NULL));
	CHECK(!control(TRUE, REQUEST_ECHO, 8, buf, 8, &count));
	close_usb();
	CloseHandle(ov.hEvent);
}

static void test_single(void)
{
	CM_NOTIFY_FILTER filter = { sizeof(filter) };
	HMODULE mod = LoadLibraryA("cfgmgr32.dll");
	HCMNOTIFICATION handle = NULL;
	LONG counted;
	int i;

	register_notification = (void *)GetProcAddress(mod, "CM_Register_Notification");
	unregister_notification = (void *)GetProcAddress(mod, "CM_Unregister_Notification");
	filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
	filter.u.DeviceInterface.ClassGuid = GUID_test;
	CHECK(!register_notification(&filter, NULL, notify, &handle));

	CHECK(plug("single"));
	CHECK(wait_device(&GUID_test, TRUE), "the device doesn't appear");
	if (!find_device(&GUID_test, NULL, NULL, NULL))
		return;
	for (i = 0; i < 100 && !arrivals; i++)
		Sleep(20);
	CHECK(arrivals == 1, "%ld arrivals", arrivals);

	RUN(test_properties);
	RUN(test_hub);
	RUN(test_open);
	if (open_usb(&GUID_test)) {
		RUN(test_descriptors);
		RUN(test_policies);
		RUN(test_control);
		RUN(test_read);
		RUN(test_raw);
		RUN(test_write);
		RUN(test_interrupt);
		RUN(test_stall);
		close_usb();
	}
	RUN(test_close_pending);
	/* arrivals and removals are counted */
	counted = arrivals;
	guid = &GUID_test;
	RUN(test_disable);
	RUN(test_change_state);
	for (i = 0; i < 100 && removals < arrivals - 1; i++)
		Sleep(20);
	CHECK(arrivals == counted + 6 && removals == 6, "%ld arrivals, %ld removals", arrivals, removals);
	removals = 0;
	RUN(test_unplug);
	for (i = 0; i < 100 && !removals; i++)
		Sleep(20);
	CHECK(removals == 1, "%ld removals", removals);
	unregister_notification(handle);
}

/* composite devices */

static WCHAR inf_name[MAX_PATH];

/* Write the INF file that a vendor would supply for a function: device interface ...22 for the second one,
 * ...24 for the third. */
static void write_inf(int function, WCHAR *path)
{
	static const char format[] =
		"[Version]\r\nSignature=\"$Windows NT$\"\r\nClass=USBDevice\r\n"
		"ClassGuid={88BAE032-5A81-49f0-BC3D-A4FF138216D6}\r\nProvider=\"LSW\"\r\nDriverVer=01/02/2026,1.2.3.4\r\n"
		"[Manufacturer]\r\n\"LSW\"=Devices,NTx86,NTamd64\r\n"
		"[Devices.NTx86]\r\n\"LSW source and sink\"=Install,USB\\VID_1209&PID_0002&MI_%02x\r\n"
		"[Devices.NTamd64]\r\n\"LSW source and sink\"=Install,USB\\VID_1209&PID_0002&MI_%02x\r\n"
		"[Install]\r\nInclude=winusb.inf\r\nNeeds=WINUSB.NT\r\n"
		"[Install.Services]\r\nInclude=winusb.inf\r\nNeeds=WINUSB.NT.Services\r\n"
		"[Install.HW]\r\nAddReg=Registry\r\n"
		"[Registry]\r\nHKR,,DeviceInterfaceGUIDs,0x10000,\"{6b1f7ac5-53a8-4a0f-9d0e-5c1e0a7d9f2%x}\"\r\n";
	char inf[2048];
	HANDLE file;
	DWORD size;

	snprintf(inf, sizeof(inf), format, function, function, function * 2);
	GetTempPathW(MAX_PATH, path);
	wcscat(path, L"lswusb.inf");
	file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	WriteFile(file, inf, strlen(inf), &size, NULL);
	CloseHandle(file);
}

static BOOL install_inf(int function, WCHAR *inf)
{
	WCHAR path[MAX_PATH], *name;
	BOOL ret;

	write_inf(function, path);
	ret = SetupCopyOEMInfW(path, NULL, SPOST_NONE, 0, inf, MAX_PATH, NULL, &name);
	CHECK(ret);
	if (ret)
		memmove(inf, name, (wcslen(name) + 1) * sizeof(WCHAR));
	DeleteFileW(path);
	return ret;
}

static void test_functions(void)
{
	static const WCHAR *const services[] = { L"WinUSB", L"WinUSB", NULL, L"WinUSB" };
	ULONG status = 0, problem = 0;
	WCHAR buf[512], id[256], mi[32];
	DWORD type, size;
	DEVINST child, parent;
	int i, j;

	CHECK(!CM_Locate_DevNodeW(&parent, (WCHAR *)L"USB\\VID_1209&PID_0002\\LSW0001", 0));
	size = sizeof(buf);
	CHECK(!CM_Get_DevNode_Registry_PropertyW(parent, CM_DRP_SERVICE, &type, buf, &size, 0));
	CHECK(!wcsicmp(buf, L"usbccgp"), "%ls", buf);
	CHECK(!CM_Get_Child(&child, parent, 0));
	for (i = 0; i < 4; i++) {
		CHECK(!CM_Get_Device_IDW(child, id, ARRAYSIZE(id), 0));
		swprintf(mi, ARRAYSIZE(mi), L"USB\\VID_1209&PID_0002&MI_%02x\\", i);
		CHECK(!wcsnicmp(id, mi, wcslen(mi)), "%d: %ls", i, id);
		for (j = 0; j < 200; j++) {	/* it may not be ready yet */
			CHECK(!CM_Get_DevNode_Status(&status, &problem, child, 0), "%d", i);
			if ((status & DN_STARTED) || problem)
				break;
			Sleep(50);
		}
		size = sizeof(buf);
		if (services[i]) {
			CHECK((status & DN_STARTED) && !problem, "%d: status %#lx, problem %lu", i, status, problem);
			CHECK(!CM_Get_DevNode_Registry_PropertyW(child, CM_DRP_SERVICE, &type, buf, &size, 0), "%d", i);
			CHECK(!wcsicmp(buf, services[i]), "%ls", buf);
		} else {
			CHECK(problem == CM_PROB_FAILED_INSTALL, "status %#lx, problem %lu", status, problem);
			CHECK(CM_Get_DevNode_Registry_PropertyW(child, CM_DRP_SERVICE, &type, buf, &size, 0) == CR_NO_SUCH_VALUE);
		}
		size = sizeof(buf);
		memset(buf, 0, size);
		CHECK(!CM_Get_DevNode_Registry_PropertyW(child, CM_DRP_HARDWAREID, &type, buf, &size, 0), "%d", i);
		swprintf(id, ARRAYSIZE(id), L"USB\\VID_1209&PID_0002&REV_0123&MI_%02x", i);
		CHECK(has_string(buf, id), "%d: %ls", i, buf);
		if (CM_Get_Sibling(&child, child, 0))
			break;
	}
	CHECK(i == 3, "%d functions", i + 1);
}

/* the interface with two settings */
static void test_settings(void)
{
	static BYTE buf[65536], large[1 << 20];
	USB_INTERFACE_DESCRIPTOR iface;
	WINUSB_PIPE_INFORMATION_EX pipe;
	ULONG i, count;
	BYTE setting;

	CHECK(WinUsb_QueryInterfaceSettings(usb, 0, &iface) && iface.bNumEndpoints == 2);
	CHECK(iface.bInterfaceNumber == 1, "%u", iface.bInterfaceNumber);
	CHECK(WinUsb_QueryInterfaceSettings(usb, 1, &iface) && iface.bNumEndpoints == 4);
	CHECK(!WinUsb_QueryInterfaceSettings(usb, 2, &iface) && GetLastError() == ERROR_NO_MORE_ITEMS);

	set_policy(0x84, PIPE_TRANSFER_TIMEOUT, 20000);
	CHECK(WinUsb_ReadPipe(usb, 0x84, buf, sizeof(buf), &count, NULL));
	CHECK(count == sizeof(buf) && is_sequence(buf, count, 0), "%lu", count);
	CHECK(WinUsb_ReadPipe(usb, 0x84, large, sizeof(large), &count, NULL));
	CHECK(count == sizeof(large) && is_sequence(large, count, 0), "%lu", count);
	CHECK(WinUsb_WritePipe(usb, 4, large, sizeof(large), &count, NULL) && count == sizeof(large), "%lu", count);

	CHECK(!WinUsb_SetCurrentAlternateSetting(usb, 2));
	CHECK(!WinUsb_ReadPipe(usb, 0x85, buf, 1024, &count, NULL) && GetLastError() == ERROR_INVALID_PARAMETER);
	CHECK(WinUsb_SetCurrentAlternateSetting(usb, 1));
	CHECK(WinUsb_GetCurrentAlternateSetting(usb, &setting) && setting == 1);
	for (i = 0; i < 4; i++) {
		memset(&pipe, 0xcc, sizeof(pipe));
		CHECK(WinUsb_QueryPipeEx(usb, 1, i, &pipe));
		CHECK(pipe.PipeType == (i < 2 ? UsbdPipeTypeBulk : UsbdPipeTypeIsochronous), "%lu: %d", i, pipe.PipeType);
		if (i >= 2) {
			CHECK(pipe.MaximumBytesPerInterval == ISOCH_SIZE, "%lu", pipe.MaximumBytesPerInterval);
			CHECK(pipe.Interval == 4, "%u", pipe.Interval);
		}
	}
	/* that has nothing to do with the other pipes */
	CHECK(WinUsb_ReadPipe(usb, 0x84, buf, 4096, &count, NULL));
	CHECK(count == 4096 && is_sequence(buf, count, 0), "%lu", count);
}

static void test_isoch(void)
{
	static BYTE buf[ISOCH_SIZE * 32];
	USBD_ISO_PACKET_DESCRIPTOR packets[32], *packet;
	WINUSB_ISOCH_BUFFER_HANDLE isoch = NULL;
	OVERLAPPED ov[4] = { { 0 } };
	ULONG i, j, count, frame, frame2, sum = 0, total;
	struct test_log log;
	LARGE_INTEGER time;
	double start;
	BOOL ret;

	CHECK(WinUsb_GetCurrentFrameNumber(usb, &frame, &time));
	Sleep(100);
	CHECK(WinUsb_GetAdjustedFrameNumber(&frame, time));
	CHECK(WinUsb_GetCurrentFrameNumber(usb, &frame2, &time));
	CHECK((int)(frame2 - frame) >= 0 && frame2 - frame < 200, "frame number %lu, expected %lu", frame2, frame);

	for (i = 0; i < 4; i++)
		ov[i].hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);

	/* four requests, one after the other without a gap */
	CHECK(WinUsb_RegisterIsochBuffer(usb, 0x85, buf, sizeof(buf), &isoch));
	if (!isoch)
		return;
	memset(buf, 0xcc, sizeof(buf));
	memset(packets, 0xcc, sizeof(packets));
	start = seconds();
	for (i = 0; i < 4; i++) {
		ret = WinUsb_ReadIsochPipeAsap(isoch, ISOCH_SIZE * 8 * i, ISOCH_SIZE * 8, FALSE, 8, packets + 8 * i, &ov[i]);
		CHECK(!ret && GetLastError() == ERROR_IO_PENDING, "%lu", i);
	}
	for (i = 0; i < 4; i++) {
		CHECK(WinUsb_GetOverlappedResult(usb, &ov[i], &count, TRUE), "%lu", i);
		for (j = total = 0; j < 8; j++)
			total += packets[8 * i + j].Length;
		CHECK(count == total, "%lu: %lu, expected %lu", i, count, total);
	}
	CHECK(seconds() - start > 0.03, "%.3f s", seconds() - start);
	for (i = 0; i < 32; i++) {
		packet = &packets[i];
		CHECK(packet->Offset == (i % 8) * ISOCH_SIZE, "%lu: %lu", i, packet->Offset);
		if (ISOCH_IS_LOST(i)) {
			CHECK(packet->Status && !packet->Length, "%lu: %#lx, length %lu", i, packet->Status, packet->Length);
			continue;
		}
		CHECK(!packet->Status && packet->Length == ISOCH_LENGTH(i), "%lu: %#lx, length %lu", i, packet->Status, packet->Length);
		CHECK(*(DWORD *)(buf + i * ISOCH_SIZE) == i, "%lu: %lu", i, *(DWORD *)(buf + i * ISOCH_SIZE));
		CHECK(is_sequence(buf + i * ISOCH_SIZE + 4, ISOCH_LENGTH(i) - 4, i + 4), "%lu", i);
	}

	/* the next one can't continue a stream that has ended */
	Sleep(100);
	CHECK(!WinUsb_ReadIsochPipeAsap(isoch, 0, ISOCH_SIZE * 8, TRUE, 8, packets, &ov[0]));
	ret = GetLastError() == ERROR_IO_PENDING && WinUsb_GetOverlappedResult(usb, &ov[0], &count, TRUE);
	CHECK(!ret);
	CHECK(!WinUsb_ReadIsochPipeAsap(isoch, ISOCH_SIZE, sizeof(buf), FALSE, 32, packets, &ov[0]) &&
	      GetLastError() == ERROR_INVALID_PARAMETER);

	/* cancel it */
	ret = WinUsb_ReadIsochPipeAsap(isoch, 0, sizeof(buf), FALSE, 32, packets, &ov[0]);
	CHECK(!ret && GetLastError() == ERROR_IO_PENDING);
	CHECK(WinUsb_AbortPipe(usb, 0x85));
	CHECK(!WinUsb_GetOverlappedResult(usb, &ov[0], &count, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED);
	CHECK(WinUsb_UnregisterIsochBuffer(isoch));

	for (i = 0; i < sizeof(buf); i++) {
		buf[i] = i * 3 + (i >> 8);
		sum = sum * 31 + buf[i];
	}
	isoch = NULL;
	CHECK(WinUsb_RegisterIsochBuffer(usb, 5, buf, sizeof(buf), &isoch));
	for (i = 0; i < 4; i++) {
		ret = WinUsb_WriteIsochPipeAsap(isoch, ISOCH_SIZE * 8 * i, ISOCH_SIZE * 8, FALSE, &ov[i]);
		CHECK(!ret && GetLastError() == ERROR_IO_PENDING, "%lu", i);
	}
	for (i = 0; i < 4; i++) {
		CHECK(WinUsb_GetOverlappedResult(usb, &ov[i], &count, TRUE), "%lu", i);
		CHECK(count == ISOCH_SIZE * 8, "%lu: %lu", i, count);
	}
	CHECK(WinUsb_UnregisterIsochBuffer(isoch));
	CHECK(control(TRUE, REQUEST_ISOCH_LOG, 0, &log, sizeof(log), &count) && count == sizeof(log));
	CHECK(log.count == 32 && log.total == sizeof(buf) && log.last_size == ISOCH_SIZE && log.sum == sum,
	      "%u packets, %u bytes", log.count, log.total);

	for (i = 0; i < 4; i++)
		CloseHandle(ov[i].hEvent);
	CHECK(WinUsb_SetCurrentAlternateSetting(usb, 0));
	CHECK(!WinUsb_ReadIsochPipeAsap(isoch, 0, ISOCH_SIZE * 8, FALSE, 8, packets, &ov[0]));
}

/* two interfaces that belong together */
static void test_pair(void)
{
	WINUSB_INTERFACE_HANDLE second = NULL, third;
	USB_INTERFACE_DESCRIPTOR iface;
	WINUSB_PIPE_INFORMATION pipe;
	BYTE data[1000], buf[1024];
	ULONG i, count;

	if (!open_usb(&GUID_pair)) {
		CHECK(0, "no device");
		return;
	}
	CHECK(WinUsb_QueryInterfaceSettings(usb, 0, &iface) && iface.bInterfaceNumber == 3, "%u", iface.bInterfaceNumber);
	CHECK(WinUsb_GetAssociatedInterface(usb, 0, &second));
	CHECK(!WinUsb_GetAssociatedInterface(usb, 0, &third) && GetLastError() == ERROR_ALREADY_EXISTS);
	CHECK(!WinUsb_GetAssociatedInterface(usb, 1, &third) && GetLastError() == ERROR_NO_MORE_ITEMS);
	CHECK(WinUsb_QueryInterfaceSettings(second, 0, &iface) && iface.bInterfaceNumber == 4, "%u", iface.bInterfaceNumber);
	CHECK(WinUsb_QueryPipe(second, 0, 1, &pipe) && pipe.PipeId == 0x88, "%#x", pipe.PipeId);

	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 5;
	CHECK(WinUsb_WritePipe(usb, 7, data, sizeof(data), &count, NULL) && count == sizeof(data), "%lu", count);
	CHECK(WinUsb_ReadPipe(second, 0x88, buf, sizeof(buf), &count, NULL));
	CHECK(count == sizeof(data) && !memcmp(buf, data, count), "%lu", count);
	CHECK(WinUsb_WritePipe(second, 8, data + 100, 300, &count, NULL) && count == 300, "%lu", count);
	CHECK(WinUsb_ReadPipe(usb, 0x87, buf, sizeof(buf), &count, NULL));
	CHECK(count == 300 && !memcmp(buf, data + 100, count), "%lu", count);

	CHECK(WinUsb_Free(second));
	CHECK(WinUsb_GetAssociatedInterface(usb, 0, &second));
	CHECK(WinUsb_Free(second));
	close_usb();
}

static WCHAR *get_string(DEVINST node, const DEVPROPKEY *key, WCHAR *str)
{
	ULONG size = MAX_PATH * sizeof(WCHAR);
	DEVPROPTYPE type = 0xcc;

	str[0] = 0;
	CHECK(!CM_Get_DevNode_PropertyW(node, key, &type, (BYTE *)str, &size, 0), "%lu", key->pid);
	CHECK(type == DEVPROP_TYPE_STRING, "%lu: %#lx", key->pid, type);
	return str;
}

/* The third function has no driver. */
static int pnputil(const WCHAR *format, ...)
{
	WCHAR line[1000] = L"pnputil.exe ";
	STARTUPINFOW si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	DWORD code = ~0u;
	va_list args;

	va_start(args, format);
	vswprintf(line + wcslen(line), ARRAYSIZE(line) - wcslen(line), format, args);
	va_end(args);
	fflush(stdout);
	if (!CreateProcessW(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi))
		return -1;
	WaitForSingleObject(pi.hProcess, INFINITE);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return code;
}

static void test_install(void)
{
	BOOL (WINAPI *install_driver)(HWND, const WCHAR *, DWORD, BOOL *);
	WCHAR path[MAX_PATH], inf[MAX_PATH] = L"";
	DEVINST parent, node = 0, child;
	FILETIME date;
	DWORD type, size = sizeof(date);
	SYSTEMTIME time;
	WCHAR id[256];
	BOOL reboot;
	CONFIGRET ret;
	int n;

	install_driver = (void *)GetProcAddress(LoadLibraryA("newdev.dll"), "DiInstallDriverW");
	CHECK(!CM_Locate_DevNodeW(&parent, (WCHAR *)L"USB\\VID_1209&PID_0002\\LSW0001", 0));
	for (ret = CM_Get_Child(&child, parent, 0); !ret; ret = CM_Get_Sibling(&child, child, 0)) {
		CM_Get_Device_IDW(child, id, ARRAYSIZE(id), 0);
		if (wcsstr(id, L"&MI_02"))
			node = child;
	}
	CHECK(node && get_problem(node) == CM_PROB_FAILED_INSTALL, "%d", get_problem(node));

	/* a driver that is there now is only found if somebody asks for it */
	if (!install_inf(2, inf))
		return;
	CHECK(!reenumerate(parent, 0));
	CHECK(get_problem(node) == CM_PROB_FAILED_INSTALL, "%d", get_problem(node));
	ret = reenumerate(parent, CM_REENUMERATE_RETRY_INSTALLATION);
	CHECK(!ret, "%#lx", ret);
	CHECK(!get_problem(node), "%d", get_problem(node));
	CHECK(can_open(&GUID_late));

	CHECK(!wcscmp(get_string(node, &DEVPKEY_Device_DriverInfPath, path), inf), "%ls", path);
	CHECK(!wcscmp(get_string(node, &DEVPKEY_Device_DriverVersion, path), L"1.2.3.4"), "%ls", path);
	CHECK(!wcscmp(get_string(node, &DEVPKEY_Device_DriverProvider, path), L"LSW"), "%ls", path);
	CHECK(!wcscmp(get_string(node, &DEVPKEY_Device_DriverDesc, path), L"LSW source and sink"), "%ls", path);
	CHECK(!wcsicmp(get_string(node, &DEVPKEY_Device_MatchingDeviceId, path), L"USB\\VID_1209&PID_0002&MI_02"), "%ls", path);
	CHECK(!CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_DriverDate, &type, (BYTE *)&date, &size, 0));
	CHECK(type == DEVPROP_TYPE_FILETIME && size == sizeof(date) && FileTimeToSystemTime(&date, &time));
	CHECK(time.wYear == 2026 && time.wMonth == 1 && time.wDay == 2, "%u-%u-%u", time.wYear, time.wMonth, time.wDay);

	/* without it and its settings it's new again */
	ret = uninstall_devnode(node, 0);
	CHECK(!ret, "%#lx", ret);
	CHECK(!find_device(&GUID_late, NULL, NULL, NULL));
	CHECK(SetupUninstallOEMInfW(inf, SUOI_FORCEDELETE, NULL));
	CHECK(!reenumerate(parent, 0));
	CHECK(get_problem(node) == CM_PROB_FAILED_INSTALL, "%d", get_problem(node));

	if (sizeof(void *) == 4)	/* the function refuses to work in 32-bit programs */
		return;
	write_inf(2, path);
	reboot = 0xcc;
	CHECK(install_driver(NULL, path, 0, &reboot), "error %lu", GetLastError());
	CHECK(!reboot, "%d", reboot);
	CHECK(!get_problem(node), "%d", get_problem(node));
	CHECK(can_open(&GUID_late));

	/* over itself, while it's used */
	CHECK(open_usb(&GUID_late));
	reboot = 0xcc;
	CHECK(install_driver(NULL, path, DIIRFLAG_FORCE_INF, &reboot), "error %lu", GetLastError());
	CHECK(reboot == TRUE, "%d", reboot);
	close_usb();
	reboot = 0xcc;
	CHECK(install_driver(NULL, path, DIIRFLAG_FORCE_INF, &reboot), "error %lu", GetLastError());
	CHECK(!reboot, "%d", reboot);
	CHECK(can_open(&GUID_late));
	DeleteFileW(path);

	get_string(node, &DEVPKEY_Device_DriverInfPath, inf);
	CHECK(SetupUninstallOEMInfW(inf, SUOI_FORCEDELETE, NULL), "%ls", inf);
	CHECK(!uninstall_devnode(node, 0));
	CHECK(!reenumerate(parent, 0));
	CHECK(get_problem(node) == CM_PROB_FAILED_INSTALL, "%d", get_problem(node));

	/* the same from the command line */
	CM_Get_Device_IDW(node, id, ARRAYSIZE(id), 0);
	write_inf(2, path);
	CHECK((n = pnputil(L"/add-driver \"%ls\" /install", path)) == 0, "%d", n);
	DeleteFileW(path);
	CHECK(!get_problem(node), "%d", get_problem(node));
	CHECK(can_open(&GUID_late));
	CHECK((n = pnputil(L"/disable-device \"%ls\"", id)) == 0, "%d", n);
	CHECK(get_problem(node) == CM_PROB_DISABLED, "%d", get_problem(node));
	CHECK((n = pnputil(L"/enable-device /deviceid \"USB\\VID_1209&PID_0002&MI_02\"")) == 0, "%d", n);
	CHECK(can_open(&GUID_late));
	CHECK((n = pnputil(L"/restart-device \"%ls\"", id)) == 0, "%d", n);
	CHECK(can_open(&GUID_late));
	get_string(node, &DEVPKEY_Device_DriverInfPath, inf);
	CHECK((n = pnputil(L"/delete-driver %ls", inf)) == (int)ERROR_INF_IN_USE_BY_DEVICES, "%#x", n);
	CHECK((n = pnputil(L"/delete-driver %ls /uninstall", inf)) == 0, "%d", n);
	CHECK(get_problem(node) == CM_PROB_FAILED_INSTALL, "%d", get_problem(node));
	CHECK(!find_device(&GUID_late, NULL, NULL, NULL));
	CHECK((n = pnputil(L"/remove-device \"%ls\"", id)) == 0, "%d", n);
	CHECK(get_problem(node) != CM_PROB_FAILED_INSTALL, "%d", get_problem(node));
	CHECK((n = pnputil(L"/scan-devices")) == 0, "%d", n);
	CHECK(get_problem(node) == CM_PROB_FAILED_INSTALL, "%d", get_problem(node));
}

/* everything at once */
static void test_subtree(void)
{
	WCHAR name[MAX_PATH] = L"";
	DEVINST parent, hub, node;
	PNP_VETO_TYPE veto = 0xcc;
	CONFIGRET ret;

	CHECK(!CM_Locate_DevNodeW(&parent, (WCHAR *)L"USB\\VID_1209&PID_0002\\LSW0001", 0));
	CHECK(!CM_Get_Parent(&hub, parent, 0));
	node = find_node(&GUID_source);

	CHECK(open_usb(&GUID_source));
	ret = remove_subtree(parent, &veto, name, MAX_PATH, 0);
	CHECK(ret == CR_REMOVE_VETOED && veto == PNP_VetoOutstandingOpen, "%#lx, %d", ret, veto);
	CHECK(name[0]);
	close_usb();
	CHECK(can_open(&GUID_test) && can_open(&GUID_pair));

	ret = remove_subtree(parent, &veto, name, MAX_PATH, 0);
	CHECK(!ret, "%#lx, %d, %ls", ret, veto, name);
	CHECK(get_problem(parent) == -1 && get_problem(node) == -1, "%d, %d", get_problem(parent), get_problem(node));
	CHECK(!find_device(&GUID_source, NULL, NULL, NULL) && !find_device(&GUID_test, NULL, NULL, NULL));
	ret = reenumerate(hub, 0);
	CHECK(!ret, "%#lx", ret);
	CHECK(!get_problem(parent), "%d", get_problem(parent));
	CHECK(wait_device(&GUID_source, TRUE) && wait_device(&GUID_test, TRUE) && wait_device(&GUID_pair, TRUE));
	CHECK(can_open(&GUID_source) && can_open(&GUID_test) && can_open(&GUID_pair));

	/* what "Safely remove hardware" does; it stays like this until it's plugged in again */
	ret = request_eject(parent, &veto, name, MAX_PATH, 0);
	CHECK(!ret, "%#lx, %d, %ls", ret, veto, name);
	CHECK(get_problem(parent) == 47, "%d", get_problem(parent));
	CHECK(get_problem(node) == -1, "%d", get_problem(node));
	CHECK(!reenumerate(hub, 0));
	CHECK(!find_device(&GUID_source, NULL, NULL, NULL) && !find_device(&GUID_test, NULL, NULL, NULL));
}

static void test_composite(void)
{
	WINUSB_INTERFACE_HANDLE usb2;
	HANDLE device2;
	BYTE buf[512];
	ULONG count;

	if (!install_inf(1, inf_name))
		return;
	CHECK(plug("composite"));
	CHECK(wait_device(&GUID_test, TRUE), "the device doesn't appear");
	CHECK(wait_device(&GUID_source, TRUE), "the second function doesn't appear");
	CHECK(wait_device(&GUID_pair, TRUE), "the last function doesn't appear");
	RUN(test_functions);
	RUN(test_pair);

	/* programs can use the functions at the same time */
	if (open_usb(&GUID_source)) {
		usb2 = usb;
		device2 = device;
		if (open_usb(&GUID_test)) {
			RUN(test_control);
			RUN(test_read);
			RUN(test_write);
			usb = usb2;
			RUN(test_settings);
			RUN(test_isoch);
		}
		CHECK(WinUsb_Free(usb2));
		CloseHandle(device2);
		CloseHandle(device);
	}
	if (open_usb(&GUID_source)) {	/* the settings are as before */
		CHECK(WinUsb_GetCurrentAlternateSetting(usb, buf) && !buf[0]);
		CHECK(WinUsb_GetDescriptor(usb, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, buf, sizeof(buf), &count));
		CHECK(((USB_CONFIGURATION_DESCRIPTOR *)buf)->bNumInterfaces == 1);
		CHECK(!((USB_CONFIGURATION_DESCRIPTOR *)buf)->iConfiguration);
		close_usb();
	}
	guid = &GUID_source;
	RUN(test_disable);
	RUN(test_change_state);
	RUN(test_install);
	RUN(test_subtree);
	CHECK(plug("stop"));
	CHECK(wait_device(&GUID_source, FALSE) && wait_device(&GUID_test, FALSE));
	CHECK(SetupUninstallOEMInfW(inf_name, SUOI_FORCEDELETE, NULL));
}

int main(int argc, char **argv)
{
	char path[MAX_PATH];

	load_cfgmgr();

	if (!GetEnvironmentVariableA("LSW_USB_DEVICE", path, sizeof(path))) {
		printf("skipped: LSW_USB_DEVICE isn't set\n");
		return 0;
	}
	if (argc < 2 || !strcmp(argv[1], "single"))
		RUN(test_single);
	if (argc < 2 || !strcmp(argv[1], "composite"))
		RUN(test_composite);
	plug("stop");
	return finish("usb");
}
