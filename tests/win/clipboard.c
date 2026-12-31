// SPDX-License-Identifier: LGPL-2.1-or-later
/* The clipboard of Windows: the formats that a program puts there and gets
 * back, the owner and the sequence number of changes, and values that the
 * program makes only when another one asks for them.
 *
 *   clipboard64.exe                  the checks below; no X11 program is needed
 *   clipboard64.exe serve TEXT MS    holds TEXT on the clipboard for MS
 *                                    milliseconds, for clipboard-x11.sh
 *   clipboard64.exe read TEXT        waits for TEXT from the X11 clipboard and
 *                                    prints it, for clipboard-x11.sh
 *
 * The program uses a message-only window, so the checks of the Win32 clipboard
 * itself run without an X11 program.  What winex11.drv makes of the same data
 * for one is the other half, in tests/win/clipboard-x11.sh; the clipboard
 * manager for the window station lives in the desktop process that Wine starts
 * with explorer, which creating a window brings up.
 */
#define _WIN32_WINNT 0x0A00
#include "wintest.h"
#include <string.h>
#include <wchar.h>

#define CUSTOM_FORMAT L"LSW.Test.Custom"
#define RENDER_TEXT L"rendered when another program asked"

static HWND window;
static UINT rendered;		/* format that the program had to make by itself */
static BOOL rendered_ok;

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

static HGLOBAL copy_data(const void *data, SIZE_T size)
{
	HGLOBAL ret;
	void *dest;

	if (!(ret = GlobalAlloc(GMEM_MOVEABLE, size)))
		return NULL;
	if (!(dest = GlobalLock(ret))) {
		GlobalFree(ret);
		return NULL;
	}
	memcpy(dest, data, size);
	GlobalUnlock(ret);
	return ret;
}

static HGLOBAL copy_text(const WCHAR *text)
{
	return copy_data(text, (wcslen(text) + 1) * sizeof(*text));
}

/* another program may have it open for a moment */
static BOOL open_clipboard(HWND hwnd)
{
	int i;

	for (i = 0; i < 100; i++) {
		if (OpenClipboard(hwnd))
			return TRUE;
		if (GetLastError() != ERROR_ACCESS_DENIED)
			break;
		Sleep(10);
	}
	return FALSE;
}

static LRESULT WINAPI wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_RENDERFORMAT:
		rendered = (UINT)wp;
		rendered_ok = !!SetClipboardData(wp, copy_text(RENDER_TEXT));
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static void create_window(void)
{
	WNDCLASSW cls = {0};

	cls.lpfnWndProc = wndproc;
	cls.hInstance = GetModuleHandleW(NULL);
	cls.lpszClassName = L"lsw_clipboard";
	RegisterClassW(&cls);
	window = CreateWindowExW(0, cls.lpszClassName, L"clipboard", 0, 0, 0, 0, 0,
				 HWND_MESSAGE, NULL, cls.hInstance, NULL);
	CHECK(!!window, "no message-only window");
}

static void test_ownership(void)
{
	CHECK(open_clipboard(window), "another program holds the clipboard");
	CHECK(!OpenClipboard(GetDesktopWindow()), "the clipboard opened twice");
	CHECK(EmptyClipboard());
	CHECK(CloseClipboard());
	CHECK(GetClipboardOwner() == window, "%p", GetClipboardOwner());
	CHECK(!CloseClipboard(), "it closed twice");
	CHECK(GetLastError() == ERROR_CLIPBOARD_NOT_OPEN, "%lu", GetLastError());
	CHECK(!EmptyClipboard(), "it emptied when it was not open");
	CHECK(GetLastError() == ERROR_CLIPBOARD_NOT_OPEN, "%lu", GetLastError());
}

static void test_formats(void)
{
	static const WCHAR text[] = L"lsw clipboard \u00e4\u00f6\u00fc";
	static const char ansi[] = "lsw clipboard as text";
	static const unsigned char custom[] = { 'L', 'S', 'W', 0, 'c', 'u', 's', 't', 'o', 'm', 1 };
	BOOL found_text, found_ansi, found_custom;
	const void *data;
	HGLOBAL handle;
	UINT format, seen;
	DWORD sequence;
	SIZE_T size;

	CHECK(open_clipboard(window), "another program holds the clipboard");
	CHECK(EmptyClipboard());
	CHECK(GetClipboardOwner() == window, "%p", GetClipboardOwner());

	/* emptying the clipboard is a change, even when it was empty */
	sequence = GetClipboardSequenceNumber();
	CHECK(EmptyClipboard());
	CHECK(GetClipboardSequenceNumber() > sequence, "%lu did not change", (unsigned long)sequence);

	CHECK(!!SetClipboardData(CF_UNICODETEXT, copy_text(text)), "CF_UNICODETEXT");
	CHECK(IsClipboardFormatAvailable(CF_UNICODETEXT));
	handle = GetClipboardData(CF_UNICODETEXT);
	CHECK(!!handle);
	if (handle) {
		data = GlobalLock(handle);
		CHECK(data && !wcscmp(data, text), "wrong text");
		GlobalUnlock(handle);
	}

	CHECK(!!SetClipboardData(CF_TEXT, copy_data(ansi, sizeof(ansi))), "CF_TEXT");
	CHECK(IsClipboardFormatAvailable(CF_TEXT));
	handle = GetClipboardData(CF_TEXT);
	CHECK(!!handle);
	if (handle) {
		data = GlobalLock(handle);
		CHECK(data && !strcmp(data, ansi), "wrong text");
		GlobalUnlock(handle);
	}

	/* a format of the program itself keeps its bytes and their number */
	format = RegisterClipboardFormatW(CUSTOM_FORMAT);
	CHECK(format != 0, "no format");
	CHECK(RegisterClipboardFormatW(CUSTOM_FORMAT) == format, "another one");
	CHECK(!!SetClipboardData(format, copy_data(custom, sizeof(custom))), "custom format");
	CHECK(IsClipboardFormatAvailable(format));
	handle = GetClipboardData(format);
	CHECK(!!handle);
	if (handle) {
		size = GlobalSize(handle);
		CHECK(size == sizeof(custom), "%lu bytes, not %lu", (unsigned long)size, (unsigned long)sizeof(custom));
		data = GlobalLock(handle);
		CHECK(data && size == sizeof(custom) && !memcmp(data, custom, sizeof(custom)), "wrong bytes");
		GlobalUnlock(handle);
	}

	found_text = found_ansi = found_custom = FALSE;
	CHECK(CountClipboardFormats() >= 3, "%d", CountClipboardFormats());
	for (seen = 0; (seen = EnumClipboardFormats(seen)); ) {
		if (seen == CF_UNICODETEXT) found_text = TRUE;
		else if (seen == CF_TEXT) found_ansi = TRUE;
		else if (seen == format) found_custom = TRUE;
	}
	CHECK(found_text && found_ansi && found_custom, "%d %d %d", found_text, found_ansi, found_custom);

	CHECK(CloseClipboard());
	CHECK(GetClipboardOwner() == window, "%p", GetClipboardOwner());
	CHECK(IsClipboardFormatAvailable(CF_UNICODETEXT) && IsClipboardFormatAvailable(CF_TEXT) &&
	      IsClipboardFormatAvailable(format), "the formats went away");
}

/* Wine adds the other text formats when the clipboard closes */
static void test_synthesis(void)
{
	static const WCHAR text[] = L"plain ascii";
	const char *data;
	HGLOBAL handle;

	CHECK(open_clipboard(window));
	CHECK(EmptyClipboard());
	CHECK(!!SetClipboardData(CF_UNICODETEXT, copy_text(text)));
	CHECK(CloseClipboard());
	CHECK(IsClipboardFormatAvailable(CF_TEXT), "no CF_TEXT");

	CHECK(open_clipboard(window));
	handle = GetClipboardData(CF_TEXT);
	CHECK(!!handle);
	if (handle) {
		data = GlobalLock(handle);
		CHECK(data && !strcmp(data, "plain ascii"), "%s", data ? data : "(null)");
		GlobalUnlock(handle);
	}
	CHECK(CloseClipboard());
}

/* a format that is marked as there, but made only when somebody asks */
static void test_delayed(void)
{
	const WCHAR *data;
	HGLOBAL handle;

	CHECK(open_clipboard(window));
	CHECK(EmptyClipboard());
	rendered = 0;
	rendered_ok = FALSE;
	SetClipboardData(CF_UNICODETEXT, NULL);
	CHECK(IsClipboardFormatAvailable(CF_UNICODETEXT), "not marked");
	CHECK(!rendered);
	handle = GetClipboardData(CF_UNICODETEXT);
	CHECK(!!handle, "nothing was rendered");
	CHECK(rendered == CF_UNICODETEXT, "%u", rendered);
	CHECK(rendered_ok);
	if (handle) {
		data = GlobalLock(handle);
		CHECK(data && !wcscmp(data, RENDER_TEXT), "%ls", data ? data : L"(null)");
		GlobalUnlock(handle);
	}
	CHECK(CloseClipboard());
}

static void clear_clipboard(void)
{
	if (open_clipboard(NULL)) {
		EmptyClipboard();
		CloseClipboard();
	}
}

/* the two ends for clipboard-x11.sh */

static int serve(const char *text, int milliseconds)
{
	WCHAR wide[1000];

	if (!MultiByteToWideChar(CP_ACP, 0, text, -1, wide, sizeof(wide) / sizeof(wide[0]))) {
		printf("no text\n");
		return 1;
	}
	create_window();
	if (!open_clipboard(window)) {
		printf("no clipboard\n");
		return 1;
	}
	EmptyClipboard();
	if (!SetClipboardData(CF_UNICODETEXT, copy_text(wide))) {
		CloseClipboard();
		printf("no data\n");
		return 1;
	}
	CloseClipboard();
	printf("ready\n");
	fflush(stdout);
	/* the clipboard manager of the desktop answers the requests of the X11 client */
	pump(milliseconds > 0 ? milliseconds : 30000);
	return 0;
}

static int read_x11(const char *expected)
{
	WCHAR *found;
	char last[1000] = "", utf8[4000];
	HGLOBAL handle;
	int i, len;

	create_window();
	for (i = 0; i < 300; i++) {
		if (open_clipboard(window)) {
			if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
				handle = GetClipboardData(CF_UNICODETEXT);
				if (handle && (found = GlobalLock(handle))) {
					len = WideCharToMultiByte(CP_UTF8, 0, found, -1, utf8, sizeof(utf8), NULL, NULL);
					GlobalUnlock(handle);
					CloseClipboard();
					if (len > 0) {
						lstrcpynA(last, utf8, sizeof(last));
						if (!strcmp(utf8, expected)) {
							printf("%s\n", utf8);
							fflush(stdout);
							return 0;
						}
					}
				} else {
					CloseClipboard();
				}
			} else {
				CloseClipboard();
			}
		}
		pump(100);
	}
	printf("%s\n", last[0] ? last : "no text");
	fflush(stdout);
	return 1;
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "serve"))
		return serve(argv[2], atoi(argv[3]));
	if (argc == 3 && !strcmp(argv[1], "read"))
		return read_x11(argv[2]);

	create_window();
	RUN(test_ownership);
	RUN(test_formats);
	RUN(test_synthesis);
	RUN(test_delayed);
	clear_clipboard();
	DestroyWindow(window);
	return finish("clipboard");
}
