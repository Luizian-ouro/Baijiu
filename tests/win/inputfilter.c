// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Drivers that filter keyboards and mice: testinput.sys gets into the class
 * filters, sees, changes, swallows and adds input, and this program looks at
 * what arrives as messages and as raw input.  Run it with inputfilter.py, that
 * presses the keys and moves the mouse.
 */
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <initguid.h>
#include <ntddkbd.h>
#include <ntddmou.h>
#include <hidsdi.h>
#include "wintest.h"
#include "testinput.h"

#define SERVICE "lswinput"
#define CLASSES "System\\CurrentControlSet\\Control\\Class\\"

static const char *const class_keys[] = {
	CLASSES "{4d36e96b-e325-11ce-bfc1-08002be10318}", CLASSES "{4d36e96f-e325-11ce-bfc1-08002be10318}",
};
static const char *const class_drivers[] = { "kbdclass", "mouclass" };
static const GUID class_guids[] = {
	{ 0x4d36e96b, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } },
	{ 0x4d36e96f, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } },
};

static HANDLE device = INVALID_HANDLE_VALUE;
static HWND window;
static char driver_path[MAX_PATH];

/* what has arrived since the last time */
static struct {
	char keys[200];		/* "+41 -41" */
	char raw_keys[200];	/* "1e+ 1e-" */
	char buttons[200];	/* "l+ l-" */
	char raw_buttons[200];	/* flags */
	LONG raw_x, raw_y;
	int moves, raw_moves;
	POINT pos;
} got;

static void add(char *list, size_t size, const char *format, ...)
{
	size_t len = strlen(list);
	va_list args;

	if (len && len + 1 < size)
		list[len++] = ' ';
	va_start(args, format);
	vsnprintf(list + len, size - len, format, args);
	va_end(args);
}
#define ADD(list, ...) add(got.list, sizeof(got.list), __VA_ARGS__)

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	RAWINPUT raw;
	UINT size = sizeof(raw);

	switch (msg) {
	case WM_KEYDOWN:
	case WM_SYSKEYDOWN:
		if (!(lparam & 0x40000000))
			ADD(keys, "+%02x", (int)wparam);
		return 0;
	case WM_KEYUP:
	case WM_SYSKEYUP:
		ADD(keys, "-%02x", (int)wparam);
		return 0;
	case WM_LBUTTONDOWN: ADD(buttons, "l+"); return 0;
	case WM_LBUTTONUP: ADD(buttons, "l-"); return 0;
	case WM_RBUTTONDOWN: ADD(buttons, "r+"); return 0;
	case WM_RBUTTONUP: ADD(buttons, "r-"); return 0;
	case WM_MBUTTONDOWN: ADD(buttons, "m+"); return 0;
	case WM_MBUTTONUP: ADD(buttons, "m-"); return 0;
	case WM_MOUSEWHEEL: ADD(buttons, "w%d", GET_WHEEL_DELTA_WPARAM(wparam)); return 0;
	case WM_MOUSEMOVE: got.moves++; return 0;
	case WM_INPUT:
		if (GetRawInputData((HRAWINPUT)lparam, RID_INPUT, &raw, &size, sizeof(raw.header)) == ~0u)
			break;
		if (raw.header.dwType == RIM_TYPEKEYBOARD) {
			ADD(raw_keys, "%02x%c", raw.data.keyboard.MakeCode, raw.data.keyboard.Flags & RI_KEY_BREAK ? '-' : '+');
		} else if (raw.header.dwType == RIM_TYPEMOUSE) {
			if (raw.data.mouse.usButtonFlags)
				ADD(raw_buttons, "%x", raw.data.mouse.usButtonFlags);
			if (!(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
				got.raw_x += raw.data.mouse.lLastX;
				got.raw_y += raw.data.mouse.lLastY;
			}
			got.raw_moves += raw.data.mouse.lLastX || raw.data.mouse.lLastY;
		}
		break;
	}
	return DefWindowProcA(hwnd, msg, wparam, lparam);
}

static void pump(DWORD ms)
{
	DWORD end = GetTickCount() + ms;
	LONG left;
	MSG msg;

	while ((left = end - GetTickCount()) > 0) {
		if (MsgWaitForMultipleObjects(0, NULL, FALSE, left, QS_ALLINPUT) == WAIT_TIMEOUT)
			break;
		while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
			DispatchMessageA(&msg);
	}
}

static const char *ask(const char *format, ...)
{
	static char answer[100];
	va_list args;

	pump(50);
	memset(&got, 0, sizeof(got));
	va_start(args, format);
	printf("do ");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	fflush(stdout);
	if (!fgets(answer, sizeof(answer), stdin))
		exit(1);
	pump(700);
	GetCursorPos(&got.pos);
	return answer;
}

static struct input_state *get_state(void)
{
	static struct input_state state;
	DWORD size;

	memset(&state, 0, sizeof(state));
	CHECK(DeviceIoControl(device, IOCTL_INPUT_GET_STATE, NULL, 0, &state, sizeof(state), &size, NULL));
	return &state;
}

static void set_modes(ULONG keyboard, ULONG mouse, ULONG above)
{
	struct input_modes modes = { keyboard, mouse, above };
	DWORD size;

	CHECK(DeviceIoControl(device, IOCTL_INPUT_SET_MODE, &modes, sizeof(modes), NULL, 0, &size, NULL));
}

static void run_checks(DWORD code)
{
	char text[4000] = "";
	DWORD size;

	CHECK(DeviceIoControl(device, code, NULL, 0, text, sizeof(text), &size, NULL));
	CHECK(!text[0], "\n%s", text);
}

static void set_filters(int class, const char *first)
{
	char value[100];
	DWORD size = 0;
	HKEY key;

	if (first)
		size = sprintf(value, "%s", first) + 1;
	size += sprintf(value + size, "%s", class_drivers[class]) + 1;
	value[size++] = 0;
	CHECK(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, class_keys[class], 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key));
	CHECK(!RegSetValueExA(key, "UpperFilters", 0, REG_MULTI_SZ, (BYTE *)value, size));
	RegCloseKey(key);
}

/* restart all devices of a class, so that its filters are there */
static void restart_devices(int class)
{
	SP_PROPCHANGE_PARAMS params = { { sizeof(params.ClassInstallHeader), DIF_PROPERTYCHANGE }, DICS_PROPCHANGE,
					DICS_FLAG_GLOBAL };
	SP_DEVINFO_DATA info = { sizeof(info) };
	HDEVINFO set = SetupDiGetClassDevsA(&class_guids[class], NULL, NULL, DIGCF_PRESENT);
	int i;

	for (i = 0; SetupDiEnumDeviceInfo(set, i, &info); i++)
		CHECK(SetupDiSetClassInstallParamsA(set, &info, &params.ClassInstallHeader, sizeof(params)) &&
		      SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &info));
	CHECK(i == 1, "class %d has %d devices", class, i);
	SetupDiDestroyDeviceInfoList(set);
}

static BOOL install_filter(void)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), service;
	int i;

	/* it belongs to no group, and nothing but the class tells what it's for */
	service = CreateServiceA(manager, SERVICE, SERVICE, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
				 SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, driver_path, NULL, NULL, NULL, NULL, NULL);
	if (!service && GetLastError() == ERROR_SERVICE_EXISTS) {
		service = OpenServiceA(manager, SERVICE, SERVICE_ALL_ACCESS);
		ChangeServiceConfigA(service, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, driver_path, NULL,
				     NULL, NULL, NULL, NULL, NULL);
	}
	CHECK(service != NULL);
	CloseServiceHandle(service);
	CloseServiceHandle(manager);

	for (i = 0; i < 2; i++) {
		set_filters(i, SERVICE);
		restart_devices(i);
	}
	for (i = 0; i < 50 && device == INVALID_HANDLE_VALUE; i++) {
		device = CreateFileA("\\\\.\\LswInput", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
		if (device == INVALID_HANDLE_VALUE)
			Sleep(100);
	}
	CHECK(device != INVALID_HANDLE_VALUE);
	return device != INVALID_HANDLE_VALUE;
}

static void remove_filter(void)
{
	SC_HANDLE manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS), service;
	int i;

	if (device != INVALID_HANDLE_VALUE)
		CloseHandle(device);
	for (i = 0; i < 2; i++) {
		set_filters(i, NULL);
		restart_devices(i);
	}
	service = OpenServiceA(manager, SERVICE, SERVICE_ALL_ACCESS);
	CHECK(DeleteService(service));
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
}

/* programs may ask for attributes, but not read */
static void test_interface(void)
{
	static const GUID *const guids[] = { &GUID_DEVINTERFACE_KEYBOARD, &GUID_DEVINTERFACE_MOUSE };
	union {
		SP_DEVICE_INTERFACE_DETAIL_DATA_A detail;
		char space[600];
	} path;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	KEYBOARD_ATTRIBUTES keyboard = { { 0 } };
	MOUSE_ATTRIBUTES mouse = { 0 };
	HDEVINFO set;
	HANDLE file;
	DWORD size;
	HKEY key;
	int i;

	for (i = 0; i < 2; i++) {
		set = SetupDiGetClassDevsA(guids[i], NULL, NULL, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
		CHECK(SetupDiEnumDeviceInterfaces(set, NULL, guids[i], 0, &iface));
		path.detail.cbSize = sizeof(path.detail);
		CHECK(SetupDiGetDeviceInterfaceDetailA(set, &iface, &path.detail, sizeof(path), NULL, NULL));
		SetupDiDestroyDeviceInfoList(set);

		file = CreateFileA(path.detail.DevicePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
				   OPEN_EXISTING, 0, NULL);
		CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED, "%s", path.detail.DevicePath);
		if (file != INVALID_HANDLE_VALUE)
			CloseHandle(file);
		file = CreateFileA(path.detail.DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0,
				   NULL);
		CHECK(file != INVALID_HANDLE_VALUE, "%s", path.detail.DevicePath);
		if (i)
			CHECK(DeviceIoControl(file, IOCTL_MOUSE_QUERY_ATTRIBUTES, NULL, 0, &mouse, sizeof(mouse), &size, NULL) &&
			      size == sizeof(mouse) && mouse.NumberOfButtons >= 3);
		else
			CHECK(DeviceIoControl(file, IOCTL_KEYBOARD_QUERY_ATTRIBUTES, NULL, 0, &keyboard, sizeof(keyboard),
					      &size, NULL) && size == sizeof(keyboard) && keyboard.NumberOfFunctionKeys == 12);
		CloseHandle(file);

		CHECK(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, i ? "HARDWARE\\DEVICEMAP\\PointerClass" :
				     "HARDWARE\\DEVICEMAP\\KeyboardClass", 0, KEY_READ, &key));
		CHECK(!RegQueryValueExA(key, i ? "\\Device\\PointerClass0" : "\\Device\\KeyboardClass0", NULL, NULL, NULL, NULL));
		RegCloseKey(key);
	}
}

/* everything as the user does it */
static void test_unfiltered(void)
{
	POINT start;

	ask("key a");
	CHECK(!strcmp(got.keys, "+41 -41"), "%s", got.keys);
	CHECK(!strcmp(got.raw_keys, "1e+ 1e-"), "%s", got.raw_keys);
	ask("key --delay 60 shift+Right Pause Num_Lock Num_Lock");
	CHECK(!strcmp(got.keys, "+10 +27 -10 -27 +13 -13 +90 -90 +90 -90"), "%s", got.keys);

	ask("mousemove 250 200");
	CHECK(got.pos.x == 250 && got.pos.y == 200, "%ld,%ld", got.pos.x, got.pos.y);
	start = got.pos;
	ask("mousemove_relative 20 10");
	CHECK(got.pos.x == start.x + 20 && got.pos.y == start.y + 10, "%ld,%ld", got.pos.x, got.pos.y);
	CHECK(got.moves > 0 && got.raw_x == 20 && got.raw_y == 10, "%d moves, raw %ld,%ld", got.moves, got.raw_x, got.raw_y);
	ask("click 1 click 3 click 4");
	CHECK(!strcmp(got.buttons, "l+ l- r+ r- w120"), "%s", got.buttons);
	CHECK(!strcmp(got.raw_buttons, "1 2 4 8 400"), "%s", got.raw_buttons);
}

static void test_pass(void)
{
	struct input_state *state;

	set_modes(MODE_PASS, MODE_PASS, MODE_PASS);
	test_unfiltered();
	state = get_state();
	CHECK(state->keyboards == 1 && state->mice == 1, "%lu, %lu", state->keyboards, state->mice);
	CHECK(!state->bad_irql, "%lu", state->bad_irql);
	/* Pause has another one */
	CHECK(state->key_count == 14, "%lu packets", state->key_count);
	CHECK(state->keys[0].MakeCode == 0x1e && !state->keys[0].Flags && state->keys[1].MakeCode == 0x1e &&
	      state->keys[1].Flags == KEY_BREAK, "%#x, %#x", state->keys[0].MakeCode, state->keys[1].Flags);
	CHECK(state->keys[2].MakeCode == 0x2a && !state->keys[2].Flags, "%#x, %#x", state->keys[2].MakeCode,
	      state->keys[2].Flags);
	CHECK(state->keys[3].MakeCode == 0x4d && state->keys[3].Flags == KEY_E0, "%#x, %#x", state->keys[3].MakeCode,
	      state->keys[3].Flags);
	CHECK(state->keys[6].MakeCode == 0x1d && state->keys[6].Flags == KEY_E1, "%#x, %#x", state->keys[6].MakeCode,
	      state->keys[6].Flags);
	CHECK(state->keys[7].MakeCode == 0x45 && !state->keys[7].Flags, "%#x, %#x", state->keys[7].MakeCode,
	      state->keys[7].Flags);
	CHECK(state->keys[10].MakeCode == 0x45 && !state->keys[10].Flags, "%#x, %#x", state->keys[10].MakeCode,
	      state->keys[10].Flags);

	set_modes(MODE_PASS, MODE_PASS, MODE_PASS);
	ask("mousemove_relative 20 10 click 1 click 5");
	state = get_state();
	CHECK(state->mouse_count == 4, "%lu packets", state->mouse_count);
	CHECK(state->motion[0].LastX == 20 && state->motion[0].LastY == 10 && !state->motion[0].Flags, "%ld,%ld",
	      state->motion[0].LastX, state->motion[0].LastY);
	CHECK(state->motion[1].ButtonFlags == MOUSE_LEFT_BUTTON_DOWN && !state->motion[1].LastX, "%#x",
	      state->motion[1].ButtonFlags);
	CHECK(state->motion[2].ButtonFlags == MOUSE_LEFT_BUTTON_UP, "%#x", state->motion[2].ButtonFlags);
	CHECK(state->motion[3].ButtonFlags == MOUSE_WHEEL && (SHORT)state->motion[3].ButtonData == -120, "%#x, %d",
	      state->motion[3].ButtonFlags, (SHORT)state->motion[3].ButtonData);
}

/* the host's pointer has to be where the one of the programs is */
static void check_position(LONG x, LONG y)
{
	POINT expected, host = { 0 };

	CHECK(got.pos.x == x && got.pos.y == y, "%ld,%ld, expected %ld,%ld", got.pos.x, got.pos.y, x, y);
	expected = got.pos;
	sscanf(ask("position"), "%ld %ld", &host.x, &host.y);
	CHECK(host.x == expected.x && host.y == expected.y, "%ld,%ld, expected %ld,%ld", host.x, host.y, expected.x,
	      expected.y);
	CHECK(got.pos.x == x && got.pos.y == y, "%ld,%ld, expected %ld,%ld", got.pos.x, got.pos.y, x, y);
}

static void test_change(void)
{
	set_modes(MODE_CHANGE, MODE_CHANGE, MODE_PASS);
	ask("key --delay 60 a c");
	CHECK(!strcmp(got.keys, "+42 -42 +43 -43"), "%s", got.keys);
	CHECK(!strcmp(got.raw_keys, "30+ 30- 2e+ 2e-"), "%s", got.raw_keys);

	set_modes(MODE_CHANGE, MODE_PASS, MODE_PASS);
	ask("mousemove 250 200");
	set_modes(MODE_CHANGE, MODE_CHANGE, MODE_PASS);
	ask("mousemove_relative 20 10");
	CHECK(got.raw_x == -20 && got.raw_y == -10, "raw %ld,%ld", got.raw_x, got.raw_y);
	check_position(230, 190);
	ask("click 1 click 3 click 4");
	CHECK(!strcmp(got.buttons, "r+ r- l+ l- w120"), "%s", got.buttons);
	CHECK(!strcmp(got.raw_buttons, "4 8 1 2 400"), "%s", got.raw_buttons);
	/* a lot of motion, without a rest */
	ask("mousemove_relative 2 1 sleep 0.02 mousemove_relative 2 1 sleep 0.02 mousemove_relative 2 1 sleep 0.02 "
	    "mousemove_relative 2 1 sleep 0.02 mousemove_relative 2 1");
	CHECK(got.raw_x == -10 && got.raw_y == -5, "raw %ld,%ld", got.raw_x, got.raw_y);
	check_position(220, 185);
}

static void test_swallow(void)
{
	struct input_state *state;

	set_modes(MODE_SWALLOW, MODE_PASS, MODE_PASS);
	ask("mousemove 250 200");
	set_modes(MODE_SWALLOW, MODE_SWALLOW, MODE_PASS);
	ask("key a");
	CHECK(!got.keys[0] && !got.raw_keys[0], "%s, %s", got.keys, got.raw_keys);
	ask("mousemove_relative 20 10 click 1");
	CHECK(!got.buttons[0] && !got.raw_buttons[0], "%s, %s", got.buttons, got.raw_buttons);
	CHECK(!got.raw_moves, "%d", got.raw_moves);
	check_position(250, 200);
	state = get_state();
	CHECK(state->key_count == 2 && state->mouse_count >= 3, "%lu, %lu", state->key_count, state->mouse_count);
}

static void test_add(void)
{
	KEYBOARD_INPUT_DATA keys[4] = {
		{ 0, 0x23 }, { 0, 0x23, KEY_BREAK }, { 0, 0x48, KEY_E0 }, { 0, 0x48, KEY_E0 | KEY_BREAK }
	};
	MOUSE_INPUT_DATA motion[3] = { { 0 } };
	DWORD size;

	/* one more for each */
	set_modes(MODE_DOUBLE, MODE_PASS, MODE_PASS);
	ask("mousemove 250 200");
	ask("key a");
	CHECK(!strcmp(got.keys, "+41 +43 -41 -43"), "%s", got.keys);
	CHECK(!strcmp(got.raw_keys, "1e+ 2e+ 1e- 2e-"), "%s", got.raw_keys);
	set_modes(MODE_DOUBLE, MODE_DOUBLE, MODE_PASS);
	ask("mousemove_relative 20 10");
	CHECK(got.raw_x == 21 && got.raw_y == 11, "raw %ld,%ld", got.raw_x, got.raw_y);
	check_position(271, 211);

	/* later, from another thread */
	set_modes(MODE_LATER, MODE_LATER, MODE_PASS);
	ask("key --delay 60 a");
	CHECK(!strcmp(got.keys, "+41 -41"), "%s", got.keys);
	ask("mousemove_relative 20 10");
	check_position(291, 221);

	/* and without any from the user */
	set_modes(MODE_PASS, MODE_PASS, MODE_PASS);
	pump(100);
	memset(&got, 0, sizeof(got));
	CHECK(DeviceIoControl(device, IOCTL_INPUT_ADD_KEYS, keys, sizeof(keys), NULL, 0, &size, NULL));
	motion[0].LastX = -30;
	motion[0].LastY = -20;
	motion[1].ButtonFlags = MOUSE_MIDDLE_BUTTON_DOWN;
	motion[2].ButtonFlags = MOUSE_MIDDLE_BUTTON_UP;
	CHECK(DeviceIoControl(device, IOCTL_INPUT_ADD_MOUSE, motion, sizeof(motion), NULL, 0, &size, NULL));
	pump(700);
	GetCursorPos(&got.pos);
	CHECK(!strcmp(got.keys, "+48 -48 +26 -26"), "%s", got.keys);
	CHECK(!strcmp(got.raw_keys, "23+ 23- 48+ 48-"), "%s", got.raw_keys);
	CHECK(!strcmp(got.buttons, "m+ m-"), "%s", got.buttons);
	CHECK(got.raw_x == -30 && got.raw_y == -20, "raw %ld,%ld", got.raw_x, got.raw_y);
	check_position(261, 201);
}

static BOOLEAN NTAPI insert_codes(void *context, char *codes, ULONG count)
{
	char *text = context;
	ULONG i;

	for (i = 0; i < count; i++)
		sprintf(text + strlen(text), "%02x ", (BYTE)codes[i]);
	return strlen(text) < 60;
}

static NTSTATUS translate(USAGE *usages, ULONG count, HIDP_KEYBOARD_DIRECTION direction,
			  HIDP_KEYBOARD_MODIFIER_STATE *state, char *text)
{
	text[0] = 0;
	/* the headers of mingw have the wrong calling convention for the function */
	return HidP_TranslateUsagesToI8042ScanCodes(usages, count, direction, state,
						    (PHIDP_INSERT_SCANCODES)insert_codes, text);
}

/* drivers for keyboards make scan codes from the reports with this */
static void test_scan_codes(void)
{
	USAGE usages[] = { 0x04, 0x4f, 0x48, 0xe5, 0 }, many[40], unknown[] = { 0x05, 0xf0 };
	HIDP_KEYBOARD_MODIFIER_STATE state = { 0 };
	char text[100];
	NTSTATUS status;
	int i;

	status = translate(usages, 5, HidP_Keyboard_Make, &state, text);
	CHECK(status == HIDP_STATUS_SUCCESS, "%#lx", status);
	CHECK(!strcmp(text, "1e e0 4d e1 1d 45 36 "), "%s", text);
	CHECK(state.ul == 0x20 && state.RightShift, "%#lx", state.ul);
	status = translate(usages, 5, HidP_Keyboard_Break, &state, text);
	CHECK(status == HIDP_STATUS_SUCCESS, "%#lx", status);
	CHECK(!strcmp(text, "9e e0 cd e1 9d c5 b6 "), "%s", text);
	CHECK(!state.ul, "%#lx", state.ul);
	status = translate(unknown, 2, HidP_Keyboard_Make, &state, text);
	CHECK(status == HIDP_STATUS_I8242_TRANS_UNKNOWN, "%#lx", status);
	for (i = 0; i < 40; i++)
		many[i] = 0x04;
	status = translate(many, 40, HidP_Keyboard_Make, &state, text);
	CHECK(status == HIDP_STATUS_BUFFER_TOO_SMALL, "%#lx", status);
}

/* as key loggers do it */
static void test_above(void)
{
	struct input_state *state;
	ULONG attach = TRUE;
	DWORD size;

	set_modes(MODE_PASS, MODE_PASS, MODE_PASS);
	CHECK(DeviceIoControl(device, IOCTL_INPUT_ATTACH, &attach, sizeof(attach), NULL, 0, &size, NULL));
	/* Windows is waiting for this one below already */
	ask("key x");
	CHECK(!strcmp(got.keys, "+58 -58"), "%s", got.keys);
	set_modes(MODE_PASS, MODE_PASS, MODE_CHANGE);
	ask("key --delay 60 a c");
	CHECK(!strcmp(got.keys, "+44 -44 +43 -43"), "%s", got.keys);
	state = get_state();
	CHECK(state->above_count == 4, "%lu", state->above_count);
	CHECK(state->above[0].MakeCode == 0x1e && state->above[1].Flags == KEY_BREAK, "%#x", state->above[0].MakeCode);
	attach = FALSE;
	CHECK(DeviceIoControl(device, IOCTL_INPUT_ATTACH, &attach, sizeof(attach), NULL, 0, &size, NULL));
	ask("key x");
	ask("key a");
	CHECK(!strcmp(got.keys, "+41 -41"), "%s", got.keys);
}

static void test_fast(void)
{
	char expected[200] = "";
	int i;

	set_modes(MODE_CHANGE, MODE_PASS, MODE_PASS);
	for (i = 0; i < 10; i++)
		strcat(expected, i ? " +42 -42 +43 -43" : "+42 -42 +43 -43");
	ask("key --delay 1 a c a c a c a c a c a c a c a c a c a c");
	CHECK(!strcmp(got.keys, expected), "%s", got.keys);
	set_modes(MODE_PASS, MODE_PASS, MODE_PASS);
}

static void test_driver(void)
{
	run_checks(IOCTL_INPUT_CHECK);
}

static void test_find_drivers(void)
{
	run_checks(IOCTL_INPUT_FIND_DRIVERS);
}

static void create_window(void)
{
	WNDCLASSA class = { 0, window_proc, 0, 0, GetModuleHandleA(NULL), 0, 0, 0, 0, "lsw input" };
	RAWINPUTDEVICE devices[] = { { 1, 6 }, { 1, 2 } };

	RegisterClassA(&class);
	window = CreateWindowExA(WS_EX_TOPMOST, "lsw input", "lsw input", WS_POPUP | WS_VISIBLE, 50, 50, 500, 400, 0, 0,
				 class.hInstance, NULL);
	SetForegroundWindow(window);
	pump(500);
	ask("focus");
	CHECK(RegisterRawInputDevices(devices, 2, sizeof(devices[0])));
	ask("mousemove 200 200");
	ask("mousemove 210 210");
}

int main(int argc, char **argv)
{
	BOOL wow64 = FALSE;
	char *p;

	if (argc < 2 || strcmp(argv[1], "--with-input")) {
		printf("skipped: inputfilter.py runs this\n");
		return 0;
	}
	IsWow64Process(GetCurrentProcess(), &wow64);
	GetFullPathNameA(argv[0], sizeof(driver_path), driver_path, NULL);
	p = strrchr(driver_path, '\\');
	strcpy(p + 1, wow64 || sizeof(void *) == 8 ? "testinput64.sys" : "testinput32.sys");

	create_window();
	RUN(test_scan_codes);
	RUN(test_interface);
	RUN(test_unfiltered);
	if (install_filter()) {
		RUN(test_driver);
		RUN(test_pass);
		RUN(test_change);
		RUN(test_swallow);
		RUN(test_add);
		RUN(test_fast);
		RUN(test_above);
		RUN(test_find_drivers);
		RUN(test_pass);
	}
	RUN(remove_filter);
	RUN(test_interface);
	RUN(test_unfiltered);
	DestroyWindow(window);
	return finish("inputfilter");
}
