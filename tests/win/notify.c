// SPDX-License-Identifier: LGPL-2.1-or-later
/* The tray and its balloon notifications of Windows, through the shell that
 * Wine puts in a desktop: Shell_NotifyIcon adds an icon to the tray, changes
 * it, relays clicks on it back to the program, and shows a balloon for NIF_INFO.
 *
 * The balloon is not a D-Bus notification.  Wine's shell32 passes the request
 * to explorer, whose tray draws the balloon as a tooltip window of its own;
 * org.freedesktop.Notifications belongs to Windows.UI.Notifications, which
 * tests/win/toast.c measures with tests/win/notifyd.c.  What is measured here
 * is the shell's tray: that the icon is accepted, that the balloon window
 * appears and goes away again, and that a click on the icon reaches the
 * program.  How the balloon is painted on a particular X11 or Wayland session
 * is the driver's business, not the program's.
 *
 * Creating a window makes Wine start the desktop with explorer, whose tray is
 * what Shell_NotifyIcon talks to, so the program needs a display driver but no
 * desktop of its own.
 */
#define _WIN32_WINNT 0x0A00
#include "wintest.h"
#include <shellapi.h>
#include <string.h>
#include <wchar.h>

#define ICON_ID 1
#define NOTIFY_CALLBACK (WM_APP + 17)
#define ICON_CLASS L"__wine_tray_icon"
#define TRAY_CLASS L"Shell_TrayWnd"
#define TOOLTIP_CLASS L"tooltips_class32"

static HWND window, tray, balloon;
static UINT last_message, last_id;
static int callbacks;
static BOOL saw_lbuttonup, saw_select;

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

static LRESULT WINAPI wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case NOTIFY_CALLBACK:
		/* with NOTIFYICON_VERSION_4: the place in the low word of wp, the message and the
		 * identifier of the icon in lp */
		last_message = LOWORD(lp);
		last_id = HIWORD(lp);
		if (last_message == WM_LBUTTONUP) saw_lbuttonup = TRUE;
		if (last_message == NIN_SELECT) saw_select = TRUE;
		callbacks++;
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static void create_window(void)
{
	WNDCLASSW cls = {0};

	cls.lpfnWndProc = wndproc;
	cls.hInstance = GetModuleHandleW(NULL);
	cls.lpszClassName = L"lsw_notify";
	RegisterClassW(&cls);
	window = CreateWindowExW(0, cls.lpszClassName, L"notify", 0, 0, 0, 0, 0,
				 HWND_MESSAGE, NULL, cls.hInstance, NULL);
	CHECK(!!window, "no window");
}

static void fill(NOTIFYICONDATAW *nid)
{
	memset(nid, 0, sizeof(*nid));
	nid->cbSize = sizeof(*nid);
	nid->hWnd = window;
	nid->uID = ICON_ID;
	nid->uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
	nid->uCallbackMessage = NOTIFY_CALLBACK;
	nid->hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
	lstrcpynW(nid->szTip, L"LSW notification test", 64);
}

static BOOL CALLBACK find_balloon_callback(HWND hwnd, LPARAM lp)
{
	WCHAR cls[64], owner_class[64];
	HWND owner;

	if (!IsWindowVisible(hwnd))
		return TRUE;
	if (!GetClassNameW(hwnd, cls, 64) || wcscmp(cls, TOOLTIP_CLASS))
		return TRUE;
	if (!(owner = GetWindow(hwnd, GW_OWNER)))
		return TRUE;
	/* The balloon is a tooltip of the tray icon's window. That window used to be a child of
	 * Shell_TrayWnd, and in this Wine it is a top level one of its own. */
	if (!GetClassNameW(owner, owner_class, 64) || wcscmp(owner_class, ICON_CLASS))
		return TRUE;
	*(HWND *)lp = hwnd;
	return FALSE;
}

static HWND find_balloon(void)
{
	HWND ret = NULL;
	int i;

	for (i = 0; i < 200; i++) {
		EnumWindows(find_balloon_callback, (LPARAM)&ret);
		if (ret)
			return ret;
		pump(100);
	}
	return NULL;
}

/* there may be icons of other programs in the tray as well */
static BOOL CALLBACK each_icon(HWND hwnd, LPARAM lp)
{
	WCHAR cls[64];

	if (GetClassNameW(hwnd, cls, 64) && !wcscmp(cls, ICON_CLASS))
		(*(int *)lp)++;
	return TRUE;
}

static int count_icons(void)
{
	int ret = 0;

	EnumChildWindows(tray, each_icon, (LPARAM)&ret);
	return ret;
}

static BOOL CALLBACK click_icon(HWND hwnd, LPARAM lp)
{
	WCHAR cls[64];

	if (GetClassNameW(hwnd, cls, 64) && !wcscmp(cls, ICON_CLASS))
		PostMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(1, 1));
	return TRUE;
}

static void test_shell(void)
{
	tray = FindWindowW(TRAY_CLASS, NULL);
	CHECK(!!tray, "no %ls: the program is not in a desktop of the shell", TRAY_CLASS);
}

static void test_icon(void)
{
	NOTIFYICONDATAW nid;

	fill(&nid);
	CHECK(Shell_NotifyIconW(NIM_ADD, &nid), "NIM_ADD failed");
	CHECK(!Shell_NotifyIconW(NIM_ADD, &nid), "a second NIM_ADD was accepted");
	nid.uVersion = NOTIFYICON_VERSION_4;
	CHECK(Shell_NotifyIconW(NIM_SETVERSION, &nid), "NIM_SETVERSION failed");
	nid.uFlags = NIF_TIP;
	lstrcpynW(nid.szTip, L"LSW notification test, changed", 64);
	CHECK(Shell_NotifyIconW(NIM_MODIFY, &nid), "NIM_MODIFY failed");
	nid.uID = ICON_ID + 1;
	CHECK(!Shell_NotifyIconW(NIM_MODIFY, &nid), "NIM_MODIFY accepted an icon that was not there");
}

static void test_balloon(void)
{
	NOTIFYICONDATAW nid;

	fill(&nid);
	nid.uFlags = NIF_INFO;
	lstrcpynW(nid.szInfoTitle, L"LSW notification", 64);
	lstrcpynW(nid.szInfo, L"A balloon from Shell_NotifyIcon", 256);
	nid.dwInfoFlags = NIIF_INFO;
	nid.uTimeout = 30000;
	CHECK(Shell_NotifyIconW(NIM_MODIFY, &nid), "NIM_MODIFY with NIF_INFO failed");

	balloon = find_balloon();
	CHECK(!!balloon, "no balloon window appeared");
	if (balloon) {
		CHECK(IsWindowVisible(balloon), "the balloon is not visible");
		CHECK(GetWindowLongW(balloon, GWL_EXSTYLE) & WS_EX_TOPMOST, "the balloon is not on top");
	}
}

static void test_callback(void)
{
	int i;

	CHECK(count_icons() >= 1, "no %ls window in the tray", ICON_CLASS);
	callbacks = 0;
	saw_lbuttonup = saw_select = FALSE;
	last_message = last_id = 0;
	EnumChildWindows(tray, click_icon, 0);
	for (i = 0; i < 100 && !saw_lbuttonup; i++)
		pump(100);
	CHECK(saw_lbuttonup, "the shell did not relay the click (%d callbacks)", callbacks);
	CHECK(saw_select, "no NIN_SELECT");
	CHECK(last_id == ICON_ID, "%u", last_id);
}

static void test_delete(void)
{
	NOTIFYICONDATAW nid;
	int before = count_icons(), after, i;

	fill(&nid);
	CHECK(Shell_NotifyIconW(NIM_DELETE, &nid), "NIM_DELETE failed");
	CHECK(!Shell_NotifyIconW(NIM_DELETE, &nid), "a second NIM_DELETE was accepted");
	for (i = 0; i < 50 && count_icons() >= before; i++)
		pump(100);
	after = count_icons();
	CHECK(after == before - 1, "%d icons before, %d after", before, after);
	if (balloon) {
		for (i = 0; i < 50 && IsWindow(balloon); i++)
			pump(100);
		CHECK(!IsWindow(balloon), "the balloon stayed after NIM_DELETE");
	}
}

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	create_window();
	RUN(test_shell);
	RUN(test_icon);
	RUN(test_balloon);
	RUN(test_callback);
	RUN(test_delete);
	if (window)
		DestroyWindow(window);
	return finish("notify");
}
