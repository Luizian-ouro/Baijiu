/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Plug in virtual game controllers with ViGEmBus.sys, a bus driver that many
 * programs use, and see whether games get to see them.  The driver must be
 * installed.  If the filter driver HidHide.sys is there too, see whether it
 * hides them.
 *
 *	vigem.exe [count]
 */
#define COBJMACROS
#define DIRECTINPUT_VERSION 0x0800
#include "wintest.h"
#include <winioctl.h>
#include <initguid.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <hidsdi.h>
#include <xinput.h>
#include <dinput.h>

DEFINE_GUID(GUID_VIGEM, 0x96e42b22, 0xf5e9, 0x42f8, 0xb0, 0x43, 0xed, 0x0f, 0x93, 0x2f, 0x01, 0x4f);

#define VIGEM(n, access)	CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x801 + (n), METHOD_BUFFERED, access)
#define PLUG_IN			VIGEM(0x000, FILE_WRITE_DATA)
#define UNPLUG			VIGEM(0x001, FILE_WRITE_DATA)
#define CHECK_VERSION		VIGEM(0x002, FILE_WRITE_DATA)
#define WAIT_READY		VIGEM(0x003, FILE_WRITE_DATA)
#define XUSB_NOTIFICATION	VIGEM(0x200, FILE_READ_DATA | FILE_WRITE_DATA)
#define XUSB_REPORT		VIGEM(0x201, FILE_WRITE_DATA)
#define DS4_REPORT		VIGEM(0x202, FILE_WRITE_DATA)
#define DS4_NOTIFICATION	VIGEM(0x203, FILE_WRITE_DATA)
#define XUSB_USER_INDEX		VIGEM(0x206, FILE_READ_DATA | FILE_WRITE_DATA)

enum { XBOX360 = 0, DUALSHOCK4 = 2 };

static HANDLE bus;

/* a request to the bus that may take a while */
struct request {
	OVERLAPPED ov;
	DWORD data[8];
};

static HANDLE open_interface(const GUID *guid, DWORD index, DWORD flags)
{
	char buffer[1024];
	SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail = (void *)buffer;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	HANDLE handle = NULL;
	HDEVINFO set;

	set = SetupDiGetClassDevsW(guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	if (SetupDiEnumDeviceInterfaces(set, NULL, guid, index, &iface)) {
		detail->cbSize = sizeof(*detail);
		CHECK(SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, sizeof(buffer), NULL, NULL));
		handle = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
				     FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, flags, NULL);
	}
	SetupDiDestroyDeviceInfoList(set);
	return handle;
}

static void start(struct request *req, DWORD code, DWORD size, DWORD serial)
{
	BOOL ret;

	memset(req, 0, sizeof(*req));
	req->ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	req->data[0] = size;
	req->data[1] = serial;
	ret = DeviceIoControl(bus, code, req->data, size, req->data, size, NULL, &req->ov);
	CHECK(ret || GetLastError() == ERROR_IO_PENDING);
}

/* returns the error code */
static DWORD finish_request(struct request *req, DWORD timeout)
{
	DWORD size, ret = 0;

	if (WaitForSingleObject(req->ov.hEvent, timeout)) {
		CancelIoEx(bus, &req->ov);
		ret = WAIT_TIMEOUT;
	}
	if (!GetOverlappedResult(bus, &req->ov, &size, TRUE) && !ret)
		ret = GetLastError();
	CloseHandle(req->ov.hEvent);
	return ret;
}

static DWORD request(DWORD code, const void *data, DWORD size)
{
	struct request req = { .ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };

	memcpy(req.data, data, size);
	if (!DeviceIoControl(bus, code, req.data, size, req.data, size, NULL, &req.ov) &&
	    GetLastError() != ERROR_IO_PENDING) {
		CloseHandle(req.ov.hEvent);
		return GetLastError();
	}
	return finish_request(&req, 5000);
}

static void plug_in(DWORD serial, DWORD type)
{
	DWORD data[4] = { sizeof(data), serial, type,
			  type == XBOX360 ? MAKELONG(0x045e, 0x028e) : MAKELONG(0x054c, 0x05c4) };
	DWORD wait[2] = { sizeof(wait), serial };
	double t = seconds();
	DWORD ret, i;

	ret = request(PLUG_IN, data, sizeof(data));
	CHECK(!ret, "%lu", ret);
	/* the driver gives up after a second, which isn't much for a machine that is emulated */
	for (i = 0; i < 10; i++)
		if ((ret = request(WAIT_READY, wait, sizeof(wait))) != ERROR_DEVICE_HARDWARE_ERROR)
			break;
	CHECK(!ret, "%lu", ret);
	printf("     ready after %.0f ms\n", (seconds() - t) * 1000);
}

static void unplug(DWORD serial)
{
	DWORD data[2] = { sizeof(data), serial };
	DWORD ret = request(UNPLUG, data, sizeof(data));

	CHECK(!ret, "%lu", ret);
}

static void xusb_report(DWORD serial, WORD buttons, BYTE lt, BYTE rt, SHORT lx, SHORT ly, SHORT rx, SHORT ry)
{
	struct {
		DWORD size, serial;
		XINPUT_GAMEPAD pad;
	} data = { sizeof(data), serial, { buttons, lt, rt, lx, ly, rx, ry } };
	DWORD ret = request(XUSB_REPORT, &data, sizeof(data));

	CHECK(!ret, "%lu", ret);
}

static void ds4_report(DWORD serial, WORD buttons, BYTE lx, BYTE ly, BYTE rx, BYTE ry, BYTE lt, BYTE rt)
{
	struct {
		DWORD size, serial;
		BYTE lx, ly, rx, ry;
		WORD buttons;
		BYTE special, lt, rt;
	} data = { sizeof(data), serial, lx, ly, rx, ry, buttons, 0, lt, rt };
	DWORD ret, i;

	/* the controller counts as ready a little earlier than somebody listens to it */
	for (i = 0; i < 100; i++) {
		if ((ret = request(DS4_REPORT, &data, sizeof(data))) != ERROR_NO_MORE_ITEMS)
			break;
		Sleep(10);
	}
	CHECK(!ret, "%lu", ret);
}

/* XInput has no event for it */
static DWORD wait_pad(DWORD index, BOOL connected)
{
	XINPUT_STATE state;
	DWORD ret, i;

	for (i = 0; i < 100; i++) {
		ret = XInputGetState(index, &state);
		if ((ret == ERROR_SUCCESS) == connected)
			break;
		Sleep(50);
	}
	return ret;
}

static void check_pad(DWORD serial, WORD buttons, BYTE lt, BYTE rt, SHORT lx, SHORT ly, SHORT rx, SHORT ry)
{
	XINPUT_GAMEPAD want = { buttons, lt, rt, lx, ly, rx, ry };
	XINPUT_STATE state;
	DWORD i;

	xusb_report(serial, buttons, lt, rt, lx, ly, rx, ry);
	/* long enough for a virtual machine on a busy host */
	for (i = 0; i < 1000; i++) {
		CHECK(!XInputGetState(0, &state));
		if (!memcmp(&state.Gamepad, &want, sizeof(want)))
			break;
		Sleep(10);
	}
	CHECK(i < 1000, "buttons %#x, triggers %u %u, sticks %d,%d %d,%d instead of buttons %#x",
	      state.Gamepad.wButtons, state.Gamepad.bLeftTrigger, state.Gamepad.bRightTrigger,
	      state.Gamepad.sThumbLX, state.Gamepad.sThumbLY, state.Gamepad.sThumbRX,
	      state.Gamepad.sThumbRY, buttons);
}

static void xbox360(void)
{
	static const WORD buttons[] = {
		XINPUT_GAMEPAD_DPAD_UP, XINPUT_GAMEPAD_DPAD_RIGHT, XINPUT_GAMEPAD_DPAD_DOWN,
		XINPUT_GAMEPAD_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_LEFT,
		XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_RIGHT, XINPUT_GAMEPAD_START,
		XINPUT_GAMEPAD_BACK, XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB,
		XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER, XINPUT_GAMEPAD_A,
		XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y, XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_Y, 0
	};
	DWORD index[3] = { sizeof(index), 1, 99 }, ret, i;
	XINPUT_VIBRATION rumble = { 0xffff, 0x4000 };
	XINPUT_CAPABILITIES caps;
	struct request req;
	BYTE *note = (BYTE *)&req.data[2];

	CHECK(wait_pad(0, FALSE) == ERROR_DEVICE_NOT_CONNECTED);
	plug_in(1, XBOX360);

	ret = request(XUSB_USER_INDEX, index, sizeof(index));
	CHECK(!ret, "%lu", ret);
	CHECK(!wait_pad(0, TRUE));
	CHECK(wait_pad(1, FALSE) == ERROR_DEVICE_NOT_CONNECTED);

	memset(&caps, 0xcc, sizeof(caps));
	CHECK(!XInputGetCapabilities(0, 0, &caps));
	CHECK(caps.SubType == XINPUT_DEVSUBTYPE_GAMEPAD, "%u", caps.SubType);

	for (i = 0; i < ARRAYSIZE(buttons); i++)
		check_pad(1, buttons[i], 0, 0, 0, 0, 0, 0);
	check_pad(1, 0, 255, 1, 0, 0, 0, 0);
	check_pad(1, 0, 0, 0, 32767, -32768, 0, 0);
	check_pad(1, 0, 0, 0, -32768, 32767, 1, -1);
	check_pad(1, XINPUT_GAMEPAD_B, 10, 20, 1234, 2345, -3456, -4567);

	/* the driver has kept the state of the LED, and maybe that of the motors */
	for (i = 0; i < 5; i++) {
		start(&req, XUSB_NOTIFICATION, 12, 1);
		if (finish_request(&req, 300))
			break;
	}
	start(&req, XUSB_NOTIFICATION, 12, 1);
	CHECK(!XInputSetState(0, &rumble));
	ret = finish_request(&req, 5000);
	CHECK(!ret && note[0] == 0xff && note[1] == 0x40, "%lu, motors %u %u", ret, note[0], note[1]);
}

static BOOL CALLBACK count_pads(const DIDEVICEINSTANCEW *instance, void *context)
{
	IDirectInput8W *dinput = ((void **)context)[0];
	DWORD *found = ((void **)context)[1];
	IDirectInputDevice8W *device;
	DIDEVCAPS caps = { sizeof(caps) };
	DWORD id = instance->guidProduct.Data1;

	printf("     DirectInput: %ls, %08lx\n", instance->tszProductName, id);
	if (id != MAKELONG(0x045e, 0x028e) && id != MAKELONG(0x054c, 0x05c4))
		return DIENUM_CONTINUE;
	*found |= id == MAKELONG(0x045e, 0x028e) ? 1 : 2;
	if (IDirectInput8_CreateDevice(dinput, &instance->guidInstance, &device, NULL)) {
		CHECK(0, "%08lx", id);
		return DIENUM_CONTINUE;
	}
	CHECK(!IDirectInputDevice8_GetCapabilities(device, &caps));
	CHECK(caps.dwButtons >= 10 && caps.dwAxes >= 5 && caps.dwPOVs == 1, "%lu buttons, %lu axes, %lu hats",
	      caps.dwButtons, caps.dwAxes, caps.dwPOVs);
	IDirectInputDevice8_Release(device);
	return DIENUM_CONTINUE;
}

static HANDLE open_ds4(void)
{
	HIDD_ATTRIBUTES attr = { sizeof(attr) };
	HANDLE handle;
	GUID guid;
	DWORD i;

	HidD_GetHidGuid(&guid);
	for (i = 0; (handle = open_interface(&guid, i, FILE_FLAG_OVERLAPPED)); i++) {
		if (handle == INVALID_HANDLE_VALUE)
			continue;
		if (HidD_GetAttributes(handle, &attr) && attr.VendorID == 0x054c && attr.ProductID == 0x05c4)
			return handle;
		CloseHandle(handle);
	}
	return NULL;
}

static void dualshock4(void)
{
	OVERLAPPED ov = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
	BYTE report[64], out[32] = { 5, 0xff, 0, 0, 0x22, 0x44, 1, 2, 3 }, feature[64];
	struct request req;
	BYTE *note = (BYTE *)&req.data[2];
	PHIDP_PREPARSED_DATA data;
	DWORD ret, size, i, found = 0;
	IDirectInput8W *dinput;
	void *context[2];
	HIDP_CAPS caps;
	HANDLE pad;
	WCHAR name[128];

	plug_in(2, DUALSHOCK4);
	for (i = 0; !(pad = open_ds4()) && i < 100; i++)
		Sleep(50);
	CHECK(pad != NULL);
	if (!pad)
		return;

	CHECK(HidD_GetPreparsedData(pad, &data));
	CHECK(HidP_GetCaps(data, &caps) == HIDP_STATUS_SUCCESS);
	CHECK(caps.UsagePage == 1 && caps.Usage == 5, "usage %u %u", caps.UsagePage, caps.Usage);
	CHECK(caps.InputReportByteLength == 64 && caps.OutputReportByteLength == 32, "%u %u",
	      caps.InputReportByteLength, caps.OutputReportByteLength);
	HidD_FreePreparsedData(data);
	name[0] = 0;
	CHECK(HidD_GetProductString(pad, name, sizeof(name)) && !lstrcmpW(name, L"Wireless Controller"),
	      "%ls", name);
	CHECK(HidD_GetManufacturerString(pad, name, sizeof(name)) &&
	      !lstrcmpW(name, L"Sony Computer Entertainment"), "%ls", name);

	/* programs identify the controller with this one, the first bytes are the address */
	memset(feature, 0, sizeof(feature));
	feature[0] = 0x12;
	CHECK(HidD_GetFeature(pad, feature, caps.FeatureReportByteLength));
	CHECK(feature[0] == 0x12 && (feature[1] || feature[2] || feature[3]), "%02x %02x %02x %02x",
	      feature[0], feature[1], feature[2], feature[3]);

	/* the driver repeats the report all the time */
	ds4_report(2, 1 << 5 | 2, 10, 20, 30, 40, 50, 60);
	for (i = 0; i < 100; i++) {
		memset(report, 0, sizeof(report));
		if (!ReadFile(pad, report, sizeof(report), NULL, &ov))
			CHECK(GetLastError() == ERROR_IO_PENDING);
		if (WaitForSingleObject(ov.hEvent, 5000)) {
			CHECK(0, "no input");
			CancelIo(pad);
		}
		if (!GetOverlappedResult(pad, &ov, &size, TRUE) || report[1] == 10)
			break;
	}
	CHECK(size == 64 && report[0] == 1 && report[1] == 10 && report[2] == 20 && report[3] == 30 &&
	      report[4] == 40 && report[5] == 0x22 && report[8] == 50 && report[9] == 60,
	      "%lu: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", size, report[0], report[1], report[2],
	      report[3], report[4], report[5], report[6], report[7], report[8], report[9]);

	start(&req, DS4_NOTIFICATION, 16, 2);
	if (!WriteFile(pad, out, sizeof(out), NULL, &ov))
		CHECK(GetLastError() == ERROR_IO_PENDING);
	CHECK(GetOverlappedResult(pad, &ov, &size, TRUE) && size == sizeof(out), "%lu", size);
	ret = finish_request(&req, 5000);
	CHECK(!ret && note[0] == 0x22 && note[1] == 0x44 && note[2] == 1 && note[3] == 2 && note[4] == 3,
	      "%lu, motors %u %u, colour %u %u %u", ret, note[0], note[1], note[2], note[3], note[4]);

	/* the other way to send a report, which the driver takes and ignores */
	CHECK(HidD_SetOutputReport(pad, out, sizeof(out)));

	/* a DualShock 4 isn't for XInput */
	CHECK(wait_pad(1, FALSE) == ERROR_DEVICE_NOT_CONNECTED);

	CHECK(!DirectInput8Create(GetModuleHandleW(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8W,
				  (void **)&dinput, NULL));
	context[0] = dinput;
	context[1] = &found;
	CHECK(!IDirectInput8_EnumDevices(dinput, DI8DEVCLASS_GAMECTRL, count_pads, context, DIEDFL_ATTACHEDONLY));
	CHECK(found == 3, "%lu", found);
	IDirectInput8_Release(dinput);

	/* reads must end when the device goes away */
	unplug(2);
	for (i = 0; i < 1000; i++) {
		ret = 0;
		if (!ReadFile(pad, report, sizeof(report), NULL, &ov) && (ret = GetLastError()) != ERROR_IO_PENDING)
			break;
		if (WaitForSingleObject(ov.hEvent, 5000)) {
			CHECK(0, "still waiting");
			CancelIo(pad);
		}
		if (!GetOverlappedResult(pad, &ov, &size, TRUE)) {
			ret = GetLastError();
			break;
		}
	}
	CHECK(ret == ERROR_DEVICE_NOT_CONNECTED || ret == ERROR_ACCESS_DENIED, "%lu", ret);
	CloseHandle(pad);
	for (i = 0; (pad = open_ds4()) && i < 100; i++) {
		CloseHandle(pad);
		Sleep(50);
	}
	CHECK(!pad);
	CloseHandle(ov.hEvent);
}

static void remove_xbox360(void)
{
	unplug(1);
	CHECK(wait_pad(0, FALSE) == ERROR_DEVICE_NOT_CONNECTED);
}

static void many(void)
{
	DWORD i;

	for (i = 0; i < 4; i++)
		plug_in(10 + i, XBOX360);
	for (i = 0; i < 4; i++)
		CHECK(!wait_pad(i, TRUE), "%lu", i);
	for (i = 0; i < 4; i++)
		unplug(10 + i);
	for (i = 0; i < 4; i++)
		CHECK(wait_pad(i, FALSE) == ERROR_DEVICE_NOT_CONNECTED, "%lu", i);
}

#define HIDHIDE(n)	CTL_CODE(32769, 2048 + (n), METHOD_BUFFERED, FILE_READ_DATA)
#define GET_PROGRAMS	HIDHIDE(0)
#define SET_PROGRAMS	HIDHIDE(1)
#define GET_HIDDEN	HIDHIDE(2)
#define SET_HIDDEN	HIDHIDE(3)
#define GET_ACTIVE	HIDHIDE(4)
#define SET_ACTIVE	HIDHIDE(5)

enum { SEE_XINPUT = 1, SEE_DS4 = 2, SEE_XBOX_HID = 4, SEE_ALL = 7 };

/* what this process gets to see, for the exit code */
static int look(void)
{
	HIDD_ATTRIBUTES attr = { sizeof(attr) };
	int seen = 0;
	HANDLE handle;
	GUID guid;
	DWORD i;

	HidD_GetHidGuid(&guid);
	for (i = 0; (handle = open_interface(&guid, i, 0)); i++) {
		if (handle == INVALID_HANDLE_VALUE)
			continue;
		if (HidD_GetAttributes(handle, &attr) && attr.VendorID == 0x054c && attr.ProductID == 0x05c4)
			seen |= SEE_DS4;
		if (HidD_GetAttributes(handle, &attr) && attr.VendorID == 0x045e && attr.ProductID == 0x028e)
			seen |= SEE_XBOX_HID;
		CloseHandle(handle);
	}
	if (!wait_pad(0, TRUE))
		seen |= SEE_XINPUT;
	return seen;
}

static DWORD look_from_new_process(void)
{
	STARTUPINFOW si = { sizeof(si) };
	WCHAR name[MAX_PATH], cmd[MAX_PATH + 20];
	PROCESS_INFORMATION pi;
	DWORD code = ~0u;

	GetModuleFileNameW(NULL, name, ARRAYSIZE(name));
	swprintf(cmd, ARRAYSIZE(cmd), L"\"%ls\" look", name);
	CHECK(CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
	CHECK(WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	return code;
}

/* append the names of the devices with this text in it, and those above them up to the bus */
static WCHAR *add_devices(WCHAR *list, const WCHAR *text)
{
	SP_DEVINFO_DATA device = { sizeof(device) };
	WCHAR id[200];
	DWORD i, n = 0;
	HDEVINFO set;

	set = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
	for (i = 0; SetupDiEnumDeviceInfo(set, i, &device); i++) {
		if (!SetupDiGetDeviceInstanceIdW(set, &device, id, ARRAYSIZE(id), NULL) || !wcsstr(id, text))
			continue;
		wcscpy(list, id);
		list += wcslen(list) + 1;
		n++;
	}
	SetupDiDestroyDeviceInfoList(set);
	CHECK(n >= 2, "%lu devices with %ls", n, text);
	*list = 0;
	return list;
}

static void hide(void)
{
	WCHAR *hidden = calloc(4096, sizeof(WCHAR)), *end, name[MAX_PATH + 1] = L"";
	WCHAR *old_programs = calloc(4096, sizeof(WCHAR)), *old_hidden = calloc(4096, sizeof(WCHAR));
	DWORD i, seen, size, len, programs_size = 0, hidden_size = 0;
	BOOLEAN active, old_active;
	HANDLE driver;

	driver = CreateFileW(L"\\\\.\\HidHide", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
			     OPEN_EXISTING, 0, NULL);
	if (driver == INVALID_HANDLE_VALUE) {
		printf("     HidHide isn't installed\n");
		return;
	}
	CHECK(DeviceIoControl(driver, GET_PROGRAMS, NULL, 0, old_programs, 8192, &programs_size, NULL));
	CHECK(DeviceIoControl(driver, GET_HIDDEN, NULL, 0, old_hidden, 8192, &hidden_size, NULL));
	CHECK(DeviceIoControl(driver, GET_ACTIVE, NULL, 0, &old_active, 1, &size, NULL) && size == 1);

	plug_in(1, XBOX360);
	plug_in(2, DUALSHOCK4);
	for (i = 0; i < 100 && (seen = look()) != SEE_ALL; i++)
		Sleep(50);
	CHECK(seen == SEE_ALL, "%lu", seen);

	end = add_devices(hidden, L"VID_045E&PID_028E");
	end = add_devices(end, L"VID_054C&PID_05C4");
	CHECK(DeviceIoControl(driver, SET_PROGRAMS, L"\0", 2, NULL, 0, &size, NULL));
	CHECK(DeviceIoControl(driver, SET_HIDDEN, hidden, (end + 1 - hidden) * sizeof(WCHAR), NULL, 0, &size, NULL));
	CHECK(DeviceIoControl(driver, GET_HIDDEN, NULL, 0, NULL, 0, &size, NULL) && size > 100, "%lu", size);

	active = FALSE;
	CHECK(DeviceIoControl(driver, SET_ACTIVE, &active, 1, NULL, 0, &size, NULL));
	CHECK((seen = look_from_new_process()) == SEE_ALL, "off: %lu", seen);
	active = TRUE;
	CHECK(DeviceIoControl(driver, SET_ACTIVE, &active, 1, NULL, 0, &size, NULL));
	CHECK((seen = look_from_new_process()) == 0, "on: %lu", seen);
	if (!seen) {
		printf("     HidHide hid them\n");
	} else {
		active = 2;
		DeviceIoControl(driver, GET_ACTIVE, NULL, 0, &active, 1, &size, NULL);
		printf("     active %d, now a new process sees %lu, this one %d, hidden:\n", active, look_from_new_process(), look());
		memset(hidden, 0, 4096 * sizeof(WCHAR));
		DeviceIoControl(driver, GET_HIDDEN, NULL, 0, hidden, 8192, &size, NULL);
		for (end = hidden; *end; end += wcslen(end) + 1)
			printf("       %ls\n", end);
	}

	/* programs in the list still see everything */
	memset(name, 0, sizeof(name));
	len = MAX_PATH;
	CHECK(QueryFullProcessImageNameW(GetCurrentProcess(), PROCESS_NAME_NATIVE, name, &len));
	CHECK(DeviceIoControl(driver, SET_PROGRAMS, name, (wcslen(name) + 2) * sizeof(WCHAR), NULL, 0, &size, NULL));
	CHECK((seen = look_from_new_process()) == SEE_ALL, "for %ls: %lu", name, seen);

	CHECK(DeviceIoControl(driver, SET_PROGRAMS, old_programs, max(programs_size, 2), NULL, 0, &size, NULL));
	CHECK(DeviceIoControl(driver, SET_HIDDEN, old_hidden, max(hidden_size, 2), NULL, 0, &size, NULL));
	CHECK(DeviceIoControl(driver, SET_ACTIVE, &old_active, 1, NULL, 0, &size, NULL));
	CloseHandle(driver);
	unplug(1);
	unplug(2);
	CHECK(wait_pad(0, FALSE) == ERROR_DEVICE_NOT_CONNECTED);
	free(hidden);
	free(old_programs);
	free(old_hidden);
}

int main(int argc, char **argv)
{
	int count = argc > 1 ? atoi(argv[1]) : 2;
	DWORD version[2] = { sizeof(version), 1 };

	if (argc > 1 && !strcmp(argv[1], "look"))
		return look();
	bus = open_interface(&GUID_VIGEM, 0, FILE_FLAG_OVERLAPPED);
	CHECK(bus && bus != INVALID_HANDLE_VALUE, "is ViGEmBus installed?");
	if (!bus || bus == INVALID_HANDLE_VALUE)
		return finish("vigem");
	CHECK(!request(CHECK_VERSION, version, sizeof(version)));
	while (count--) {
		RUN(xbox360);
		RUN(dualshock4);
		RUN(remove_xbox360);
		RUN(many);
	}
	RUN(hide);
	CloseHandle(bus);
	return finish("vigem");
}
