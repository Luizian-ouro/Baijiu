// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Install a driver for an indirect display (testidd.dll, for UMDF 2 and
 * IddCx), use its monitors as every program does, and look at the pictures
 * that the driver gets.
 *
 *	idd64.exe [driver]
 *	idd32.exe window x y width height ms	what a 32-bit program shows there
 *
 * As on 64-bit Windows, only 64-bit programs can install it.
 */
#define COBJMACROS
#include "wintest.h"
#include <winioctl.h>
#include <d3d11.h>
#include <setupapi.h>
#include <newdev.h>
#include "testidd.h"

static const GUID interface_guid = IDD_INTERFACE;
static const GUID display_class = { 0x4d36e968, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };
static const char hardware_id[] = "Root\\LswIdd\0";
static const char inf[] =
	"[Version]\n"
	"Signature=\"$Windows NT$\"\n"
	"Class=Display\n"
	"ClassGuid={4d36e968-e325-11ce-bfc1-08002be10318}\n"
	"Provider=%Provider%\n"
	"DriverVer=12/28/2026,1.2.3.4\n"
	"[Manufacturer]\n"
	"%Provider%=Models,NTamd64\n"
	"[Models.NTamd64]\n"
	"%DeviceName%=Install,Root\\LswIdd\n"
	"[DestinationDirs]\n"
	"DefaultDestDir=12,UMDF\n"
	"[Files]\n"
	"lswidd.dll\n"
	"[Install.NT]\n"
	"Include=wudfrd.inf\n"
	"Needs=WUDFRD.NT\n"
	"CopyFiles=Files\n"
	"[Install.NT.HW]\n"
	"Include=wudfrd.inf\n"
	"Needs=WUDFRD.NT.HW\n"
	"AddReg=DeviceReg\n"
	"[DeviceReg]\n"
	"HKR,,UpperFilters,0x00010000,\"IndirectKmd\"\n"
	"[Install.NT.Services]\n"
	"Include=wudfrd.inf\n"
	"Needs=WUDFRD.NT.Services\n"
	"[Install.NT.Wdf]\n"
	"UmdfService=lswidd,Driver\n"
	"UmdfServiceOrder=lswidd\n"
	"UmdfKernelModeClientPolicy=AllowKernelModeClients\n"
	"[Driver]\n"
	"UmdfLibraryVersion=2.15.0\n"
	"ServiceBinary=%12%\\UMDF\\lswidd.dll\n"
	"UmdfExtensions=IddCx0102\n"
	"[SourceDisksNames]\n"
	"1=%DeviceName%\n"
	"[SourceDisksFiles]\n"
	"lswidd.dll=1\n"
	"[Strings]\n"
	"Provider=\"LSW\"\n"
	"DeviceName=\"LSW test display\"\n";

static HANDLE device = INVALID_HANDLE_VALUE;
static struct idd_state state;
static struct idd_pixels *pixels;
static COLORREF desktop;	/* the color of the background */

/* a monitor of the driver as programs see it */
struct display {
	WCHAR name[32];
	RECT rect;
	DISPLAYCONFIG_PATH_INFO path;
};

/***** the driver *****/

static int get_state(void)
{
	DWORD n = 0;

	return DeviceIoControl(device, IOCTL_IDD_STATE, NULL, 0, &state, sizeof(state), &n, NULL) &&
	       n == sizeof(state) && state.size == sizeof(state);
}

static int control(ULONG code, ULONG connector)
{
	DWORD n;

	return DeviceIoControl(device, code, &connector, sizeof(connector), NULL, 0, &n, NULL);
}

static int get_pixels(ULONG connector)
{
	DWORD n = 0;

	return DeviceIoControl(device, IOCTL_IDD_PIXELS, &connector, sizeof(connector), pixels, sizeof(*pixels), &n,
			       NULL) && n == sizeof(*pixels);
}

/***** windows *****/

static int display_changes;

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_DISPLAYCHANGE:
		if (!GetWindowLongPtrA(hwnd, GWLP_USERDATA))
			display_changes++;
		break;
	case WM_ERASEBKGND: {
		HBRUSH brush = CreateSolidBrush(GetWindowLongPtrA(hwnd, GWLP_USERDATA) & 0xffffff);
		RECT rect;

		GetClientRect(hwnd, &rect);
		FillRect((HDC)wp, &rect, brush);
		DeleteObject(brush);
		return 1;
	}
	}
	return DefWindowProcA(hwnd, msg, wp, lp);
}

static void pump(DWORD ms)
{
	double end = seconds() + ms / 1000.0;
	MSG msg;

	for (;;) {
		while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
			DispatchMessageA(&msg);
		if (seconds() >= end)
			return;
		MsgWaitForMultipleObjects(0, NULL, FALSE, 10, QS_ALLINPUT);
	}
}

/* 0xff000000 so that the color is never 0 */
static HWND create_window(DWORD ex_style, DWORD style, int x, int y, int width, int height, COLORREF color)
{
	HWND hwnd = CreateWindowExA(ex_style, "lsw idd", "LSW", style, x, y, width, height, NULL, NULL, NULL, NULL);

	SetWindowLongPtrA(hwnd, GWLP_USERDATA, color | 0xff000000);
	if (style & WS_VISIBLE)
		RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_UPDATENOW);
	return hwnd;
}

static void set_color(HWND hwnd, COLORREF color)
{
	SetWindowLongPtrA(hwnd, GWLP_USERDATA, color | 0xff000000);
	RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
}

static COLORREF pixel(int x, int y)
{
	ULONG data;

	if (x >= pixels->width || y >= pixels->height)
		return CLR_INVALID;
	data = pixels->data[y * pixels->width + x];
	return RGB(data >> 16 & 0xff, data >> 8 & 0xff, data & 0xff);
}

static int is_near(COLORREF a, COLORREF b)
{
	return a != CLR_INVALID && abs(GetRValue(a) - GetRValue(b)) < 3 && abs(GetGValue(a) - GetGValue(b)) < 3 &&
	       abs(GetBValue(a) - GetBValue(b)) < 3;
}

/* what the driver has got at some place, after a while */
static COLORREF wait_color(ULONG connector, int x, int y, COLORREF color)
{
	COLORREF found = CLR_INVALID;
	int i;

	for (i = 0; i < 250; i++) {
		if (get_pixels(connector) && is_near(found = pixel(x, y), color))
			return color;
		pump(20);
	}
	return found;
}
#define CHECK_COLOR(connector, x, y, color) do { \
	COLORREF color_ = (color), found_ = wait_color(connector, x, y, color_); \
	CHECK(found_ == color_, "%06lx instead of %06lx", found_, color_); \
} while (0)
/* the same for a frame that is there already */
#define CHECK_PIXEL(x, y, color) CHECK(is_near(pixel(x, y), color), "%06lx instead of %06lx", pixel(x, y), (COLORREF)(color))

/***** displays *****/

static int find_display(ULONG connector, struct display *display)
{
	static DISPLAYCONFIG_MODE_INFO modes[32];
	static DISPLAYCONFIG_PATH_INFO paths[16];
	UINT32 path_count = ARRAYSIZE(paths), mode_count = ARRAYSIZE(modes), i;
	const struct idd_monitor *monitor = &state.monitors[connector];
	DISPLAYCONFIG_SOURCE_DEVICE_NAME name;
	DEVMODEW mode = { .dmSize = sizeof(mode) };

	if (!get_state() || !monitor->connected ||
	    QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths, &mode_count, modes, NULL))
		return 0;
	for (i = 0; i < path_count; i++) {
		if (memcmp(&paths[i].targetInfo.adapterId, &monitor->luid, sizeof(monitor->luid)) ||
		    paths[i].targetInfo.id != monitor->target_id)
			continue;
		name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
		name.header.size = sizeof(name);
		name.header.adapterId = paths[i].sourceInfo.adapterId;
		name.header.id = paths[i].sourceInfo.id;
		if (DisplayConfigGetDeviceInfo(&name.header) ||
		    !EnumDisplaySettingsW(name.viewGdiDeviceName, ENUM_CURRENT_SETTINGS, &mode))
			return 0;
		wcscpy(display->name, name.viewGdiDeviceName);
		display->path = paths[i];
		SetRect(&display->rect, 0, 0, mode.dmPelsWidth, mode.dmPelsHeight);
		OffsetRect(&display->rect, mode.dmPosition.x, mode.dmPosition.y);
		return 1;
	}
	return 0;
}

static int wait_display(ULONG connector, struct display *display)
{
	int i;

	for (i = 0; i < 100; i++) {
		if (find_display(connector, display))
			return 1;
		pump(100);
	}
	return 0;
}

/* until the driver has been told about a mode, and has got the first frame with it */
static int wait_mode(ULONG connector, ULONG width, ULONG height)
{
	const struct idd_monitor *monitor = &state.monitors[connector];
	int i;

	for (i = 0; i < 250; i++) {
		if (get_state() && monitor->active && monitor->width == width && monitor->height == height &&
		    get_pixels(connector) && pixels->width == width && pixels->height == height)
			return 1;
		pump(20);
	}
	return 0;
}

static int count_displays(void)
{
	return GetSystemMetrics(SM_CMONITORS);
}

static int wait_count(int count)
{
	int i;

	for (i = 0; i < 100 && count_displays() != count; i++)
		pump(100);
	return count_displays();
}

/* is it the only one with this mode? */
static int has_mode(const WCHAR *name, ULONG width, ULONG height, ULONG frequency)
{
	DEVMODEW mode = { .dmSize = sizeof(mode) };
	int i, n = 0;

	for (i = 0; EnumDisplaySettingsW(name, i, &mode); i++)
		n += mode.dmPelsWidth == width && mode.dmPelsHeight == height && mode.dmDisplayFrequency == frequency &&
		     mode.dmBitsPerPel == 32;
	return n == 1;
}

static int count_modes(const WCHAR *name)
{
	DEVMODEW mode = { .dmSize = sizeof(mode) };
	int i, n = 0;

	for (i = 0; EnumDisplaySettingsW(name, i, &mode); i++)
		n += mode.dmBitsPerPel == 32;
	return n;
}

static BOOL CALLBACK count_monitor(HMONITOR monitor, HDC dc, RECT *rect, LPARAM lp)
{
	struct display *display = (struct display *)lp;
	MONITORINFOEXW info = { { sizeof(info) } };

	CHECK(GetMonitorInfoW(monitor, (MONITORINFO *)&info));
	if (!wcscmp(info.szDevice, display->name)) {
		CHECK(EqualRect(&info.rcMonitor, &display->rect) && EqualRect(&info.rcWork, &display->rect));
		CHECK(!info.dwFlags, "%#lx", info.dwFlags);
		CHECK(MonitorFromPoint((POINT){ display->rect.left + 5, display->rect.top + 5 }, 0) == monitor);
		display->name[0] = 0;
	} else {
		RECT common;

		CHECK(!IntersectRect(&common, &info.rcMonitor, &display->rect), "%ls", info.szDevice);
	}
	return TRUE;
}

static void check_edid(const WCHAR *id)
{
	WCHAR path[200] = L"System\\CurrentControlSet\\Enum\\";
	WCHAR *p = path + wcslen(path);
	UCHAR data[256];
	DWORD size = sizeof(data);

	/* \\?\DISPLAY#LSW1234#instance#{class} */
	wcscpy(p, id + 4);
	*wcsrchr(p, '#') = 0;
	for (; *p; p++)
		if (*p == '#')
			*p = '\\';
	wcscat(path, L"\\Device Parameters");
	CHECK(!RegGetValueW(HKEY_LOCAL_MACHINE, path, L"EDID", RRF_RT_REG_BINARY, NULL, data, &size), "%ls", path);
	CHECK(size == 128 && !memcmp(data, "\0\xff\xff\xff\xff\xff\xff\0\x32\x77\x34\x12", 12), "%lu", size);
}

static void test_displays(void)
{
	DISPLAYCONFIG_TARGET_DEVICE_NAME target;
	DISPLAY_DEVICEW gpu = { sizeof(gpu) }, monitor = { sizeof(monitor) };
	DEVMODEW mode = { .dmSize = sizeof(mode) };
	struct display display, copy;
	int i, found = 0;
	HDC dc;

	CHECK(wait_display(0, &display));
	CHECK(wait_mode(0, 800, 600), "%lux%lu", state.monitors[0].width, state.monitors[0].height);
	CHECK(display.rect.right - display.rect.left == 800 && display.rect.bottom - display.rect.top == 600,
	      "%ld,%ld-%ld,%ld", display.rect.left, display.rect.top, display.rect.right, display.rect.bottom);
	for (i = 0; EnumDisplayDevicesW(NULL, i, &gpu, 0); i++) {
		if (wcscmp(gpu.DeviceName, display.name))
			continue;
		found = 1;
		CHECK(!wcscmp(gpu.DeviceString, L"LSW test display"), "%ls", gpu.DeviceString);
		CHECK((gpu.StateFlags & (DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | DISPLAY_DEVICE_PRIMARY_DEVICE)) ==
		      DISPLAY_DEVICE_ATTACHED_TO_DESKTOP, "%#lx", gpu.StateFlags);
	}
	CHECK(found, "%ls", display.name);
	CHECK(EnumDisplayDevicesW(display.name, 0, &monitor, 0));
	CHECK(!wcsncmp(monitor.DeviceID, L"MONITOR\\LSW1234\\", 16), "%ls", monitor.DeviceID);
	CHECK(EnumDisplayDevicesW(display.name, 0, &monitor, EDD_GET_DEVICE_INTERFACE_NAME));
	CHECK(!wcsncmp(monitor.DeviceID, L"\\\\?\\DISPLAY#LSW1234#", 20), "%ls", monitor.DeviceID);
	CHECK(monitor.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP, "%#lx", monitor.StateFlags);
	CHECK(!EnumDisplayDevicesW(display.name, 1, &gpu, 0));
	check_edid(monitor.DeviceID);

	/* what both the monitor and the adapter can do */
	CHECK(has_mode(display.name, 800, 600, 60) && has_mode(display.name, 640, 480, 60));
	CHECK(count_modes(display.name) == 2, "%d", count_modes(display.name));
	CHECK(EnumDisplaySettingsW(display.name, ENUM_CURRENT_SETTINGS, &mode));
	CHECK(mode.dmDisplayFrequency == 60 && mode.dmBitsPerPel == 32 && !mode.dmDisplayOrientation, "%lu %lu",
	      mode.dmDisplayFrequency, mode.dmBitsPerPel);

	CHECK(display.path.targetInfo.refreshRate.Numerator == 60 && display.path.targetInfo.refreshRate.Denominator == 1);
	CHECK(!memcmp(&display.path.sourceInfo.adapterId, &state.monitors[0].luid, sizeof(LUID)));
	target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
	target.header.size = sizeof(target);
	target.header.adapterId = display.path.targetInfo.adapterId;
	target.header.id = display.path.targetInfo.id;
	CHECK(!DisplayConfigGetDeviceInfo(&target.header));
	CHECK(!wcscmp(target.monitorFriendlyDeviceName, L"LSW screen"), "%ls", target.monitorFriendlyDeviceName);
	CHECK(target.flags.friendlyNameFromEdid && target.flags.edidIdsValid && target.edidProductCodeId == 0x1234,
	      "%#x %#x", target.flags.value, target.edidProductCodeId);
	CHECK(!wcsicmp(target.monitorDevicePath, monitor.DeviceID), "%ls", target.monitorDevicePath);

	copy = display;
	CHECK(EnumDisplayMonitors(NULL, NULL, count_monitor, (LPARAM)&copy) && !copy.name[0]);
	CHECK(GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) >= display.rect.right);
	dc = CreateDCW(display.name, NULL, NULL, NULL);
	CHECK(dc && GetDeviceCaps(dc, HORZRES) == 800 && GetDeviceCaps(dc, VERTRES) == 600 &&
	      GetDeviceCaps(dc, VREFRESH) == 60, "%d", GetDeviceCaps(dc, HORZRES));
	DeleteDC(dc);
	CHECK(state.monitors[0].assigned >= 1 && state.monitors[0].commits >= 1);
}

static void test_windows(void)
{
	const struct idd_monitor *monitor = &state.monitors[0];
	HWND hwnd, second, child;
	struct display display;
	int x, y, right, found;
	ULONG frames;
	HRGN region;
	RECT rect;

	CHECK(find_display(0, &display));
	x = display.rect.left;
	y = display.rect.top;
	pump(300);
	CHECK(get_pixels(0));
	desktop = pixel(400, 400);
	CHECK(pixel(10, 10) == desktop && pixel(799, 599) == desktop);

	hwnd = create_window(0, WS_POPUP | WS_VISIBLE, x + 100, y + 50, 200, 100, RGB(10, 200, 30));
	CHECK_COLOR(0, 200, 100, RGB(10, 200, 30));
	CHECK_PIXEL(100, 50, RGB(10, 200, 30));
	CHECK_PIXEL(299, 149, RGB(10, 200, 30));
	CHECK_PIXEL(99, 50, desktop);
	CHECK_PIXEL(300, 149, desktop);
	CHECK_PIXEL(299, 150, desktop);
	CHECK(get_state());
	SetRect(&rect, 100, 50, 300, 150);
	CHECK(EqualRect(&monitor->dirty, &rect), "%ld,%ld-%ld,%ld", monitor->dirty.left, monitor->dirty.top,
	      monitor->dirty.right, monitor->dirty.bottom);

	/* there is nothing for the driver to do if nothing changes */
	frames = monitor->frames;
	pump(500);
	CHECK(get_state() && monitor->frames == frames, "%lu", monitor->frames - frames);

	set_color(hwnd, RGB(255, 0, 0));
	CHECK_COLOR(0, 200, 100, RGB(255, 0, 0));
	SetWindowPos(hwnd, NULL, x + 150, y + 70, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
	CHECK_COLOR(0, 349, 169, RGB(255, 0, 0));
	CHECK_PIXEL(149, 100, desktop);
	SetWindowPos(hwnd, NULL, 0, 0, 300, 200, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	CHECK_COLOR(0, 449, 269, RGB(255, 0, 0));

	child = CreateWindowExA(0, "lsw idd", NULL, WS_CHILD | WS_VISIBLE, 10, 20, 30, 40, hwnd, NULL, NULL, NULL);
	set_color(child, RGB(1, 2, 250));
	CHECK_COLOR(0, 160, 90, RGB(1, 2, 250));
	CHECK_PIXEL(189, 129, RGB(1, 2, 250));
	CHECK_PIXEL(190, 129, RGB(255, 0, 0));

	/* what's on top is on top */
	second = create_window(0, WS_POPUP | WS_VISIBLE, x + 400, y + 200, 100, 100, RGB(0, 0, 200));
	CHECK_COLOR(0, 420, 220, RGB(0, 0, 200));
	SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE);
	CHECK_COLOR(0, 420, 220, RGB(255, 0, 0));
	CHECK_PIXEL(460, 220, RGB(0, 0, 200));
	SetWindowPos(second, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE);
	CHECK_COLOR(0, 420, 220, RGB(0, 0, 200));

	SetWindowLongA(second, GWL_EXSTYLE, GetWindowLongA(second, GWL_EXSTYLE) | WS_EX_LAYERED);
	CHECK(SetLayeredWindowAttributes(second, 0, 128, LWA_ALPHA));
	set_color(second, RGB(0, 0, 200));
	CHECK_COLOR(0, 420, 220, RGB(127, 0, 100));
	CHECK(SetLayeredWindowAttributes(second, RGB(0, 0, 200), 255, LWA_COLORKEY));
	set_color(second, RGB(0, 0, 200));
	CHECK_COLOR(0, 420, 220, RGB(255, 0, 0));
	CHECK_COLOR(0, 460, 220, desktop);
	DestroyWindow(second);

	region = CreateEllipticRgn(0, 0, 300, 200);
	SetWindowRgn(hwnd, region, TRUE);
	CHECK_COLOR(0, 152, 72, desktop);
	CHECK_PIXEL(300, 170, RGB(255, 0, 0));
	SetWindowRgn(hwnd, NULL, TRUE);
	CHECK_COLOR(0, 152, 72, RGB(255, 0, 0));

	ShowWindow(hwnd, SW_HIDE);
	CHECK_COLOR(0, 300, 170, desktop);
	ShowWindow(hwnd, SW_SHOWNA);
	set_color(hwnd, RGB(255, 0, 0));
	CHECK_COLOR(0, 300, 170, RGB(255, 0, 0));
	/* partly on another monitor */
	SetWindowPos(hwnd, NULL, x - 100, y + 70, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
	set_color(hwnd, RGB(250, 250, 0));
	CHECK_COLOR(0, 0, 100, RGB(250, 250, 0));
	CHECK_PIXEL(199, 269, RGB(250, 250, 0));
	CHECK_PIXEL(200, 269, desktop);
	SetWindowPos(hwnd, NULL, x - 400, y + 70, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
	CHECK_COLOR(0, 0, 100, desktop);
	DestroyWindow(hwnd);

	/* the title is drawn as well */
	hwnd = create_window(0, WS_OVERLAPPEDWINDOW | WS_VISIBLE, x + 50, y + 50, 300, 200, RGB(7, 77, 177));
	CHECK_COLOR(0, 200, 200, RGB(7, 77, 177));
	GetWindowRect(hwnd, &rect);
	right = rect.right - x;
	for (found = 0; right > rect.left - x && !found; right--)
		found = pixel(right, 55) != desktop && pixel(right, 55) != RGB(7, 77, 177);
	CHECK(found);
	/* and so are maximized windows */
	ShowWindow(hwnd, SW_MAXIMIZE);
	CHECK_COLOR(0, 790, 590, RGB(7, 77, 177));
	GetClientRect(hwnd, &rect);
	CHECK(rect.right == 800 && rect.bottom < 600 && rect.bottom > 500, "%ldx%ld", rect.right, rect.bottom);
	CHECK(MonitorFromWindow(hwnd, 0) == MonitorFromPoint((POINT){ x + 1, y + 1 }, 0));
	DestroyWindow(hwnd);
	CHECK_COLOR(0, 200, 200, desktop);

	/* contents with alpha, from a bitmap */
	hwnd = create_window(WS_EX_LAYERED, WS_POPUP, x + 20, y + 20, 100, 100, 0);
	{
		BITMAPINFO info = { { sizeof(info.bmiHeader), 50, -40, 1, 32 } };
		BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
		POINT pos = { x + 20, y + 20 }, src = { 0, 0 };
		HDC dc = CreateCompatibleDC(NULL);
		SIZE size = { 50, 40 };
		HBITMAP bitmap;
		ULONG *bits;
		int i;

		bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
		for (i = 0; i < 50 * 40; i++)
			bits[i] = i % 50 < 25 ? 0x80800000 : 0;	/* half red, and nothing */
		SelectObject(dc, bitmap);
		CHECK(UpdateLayeredWindow(hwnd, NULL, &pos, &size, dc, &src, 0, &blend, ULW_ALPHA));
		ShowWindow(hwnd, SW_SHOWNA);
		DeleteDC(dc);
		DeleteObject(bitmap);
	}
	CHECK_COLOR(0, 30, 30, RGB(128 + GetRValue(desktop) / 2, GetGValue(desktop) / 2, GetBValue(desktop) / 2));
	CHECK_PIXEL(60, 30, desktop);
	DestroyWindow(hwnd);
	CHECK_COLOR(0, 30, 30, desktop);
}

/* the driver gets as many frames as its monitor has in that time, not one for each change */
static void test_rate(ULONG connector, ULONG frequency)
{
	const struct idd_monitor *monitor = &state.monitors[connector];
	struct display display;
	double start, elapsed;
	ULONG frames, changes = 0;
	HWND hwnd;

	CHECK(find_display(connector, &display));
	hwnd = create_window(0, WS_POPUP | WS_VISIBLE, display.rect.left + 10, display.rect.top + 10, 100, 100, RGB(9, 9, 9));
	CHECK_COLOR(connector, 50, 50, RGB(9, 9, 9));
	CHECK(get_state());
	frames = monitor->frames;
	for (start = seconds(); (elapsed = seconds() - start) < 2; changes++) {
		set_color(hwnd, RGB(changes & 0xff, changes >> 8, 77));
		pump(1);
	}
	CHECK(get_state());
	frames = monitor->frames - frames;
	if (changes > frequency * 3) {
		CHECK(frames < elapsed * frequency * 1.1 + 2 && frames > elapsed * frequency / 3, "%lu of %.0f", frames,
		      elapsed * frequency);
	} else {	/* an emulated computer */
		printf("only %lu changes, too slow to test the rate\n", changes);
		CHECK(frames && frames <= changes + 2, "%lu of %lu", frames, changes);
	}
	DestroyWindow(hwnd);
	CHECK_COLOR(connector, 50, 50, desktop);
}

static void test_d3d(void)
{
	static const float color[] = { 1, 0.5, 0, 1 };
	DXGI_SWAP_CHAIN_DESC desc = { { 200, 150, { 0 }, DXGI_FORMAT_R8G8B8A8_UNORM }, { 1 },
				      DXGI_USAGE_RENDER_TARGET_OUTPUT, 2 };
	PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN create;
	ID3D11RenderTargetView *view;
	ID3D11DeviceContext *context;
	IDXGISwapChain *swapchain;
	struct display display;
	ID3D11Texture2D *buffer;
	ID3D11Device *d3d;
	HRESULT hr;
	int i;

	CHECK(find_display(0, &display));
	create = (void *)GetProcAddress(LoadLibraryA("d3d11.dll"), "D3D11CreateDeviceAndSwapChain");
	desc.OutputWindow = create_window(0, WS_POPUP | WS_VISIBLE, display.rect.left + 300, display.rect.top + 300, 200, 150,
					  RGB(0, 0, 0));
	desc.Windowed = TRUE;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	hr = create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &desc, &swapchain, &d3d, NULL,
		    &context);
	CHECK(!hr, "%#lx", hr);
	if (hr)
		return;
	for (i = 0; i < 5; i++) {
		CHECK(!IDXGISwapChain_GetBuffer(swapchain, 0, &IID_ID3D11Texture2D, (void **)&buffer));
		CHECK(!ID3D11Device_CreateRenderTargetView(d3d, (ID3D11Resource *)buffer, NULL, &view));
		ID3D11DeviceContext_ClearRenderTargetView(context, view, color);
		ID3D11RenderTargetView_Release(view);
		ID3D11Texture2D_Release(buffer);
		hr = IDXGISwapChain_Present(swapchain, 0, 0);
		CHECK(!hr, "%#lx", hr);
		pump(20);
	}
	CHECK_COLOR(0, 400, 350, RGB(255, 128, 0));
	CHECK_PIXEL(301, 301, RGB(255, 128, 0));
	CHECK_PIXEL(499, 449, RGB(255, 128, 0));
	IDXGISwapChain_Release(swapchain);
	ID3D11DeviceContext_Release(context);
	ID3D11Device_Release(d3d);
	DestroyWindow(desc.OutputWindow);
	CHECK_COLOR(0, 400, 350, desktop);
}

static void test_32bit(void)
{
	STARTUPINFOA startup = { sizeof(startup) };
	PROCESS_INFORMATION process;
	struct display display;
	char exe[MAX_PATH], command[1000];
	DWORD code = ~0u;

	CHECK(find_display(0, &display));
	GetModuleFileNameA(NULL, exe, sizeof(exe));
	strcpy(strrchr(exe, '\\') + 1, "idd32.exe");
	if (GetFileAttributesA(exe) == INVALID_FILE_ATTRIBUTES) {
		printf("there is no idd32.exe\n");
		return;
	}
	snprintf(command, sizeof(command), "\"%s\" window %ld %ld 300 200 5000", exe, display.rect.left + 250,
		 display.rect.top + 250);
	CHECK(CreateProcessA(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process));
	CHECK_COLOR(0, 300, 300, RGB(32, 32, 0));
	CHECK_PIXEL(549, 449, RGB(32, 32, 0));
	/* it goes away without a word */
	TerminateProcess(process.hProcess, 0);
	CHECK(!WaitForSingleObject(process.hProcess, 10000) && GetExitCodeProcess(process.hProcess, &code) && !code, "%lu",
	      code);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	CHECK_COLOR(0, 300, 300, desktop);
}

static LONG change_mode(const WCHAR *name, ULONG width, ULONG height, DWORD flags)
{
	DEVMODEW mode = { .dmSize = sizeof(mode), .dmFields = DM_PELSWIDTH | DM_PELSHEIGHT };

	mode.dmPelsWidth = width;
	mode.dmPelsHeight = height;
	return ChangeDisplaySettingsExW(name, width ? &mode : NULL, NULL, flags, NULL);
}

static void test_modes(void)
{
	const struct idd_monitor *monitor = &state.monitors[0];
	ULONG assigned, unassigned, i;
	struct display display, changed;
	int changes;
	HWND hwnd;
	LONG ret;

	CHECK(find_display(0, &display));
	assigned = monitor->assigned;
	unassigned = monitor->unassigned;
	CHECK((ret = change_mode(display.name, 1024, 768, CDS_TEST)) == DISP_CHANGE_BADMODE, "%ld", ret);
	CHECK((ret = change_mode(display.name, 640, 480, CDS_TEST)) == DISP_CHANGE_SUCCESSFUL, "%ld", ret);
	changes = display_changes;
	CHECK((ret = change_mode(display.name, 640, 480, 0)) == DISP_CHANGE_SUCCESSFUL, "%ld", ret);
	CHECK(wait_mode(0, 640, 480), "%lux%lu", monitor->width, monitor->height);
	CHECK(monitor->assigned == assigned + 1 && monitor->unassigned == unassigned + 1, "%lu %lu",
	      monitor->assigned - assigned, monitor->unassigned - unassigned);
	pump(200);
	CHECK(display_changes > changes);
	CHECK(find_display(0, &changed) && !wcscmp(changed.name, display.name) &&
	      changed.rect.right == display.rect.left + 640 && changed.rect.bottom == display.rect.top + 480);
	hwnd = create_window(0, WS_POPUP | WS_VISIBLE, changed.rect.right - 50, changed.rect.bottom - 50, 100, 100,
			     RGB(200, 100, 50));
	CHECK_COLOR(0, 639, 479, RGB(200, 100, 50));
	CHECK((ret = change_mode(display.name, 0, 0, 0)) == DISP_CHANGE_SUCCESSFUL, "%ld", ret);
	CHECK(wait_mode(0, 800, 600), "%lux%lu", monitor->width, monitor->height);
	CHECK_COLOR(0, 689, 529, RGB(200, 100, 50));
	DestroyWindow(hwnd);

	/* the driver can have others later */
	CHECK(control(IOCTL_IDD_MODES, 0));
	for (i = 0; i < 50 && !has_mode(display.name, 1024, 768, 60); i++)
		pump(100);
	CHECK(has_mode(display.name, 1024, 768, 60) && count_modes(display.name) == 3, "%d", count_modes(display.name));
	CHECK((ret = change_mode(display.name, 1024, 768, 0)) == DISP_CHANGE_SUCCESSFUL, "%ld", ret);
	CHECK(wait_mode(0, 1024, 768), "%lux%lu", monitor->width, monitor->height);
	CHECK((ret = change_mode(display.name, 0, 0, 0)) == DISP_CHANGE_SUCCESSFUL, "%ld", ret);
	CHECK(wait_mode(0, 800, 600), "%lux%lu", monitor->width, monitor->height);

	/* it gets another swap chain if it gives one up */
	assigned = monitor->assigned;
	unassigned = monitor->unassigned;
	CHECK(control(IOCTL_IDD_ABANDON, 0));
	for (i = 0; i < 50 && get_state() && monitor->assigned == assigned; i++)
		pump(100);
	CHECK(monitor->assigned == assigned + 1 && monitor->unassigned == unassigned, "%lu %lu",
	      monitor->assigned - assigned, monitor->unassigned - unassigned);
	hwnd = create_window(0, WS_POPUP | WS_VISIBLE, display.rect.left, display.rect.top, 100, 100, RGB(20, 100, 50));
	CHECK_COLOR(0, 50, 50, RGB(20, 100, 50));
	DestroyWindow(hwnd);
}

/* one without an EDID, which comes and goes */
static void test_second(void)
{
	const struct idd_monitor *monitor = &state.monitors[1];
	DISPLAY_DEVICEW info = { sizeof(info) };
	int i, changes = display_changes, count = count_displays();
	struct display first, second;
	HWND hwnd;
	RECT rect;

	CHECK(!control(IOCTL_IDD_CONNECT, 0));	/* that's there already */
	CHECK(control(IOCTL_IDD_CONNECT, 1));
	CHECK(wait_display(1, &second));
	CHECK(wait_mode(1, 1280, 720), "%lux%lu", monitor->width, monitor->height);
	CHECK(find_display(0, &first) && find_display(1, &second));
	CHECK(count_displays() == count + 1, "%d", count_displays());
	CHECK(second.rect.right - second.rect.left == 1280 && second.rect.bottom - second.rect.top == 720 &&
	      second.rect.left == first.rect.right, "%ld,%ld-%ld,%ld", second.rect.left, second.rect.top, second.rect.right,
	      second.rect.bottom);
	CHECK(monitor->frequency == 30 && monitor->denominator == 1, "%lu", monitor->frequency);
	CHECK(state.monitors[0].target_id != monitor->target_id &&
	      !memcmp(&state.monitors[0].luid, &monitor->luid, sizeof(LUID)));
	CHECK(has_mode(second.name, 1280, 720, 30) && has_mode(second.name, 800, 600, 30) &&
	      count_modes(second.name) == 2, "%d", count_modes(second.name));
	CHECK(EnumDisplayDevicesW(second.name, 0, &info, 0) && !wcsstr(info.DeviceID, L"LSW1234"), "%ls", info.DeviceID);
	pump(200);
	CHECK(display_changes > changes);

	hwnd = create_window(0, WS_POPUP | WS_VISIBLE, second.rect.left + 1000, second.rect.top + 600, 280, 120,
			     RGB(3, 200, 100));
	CHECK_COLOR(1, 1279, 719, RGB(3, 200, 100));
	CHECK_PIXEL(1000, 600, RGB(3, 200, 100));
	test_rate(1, 30);

	/* its windows go to the others */
	changes = display_changes;
	CHECK(control(IOCTL_IDD_DISCONNECT, 1));
	CHECK(wait_count(count) == count, "%d", count_displays());
	for (i = 0; i < 50 && !MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL); i++)
		pump(100);
	GetWindowRect(hwnd, &rect);
	CHECK(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL) != NULL && rect.right - rect.left == 280, "%ld,%ld", rect.left,
	      rect.top);
	pump(200);
	CHECK(display_changes > changes);
	CHECK(!EnumDisplaySettingsW(second.name, 0, &(DEVMODEW){ .dmSize = sizeof(DEVMODEW) }));
	DestroyWindow(hwnd);
	CHECK(!control(IOCTL_IDD_DISCONNECT, 1));

	/* and it can come back */
	CHECK(control(IOCTL_IDD_CONNECT, 1));
	CHECK(wait_display(1, &second));
	CHECK(wait_mode(1, 1280, 720), "%lux%lu", monitor->width, monitor->height);
	CHECK(count_displays() == count + 1, "%d", count_displays());
}

/***** installation *****/


static int open_device(void)
{
	struct { SP_DEVICE_INTERFACE_DETAIL_DATA_A data; char space[300]; } detail;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	HDEVINFO set = SetupDiGetClassDevsA(&interface_guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);

	detail.data.cbSize = sizeof(detail.data);
	if (SetupDiEnumDeviceInterfaces(set, NULL, &interface_guid, 0, &iface) &&
	    SetupDiGetDeviceInterfaceDetailA(set, &iface, &detail.data, sizeof(detail), NULL, NULL))
		device = CreateFileA(detail.data.DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
				     NULL, OPEN_EXISTING, 0, NULL);
	SetupDiDestroyDeviceInfoList(set);
	return device != INVALID_HANDLE_VALUE;
}

static void test_driver(const char *driver)
{
	SP_DEVINFO_DATA info = { sizeof(info) };
	char path[MAX_PATH], dir[MAX_PATH], *name = "";
	int count = count_displays(), i;
	BOOL reboot = TRUE;
	HDEVINFO set;
	FILE *f;

	GetTempPathA(sizeof(dir) - 20, dir);
	strcat(dir, "lswidd");
	CreateDirectoryA(dir, NULL);
	SetCurrentDirectoryA(dir);
	CHECK(CopyFileA(driver, "lswidd.dll", FALSE), "%s", driver);
	f = fopen("lswidd.inf", "w");
	CHECK(f != NULL);
	if (!f)
		return;
	fputs(inf, f);
	fclose(f);
	GetFullPathNameA("lswidd.inf", sizeof(path), path, NULL);

	set = SetupDiCreateDeviceInfoList(&display_class, NULL);
	CHECK(set != INVALID_HANDLE_VALUE);
	CHECK(SetupDiCreateDeviceInfoA(set, "LswIdd", &display_class, NULL, NULL, DICD_GENERATE_ID, &info));
	CHECK(SetupDiSetDeviceRegistryPropertyA(set, &info, SPDRP_HARDWAREID, (const BYTE *)hardware_id,
						sizeof(hardware_id)));
	CHECK(SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &info));
	CHECK(UpdateDriverForPlugAndPlayDevicesA(NULL, hardware_id, path, INSTALLFLAG_FORCE, &reboot));
	CHECK(!reboot);
	for (i = 0; i < 100 && !open_device(); i++)
		pump(100);
	CHECK(device != INVALID_HANDLE_VALUE);
	for (i = 0; i < 100 && get_state() && !state.ready; i++)
		pump(100);
	CHECK(state.ready == 1 && state.pid != GetCurrentProcessId());
	CHECK(state.version >= 0x1200, "%#lx", state.version);
	if (state.ready) {
		RUN(test_displays);
		CHECK(count_displays() == count + 1, "%d", count_displays());
		RUN(test_windows);
		test_rate(0, 60);
		RUN(test_d3d);
		RUN(test_32bit);
		RUN(test_modes);
		RUN(test_second);
		CHECK(get_state());
		CHECK(state.report.checks > 50 && !state.report.failures, "in the driver:\n%s", state.report.text);
		checks += state.report.checks;
	}
	CloseHandle(device);

	/* everything goes away with the device */
	CHECK(SetupDiCallClassInstaller(DIF_REMOVE, set, &info));
	CHECK(wait_count(count) == count, "%d", count_displays());
	SetupDiDestroyDeviceInfoList(set);
	set = SetupDiGetClassDevsA(NULL, "ROOT\\LSWIDD", NULL, DIGCF_ALLCLASSES);
	for (i = 0; SetupDiEnumDeviceInfo(set, i, &info); i++)
		SetupDiCallClassInstaller(DIF_REMOVE, set, &info);
	SetupDiDestroyDeviceInfoList(set);
	RegDeleteTreeA(HKEY_LOCAL_MACHINE, "Software\\Microsoft\\Windows NT\\CurrentVersion\\WUDF\\Services\\lswidd");
	CHECK(!SetupCopyOEMInfA("lswidd.inf", NULL, SPOST_NONE, SP_COPY_NOOVERWRITE, path, sizeof(path), NULL, &name) &&
	      GetLastError() == ERROR_FILE_EXISTS);
	CHECK(SetupUninstallOEMInfA(name, SUOI_FORCEDELETE, NULL), "%s", name);
	GetSystemDirectoryA(path, sizeof(path));
	strcat(path, "\\drivers\\UMDF\\lswidd.dll");
	for (i = 0; i < 100 && !DeleteFileA(path); i++)
		Sleep(50);
	CHECK(GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES);
}

int main(int argc, char **argv)
{
	WNDCLASSA wc = { .lpfnWndProc = window_proc, .lpszClassName = "lsw idd" };
	char path[MAX_PATH];
	BOOL wow64 = FALSE;
	HWND hwnd;

	SetProcessDPIAware();
	RegisterClassA(&wc);
	if (argc > 6 && !strcmp(argv[1], "window")) {
		create_window(0, WS_POPUP | WS_VISIBLE, atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]),
			      RGB(sizeof(void *) * 8, sizeof(void *) * 8, 0));
		pump(atoi(argv[6]));
		return 0;
	}
	if (IsWow64Process(GetCurrentProcess(), &wow64) && wow64) {
		printf("idd64.exe installs the driver, and starts this program for the 32-bit part\n");
		return finish("idd");
	}
	pixels = malloc(sizeof(*pixels));
	hwnd = CreateWindowExA(0, "lsw idd", NULL, WS_POPUP, 0, 0, 10, 10, NULL, NULL, NULL, NULL);
	if (argc > 1) {
		GetFullPathNameA(argv[1], sizeof(path), path, NULL);
	} else {
		GetModuleFileNameA(NULL, path, sizeof(path));
		sprintf(strrchr(path, '\\') + 1, "testidd%d.dll", (int)sizeof(void *) * 8);
	}
	test_driver(path);
	DestroyWindow(hwnd);
	return finish("idd");
}
