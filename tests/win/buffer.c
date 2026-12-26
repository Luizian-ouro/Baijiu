// SPDX-License-Identifier: LGPL-2.1-or-later
/* Buffered painting and buffered animations of uxtheme.dll, and feedback settings of windows. */
#include "wintest.h"
#include <uxtheme.h>

#ifndef BPPF_ERASE
#define BPPF_ERASE 1
#endif

static const RECT part = {10, 20, 42, 52};	/* 32x32 */

static HDC target;
static DWORD *target_bits;

/* a target of 64x64 pixels in one color */
static void fill_target(DWORD color)
{
	int i;

	GdiFlush();
	for (i = 0; i < 64 * 64; i++)
		target_bits[i] = color;
}

static DWORD get(int x, int y)
{
	GdiFlush();
	return target_bits[y * 64 + x];
}

static void create_target(void)
{
	BITMAPINFO info = {{sizeof(info.bmiHeader), 64, -64, 1, 32, BI_RGB}};

	target = CreateCompatibleDC(NULL);
	SelectObject(target, CreateDIBSection(target, &info, DIB_RGB_COLORS, (void **)&target_bits, NULL, 0));
}

static void fill(HDC dc, const RECT *rect, COLORREF color)
{
	HBRUSH brush = CreateSolidBrush(color);

	FillRect(dc, rect, brush);
	DeleteObject(brush);
}

static BOOL close_to(DWORD a, DWORD b, int limit)
{
	int i;

	for (i = 0; i < 4; i++)
		if (abs((int)((a >> i * 8) & 0xff) - (int)((b >> i * 8) & 0xff)) > limit)
			return FALSE;
	return TRUE;
}

static void test_formats(void)
{
	BP_BUFFERFORMAT format;

	for (format = BPBF_COMPATIBLEBITMAP; format <= BPBF_TOPDOWNMONODIB; format++) {
		BP_PAINTPARAMS params = {sizeof(params), BPPF_ERASE};
		HPAINTBUFFER buffer;
		RGBQUAD *bits = NULL;
		int width = 0;
		RECT rect;
		HRESULT hr;
		HDC dc;

		fill_target(0xff102030);
		buffer = BeginBufferedPaint(target, &part, format, &params, &dc);
		CHECK(buffer != NULL && dc != NULL, "format %d", format);
		if (!buffer)
			continue;
		CHECK(GetBufferedPaintDC(buffer) == dc);
		CHECK(GetBufferedPaintTargetDC(buffer) == target);
		hr = GetBufferedPaintTargetRect(buffer, &rect);
		CHECK(hr == S_OK && EqualRect(&rect, &part), "%#lx", hr);

		/* the coordinates of the buffer are those of the target */
		CHECK(GetPixel(dc, 10, 20) == 0, "format %d: %#lx", format, GetPixel(dc, 10, 20));
		CHECK(GetPixel(dc, 9, 20) == CLR_INVALID, "format %d: %#lx", format, GetPixel(dc, 9, 20));
		CHECK(GetPixel(dc, 42, 20) == CLR_INVALID, "format %d: %#lx", format, GetPixel(dc, 42, 20));
		SetRect(&rect, 10, 20, 20, 30);
		fill(dc, &rect, RGB(255, 255, 255));

		hr = GetBufferedPaintBits(buffer, &bits, &width);
		if (format == BPBF_COMPATIBLEBITMAP) {
			CHECK(hr == E_FAIL, "%#lx", hr);
		} else {
			CHECK(hr == S_OK && width >= 32, "format %d: %#lx, width %d", format, hr, width);
			GdiFlush();
			if (format == BPBF_DIB)
				CHECK(bits[31 * width].rgbRed == 255 && !bits[0].rgbRed);
			if (format == BPBF_TOPDOWNDIB)
				CHECK(bits[0].rgbRed == 255 && !bits[31 * width].rgbRed);
		}

		CHECK(get(10, 20) == 0xff102030, "%#lx", get(10, 20));
		hr = EndBufferedPaint(buffer, TRUE);
		CHECK(hr == S_OK, "%#lx", hr);
		CHECK((get(10, 20) & 0xffffff) == 0xffffff, "format %d: %#lx", format, get(10, 20));
		CHECK((get(20, 20) & 0xffffff) == 0, "format %d: %#lx", format, get(20, 20));
		CHECK((get(41, 51) & 0xffffff) == 0, "format %d: %#lx", format, get(41, 51));
		CHECK(get(9, 20) == 0xff102030 && get(42, 51) == 0xff102030 && get(41, 52) == 0xff102030);
	}

	/* without an update nothing is drawn */
	{
		HPAINTBUFFER buffer;
		HDC dc;

		fill_target(0xff102030);
		buffer = BeginBufferedPaint(target, &part, BPBF_TOPDOWNDIB, NULL, &dc);
		fill(dc, &part, RGB(255, 0, 0));
		EndBufferedPaint(buffer, FALSE);
		CHECK(get(10, 20) == 0xff102030, "%#lx", get(10, 20));
	}
}

static void test_alpha(void)
{
	static const BP_BUFFERFORMAT formats[] = {BPBF_DIB, BPBF_TOPDOWNDIB, BPBF_COMPATIBLEBITMAP};
	const BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
	const RECT opaque = {10, 20, 20, 30}, cleared = {12, 22, 14, 24}, exclude = {30, 40, 42, 52};
	BP_PAINTPARAMS params = {sizeof(params), BPPF_ERASE, NULL, &blend};
	HPAINTBUFFER buffer;
	unsigned int i;
	HRESULT hr;
	HDC dc;

	CHECK(BufferedPaintClear(NULL, NULL) == E_FAIL);
	CHECK(BufferedPaintSetAlpha(NULL, NULL, 255) == E_FAIL);

	for (i = 0; i < ARRAYSIZE(formats); i++) {
		fill_target(0xff102030);
		buffer = BeginBufferedPaint(target, &part, formats[i], &params, &dc);
		CHECK(buffer != NULL);
		/* GDI leaves the alpha channel alone, so what it draws is added to the target */
		fill(dc, &part, RGB(0x40, 0x40, 0x40));
		hr = BufferedPaintSetAlpha(buffer, &opaque, 255);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = BufferedPaintClear(buffer, &cleared);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = EndBufferedPaint(buffer, TRUE);
		CHECK(hr == S_OK, "%#lx", hr);

		CHECK((get(10, 20) & 0xffffff) == 0x404040, "%u: %#lx", i, get(10, 20));
		CHECK((get(19, 29) & 0xffffff) == 0x404040, "%u: %#lx", i, get(19, 29));
		CHECK((get(12, 22) & 0xffffff) == 0x102030, "%u: %#lx", i, get(12, 22));
		CHECK((get(13, 23) & 0xffffff) == 0x102030, "%u: %#lx", i, get(13, 23));
		CHECK((get(14, 24) & 0xffffff) == 0x404040, "%u: %#lx", i, get(14, 24));
		CHECK((get(20, 30) & 0xffffff) == 0x506070, "%u: %#lx", i, get(20, 30));
		CHECK((get(41, 51) & 0xffffff) == 0x506070, "%u: %#lx", i, get(41, 51));
	}

	params.pBlendFunction = NULL;
	params.prcExclude = &exclude;
	fill_target(0xff102030);
	buffer = BeginBufferedPaint(target, &part, BPBF_TOPDOWNDIB, &params, &dc);
	fill(dc, &part, RGB(0x40, 0x40, 0x40));
	EndBufferedPaint(buffer, TRUE);
	CHECK((get(29, 39) & 0xffffff) == 0x404040, "%#lx", get(29, 39));
	CHECK((get(30, 40) & 0xffffff) == 0x102030, "%#lx", get(30, 40));
	CHECK((get(41, 51) & 0xffffff) == 0x102030, "%#lx", get(41, 51));
	/* the target's own clipping is as before */
	CHECK(GetClipRgn(target, CreateRectRgn(0, 0, 0, 0)) == 0);
}

/* a window that fades from red to blue whenever its state changes */
static struct
{
	BOOL state, drawn;	/* what it should show and what it shows */
	DWORD duration;
	BP_ANIMATIONSTYLE style;
	unsigned int rendered, painted;
	double start, half;
	COLORREF last;
	BOOL no_from;
} fader;

static const COLORREF colors[2] = {RGB(255, 0, 0), RGB(0, 0, 255)};
static const RECT area = {0, 0, 50, 50};

static void paint_fader(HWND hwnd, HDC dc)
{
	BP_ANIMATIONPARAMS params = {sizeof(params), 0, fader.style, 0};
	HANIMATIONBUFFER animation;
	HDC from, to;

	if (BufferedPaintRenderAnimation(hwnd, dc)) {
		fader.rendered++;
		fader.last = GetPixel(dc, 25, 25);
		if (!fader.half && GetBValue(fader.last) >= 128)
			fader.half = seconds();
		return;
	}

	fader.painted++;
	params.dwDuration = fader.state != fader.drawn ? fader.duration : 0;
	from = to = (HDC)0xdead;
	animation = BeginBufferedAnimation(hwnd, dc, &area, BPBF_COMPATIBLEBITMAP, NULL, &params, &from, &to);
	CHECK(animation != NULL && to != NULL);
	if (!animation)
		return;
	fader.no_from = !from;
	if (from)
		fill(from, &area, colors[fader.drawn]);
	fill(to, &area, colors[fader.state]);
	fader.start = seconds();
	fader.half = 0;
	EndBufferedAnimation(animation, TRUE);
	fader.last = GetPixel(dc, 25, 25);
	fader.drawn = fader.state;
}

static LRESULT CALLBACK fader_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	PAINTSTRUCT ps;

	if (msg != WM_PAINT)
		return DefWindowProcA(hwnd, msg, wp, lp);
	BeginPaint(hwnd, &ps);
	paint_fader(hwnd, ps.hdc);
	EndPaint(hwnd, &ps);
	return 0;
}

static void pump(double duration)
{
	double end = seconds() + duration;
	MSG msg;

	while (seconds() < end) {
		while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
			DispatchMessageA(&msg);
		MsgWaitForMultipleObjects(0, NULL, FALSE, 5, QS_ALLINPUT);
	}
}

static void test_animation(void)
{
	WNDCLASSA cls = {.lpfnWndProc = fader_proc, .lpszClassName = "fader"};
	BP_ANIMATIONPARAMS params = {sizeof(params), 0, BPAS_LINEAR, 100};
	HANIMATIONBUFFER animation;
	unsigned int painted;
	HDC from, to;
	HWND hwnd;
	HRESULT hr;

	hr = BufferedPaintInit();
	CHECK(hr == S_OK, "%#lx", hr);

	RegisterClassA(&cls);
	fader.style = BPAS_LINEAR;
	fader.duration = 600;
	hwnd = CreateWindowExA(WS_EX_TOPMOST, "fader", "fader", WS_POPUP | WS_VISIBLE, 20, 20, 50, 50, NULL, NULL, NULL, NULL);
	pump(0.3);
	/* no change, so no animation */
	CHECK(fader.painted && !fader.rendered, "%u, %u", fader.painted, fader.rendered);
	CHECK(fader.no_from);
	CHECK(fader.last == colors[0], "%#lx", fader.last);

	fader.state = TRUE;
	painted = fader.painted;
	InvalidateRect(hwnd, NULL, FALSE);
	pump(0.05);
	CHECK(!fader.no_from);
	pump(1.5);
	CHECK(fader.painted == painted + 1, "%u", fader.painted - painted);
	CHECK(fader.rendered > 5, "%u", fader.rendered);
	CHECK(fader.last == colors[1], "%#lx", fader.last);
	CHECK(fader.half - fader.start > 0.2 && fader.half - fader.start < 0.55, "%.3f", fader.half - fader.start);

	/* the last frame ends it */
	painted = fader.rendered;
	pump(0.2);
	CHECK(fader.rendered == painted, "%u", fader.rendered - painted);

	/* what the program itself invalidates is not a frame of the animation */
	fader.state = FALSE;
	InvalidateRect(hwnd, NULL, FALSE);
	pump(0.2);
	painted = fader.painted;
	fader.state = TRUE;
	InvalidateRect(hwnd, NULL, FALSE);
	pump(0.1);
	CHECK(fader.painted == painted + 1, "%u", fader.painted - painted);
	pump(1.2);
	CHECK(fader.last == colors[1], "%#lx", fader.last);

	/* stopped animations stay stopped */
	fader.state = FALSE;
	InvalidateRect(hwnd, NULL, FALSE);
	pump(0.1);
	hr = BufferedPaintStopAllAnimations(hwnd);
	CHECK(hr == S_OK, "%#lx", hr);
	painted = fader.rendered;
	pump(0.3);
	CHECK(fader.rendered == painted, "%u", fader.rendered - painted);

	/* thrown away before it starts */
	animation = BeginBufferedAnimation(hwnd, target, &part, BPBF_TOPDOWNDIB, NULL, &params, &from, &to);
	CHECK(animation && from && to && from != to, "%p, %p, %p", animation, from, to);
	fill_target(0xff102030);
	fill(from, &part, RGB(255, 0, 0));
	fill(to, &part, RGB(0, 255, 0));
	hr = EndBufferedAnimation(animation, FALSE);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(get(15, 25) == 0xff102030, "%#lx", get(15, 25));
	pump(0.1);
	CHECK(fader.rendered == painted, "%u", fader.rendered - painted);

	/* the first frame is the old state */
	animation = BeginBufferedAnimation(hwnd, target, &part, BPBF_TOPDOWNDIB, NULL, &params, &from, &to);
	fill(from, &part, RGB(255, 0, 0));
	fill(to, &part, RGB(0, 255, 0));
	EndBufferedAnimation(animation, TRUE);
	CHECK((get(15, 25) & 0xffffff) == 0xff0000, "%#lx", get(15, 25));

	/* a window that goes away with a running animation */
	DestroyWindow(hwnd);
	pump(0.2);

	from = to = (HDC)0xdead;
	animation = BeginBufferedAnimation(NULL, target, &part, BPBF_TOPDOWNDIB, NULL, &params, &from, &to);
	CHECK(!animation && !from && !to, "%p, %p, %p", animation, from, to);

	hr = BufferedPaintUnInit();
	CHECK(hr == S_OK, "%#lx", hr);
}

/* two parts of one window that fade at the same time, with colors that have alpha */
static LRESULT CALLBACK two_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	return DefWindowProcA(hwnd, msg, wp, lp);
}

static void test_mixing(void)
{
	WNDCLASSA cls = {.lpfnWndProc = two_proc, .lpszClassName = "two"};
	static const BP_ANIMATIONSTYLE styles[] = {BPAS_NONE, BPAS_LINEAR, BPAS_CUBIC, BPAS_SINE};
	unsigned int i;
	HWND hwnd;

	RegisterClassA(&cls);
	hwnd = CreateWindowA("two", "two", WS_POPUP, 0, 0, 50, 50, NULL, NULL, NULL, NULL);
	for (i = 0; i < ARRAYSIZE(styles); i++) {
		BP_ANIMATIONPARAMS params = {sizeof(params), 0, styles[i], 1000};
		HANIMATIONBUFFER animation;
		HDC from, to;

		animation = BeginBufferedAnimation(hwnd, target, &part, BPBF_TOPDOWNDIB, NULL, &params, &from, &to);
		CHECK(animation != NULL && to != NULL, "style %d", styles[i]);
		CHECK(!from == (styles[i] == BPAS_NONE), "style %d: %p", styles[i], from);
		if (from)
			fill(from, &part, RGB(10, 20, 30));
		fill(to, &part, RGB(200, 100, 50));
		EndBufferedAnimation(animation, TRUE);
		CHECK(close_to(get(15, 25) & 0xffffff, from ? 0x0a141e : 0xc86432, 1), "style %d: %#lx", styles[i], get(15, 25));
	}
	/* not in a paint message of the timer */
	CHECK(!BufferedPaintRenderAnimation(hwnd, target));
	DestroyWindow(hwnd);
}

static void test_feedback(void)
{
	typedef BOOL (WINAPI *get_fn)(HWND, int, DWORD, UINT32 *, void *);
	typedef BOOL (WINAPI *set_fn)(HWND, int, DWORD, UINT32, const void *);
	HMODULE user32 = GetModuleHandleA("user32");
	get_fn get_setting = (get_fn)(void *)GetProcAddress(user32, "GetWindowFeedbackSetting");
	set_fn set_setting = (set_fn)(void *)GetProcAddress(user32, "SetWindowFeedbackSetting");
	BOOL on = 0xcc, off = FALSE;
	HWND parent, child;
	UINT32 size;
	BOOL ret;

	if (!get_setting || !set_setting)	/* new in Windows 8 */
		return;

	parent = CreateWindowA("static", "parent", WS_POPUP, 0, 0, 50, 50, NULL, NULL, NULL, NULL);
	child = CreateWindowA("static", "child", WS_CHILD, 0, 0, 50, 50, parent, NULL, NULL, NULL);

	size = sizeof(on);
	SetLastError(0xdead);
	ret = get_setting(child, 1 /* FEEDBACK_TOUCH_CONTACTVISUALIZATION */, 0, &size, &on);
	CHECK(!ret, "%d", on);
	ret = set_setting(parent, 1, 0, sizeof(off), &off);
	CHECK(ret);
	size = sizeof(on);
	on = 0xcc;
	ret = get_setting(parent, 1, 0, &size, &on);
	CHECK(ret && size == sizeof(on) && on == FALSE, "%d, %u, %d", ret, size, on);
	/* only with the flag for ancestors */
	size = sizeof(on);
	ret = get_setting(child, 1, 0, &size, &on);
	CHECK(!ret);
	size = sizeof(on);
	on = 0xcc;
	ret = get_setting(child, 1, 1 /* GWFS_INCLUDE_ANCESTORS */, &size, &on);
	CHECK(ret && on == FALSE, "%d, %d", ret, on);
	/* no value: back to the default */
	ret = set_setting(parent, 1, 0, 0, NULL);
	CHECK(ret);
	size = sizeof(on);
	ret = get_setting(parent, 1, 0, &size, &on);
	CHECK(!ret);
	DestroyWindow(parent);
}

int main(void)
{
	create_target();
	RUN(test_formats);
	RUN(test_alpha);
	RUN(test_animation);
	RUN(test_mixing);
	RUN(test_feedback);
	return finish("buffer");
}
