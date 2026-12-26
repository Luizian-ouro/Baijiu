// SPDX-License-Identifier: LGPL-2.1-or-later
/* Window frames that reach into the client area, the caption buttons in them and attributes of dwmapi.dll. */
#include "wintest.h"
#include <dwmapi.h>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#define ATTR_CAPTION_COLOR 35

#define STRIP 40	/* height of the frame at the top */

enum mode { MODE_OWN_CAPTION, MODE_ALL_CLIENT, MODE_NORMAL };

static enum mode mode;
static UINT command;	/* last system command */
static int paints;

static void fill(HDC dc, int left, int top, int right, int bottom, COLORREF color)
{
	RECT rect = {left, top, right, bottom};
	HBRUSH brush = CreateSolidBrush(color);

	FillRect(dc, &rect, brush);
	DeleteObject(brush);
}

/* 16x16 pixels of one color with an alpha value */
static void draw_pixels(HDC dc, int x, int y, DWORD color)
{
	BITMAPINFO info = {{sizeof(info.bmiHeader), 16, -16, 1, 32, BI_RGB}};
	DWORD bits[16 * 16];
	int i;

	for (i = 0; i < 16 * 16; i++)
		bits[i] = color;
	SetDIBitsToDevice(dc, x, y, 16, 16, 0, 0, 0, 16, bits, &info, DIB_RGB_COLORS);
}

static void paint(HWND hwnd, HDC dc)
{
	RECT rect;

	GetClientRect(hwnd, &rect);
	fill(dc, 0, 0, rect.right, STRIP, RGB(0, 0, 0));
	fill(dc, 0, STRIP, rect.right, rect.bottom, RGB(0, 0, 255));
	fill(dc, 0, STRIP, 60, STRIP + 20, RGB(0, 0, 0));
	draw_pixels(dc, 40, 4, 0xff00ff00);	/* opaque green */
	draw_pixels(dc, 60, 4, 0x80800000);	/* half red */
	draw_pixels(dc, 80, 4, 0x00400000);	/* adds to the frame */
}

static LRESULT WINAPI wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	LRESULT ret;

	if (mode != MODE_NORMAL && DwmDefWindowProc(hwnd, msg, wp, lp, &ret))
		return ret;

	switch (msg) {
	case WM_NCCALCSIZE:
		if (!wp || mode == MODE_NORMAL)
			break;
		if (mode == MODE_OWN_CAPTION) {
			RECT *rect = (RECT *)lp;
			int border = GetSystemMetrics(SM_CXFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);

			rect->left += border;
			rect->right -= border;
			rect->bottom -= border;
		}
		return 0;
	case WM_ERASEBKGND:
		return 1;
	case WM_PAINT: {
		PAINTSTRUCT ps;

		paint(hwnd, BeginPaint(hwnd, &ps));
		EndPaint(hwnd, &ps);
		paints++;
		return 0;
	}
	case WM_SYSCOMMAND:
		command = wp & 0xfff0;
		if (command == SC_CLOSE || command == SC_MINIMIZE)
			return 0;
		break;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static void pump(DWORD ms)
{
	DWORD end = GetTickCount() + ms;
	MSG msg;

	do {
		while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		MsgWaitForMultipleObjects(0, NULL, FALSE, 10, QS_ALLINPUT);
	} while ((int)(end - GetTickCount()) > 0);
}

static HWND create(enum mode m, DWORD style)
{
	static BOOL registered;
	HWND hwnd;

	if (!registered) {
		WNDCLASSW cls = {0, wndproc};

		cls.lpszClassName = L"lsw_dwm";
		cls.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
		RegisterClassW(&cls);
		registered = TRUE;
	}
	mode = m;
	command = 0;
	hwnd = CreateWindowExW(WS_EX_TOPMOST, L"lsw_dwm", L"title", style, 120, 90, 420, 260, NULL, NULL, NULL, NULL);
	CHECK(!!hwnd);
	/* the client area is only calculated by the window when it changes */
	SetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	return hwnd;
}

static HRESULT extend(HWND hwnd, int left, int right, int top, int bottom)
{
	MARGINS margins = {left, right, top, bottom};

	return DwmExtendFrameIntoClientArea(hwnd, &margins);
}

/* color on the screen as 0xRRGGBB */
static DWORD screen_pixel(HWND hwnd, int x, int y)
{
	POINT pt = {x, y};
	HDC dc = GetDC(NULL);
	COLORREF color;

	ClientToScreen(hwnd, &pt);
	GdiFlush();
	color = GetPixel(dc, pt.x, pt.y);
	ReleaseDC(NULL, dc);
	return GetRValue(color) << 16 | GetGValue(color) << 8 | GetBValue(color);
}

static BOOL close_to(DWORD a, DWORD b)
{
	int i;

	for (i = 0; i < 3; i++)
		if (abs((int)((a >> i * 8) & 0xff) - (int)((b >> i * 8) & 0xff)) > 2)
			return FALSE;
	return TRUE;
}

/* a compositing manager may take a moment to draw the screen */
static DWORD wait_pixel(HWND hwnd, int x, int y, DWORD expect)
{
	DWORD color;
	int i;

	for (i = 0; i < 20; i++) {
		if (close_to(color = screen_pixel(hwnd, x, y), expect))
			break;
		Sleep(20);
	}
	return color;
}

#define PIXEL(hwnd, x, y, expect) do { \
	DWORD color_ = wait_pixel(hwnd, x, y, expect); \
	CHECK(close_to(color_, expect), "at %d,%d: %06lx, expected %06lx", (int)(x), (int)(y), color_, (DWORD)(expect)); \
} while (0)

static LPARAM center(HWND hwnd, const RECT *button)
{
	RECT window;

	GetWindowRect(hwnd, &window);
	return MAKELPARAM(window.left + (button->left + button->right) / 2, window.top + (button->top + button->bottom) / 2);
}

static UINT hit(HWND hwnd, LPARAM pos)
{
	LRESULT ret = 0xdead;

	if (!DwmDefWindowProc(hwnd, WM_NCHITTEST, 0, pos, &ret)) {
		CHECK(ret == 0xdead, "%ld", (long)ret);
		return 0;
	}
	return ret;
}

/* get the places of the close, maximize and minimize buttons */
static void get_buttons(HWND hwnd, RECT buttons[3])
{
	RECT bounds, window;
	int i, width;
	HRESULT hr;

	hr = DwmGetWindowAttribute(hwnd, DWMWA_CAPTION_BUTTON_BOUNDS, &bounds, sizeof(bounds));
	CHECK(hr == S_OK, "%08lx", hr);
	GetWindowRect(hwnd, &window);
	OffsetRect(&window, -window.left, -window.top);
	CHECK(bounds.left > window.right / 2 && bounds.right <= window.right && bounds.top >= 0 &&
	      bounds.bottom > bounds.top + 10 && bounds.bottom < 60, "%s %ld,%ld-%ld,%ld in %ld,%ld", "bounds",
	      bounds.left, bounds.top, bounds.right, bounds.bottom, window.right, window.bottom);
	width = (bounds.right - bounds.left) / 3;
	for (i = 0; i < 3; i++)
		SetRect(&buttons[i], bounds.right - (i + 1) * width, bounds.top, bounds.right - i * width, bounds.bottom);
}

static void test_margins(void)
{
	HWND hwnd = create(MODE_OWN_CAPTION, WS_OVERLAPPEDWINDOW);
	HRESULT hr;

	CHECK(DwmExtendFrameIntoClientArea(hwnd, NULL) == E_INVALIDARG);
	CHECK(extend((HWND)0xdeadbeef, 0, 0, 1, 0) == E_HANDLE);

	ShowWindow(hwnd, SW_SHOWNORMAL);
	pump(300);
	PIXEL(hwnd, 10, 10, 0x000000);
	PIXEL(hwnd, 45, 10, 0x00ff00);
	PIXEL(hwnd, 65, 10, 0x800000);
	PIXEL(hwnd, 100, 100, 0x0000ff);

	/* the frame shows where nothing or nothing opaque is */
	paints = 0;
	hr = extend(hwnd, 0, 0, STRIP, 0);
	CHECK(hr == S_OK, "%08lx", hr);
	pump(300);
	PIXEL(hwnd, 10, 10, 0xffffff);
	PIXEL(hwnd, 45, 10, 0x00ff00);
	PIXEL(hwnd, 65, 10, 0xff7f7f);
	PIXEL(hwnd, 85, 10, 0xffffff);
	PIXEL(hwnd, 10, STRIP + 10, 0x000000);
	PIXEL(hwnd, 100, 100, 0x0000ff);

	/* and stays there when only a part is painted */
	{
		HDC dc = GetDC(hwnd);

		draw_pixels(dc, 12, 12, 0xff808080);
		ReleaseDC(hwnd, dc);
	}
	pump(200);
	PIXEL(hwnd, 10, 10, 0xffffff);
	PIXEL(hwnd, 14, 14, 0x808080);
	PIXEL(hwnd, 65, 10, 0xff7f7f);

	/* the window itself still has what was painted */
	{
		HDC dc = GetDC(hwnd);
		COLORREF color = GetPixel(dc, 10, 10);

		CHECK(color == RGB(0, 0, 0), "%08lx", color);
		ReleaseDC(hwnd, dc);
	}

	/* other parts */
	extend(hwnd, 30, 0, 0, 0);
	pump(200);
	PIXEL(hwnd, 10, 10, 0xffffff);
	PIXEL(hwnd, 10, STRIP + 10, 0xffffff);
	PIXEL(hwnd, 65, 10, 0x800000);

	/* everything */
	extend(hwnd, -1, 0, 0, 0);
	pump(200);
	PIXEL(hwnd, 10, STRIP + 10, 0xffffff);
	PIXEL(hwnd, 50, STRIP + 10, 0xffffff);
	PIXEL(hwnd, 200, 10, 0xffffff);
	PIXEL(hwnd, 100, 100, 0xffffff);	/* blue without alpha on white */

	/* resizing */
	extend(hwnd, 0, 0, STRIP, 0);
	SetWindowPos(hwnd, 0, 0, 0, 600, 300, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	pump(300);
	PIXEL(hwnd, 400, 10, 0xffffff);
	PIXEL(hwnd, 400, STRIP + 10, 0x0000ff);

	extend(hwnd, 0, 0, 0, 0);
	pump(300);
	PIXEL(hwnd, 10, 10, 0x000000);
	PIXEL(hwnd, 65, 10, 0x800000);
	PIXEL(hwnd, 100, 100, 0x0000ff);
	DestroyWindow(hwnd);
}

static void test_colors(void)
{
	HWND hwnd = create(MODE_OWN_CAPTION, WS_OVERLAPPEDWINDOW);
	COLORREF color;
	BOOL value;
	HRESULT hr;

	extend(hwnd, 0, 0, STRIP, 0);
	ShowWindow(hwnd, SW_SHOWNORMAL);
	pump(300);

	value = 2;
	hr = DwmGetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &value, sizeof(value));
	CHECK(hr == S_OK && !value, "%08lx %d", hr, value);
	value = TRUE;
	hr = DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &value, sizeof(value));
	CHECK(hr == S_OK, "%08lx", hr);
	hr = DwmGetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &value, sizeof(value));
	CHECK(hr == S_OK && value == TRUE, "%08lx %d", hr, value);
	pump(200);
	PIXEL(hwnd, 10, 10, 0x202020);
	PIXEL(hwnd, 65, 10, 0x901010);

	color = RGB(0x10, 0x60, 0x20);
	hr = DwmSetWindowAttribute(hwnd, ATTR_CAPTION_COLOR, &color, sizeof(color));
	CHECK(hr == S_OK, "%08lx", hr);
	pump(200);
	PIXEL(hwnd, 10, 10, 0x106020);

	color = 0xffffffff;
	DwmSetWindowAttribute(hwnd, ATTR_CAPTION_COLOR, &color, sizeof(color));
	value = FALSE;
	DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &value, sizeof(value));
	pump(200);
	PIXEL(hwnd, 10, 10, 0xffffff);
	DestroyWindow(hwnd);
}

static void check_buttons(HWND hwnd, const char *what)
{
	static const UINT hits[3] = {HTCLOSE, HTMAXBUTTON, HTMINBUTTON};
	RECT buttons[3], window;
	POINT origin = {0, 0};
	BOOL visible = TRUE;
	int i, x, y;

	/* without a window manager windows don't get maximized on the screen */
	if (IsZoomed(hwnd) && screen_pixel(hwnd, 800, 400) != 0x0000ff) {
		printf("the maximized window isn't there\n");
		visible = FALSE;
	}
	get_buttons(hwnd, buttons);
	GetWindowRect(hwnd, &window);
	ClientToScreen(hwnd, &origin);
	for (i = 0; i < 3; i++) {
		x = buttons[i].left + 2 + window.left - origin.x;
		y = buttons[i].bottom - 2 + window.top - origin.y;
		CHECK(hit(hwnd, center(hwnd, &buttons[i])) == hits[i], "%s, button %d: %u", what, i,
		      hit(hwnd, center(hwnd, &buttons[i])));
		if (visible)
			PIXEL(hwnd, x, y, 0xffffff);
	}
	CHECK(!hit(hwnd, MAKELPARAM(window.left + 20, window.top + 20)));
	CHECK(!hit(hwnd, MAKELPARAM(window.left + 100, window.top + 150)));

	if (!visible)
		return;

	/* the cross */
	x = (buttons[0].left + buttons[0].right) / 2 + window.left - origin.x;
	y = (buttons[0].top + buttons[0].bottom) / 2 + window.top - origin.y;
	{
		DWORD darkest = 0xffffff;
		int dx, dy;

		for (dy = -2; dy <= 2; dy++)
			for (dx = -2; dx <= 2; dx++)
				darkest = min(darkest, screen_pixel(hwnd, x + dx, y + dy));
		CHECK(darkest < 0x606060, "%s: %06lx", what, darkest);
	}
}

static void click(HWND hwnd, UINT button, const RECT *rect, const RECT *up)
{
	LPARAM pos = center(hwnd, rect), end = center(hwnd, up);

	SetCursorPos((short)LOWORD(end), (short)HIWORD(end));
	pump(50);
	PostMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, 0);
	PostMessageW(hwnd, WM_LBUTTONUP, 0, 0);
	command = 0;
	SendMessageW(hwnd, WM_NCLBUTTONDOWN, button, pos);
}

static void test_buttons(void)
{
	HWND hwnd = create(MODE_OWN_CAPTION, WS_OVERLAPPEDWINDOW);
	RECT buttons[3], window, work, client;
	POINT origin = {0, 0};
	MONITORINFO info = {sizeof(info)};
	int x, y;

	SetCursorPos(0, 0);
	CHECK(!hit(hwnd, MAKELPARAM(500, 100)));
	extend(hwnd, 0, 0, STRIP, 0);
	ShowWindow(hwnd, SW_SHOWNORMAL);
	pump(300);
	check_buttons(hwnd, "normal");

	get_buttons(hwnd, buttons);
	GetWindowRect(hwnd, &window);
	ClientToScreen(hwnd, &origin);
	x = buttons[0].left + 2 + window.left - origin.x;
	y = buttons[0].bottom - 2 + window.top - origin.y;

	/* below the mouse */
	SetCursorPos((short)LOWORD(center(hwnd, &buttons[0])), (short)HIWORD(center(hwnd, &buttons[0])));
	pump(50);
	SendMessageW(hwnd, WM_NCMOUSEMOVE, HTCLOSE, center(hwnd, &buttons[0]));
	PIXEL(hwnd, x, y, 0xe81123);
	SendMessageW(hwnd, WM_NCMOUSEMOVE, HTMAXBUTTON, center(hwnd, &buttons[1]));
	PIXEL(hwnd, x, y, 0xffffff);
	PIXEL(hwnd, x - (buttons[0].right - buttons[0].left), y, 0xe5e5e5);
	SendMessageW(hwnd, WM_NCMOUSELEAVE, 0, 0);
	PIXEL(hwnd, x - (buttons[0].right - buttons[0].left), y, 0xffffff);

	/* pressing them */
	click(hwnd, HTCLOSE, &buttons[0], &buttons[0]);
	CHECK(command == SC_CLOSE, "%04x", command);
	click(hwnd, HTMINBUTTON, &buttons[2], &buttons[2]);
	CHECK(command == SC_MINIMIZE, "%04x", command);
	click(hwnd, HTCLOSE, &buttons[0], &buttons[1]);
	CHECK(!command, "%04x", command);
	click(hwnd, HTMAXBUTTON, &buttons[1], &buttons[1]);
	CHECK(command == SC_MAXIMIZE, "%04x", command);
	SetCursorPos(0, 0);
	pump(500);

	/* the borders of a maximized window are outside of the monitor, but not its buttons */
	CHECK(IsZoomed(hwnd));
	check_buttons(hwnd, "maximized");
	get_buttons(hwnd, buttons);
	GetWindowRect(hwnd, &window);
	GetMonitorInfoW(MonitorFromWindow(hwnd, 0), &info);
	work = info.rcWork;
	OffsetRect(&work, -window.left, -window.top);
	CHECK(buttons[0].right <= work.right && buttons[0].top >= work.top, "%ld,%ld in %ld,%ld", buttons[0].right,
	      buttons[0].top, work.right, work.top);
	click(hwnd, HTMAXBUTTON, &buttons[1], &buttons[1]);
	CHECK(command == SC_RESTORE, "%04x", command);
	SetCursorPos(0, 0);
	pump(500);
	CHECK(!IsZoomed(hwnd));
	check_buttons(hwnd, "restored");
	DestroyWindow(hwnd);

	/* no borders at all */
	hwnd = create(MODE_ALL_CLIENT, WS_OVERLAPPEDWINDOW);
	extend(hwnd, 0, 0, STRIP, 0);
	ShowWindow(hwnd, SW_SHOWNORMAL);
	pump(300);
	GetWindowRect(hwnd, &window);
	GetClientRect(hwnd, &client);
	CHECK(client.right == window.right - window.left, "%ld", client.right);
	check_buttons(hwnd, "borderless");
	DestroyWindow(hwnd);

	/* a window that can't be closed, minimized or resized */
	hwnd = create(MODE_OWN_CAPTION, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX);
	EnableMenuItem(GetSystemMenu(hwnd, FALSE), SC_CLOSE, MF_BYCOMMAND | MF_GRAYED);
	extend(hwnd, 0, 0, STRIP, 0);
	ShowWindow(hwnd, SW_SHOWNORMAL);
	pump(300);
	get_buttons(hwnd, buttons);
	CHECK(hit(hwnd, center(hwnd, &buttons[0])) == HTCLOSE);
	CHECK(hit(hwnd, center(hwnd, &buttons[1])) == HTMAXBUTTON);
	click(hwnd, HTCLOSE, &buttons[0], &buttons[0]);
	pump(50);
	CHECK(!command, "%04x", command);
	click(hwnd, HTMAXBUTTON, &buttons[1], &buttons[1]);
	pump(50);
	CHECK(!command, "%04x", command);
	click(hwnd, HTMINBUTTON, &buttons[2], &buttons[2]);
	CHECK(command == SC_MINIMIZE, "%04x", command);
	DestroyWindow(hwnd);

	/* the caption belongs to the system */
	hwnd = create(MODE_NORMAL, WS_OVERLAPPEDWINDOW);
	extend(hwnd, 0, 0, STRIP, 0);
	ShowWindow(hwnd, SW_SHOWNORMAL);
	pump(300);
	PIXEL(hwnd, 10, 10, 0xffffff);
	GetClientRect(hwnd, &client);
	for (x = client.right - 150; x < client.right; x++)
		if (screen_pixel(hwnd, x, 10) != 0xffffff)
			break;
	CHECK(x == client.right, "%d of %ld", x, client.right);
	DestroyWindow(hwnd);
}

static void test_attributes(void)
{
	HWND hwnd = create(MODE_NORMAL, WS_OVERLAPPEDWINDOW), popup;
	DWORD value, color = 0;
	BOOL enabled, opaque;
	SIZE size;
	HRESULT hr;

	hr = DwmGetWindowAttribute(hwnd, DWMWA_NCRENDERING_ENABLED, &enabled, sizeof(enabled));
	CHECK(hr == S_OK && enabled, "%08lx %d", hr, enabled);
	value = DWMNCRP_DISABLED;
	hr = DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &value, sizeof(value));
	CHECK(hr == S_OK, "%08lx", hr);
	hr = DwmGetWindowAttribute(hwnd, DWMWA_NCRENDERING_ENABLED, &enabled, sizeof(enabled));
	CHECK(hr == S_OK && !enabled, "%08lx %d", hr, enabled);
	value = 17;
	hr = DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &value, sizeof(value));
	CHECK(hr == E_INVALIDARG, "%08lx", hr);
	hr = DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, NULL, sizeof(value));
	CHECK(hr == E_INVALIDARG, "%08lx", hr);
	hr = DwmSetWindowAttribute((HWND)0xdeadbeef, DWMWA_NCRENDERING_POLICY, &value, sizeof(value));
	CHECK(hr == E_HANDLE, "%08lx", hr);
	hr = DwmGetWindowAttribute(hwnd, DWMWA_CAPTION_BUTTON_BOUNDS, &size, sizeof(size));
	CHECK(hr == E_NOT_SUFFICIENT_BUFFER, "%08lx", hr);
	value = 0xdead;
	hr = DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &value, sizeof(value));
	CHECK(hr == S_OK && !value, "%08lx %lu", hr, value);
	value = TRUE;
	hr = DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &value, sizeof(value));
	CHECK(hr == S_OK, "%08lx", hr);

	popup = CreateWindowExW(0, L"lsw_dwm", NULL, WS_POPUP, 0, 0, 50, 50, NULL, NULL, NULL, NULL);
	hr = DwmGetWindowAttribute(popup, DWMWA_NCRENDERING_ENABLED, &enabled, sizeof(enabled));
	CHECK(hr == S_OK && !enabled, "%08lx %d", hr, enabled);
	DestroyWindow(popup);

	hr = DwmGetColorizationColor(&color, &opaque);
	CHECK(hr == S_OK && (color >> 24) && (color & 0xffffff), "%08lx %08lx", hr, color);
	hr = DwmGetColorizationColor(NULL, &opaque);
	CHECK(hr == E_INVALIDARG, "%08lx", hr);
	DestroyWindow(hwnd);
}

int main(int argc, char **argv)
{
	if (argc > 1) {	/* only show a window for some seconds */
		HWND hwnd = create(MODE_OWN_CAPTION, WS_OVERLAPPEDWINDOW);

		extend(hwnd, 0, 0, STRIP, 0);
		ShowWindow(hwnd, argc > 2 ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
		pump(atoi(argv[1]) * 1000);
		return 0;
	}

	RUN(test_attributes);
	RUN(test_margins);
	RUN(test_colors);
	RUN(test_buttons);
	return finish("dwm");
}
