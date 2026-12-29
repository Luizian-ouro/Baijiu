// SPDX-License-Identifier: LGPL-2.1-or-later
/* Direct3D 12: draw, compute, bind arrays of descriptors and present, then look at the results. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS	/* for the methods that return structures */
#define INITGUID
#include "wintest.h"
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <d3d12shader.h>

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

/* Shader model 5.1 has arrays of resources with dynamic indices. */
static const char hlsl_arrays[] =
	"StructuredBuffer<uint> values[3] : register(t2, space1);\n"
	"StructuredBuffer<uint> order : register(t0, space7);\n"
	"Texture2D<float> white : register(t0);\n"
	"SamplerState samplers[2048] : register(s0);\n"
	"static const SamplerState chosen = samplers[order[3]];\n"
	"RWStructuredBuffer<uint> outs[2] : register(u1);\n"
	"[numthreads(8, 1, 1)] void cs(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	uint v = values[order[id.x % 3]][1] + values[1][0];\n"
	"	v += 1000 * white.SampleLevel(chosen, float2(-1, 0.5), 0);\n"
	"	v += 10000 * white.SampleLevel(samplers[id.x / 4], float2(-1, 0.5), 0);\n"
	"	outs[NonUniformResourceIndex(id.x & 1)][id.x >> 1] = v;\n"
	"}\n";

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

static ID3DBlob *compile(const char *source, const char *entry, const char *target)
{
	ID3DBlob *code = NULL, *errors = NULL;
	HRESULT hr = D3DCompile(source, strlen(source), NULL, NULL, NULL, entry, target, 0, 0,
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

static ID3D12RootSignature *root_signature(const D3D12_ROOT_PARAMETER *param, UINT count)
{
	D3D12_ROOT_SIGNATURE_DESC desc = {
		.NumParameters = count, .pParameters = param,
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
	ID3DBlob *vs = compile(hlsl, "vs", "vs_5_0"), *ps = compile(hlsl, "ps", "ps_5_0");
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
	draw_sig = root_signature(&param, 1);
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
	ID3DBlob *cs = compile(hlsl, "cs", "cs_5_0");
	D3D12_COMPUTE_PIPELINE_STATE_DESC pd = { 0 };
	ID3D12PipelineState *pso = NULL;
	ID3D12Resource *buf, *readback;
	UINT *data = NULL, i, bad = 0;
	HRESULT hr;

	if (!cs)
		return;
	pd.pRootSignature = root_signature(&param, 1);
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

static void check_binding(ID3D12ShaderReflection *refl, const char *name, UINT point, UINT count, UINT space)
{
	D3D12_SHADER_INPUT_BIND_DESC desc = { 0 };
	HRESULT hr = ID3D12ShaderReflection_GetResourceBindingDescByName(refl, name, &desc);

	CHECK(hr == S_OK, "%s: %#lx", name, hr);
	CHECK(desc.BindPoint == point && desc.BindCount == count && desc.Space == space,
	      "%s: %u, %u, space %u", name, desc.BindPoint, desc.BindCount, desc.Space);
}

static void test_arrays(void)
{
	static const UINT order[] = { 2, 0, 1, 1 }, values[3][2] = { { 1, 10 }, { 2, 20 }, { 3, 30 } };
	static const float white = 1;
	D3D12_DESCRIPTOR_RANGE ranges[] = {
		{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 2, 1, 0 }, { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 7, 3 },
		{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 4 }, { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 1, 0, 5 },
	}, sampler_range = { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 2048, 0, 0, 0 };
	D3D12_ROOT_PARAMETER params[] = {
		{ .ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = { 4, ranges } },
		{ .ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = { 1, &sampler_range } },
	};
	D3D12_DESCRIPTOR_HEAP_DESC hd = {
		.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, .NumDescriptors = 7,
		.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
	};
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {
		.ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .Buffer = { .NumElements = 2, .StructureByteStride = 4 },
		.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
	};
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {
		.ViewDimension = D3D12_UAV_DIMENSION_BUFFER, .Buffer = { .NumElements = 4, .StructureByteStride = 4 },
	};
	/* Outside the texture one sampler gives the border color, 0, the other one the edge, 1. */
	D3D12_SAMPLER_DESC sd = {
		.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT, .AddressU = D3D12_TEXTURE_ADDRESS_MODE_BORDER,
		.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP, .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
	};
	D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC td = {
		.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 1, .Height = 1, .DepthOrArraySize = 1,
		.MipLevels = 1, .Format = DXGI_FORMAT_R32_FLOAT, .SampleDesc = { 1, 0 },
	};
	D3D12_TEXTURE_COPY_LOCATION dst = { .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }, src = {
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
		.PlacedFootprint.Footprint = { DXGI_FORMAT_R32_FLOAT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT },
	};
	ID3DBlob *cs = compile(hlsl_arrays, "cs", "cs_5_1");
	ID3D12Resource *in[5], *out[2], *readback, *tex = NULL;
	D3D12_COMPUTE_PIPELINE_STATE_DESC pd = { 0 };
	ID3D12DescriptorHeap *heaps[2] = { NULL };
	D3D12_CPU_DESCRIPTOR_HANDLE view, sampler;
	ID3D12ShaderReflection *refl = NULL;
	ID3D12PipelineState *pso = NULL;
	UINT *data = NULL, i, size;
	HRESULT hr;

	if (!cs)
		return;
	hr = D3DReflect(ID3D10Blob_GetBufferPointer(cs), ID3D10Blob_GetBufferSize(cs),
			&IID_ID3D12ShaderReflection, (void **)&refl);
	CHECK(hr == S_OK, "%#lx", hr);
	if (refl) {
		check_binding(refl, "values", 2, 3, 1);
		check_binding(refl, "order", 0, 1, 7);
		check_binding(refl, "samplers", 0, 2048, 0);
		check_binding(refl, "outs", 1, 2, 0);
		ID3D12ShaderReflection_Release(refl);
	}

	pd.pRootSignature = root_signature(params, 2);
	pd.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(cs);
	pd.CS.BytecodeLength = ID3D10Blob_GetBufferSize(cs);
	hr = ID3D12Device_CreateComputePipelineState(dev, &pd, &IID_ID3D12PipelineState, (void **)&pso);
	CHECK(hr == S_OK, "%#lx", hr);
	ID3D10Blob_Release(cs);
	if (!pso)
		return;

	CHECK(ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heaps[0]) == S_OK);
	size = ID3D12Device_GetDescriptorHandleIncrementSize(dev, hd.Type);
	view = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heaps[0]);
	hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
	hd.NumDescriptors = 2048;
	CHECK(ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heaps[1]) == S_OK);
	sampler = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heaps[1]);
	ID3D12Device_CreateSampler(dev, &sd, sampler);
	sd.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ptr += ID3D12Device_GetDescriptorHandleIncrementSize(dev, hd.Type);
	ID3D12Device_CreateSampler(dev, &sd, sampler);

	for (i = 0; i < 4; i++, view.ptr += size) {
		srv.Buffer.NumElements = i < 3 ? 2 : 4;
		in[i] = buffer(D3D12_HEAP_TYPE_UPLOAD, srv.Buffer.NumElements * 4, 0,
			       D3D12_RESOURCE_STATE_GENERIC_READ, i < 3 ? values[i] : order);
		ID3D12Device_CreateShaderResourceView(dev, in[i], &srv, view);
	}
	in[4] = buffer(D3D12_HEAP_TYPE_UPLOAD, sizeof(white), 0, D3D12_RESOURCE_STATE_GENERIC_READ, &white);
	hr = ID3D12Device_CreateCommittedResource(dev, &heap, 0, &td, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
						  &IID_ID3D12Resource, (void **)&tex);
	CHECK(hr == S_OK, "%#lx", hr);
	ID3D12Device_CreateShaderResourceView(dev, tex, NULL, view);
	view.ptr += size;
	for (i = 0; i < 2; i++, view.ptr += size) {
		out[i] = buffer(D3D12_HEAP_TYPE_DEFAULT, 16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL);
		ID3D12Device_CreateUnorderedAccessView(dev, out[i], NULL, &uav, view);
	}
	readback = buffer(D3D12_HEAP_TYPE_READBACK, 32, 0, D3D12_RESOURCE_STATE_COPY_DEST, NULL);

	dst.pResource = tex;
	src.pResource = in[4];
	ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
	transition(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 2, heaps);
	ID3D12GraphicsCommandList_SetComputeRootSignature(list, pd.pRootSignature);
	ID3D12GraphicsCommandList_SetPipelineState(list, pso);
	for (i = 0; i < 2; i++)
		ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, i,
			ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heaps[i]));
	ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
	for (i = 0; i < 2; i++) {
		transition(out[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, i * 16, out[i], 0, 16);
	}
	flush();
	CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data) == S_OK);
	for (i = 0; data && i < 8; i++) {
		UINT value = data[(i & 1) * 4 + i / 2];

		CHECK(value == values[order[i % 3]][1] + 2 + 1000 + (i < 4 ? 0 : 10000), "%u: %u", i, value);
	}

	for (i = 0; i < 5; i++)
		ID3D12Resource_Release(in[i]);
	for (i = 0; i < 2; i++) {
		ID3D12Resource_Release(out[i]);
		ID3D12DescriptorHeap_Release(heaps[i]);
	}
	ID3D12Resource_Release(readback);
	ID3D12Resource_Release(tex);
	ID3D12PipelineState_Release(pso);
	ID3D12RootSignature_Release(pd.pRootSignature);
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
		RUN(test_arrays);
		RUN(test_present);
	}
	return finish("d3d12");
}
