// SPDX-License-Identifier: LGPL-2.1-or-later
/* Direct3D 12: draw, compute, bind descriptors and present, then look at the pixels. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS	/* for the methods that return structures */
#define INITGUID
#include "wintest.h"
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>

#define SIZE 64
#define PITCH 256	/* D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, and SIZE * 4 */

static const char hlsl[] =
	"cbuffer cb : register(b0) { float4 tint; };\n"
	"struct v2p { float4 pos : SV_Position; float4 col : COLOR; };\n"
	"v2p vs(float2 pos : POSITION, float4 col : COLOR)\n"
	"{ v2p o; o.pos = float4(pos, 0.5, 1); o.col = col; return o; }\n"
	"float4 ps(v2p i) : SV_Target { return i.col * tint; }\n"
	"RWStructuredBuffer<uint> buf : register(u0);\n"
	"[numthreads(16, 1, 1)] void cs(uint3 id : SV_DispatchThreadID)\n"
	"{ buf[id.x] = id.x * id.x + 7; }\n";

static ID3D12Device *dev;
static ID3D12CommandQueue *queue;
static ID3D12CommandAllocator *allocator;
static ID3D12GraphicsCommandList *list;
static ID3D12Fence *fence;
static HANDLE fence_event;
static UINT64 fence_value;
static HWND window;

/* Execute what was recorded, wait for it, and start over. */
static void flush(void)
{
	HRESULT hr = ID3D12GraphicsCommandList_Close(list);

	CHECK(hr == S_OK, "%#lx", hr);
	ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
	CHECK(ID3D12CommandQueue_Signal(queue, fence, ++fence_value) == S_OK);
	CHECK(ID3D12Fence_SetEventOnCompletion(fence, fence_value, fence_event) == S_OK);
	CHECK(WaitForSingleObject(fence_event, 60000) == WAIT_OBJECT_0);
	ID3D12CommandAllocator_Reset(allocator);
	ID3D12GraphicsCommandList_Reset(list, allocator, NULL);
}

static ID3DBlob *compile(const char *entry, const char *target)
{
	ID3DBlob *code = NULL, *errors = NULL;
	HRESULT hr = D3DCompile(hlsl, sizeof(hlsl) - 1, NULL, NULL, NULL, entry, target, 0, 0,
				&code, &errors);

	CHECK(hr == S_OK, "%s: %#lx %s", entry, hr,
	      errors ? (char *)ID3D10Blob_GetBufferPointer(errors) : "");
	return code;
}

static ID3D12Resource *buffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_FLAGS flags,
			      D3D12_RESOURCE_STATES state, const void *data)
{
	D3D12_HEAP_PROPERTIES heap = { .Type = type };
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1,
		.DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = { 1, 0 },
		.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = flags,
	};
	ID3D12Resource *res = NULL;
	HRESULT hr = ID3D12Device_CreateCommittedResource(dev, &heap, 0, &desc, state, NULL,
							  &IID_ID3D12Resource, (void **)&res);
	void *map;

	CHECK(hr == S_OK, "%#lx", hr);
	if (res && data && ID3D12Resource_Map(res, 0, NULL, &map) == S_OK) {
		memcpy(map, data, size);
		ID3D12Resource_Unmap(res, 0, NULL);
	}
	return res;
}

static void transition(ID3D12Resource *res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER b = {
		.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
		.Transition = { res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after },
	};
	ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
}

static BOOL close_to(DWORD a, DWORD b)
{
	int i;

	for (i = 0; i < 32; i += 8)
		if (abs((int)(a >> i & 255) - (int)(b >> i & 255)) > 2)
			return FALSE;
	return TRUE;
}

static void test_create(void)
{
	D3D12_COMMAND_QUEUE_DESC qd = { .Type = D3D12_COMMAND_LIST_TYPE_DIRECT };
	D3D12_FEATURE_DATA_SHADER_MODEL sm = { D3D_SHADER_MODEL_6_0 };
	D3D12_FEATURE_DATA_D3D12_OPTIONS options = { 0 };
	HRESULT hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev);

	CHECK(hr == S_OK, "%#lx", hr);
	if (!dev)
		return;
	ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm));
	ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
	printf("     shader model %x.%x, resource binding tier %d\n", sm.HighestShaderModel >> 4,
	       sm.HighestShaderModel & 15, options.ResourceBindingTier);
	/* vkd3d-proton ships d3d12core.dll, Wine's own vkd3d does not load one */
	CHECK(GetModuleHandleW(L"d3d12core.dll") != NULL);
	CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue) == S_OK);
	CHECK(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
		&IID_ID3D12CommandAllocator, (void **)&allocator) == S_OK);
	CHECK(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
		&IID_ID3D12GraphicsCommandList, (void **)&list) == S_OK);
	CHECK(ID3D12Device_CreateFence(dev, 0, 0, &IID_ID3D12Fence, (void **)&fence) == S_OK);
	fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);
}

static ID3D12RootSignature *root_signature(const D3D12_ROOT_PARAMETER *param)
{
	D3D12_ROOT_SIGNATURE_DESC desc = {
		.NumParameters = 1, .pParameters = param,
		.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT,
	};
	ID3D12RootSignature *sig = NULL;
	ID3DBlob *blob = NULL;

	CHECK(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL) == S_OK);
	if (blob) {
		CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob),
			ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&sig) == S_OK);
		ID3D10Blob_Release(blob);
	}
	return sig;
}

static ID3D12RootSignature *draw_sig;
static ID3D12PipelineState *draw_pso;
static ID3D12Resource *vb;

/* Draw to @target, which is in state @state, and check the result. */
static void draw_and_check(ID3D12Resource *target, D3D12_RESOURCE_STATES state)
{
	static const float clear[4] = { 0.25f, 0, 0, 1 }, tint[4] = { 1, 0.5f, 1, 1 };
	D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1 };
	D3D12_VERTEX_BUFFER_VIEW vbv = { ID3D12Resource_GetGPUVirtualAddress(vb), 72, 24 };
	D3D12_VIEWPORT vp = { 0, 0, SIZE, SIZE, 0, 1 };
	D3D12_RECT scissor = { 0, 0, SIZE, SIZE };
	ID3D12Resource *readback = buffer(D3D12_HEAP_TYPE_READBACK, PITCH * SIZE, 0,
					  D3D12_RESOURCE_STATE_COPY_DEST, NULL);
	D3D12_TEXTURE_COPY_LOCATION src = {
		.pResource = target, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
	}, dst = {
		.pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
		.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, SIZE, SIZE, 1, PITCH },
	};
	D3D12_CPU_DESCRIPTOR_HANDLE rtv;
	ID3D12DescriptorHeap *heap = NULL;
	DWORD *px = NULL;

	CHECK(ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap) == S_OK);
	rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
	ID3D12Device_CreateRenderTargetView(dev, target, NULL, rtv);

	if (state != D3D12_RESOURCE_STATE_RENDER_TARGET)
		transition(target, state, D3D12_RESOURCE_STATE_RENDER_TARGET);
	ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, clear, 0, NULL);
	ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
	ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, draw_sig);
	ID3D12GraphicsCommandList_SetPipelineState(list, draw_pso);
	ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(list, 0, 4, tint, 0);
	ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D12GraphicsCommandList_IASetVertexBuffers(list, 0, 1, &vbv);
	ID3D12GraphicsCommandList_RSSetViewports(list, 1, &vp);
	ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &scissor);
	ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
	transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
	transition(target, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
	flush();

	CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&px) == S_OK);
	if (px) {
		CHECK(close_to(px[(SIZE - 4) * SIZE + 4], 0xff008000), "%#lx", px[(SIZE - 4) * SIZE + 4]);
		CHECK(close_to(px[4 * SIZE + SIZE - 4], 0xff000040), "%#lx", px[4 * SIZE + SIZE - 4]);
		ID3D12Resource_Unmap(readback, 0, NULL);
	}
	ID3D12Resource_Release(readback);
	ID3D12DescriptorHeap_Release(heap);
}

static void test_draw(void)
{
	static const float verts[3][6] = {
		{ -1, -1, 0, 1, 0, 1 }, { -1, 1, 0, 1, 0, 1 }, { 1, -1, 0, 1, 0, 1 },
	};
	static const D3D12_INPUT_ELEMENT_DESC elements[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0 },
		{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8 },
	};
	D3D12_ROOT_PARAMETER param = {
		.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = { 0, 0, 4 },
	};
	ID3DBlob *vs = compile("vs", "vs_5_0"), *ps = compile("ps", "ps_5_0");
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {
		.SampleMask = ~0u, .InputLayout = { elements, 2 }, .NumRenderTargets = 1,
		.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
		.RTVFormats = { DXGI_FORMAT_R8G8B8A8_UNORM }, .SampleDesc = { 1, 0 },
		.RasterizerState = { .FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE,
				     .DepthClipEnable = TRUE },
		.BlendState.RenderTarget[0].RenderTargetWriteMask = 15,
	};
	D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = SIZE, .Height = SIZE,
		.DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
		.SampleDesc = { 1, 0 }, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
	};
	D3D12_CLEAR_VALUE cv = { DXGI_FORMAT_R8G8B8A8_UNORM, { { 0.25f, 0, 0, 1 } } };
	ID3D12Resource *target = NULL;
	HRESULT hr;

	if (!vs || !ps)
		return;
	draw_sig = root_signature(&param);
	pd.pRootSignature = draw_sig;
	pd.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vs);
	pd.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vs);
	pd.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(ps);
	pd.PS.BytecodeLength = ID3D10Blob_GetBufferSize(ps);
	hr = ID3D12Device_CreateGraphicsPipelineState(dev, &pd, &IID_ID3D12PipelineState, (void **)&draw_pso);
	CHECK(hr == S_OK, "%#lx", hr);
	vb = buffer(D3D12_HEAP_TYPE_UPLOAD, sizeof(verts), 0, D3D12_RESOURCE_STATE_GENERIC_READ, verts);
	hr = ID3D12Device_CreateCommittedResource(dev, &heap, 0, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
						  &cv, &IID_ID3D12Resource, (void **)&target);
	CHECK(hr == S_OK, "%#lx", hr);
	if (draw_pso && target && vb)
		draw_and_check(target, D3D12_RESOURCE_STATE_RENDER_TARGET);
	if (target)
		ID3D12Resource_Release(target);
	ID3D10Blob_Release(vs);
	ID3D10Blob_Release(ps);
}

static void test_compute(void)
{
	D3D12_ROOT_PARAMETER param = { .ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV };
	ID3DBlob *cs = compile("cs", "cs_5_0");
	D3D12_COMPUTE_PIPELINE_STATE_DESC pd = { 0 };
	ID3D12PipelineState *pso = NULL;
	ID3D12Resource *buf, *readback;
	UINT *data = NULL, i, bad = 0;
	HRESULT hr;

	if (!cs)
		return;
	pd.pRootSignature = root_signature(&param);
	pd.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(cs);
	pd.CS.BytecodeLength = ID3D10Blob_GetBufferSize(cs);
	hr = ID3D12Device_CreateComputePipelineState(dev, &pd, &IID_ID3D12PipelineState, (void **)&pso);
	CHECK(hr == S_OK, "%#lx", hr);
	buf = buffer(D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL);
	readback = buffer(D3D12_HEAP_TYPE_READBACK, 256, 0, D3D12_RESOURCE_STATE_COPY_DEST, NULL);
	ID3D12GraphicsCommandList_SetComputeRootSignature(list, pd.pRootSignature);
	ID3D12GraphicsCommandList_SetPipelineState(list, pso);
	ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 0,
		ID3D12Resource_GetGPUVirtualAddress(buf));
	ID3D12GraphicsCommandList_Dispatch(list, 4, 1, 1);
	transition(buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList_CopyResource(list, readback, buf);
	flush();
	CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data) == S_OK);
	for (i = 0; data && i < 64; i++)
		bad += data[i] != i * i + 7;
	CHECK(!bad, "%u wrong values", bad);
	ID3D12Resource_Release(readback);
	ID3D12Resource_Release(buf);
	ID3D12PipelineState_Release(pso);
	ID3D12RootSignature_Release(pd.pRootSignature);
	ID3D10Blob_Release(cs);
}

static void test_present(void)
{
	DXGI_SWAP_CHAIN_DESC1 desc = {
		.Width = SIZE, .Height = SIZE, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = { 1, 0 },
		.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2,
		.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
	};
	IDXGIFactory2 *factory = NULL;
	IDXGISwapChain1 *chain1 = NULL;
	IDXGISwapChain3 *chain = NULL;
	ID3D12Resource *back;
	HRESULT hr;
	int i;

	window = CreateWindowExW(0, L"static", L"lsw d3d12", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
				 0, 0, 200, 200, NULL, NULL, NULL, NULL);
	CHECK(CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&factory) == S_OK);
	hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)queue, window, &desc, NULL, NULL, &chain1);
	CHECK(hr == S_OK, "%#lx", hr);
	if (chain1 && draw_pso) {
		IDXGISwapChain1_QueryInterface(chain1, &IID_IDXGISwapChain3, (void **)&chain);
		for (i = 0; i < 5; i++) {
			back = NULL;
			CHECK(IDXGISwapChain3_GetBuffer(chain, IDXGISwapChain3_GetCurrentBackBufferIndex(chain),
							&IID_ID3D12Resource, (void **)&back) == S_OK);
			draw_and_check(back, D3D12_RESOURCE_STATE_PRESENT);
			CHECK(IDXGISwapChain3_Present(chain, 0, 0) == S_OK);
			ID3D12Resource_Release(back);
		}
		flush();
		IDXGISwapChain3_Release(chain);
	}
	if (chain1)
		IDXGISwapChain1_Release(chain1);
	IDXGIFactory2_Release(factory);
	DestroyWindow(window);
}

int main(void)
{
	RUN(test_create);
	if (dev && list) {
		RUN(test_draw);
		RUN(test_compute);
		RUN(test_present);
	}
	return finish("d3d12");
}
