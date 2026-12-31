// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * What surrounds Direct3D: adapters, swap chains whose window belongs to another thread, full
 * screen with Alt+Enter, notifications, and resources shared between processes.
 */
#define COBJMACROS
#define INITGUID
#include "wintest.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#define SIZE 64
#define RED 0xff0000ff
#define GREEN 0xff00ff00
#define ACCESS (DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE)
#define SHARED_NAME L"Local\\lsw-dxgi-test"

#ifndef STATUS_INVALID_PARAMETER
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#endif

/* what is needed of d3dkmthk.h, which mingw-w64 has not had for long */
typedef struct {
	HDC hDc;
	UINT hAdapter;
	LUID AdapterLuid;
	UINT VidPnSourceId;
} OPENADAPTERFROMHDC;

typedef struct {
	HANDLE hProcess;
	UINT hAdapter;
	UINT MemorySegmentGroup;
	UINT64 Budget;
	UINT64 CurrentUsage;
	UINT64 CurrentReservation;
	UINT64 AvailableForReservation;
	UINT PhysicalAdapterIndex;
} QUERYVIDEOMEMORYINFO;

NTSTATUS WINAPI D3DKMTOpenAdapterFromHdc(OPENADAPTERFROMHDC *desc);
NTSTATUS WINAPI D3DKMTQueryVideoMemoryInfo(QUERYVIDEOMEMORYINFO *desc);
NTSTATUS WINAPI D3DKMTCloseAdapter(const UINT *adapter);

static IDXGIFactory5 *factory;
static ID3D11Device1 *dev;
static ID3D11DeviceContext *ctx;
static LUID luid;
static HWND window;
static unsigned int messages;	/* number of WM_APP */
static IDXGISwapChain1 *busy;	/* used by the window procedure */
static unsigned int busy_calls;

/* Errors of the kind that this looks for make programs wait for ever: say so and give up. */
static HANDLE done;
static const char *current;

static DWORD WINAPI watch(void *arg)
{
	if (WaitForSingleObject(done, 20000) == WAIT_TIMEOUT) {
		CHECK(0, "%s hangs", current);
		ExitProcess(finish("dxgi"));
	}
	return 0;
}

static void watched(const char *name, void (*fn)(void))
{
	HANDLE thread;

	current = name;
	done = CreateEventW(NULL, FALSE, FALSE, NULL);
	thread = CreateThread(NULL, 0, watch, NULL, 0, NULL);
	fn();
	SetEvent(done);
	WaitForSingleObject(thread, INFINITE);
	CloseHandle(thread);
	CloseHandle(done);
}

static void pump(DWORD ms)
{
	DWORD start = GetTickCount();
	MSG msg;

	do {
		while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		Sleep(5);
	} while (GetTickCount() - start < ms);
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	if (msg == WM_APP)
		messages++;
	if (busy && (msg == WM_SIZE || msg == WM_WINDOWPOSCHANGED)) {
		DXGI_FRAME_STATISTICS stats;

		IDXGISwapChain1_GetFrameStatistics(busy, &stats);
		IDXGISwapChain1_Present(busy, 0, 0);
		busy_calls++;
	}
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static void open_window(void)
{
	window = CreateWindowExW(0, L"lsw dxgi", L"lsw dxgi", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
				 50, 50, 400, 300, NULL, NULL, NULL, NULL);
	CHECK(window != NULL);
	pump(100);
}

static IDXGISwapChain1 *chain(DXGI_SWAP_EFFECT effect, IDXGIOutput *restrict_to)
{
	DXGI_SWAP_CHAIN_DESC1 desc = {
		.Width = 300, .Height = 200, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
		.SampleDesc = { 1, 0 }, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
		.BufferCount = effect == DXGI_SWAP_EFFECT_DISCARD ? 1 : 2, .SwapEffect = effect,
	};
	IDXGISwapChain1 *swapchain = NULL;
	HRESULT hr;

	hr = IDXGIFactory5_CreateSwapChainForHwnd(factory, (IUnknown *)dev, window, &desc, NULL,
						  restrict_to, &swapchain);
	CHECK(hr == S_OK, "%#lx", hr);
	return swapchain;
}

static BOOL fullscreen(IDXGISwapChain1 *swapchain)
{
	BOOL on = -1;
	HRESULT hr = IDXGISwapChain1_GetFullscreenState(swapchain, &on, NULL);

	CHECK(hr == S_OK, "%#lx", hr);
	return on;
}

static void test_adapter(void)
{
	static const char *const names[] = {
		"D3DKMTOpenAdapterFromHdc", "D3DKMTCloseAdapter", "D3DKMTQueryAdapterInfo", "D3DKMTEscape",
		"D3DKMTCreateDevice", "D3DKMTDestroyDevice", "D3DKMTOpenResource",
	};
	OPENADAPTERFROMHDC from_dc = { 0 };
	QUERYVIDEOMEMORYINFO memory = { 0 };
	DXGI_QUERY_VIDEO_MEMORY_INFO info;
	IDXGIAdapter3 *adapter = NULL;
	DXGI_ADAPTER_DESC desc;
	NTSTATUS status;
	DWORD cookie, value = 0;
	HRESULT hr;
	HDC dc;
	int i;

	hr = IDXGIFactory5_EnumAdapterByLuid(factory, luid, &IID_IDXGIAdapter3, (void **)&adapter);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IDXGIFactory5_EnumAdapterByLuid(factory, luid, &IID_IDXGIAdapter3, NULL);
	CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);
	if (adapter) {
		hr = IDXGIAdapter3_GetDesc(adapter, &desc);
		CHECK(hr == S_OK && !memcmp(&desc.AdapterLuid, &luid, sizeof(luid)), "%#lx", hr);
		hr = IDXGIAdapter3_QueryVideoMemoryInfo(adapter, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
							&info);
		CHECK(hr == S_OK && info.Budget, "%#lx, %llu", hr, info.Budget);
		IDXGIAdapter3_Release(adapter);
	}

	CHECK(IDXGIFactory5_IsCurrent(factory));
	hr = IDXGIFactory5_CheckFeatureSupport(factory, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &value, 1);
	CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);
	hr = IDXGIFactory5_RegisterStereoStatusWindow(factory, window, WM_APP, &cookie);
	CHECK(hr == S_OK, "%#lx", hr);
	IDXGIFactory5_UnregisterStereoStatus(factory, cookie);

	/* programs may get these from any of the three, depending on their import libraries */
	for (i = 0; i < ARRAYSIZE(names); i++) {
		FARPROC proc = GetProcAddress(GetModuleHandleW(L"gdi32"), names[i]);

		CHECK(proc && GetProcAddress(GetModuleHandleW(L"dxgi"), names[i]) == proc, "%s", names[i]);
		CHECK(proc && GetProcAddress(GetModuleHandleW(L"d3d11"), names[i]) == proc, "%s", names[i]);
	}

	/* the kernel's view of the same adapter */
	dc = GetDC(window);
	from_dc.hDc = dc;
	status = D3DKMTOpenAdapterFromHdc(&from_dc);
	CHECK(!status, "%#lx", status);
	if (!status) {
		CHECK(!memcmp(&from_dc.AdapterLuid, &luid, sizeof(luid)), "%#lx, not %#lx",
		      from_dc.AdapterLuid.LowPart, luid.LowPart);
		memory.hAdapter = from_dc.hAdapter;
		status = D3DKMTQueryVideoMemoryInfo(&memory);
		CHECK(!status && memory.Budget, "%#lx, %llu", status, memory.Budget);
		CHECK(!D3DKMTCloseAdapter(&from_dc.hAdapter));
	}
	ReleaseDC(window, dc);
	from_dc.hDc = dc = CreateCompatibleDC(NULL);
	status = D3DKMTOpenAdapterFromHdc(&from_dc);
	CHECK(status == STATUS_INVALID_PARAMETER, "%#lx", status);
	DeleteDC(dc);
}

static void test_present(void)
{
	IDXGISwapChain1 *swapchain = chain(DXGI_SWAP_EFFECT_FLIP_DISCARD, NULL);
	RECT dirty = { 10, 10, 50, 50 };
	DXGI_PRESENT_PARAMETERS params = { 1, &dirty };
	IDXGIOutput *output = (IDXGIOutput *)1;
	HRESULT hr;
	int i;

	if (!swapchain)
		return;
	/* only possible with the sequential model; what comes after it still has to work */
	hr = IDXGISwapChain1_Present1(swapchain, 0, 0, &params);
	CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);
	for (i = 0; i < 5; i++) {
		hr = IDXGISwapChain1_Present(swapchain, 0, 0);
		CHECK(hr == S_OK, "%d: %#lx", i, hr);
	}
	hr = IDXGISwapChain1_GetRestrictToOutput(swapchain, &output);
	CHECK(hr == S_OK && !output, "%#lx, %p", hr, output);
	IDXGISwapChain1_Release(swapchain);
}

/* The buffers of Direct3D 12 are used in turn, and from the first one again after a change of size. */
static void test_resize12(void)
{
	D3D12_COMMAND_QUEUE_DESC queue_desc = { D3D12_COMMAND_LIST_TYPE_DIRECT };
	DXGI_SWAP_CHAIN_DESC1 desc = {
		.Width = 300, .Height = 200, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = { 1, 0 },
		.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2,
		.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
	};
	IDXGISwapChain1 *swapchain = NULL;
	IDXGISwapChain3 *swapchain3 = NULL;
	ID3D12CommandQueue *queue = NULL;
	ID3D12Device *device = NULL;
	ID3D12Fence *fence = NULL;
	UINT index;
	HRESULT hr;
	int i;

	hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr)
		return;
	hr = ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IDXGIFactory5_CreateSwapChainForHwnd(factory, (IUnknown *)queue, window, &desc, NULL, NULL,
						  &swapchain);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!hr) {
		IDXGISwapChain1_QueryInterface(swapchain, &IID_IDXGISwapChain3, (void **)&swapchain3);
		/* the size stays the same the first time */
		for (i = 1; i < 4; i++) {
			hr = IDXGISwapChain3_Present(swapchain3, 0, 0);
			CHECK(hr == S_OK, "%#lx", hr);
			index = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain3);
			CHECK(index == 1, "%d: %u", i, index);
			ID3D12CommandQueue_Signal(queue, fence, i);
			hr = ID3D12Fence_SetEventOnCompletion(fence, i, NULL);
			CHECK(hr == S_OK, "%#lx", hr);
			hr = IDXGISwapChain3_ResizeBuffers(swapchain3, 0, 300 * i, 200, DXGI_FORMAT_UNKNOWN, 0);
			CHECK(hr == S_OK, "%#lx", hr);
			index = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain3);
			CHECK(!index, "%d: %u", i, index);
		}
		IDXGISwapChain3_Release(swapchain3);
		IDXGISwapChain1_Release(swapchain);
	}
	ID3D12Fence_Release(fence);
	ID3D12CommandQueue_Release(queue);
	ID3D12Device_Release(device);
}

static void test_restrict(void)
{
	IDXGIOutput *output = NULL, *found = NULL;
	IDXGISwapChain1 *swapchain;
	IDXGIAdapter1 *adapter;
	HRESULT hr;

	hr = IDXGIFactory5_EnumAdapters1(factory, 0, &adapter);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IDXGIAdapter1_EnumOutputs(adapter, 0, &output);
	CHECK(hr == S_OK, "%#lx", hr);
	IDXGIAdapter1_Release(adapter);
	swapchain = chain(DXGI_SWAP_EFFECT_FLIP_DISCARD, output);
	if (swapchain) {
		hr = IDXGISwapChain1_GetRestrictToOutput(swapchain, &found);
		CHECK(hr == S_OK && found == output, "%#lx", hr);
		if (found)
			IDXGIOutput_Release(found);
		IDXGISwapChain1_Release(swapchain);
	}
	if (output)
		IDXGIOutput_Release(output);
}

/* Programs try one description after the other and need to know which ones don't work. */
static void test_refused_chains(void)
{
	static const struct { UINT count; DXGI_SWAP_EFFECT effect; DXGI_FORMAT format; HRESULT hr; } tests[] = {
		{ 2, DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_FORMAT_UNKNOWN, E_INVALIDARG },
		{ 1, DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_ERROR_INVALID_CALL },
		{ 17, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_ERROR_INVALID_CALL },
		{ 2, 2, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_ERROR_INVALID_CALL },
		{ 1, DXGI_SWAP_EFFECT_SEQUENTIAL, DXGI_FORMAT_R8G8B8A8_UNORM, S_OK },
		{ 16, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, DXGI_FORMAT_R8G8B8A8_UNORM, S_OK },
	};
	DXGI_SWAP_CHAIN_DESC1 desc = {
		.Width = 300, .Height = 200, .SampleDesc = { 1, 0 },
		.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
	};
	IDXGISwapChain1 *swapchain;
	HRESULT hr;
	int i;

	for (i = 0; i < ARRAYSIZE(tests); i++) {
		desc.BufferCount = tests[i].count;
		desc.SwapEffect = tests[i].effect;
		desc.Format = tests[i].format;
		swapchain = NULL;
		hr = IDXGIFactory5_CreateSwapChainForHwnd(factory, (IUnknown *)dev, window, &desc, NULL, NULL,
							  &swapchain);
		CHECK(hr == tests[i].hr && !swapchain == !!hr, "%d: %#lx", i, hr);
		if (swapchain)
			IDXGISwapChain1_Release(swapchain);
	}
}

static DWORD WINAPI change_modes(void *arg)
{
	IDXGISwapChain1 *swapchain = arg;
	HRESULT hr;
	int i;

	for (i = 0; i < 4; i++) {
		hr = IDXGISwapChain1_SetFullscreenState(swapchain, !(i & 1), NULL);
		CHECK(hr == S_OK, "%d: %#lx", i, hr);
		hr = IDXGISwapChain1_Present(swapchain, 0, 0);
		CHECK(SUCCEEDED(hr), "%d: %#lx", i, hr);
	}
	return 0;
}

/* Changing to full screen sends messages to the window, whose thread uses the swap chain too. */
static void test_window_thread(void)
{
	IDXGISwapChain1 *swapchain = chain(DXGI_SWAP_EFFECT_FLIP_DISCARD, NULL);
	HANDLE thread;
	RECT rect;

	if (!swapchain)
		return;
	busy = swapchain;
	busy_calls = 0;
	thread = CreateThread(NULL, 0, change_modes, swapchain, 0, NULL);
	while (MsgWaitForMultipleObjects(1, &thread, FALSE, INFINITE, QS_ALLINPUT) != WAIT_OBJECT_0)
		pump(0);
	CloseHandle(thread);
	busy = NULL;
	CHECK(busy_calls >= 4, "%u", busy_calls);
	CHECK(!fullscreen(swapchain));
	GetWindowRect(window, &rect);
	CHECK(rect.left == 50 && rect.right == 450, "%ld-%ld", rect.left, rect.right);
	IDXGISwapChain1_Release(swapchain);
}

static void alt_enter(void)
{
	static const struct { WORD key; DWORD flags; } keys[] = {
		{ VK_MENU, 0 }, { VK_RETURN, 0 }, { VK_RETURN, KEYEVENTF_KEYUP },
		{ VK_MENU, KEYEVENTF_KEYUP },
	};
	INPUT input = { .type = INPUT_KEYBOARD };
	int i;

	for (i = 0; i < 4; i++) {
		input.ki.wVk = keys[i].key;
		input.ki.wScan = MapVirtualKeyW(keys[i].key, MAPVK_VK_TO_VSC);
		input.ki.dwFlags = keys[i].flags;
		SendInput(1, &input, sizeof(input));
	}
	pump(300);
}

static void test_alt_enter(void)
{
	IDXGISwapChain1 *swapchain = chain(DXGI_SWAP_EFFECT_FLIP_DISCARD, NULL);
	IDXGIFactory5 *other;
	HRESULT hr;
	int i;

	if (!swapchain)
		return;
	for (i = 0; i < 20 && GetForegroundWindow() != window; i++) {
		SetForegroundWindow(window);
		pump(100);
	}
	CHECK(GetForegroundWindow() == window && GetFocus() == window);

	alt_enter();
	CHECK(fullscreen(swapchain) == TRUE);
	alt_enter();
	CHECK(fullscreen(swapchain) == FALSE);

	hr = IDXGIFactory5_MakeWindowAssociation(factory, window, DXGI_MWA_VALID + 1);
	CHECK(hr == DXGI_ERROR_INVALID_CALL, "%#lx", hr);
	for (i = DXGI_MWA_NO_WINDOW_CHANGES; i <= DXGI_MWA_NO_ALT_ENTER; i <<= 1) {
		hr = IDXGIFactory5_MakeWindowAssociation(factory, window, i);
		CHECK(hr == S_OK, "%#lx", hr);
		alt_enter();
		CHECK(fullscreen(swapchain) == FALSE, "flag %d", i);
		if (fullscreen(swapchain))
			alt_enter();
	}
	hr = IDXGIFactory5_MakeWindowAssociation(factory, window, 0);
	CHECK(hr == S_OK, "%#lx", hr);

	/* only the factory that the swap chain comes from counts */
	hr = CreateDXGIFactory2(0, &IID_IDXGIFactory5, (void **)&other);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IDXGIFactory5_MakeWindowAssociation(other, window, DXGI_MWA_NO_ALT_ENTER);
	CHECK(hr == S_OK, "%#lx", hr);
	alt_enter();
	CHECK(fullscreen(swapchain) == TRUE);
	alt_enter();
	CHECK(fullscreen(swapchain) == FALSE);
	IDXGIFactory5_Release(other);

	/* nothing may be left of the swap chain when it is gone */
	IDXGISwapChain1_Release(swapchain);
	alt_enter();
	CHECK(IsWindow(window));
}

static void test_occlusion(void)
{
	IDXGISwapChain1 *swapchain = chain(DXGI_SWAP_EFFECT_DISCARD, NULL);
	HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
	DWORD cookies[2] = { 0 };
	HRESULT hr;

	if (!swapchain)
		return;
	hr = IDXGIFactory5_RegisterOcclusionStatusWindow(factory, window, WM_APP, &cookies[0]);
	CHECK(hr == S_OK && cookies[0], "%#lx", hr);
	hr = IDXGIFactory5_RegisterOcclusionStatusEvent(factory, event, &cookies[1]);
	CHECK(hr == S_OK && cookies[1] && cookies[1] != cookies[0], "%#lx", hr);

	/* there is a first message at once, some programs don't draw before it */
	messages = 0;
	pump(50);
	CHECK(messages == 1, "%u", messages);
	CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);

	/* programs stop to draw when they are told so, and wait until the window is visible again */
	messages = 0;
	ShowWindow(window, SW_MINIMIZE);
	pump(200);
	hr = IDXGISwapChain1_Present(swapchain, 0, 0);
	CHECK(hr == DXGI_STATUS_OCCLUDED, "%#lx", hr);
	pump(300);
	CHECK(!messages, "%u", messages);
	ShowWindow(window, SW_RESTORE);
	pump(500);
	CHECK(messages, "no message");
	CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
	hr = IDXGISwapChain1_Present(swapchain, 0, 0);
	CHECK(hr == S_OK, "%#lx", hr);

	IDXGIFactory5_UnregisterOcclusionStatus(factory, cookies[0]);
	IDXGIFactory5_UnregisterOcclusionStatus(factory, cookies[1]);
	messages = 0;
	ShowWindow(window, SW_MINIMIZE);
	pump(200);
	IDXGISwapChain1_Present(swapchain, 0, 0);
	ShowWindow(window, SW_RESTORE);
	pump(500);
	CHECK(!messages, "%u", messages);
	IDXGISwapChain1_Release(swapchain);
	CloseHandle(event);
}

static DWORD pixel(ID3D11Texture2D *texture)
{
	D3D11_MAPPED_SUBRESOURCE map;
	D3D11_TEXTURE2D_DESC desc;
	ID3D11Texture2D *staging;
	DWORD color = 0;
	HRESULT hr;

	ID3D11Texture2D_GetDesc(texture, &desc);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = desc.MiscFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	hr = ID3D11Device1_CreateTexture2D(dev, &desc, NULL, &staging);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr)
		return 0;
	ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)texture);
	hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &map);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!hr) {
		color = *(DWORD *)((BYTE *)map.pData + 5 * map.RowPitch + 5 * 4);
		ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
	}
	ID3D11Texture2D_Release(staging);
	return color;
}

/* returns when it is done, as other processes don't know about this one's queue */
static void fill(ID3D11Texture2D *texture, float r, float g)
{
	D3D11_QUERY_DESC desc = { D3D11_QUERY_EVENT };
	float color[4] = { r, g, 0, 1 };
	ID3D11RenderTargetView *view;
	ID3D11Query *query;
	HRESULT hr;

	hr = ID3D11Device1_CreateRenderTargetView(dev, (ID3D11Resource *)texture, NULL, &view);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr)
		return;
	ID3D11DeviceContext_ClearRenderTargetView(ctx, view, color);
	ID3D11RenderTargetView_Release(view);
	hr = ID3D11Device1_CreateQuery(dev, &desc, &query);
	CHECK(hr == S_OK, "%#lx", hr);
	ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)query);
	while (ID3D11DeviceContext_GetData(ctx, (ID3D11Asynchronous *)query, NULL, 0, 0) == S_FALSE)
		Sleep(1);
	ID3D11Query_Release(query);
}

enum how { GLOBAL, HANDLE_NT, BY_NAME };

/* the other process: finds a red texture and makes it green */
static int child(enum how how, HANDLE handle)
{
	ID3D11Texture2D *texture = NULL;
	IDXGIKeyedMutex *mutex = NULL;
	HRESULT hr;

	if (how == GLOBAL)
		hr = ID3D11Device1_OpenSharedResource(dev, handle, &IID_ID3D11Texture2D, (void **)&texture);
	else if (how == HANDLE_NT)
		hr = ID3D11Device1_OpenSharedResource1(dev, handle, &IID_ID3D11Texture2D, (void **)&texture);
	else
		hr = ID3D11Device1_OpenSharedResourceByName(dev, SHARED_NAME, ACCESS, &IID_ID3D11Texture2D,
							    (void **)&texture);
	CHECK(hr == S_OK && texture, "%#lx", hr);
	if (!texture)
		return 1;
	ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIKeyedMutex, (void **)&mutex);
	if (mutex) {
		hr = IDXGIKeyedMutex_AcquireSync(mutex, 0, 0);
		CHECK(hr == WAIT_TIMEOUT, "%#lx", hr);
		hr = IDXGIKeyedMutex_AcquireSync(mutex, 1, 2000);
		CHECK(hr == S_OK, "%#lx", hr);
	}
	CHECK(pixel(texture) == RED, "%#lx", pixel(texture));
	fill(texture, 0, 1);
	if (mutex) {
		hr = IDXGIKeyedMutex_ReleaseSync(mutex, 2);
		CHECK(hr == S_OK, "%#lx", hr);
		IDXGIKeyedMutex_Release(mutex);
	}
	ID3D11Texture2D_Release(texture);
	return failures;
}

static int run_child(enum how how, HANDLE handle)
{
	STARTUPINFOW info = { sizeof(info) };
	WCHAR path[MAX_PATH], line[MAX_PATH + 64];
	PROCESS_INFORMATION process;
	DWORD code = 99;

	GetModuleFileNameW(NULL, path, ARRAYSIZE(path));
	/* shared handles are pointer-sized in 64-bit processes, not 32-bit kernel handles */
	swprintf(line, ARRAYSIZE(line), L"\"%ls\" child %d %llu", path, how, (unsigned long long)(ULONG_PTR)handle);
	if (!CreateProcessW(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &info, &process))
		return -1;
	if (WaitForSingleObject(process.hProcess, 15000) == WAIT_TIMEOUT)
		TerminateProcess(process.hProcess, 98);
	GetExitCodeProcess(process.hProcess, &code);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return code;
}

static ID3D11Texture2D *shared_texture(UINT flags)
{
	D3D11_TEXTURE2D_DESC desc = {
		.Width = SIZE, .Height = SIZE, .MipLevels = 1, .ArraySize = 1,
		.Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = { 1, 0 },
		.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, .MiscFlags = flags,
	};
	ID3D11Texture2D *texture = NULL;
	HRESULT hr = ID3D11Device1_CreateTexture2D(dev, &desc, NULL, &texture);

	CHECK(hr == S_OK, "flags %#x: %#lx", flags, hr);
	return texture;
}

/* Not all drivers can share memory, and Wine doesn't offer it to 32-bit programs with some. */
static BOOL can_share(void)
{
	ID3D11Texture2D *texture = shared_texture(D3D11_RESOURCE_MISC_SHARED);
	IDXGIResource *resource;
	HANDLE handle = NULL;

	if (!texture)
		return FALSE;
	ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIResource, (void **)&resource);
	IDXGIResource_GetSharedHandle(resource, &handle);
	IDXGIResource_Release(resource);
	ID3D11Texture2D_Release(texture);
	return handle != NULL;
}

static void test_share(void)
{
	static const struct { UINT flags; enum how how; } tests[] = {
		{ D3D11_RESOURCE_MISC_SHARED, GLOBAL },
		{ D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX, GLOBAL },
		{ D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE, HANDLE_NT },
		{ D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE, HANDLE_NT },
		{ D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE, BY_NAME },
	};
	SECURITY_ATTRIBUTES inherit = { sizeof(inherit), NULL, TRUE };
	ID3D11Texture2D *texture;
	IDXGIKeyedMutex *mutex;
	IDXGIResource1 *resource;
	HANDLE handle, second;
	int i, code;
	HRESULT hr;

	for (i = 0; i < ARRAYSIZE(tests); i++) {
		texture = shared_texture(tests[i].flags);
		if (!texture)
			continue;
		mutex = NULL;
		if (tests[i].flags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) {
			ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIKeyedMutex, (void **)&mutex);
			CHECK(mutex != NULL);
			hr = IDXGIKeyedMutex_AcquireSync(mutex, 0, 1000);
			CHECK(hr == S_OK, "%d: %#lx", i, hr);
		}
		fill(texture, 1, 0);
		if (mutex) {
			hr = IDXGIKeyedMutex_ReleaseSync(mutex, 1);
			CHECK(hr == S_OK, "%d: %#lx", i, hr);
		}

		handle = NULL;
		ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIResource1, (void **)&resource);
		if (tests[i].how == GLOBAL) {
			hr = IDXGIResource1_GetSharedHandle(resource, &handle);
			CHECK(hr == S_OK && handle, "%d: %#lx", i, hr);
		} else {
			const WCHAR *name = tests[i].how == BY_NAME ? SHARED_NAME : NULL;

			hr = IDXGIResource1_CreateSharedHandle(resource, &inherit, ACCESS, name, &handle);
			CHECK(hr == S_OK && handle, "%d: %#lx", i, hr);
			if (name) {
				second = NULL;
				hr = IDXGIResource1_CreateSharedHandle(resource, NULL, ACCESS, name, &second);
				CHECK(hr == DXGI_ERROR_NAME_ALREADY_EXISTS && !second, "%#lx", hr);
			}
		}
		IDXGIResource1_Release(resource);

		if (handle) {
			code = run_child(tests[i].how, handle);
			CHECK(!code, "%d: child returned %d", i, code);
			if (mutex && !code) {
				hr = IDXGIKeyedMutex_AcquireSync(mutex, 2, 2000);
				CHECK(hr == S_OK, "%d: %#lx", i, hr);
			}
			CHECK(pixel(texture) == GREEN, "%d: %#lx", i, pixel(texture));
			if (tests[i].how != GLOBAL)
				CloseHandle(handle);
		}
		if (mutex)
			IDXGIKeyedMutex_Release(mutex);
		ID3D11Texture2D_Release(texture);
	}

	texture = NULL;
	hr = ID3D11Device1_OpenSharedResourceByName(dev, L"Local\\lsw-dxgi-none", ACCESS,
						    &IID_ID3D11Texture2D, (void **)&texture);
	CHECK(FAILED(hr) && !texture, "%#lx", hr);
}

/* Textures of Direct3D 12, also with a name and opened by Direct3D 11. */
static void test_share12(void)
{
	D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = SIZE, .Height = SIZE,
		.DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
		.SampleDesc = { 1, 0 }, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
						 D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
	};
	SECURITY_ATTRIBUTES inherit = { sizeof(inherit), NULL, TRUE };
	HANDLE handle = NULL, second = NULL;
	ID3D12Resource *resource = NULL, *opened = NULL;
	ID3D11Texture2D *texture = NULL;
	ID3D12Device *device = NULL;
	DWORD flags = 0;
	HRESULT hr;
	int code;

	hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr)
		return;
	hr = ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_SHARED, &desc,
						  D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
						  (void **)&resource);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr)
		goto out;
	hr = ID3D12Device_CreateSharedHandle(device, (ID3D12DeviceChild *)resource, &inherit, GENERIC_ALL,
					     SHARED_NAME, &handle);
	CHECK(hr == S_OK && handle, "%#lx", hr);
	CHECK(GetHandleInformation(handle, &flags) && flags & HANDLE_FLAG_INHERIT, "%#lx", flags);
	hr = ID3D12Device_CreateSharedHandle(device, (ID3D12DeviceChild *)resource, NULL, GENERIC_ALL,
					     SHARED_NAME, &second);
	CHECK(hr == DXGI_ERROR_NAME_ALREADY_EXISTS && !second, "%#lx", hr);
	second = NULL;
	hr = ID3D12Device_OpenSharedHandleByName(device, SHARED_NAME, GENERIC_ALL, &second);
	CHECK(hr == S_OK && second, "%#lx", hr);
	if (second) {
		hr = ID3D12Device_OpenSharedHandle(device, second, &IID_ID3D12Resource, (void **)&opened);
		CHECK(hr == S_OK, "%#lx", hr);
		if (opened)
			ID3D12Resource_Release(opened);
		CloseHandle(second);
	}

	hr = ID3D11Device1_OpenSharedResource1(dev, handle, &IID_ID3D11Texture2D, (void **)&texture);
	CHECK(hr == S_OK, "%#lx", hr);
	if (texture) {
		fill(texture, 1, 0);
		code = run_child(BY_NAME, NULL);
		CHECK(!code, "child returned %d", code);
		CHECK(pixel(texture) == GREEN, "%#lx", pixel(texture));
		ID3D11Texture2D_Release(texture);
	}
	CloseHandle(handle);
	second = (HANDLE)1;
	hr = ID3D12Device_OpenSharedHandleByName(device, L"Local\\lsw-dxgi-none", GENERIC_ALL, &second);
	CHECK(FAILED(hr) && !second, "%#lx, %p", hr, second);
out:
	if (resource)
		ID3D12Resource_Release(resource);
	ID3D12Device_Release(device);
}

#define WATCH(fn) do { \
	LONG before = failures; \
	if (!test_wanted(#fn)) \
		break; \
	watched(#fn, fn); \
	printf("%-4s %s\n", failures == before ? "ok" : "FAIL", #fn); \
	fflush(stdout); \
} while (0)

int main(int argc, char **argv)
{
	WNDCLASSW class = { .lpfnWndProc = window_proc, .lpszClassName = L"lsw dxgi" };
	DXGI_ADAPTER_DESC1 desc;
	IDXGIAdapter1 *adapter;
	ID3D11Device *device;
	HRESULT hr;

	hr = CreateDXGIFactory2(0, &IID_IDXGIFactory5, (void **)&factory);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IDXGIFactory5_EnumAdapters1(factory, 0, &adapter);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr)
		return finish("dxgi");
	IDXGIAdapter1_GetDesc1(adapter, &desc);
	luid = desc.AdapterLuid;
	hr = D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0,
			       D3D11_SDK_VERSION, &device, NULL, &ctx);
	IDXGIAdapter1_Release(adapter);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr)
		return finish("dxgi");
	ID3D11Device_QueryInterface(device, &IID_ID3D11Device1, (void **)&dev);
	ID3D11Device_Release(device);

	if (argc > 3 && !strcmp(argv[1], "child"))
		return child(atoi(argv[2]), (HANDLE)(ULONG_PTR)strtoull(argv[3], NULL, 10));

	RegisterClassW(&class);
	open_window();
	WATCH(test_adapter);
	WATCH(test_present);
	WATCH(test_resize12);
	WATCH(test_restrict);
	WATCH(test_refused_chains);
	WATCH(test_window_thread);
	WATCH(test_alt_enter);
	WATCH(test_occlusion);
	if (can_share()) {
		WATCH(test_share);
		WATCH(test_share12);
	} else {
		printf("skip sharing, the driver can't\n");
	}
	DestroyWindow(window);
	ID3D11DeviceContext_Release(ctx);
	ID3D11Device1_Release(dev);
	IDXGIFactory5_Release(factory);
	return finish("dxgi");
}
