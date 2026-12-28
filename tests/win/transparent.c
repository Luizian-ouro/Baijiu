// SPDX-License-Identifier: LGPL-2.1-or-later
/* Windows that show what is behind them, as overlays and desktop companions do: DwmEnableBlurBehindWindow() and
 * frames that cover the client area of a window without borders. Needs a compositor on the Linux desktop. */
#define COBJMACROS
#define INITGUID
#include "wintest.h"
#include <dwmapi.h>
#include <d3d9.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <GL/gl.h>

#define WIDTH 320
#define HEIGHT 240

/* color of the window behind */
#define BACK_R 40
#define BACK_G 80
#define BACK_B 160

struct color { float r, g, b, a; };

/* the colors are premultiplied */
static const struct color clear = {0, 0, 0, 0}, half = {0.25f, 0, 0, 0.5f}, solid = {0, 0.5f, 0, 1};

static void (*painter)(HWND hwnd, HDC dc);

static LRESULT WINAPI wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_ERASEBKGND:
		return 1;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(hwnd, &ps);

		if (painter)
			painter(hwnd, dc);
		EndPaint(hwnd, &ps);
		return 0;
	}
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static LRESULT WINAPI back_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_PAINT) {
		HBRUSH brush = CreateSolidBrush(RGB(BACK_R, BACK_G, BACK_B));
		PAINTSTRUCT ps;
		RECT rect;
		HDC dc = BeginPaint(hwnd, &ps);

		GetClientRect(hwnd, &rect);
		FillRect(dc, &rect, brush);
		EndPaint(hwnd, &ps);
		DeleteObject(brush);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static void pump(DWORD ms)
{
	DWORD end = GetTickCount() + ms, now;
	MSG msg;

	do {
		while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
			DispatchMessageW(&msg);
		now = GetTickCount();
		if ((int)(end - now) > 0)
			MsgWaitForMultipleObjects(0, NULL, FALSE, min(end - now, 20), QS_ALLINPUT);
	} while ((int)(end - now) > 0);
}

static HWND create_window(DWORD style, DWORD ex_style)
{
	HWND hwnd = CreateWindowExW(ex_style, L"LSW transparent", L"LSW transparent", style, 200, 150, WIDTH, HEIGHT,
				    NULL, NULL, NULL, NULL);

	CHECK(!!hwnd, "%lu", GetLastError());
	ShowWindow(hwnd, SW_SHOWNA);
	SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE);
	pump(50);
	return hwnd;
}

/* what GLFW, SDL and others do: the region is outside of the window, so that nothing is blurred */
static void enable_alpha(HWND hwnd, BOOL enable)
{
	DWM_BLURBEHIND blur = {DWM_BB_ENABLE};
	HRESULT hr;

	blur.fEnable = enable;
	if (enable) {
		blur.dwFlags |= DWM_BB_BLURREGION;
		blur.hRgnBlur = CreateRectRgn(0, 0, -1, -1);
	}
	hr = DwmEnableBlurBehindWindow(hwnd, &blur);
	CHECK(hr == S_OK, "%#lx", hr);
	if (blur.hRgnBlur)
		DeleteObject(blur.hRgnBlur);
}

static void extend_frame(HWND hwnd, int left, int right, int top, int bottom)
{
	MARGINS margins = {left, right, top, bottom};
	HRESULT hr = DwmExtendFrameIntoClientArea(hwnd, &margins);

	CHECK(hr == S_OK, "%#lx", hr);
}

static int channel(float value, float alpha, int back, BOOL blend)
{
	float ret = value * 255 + (blend ? back * (1 - alpha) : 0);

	return ret > 255 ? 255 : (int)(ret + 0.5f);
}

static BOOL is_near(COLORREF color, int r, int g, int b)
{
	return abs(GetRValue(color) - r) <= 3 && abs(GetGValue(color) - g) <= 3 && abs(GetBValue(color) - b) <= 3;
}

/* checks a pixel of the screen; the compositor needs a moment */
static void check_color(int line, const char *name, HWND hwnd, int x, int y, struct color color, BOOL blend)
{
	int r = channel(color.r, color.a, BACK_R, blend), g = channel(color.g, color.a, BACK_G, blend);
	int b = channel(color.b, color.a, BACK_B, blend), i;
	COLORREF pixel = CLR_INVALID;
	POINT pt = {x, y};

	ClientToScreen(hwnd, &pt);
	for (i = 0; i < 100; i++) {
		HDC dc = GetDC(NULL);

		pixel = GetPixel(dc, pt.x, pt.y);
		ReleaseDC(NULL, dc);
		if (is_near(pixel, r, g, b))
			break;
		pump(50);
	}
	CHECK(is_near(pixel, r, g, b), "line %d, %s: got %02x %02x %02x, expected %02x %02x %02x", line, name,
	      GetRValue(pixel), GetGValue(pixel), GetBValue(pixel), r, g, b);
}
#define COLOR(name, hwnd, x, y, color, blend) check_color(__LINE__, name, hwnd, x, y, color, blend)

static void fill_pixels(HDC dc, int x, DWORD color)
{
	BITMAPINFO info = {{sizeof(info.bmiHeader), 40, -40, 1, 32, BI_RGB}};
	DWORD bits[40 * 40];
	int i;

	for (i = 0; i < 40 * 40; i++)
		bits[i] = color;
	SetDIBitsToDevice(dc, x, 20, 40, 40, 0, 0, 0, 40, bits, &info, DIB_RGB_COLORS);
}

static void paint_gdi(HWND hwnd, HDC dc)
{
	HBRUSH brush = CreateSolidBrush(RGB(64, 0, 0));
	RECT rect;

	GetClientRect(hwnd, &rect);
	FillRect(dc, &rect, GetStockObject(BLACK_BRUSH));
	fill_pixels(dc, 0, 0x80400000);
	fill_pixels(dc, 40, 0xff008000);
	SetRect(&rect, 80, 20, 120, 60);
	FillRect(dc, &rect, brush);
	DeleteObject(brush);
}

static void check_gdi(int line, HWND hwnd, BOOL blend)
{
	static const struct color gdi_red = {0.25f, 0, 0, 0}, half_red = {0.25f, 0, 0, 0.5f};

	/* GDI writes zero to the alpha channel, so its black is what programs use as "transparent" */
	check_color(line, "black", hwnd, 160, 100, clear, blend);
	check_color(line, "half", hwnd, 20, 40, half_red, blend);
	check_color(line, "solid", hwnd, 60, 40, solid, blend);
	check_color(line, "brush", hwnd, 100, 40, gdi_red, blend);
}

static void test_gdi(void)
{
	HWND hwnd;

	painter = paint_gdi;
	hwnd = create_window(WS_POPUP, 0);
	check_gdi(__LINE__, hwnd, FALSE);

	enable_alpha(hwnd, TRUE);
	InvalidateRect(hwnd, NULL, FALSE);
	check_gdi(__LINE__, hwnd, TRUE);

	/* transparent parts belong to the window */
	CHECK(WindowFromPoint((POINT){200 + 160, 150 + 100}) == hwnd, "%p", WindowFromPoint((POINT){360, 250}));

	SetWindowPos(hwnd, 0, 220, 170, WIDTH - 40, HEIGHT - 40, SWP_NOZORDER | SWP_NOACTIVATE);
	check_gdi(__LINE__, hwnd, TRUE);

	enable_alpha(hwnd, FALSE);
	InvalidateRect(hwnd, NULL, FALSE);
	check_gdi(__LINE__, hwnd, FALSE);
	DestroyWindow(hwnd);

	/* a frame that covers a window without borders */
	hwnd = create_window(WS_POPUP, 0);
	extend_frame(hwnd, -1, 0, 0, 0);
	InvalidateRect(hwnd, NULL, FALSE);
	check_gdi(__LINE__, hwnd, TRUE);
	extend_frame(hwnd, 0, 0, 0, 0);
	InvalidateRect(hwnd, NULL, FALSE);
	check_gdi(__LINE__, hwnd, FALSE);
	extend_frame(hwnd, 0, 0, WIDTH, HEIGHT);
	InvalidateRect(hwnd, NULL, FALSE);
	check_gdi(__LINE__, hwnd, TRUE);
	/* that is how programs get a shadow */
	extend_frame(hwnd, 1, 1, 1, 1);
	InvalidateRect(hwnd, NULL, FALSE);
	check_gdi(__LINE__, hwnd, FALSE);
	DestroyWindow(hwnd);

	hwnd = create_window(WS_OVERLAPPEDWINDOW, 0);
	enable_alpha(hwnd, TRUE);
	InvalidateRect(hwnd, NULL, FALSE);
	check_gdi(__LINE__, hwnd, TRUE);
	enable_alpha(hwnd, FALSE);
	InvalidateRect(hwnd, NULL, FALSE);
	check_gdi(__LINE__, hwnd, FALSE);
	DestroyWindow(hwnd);
	painter = NULL;
}

/* the last of several layered window attributes counts */
static void test_layered(void)
{
	HWND hwnd;
	BOOL ret;

	painter = paint_gdi;
	hwnd = create_window(WS_POPUP, WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW);
	enable_alpha(hwnd, TRUE);
	ret = SetLayeredWindowAttributes(hwnd, RGB(0, 0, 0), 0, LWA_COLORKEY);
	CHECK(ret, "%lu", GetLastError());
	ret = SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
	CHECK(ret, "%lu", GetLastError());
	InvalidateRect(hwnd, NULL, FALSE);
	check_gdi(__LINE__, hwnd, TRUE);

	SetWindowLongW(hwnd, GWL_EXSTYLE, WS_EX_TOOLWINDOW);
	SetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	InvalidateRect(hwnd, NULL, FALSE);
	check_gdi(__LINE__, hwnd, TRUE);
	DestroyWindow(hwnd);
	painter = NULL;
}

struct d3d11 {
	ID3D11Device *device;
	ID3D11DeviceContext *context;
	IDXGISwapChain *chain;
};

static BOOL create_d3d11(struct d3d11 *d3d, HWND hwnd, DXGI_FORMAT format, DXGI_SWAP_EFFECT effect)
{
	DXGI_SWAP_CHAIN_DESC desc = {{0}};
	HRESULT hr;

	desc.BufferDesc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = 2;
	desc.OutputWindow = hwnd;
	desc.Windowed = TRUE;
	desc.SwapEffect = effect;
	hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &desc,
					   &d3d->chain, &d3d->device, NULL, &d3d->context);
	CHECK(hr == S_OK, "%#lx", hr);
	return SUCCEEDED(hr);
}

static void present_d3d11(struct d3d11 *d3d, struct color color, int count)
{
	ID3D11RenderTargetView *view;
	ID3D11Texture2D *texture;
	HRESULT hr;
	int i;

	for (i = 0; i < count; i++) {
		hr = IDXGISwapChain_GetBuffer(d3d->chain, 0, &IID_ID3D11Texture2D, (void **)&texture);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = ID3D11Device_CreateRenderTargetView(d3d->device, (ID3D11Resource *)texture, NULL, &view);
		CHECK(hr == S_OK, "%#lx", hr);
		ID3D11DeviceContext_ClearRenderTargetView(d3d->context, view, &color.r);
		ID3D11RenderTargetView_Release(view);
		ID3D11Texture2D_Release(texture);
		hr = IDXGISwapChain_Present(d3d->chain, 0, 0);
		CHECK(hr == S_OK, "%#lx", hr);
		pump(20);
	}
}

static void check_d3d11(int line, struct d3d11 *d3d, HWND hwnd, BOOL blend)
{
	present_d3d11(d3d, clear, 4);
	check_color(line, "clear", hwnd, 100, 100, clear, blend);
	present_d3d11(d3d, half, 4);
	check_color(line, "half", hwnd, 100, 100, half, blend);
	present_d3d11(d3d, solid, 4);
	check_color(line, "solid", hwnd, 100, 100, solid, blend);
}

static void destroy_d3d11(struct d3d11 *d3d)
{
	IDXGISwapChain_Release(d3d->chain);
	ID3D11DeviceContext_ClearState(d3d->context);
	ID3D11DeviceContext_Flush(d3d->context);
	ID3D11DeviceContext_Release(d3d->context);
	ID3D11Device_Release(d3d->device);
	pump(20);
}

static void test_d3d11(void)
{
	static const struct {
		DXGI_FORMAT format;
		DXGI_SWAP_EFFECT effect;
		BOOL blend;
	} tests[] = {
		{DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_SWAP_EFFECT_DISCARD, TRUE},
		{DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SWAP_EFFECT_SEQUENTIAL, TRUE},
		{DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_SWAP_EFFECT_DISCARD, FALSE},
		{DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_SWAP_EFFECT_FLIP_DISCARD, FALSE},
	};
	struct d3d11 d3d;
	HWND hwnd;
	int i;

	for (i = 0; i < (int)(sizeof(tests) / sizeof(*tests)); i++) {
		/* transparent from the beginning */
		hwnd = create_window(WS_POPUP, 0);
		enable_alpha(hwnd, TRUE);
		if (create_d3d11(&d3d, hwnd, tests[i].format, tests[i].effect)) {
			check_d3d11(__LINE__, &d3d, hwnd, tests[i].blend);
			enable_alpha(hwnd, FALSE);
			check_d3d11(__LINE__, &d3d, hwnd, FALSE);
			destroy_d3d11(&d3d);
		}
		DestroyWindow(hwnd);
	}
}

/* PowerToys draws its borders once and moves them often */
static void test_once(void)
{
	struct d3d11 d3d;
	HWND hwnd;
	int i;

	hwnd = create_window(WS_POPUP | WS_DISABLED, WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW);
	enable_alpha(hwnd, TRUE);
	SetLayeredWindowAttributes(hwnd, 0, 0, LWA_COLORKEY);
	SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
	if (create_d3d11(&d3d, hwnd, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SWAP_EFFECT_DISCARD)) {
		present_d3d11(&d3d, half, 1);
		for (i = 0; i < 6; i++) {
			SetWindowPos(hwnd, HWND_TOPMOST, 200 + i / 2, 150, WIDTH, HEIGHT, SWP_NOREDRAW | SWP_NOACTIVATE);
			pump(100);
		}
		COLOR("half", hwnd, 100, 100, half, TRUE);
		destroy_d3d11(&d3d);
	}
	DestroyWindow(hwnd);
}

/* scripts for Unity change the window when there is a swap chain already */
static void test_late(void)
{
	struct d3d11 d3d;
	HWND hwnd;

	hwnd = create_window(WS_OVERLAPPEDWINDOW, 0);
	if (create_d3d11(&d3d, hwnd, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_SWAP_EFFECT_DISCARD)) {
		check_d3d11(__LINE__, &d3d, hwnd, FALSE);
		SetWindowLongW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
		SetWindowLongW(hwnd, GWL_EXSTYLE, WS_EX_LAYERED | WS_EX_TRANSPARENT);
		extend_frame(hwnd, -1, 0, 0, 0);
		SetWindowPos(hwnd, HWND_TOPMOST, 200, 150, WIDTH, HEIGHT, SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOACTIVATE);
		pump(50);
		check_d3d11(__LINE__, &d3d, hwnd, TRUE);
		SetWindowPos(hwnd, 0, 210, 160, WIDTH - 20, HEIGHT - 20, SWP_NOZORDER | SWP_NOACTIVATE);
		check_d3d11(__LINE__, &d3d, hwnd, TRUE);
		destroy_d3d11(&d3d);
	}
	DestroyWindow(hwnd);
}

static void check_d3d9(int line, IDirect3DDevice9 *device, HWND hwnd, BOOL blend)
{
	static const struct { const char *name; const struct color *color; D3DCOLOR value; } colors[] = {
		{"clear", &clear, 0}, {"half", &half, 0x80400000}, {"solid", &solid, 0xff008000},
	};
	HRESULT hr;
	int i, j;

	for (i = 0; i < 3; i++) {
		for (j = 0; j < 4; j++) {
			hr = IDirect3DDevice9_Clear(device, 0, NULL, D3DCLEAR_TARGET, colors[i].value, 0, 0);
			CHECK(hr == S_OK, "%#lx", hr);
			hr = IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL);
			CHECK(hr == S_OK, "%#lx", hr);
			pump(20);
		}
		check_color(line, colors[i].name, hwnd, 100, 100, *colors[i].color, blend);
	}
}

static void test_d3d9(void)
{
	D3DPRESENT_PARAMETERS params = {0};
	IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
	IDirect3DDevice9 *device;
	HWND hwnd;
	HRESULT hr;

	CHECK(!!d3d, "no Direct3D 9");
	if (!d3d)
		return;
	hwnd = create_window(WS_POPUP, WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED);
	SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
	extend_frame(hwnd, 0, WIDTH, 0, HEIGHT);

	params.Windowed = TRUE;
	params.SwapEffect = D3DSWAPEFFECT_DISCARD;
	params.hDeviceWindow = hwnd;
	params.BackBufferFormat = D3DFMT_A8R8G8B8;
	params.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
	hr = IDirect3D9_CreateDevice(d3d, 0, D3DDEVTYPE_HAL, hwnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &params, &device);
	CHECK(hr == S_OK, "%#lx", hr);
	if (SUCCEEDED(hr)) {
		check_d3d9(__LINE__, device, hwnd, TRUE);
		params.BackBufferFormat = D3DFMT_X8R8G8B8;
		hr = IDirect3DDevice9_Reset(device, &params);
		CHECK(hr == S_OK, "%#lx", hr);
		check_d3d9(__LINE__, device, hwnd, FALSE);
		params.BackBufferFormat = D3DFMT_A8R8G8B8;
		hr = IDirect3DDevice9_Reset(device, &params);
		CHECK(hr == S_OK, "%#lx", hr);
		check_d3d9(__LINE__, device, hwnd, TRUE);
		extend_frame(hwnd, 0, 0, 0, 0);
		check_d3d9(__LINE__, device, hwnd, FALSE);
		IDirect3DDevice9_Release(device);
	}
	DestroyWindow(hwnd);
	IDirect3D9_Release(d3d);
}

static void check_gl(int line, HDC dc, HWND hwnd, BOOL blend)
{
	const struct color *colors[] = {&clear, &half, &solid};
	int i, j;

	for (i = 0; i < 3; i++) {
		for (j = 0; j < 4; j++) {
			glClearColor(colors[i]->r, colors[i]->g, colors[i]->b, colors[i]->a);
			glClear(GL_COLOR_BUFFER_BIT);
			SwapBuffers(dc);
			pump(20);
		}
		check_color(line, "GL", hwnd, 100, 100, *colors[i], blend);
	}
}

static void test_opengl(void)
{
	PIXELFORMATDESCRIPTOR pfd = {sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
				     PFD_TYPE_RGBA, 32};
	HGLRC context;
	HWND hwnd;
	HDC dc;
	int format, blend;

	pfd.cAlphaBits = 8;
	pfd.cDepthBits = 24;
	for (blend = 1; blend >= 0; blend--) {
		hwnd = create_window(WS_POPUP, 0);
		if (blend)
			enable_alpha(hwnd, TRUE);
		dc = GetDC(hwnd);
		format = ChoosePixelFormat(dc, &pfd);
		CHECK(format > 0, "%lu", GetLastError());
		CHECK(SetPixelFormat(dc, format, &pfd), "%lu", GetLastError());
		DescribePixelFormat(dc, format, sizeof(pfd), &pfd);
		CHECK(pfd.cAlphaBits == 8, "%u", pfd.cAlphaBits);
		context = wglCreateContext(dc);
		CHECK(!!context, "%lu", GetLastError());
		CHECK(wglMakeCurrent(dc, context), "%lu", GetLastError());
		check_gl(__LINE__, dc, hwnd, blend);
		SetWindowPos(hwnd, 0, 210, 160, WIDTH - 20, HEIGHT - 20, SWP_NOZORDER | SWP_NOACTIVATE);
		check_gl(__LINE__, dc, hwnd, blend);
		/* with the context being current */
		enable_alpha(hwnd, !blend);
		check_gl(__LINE__, dc, hwnd, !blend);
		wglMakeCurrent(NULL, NULL);
		wglDeleteContext(context);
		ReleaseDC(hwnd, dc);
		DestroyWindow(hwnd);
	}
}

int main(int argc, char **argv)
{
	WNDCLASSW wc = {0};
	const char *only = argc > 1 ? argv[1] : "";
	HWND back;

	wc.lpfnWndProc = back_proc;
	wc.lpszClassName = L"LSW backdrop";
	RegisterClassW(&wc);
	wc.lpfnWndProc = wndproc;
	wc.lpszClassName = L"LSW transparent";
	RegisterClassW(&wc);

	/* An application window is handled by the window manager on Linux, so that it can't cover others that are. Not
	 * topmost, because window managers show new windows below the active one if they don't get the focus. */
	back = CreateWindowExW(WS_EX_APPWINDOW, L"LSW backdrop", L"LSW backdrop", WS_POPUP | WS_VISIBLE, 150, 100, 440, 360,
			       NULL, NULL, NULL, NULL);
	UpdateWindow(back);
	COLOR("backdrop", back, 200, 100, clear, TRUE);

#define TEST(name) if (!*only || !strcmp(only, #name)) RUN(test_##name)
	TEST(gdi);
	TEST(layered);
	TEST(d3d11);
	TEST(once);
	TEST(late);
	TEST(d3d9);
	TEST(opengl);
	DestroyWindow(back);
	return finish("transparent");
}
