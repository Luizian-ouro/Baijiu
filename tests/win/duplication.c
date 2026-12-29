// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Desktop duplication, which programs for remote control and for recording the screen use: the
 * image, the parts of it that change, the mouse pointer, and when access gets lost.
 */
#define COBJMACROS
#define INITGUID
#include "wintest.h"
#include <d3d11.h>
#include <dxgi1_5.h>

#define BLUE RGB(0x20, 0x40, 0xc0)
#define ORANGE RGB(0xe0, 0x90, 0x10)
#define GREEN RGB(0x10, 0xa0, 0x30)
#define PIXEL(c) (0xff000000 | GetRValue(c) << 16 | GetGValue(c) << 8 | GetBValue(c))

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static IDXGIOutput5 *output;
static IDXGIOutputDuplication *dupl;
static DXGI_OUTPUT_DESC output_desc;
static HWND window;
static HCURSOR cursor;
static COLORREF inner = ORANGE;	/* of the rectangle in the window */

static int width, height;
static DWORD *image;	/* the last frame */
static BYTE *dirty;	/* what the rects of the frames since start_changes() cover */
static DXGI_OUTDUPL_POINTER_POSITION pointer;
static DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info;
static BYTE shape[64 * 128 * 4];
static UINT shape_size;

static void pump(void)
{
	MSG msg;

	while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
		DispatchMessageW(&msg);
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	RECT rect = { 64, 64, 128, 96 };
	PAINTSTRUCT ps;
	HBRUSH brush;

	switch (msg) {
	case WM_PAINT:
		BeginPaint(hwnd, &ps);
		brush = CreateSolidBrush(inner);
		FillRect(ps.hdc, &rect, brush);
		DeleteObject(brush);
		EndPaint(hwnd, &ps);
		return 0;
	case WM_SETCURSOR:
		SetCursor(cursor);
		return TRUE;
	}
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static void read_image(IDXGIResource *resource)
{
	ID3D11Texture2D *texture = NULL, *staging = NULL;
	D3D11_MAPPED_SUBRESOURCE map;
	D3D11_TEXTURE2D_DESC desc;
	HRESULT hr;
	int y;

	hr = IDXGIResource_QueryInterface(resource, &IID_ID3D11Texture2D, (void **)&texture);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr)
		return;
	ID3D11Texture2D_GetDesc(texture, &desc);
	CHECK(desc.Width == width && desc.Height == height && desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
	      desc.ArraySize == 1 && desc.MipLevels == 1, "%ux%u, %d", desc.Width, desc.Height, desc.Format);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = desc.MiscFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	hr = ID3D11Device_CreateTexture2D(dev, &desc, NULL, &staging);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!hr) {
		ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)texture);
		hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &map);
		CHECK(hr == S_OK, "%#lx", hr);
		for (y = 0; !hr && y < height; y++)
			memcpy(image + y * width, (BYTE *)map.pData + y * map.RowPitch, width * 4);
		ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
		ID3D11Texture2D_Release(staging);
	}
	ID3D11Texture2D_Release(texture);
}

static void read_dirty_rects(UINT size)
{
	RECT *rects = malloc(size + 1);
	UINT needed = 0, i;
	HRESULT hr;
	int y;

	if (size) {
		hr = IDXGIOutputDuplication_GetFrameDirtyRects(dupl, size - 1, rects, &needed);
		CHECK(hr == DXGI_ERROR_MORE_DATA && needed == size, "%#lx, %u of %u", hr, needed, size);
	}
	hr = IDXGIOutputDuplication_GetFrameMoveRects(dupl, 0, NULL, &needed);
	CHECK(hr == S_OK && !needed, "%#lx, %u", hr, needed);
	hr = IDXGIOutputDuplication_GetFrameDirtyRects(dupl, size, rects, &needed);
	CHECK(hr == S_OK && needed == size, "%#lx, %u of %u", hr, needed, size);
	for (i = 0; i < needed / sizeof(RECT); i++) {
		if (rects[i].left < 0 || rects[i].top < 0 || rects[i].right > width || rects[i].bottom > height ||
		    rects[i].left >= rects[i].right) {
			CHECK(0, "rect %u: %ld,%ld-%ld,%ld", i, rects[i].left, rects[i].top, rects[i].right,
			      rects[i].bottom);
			break;
		}
		for (y = rects[i].top; y < rects[i].bottom; y++)
			memset(dirty + y * width + rects[i].left, 1, rects[i].right - rects[i].left);
	}
	free(rects);
}

/* Takes one frame with everything that belongs to it. */
static HRESULT next_frame(UINT timeout, DXGI_OUTDUPL_FRAME_INFO *info)
{
	IDXGIResource *resource = (IDXGIResource *)0xdead;
	HRESULT hr;

	pump();
	hr = IDXGIOutputDuplication_AcquireNextFrame(dupl, timeout, info, &resource);
	if (hr) {
		CHECK(!resource, "%#lx: %p", hr, resource);
		return hr;
	}
	CHECK(!info->LastPresentTime.QuadPart == !info->AccumulatedFrames, "%lld, %u",
	      info->LastPresentTime.QuadPart, info->AccumulatedFrames);
	CHECK(info->LastPresentTime.QuadPart || info->LastMouseUpdateTime.QuadPart);
	if (info->AccumulatedFrames)
		read_image(resource);
	read_dirty_rects(info->TotalMetadataBufferSize);
	if (info->LastMouseUpdateTime.QuadPart)
		pointer = info->PointerPosition;
	if (info->PointerShapeBufferSize) {
		hr = IDXGIOutputDuplication_GetFramePointerShape(dupl, 0, NULL, &shape_size, &shape_info);
		CHECK(hr == DXGI_ERROR_MORE_DATA && shape_size == info->PointerShapeBufferSize, "%#lx, %u", hr,
		      shape_size);
		hr = IDXGIOutputDuplication_GetFramePointerShape(dupl, sizeof(shape), shape, &shape_size,
								 &shape_info);
		CHECK(hr == S_OK, "%#lx", hr);
	}
	IDXGIResource_Release(resource);
	hr = IDXGIOutputDuplication_ReleaseFrame(dupl);
	CHECK(hr == S_OK, "%#lx", hr);
	return hr;
}

/* Until nothing changes any more. */
static HRESULT settle(void)
{
	DXGI_OUTDUPL_FRAME_INFO info;
	HRESULT hr = S_OK;
	int i;

	for (i = 0; i < 100 && !hr; i++)
		hr = next_frame(300, &info);
	return hr;
}

static HRESULT duplicate(void)
{
	DXGI_OUTDUPL_DESC desc;
	HRESULT hr;

	hr = IDXGIOutput5_DuplicateOutput(output, (IUnknown *)dev, &dupl);
	CHECK(hr == S_OK && dupl, "%#lx", hr);
	if (hr)
		return hr;
	IDXGIOutputDuplication_GetDesc(dupl, &desc);
	width = desc.ModeDesc.Width;
	height = desc.ModeDesc.Height;
	image = realloc(image, width * height * 4);
	dirty = realloc(dirty, width * height);
	return hr;
}

static DWORD window_pixel(int x, int y)
{
	POINT pt = { x, y };

	ClientToScreen(window, &pt);
	pt.x -= output_desc.DesktopCoordinates.left;
	pt.y -= output_desc.DesktopCoordinates.top;
	return pt.x >= 0 && pt.y >= 0 && pt.x < width && pt.y < height ? image[pt.y * width + pt.x] : 0;
}

/* Emulated display modes are scaled, which blurs the edges: stay away from them by that many pixels. */
static void check_window(int line, int blur)
{
	/* the corners of both rectangles */
	static const POINT points[] = { { 0, 0 }, { 319, 0 }, { 0, 239 }, { 319, 239 }, { 63, 64 }, { 128, 95 } };
	static const POINT inside[] = { { 64, 64 }, { 127, 64 }, { 64, 95 }, { 127, 95 } };
	DWORD pixel;
	int i, x, y;

	for (i = 0; i < ARRAYSIZE(points); i++) {
		x = points[i].x + (i == 5 || !points[i].x ? blur : -blur);
		y = points[i].y + (i >= 4 ? 0 : !points[i].y ? blur : -blur);
		pixel = window_pixel(x, y);
		CHECK(pixel == PIXEL(BLUE), "line %d, %d: %08lx", line, i, pixel);
	}
	for (i = 0; i < ARRAYSIZE(inside); i++) {
		x = inside[i].x + (inside[i].x == 64 ? blur : -blur);
		y = inside[i].y + (inside[i].y == 64 ? blur : -blur);
		pixel = window_pixel(x, y);
		CHECK(pixel == PIXEL(inner), "line %d, %d: %08lx", line, i, pixel);
	}
}

static void test_parameters(void)
{
	static const DXGI_FORMAT formats[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM };
	DXGI_OUTDUPL_FRAME_INFO info;
	DXGI_MAPPED_RECT map;
	DXGI_OUTDUPL_DESC desc;
	IDXGIResource *resource;
	IDXGIOutput *parent;
	DWORD start;
	HRESULT hr;
	UINT size;

	hr = IDXGIOutput5_DuplicateOutput(output, NULL, &dupl);
	CHECK(hr == E_INVALIDARG && !dupl, "%#lx", hr);
	hr = IDXGIOutput5_DuplicateOutput1(output, (IUnknown *)dev, 0, ARRAYSIZE(formats), formats, &dupl);
	CHECK(hr == S_OK && dupl, "%#lx", hr);
	if (hr)
		return;
	IDXGIOutputDuplication_GetDesc(dupl, &desc);
	CHECK(desc.ModeDesc.Width == output_desc.DesktopCoordinates.right - output_desc.DesktopCoordinates.left &&
	      desc.ModeDesc.Height == output_desc.DesktopCoordinates.bottom - output_desc.DesktopCoordinates.top &&
	      desc.ModeDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM && desc.ModeDesc.RefreshRate.Numerator &&
	      desc.ModeDesc.RefreshRate.Denominator, "%ux%u, %d", desc.ModeDesc.Width, desc.ModeDesc.Height,
	      desc.ModeDesc.Format);
	hr = IDXGIOutputDuplication_GetParent(dupl, &IID_IDXGIOutput, (void **)&parent);
	CHECK(hr == S_OK && parent == (IDXGIOutput *)output, "%#lx", hr);
	if (!hr)
		IDXGIOutput_Release(parent);

	/* without a frame */
	hr = IDXGIOutputDuplication_ReleaseFrame(dupl);
	CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);
	hr = IDXGIOutputDuplication_GetFrameDirtyRects(dupl, 0, NULL, &size);
	CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);
	hr = IDXGIOutputDuplication_AcquireNextFrame(dupl, 0, NULL, &resource);
	CHECK(hr == E_INVALIDARG, "%#lx", hr);

	/* the first one is there at once and has everything */
	hr = IDXGIOutputDuplication_AcquireNextFrame(dupl, 0, &info, &resource);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!hr) {
		CHECK(info.AccumulatedFrames && info.LastPresentTime.QuadPart && info.LastMouseUpdateTime.QuadPart &&
		      info.TotalMetadataBufferSize == sizeof(RECT), "%u, %u", info.AccumulatedFrames,
		      info.TotalMetadataBufferSize);
		IDXGIResource_Release(resource);
		hr = IDXGIOutputDuplication_AcquireNextFrame(dupl, 0, &info, &resource);
		CHECK(hr == DXGI_ERROR_INVALID_CALL && !resource, "%#lx", hr);
		hr = IDXGIOutputDuplication_MapDesktopSurface(dupl, &map);
		CHECK(hr == (desc.DesktopImageInSystemMemory ? S_OK : DXGI_ERROR_UNSUPPORTED), "%#lx", hr);
		if (!hr)
			IDXGIOutputDuplication_UnMapDesktopSurface(dupl);
		hr = IDXGIOutputDuplication_ReleaseFrame(dupl);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = IDXGIOutputDuplication_ReleaseFrame(dupl);
		CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);
	}
	IDXGIOutputDuplication_Release(dupl);

	if (duplicate())
		return;
	hr = settle();
	CHECK(hr == DXGI_ERROR_WAIT_TIMEOUT, "%#lx", hr);
	start = GetTickCount();
	hr = next_frame(200, &info);
	CHECK(hr == DXGI_ERROR_WAIT_TIMEOUT && GetTickCount() - start >= 180, "%#lx after %lu ms", hr,
	      GetTickCount() - start);
	start = GetTickCount();
	hr = next_frame(0, &info);
	CHECK(hr == DXGI_ERROR_WAIT_TIMEOUT && GetTickCount() - start < 150, "%#lx after %lu ms", hr,
	      GetTickCount() - start);
	IDXGIOutputDuplication_Release(dupl);
}

/* Compares what has changed with the dirty rects; they may be somewhat larger. */
static void check_changes(int line, const DWORD *before, int limit)
{
	int i, x = 0, y = 0, changed = 0, missing = 0, covered = 0;

	for (i = 0; i < width * height; i++) {
		covered += dirty[i];
		if (image[i] == before[i])
			continue;
		changed++;
		if (!dirty[i] && !missing++) {
			x = i % width;
			y = i / width;
		}
	}
	CHECK(changed && !missing, "line %d: %d of %d pixels are not in the dirty rects, first %d,%d", line, missing,
	      changed, x, y);
	CHECK(covered <= limit, "line %d: %d pixels for %d", line, covered, changed);
}

static void test_changes(void)
{
	RECT rect;
	DWORD *before;
	HRESULT hr;

	if (duplicate())
		return;
	hr = settle();
	CHECK(hr == DXGI_ERROR_WAIT_TIMEOUT, "%#lx", hr);
	check_window(__LINE__, 0);
	before = malloc(width * height * 4);

	/* 64x32 pixels in the window get another colour */
	memcpy(before, image, width * height * 4);
	memset(dirty, 0, width * height);
	inner = GREEN;
	InvalidateRect(window, NULL, FALSE);
	settle();
	check_window(__LINE__, 0);
	check_changes(__LINE__, before, 128 * 96);

	/* the window moves, and what was below it appears */
	memcpy(before, image, width * height * 4);
	memset(dirty, 0, width * height);
	GetWindowRect(window, &rect);
	SetWindowPos(window, 0, rect.left + 150, rect.top + 70, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
	settle();
	check_window(__LINE__, 0);
	check_changes(__LINE__, before, 2 * 384 * 304);

	/* everything is reported again to a new one */
	IDXGIOutputDuplication_Release(dupl);
	memset(image, 0, width * height * 4);
	if (!duplicate()) {
		settle();
		check_window(__LINE__, 0);
		IDXGIOutputDuplication_Release(dupl);
	}
	free(before);
}

static HCURSOR colour_cursor(int hot_x, int hot_y, BOOL alpha)
{
	ICONINFO info = { FALSE, hot_x, hot_y };
	BITMAPINFO bmi = { { sizeof(bmi.bmiHeader), 32, -32, 1, 32, BI_RGB } };
	BYTE mask[32 * 4];
	HCURSOR ret;
	DWORD *bits;
	int x, y;

	/* left: opaque, right: transparent, or inverted without alpha */
	info.hbmColor = CreateDIBSection(NULL, &bmi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
	for (y = 0; y < 32; y++) {
		for (x = 0; x < 32; x++)
			bits[y * 32 + x] = x < 16 ? (alpha ? 0xff000000 : 0) | 0x123456 : alpha ? 0 : 0xffffff;
		mask[y * 4] = mask[y * 4 + 1] = 0;
		mask[y * 4 + 2] = mask[y * 4 + 3] = 0xff;
	}
	info.hbmMask = CreateBitmap(32, 32, 1, 1, mask);
	ret = CreateIconIndirect(&info);
	CHECK(ret != NULL);
	DeleteObject(info.hbmColor);
	DeleteObject(info.hbmMask);
	return ret;
}

static void check_pointer(int line, int x, int y)
{
	SetCursor(cursor);
	SetCursorPos(x, y);
	settle();
	x -= output_desc.DesktopCoordinates.left + shape_info.HotSpot.x;
	y -= output_desc.DesktopCoordinates.top + shape_info.HotSpot.y;
	CHECK(pointer.Visible && pointer.Position.x == x && pointer.Position.y == y,
	      "line %d: %d, %ld,%ld instead of %d,%d", line, pointer.Visible, pointer.Position.x,
	      pointer.Position.y, x, y);
}

static void test_pointer(void)
{
	BYTE and_mask[32 * 4], xor_mask[32 * 4];
	DWORD *colours = (DWORD *)shape;
	HCURSOR cursors[3];
	RECT rect;
	int i;

	GetWindowRect(window, &rect);
	memset(and_mask, 0xf0, sizeof(and_mask));
	memset(xor_mask, 0x3c, sizeof(xor_mask));
	cursors[0] = CreateCursor(NULL, 3, 4, 32, 32, and_mask, xor_mask);
	cursors[1] = colour_cursor(5, 6, TRUE);
	cursors[2] = colour_cursor(7, 8, FALSE);

	if (duplicate())
		return;
	cursor = cursors[0];
	check_pointer(__LINE__, rect.left + 20, rect.top + 30);
	CHECK(shape_info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME && shape_info.Width == 32 &&
	      shape_info.Height == 64 && shape_info.HotSpot.x == 3 && shape_info.HotSpot.y == 4 &&
	      shape_size == shape_info.Pitch * 64, "type %u, %ux%u, %u", shape_info.Type, shape_info.Width,
	      shape_info.Height, shape_size);
	CHECK(!memcmp(shape, and_mask, 4) && !memcmp(shape + 32 * shape_info.Pitch, xor_mask, 4), "%02x %02x",
	      shape[0], shape[32 * shape_info.Pitch]);

	/* only the position changes */
	shape_size = 0;
	check_pointer(__LINE__, rect.left + 21, rect.top + 34);
	CHECK(!shape_size, "%u", shape_size);

	for (i = 1; i < 3; i++) {
		cursor = cursors[i];
		check_pointer(__LINE__, rect.left + 40 * i, rect.top + 30);
		CHECK(shape_info.Type == (i == 1 ? DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR :
						   DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) &&
		      shape_info.Width == 32 && shape_info.Height == 32 && shape_info.HotSpot.x == 3 + 2 * i &&
		      shape_size == shape_info.Pitch * 32, "%d: type %u, %ux%u, %u", i, shape_info.Type,
		      shape_info.Width, shape_info.Height, shape_size);
		CHECK(colours[0] == (i == 1 ? 0xff123456 : 0x00123456) && colours[31] == (i == 1 ? 0 : 0xffffffff),
		      "%d: %08lx %08lx", i, colours[0], colours[31]);
	}

	cursor = NULL;
	SetCursor(NULL);
	settle();
	CHECK(!pointer.Visible);
	cursor = LoadCursorW(NULL, (WCHAR *)IDC_ARROW);
	check_pointer(__LINE__, rect.left + 50, rect.top + 50);
	IDXGIOutputDuplication_Release(dupl);
	for (i = 0; i < 3; i++)
		DestroyCursor(cursors[i]);
}

static void test_mode(void)
{
	DEVMODEW mode = { .dmSize = sizeof(mode) };
	DXGI_OUTDUPL_FRAME_INFO info;
	int i, old_width;
	HRESULT hr;
	LONG ret;

	if (duplicate())
		return;
	settle();
	old_width = width;
	for (i = 0; EnumDisplaySettingsW(output_desc.DeviceName, i, &mode); i++)
		if (mode.dmPelsWidth < width && mode.dmPelsWidth >= 640 && mode.dmBitsPerPel == 32)
			break;
	mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
	ret = mode.dmPelsWidth < width ?
		      ChangeDisplaySettingsExW(output_desc.DeviceName, &mode, NULL, CDS_FULLSCREEN, NULL) :
		      DISP_CHANGE_BADMODE;
	if (ret) {
		printf("skip other sizes of the screen\n");
		IDXGIOutputDuplication_Release(dupl);
		return;
	}
	for (i = 0; i < 50 && ((hr = next_frame(100, &info)) == S_OK || hr == DXGI_ERROR_WAIT_TIMEOUT); i++)
		;
	CHECK(hr == DXGI_ERROR_ACCESS_LOST, "%#lx", hr);
	hr = next_frame(0, &info);
	CHECK(hr == DXGI_ERROR_ACCESS_LOST, "%#lx", hr);
	IDXGIOutputDuplication_Release(dupl);

	SetWindowPos(window, 0, 100, 100, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
	hr = duplicate();
	if (!hr) {
		CHECK(width == mode.dmPelsWidth && height == mode.dmPelsHeight, "%dx%d", width, height);
		settle();
		check_window(__LINE__, 3);
	}
	ChangeDisplaySettingsExW(output_desc.DeviceName, NULL, NULL, 0, NULL);
	if (!hr) {
		hr = settle();
		CHECK(hr == DXGI_ERROR_ACCESS_LOST, "%#lx", hr);
		IDXGIOutputDuplication_Release(dupl);
	}
	if (!duplicate()) {
		CHECK(width == old_width, "%d", width);
		settle();
		check_window(__LINE__, 0);
		IDXGIOutputDuplication_Release(dupl);
	}
}

/* Only the desktop on the screen can be duplicated.  A black image would be no help. */
static DWORD WINAPI other_desktop(void *arg)
{
	IDXGIOutputDuplication *other = NULL;
	HRESULT hr;

	CHECK(SetThreadDesktop(arg));
	hr = IDXGIOutput5_DuplicateOutput(output, (IUnknown *)dev, &other);
	CHECK(hr == E_ACCESSDENIED && !other, "%#lx", hr);
	return 0;
}

static void test_desktop(void)
{
	HDESK desktop = CreateDesktopW(L"lsw duplication", NULL, NULL, 0, GENERIC_ALL, NULL);
	HWINSTA old = GetProcessWindowStation(), station;
	IDXGIOutputDuplication *other = NULL;
	HANDLE thread;
	HRESULT hr;

	CHECK(desktop != NULL);
	thread = CreateThread(NULL, 0, other_desktop, desktop, 0, NULL);
	WaitForSingleObject(thread, INFINITE);
	CloseHandle(thread);
	CloseDesktop(desktop);

	station = CreateWindowStationW(NULL, 0, GENERIC_ALL, NULL);
	CHECK(station != NULL);
	CHECK(SetProcessWindowStation(station));
	hr = IDXGIOutput5_DuplicateOutput(output, (IUnknown *)dev, &other);
	CHECK(hr == E_ACCESSDENIED && !other, "%#lx", hr);
	SetProcessWindowStation(old);
	CloseWindowStation(station);
}

int main(void)
{
	WNDCLASSW class = { .lpfnWndProc = window_proc, .lpszClassName = L"lsw duplication" };
	IDXGIAdapter *adapter = NULL;
	IDXGIDevice *device = NULL;
	IDXGIOutput *output0 = NULL;
	HRESULT hr;

	hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
			       D3D11_SDK_VERSION, &dev, NULL, &ctx);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr)
		return finish("duplication");
	ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&device);
	IDXGIDevice_GetAdapter(device, &adapter);
	hr = IDXGIAdapter_EnumOutputs(adapter, 0, &output0);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr)
		return finish("duplication");
	hr = IDXGIOutput_QueryInterface(output0, &IID_IDXGIOutput5, (void **)&output);
	CHECK(hr == S_OK, "%#lx", hr);
	IDXGIOutput5_GetDesc(output, &output_desc);

	class.hbrBackground = CreateSolidBrush(BLUE);
	RegisterClassW(&class);
	window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, class.lpszClassName, L"lsw duplication",
				 WS_POPUP | WS_VISIBLE, output_desc.DesktopCoordinates.left + 100,
				 output_desc.DesktopCoordinates.top + 100, 320, 240, NULL, NULL, NULL, NULL);
	CHECK(window != NULL);
	SetForegroundWindow(window);
	cursor = LoadCursorW(NULL, (WCHAR *)IDC_ARROW);

	RUN(test_parameters);
	RUN(test_changes);
	RUN(test_pointer);
	RUN(test_mode);
	RUN(test_desktop);

	DestroyWindow(window);
	IDXGIOutput5_Release(output);
	IDXGIOutput_Release(output0);
	IDXGIAdapter_Release(adapter);
	IDXGIDevice_Release(device);
	ID3D11DeviceContext_Release(ctx);
	ID3D11Device_Release(dev);
	return finish("duplication");
}
