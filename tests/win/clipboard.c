// SPDX-License-Identifier: LGPL-2.1-or-later
/* The clipboard of Windows: the formats that a program puts there and gets
 * back, the owner and the sequence number of changes, and values that the
 * program makes only when another one asks for them.
 *
 *   clipboard64.exe                    the checks below; no display is needed
 *   clipboard64.exe serve TEXT MS      holds TEXT on the clipboard for MS
 *                                      milliseconds, for the interchange tests
 *   clipboard64.exe read TEXT          waits for TEXT and prints it
 *   clipboard64.exe serve-png FILE MS  holds FILE as the PNG format
 *   clipboard64.exe read-png FILE      waits for PNG bytes equal to FILE
 *   clipboard64.exe serve-html FILE MS holds FILE as the HTML Format fragment
 *   clipboard64.exe read-html FILE     waits for that HTML fragment, allowing
 *                                      the trailing newline that winex11.drv
 *                                      adds when it imports text/html
 *   clipboard64.exe serve-files FILE... MS  holds a CF_HDROP file list
 *   clipboard64.exe read-files FILE...      waits for that file list
 *
 * The program uses a message-only window, so the checks of the Win32 clipboard
 * itself run without a display.  What winex11.drv and winewayland.drv make of
 * the same data for a program of Linux is the other half, in
 * tests/win/clipboard-x11.sh and tests/win/clipboard-wayland.sh; the clipboard
 * manager for the window station lives in the desktop process that Wine starts
 * with explorer, which creating a window brings up.
 */
#define _WIN32_WINNT 0x0A00
#include "wintest.h"
#include <shellapi.h>
#include <shlobj.h>
#include <stdlib.h>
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

/* the two ends of the interchange tests */

static char *win_path(const char *unix_path)
{
	size_t len = strlen(unix_path);
	char *ret, *p;

	if (!(ret = malloc(len + 4)))
		return NULL;
	if (unix_path[0] == '/')
		sprintf(ret, "Z:%s", unix_path);
	else
		strcpy(ret, unix_path);
	for (p = ret; *p; p++)
		if (*p == '/') *p = '\\';
	return ret;
}

static WCHAR *win_wide_path(const char *unix_path)
{
	char *path = win_path(unix_path);
	WCHAR *ret;
	int len;

	if (!path)
		return NULL;
	len = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
	if (len && (ret = malloc(len * sizeof(*ret))))
		MultiByteToWideChar(CP_UTF8, 0, path, -1, ret, len);
	else
		ret = NULL;
	free(path);
	return ret;
}

static char *load_file(const char *unix_path, size_t *size)
{
	char *path = win_path(unix_path), *data;
	FILE *file;
	long length;

	if (!path)
		return NULL;
	file = fopen(path, "rb");
	free(path);
	if (!file)
		return NULL;
	if (fseek(file, 0, SEEK_END) || (length = ftell(file)) < 0) {
		fclose(file);
		return NULL;
	}
	rewind(file);
	if (!(data = malloc(length ? length : 1))) {
		fclose(file);
		return NULL;
	}
	if (length && fread(data, 1, length, file) != (size_t)length) {
		free(data);
		fclose(file);
		return NULL;
	}
	fclose(file);
	*size = length;
	return data;
}

static UINT png_format(void)
{
	return RegisterClipboardFormatW(L"PNG");
}

static UINT html_format(void)
{
	return RegisterClipboardFormatW(L"HTML Format");
}

static int serve_text(const char *text, int milliseconds)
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
	/* the clipboard manager of the desktop answers the requests of the display client */
	pump(milliseconds > 0 ? milliseconds : 30000);
	return 0;
}

static int serve_handle(UINT format, HGLOBAL handle, int milliseconds)
{
	create_window();
	if (!open_clipboard(window)) {
		if (handle) GlobalFree(handle);
		printf("no clipboard\n");
		return 1;
	}
	EmptyClipboard();
	if (!handle || !SetClipboardData(format, handle)) {
		if (handle) GlobalFree(handle);
		CloseClipboard();
		printf("no data\n");
		return 1;
	}
	CloseClipboard();
	printf("ready\n");
	fflush(stdout);
	pump(milliseconds > 0 ? milliseconds : 30000);
	return 0;
}

static int serve_data_file(const char *unix_path, UINT format, int milliseconds)
{
	char *data;
	size_t size;
	HGLOBAL handle;

	if (!(data = load_file(unix_path, &size))) {
		printf("cannot read %s\n", unix_path);
		return 1;
	}
	handle = copy_data(data, size);
	free(data);
	if (!handle) {
		printf("no memory\n");
		return 1;
	}
	return serve_handle(format, handle, milliseconds);
}

static HGLOBAL make_html_format(const char *fragment, size_t size)
{
	static const char header_fmt[] =
		"Version:0.9\r\n"
		"StartHTML:%010lu\r\n"
		"EndHTML:%010lu\r\n"
		"StartFragment:%010lu\r\n"
		"EndFragment:%010lu\r\n"
		"<!--StartFragment-->";
	static const char trailer[] = "<!--EndFragment-->";
	char probe[256], *data;
	size_t header_len, total;
	HGLOBAL handle;

	header_len = snprintf(probe, sizeof(probe), header_fmt, 0UL, 0UL, 0UL, 0UL);
	total = header_len + size + sizeof(trailer);
	if (!(data = malloc(total)))
		return NULL;
	snprintf(data, total, header_fmt,
		 (unsigned long)header_len,
		 (unsigned long)(header_len + size + sizeof(trailer) - 1),
		 (unsigned long)header_len,
		 (unsigned long)(header_len + size));
	memcpy(data + header_len, fragment, size);
	memcpy(data + header_len + size, trailer, sizeof(trailer));
	handle = copy_data(data, total);
	free(data);
	return handle;
}

static int serve_html_file(const char *unix_path, int milliseconds)
{
	char *fragment;
	size_t size;
	HGLOBAL handle;

	if (!(fragment = load_file(unix_path, &size))) {
		printf("cannot read %s\n", unix_path);
		return 1;
	}
	handle = make_html_format(fragment, size);
	free(fragment);
	if (!handle) {
		printf("no memory\n");
		return 1;
	}
	return serve_handle(html_format(), handle, milliseconds);
}

static HGLOBAL make_drop_files(int count, char **unix_paths)
{
	WCHAR **wide, *p;
	DROPFILES *drop;
	size_t total = sizeof(DROPFILES) + sizeof(WCHAR);
	HGLOBAL handle = NULL;
	int i;

	if (!(wide = calloc(count, sizeof(*wide))))
		return NULL;
	for (i = 0; i < count; i++) {
		if (!(wide[i] = win_wide_path(unix_paths[i])))
			goto done;
		total += (wcslen(wide[i]) + 1) * sizeof(WCHAR);
	}
	if (!(drop = calloc(1, total)))
		goto done;
	drop->pFiles = sizeof(*drop);
	drop->fWide = TRUE;
	p = (WCHAR *)((char *)drop + drop->pFiles);
	for (i = 0; i < count; i++) {
		wcscpy(p, wide[i]);
		p += wcslen(wide[i]) + 1;
	}
	*p = 0;
	handle = copy_data(drop, total);
	free(drop);
done:
	for (i = 0; i < count; i++)
		free(wide[i]);
	free(wide);
	return handle;
}

static int serve_files(int count, char **unix_paths, int milliseconds)
{
	HGLOBAL handle = make_drop_files(count, unix_paths);

	if (!handle) {
		printf("cannot build file list\n");
		return 1;
	}
	return serve_handle(CF_HDROP, handle, milliseconds);
}

static BOOL get_html_fragment(const char *data, size_t size, const char **fragment, size_t *fragment_size)
{
	char *copy, *p, *line;
	unsigned long start = 0, end = 0;
	BOOL ret = FALSE;

	if (!(copy = malloc(size + 1)))
		return FALSE;
	memcpy(copy, data, size);
	copy[size] = 0;
	for (p = copy; *p && *p != '<'; p = line) {
		if (!strncmp(p, "StartFragment:", 14))
			start = strtoul(p + 14, NULL, 10);
		else if (!strncmp(p, "EndFragment:", 12))
			end = strtoul(p + 12, NULL, 10);
		if (!(line = strpbrk(p, "\r\n")))
			break;
		while (*line == '\r' || *line == '\n')
			line++;
	}
	if (start < end && end <= size) {
		*fragment = data + start;
		*fragment_size = end - start;
		ret = TRUE;
	}
	free(copy);
	return ret;
}

static int read_text(const char *expected)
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

static int read_data_file(const char *unix_path, UINT format)
{
	char *expected, *data;
	size_t expected_size, got;
	HGLOBAL handle;
	BOOL match = FALSE;
	int i;

	if (!(expected = load_file(unix_path, &expected_size))) {
		printf("cannot read %s\n", unix_path);
		return 1;
	}
	create_window();
	for (i = 0; i < 300 && !match; i++) {
		if (open_clipboard(window)) {
			if (IsClipboardFormatAvailable(format)) {
				handle = GetClipboardData(format);
				if (handle && (data = GlobalLock(handle))) {
					got = GlobalSize(handle);
					if (got == expected_size && (!expected_size || !memcmp(data, expected, expected_size)))
						match = TRUE;
					GlobalUnlock(handle);
				}
			}
			CloseClipboard();
		}
		if (!match)
			pump(100);
	}
	free(expected);
	if (match) {
		printf("ok\n");
		fflush(stdout);
		return 0;
	}
	printf("no matching data\n");
	fflush(stdout);
	return 1;
}

static BOOL html_fragment_matches(const char *fragment, size_t fragment_size,
				  const char *expected, size_t expected_size)
{
	/* winex11.drv's import_text_html() puts "\n<!--EndFragment-->" after the
	 * X11 payload and includes that newline in the fragment range.  Accept
	 * exactly that one trailing newline, then compare the payload itself. */
	if (fragment_size == expected_size + 1 && fragment[expected_size] == '\n')
		fragment_size--;
	return fragment_size == expected_size &&
	       (!expected_size || !memcmp(fragment, expected, expected_size));
}

static int read_html_file(const char *unix_path)
{
	char *expected, *data;
	const char *fragment;
	size_t expected_size, fragment_size, got;
	UINT format = html_format();
	HGLOBAL handle;
	BOOL match = FALSE;
	int i;

	if (!(expected = load_file(unix_path, &expected_size))) {
		printf("cannot read %s\n", unix_path);
		return 1;
	}
	create_window();
	for (i = 0; i < 300 && !match; i++) {
		if (open_clipboard(window)) {
			if (IsClipboardFormatAvailable(format)) {
				handle = GetClipboardData(format);
				if (handle && (data = GlobalLock(handle))) {
					got = GlobalSize(handle);
					if (get_html_fragment(data, got, &fragment, &fragment_size) &&
					    html_fragment_matches(fragment, fragment_size, expected, expected_size))
						match = TRUE;
					GlobalUnlock(handle);
				}
			}
			CloseClipboard();
		}
		if (!match)
			pump(100);
	}
	free(expected);
	if (match) {
		printf("ok\n");
		fflush(stdout);
		return 0;
	}
	printf("no matching HTML fragment\n");
	fflush(stdout);
	return 1;
}

static int read_files(int count, char **unix_paths)
{
	WCHAR **expected, buffer[4096];
	HDROP drop;
	HGLOBAL handle;
	UINT got;
	BOOL match = FALSE;
	int i, tries;

	if (!(expected = calloc(count, sizeof(*expected))))
		return 1;
	for (i = 0; i < count; i++) {
		if (!(expected[i] = win_wide_path(unix_paths[i]))) {
			while (i--)
				free(expected[i]);
			free(expected);
			return 1;
		}
	}
	create_window();
	for (tries = 0; tries < 300 && !match; tries++) {
		if (open_clipboard(window)) {
			if (IsClipboardFormatAvailable(CF_HDROP)) {
				handle = GetClipboardData(CF_HDROP);
				if (handle) {
					drop = (HDROP)handle;
					got = DragQueryFileW(drop, 0xFFFFFFFF, NULL, 0);
					if (got == (UINT)count) {
						match = TRUE;
						for (i = 0; i < count; i++) {
							if (!DragQueryFileW(drop, i, buffer, sizeof(buffer) / sizeof(buffer[0])) ||
							    wcscmp(buffer, expected[i])) {
								match = FALSE;
								break;
							}
						}
					}
				}
			}
			CloseClipboard();
		}
		if (!match)
			pump(100);
	}
	for (i = 0; i < count; i++)
		free(expected[i]);
	free(expected);
	if (match) {
		printf("ok\n");
		fflush(stdout);
		return 0;
	}
	printf("no matching file list\n");
	fflush(stdout);
	return 1;
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "serve"))
		return serve_text(argv[2], atoi(argv[3]));
	if (argc == 3 && !strcmp(argv[1], "read"))
		return read_text(argv[2]);
	if (argc == 4 && !strcmp(argv[1], "serve-png"))
		return serve_data_file(argv[2], png_format(), atoi(argv[3]));
	if (argc == 3 && !strcmp(argv[1], "read-png"))
		return read_data_file(argv[2], png_format());
	if (argc == 4 && !strcmp(argv[1], "serve-html"))
		return serve_html_file(argv[2], atoi(argv[3]));
	if (argc == 3 && !strcmp(argv[1], "read-html"))
		return read_html_file(argv[2]);
	if (argc >= 4 && !strcmp(argv[1], "serve-files"))
		return serve_files(argc - 3, argv + 2, atoi(argv[argc - 1]));
	if (argc >= 3 && !strcmp(argv[1], "read-files"))
		return read_files(argc - 2, argv + 2);

	create_window();
	RUN(test_ownership);
	RUN(test_formats);
	RUN(test_synthesis);
	RUN(test_delayed);
	clear_clipboard();
	DestroyWindow(window);
	return finish("clipboard");
}
