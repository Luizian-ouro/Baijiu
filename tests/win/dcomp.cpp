// SPDX-License-Identifier: LGPL-2.1-or-later
/* DirectComposition: swap chains without a window and surfaces, shown as visuals of one. The pixels are read from
 * the screen, so nothing else may cover the window.
 * This is C++ because the header of mingw-w64 cannot be used from C. */
#include "wintest.h"
#include <d3d11_1.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dcomp.h>
#include <d2d1_1.h>
#include <d2d1helper.h>
#include <winstring.h>
#include <inspectable.h>

/* missing in the headers of mingw-w64 */
#define SURFACE_BEING_RENDERED      ((HRESULT)0x88980801)
#define SURFACE_NOT_BEING_RENDERED  ((HRESULT)0x88980802)

#define RED     RGB(255, 0, 0)
#define GREEN   RGB(0, 255, 0)
#define BLUE    RGB(0, 0, 255)
#define YELLOW  RGB(255, 255, 0)
#define WHITE   RGB(255, 255, 255)
#define BACK    RGB(64, 0, 64)

static HWND window;
static ID3D11Device *d3d;
static ID3D11DeviceContext1 *context;
static IDXGIFactory2 *factory;
static IDCompositionDevice *dcomp;
static IDCompositionTarget *target;

static void pump(void)
{
	MSG msg;

	while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
		DispatchMessageW(&msg);
}

static COLORREF pixel(int x, int y)
{
	POINT pt = { x, y };
	HDC dc = GetDC(NULL);
	COLORREF color;

	ClientToScreen(window, &pt);
	color = GetPixel(dc, pt.x, pt.y);
	ReleaseDC(NULL, dc);
	return color;
}

/* What is presented or committed appears some time later. */
static void expect_at(int line, int x, int y, COLORREF color)
{
	double end = seconds() + 10;
	COLORREF is;

	do {
		pump();
		is = pixel(x, y);
		if (is == color)
			break;
		Sleep(10);
	} while (seconds() < end);
	CHECK(is == color, "line %d: (%d,%d) is %06lx, not %06lx", line, x, y, is, color);
}
#define EXPECT(x, y, color) expect_at(__LINE__, x, y, color)

static void commit(void)
{
	HRESULT hr = dcomp->Commit();

	CHECK(hr == S_OK, "%#lx", hr);
	hr = dcomp->WaitForCommitCompletion();
	CHECK(hr == S_OK, "%#lx", hr);
}

static void fill_desc(DXGI_SWAP_CHAIN_DESC1 *desc, UINT width, UINT height)
{
	memset(desc, 0, sizeof(*desc));
	desc->Width = width;
	desc->Height = height;
	desc->Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc->SampleDesc.Count = 1;
	desc->BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc->BufferCount = 2;
	desc->Scaling = DXGI_SCALING_STRETCH;
	desc->SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
	desc->AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
}

static IDXGISwapChain1 *create_swapchain(IUnknown *device, UINT width, UINT height)
{
	IDXGISwapChain1 *swapchain = NULL;
	DXGI_SWAP_CHAIN_DESC1 desc;
	HRESULT hr;

	fill_desc(&desc, width, height);
	hr = factory->CreateSwapChainForComposition(device, &desc, NULL, &swapchain);
	CHECK(hr == S_OK, "%#lx", hr);
	return swapchain;
}

/* The upper left quarter gets the color, the others white, blue and yellow. */
static void present(IDXGISwapChain1 *swapchain, COLORREF color)
{
	static const float white[4] = { 1, 1, 1, 1 }, blue[4] = { 0, 0, 1, 1 }, yellow[4] = { 1, 1, 0, 1 };
	float first[4] = { GetRValue(color) / 255.0f, GetGValue(color) / 255.0f, GetBValue(color) / 255.0f, 1 };
	ID3D11RenderTargetView *view = NULL;
	ID3D11Texture2D *texture = NULL;
	DXGI_SWAP_CHAIN_DESC1 desc;
	D3D11_RECT rect;
	HRESULT hr;

	swapchain->GetDesc1(&desc);
	hr = swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&texture);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!texture)
		return;
	hr = d3d->CreateRenderTargetView(texture, NULL, &view);
	CHECK(hr == S_OK, "%#lx", hr);
	context->ClearRenderTargetView(view, first);
	SetRect(&rect, desc.Width / 2, 0, desc.Width, desc.Height / 2);
	context->ClearView(view, white, &rect, 1);
	SetRect(&rect, 0, desc.Height / 2, desc.Width / 2, desc.Height);
	context->ClearView(view, blue, &rect, 1);
	SetRect(&rect, desc.Width / 2, desc.Height / 2, desc.Width, desc.Height);
	context->ClearView(view, yellow, &rect, 1);
	view->Release();
	texture->Release();
	hr = swapchain->Present(0, 0);
	CHECK(hr == S_OK, "%#lx", hr);
}

/* A content of this size at this place is shown, with nothing around it. */
static void expect_content_at(int line, int x, int y, int width, int height, COLORREF color)
{
	expect_at(line, x + 1, y + 1, color);
	expect_at(line, x + width / 2 - 2, y + height / 2 - 2, color);
	expect_at(line, x + width / 2 + 1, y + 1, WHITE);
	expect_at(line, x + 1, y + height / 2 + 1, BLUE);
	expect_at(line, x + width - 2, y + height - 2, YELLOW);
	expect_at(line, x - 2, y + height / 2, BACK);
	expect_at(line, x + width + 1, y + height / 2, BACK);
	expect_at(line, x + width / 2, y - 2, BACK);
	expect_at(line, x + width / 2, y + height + 1, BACK);
}
#define EXPECT_CONTENT(x, y, w, h, color) expect_content_at(__LINE__, x, y, w, h, color)

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static void test_devices(void)
{
	IDCompositionTarget *second = NULL;
	ID3D11DeviceContext *immediate = NULL;
	IDXGIDevice *dxgi = NULL;
	BOOL valid = FALSE;
	WNDCLASSW cls = {};
	HWND desktop;
	HRESULT hr;

	cls.lpfnWndProc = window_proc;
	cls.lpszClassName = L"lsw dcomp";
	cls.hbrBackground = CreateSolidBrush(BACK);
	RegisterClassW(&cls);
	window = CreateWindowExW(WS_EX_TOPMOST, L"lsw dcomp", L"lsw dcomp", WS_POPUP | WS_VISIBLE,
				 40, 40, 500, 400, NULL, NULL, NULL, NULL);
	CHECK(window != NULL);
	UpdateWindow(window);

	hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
			       D3D11_SDK_VERSION, &d3d, NULL, &immediate);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!d3d)
		return;
	hr = immediate->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&context);
	CHECK(hr == S_OK, "%#lx", hr);
	immediate->Release();
	hr = CreateDXGIFactory1(__uuidof(IDXGIFactory2), (void **)&factory);
	CHECK(hr == S_OK, "%#lx", hr);

	hr = d3d->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = DCompositionCreateDevice(dxgi, __uuidof(IDCompositionDevice), (void **)&dcomp);
	CHECK(hr == S_OK, "%#lx", hr);
	dxgi->Release();
	if (!dcomp)
		return;
	hr = dcomp->CheckDeviceState(&valid);
	CHECK(hr == S_OK && valid, "%#lx", hr);

	desktop = GetDesktopWindow();
	hr = dcomp->CreateTargetForHwnd(NULL, TRUE, &second);
	CHECK(hr == E_INVALIDARG, "%#lx", hr);
	hr = dcomp->CreateTargetForHwnd(desktop, TRUE, &second);
	CHECK(FAILED(hr), "%#lx", hr);

	/* one above the child windows and one below them */
	hr = dcomp->CreateTargetForHwnd(window, TRUE, &target);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = dcomp->CreateTargetForHwnd(window, TRUE, &second);
	CHECK(hr == (HRESULT)0x88980800, "%#lx", hr);
	hr = dcomp->CreateTargetForHwnd(window, FALSE, &second);
	CHECK(hr == S_OK, "%#lx", hr);
	if (second)
		second->Release();
}

static void test_swapchain(void)
{
	IDXGISwapChain1 *swapchain = NULL;
	DXGI_SWAP_CHAIN_DESC1 desc;
	HWND hwnd = NULL;
	HRESULT hr;

	fill_desc(&desc, 0, 0);
	hr = factory->CreateSwapChainForComposition(d3d, &desc, NULL, &swapchain);
	CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);
	fill_desc(&desc, 64, 64);
	desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
	hr = factory->CreateSwapChainForComposition(d3d, &desc, NULL, &swapchain);
	CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);
	fill_desc(&desc, 64, 64);
	desc.Scaling = DXGI_SCALING_NONE;
	hr = factory->CreateSwapChainForComposition(d3d, &desc, NULL, &swapchain);
	CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);

	swapchain = create_swapchain(d3d, 64, 48);
	if (!swapchain)
		return;
	hr = swapchain->GetDesc1(&desc);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(desc.Width == 64 && desc.Height == 48, "%ux%u", desc.Width, desc.Height);
	hr = swapchain->GetHwnd(&hwnd);
	CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);
	/* not shown anywhere */
	present(swapchain, RED);
	present(swapchain, RED);
	swapchain->Release();
}

static void test_one(void)
{
	D2D_MATRIX_3X2_F matrix = {};
	IDCompositionVisual *visual = NULL;
	IDXGISwapChain1 *swapchain = create_swapchain(d3d, 100, 80);
	D2D_RECT_F clip = { 10, 10, 90, 60 };
	HRESULT hr;

	if (!swapchain)
		return;
	present(swapchain, RED);
	hr = dcomp->CreateVisual(&visual);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = visual->SetContent(swapchain);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = visual->SetOffsetX(20.0f);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = visual->SetOffsetY(30.0f);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = target->SetRoot(visual);
	CHECK(hr == S_OK, "%#lx", hr);

	/* nothing happens before the commit */
	Sleep(200);
	EXPECT(30, 40, BACK);
	commit();
	EXPECT_CONTENT(20, 30, 100, 80, RED);
	/* a frame that is presented later appears without a commit */
	present(swapchain, GREEN);
	EXPECT_CONTENT(20, 30, 100, 80, GREEN);

	/* what was presented before moves along */
	visual->SetOffsetX(200.0f);
	Sleep(100);
	EXPECT_CONTENT(20, 30, 100, 80, GREEN);
	commit();
	EXPECT_CONTENT(200, 30, 100, 80, GREEN);
	EXPECT(30, 40, BACK);

	/* twice as wide, one and a half times as high */
	matrix._11 = 2.0f;
	matrix._22 = 1.5f;
	hr = visual->SetTransform(matrix);
	CHECK(hr == S_OK, "%#lx", hr);
	commit();
	EXPECT_CONTENT(200, 30, 200, 120, GREEN);
	present(swapchain, RED);
	EXPECT_CONTENT(200, 30, 200, 120, RED);

	/* the offset is applied after the transform, the clip is in front of both */
	hr = visual->SetClip(clip);
	CHECK(hr == S_OK, "%#lx", hr);
	commit();
	EXPECT(222, 47, RED);
	EXPECT(217, 47, BACK);
	EXPECT(222, 43, BACK);
	EXPECT(377, 118, YELLOW);
	EXPECT(383, 118, BACK);
	EXPECT(377, 122, BACK);
	hr = visual->SetClip((IDCompositionClip *)NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = visual->SetTransform((IDCompositionTransform *)NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	commit();
	EXPECT_CONTENT(200, 30, 100, 80, RED);

	/* painting the window doesn't change the visual */
	InvalidateRect(window, NULL, TRUE);
	pump();
	Sleep(200);
	EXPECT_CONTENT(200, 30, 100, 80, RED);
	SetWindowPos(window, NULL, 60, 50, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
	EXPECT_CONTENT(200, 30, 100, 80, RED);
	SetWindowPos(window, NULL, 40, 40, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
	EXPECT_CONTENT(200, 30, 100, 80, RED);

	hr = swapchain->ResizeBuffers(0, 160, 120, DXGI_FORMAT_UNKNOWN, 0);
	CHECK(hr == S_OK, "%#lx", hr);
	present(swapchain, GREEN);
	EXPECT_CONTENT(200, 30, 160, 120, GREEN);
	present(swapchain, RED);
	EXPECT_CONTENT(200, 30, 160, 120, RED);

	/* nothing is shown without content, and what is presented meanwhile appears later */
	hr = visual->SetContent(NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	commit();
	EXPECT(210, 40, BACK);
	present(swapchain, GREEN);
	Sleep(200);
	EXPECT(210, 40, BACK);
	hr = visual->SetContent(swapchain);
	CHECK(hr == S_OK, "%#lx", hr);
	commit();
	EXPECT_CONTENT(200, 30, 160, 120, GREEN);

	hr = target->SetRoot(NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	commit();
	EXPECT(210, 40, BACK);
	visual->Release();
	swapchain->Release();
}

static void test_tree(void)
{
	IDCompositionVisual *root = NULL, *visual[3] = {};
	IDXGISwapChain1 *swapchain[3];
	static const COLORREF colors[3] = { RED, GREEN, RGB(0, 255, 255) };
	IDCompositionTranslateTransform *translate = NULL;
	IDCompositionScaleTransform *scale = NULL;
	IDCompositionTransform *group = NULL, *both[2];
	IDCompositionRectangleClip *clip = NULL;
	HRESULT hr;
	int i;

	hr = dcomp->CreateVisual(&root);
	CHECK(hr == S_OK, "%#lx", hr);
	root->SetOffsetX(10.0f);
	root->SetOffsetY(10.0f);
	for (i = 0; i < 3; i++) {
		swapchain[i] = create_swapchain(d3d, 120, 120);
		if (!swapchain[i])
			return;
		dcomp->CreateVisual(&visual[i]);
		visual[i]->SetContent(swapchain[i]);
		visual[i]->SetOffsetX(i * 30.0f);
		visual[i]->SetOffsetY(i * 30.0f);
	}
	/* with no reference: TRUE puts it below all others, FALSE above them */
	hr = root->AddVisual(visual[1], FALSE, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = root->AddVisual(visual[2], FALSE, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = root->AddVisual(visual[0], TRUE, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = root->AddVisual(visual[0], TRUE, NULL);
	CHECK(FAILED(hr), "%#lx", hr);
	hr = visual[0]->AddVisual(root, TRUE, NULL);
	CHECK(FAILED(hr), "%#lx", hr);
	hr = target->SetRoot(root);
	CHECK(hr == S_OK, "%#lx", hr);
	commit();
	for (i = 0; i < 3; i++)
		present(swapchain[i], colors[i]);
	EXPECT(15, 15, colors[0]);
	EXPECT(45, 45, colors[1]);
	EXPECT(75, 75, colors[2]);
	/* also when the lowest one is the last that is drawn */
	present(swapchain[0], BLUE);
	EXPECT(15, 15, BLUE);
	EXPECT(45, 45, colors[1]);
	EXPECT(75, 75, colors[2]);
	present(swapchain[0], colors[0]);
	EXPECT(15, 15, colors[0]);
	EXPECT(45, 45, colors[1]);

	/* move the lowest one to the middle */
	hr = root->RemoveVisual(visual[0]);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = root->RemoveVisual(visual[0]);
	CHECK(FAILED(hr), "%#lx", hr);
	hr = root->AddVisual(visual[0], TRUE, visual[1]);
	CHECK(hr == S_OK, "%#lx", hr);
	commit();
	EXPECT(45, 45, colors[0]);
	EXPECT(165, 15 + 45, BACK);
	EXPECT(135, 45, WHITE);
	EXPECT(75, 75, colors[2]);

	/* a child is in front of the content of its parent, and moves with it */
	hr = root->RemoveAllVisuals();
	CHECK(hr == S_OK, "%#lx", hr);
	hr = root->AddVisual(visual[0], FALSE, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = visual[0]->AddVisual(visual[1], FALSE, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = dcomp->CreateTranslateTransform(&translate);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = dcomp->CreateScaleTransform(&scale);
	CHECK(hr == S_OK, "%#lx", hr);
	translate->SetOffsetX(50.0f);
	scale->SetScaleX(2.0f);
	scale->SetScaleY(2.0f);
	both[0] = translate;
	both[1] = scale;
	hr = dcomp->CreateTransformGroup(both, 2, &group);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = visual[0]->SetTransform(group);
	CHECK(hr == S_OK, "%#lx", hr);
	commit();
	EXPECT(105, 15, BACK);
	EXPECT(115, 15, colors[0]);
	EXPECT(165, 65, colors[0]);
	EXPECT(175, 75, colors[1]);
	EXPECT(405, 305, YELLOW);
	EXPECT(415, 305, BACK);
	/* the third one is not part of the tree any more */
	EXPECT(75, 75, BACK);

	/* a clip applies to the children too; changing a shared object takes effect with the commit */
	hr = dcomp->CreateRectangleClip(&clip);
	CHECK(hr == S_OK, "%#lx", hr);
	clip->SetLeft(120.0f);
	clip->SetTop(0.0f);
	clip->SetRight(190.0f);
	clip->SetBottom(100.0f);
	hr = root->SetClip(clip);
	CHECK(hr == S_OK, "%#lx", hr);
	translate->SetOffsetX(40.0f);
	commit();
	EXPECT(125, 15, BACK);
	EXPECT(135, 15, colors[0]);
	EXPECT(155, 75, colors[1]);
	EXPECT(195, 75, colors[1]);
	EXPECT(205, 75, BACK);
	EXPECT(155, 115, BACK);

	/* everything disappears with the target */
	target->Release();
	EXPECT(155, 75, BACK);
	hr = dcomp->CreateTargetForHwnd(window, TRUE, &target);
	CHECK(hr == S_OK, "%#lx", hr);

	group->Release();
	scale->Release();
	translate->Release();
	clip->Release();
	for (i = 0; i < 3; i++) {
		visual[i]->Release();
		swapchain[i]->Release();
	}
	root->Release();
	commit();
}

/* The contents of one target are in front of the child windows, those of the other one behind them. */
static void test_children(void)
{
	IDCompositionTarget *behind = NULL;
	IDCompositionVisual *visual[2] = {};
	IDXGISwapChain1 *swapchain[2] = {};
	HWND child;
	HRESULT hr;
	int i;

	child = CreateWindowExW(0, L"static", L"", WS_CHILD | WS_VISIBLE | SS_WHITERECT, 50, 50, 100, 100,
				window, NULL, NULL, NULL);
	CHECK(child != NULL);
	EXPECT(60, 60, WHITE);

	hr = dcomp->CreateTargetForHwnd(window, FALSE, &behind);
	CHECK(hr == S_OK, "%#lx", hr);
	for (i = 0; i < 2; i++) {
		swapchain[i] = create_swapchain(d3d, 100, 100);
		if (!swapchain[i])
			return;
		present(swapchain[i], i ? GREEN : RED);
		dcomp->CreateVisual(&visual[i]);
		visual[i]->SetContent(swapchain[i]);
		visual[i]->SetOffsetX(i ? 100.0f : 20.0f);
		visual[i]->SetOffsetY(i ? 100.0f : 20.0f);
	}
	behind->SetRoot(visual[0]);
	commit();
	EXPECT(30, 30, RED);
	EXPECT(60, 60, WHITE);
	target->SetRoot(visual[1]);
	commit();
	EXPECT(30, 30, RED);
	EXPECT(60, 60, WHITE);
	EXPECT(110, 110, GREEN);
	EXPECT(170, 110, WHITE);

	InvalidateRect(child, NULL, TRUE);
	pump();
	Sleep(200);
	EXPECT(60, 60, WHITE);
	EXPECT(110, 110, GREEN);
	present(swapchain[0], BLUE);
	EXPECT(30, 30, BLUE);
	EXPECT(60, 60, WHITE);
	EXPECT(110, 110, GREEN);

	DestroyWindow(child);
	EXPECT(60, 60, BLUE);
	EXPECT(110, 110, GREEN);
	EXPECT(145, 60, BACK);

	behind->Release();
	EXPECT(30, 30, BACK);
	EXPECT(110, 110, GREEN);
	target->SetRoot(NULL);
	commit();
	EXPECT(110, 110, BACK);
	for (i = 0; i < 2; i++) {
		visual[i]->Release();
		swapchain[i]->Release();
	}
}

/* the same swap chains for Direct3D 12 */
/* Fill a rectangle of a surface that belongs to a Direct3D device. */
static void fill_surface(IDCompositionSurface *surface, const RECT *rect, COLORREF color)
{
	float value[4] = { GetRValue(color) / 255.0f, GetGValue(color) / 255.0f, GetBValue(color) / 255.0f, 1 };
	ID3D11RenderTargetView *view = NULL;
	ID3D11Texture2D *texture = NULL;
	D3D11_TEXTURE2D_DESC desc;
	POINT offset = { -1, -1 };
	RECT area = *rect;
	HRESULT hr;

	hr = surface->BeginDraw(rect, __uuidof(ID3D11Texture2D), (void **)&texture, &offset);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!texture)
		return;
	texture->GetDesc(&desc);
	OffsetRect(&area, offset.x - rect->left, offset.y - rect->top);
	CHECK(area.left >= 0 && area.top >= 0 && area.right <= (int)desc.Width && area.bottom <= (int)desc.Height,
	      "(%ld,%ld) in %ux%u", offset.x, offset.y, desc.Width, desc.Height);
	hr = d3d->CreateRenderTargetView(texture, NULL, &view);
	CHECK(hr == S_OK, "%#lx", hr);
	context->ClearView(view, value, &area, 1);
	view->Release();
	texture->Release();
	hr = surface->EndDraw();
	CHECK(hr == S_OK, "%#lx", hr);
}

static void test_surface(void)
{
	static const RECT all = { 0, 0, 100, 80 }, part = { 20, 10, 60, 50 }, outside = { 50, 50, 101, 60 };
	IDCompositionVirtualSurface *virt = NULL;
	IDCompositionSurface *surface = NULL;
	IDCompositionVisual *visual = NULL;
	ID3D11Texture2D *texture = NULL;
	POINT offset;
	RECT rect;
	HRESULT hr;

	hr = dcomp->CreateSurface(100, 80, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &surface);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!surface)
		return;
	CHECK(dcomp->CreateVisual(&visual) == S_OK);
	hr = visual->SetContent(surface);
	CHECK(hr == S_OK, "%#lx", hr);
	visual->SetOffsetX(20.0f);
	visual->SetOffsetY(30.0f);
	target->SetRoot(visual);
	commit();

	/* what is drawn appears with the next commit */
	fill_surface(surface, &all, RED);
	Sleep(200);
	EXPECT(30, 40, BACK);
	commit();
	EXPECT(21, 31, RED);
	EXPECT(118, 108, RED);
	EXPECT(18, 40, BACK);
	EXPECT(121, 40, BACK);
	EXPECT(60, 111, BACK);

	/* the rest of the contents remains */
	fill_surface(surface, &part, GREEN);
	commit();
	EXPECT(41, 41, GREEN);
	EXPECT(78, 78, GREEN);
	EXPECT(38, 41, RED);
	EXPECT(81, 78, RED);
	EXPECT(41, 38, RED);
	EXPECT(78, 81, RED);

	hr = surface->EndDraw();
	CHECK(hr == SURFACE_NOT_BEING_RENDERED, "%#lx", hr);
	hr = surface->BeginDraw(&outside, __uuidof(ID3D11Texture2D), (void **)&texture, &offset);
	CHECK(hr == E_INVALIDARG && !texture, "%#lx", hr);
	hr = surface->BeginDraw(NULL, __uuidof(ID3D11Texture2D), (void **)&texture, &offset);
	CHECK(hr == S_OK && texture, "%#lx", hr);
	if (texture)
		texture->Release();
	texture = NULL;
	hr = surface->BeginDraw(NULL, __uuidof(ID3D11Texture2D), (void **)&texture, &offset);
	CHECK(hr == SURFACE_BEING_RENDERED && !texture, "%#lx", hr);
	hr = surface->SuspendDraw();
	CHECK(hr == S_OK, "%#lx", hr);
	hr = surface->ResumeDraw();
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(surface->EndDraw() == S_OK);

	/* a virtual surface can be larger than any texture */
	hr = dcomp->CreateVirtualSurface(100000, 50000, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_IGNORE, &virt);
	CHECK(hr == S_OK, "%#lx", hr);
	if (virt) {
		SetRect(&rect, 0, 0, 150, 120);
		fill_surface(virt, &rect, BLUE);
		SetRect(&rect, 100, 80, 150, 120);
		fill_surface(virt, &rect, YELLOW);
		CHECK(visual->SetContent(virt) == S_OK);
		commit();
		EXPECT(21, 31, BLUE);
		EXPECT(118, 108, BLUE);
		EXPECT(121, 111, YELLOW);
		EXPECT(168, 148, YELLOW);
		hr = virt->Resize(110, 100);
		CHECK(hr == S_OK, "%#lx", hr);
		commit();
		EXPECT(131, 111, BACK);
		EXPECT(121, 111, YELLOW);
		EXPECT(21, 31, BLUE);
		virt->Release();
	}

	target->SetRoot(NULL);
	commit();
	EXPECT(30, 40, BACK);
	visual->Release();
	surface->Release();
}

static DWORD texel(ID3D11Texture2D *texture, UINT subresource, UINT x, UINT y)
{
	D3D11_MAPPED_SUBRESOURCE map;
	ID3D11Texture2D *staging;
	D3D11_TEXTURE2D_DESC desc;
	DWORD ret = 0;

	texture->GetDesc(&desc);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	CHECK(d3d->CreateTexture2D(&desc, NULL, &staging) == S_OK);
	context->CopyResource(staging, texture);
	if (context->Map(staging, subresource, D3D11_MAP_READ, 0, &map) == S_OK) {
		ret = *(DWORD *)((BYTE *)map.pData + y * map.RowPitch + x * 4);
		context->Unmap(staging, subresource);
	}
	staging->Release();
	return ret;
}

/* Direct2D bitmaps that are one level or one element of a texture */
static void test_subresources(void)
{
	D3D11_TEXTURE2D_DESC desc = { 64, 64, 2, 3, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
				      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE };
	ID2D1DeviceContext *draw = NULL;
	ID2D1SolidColorBrush *brush;
	ID2D1Factory1 *d2d_factory;
	IDXGIResource1 *resource;
	ID3D11Texture2D *texture;
	ID2D1Bitmap1 *bitmap;
	ID2D1Device *d2d;
	IDXGIDevice *dxgi;
	HRESULT hr;

	d3d->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi);
	CHECK(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL,
				(void **)&d2d_factory) == S_OK);
	CHECK(d2d_factory->CreateDevice(dxgi, &d2d) == S_OK);
	CHECK(d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &draw) == S_OK);
	CHECK(draw->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Blue), &brush) == S_OK);
	CHECK(d3d->CreateTexture2D(&desc, NULL, &texture) == S_OK);
	texture->QueryInterface(__uuidof(IDXGIResource1), (void **)&resource);
	for (UINT i = 0; i < 6; i++) {
		static const D2D1::ColorF::Enum colors[] = {
			D2D1::ColorF::Red, D2D1::ColorF::Lime, D2D1::ColorF::White,
			D2D1::ColorF::Yellow, D2D1::ColorF::Fuchsia, D2D1::ColorF::Aqua };
		IDXGISurface2 *surface = NULL;
		UINT size = 64 >> i % 2;

		hr = resource->CreateSubresourceSurface(i, &surface);
		CHECK(hr == S_OK, "%#lx", hr);
		if (!surface)
			continue;
		hr = draw->CreateBitmapFromDxgiSurface(surface, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &bitmap);
		CHECK(hr == S_OK, "%#lx", hr);
		if (hr == S_OK) {
			CHECK(bitmap->GetPixelSize().width == size, "%u", bitmap->GetPixelSize().width);
			draw->SetTarget(bitmap);
			draw->BeginDraw();
			draw->Clear(D2D1::ColorF(colors[i]));
			draw->FillRectangle(D2D1::RectF(0, 0, 8, 8), brush);
			/* without the end of the drawing */
			hr = draw->Flush();
			CHECK(hr == S_OK, "%#lx", hr);
			CHECK(texel(texture, i, 0, 0) == 0xff0000ff, "%u: %#lx", i, texel(texture, i, 0, 0));
			CHECK(texel(texture, i, size - 1, 9) == (0xff000000 | colors[i]), "%u: %#lx", i,
			      texel(texture, i, size - 1, 9));
			CHECK(draw->EndDraw() == S_OK);
			draw->SetTarget(NULL);
			bitmap->Release();
		}
		surface->Release();
	}
	resource->Release();
	texture->Release();
	brush->Release();
	draw->Release();
	d2d->Release();
	d2d_factory->Release();
	dxgi->Release();
}

/* a device of Windows 8.1, whose surfaces are drawn with Direct2D */
static void test_d2d_surface(void)
{
	IDCompositionDesktopDevice *device = NULL;
	IDCompositionSurface *surface = NULL;
	IDCompositionTarget *second = NULL;
	IDCompositionVisual2 *visual = NULL;
	ID2D1DeviceContext *draw = NULL;
	ID2D1SolidColorBrush *brush = NULL;
	ID2D1Factory1 *d2d_factory = NULL;
	ID2D1Device *d2d = NULL;
	IDXGIDevice *dxgi = NULL;
	RECT part = { 50, 0, 100, 80 };
	POINT offset;
	HRESULT hr;
	HWND child;

	d3d->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi);
	hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&d2d_factory);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = d2d_factory->CreateDevice(dxgi, &d2d);
	CHECK(hr == S_OK, "%#lx", hr);
	d2d_factory->Release();
	dxgi->Release();
	hr = DCompositionCreateDevice2(d2d, __uuidof(IDCompositionDesktopDevice), (void **)&device);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!device)
		return;
	child = CreateWindowExW(0, L"lsw dcomp", NULL, WS_CHILD | WS_VISIBLE, 200, 100, 200, 200, window, NULL, NULL, NULL);
	hr = device->CreateTargetForHwnd(child, TRUE, &second);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = device->CreateVisual(&visual);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = device->CreateSurface(100, 80, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &surface);
	CHECK(hr == S_OK, "%#lx", hr);
	if (surface && visual && second) {
		hr = surface->BeginDraw(NULL, __uuidof(ID2D1DeviceContext), (void **)&draw, &offset);
		CHECK(hr == S_OK, "%#lx", hr);
		draw->SetTransform(D2D1::Matrix3x2F::Translation(offset.x, offset.y));
		draw->Clear(D2D1::ColorF(D2D1::ColorF::Red));
		CHECK(surface->EndDraw() == S_OK);
		draw->Release();

		hr = surface->BeginDraw(&part, __uuidof(ID2D1DeviceContext), (void **)&draw, &offset);
		CHECK(hr == S_OK, "%#lx", hr);
		draw->SetTransform(D2D1::Matrix3x2F::Translation(offset.x, offset.y));
		CHECK(draw->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Blue), &brush) == S_OK);
		draw->FillRectangle(D2D1::RectF(0, 0, 50, 80), brush);
		brush->Release();
		CHECK(surface->EndDraw() == S_OK);
		draw->Release();

		CHECK(visual->SetContent(surface) == S_OK);
		CHECK(second->SetRoot(visual) == S_OK);
		CHECK(device->Commit() == S_OK);
		EXPECT(202, 102, RED);
		EXPECT(248, 178, RED);
		EXPECT(251, 102, BLUE);
		EXPECT(298, 178, BLUE);
		EXPECT(301, 178, BACK);
	}
	if (surface)
		surface->Release();
	if (visual)
		visual->Release();
	if (second)
		second->Release();
	device->Release();
	d2d->Release();
	DestroyWindow(child);
}

static void test_d3d12(void)
{
	typedef HRESULT (WINAPI *create_t)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
	create_t create = (create_t)(void *)GetProcAddress(LoadLibraryW(L"d3d12.dll"), "D3D12CreateDevice");
	static const float clear[4] = { 0, 1, 0, 1 };
	D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	D3D12_CPU_DESCRIPTOR_HANDLE handle;
	D3D12_RESOURCE_BARRIER barrier = {};
	ID3D12GraphicsCommandList *list = NULL;
	ID3D12CommandAllocator *allocator = NULL;
	IDCompositionVisual *visual = NULL;
	ID3D12DescriptorHeap *heap = NULL;
	IDXGISwapChain1 *swapchain = NULL;
	ID3D12CommandQueue *queue = NULL;
	ID3D12Resource *buffer = NULL;
	ID3D12Device *device = NULL;
	ID3D12Fence *fence = NULL;
	HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
	HRESULT hr;

	CHECK(create != NULL);
	hr = create ? create(NULL, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&device) : E_FAIL;
	CHECK(hr == S_OK, "%#lx", hr);
	if (!device)
		return;
	hr = device->CreateCommandQueue(&queue_desc, __uuidof(ID3D12CommandQueue), (void **)&queue);
	CHECK(hr == S_OK, "%#lx", hr);
	swapchain = create_swapchain(queue, 90, 70);
	if (!swapchain)
		return;

	heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heap_desc.NumDescriptors = 1;
	device->CreateDescriptorHeap(&heap_desc, __uuidof(ID3D12DescriptorHeap), (void **)&heap);
	handle = heap->GetCPUDescriptorHandleForHeapStart();
	device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
				       (void **)&allocator);
	device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
				  __uuidof(ID3D12GraphicsCommandList), (void **)&list);
	device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence);
	hr = swapchain->GetBuffer(0, __uuidof(ID3D12Resource), (void **)&buffer);
	CHECK(hr == S_OK, "%#lx", hr);
	device->CreateRenderTargetView(buffer, NULL, handle);
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = buffer;
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
	list->ResourceBarrier(1, &barrier);
	list->ClearRenderTargetView(handle, clear, 0, NULL);
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
	list->ResourceBarrier(1, &barrier);
	hr = list->Close();
	CHECK(hr == S_OK, "%#lx", hr);

	dcomp->CreateVisual(&visual);
	visual->SetContent(swapchain);
	visual->SetOffsetX(33.0f);
	visual->SetOffsetY(44.0f);
	target->SetRoot(visual);
	commit();

	queue->ExecuteCommandLists(1, (ID3D12CommandList **)&list);
	hr = swapchain->Present(0, 0);
	CHECK(hr == S_OK, "%#lx", hr);
	queue->Signal(fence, 1);
	fence->SetEventOnCompletion(1, event);
	CHECK(WaitForSingleObject(event, 60000) == WAIT_OBJECT_0);
	EXPECT(34, 45, GREEN);
	EXPECT(31, 45, BACK);
	EXPECT(34, 42, BACK);
	EXPECT(121, 112, GREEN);
	EXPECT(124, 112, BACK);
	EXPECT(121, 115, BACK);

	target->SetRoot(NULL);
	commit();
	EXPECT(34, 45, BACK);
	visual->Release();
	buffer->Release();
	swapchain->Release();
	list->Release();
	allocator->Release();
	heap->Release();
	fence->Release();
	queue->Release();
	device->Release();
}

/* The system's compositor shows visuals of a single colour. Content with premultiplied alpha is mixed with
 * the colour below it, also with that of a window below its own. */

/* only as much of the interfaces as is needed, the header of mingw-w64 can't be used from C++ */
#define SLOT(name) virtual HRESULT STDMETHODCALLTYPE name(void) = 0;
#define GET(name, type) virtual HRESULT STDMETHODCALLTYPE get_##name(type *value) = 0;
#define PROP(name, type) GET(name, type) virtual HRESULT STDMETHODCALLTYPE put_##name(type value) = 0;

struct Vec2 { float X, Y; };
struct Vec3 { float X, Y, Z; };
struct Vec4 { float X, Y, Z, W; };
struct Matrix { float m[4][4]; };
struct Argb { BYTE A, R, G, B; };

struct ICompositionBrush : public IInspectable {
};

struct ICompositionColorBrush : public IInspectable {
	PROP(Color, Argb)
};

struct ISpriteVisual : public IInspectable {
	PROP(Brush, ICompositionBrush *)
};

struct IVisual : public IInspectable {
	PROP(AnchorPoint, Vec2)
	PROP(BackfaceVisibility, int)
	PROP(BorderMode, int)
	PROP(CenterPoint, Vec3)
	PROP(Clip, IInspectable *)
	PROP(CompositeMode, int)
	PROP(IsVisible, boolean)
	PROP(Offset, Vec3)
	PROP(Opacity, float)
	PROP(Orientation, Vec4)
	GET(Parent, IInspectable *)
	PROP(RotationAngle, float)
	PROP(RotationAngleInDegrees, float)
	PROP(RotationAxis, Vec3)
	PROP(Scale, Vec3)
	PROP(Size, Vec2)
	PROP(TransformMatrix, Matrix)
};

struct IVisualRelative : public IInspectable {
	PROP(ParentForTransform, IVisual *)
	PROP(RelativeOffsetAdjustment, Vec3)
	PROP(RelativeSizeAdjustment, Vec2)
};

struct IVisualCollection : public IInspectable {
	GET(Count, INT32)
	virtual HRESULT STDMETHODCALLTYPE InsertAbove(IVisual *child, IVisual *sibling) = 0;
	virtual HRESULT STDMETHODCALLTYPE InsertAtBottom(IVisual *child) = 0;
	virtual HRESULT STDMETHODCALLTYPE InsertAtTop(IVisual *child) = 0;
	virtual HRESULT STDMETHODCALLTYPE InsertBelow(IVisual *child, IVisual *sibling) = 0;
	virtual HRESULT STDMETHODCALLTYPE Remove(IVisual *child) = 0;
	virtual HRESULT STDMETHODCALLTYPE RemoveAll(void) = 0;
};

struct IContainerVisual : public IInspectable {
	GET(Children, IVisualCollection *)
};

struct ICompositionTarget : public IInspectable {
	PROP(Root, IVisual *)
};

struct ICompositor : public IInspectable {
	SLOT(CreateColorKeyFrameAnimation)
	SLOT(CreateColorBrush)
	virtual HRESULT STDMETHODCALLTYPE CreateColorBrushWithColor(Argb color, ICompositionColorBrush **brush) = 0;
	SLOT(CreateContainerVisual)
	SLOT(CreateCubicBezierEasingFunction)
	SLOT(CreateEffectFactory)
	SLOT(CreateEffectFactoryWithProperties)
	SLOT(CreateExpressionAnimation)
	SLOT(CreateExpressionAnimationWithExpression)
	SLOT(CreateInsetClip)
	SLOT(CreateInsetClipWithInsets)
	SLOT(CreateLinearEasingFunction)
	SLOT(CreatePropertySet)
	SLOT(CreateQuaternionKeyFrameAnimation)
	SLOT(CreateScalarKeyFrameAnimation)
	SLOT(CreateScopedBatch)
	virtual HRESULT STDMETHODCALLTYPE CreateSpriteVisual(ISpriteVisual **visual) = 0;
	virtual HRESULT STDMETHODCALLTYPE CreateSurfaceBrush(struct ICompositionSurfaceBrush **brush) = 0;
	virtual HRESULT STDMETHODCALLTYPE CreateSurfaceBrushWithSurface(IInspectable *surface,
									struct ICompositionSurfaceBrush **brush) = 0;
};

struct ICompositionSurfaceBrush : public IInspectable {
	PROP(BitmapInterpolationMode, int)
	PROP(HorizontalAlignmentRatio, float)
	PROP(Stretch, int)
	PROP(Surface, IInspectable *)
	PROP(VerticalAlignmentRatio, float)
};

struct ICompositionSurfaceBrush2 : public IInspectable {
	PROP(AnchorPoint, Vec2)
	PROP(CenterPoint, Vec2)
	PROP(Offset, Vec2)
	PROP(RotationAngle, float)
	PROP(RotationAngleInDegrees, float)
	PROP(Scale, Vec2)
};

struct IInsetClip : public IInspectable {
	PROP(BottomInset, float)
	PROP(LeftInset, float)
	PROP(RightInset, float)
	PROP(TopInset, float)
};

struct ICompositionGraphicsDevice2 : public IInspectable {
	virtual HRESULT STDMETHODCALLTYPE CreateDrawingSurface2(SIZE size, int format, int alpha, IInspectable **surface) = 0;
	virtual HRESULT STDMETHODCALLTYPE CreateVirtualDrawingSurface(SIZE size, int format, int alpha,
								      IInspectable **surface) = 0;
};

struct ICompositionDrawingSurface : public IInspectable {
	GET(AlphaMode, int)
	GET(PixelFormat, int)
	GET(Size, Vec2)
};

struct ICompositorInterop : public IUnknown {
	virtual HRESULT STDMETHODCALLTYPE CreateCompositionSurfaceForHandle(HANDLE handle, IInspectable **surface) = 0;
	virtual HRESULT STDMETHODCALLTYPE CreateCompositionSurfaceForSwapChain(IUnknown *swapchain, IInspectable **surface) = 0;
	virtual HRESULT STDMETHODCALLTYPE CreateGraphicsDevice(IUnknown *device, IInspectable **result) = 0;
};

struct IGraphicsDeviceInterop : public IUnknown {
	virtual HRESULT STDMETHODCALLTYPE GetRenderingDevice(IUnknown **device) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetRenderingDevice(IUnknown *device) = 0;
};

struct IDrawingSurfaceInterop : public IUnknown {
	virtual HRESULT STDMETHODCALLTYPE BeginDraw(const RECT *rect, REFIID iid, void **object, POINT *offset) = 0;
	virtual HRESULT STDMETHODCALLTYPE EndDraw(void) = 0;
	virtual HRESULT STDMETHODCALLTYPE Resize(SIZE size) = 0;
	virtual HRESULT STDMETHODCALLTYPE Scroll(const RECT *scroll, const RECT *clip, int x, int y) = 0;
	virtual HRESULT STDMETHODCALLTYPE ResumeDraw(void) = 0;
	virtual HRESULT STDMETHODCALLTYPE SuspendDraw(void) = 0;
};

struct IHandler : public IUnknown {
	virtual HRESULT STDMETHODCALLTYPE Invoke(IInspectable *sender, IInspectable *args) = 0;
};

struct IAction : public IInspectable {
	SLOT(put_Completed)
	SLOT(get_Completed)
	virtual HRESULT STDMETHODCALLTYPE GetResults(void) = 0;
};

struct IAsyncInfoSlots : public IInspectable {
	GET(Id, UINT32)
	GET(Status, int)
};

struct ICompositorController : public IInspectable {
	GET(Compositor, ICompositor *)
	virtual HRESULT STDMETHODCALLTYPE Commit(void) = 0;
	virtual HRESULT STDMETHODCALLTYPE EnsurePreviousCommitCompletedAsync(IAction **action) = 0;
	virtual HRESULT STDMETHODCALLTYPE add_CommitNeeded(IHandler *handler, INT64 *token) = 0;
	virtual HRESULT STDMETHODCALLTYPE remove_CommitNeeded(INT64 token) = 0;
};

static const GUID iid_sprite = {0x08e05581, 0x1ad1, 0x4f97, {0x97, 0x57, 0x40, 0x2d, 0x76, 0xe4, 0x23, 0x3b}};
static const GUID iid_composition_surface = {0x1527540d, 0x42c7, 0x47a6, {0xa4, 0x08, 0x66, 0x8f, 0x79, 0xa9, 0x0d, 0xfb}};
static const GUID iid_clip = {0x1ccd2a52, 0xcfc7, 0x4ace, {0x99, 0x83, 0x14, 0x6b, 0xb8, 0xeb, 0x6a, 0x3c}};
static const GUID iid_surface_brush2 = {0xd27174d5, 0x64f5, 0x4692, {0x9d, 0xc7, 0x71, 0xb6, 0x1d, 0x7e, 0x58, 0x80}};
static const GUID iid_graphics_device2 = {0x0fb8bdf6, 0xc0f0, 0x4bcc, {0x9f, 0xb8, 0x08, 0x49, 0x82, 0x49, 0x0d, 0x7d}};
static const GUID iid_drawing_surface = {0xa166c300, 0xfad0, 0x4d11, {0x9e, 0x67, 0xe4, 0x33, 0x16, 0x2f, 0xf4, 0x9e}};
static const GUID iid_compositor_interop = {0x25297d5c, 0x3ad4, 0x4c9c, {0xb5, 0xcf, 0xe3, 0x6a, 0x38, 0x51, 0x23, 0x30}};
static const GUID iid_device_interop = {0xa116ff71, 0xf8bf, 0x4c8a, {0x9c, 0x98, 0x70, 0x77, 0x9a, 0x32, 0xa9, 0xc8}};
static const GUID iid_surface_interop = {0xfd04e6e3, 0xfe0c, 0x4c3c, {0xab, 0x19, 0xa0, 0x76, 0x01, 0xa5, 0x76, 0xee}};
static const GUID iid_controller = {0x2d75f35a, 0x70a7, 0x4395, {0xba, 0x2d, 0xce, 0xf0, 0xb1, 0x83, 0x99, 0xf9}};
static const GUID iid_async_info = {0x00000036, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

static const GUID iid_compositor = {0xb403ca50, 0x7f8c, 0x4e83, {0x98, 0x5f, 0xcc, 0x45, 0x06, 0x00, 0x36, 0xd8}};
static const GUID iid_desktop = {0x29e691fa, 0x4567, 0x4dca, {0xb3, 0x19, 0xd0, 0xf2, 0x07, 0xeb, 0x68, 0x07}};
static const GUID iid_window_target = {0x35dbf59e, 0xe3f9, 0x45b0, {0x81, 0xe7, 0xfe, 0x75, 0xf4, 0x14, 0x5d, 0xc9}};
static const GUID iid_target = {0xa1bea8ba, 0xd726, 0x4663, {0x81, 0x29, 0x6b, 0x5e, 0x79, 0x27, 0xff, 0xa6}};
static const GUID iid_visual = {0x117e202d, 0xa859, 0x4c89, {0x87, 0x3b, 0xc2, 0xaa, 0x56, 0x67, 0x88, 0xe3}};
static const GUID iid_visual2 = {0x3052b611, 0x56c3, 0x4c3e, {0x8b, 0xf3, 0xf6, 0xe1, 0xad, 0x47, 0x3f, 0x06}};
static const GUID iid_container = {0x02f6bc74, 0xed20, 0x4773, {0xaf, 0xe6, 0xd4, 0x9b, 0x4a, 0x93, 0xdb, 0x32}};
static const GUID iid_brush = {0xab0d7608, 0x30c0, 0x40e9, {0xb5, 0x68, 0xb6, 0x0a, 0x6b, 0xd1, 0xfb, 0x46}};

struct ICompositorDesktop : public IUnknown {
	virtual HRESULT STDMETHODCALLTYPE CreateDesktopWindowTarget(HWND hwnd, BOOL topmost, IInspectable **target) = 0;
	virtual HRESULT STDMETHODCALLTYPE EnsureOnThread(DWORD thread) = 0;
};

struct IWindowTargetInterop : public IUnknown {
	virtual HRESULT STDMETHODCALLTYPE get_Hwnd(HWND *hwnd) = 0;
};

/* an object of a class of the compositor */
static IInspectable *activate_object(const WCHAR *name)
{
	struct { DWORD size; int thread, apartment; } options = { sizeof(options), 2, 2 };
	HRESULT (WINAPI *create_queue)(decltype(options), IUnknown **);
	HRESULT (WINAPI *activate)(HSTRING, IInspectable **);
	HRESULT (WINAPI *create_string)(const WCHAR *, UINT32, HSTRING *);
	HMODULE combase = LoadLibraryW(L"combase.dll");
	static IUnknown *queue;
	IInspectable *object = NULL;
	HSTRING str = NULL;
	HRESULT hr;

	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	/* threads with a compositor need such a queue */
	create_queue = (decltype(create_queue))GetProcAddress(LoadLibraryW(L"coremessaging.dll"),
							      "CreateDispatcherQueueController");
	if (create_queue && !queue)
		create_queue(options, &queue);
	activate = (decltype(activate))GetProcAddress(combase, "RoActivateInstance");
	create_string = (decltype(create_string))GetProcAddress(combase, "WindowsCreateString");
	create_string(name, lstrlenW(name), &str);
	hr = activate(str, &object);
	CHECK(hr == S_OK, "%#lx", hr);
	return object;
}

static ICompositor *create_compositor(void)
{
	IInspectable *object = activate_object(L"Windows.UI.Composition.Compositor");
	ICompositor *compositor = NULL;
	HRESULT hr;

	if (!object)
		return NULL;
	hr = object->QueryInterface(iid_compositor, (void **)&compositor);
	CHECK(hr == S_OK, "%#lx", hr);
	object->Release();
	return compositor;
}

/* a visual of one colour */
static IVisual *add_sprite(ICompositor *compositor, IVisual *parent, COLORREF color, BYTE alpha,
			   float x, float y, float width, float height, ICompositionColorBrush **ret)
{
	Argb value = { alpha, GetRValue(color), GetGValue(color), GetBValue(color) };
	ICompositionColorBrush *colors = NULL;
	IVisualCollection *children = NULL;
	IContainerVisual *container = NULL;
	ICompositionBrush *brush = NULL;
	Vec3 offset = { x, y, 0 };
	Vec2 size = { width, height };
	ISpriteVisual *sprite = NULL;
	IVisual *visual = NULL;
	HRESULT hr;

	hr = compositor->CreateColorBrushWithColor(value, &colors);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = compositor->CreateSpriteVisual(&sprite);
	CHECK(hr == S_OK, "%#lx", hr);
	colors->QueryInterface(iid_brush, (void **)&brush);
	hr = sprite->put_Brush(brush);
	CHECK(hr == S_OK, "%#lx", hr);
	brush->Release();
	if (ret)
		*ret = colors;
	else
		colors->Release();
	sprite->QueryInterface(iid_visual, (void **)&visual);
	sprite->Release();
	hr = visual->put_Offset(offset);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = visual->put_Size(size);
	CHECK(hr == S_OK, "%#lx", hr);
	if (parent) {
		parent->QueryInterface(iid_container, (void **)&container);
		hr = container->get_Children(&children);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = children->InsertAtTop(visual);
		CHECK(hr == S_OK, "%#lx", hr);
		children->Release();
		container->Release();
	}
	return visual;
}

/* what is translucent has a third of black */
static void present_shade(IDXGISwapChain1 *swapchain)
{
	const float shade[4] = { 0, 0, 0, 85 / 255.0f };
	ID3D11RenderTargetView *view = NULL;
	ID3D11Texture2D *texture = NULL;
	HRESULT hr;

	swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&texture);
	d3d->CreateRenderTargetView(texture, NULL, &view);
	context->ClearRenderTargetView(view, shade);
	view->Release();
	texture->Release();
	hr = swapchain->Present(0, 0);
	CHECK(hr == S_OK, "%#lx", hr);
}

static void test_compositor(void)
{
	IVisual *root, *inner, *half, *got = NULL;
	ICompositionTarget *window_target = NULL;
	IDCompositionTarget *upper_target = NULL;
	IWindowTargetInterop *interop = NULL;
	ICompositionColorBrush *brush = NULL;
	IDCompositionVisual *shade = NULL;
	ICompositorDesktop *desktop = NULL;
	IVisualRelative *relative = NULL;
	IDXGISwapChain1 *swapchain;
	IInspectable *object = NULL;
	Vec2 anchor = { 0.5f, 0.5f }, ratio = { 0.5f, 1.0f }, zero = { 0, 0 };
	Argb blue = { 255, 0, 0, 255 };
	ICompositor *compositor;
	HWND lower, upper, hwnd;
	Vec3 scale = { 2, 1, 1 };
	HRESULT hr;

	if (!(compositor = create_compositor()))
		return;
	lower = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"lsw dcomp", NULL, WS_CHILD | WS_VISIBLE,
				20, 20, 200, 150, window, NULL, NULL, NULL);
	upper = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"lsw dcomp", NULL, WS_CHILD | WS_VISIBLE,
				120, 40, 60, 50, window, NULL, NULL, NULL);
	SetWindowPos(upper, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);

	hr = compositor->QueryInterface(iid_desktop, (void **)&desktop);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = desktop->CreateDesktopWindowTarget(lower, FALSE, &object);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = object->QueryInterface(iid_target, (void **)&window_target);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = object->QueryInterface(iid_window_target, (void **)&interop);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = interop->get_Hwnd(&hwnd);
	CHECK(hr == S_OK && hwnd == lower, "%#lx", hr);
	interop->Release();
	object->Release();

	/* there is no commit, everything appears soon */
	root = add_sprite(compositor, NULL, GREEN, 255, 0, 0, 200, 150, &brush);
	inner = add_sprite(compositor, root, RED, 255, 10, 10, 40, 40, NULL);
	hr = window_target->put_Root(root);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = window_target->get_Root(&got);
	CHECK(hr == S_OK && got == root, "%#lx", hr);
	got->Release();
	EXPECT(25, 25, GREEN);
	EXPECT(215, 165, GREEN);
	EXPECT(225, 165, BACK);
	EXPECT(31, 31, RED);
	EXPECT(68, 68, RED);
	EXPECT(72, 72, GREEN);

	/* properties of the visual */
	inner->put_AnchorPoint(anchor);
	EXPECT(48, 48, RED);
	EXPECT(52, 52, GREEN);
	EXPECT(21, 21, RED);
	inner->put_AnchorPoint(zero);
	inner->put_Scale(scale);
	EXPECT(108, 68, RED);
	EXPECT(112, 68, GREEN);
	inner->put_IsVisible(FALSE);
	EXPECT(31, 31, GREEN);
	inner->put_IsVisible(TRUE);
	EXPECT(31, 31, RED);
	scale.X = 1;
	inner->put_Scale(scale);
	EXPECT(72, 68, GREEN);
	hr = inner->QueryInterface(iid_visual2, (void **)&relative);
	CHECK(hr == S_OK, "%#lx", hr);
	inner->put_Size(zero);
	hr = relative->put_RelativeSizeAdjustment(ratio);
	CHECK(hr == S_OK, "%#lx", hr);
	EXPECT(128, 165, RED);
	EXPECT(132, 165, GREEN);
	relative->Release();
	inner->put_IsVisible(FALSE);

	/* a third of the colour, by the brush or the visual */
	half = add_sprite(compositor, root, BLUE, 85, 10, 110, 30, 30, NULL);
	EXPECT(40, 140, RGB(0, 170, 85));
	half->Release();
	half = add_sprite(compositor, root, BLUE, 255, 50, 110, 30, 30, NULL);
	half->put_Opacity(85 / 255.0f);
	EXPECT(80, 140, RGB(0, 170, 85));

	/* another window in front, where only a part is covered */
	hr = dcomp->CreateTargetForHwnd(upper, TRUE, &upper_target);
	CHECK(hr == S_OK, "%#lx", hr);
	dcomp->CreateVisual(&shade);
	swapchain = create_swapchain(d3d, 40, 50);
	present_shade(swapchain);
	shade->SetContent(swapchain);
	upper_target->SetRoot(shade);
	commit();
	EXPECT(125, 45, RGB(0, 170, 0));
	EXPECT(158, 88, RGB(0, 170, 0));
	EXPECT(165, 88, GREEN);
	/* the window below shows something new, and the one above stays in front */
	hr = brush->put_Color(blue);
	CHECK(hr == S_OK, "%#lx", hr);
	EXPECT(165, 88, BLUE);
	present_shade(swapchain);
	EXPECT(125, 45, RGB(0, 0, 170));
	EXPECT(158, 88, RGB(0, 0, 170));

	upper_target->Release();
	DestroyWindow(upper);
	EXPECT(125, 45, BLUE);
	hr = window_target->put_Root(NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	InvalidateRect(lower, NULL, TRUE);
	EXPECT(25, 25, BACK);

	shade->Release();
	swapchain->Release();
	brush->Release();
	half->Release();
	inner->Release();
	root->Release();
	window_target->Release();
	desktop->Release();
	compositor->Release();
	DestroyWindow(lower);
	EXPECT(25, 25, BACK);
}

/* What compositors use and Microsoft doesn't document: surfaces of a new size, and visuals whose input goes to
 * another window. */
/* The upper left quarter gets the color, the others white, blue and yellow. */
static void draw_quarters(IDrawingSurfaceInterop *surface, int width, int height, COLORREF color)
{
	const COLORREF colors[] = { color, WHITE, BLUE, YELLOW };
	ID3D11RenderTargetView *view = NULL;
	ID3D11Texture2D *texture = NULL;
	POINT offset = { -1, -1 };
	HRESULT hr;

	hr = surface->BeginDraw(NULL, __uuidof(ID3D11Texture2D), (void **)&texture, &offset);
	CHECK(hr == S_OK && texture, "%#lx", hr);
	if (hr != S_OK)
		return;
	d3d->CreateRenderTargetView(texture, NULL, &view);
	for (int i = 0; i < 4; i++) {
		const float values[4] = { GetRValue(colors[i]) / 255.0f, GetGValue(colors[i]) / 255.0f, GetBValue(colors[i]) / 255.0f, 1 };
		RECT rect = { i & 1 ? width / 2 : 0, i & 2 ? height / 2 : 0, i & 1 ? width : width / 2, i & 2 ? height : height / 2 };

		OffsetRect(&rect, offset.x, offset.y);
		context->ClearView(view, values, &rect, 1);
	}
	view->Release();
	texture->Release();
	hr = surface->EndDraw();
	CHECK(hr == S_OK, "%#lx", hr);
}

/* Compositor and window for the next tests: a green visual of 200x150 that fills a child window at 20,20. */
static ICompositionTarget *create_scene(ICompositor *compositor, HWND *hwnd, IVisual **root)
{
	ICompositionTarget *window_target = NULL;
	ICompositorDesktop *desktop = NULL;
	IInspectable *object = NULL;
	HRESULT hr;

	*hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"lsw dcomp", NULL, WS_CHILD | WS_VISIBLE,
				20, 20, 200, 150, window, NULL, NULL, NULL);
	hr = compositor->QueryInterface(iid_desktop, (void **)&desktop);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = desktop->CreateDesktopWindowTarget(*hwnd, FALSE, &object);
	CHECK(hr == S_OK, "%#lx", hr);
	object->QueryInterface(iid_target, (void **)&window_target);
	object->Release();
	desktop->Release();
	*root = add_sprite(compositor, NULL, GREEN, 255, 0, 0, 200, 150, NULL);
	hr = window_target->put_Root(*root);
	CHECK(hr == S_OK, "%#lx", hr);
	return window_target;
}

static void set_brush(IVisual *visual, IUnknown *object)
{
	ICompositionBrush *brush = NULL;
	ISpriteVisual *sprite = NULL;
	HRESULT hr;

	visual->QueryInterface(iid_sprite, (void **)&sprite);
	object->QueryInterface(iid_brush, (void **)&brush);
	hr = sprite->put_Brush(brush);
	CHECK(hr == S_OK, "%#lx", hr);
	brush->Release();
	sprite->Release();
}

/* Pictures that a program draws, on visuals of another size. */
static void test_surface_brush(void)
{
	enum { STRETCH_NONE, STRETCH_FILL, STRETCH_UNIFORM, STRETCH_UNIFORM_TO_FILL };
	enum { FORMAT_BGRA = 87, ALPHA_PREMULTIPLIED = 1 };
	IInspectable *device = NULL, *object = NULL, *swapchain_surface = NULL, *picture = NULL, *any_clip = NULL;
	Vec2 offset = { 15, 5 }, doubled = { 2, 2 }, one = { 1, 1 }, zero = { 0, 0 };
	SIZE size = { 40, 30 }, bigger = { 80, 80 };
	ICompositionDrawingSurface *drawing = NULL;
	ICompositionGraphicsDevice2 *device2 = NULL;
	IGraphicsDeviceInterop *device_interop = NULL;
	ICompositionSurfaceBrush *brush = NULL;
	ICompositionSurfaceBrush2 *brush2 = NULL;
	IDrawingSurfaceInterop *surface = NULL;
	ICompositionTarget *window_target;
	ICompositorInterop *interop = NULL;
	IUnknown *rendering = NULL;
	IDXGISwapChain1 *swapchain;
	ICompositor *compositor;
	IVisual *root, *visual;
	IInsetClip *clip = NULL;
	Vec2 got = { 0, 0 };
	int value = -1;
	HRESULT hr;
	HWND hwnd;

	if (!(compositor = create_compositor()))
		return;
	window_target = create_scene(compositor, &hwnd, &root);
	EXPECT(25, 25, GREEN);

	hr = compositor->QueryInterface(iid_compositor_interop, (void **)&interop);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = interop->CreateGraphicsDevice(d3d, &device);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = device->QueryInterface(iid_device_interop, (void **)&device_interop);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = device_interop->GetRenderingDevice(&rendering);
	CHECK(hr == S_OK && rendering, "%#lx", hr);
	if (rendering) {
		ID3D11Device *same = NULL;
		hr = rendering->QueryInterface(__uuidof(ID3D11Device), (void **)&same);
		CHECK(hr == S_OK && same == d3d, "%#lx", hr);
		if (same)
			same->Release();
		rendering->Release();
	}
	device_interop->Release();
	hr = device->QueryInterface(iid_graphics_device2, (void **)&device2);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = device2->CreateDrawingSurface2(size, FORMAT_BGRA, ALPHA_PREMULTIPLIED, &object);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = object->QueryInterface(iid_drawing_surface, (void **)&drawing);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = drawing->get_Size(&got);
	CHECK(hr == S_OK && got.X == 40 && got.Y == 30, "%#lx, %.1fx%.1f", hr, got.X, got.Y);
	hr = drawing->get_PixelFormat(&value);
	CHECK(hr == S_OK && value == FORMAT_BGRA, "%#lx, %d", hr, value);
	hr = drawing->get_AlphaMode(&value);
	CHECK(hr == S_OK && value == ALPHA_PREMULTIPLIED, "%#lx, %d", hr, value);
	hr = object->QueryInterface(iid_surface_interop, (void **)&surface);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = surface->EndDraw();
	CHECK(hr == SURFACE_NOT_BEING_RENDERED, "%#lx", hr);
	draw_quarters(surface, 40, 30, RED);

	/* in the middle and as large as possible: 80x60 at 20,30 */
	hr = compositor->CreateSurfaceBrush(&brush);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = brush->get_Stretch(&value);
	CHECK(hr == S_OK && value == STRETCH_UNIFORM, "%#lx, %d", hr, value);
	hr = object->QueryInterface(iid_composition_surface, (void **)&picture);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = brush->put_Surface(picture);
	CHECK(hr == S_OK, "%#lx", hr);
	visual = add_sprite(compositor, root, BLUE, 255, 20, 20, 80, 80, NULL);
	EXPECT(41, 41, BLUE);
	set_brush(visual, brush);
	EXPECT(45, 45, GREEN);
	EXPECT(45, 55, RED);
	EXPECT(75, 75, RED);
	EXPECT(85, 75, WHITE);
	EXPECT(75, 85, BLUE);
	EXPECT(115, 105, YELLOW);
	EXPECT(115, 113, GREEN);

	hr = brush->put_VerticalAlignmentRatio(0);
	CHECK(hr == S_OK, "%#lx", hr);
	EXPECT(45, 45, RED);
	EXPECT(115, 95, YELLOW);
	EXPECT(115, 103, GREEN);
	brush->put_VerticalAlignmentRatio(0.5f);

	hr = brush->put_Stretch(STRETCH_FILL);
	CHECK(hr == S_OK, "%#lx", hr);
	EXPECT(45, 45, RED);
	EXPECT(75, 75, RED);
	EXPECT(85, 75, WHITE);
	EXPECT(115, 115, YELLOW);

	/* 107x80, cut on both sides */
	brush->put_Stretch(STRETCH_UNIFORM_TO_FILL);
	EXPECT(39, 45, GREEN);
	EXPECT(42, 45, RED);
	EXPECT(117, 115, YELLOW);
	EXPECT(122, 115, GREEN);

	/* 40x30 at 40,45 */
	brush->put_Stretch(STRETCH_NONE);
	EXPECT(57, 70, GREEN);
	EXPECT(62, 67, RED);
	EXPECT(98, 92, YELLOW);
	EXPECT(102, 92, GREEN);
	EXPECT(98, 97, GREEN);
	brush->put_HorizontalAlignmentRatio(0);
	brush->put_VerticalAlignmentRatio(0);
	EXPECT(42, 42, RED);
	EXPECT(78, 68, YELLOW);
	EXPECT(82, 68, GREEN);

	/* the picture moves in the visual, but doesn't leave it */
	hr = brush->QueryInterface(iid_surface_brush2, (void **)&brush2);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = brush2->put_Offset(offset);
	CHECK(hr == S_OK, "%#lx", hr);
	EXPECT(53, 43, GREEN);
	EXPECT(57, 47, RED);
	EXPECT(93, 73, YELLOW);
	hr = brush2->put_Scale(doubled);
	CHECK(hr == S_OK, "%#lx", hr);
	EXPECT(57, 47, RED);
	EXPECT(97, 47, WHITE);
	EXPECT(118, 47, WHITE);
	EXPECT(122, 47, GREEN);
	EXPECT(118, 103, YELLOW);
	EXPECT(118, 107, GREEN);
	brush2->put_Scale(one);
	brush2->put_Offset(zero);

	/* new pictures appear without anything else */
	EXPECT(42, 42, RED);
	draw_quarters(surface, 40, 30, YELLOW);
	EXPECT(42, 42, YELLOW);
	hr = surface->Resize(bigger);
	CHECK(hr == S_OK, "%#lx", hr);
	draw_quarters(surface, 80, 80, RED);
	EXPECT(78, 78, RED);
	EXPECT(118, 118, YELLOW);
	hr = drawing->get_Size(&got);
	CHECK(hr == S_OK && got.X == 80 && got.Y == 80, "%#lx, %.1fx%.1f", hr, got.X, got.Y);

	/* only what is inside of the clip */
	{
		typedef HRESULT (STDMETHODCALLTYPE *create_clip_fn)(ICompositor *, float, float, float, float, IInsetClip **);
		create_clip_fn create_clip = (*(create_clip_fn **)compositor)[6 + 10];

		hr = create_clip(compositor, 10, 5, 30, 20, &clip);
		CHECK(hr == S_OK && clip, "%#lx", hr);
	}
	hr = clip->QueryInterface(iid_clip, (void **)&any_clip);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = visual->put_Clip(any_clip);
	CHECK(hr == S_OK, "%#lx", hr);
	any_clip->Release();
	EXPECT(48, 47, GREEN);
	EXPECT(52, 43, GREEN);
	EXPECT(52, 47, RED);
	EXPECT(88, 98, YELLOW);
	EXPECT(92, 98, GREEN);
	EXPECT(88, 102, GREEN);
	hr = clip->put_RightInset(0);
	CHECK(hr == S_OK, "%#lx", hr);
	EXPECT(92, 98, YELLOW);
	EXPECT(118, 98, YELLOW);
	visual->put_Clip(NULL);
	EXPECT(42, 42, RED);
	clip->Release();

	/* a swap chain is a picture, too */
	swapchain = create_swapchain(d3d, 80, 80);
	present(swapchain, YELLOW);
	hr = interop->CreateCompositionSurfaceForSwapChain(swapchain, &swapchain_surface);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = brush->put_Surface(swapchain_surface);
	CHECK(hr == S_OK, "%#lx", hr);
	EXPECT(42, 42, YELLOW);
	EXPECT(82, 42, WHITE);
	present(swapchain, RED);
	EXPECT(42, 42, RED);

	brush->put_Surface(NULL);
	EXPECT(42, 42, GREEN);

	window_target->put_Root(NULL);
	DestroyWindow(hwnd);
	EXPECT(42, 42, BACK);
	swapchain_surface->Release();
	swapchain->Release();
	visual->Release();
	root->Release();
	brush2->Release();
	brush->Release();
	surface->Release();
	drawing->Release();
	picture->Release();
	object->Release();
	device2->Release();
	device->Release();
	interop->Release();
	window_target->Release();
	compositor->Release();
}

struct Counter : public IHandler {
	LONG refs = 1, calls = 0;
	IInspectable *sender = NULL;

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **object)
	{
		AddRef();
		*object = this;
		return S_OK;
	}
	ULONG STDMETHODCALLTYPE AddRef(void) { return InterlockedIncrement(&refs); }
	ULONG STDMETHODCALLTYPE Release(void) { return InterlockedDecrement(&refs); }
	HRESULT STDMETHODCALLTYPE Invoke(IInspectable *from, IInspectable *)
	{
		sender = from;
		InterlockedIncrement(&calls);
		return S_OK;
	}
};

/* With a controller the program says when changes appear. */
static void test_controller(void)
{
	IInspectable *object = activate_object(L"Windows.UI.Composition.Core.CompositorController");
	ICompositorController *controller = NULL;
	ICompositionTarget *window_target;
	ICompositor *compositor = NULL;
	IVisual *root, *visual;
	IAsyncInfoSlots *info = NULL;
	IAction *action = NULL;
	Counter counter;
	Vec3 offset = { 60, 10, 0 };
	double end;
	INT64 token = 0;
	int status = 0;
	LONG calls;
	HRESULT hr;
	HWND hwnd;

	if (!object)
		return;
	hr = object->QueryInterface(iid_controller, (void **)&controller);
	CHECK(hr == S_OK, "%#lx", hr);
	object->Release();
	hr = controller->get_Compositor(&compositor);
	CHECK(hr == S_OK && compositor, "%#lx", hr);
	hr = controller->add_CommitNeeded(&counter, &token);
	CHECK(hr == S_OK, "%#lx", hr);

	window_target = create_scene(compositor, &hwnd, &root);
	visual = add_sprite(compositor, root, RED, 255, 10, 10, 40, 40, NULL);
	for (end = seconds() + 5; !counter.calls && seconds() < end; Sleep(5))
		pump();
	CHECK(counter.calls == 1, "%ld", counter.calls);
	for (end = seconds() + 0.3; seconds() < end; Sleep(5))
		pump();
	CHECK(pixel(35, 35) != RED && pixel(35, 35) != GREEN, "%#lx", pixel(35, 35));
	hr = controller->Commit();
	CHECK(hr == S_OK, "%#lx", hr);
	EXPECT(35, 35, RED);
	EXPECT(25, 25, GREEN);

	/* once for all changes until the next commit */
	calls = counter.calls;
	visual->put_Offset(offset);
	offset.X = 70;
	visual->put_Offset(offset);
	for (end = seconds() + 0.3; seconds() < end; Sleep(5))
		pump();
	CHECK(counter.calls == calls + 1, "%ld", counter.calls - calls);
	CHECK(pixel(35, 35) == RED, "%#lx", pixel(35, 35));
	controller->Commit();
	EXPECT(95, 35, RED);
	EXPECT(35, 35, GREEN);

	hr = controller->EnsurePreviousCommitCompletedAsync(&action);
	CHECK(hr == S_OK && action, "%#lx", hr);
	if (action) {
		hr = action->QueryInterface(iid_async_info, (void **)&info);
		CHECK(hr == S_OK, "%#lx", hr);
		for (end = seconds() + 5; seconds() < end; Sleep(5)) {
			hr = info->get_Status(&status);
			if (hr != S_OK || status)
				break;
			pump();
		}
		CHECK(hr == S_OK && status == 1 /* Completed */, "%#lx, %d", hr, status);
		hr = action->GetResults();
		CHECK(hr == S_OK, "%#lx", hr);
		info->Release();
		action->Release();
	}

	hr = controller->remove_CommitNeeded(token);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(counter.refs == 1, "%ld", counter.refs);
	calls = counter.calls;
	visual->put_IsVisible(FALSE);
	controller->Commit();
	EXPECT(95, 35, GREEN);
	CHECK(counter.calls == calls, "%ld", counter.calls - calls);

	window_target->put_Root(NULL);
	controller->Commit();
	DestroyWindow(hwnd);
	EXPECT(42, 42, BACK);
	visual->Release();
	root->Release();
	window_target->Release();
	compositor->Release();
	controller->Release();
}

static const GUID iid_visual3 = {0x2775f462, 0xb6c1, 0x4015, {0xb0, 0xbe, 0xb3, 0xe7, 0xd6, 0xa4, 0x97, 0x6d}};
static const GUID iid_surface_partner = {0x5680c979, 0x14c8, 0x48b5, {0x8b, 0x92, 0x32, 0x47, 0x37, 0x9f, 0xd9, 0x07}};

typedef HRESULT (STDMETHODCALLTYPE *resize_t)(IUnknown *surface, UINT width, UINT height);
typedef HRESULT (STDMETHODCALLTYPE *set_input_sink_t)(IUnknown *visual, HANDLE sink);

/* a method that is not in any header */
static void *method(IUnknown *object, unsigned int index)
{
	return (*(void ***)object)[index];
}

static void test_surface_resize(void)
{
	IDCompositionSurface *surface = NULL;
	IDCompositionVisual *visual = NULL;
	IUnknown *partner = NULL;
	RECT all = { 0, 0, 80, 60 }, right = { 40, 0, 80, 60 };
	HRESULT hr;

	hr = dcomp->CreateSurface(40, 60, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_IGNORE, &surface);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = surface->QueryInterface(iid_surface_partner, (void **)&partner);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr != S_OK) {
		surface->Release();
		return;
	}
	all.right = 40;
	fill_surface(surface, &all, RED);
	dcomp->CreateVisual(&visual);
	visual->SetContent(surface);
	target->SetRoot(visual);
	commit();
	EXPECT(30, 30, RED);
	EXPECT(50, 30, BACK);

	/* the old contents stay */
	hr = ((resize_t)method(partner, 10))(partner, 80, 60);
	CHECK(hr == S_OK, "%#lx", hr);
	fill_surface(surface, &right, GREEN);
	commit();
	EXPECT(30, 30, RED);
	EXPECT(50, 30, GREEN);
	EXPECT(85, 30, BACK);

	target->SetRoot(NULL);
	commit();
	EXPECT(30, 30, BACK);
	partner->Release();
	visual->Release();
	surface->Release();
}

struct input_sink_desc
{
	SIZE_T size;
	struct {
		UINT type;	/* 2 for a window */
		HWND hwnd;
		UINT64 unknown[5];
	} targets[4];
};

static struct { UINT msg; WPARAM wparam; LPARAM lparam; } sink_messages[32];
static unsigned int sink_count, sink_index;

static LRESULT CALLBACK sink_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	if ((msg >= WM_POINTERUPDATE && msg <= WM_POINTERHWHEEL) && sink_count < ARRAYSIZE(sink_messages)) {
		sink_messages[sink_count].msg = msg;
		sink_messages[sink_count].wparam = wparam;
		sink_messages[sink_count++].lparam = lparam;
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

/* Wait for the message, after the one that this found before. Others may come in between. */
static BOOL sink_gets(UINT msg)
{
	double end = seconds() + 5;
	unsigned int i;

	do {
		pump();
		for (i = sink_index; i < sink_count; i++) {
			if (sink_messages[i].msg != msg)
				continue;
			sink_index = i + 1;
			return TRUE;
		}
		Sleep(10);
	} while (seconds() < end);
	return FALSE;
}

static WPARAM sink_wparam(void)
{
	return sink_index ? sink_messages[sink_index - 1].wparam : 0;
}

static void move_mouse(int x, int y)
{
	POINT pt = { x, y };

	ClientToScreen(window, &pt);
	SetCursorPos(pt.x, pt.y);
}

static void press_mouse(DWORD flags, DWORD data)
{
	INPUT input = {};

	input.type = INPUT_MOUSE;
	input.mi.dwFlags = flags;
	input.mi.mouseData = data;
	SendInput(1, &input, sizeof(input));
}

static void test_input_sink(void)
{
	NTSTATUS (WINAPI *create_sink)(const struct input_sink_desc *desc, HANDLE *handle);
	NTSTATUS (WINAPI *close_sink)(HANDLE handle);
	HMODULE win32u = LoadLibraryW(L"win32u.dll"), user32 = GetModuleHandleW(L"user32.dll");
	BOOL (WINAPI *get_transform)(UINT32 id, UINT32 count, float (*matrix)[4][4]);
	BOOL (WINAPI *get_info)(UINT32 id, POINTER_INFO *info);
	struct input_sink_desc desc = {};
	IDCompositionVisual *visual = NULL, *visual1 = NULL;
	IDXGISwapChain1 *swapchain;
	WNDCLASSW cls = {};
	POINTER_INFO info;
	float matrix[4][4];
	unsigned int i;
	HANDLE handle = NULL;
	HWND host, sink;
	POINT pt = { 40, 50 }, at;
	NTSTATUS status;
	HRESULT hr;

	create_sink = (decltype(create_sink))(void *)GetProcAddress(win32u, "NtCreateCompositionInputSink");
	close_sink = (decltype(close_sink))(void *)GetProcAddress(win32u, "NtCloseCompositionInputSink");
	get_transform = (decltype(get_transform))(void *)GetProcAddress(user32, "GetPointerInputTransform");
	get_info = (decltype(get_info))(void *)GetProcAddress(user32, "GetPointerInfo");
	if (!create_sink || !close_sink || !get_transform || !get_info) {
		CHECK(0, "functions for input sinks missing");
		return;
	}

	cls.lpfnWndProc = sink_proc;
	cls.lpszClassName = L"lsw dcomp sink";
	RegisterClassW(&cls);
	sink = CreateWindowW(cls.lpszClassName, NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
	desc.size = sizeof(desc);
	desc.targets[0].type = 2;
	desc.targets[0].hwnd = sink;
	status = create_sink(&desc, &handle);
	CHECK(!status && handle, "%#lx", status);

	host = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"lsw dcomp", NULL, WS_CHILD | WS_VISIBLE,
			       20, 20, 200, 150, window, NULL, NULL, NULL);
	IDCompositionTarget *host_target = NULL;
	hr = dcomp->CreateTargetForHwnd(host, FALSE, &host_target);
	CHECK(hr == S_OK, "%#lx", hr);
	dcomp->CreateVisual(&visual1);
	hr = visual1->QueryInterface(iid_visual3, (void **)&visual);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr != S_OK)
		return;
	swapchain = create_swapchain(d3d, 100, 80);
	present(swapchain, RED);
	visual->SetContent(swapchain);
	visual->SetOffsetX(10.0f);
	visual->SetOffsetY(20.0f);
	hr = ((set_input_sink_t)method(visual, 35))(visual, handle);
	CHECK(hr == S_OK, "%#lx", hr);
	host_target->SetRoot(visual);
	move_mouse(300, 200);
	commit();
	EXPECT(60, 70, RED);
	CHECK(!sink_count, "%u messages", sink_count);

	/* the mouse moves over it */
	move_mouse(60, 70);
	CHECK(sink_gets(WM_POINTERUPDATE), "%u messages", sink_count);
	CHECK(sink_messages[0].msg == WM_POINTERENTER, "%#x", sink_messages[0].msg);
	i = sink_index ? sink_index - 1 : 0;
	at.x = 60;
	at.y = 70;
	ClientToScreen(window, &at);
	CHECK((short)LOWORD(sink_messages[i].lparam) == at.x && (short)HIWORD(sink_messages[i].lparam) == at.y,
	      "%#lx, not %ld,%ld", (long)sink_messages[i].lparam, at.x, at.y);
	memset(&info, 0, sizeof(info));
	CHECK(get_info(LOWORD(sink_messages[i].wparam), &info), "no pointer");
	CHECK(info.pointerType == PT_MOUSE, "type %d", (int)info.pointerType);
	CHECK(info.pointerFlags & 0x00400000 /* POINTER_FLAG_HASTRANSFORM */, "flags %#x", info.pointerFlags);
	CHECK(info.ptPixelLocation.x == at.x && info.ptPixelLocation.y == at.y, "%ld,%ld",
	      info.ptPixelLocation.x, info.ptPixelLocation.y);

	/* the transform leads from the visual to the screen */
	memset(matrix, 0, sizeof(matrix));
	CHECK(get_transform(LOWORD(sink_messages[i].wparam), 1, &matrix), "no transform");
	pt.x = 30;
	pt.y = 40;
	ClientToScreen(window, &pt);
	CHECK(matrix[0][0] == 1 && matrix[1][1] == 1 && matrix[3][0] == pt.x && matrix[3][1] == pt.y,
	      "scale %f,%f, at %f,%f, not %ld,%ld", matrix[0][0], matrix[1][1], matrix[3][0], matrix[3][1], pt.x, pt.y);

	/* buttons, also outside while one is pressed, and the wheel */
	press_mouse(MOUSEEVENTF_LEFTDOWN, 0);
	CHECK(sink_gets(WM_POINTERDOWN), "%u messages", sink_count);
	CHECK(HIWORD(sink_wparam()) & POINTER_MESSAGE_FLAG_FIRSTBUTTON, "%#lx",
	      (long)sink_wparam());
	press_mouse(MOUSEEVENTF_LEFTUP, 0);
	CHECK(sink_gets(WM_POINTERUP), "%u messages", sink_count);
	press_mouse(MOUSEEVENTF_WHEEL, (DWORD)-120);
	CHECK(sink_gets(WM_POINTERWHEEL), "%u messages", sink_count);
	CHECK((short)HIWORD(sink_wparam()) == -120, "%#lx", (long)sink_wparam());

	/* and it goes away */
	move_mouse(300, 200);
	CHECK(sink_gets(WM_POINTERLEAVE), "%u messages", sink_count);

	host_target->SetRoot(NULL);
	commit();
	host_target->Release();
	visual->Release();
	visual1->Release();
	swapchain->Release();
	status = close_sink(handle);
	CHECK(!status, "%#lx", status);
	DestroyWindow(host);
	DestroyWindow(sink);
	EXPECT(60, 70, BACK);
}

/* a window without a background of its own is transparent where nothing is composed */
static void test_transparent_window(void)
{
	IDCompositionTarget *popup_target = NULL;
	IDCompositionVisual *visual = NULL;
	IDCompositionRectangleClip *clip;
	IDXGISwapChain1 *swapchain;
	POINT pt = { 40, 40 };
	HWND popup;
	HRESULT hr;

	ClientToScreen(window, &pt);
	popup = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"lsw dcomp", NULL,
				WS_POPUP, pt.x, pt.y, 120, 80, window, NULL, NULL, NULL);
	hr = dcomp->CreateTargetForHwnd(popup, FALSE, &popup_target);
	CHECK(hr == S_OK, "%#lx", hr);
	dcomp->CreateVisual(&visual);
	swapchain = create_swapchain(d3d, 60, 40);
	present(swapchain, GREEN);
	visual->SetContent(swapchain);
	visual->SetOffsetX(30.0f);
	visual->SetOffsetY(20.0f);
	popup_target->SetRoot(visual);
	commit();
	ShowWindow(popup, SW_SHOWNOACTIVATE);
	EXPECT_CONTENT(70, 60, 60, 40, GREEN);
	EXPECT(45, 45, BACK);
	EXPECT(155, 115, BACK);

	/* the program shows something new without a commit */
	present(swapchain, BLUE);
	EXPECT_CONTENT(70, 60, 60, 40, BLUE);

	/* the visual moves */
	visual->SetOffsetX(0.0f);
	commit();
	EXPECT_CONTENT(40, 60, 60, 40, BLUE);
	EXPECT(105, 80, BACK);

	/* the swap chain and the window get another size, which needs no commit either */
	hr = swapchain->ResizeBuffers(0, 80, 50, DXGI_FORMAT_UNKNOWN, 0);
	CHECK(hr == S_OK, "%#lx", hr);
	present(swapchain, GREEN);
	EXPECT_CONTENT(40, 60, 80, 50, GREEN);
	SetWindowPos(popup, 0, 0, 0, 160, 110, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	hr = swapchain->ResizeBuffers(0, 140, 80, DXGI_FORMAT_UNKNOWN, 0);
	CHECK(hr == S_OK, "%#lx", hr);
	present(swapchain, BLUE);
	EXPECT_CONTENT(40, 60, 140, 80, BLUE);
	hr = swapchain->ResizeBuffers(0, 60, 40, DXGI_FORMAT_UNKNOWN, 0);
	CHECK(hr == S_OK, "%#lx", hr);
	present(swapchain, BLUE);
	EXPECT_CONTENT(40, 60, 60, 40, BLUE);

	/* round corners, one of them larger and one not round */
	hr = dcomp->CreateRectangleClip(&clip);
	CHECK(hr == S_OK, "%#lx", hr);
	clip->SetLeft(10.0f);
	clip->SetTop(4.0f);
	clip->SetRight(50.0f);
	clip->SetBottom(36.0f);
	clip->SetTopLeftRadiusX(8.0f);
	clip->SetTopLeftRadiusY(8.0f);
	clip->SetTopRightRadiusX(8.0f);
	clip->SetTopRightRadiusY(8.0f);
	clip->SetBottomRightRadiusX(16.0f);
	clip->SetBottomRightRadiusY(12.0f);
	visual->SetClip(clip);
	commit();
	EXPECT(50, 90, BLUE); /* the corner that isn't round */
	EXPECT(51, 95, BLUE);
	EXPECT(49, 80, BACK);
	EXPECT(50, 64, BACK);
	EXPECT(51, 65, BACK);
	EXPECT(54, 68, BLUE);
	EXPECT(50, 75, BLUE);
	EXPECT(89, 64, BACK);
	EXPECT(85, 68, WHITE);
	EXPECT(89, 95, BACK);
	EXPECT(86, 93, BACK);
	EXPECT(83, 90, YELLOW);
	EXPECT(70, 95, YELLOW);
	EXPECT(70, 96, BACK);
	clip->Release();

	popup_target->SetRoot(NULL);
	commit();
	popup_target->Release();
	visual->Release();
	swapchain->Release();
	DestroyWindow(popup);
	EXPECT(45, 80, BACK);
}

/* "dcomp64 name..." runs only the tests whose names contain one of these */
static int wanted_count;
static char **wanted;

static bool is_wanted(const char *name)
{
	for (int i = 0; i < wanted_count; i++)
		if (strstr(name, wanted[i]))
			return true;
	return !wanted_count;
}
#define WANTED(test) do { if (is_wanted(#test)) RUN(test); } while (0)

int main(int argc, char **argv)
{
	wanted = argv + 1;
	wanted_count = argc - 1;
	RUN(test_devices);
	if (!d3d || !dcomp || !target)
		return finish("dcomp") + 1;
	WANTED(test_swapchain);
	WANTED(test_one);
	WANTED(test_tree);
	WANTED(test_children);
	WANTED(test_surface);
	WANTED(test_d2d_surface);
	WANTED(test_subresources);
	WANTED(test_d3d12);
	WANTED(test_compositor);
	WANTED(test_surface_brush);
	WANTED(test_controller);
	WANTED(test_surface_resize);
	WANTED(test_input_sink);
	WANTED(test_transparent_window);
	target->Release();
	dcomp->Release();
	DestroyWindow(window);
	return finish("dcomp");
}
