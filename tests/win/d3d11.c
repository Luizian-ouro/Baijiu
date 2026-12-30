// SPDX-License-Identifier: LGPL-2.1-or-later
/* Direct3D 11: draw, sample, compute and present, then look at the pixels. */
#define COBJMACROS
#define INITGUID
#include "wintest.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include "linklib.h"

#define SIZE 64

/* implemented by DXVK's devices only */
DEFINE_GUID(IID_IDXGIVkInteropDevice, 0xe2ef5fa5, 0xdc21, 0x4af7,
	    0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x23);

/* the private interface for compositors, which put many surfaces into one texture */
DEFINE_GUID(IID_ID3D11PartnerDevice, 0x26c5dc23, 0xe49c, 0x4b0a,
	    0x8f, 0x79, 0xe7, 0xb1, 0xac, 0x80, 0x4d, 0x32);

static const char hlsl[] =
	"cbuffer cb : register(b0) { float4 tint; static float4 dim = tint / 2; };\n"
	"struct v2p { float4 pos : SV_Position; float4 col : COLOR; };\n"
	"v2p vs(float2 pos : POSITION, float4 col : COLOR)\n"
	"{ v2p o; o.pos = float4(pos, 0.5, 1); o.col = col; return o; }\n"
	"float4 ps(v2p i) : SV_Target { return i.col * (dim + tint / 2); }\n"
	"Texture2D tex : register(t0); SamplerState samp : register(s0);\n"
	"float4 ps_tex(v2p i) : SV_Target { return tex.Sample(samp, i.pos.xy / 64.0); }\n"
	"RWStructuredBuffer<uint> buf : register(u0);\n"
	"cbuffer cb2 { static uint add[2] = { 3, 4 }; };\n"
	"[numthreads(16, 1, 1)] void cs(uint3 id : SV_DispatchThreadID)\n"
	/* the compiler must not walk through the operands of v 3^40 times */
	"{ float v = id.x / 1e9; [unroll] for (uint i = 0; i < 40; i++) v = v * v + v;\n"
	"  v = id.x > 20 ? v + 1 : v;\n"
	"  bool big = v > 0.5; buf[id.x] = id.x * id.x + add[0] + add[1] - big + (uint)-(id.x > 40); }\n";

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static IDXGISwapChain *swapchain;
static HWND window;

static ID3DBlob *compile(const char *entry, const char *target)
{
	ID3DBlob *code = NULL, *errors = NULL;
	HRESULT hr = D3DCompile(hlsl, sizeof(hlsl) - 1, NULL, NULL, NULL, entry, target, 0, 0,
				&code, &errors);

	CHECK(hr == S_OK, "%s: %#lx %s", entry, hr,
	      errors ? (char *)ID3D10Blob_GetBufferPointer(errors) : "");
	return code;
}

static ID3D11Texture2D *texture(UINT bind, D3D11_USAGE usage, UINT access, const void *data)
{
	D3D11_TEXTURE2D_DESC desc = {
		.Width = SIZE, .Height = SIZE, .MipLevels = 1, .ArraySize = 1,
		.Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = { 1, 0 },
		.Usage = usage, .BindFlags = bind, .CPUAccessFlags = access,
	};
	D3D11_SUBRESOURCE_DATA init = { .pSysMem = data, .SysMemPitch = SIZE * 4 };
	ID3D11Texture2D *tex = NULL;
	HRESULT hr = ID3D11Device_CreateTexture2D(dev, &desc, data ? &init : NULL, &tex);

	CHECK(hr == S_OK, "%#lx", hr);
	return tex;
}

static void read_pixels(ID3D11Texture2D *tex, DWORD *out)
{
	ID3D11Texture2D *staging = texture(0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, NULL);
	D3D11_MAPPED_SUBRESOURCE map;
	HRESULT hr;
	int y;

	ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)tex);
	hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &map);
	CHECK(hr == S_OK, "%#lx", hr);
	for (y = 0; y < SIZE; y++)
		memcpy(out + y * SIZE, (BYTE *)map.pData + y * map.RowPitch, SIZE * 4);
	ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
	ID3D11Texture2D_Release(staging);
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
	static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
	DXGI_SWAP_CHAIN_DESC desc = {
		.BufferDesc = { SIZE, SIZE, { 60, 1 }, DXGI_FORMAT_R8G8B8A8_UNORM },
		.SampleDesc = { 1, 0 }, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
		.BufferCount = 2, .Windowed = TRUE, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
	};
	DXGI_ADAPTER_DESC adapter_desc;
	IDXGIDevice *dxgi = NULL;
	IDXGIAdapter *adapter = NULL;
	D3D_FEATURE_LEVEL got;
	IUnknown *interop = NULL;
	HRESULT hr;

	window = CreateWindowExW(0, L"static", L"lsw d3d11", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
				 0, 0, 200, 200, NULL, NULL, NULL, NULL);
	CHECK(window != NULL);
	desc.OutputWindow = window;
	hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels, 2,
					   D3D11_SDK_VERSION, &desc, &swapchain, &dev, &got, &ctx);
	CHECK(hr == S_OK, "%#lx", hr);
	if (!dev)
		return;
	ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&dxgi);
	IDXGIDevice_GetAdapter(dxgi, &adapter);
	IDXGIAdapter_GetDesc(adapter, &adapter_desc);
	hr = ID3D11Device_QueryInterface(dev, &IID_IDXGIVkInteropDevice, (void **)&interop);
	printf("     feature level %x.%x on %ls, %s\n", got >> 12, got >> 8 & 15,
	       adapter_desc.Description, hr == S_OK ? "DXVK" : "not DXVK");
	CHECK(got >= D3D_FEATURE_LEVEL_11_0);
	if (!getenv("LSW_WINED3D"))
		CHECK(hr == S_OK, "%#lx", hr);
	if (interop)
		IUnknown_Release(interop);
	IDXGIAdapter_Release(adapter);
	IDXGIDevice_Release(dxgi);
}

static ID3D11VertexShader *vs;
static ID3D11InputLayout *layout;
static ID3D11Buffer *vb, *cb;

/* A triangle over the lower left half of the target. */
static void draw_triangle(ID3D11RenderTargetView *rtv, ID3D11PixelShader *ps)
{
	const float clear[4] = { 0.25f, 0, 0, 1 };
	D3D11_VIEWPORT vp = { 0, 0, SIZE, SIZE, 0, 1 };
	UINT stride = 24, offset = 0;

	ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
	ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
	ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
	ID3D11DeviceContext_IASetInputLayout(ctx, layout);
	ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &vb, &stride, &offset);
	ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
	ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
	ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &cb);
	ID3D11DeviceContext_Draw(ctx, 3, 0);
}

static void clear(ID3D11RenderTargetView *rtv, float r, float g, float b)
{
	const float color[4] = { r, g, b, 1 };

	ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, color);
}

/* While a compositor lets a program draw a part of a texture, the rest does not change, whatever the program does. */
static void partner(ID3D11PixelShader *ps)
{
	ID3D11Texture2D *target = texture(D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, NULL);
	const RECT part = { 8, 32, 24, 48 }, corner = { 60, 60, 80, 80 };
	static DWORD px[SIZE * SIZE];
	ID3D11RenderTargetView *rtv;
	IUnknown *partner = NULL;
	HRESULT hr;

#define CALL(n, ...) ((HRESULT (WINAPI *)(IUnknown *, ID3D11Resource *, ##__VA_ARGS__))\
	(*(void ***)partner)[n])
	hr = ID3D11Device_QueryInterface(dev, &IID_ID3D11PartnerDevice, (void **)&partner);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr != S_OK)
		return;
	CHECK(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)target, NULL, &rtv) == S_OK);
	clear(rtv, 1, 0, 0);

	CHECK(CALL(6, const RECT *)(partner, (ID3D11Resource *)target, &part) == S_OK);
	clear(rtv, 0, 0, 1);
	read_pixels(target, px);
	CHECK(px[32 * SIZE + 8] == 0xffff0000 && px[47 * SIZE + 23] == 0xffff0000, "%#lx %#lx",
	      px[32 * SIZE + 8], px[47 * SIZE + 23]);
	CHECK(px[0] == 0xff0000ff && px[31 * SIZE + 8] == 0xff0000ff && px[32 * SIZE + 24] == 0xff0000ff, "%#lx", px[0]);
	draw_triangle(rtv, ps);
	read_pixels(target, px);
	CHECK(close_to(px[47 * SIZE + 8], 0xff008000), "%#lx", px[47 * SIZE + 8]);
	CHECK(px[50 * SIZE + 8] == 0xff0000ff && px[47 * SIZE + 7] == 0xff0000ff, "%#lx", px[50 * SIZE + 8]);
	CHECK(px[4 * SIZE + SIZE - 4] == 0xff0000ff);

	/* another part while the texture is bound */
	CHECK(CALL(7)(partner, (ID3D11Resource *)target) == S_OK);
	CHECK(CALL(6, const RECT *)(partner, (ID3D11Resource *)target, &corner) == S_OK);
	ID3D11DeviceContext_Draw(ctx, 3, 0);
	clear(rtv, 0, 1, 0);
	read_pixels(target, px);
	CHECK(px[63 * SIZE + 63] == 0xff00ff00, "%#lx", px[63 * SIZE + 63]);
	CHECK(px[59 * SIZE + 4] == 0xff0000ff && close_to(px[47 * SIZE + 8], 0xff008000), "%#lx", px[59 * SIZE + 4]);

	/* none, and all of it */
	CHECK(CALL(7)(partner, (ID3D11Resource *)target) == S_OK);
	clear(rtv, 0, 0, 1);
	ID3D11DeviceContext_Draw(ctx, 3, 0);
	read_pixels(target, px);
	CHECK(px[63 * SIZE + 63] == 0xff00ff00 && px[59 * SIZE + 4] == 0xff0000ff);
	CHECK(CALL(8)(partner, (ID3D11Resource *)target) == S_OK);
	draw_triangle(rtv, ps);
	read_pixels(target, px);
	CHECK(close_to(px[(SIZE - 4) * SIZE + 4], 0xff008000), "%#lx", px[(SIZE - 4) * SIZE + 4]);
	CHECK(close_to(px[4 * SIZE + SIZE - 4], 0xff000040), "%#lx", px[4 * SIZE + SIZE - 4]);
#undef CALL
	IUnknown_Release(partner);
	ID3D11RenderTargetView_Release(rtv);
	ID3D11Texture2D_Release(target);
}

static void test_draw(void)
{
	static const float verts[3][6] = {
		{ -1, -1, 0, 1, 0, 1 }, { -1, 1, 0, 1, 0, 1 }, { 1, -1, 0, 1, 0, 1 },
	};
	static const float tint[4] = { 1, 0.5f, 1, 1 };
	static const D3D11_INPUT_ELEMENT_DESC elements[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
	};
	D3D11_BUFFER_DESC bd = { sizeof(verts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER };
	D3D11_SUBRESOURCE_DATA init = { verts };
	ID3DBlob *vs_code = compile("vs", "vs_5_0"), *ps_code = compile("ps", "ps_5_0");
	ID3D11Texture2D *target = texture(D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, NULL);
	static DWORD px[SIZE * SIZE];
	ID3D11RenderTargetView *rtv;
	ID3D11PixelShader *ps = NULL;

	if (!vs_code || !ps_code)
		return;
	CHECK(ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vs_code),
		ID3D10Blob_GetBufferSize(vs_code), NULL, &vs) == S_OK);
	CHECK(ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(ps_code),
		ID3D10Blob_GetBufferSize(ps_code), NULL, &ps) == S_OK);
	CHECK(ID3D11Device_CreateInputLayout(dev, elements, 2, ID3D10Blob_GetBufferPointer(vs_code),
		ID3D10Blob_GetBufferSize(vs_code), &layout) == S_OK);
	CHECK(ID3D11Device_CreateBuffer(dev, &bd, &init, &vb) == S_OK);
	bd.ByteWidth = sizeof(tint);
	bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	init.pSysMem = tint;
	CHECK(ID3D11Device_CreateBuffer(dev, &bd, &init, &cb) == S_OK);
	CHECK(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)target, NULL, &rtv) == S_OK);

	draw_triangle(rtv, ps);
	read_pixels(target, px);
	CHECK(close_to(px[(SIZE - 4) * SIZE + 4], 0xff008000), "%#lx", px[(SIZE - 4) * SIZE + 4]);
	CHECK(close_to(px[4 * SIZE + SIZE - 4], 0xff000040), "%#lx", px[4 * SIZE + SIZE - 4]);

	/* through the swap chain */
	{
		ID3D11Texture2D *back = NULL;
		ID3D11RenderTargetView *back_view;
		int i;

		for (i = 0; i < 5; i++) {
			CHECK(IDXGISwapChain_GetBuffer(swapchain, 0, &IID_ID3D11Texture2D,
						       (void **)&back) == S_OK);
			CHECK(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)back, NULL,
								  &back_view) == S_OK);
			draw_triangle(back_view, ps);
			read_pixels(back, px);
			CHECK(close_to(px[(SIZE - 4) * SIZE + 4], 0xff008000));
			CHECK(IDXGISwapChain_Present(swapchain, 0, 0) == S_OK);
			ID3D11RenderTargetView_Release(back_view);
			ID3D11Texture2D_Release(back);
		}
	}
	partner(ps);
	ID3D11RenderTargetView_Release(rtv);
	ID3D11Texture2D_Release(target);
	ID3D11PixelShader_Release(ps);
	ID3D10Blob_Release(vs_code);
	ID3D10Blob_Release(ps_code);
}

static void test_texture(void)
{
	static DWORD px[SIZE * SIZE], image[SIZE * SIZE];
	ID3D11Texture2D *target = texture(D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, NULL), *src;
	D3D11_SAMPLER_DESC sd = {
		.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT, .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
		.MaxLOD = D3D11_FLOAT32_MAX,
	};
	ID3DBlob *code = compile("ps_tex", "ps_5_0");
	ID3D11ShaderResourceView *srv = NULL;
	ID3D11RenderTargetView *rtv = NULL;
	ID3D11SamplerState *sampler = NULL;
	ID3D11PixelShader *ps = NULL;
	int x, y, bad = 0;

	for (y = 0; y < SIZE; y++)
		for (x = 0; x < SIZE; x++)
			image[y * SIZE + x] = 0xff000000 | (x * 4) | (y * 4) << 8 | ((x ^ y) * 4) << 16;
	src = texture(D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE, 0, image);
	if (!code || !vs)
		return;
	CHECK(ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(code),
		ID3D10Blob_GetBufferSize(code), NULL, &ps) == S_OK);
	CHECK(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)src, NULL, &srv) == S_OK);
	CHECK(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)target, NULL, &rtv) == S_OK);
	CHECK(ID3D11Device_CreateSamplerState(dev, &sd, &sampler) == S_OK);
	ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &srv);
	ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &sampler);
	draw_triangle(rtv, ps);
	read_pixels(target, px);
	for (y = 0; y < SIZE; y++)
		for (x = 0; x < y - 1; x++)
			bad += !close_to(px[y * SIZE + x], image[y * SIZE + x]);
	CHECK(!bad, "%d wrong pixels", bad);
	ID3D11SamplerState_Release(sampler);
	ID3D11RenderTargetView_Release(rtv);
	ID3D11ShaderResourceView_Release(srv);
	ID3D11PixelShader_Release(ps);
	ID3D11Texture2D_Release(src);
	ID3D11Texture2D_Release(target);
	ID3D10Blob_Release(code);
}

static void test_compute(void)
{
	D3D11_BUFFER_DESC bd = {
		.ByteWidth = 256, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_UNORDERED_ACCESS,
		.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, .StructureByteStride = 4,
	};
	ID3DBlob *code = compile("cs", "cs_5_0");
	ID3D11Buffer *buf = NULL, *staging = NULL;
	ID3D11UnorderedAccessView *uav = NULL;
	ID3D11ComputeShader *cs = NULL;
	D3D11_MAPPED_SUBRESOURCE map;
	UINT i, bad = 0;

	if (!code)
		return;
	CHECK(ID3D11Device_CreateComputeShader(dev, ID3D10Blob_GetBufferPointer(code),
		ID3D10Blob_GetBufferSize(code), NULL, &cs) == S_OK);
	CHECK(ID3D11Device_CreateBuffer(dev, &bd, NULL, &buf) == S_OK);
	CHECK(ID3D11Device_CreateUnorderedAccessView(dev, (ID3D11Resource *)buf, NULL, &uav) == S_OK);
	ID3D11DeviceContext_CSSetShader(ctx, cs, NULL, 0);
	ID3D11DeviceContext_CSSetUnorderedAccessViews(ctx, 0, 1, &uav, NULL);
	ID3D11DeviceContext_Dispatch(ctx, 4, 1, 1);
	bd.Usage = D3D11_USAGE_STAGING;
	bd.BindFlags = 0;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	CHECK(ID3D11Device_CreateBuffer(dev, &bd, NULL, &staging) == S_OK);
	ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)buf);
	CHECK(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &map) == S_OK);
	for (i = 0; i < 64; i++)
		bad += ((UINT *)map.pData)[i] != i * i + 7 - (i > 20) - (i > 40);
	CHECK(!bad, "%u wrong values", bad);
	ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
	ID3D11Buffer_Release(staging);
	ID3D11UnorderedAccessView_Release(uav);
	ID3D11Buffer_Release(buf);
	ID3D11ComputeShader_Release(cs);
	ID3D10Blob_Release(code);
}

/* ID3D11Linker and the interfaces that go with it, which mingw doesn't have */
#define VTBL(obj, n, ...) ((HRESULT (WINAPI *)(IUnknown *, ##__VA_ARGS__))(*(void ***)(obj))[n])

struct parameter {
	const char *name, *semantic;
	D3D_SHADER_VARIABLE_TYPE type;
	D3D_SHADER_VARIABLE_CLASS class;
	UINT rows, columns;
	UINT interpolation;
	UINT flags;
	UINT in_register, in_component, out_register, out_component;
};

#define RGBA(r, g, b, a) ((DWORD)((r) * 255) | (DWORD)((g) * 255) << 8 | (DWORD)((b) * 255) << 16 | (DWORD)((a) * 255) << 24)
#define VEC(name, semantic, n, flags) { name, semantic, D3D_SVT_FLOAT, D3D_SVC_VECTOR, 1, n, 0, flags }
#define INT(name, semantic, flags) { name, semantic, D3D_SVT_INT, D3D_SVC_SCALAR, 1, 1, 1, flags }

static void pass(IUnknown *graph, IUnknown *src, int src_index, const char *src_swizzle,
		 IUnknown *dst, int dst_index, const char *dst_swizzle)
{
	HRESULT hr;

	if (src_swizzle)
		hr = VTBL(graph, 8, IUnknown *, int, const char *, IUnknown *, int, const char *)
			(graph, src, src_index, src_swizzle, dst, dst_index, dst_swizzle);
	else
		hr = VTBL(graph, 7, IUnknown *, int, IUnknown *, int)(graph, src, src_index, dst, dst_index);
	CHECK(hr == S_OK, "%d -> %d: %#lx", src_index, dst_index, hr);
}

static IUnknown *call(IUnknown *graph, IUnknown *module, const char *name)
{
	IUnknown *node = NULL;
	HRESULT hr;

	hr = VTBL(graph, 6, const char *, IUnknown *, const char *, IUnknown **)(graph, "lib", module, name, &node);
	CHECK(hr == S_OK && node, "%s: %#lx", name, hr);
	return node;
}

static ID3DBlob *link(IUnknown *graph, IUnknown *library, const char *target)
{
	HRESULT (WINAPI *create_linker)(IUnknown **);
	IUnknown *instance = NULL, *linker = NULL;
	ID3DBlob *code = NULL, *error = NULL;
	HRESULT hr;

	create_linker = (void *)GetProcAddress(GetModuleHandleA("d3dcompiler_47.dll"), "D3DCreateLinker");
	hr = VTBL(graph, 3, IUnknown **, ID3DBlob **)(graph, &instance, &error);
	CHECK(hr == S_OK && !error, "%#lx %s", hr, error ? (char *)ID3D10Blob_GetBufferPointer(error) : "");
	CHECK(create_linker(&linker) == S_OK);
	CHECK(VTBL(linker, 4, IUnknown *)(linker, library) == S_OK);
	hr = VTBL(linker, 3, IUnknown *, const char *, const char *, UINT, ID3DBlob **, ID3DBlob **)
		(linker, instance, "main", target, 0, &code, &error);
	CHECK(hr == S_OK && code && !error, "%#lx %s", hr, error ? (char *)ID3D10Blob_GetBufferPointer(error) : "");
	IUnknown_Release(linker);
	IUnknown_Release(instance);
	return code;
}

/* shaders put together from functions of a library, as WinUI does it */
static void test_link(void)
{
	static const struct {
		float pos[4], color[4], uv[2];
		int num;
	} verts[6] = {
		/* below the diagonal and above it */
		{ { -1, -1, 0, 1 }, { 0.2f, 0.4f, 0.6f, 0.8f }, { 0, 1 }, 3 },
		{ { -1, 1, 0, 1 }, { 0.2f, 0.4f, 0.6f, 0.8f }, { 0, 0 }, 3 },
		{ { 1, -1, 0, 1 }, { 0.2f, 0.4f, 0.6f, 0.8f }, { 1, 1 }, 3 },
		{ { -1, 1, 0, 1 }, { 0.2f, 0.4f, 0.6f, 0.8f }, { 0, 0 }, 1 },
		{ { 1, 1, 0, 1 }, { 0.2f, 0.4f, 0.6f, 0.8f }, { 1, 0 }, 1 },
		{ { 1, -1, 0, 1 }, { 0.2f, 0.4f, 0.6f, 0.8f }, { 1, 1 }, 1 },
	};
	static const struct {
		float color[4], factors[4][4];
		float unused[4], gain, pad[3];
	} params = {
		{ 0.5f, 0.5f, 0.5f, 0.25f }, { { 0.3f }, { 0.6f }, { 0.8f }, { 0.9f } }, { 0 }, 2, { 0 },
	};
	static const D3D11_INPUT_ELEMENT_DESC elements[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 3, DXGI_FORMAT_R32G32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "NUM", 0, DXGI_FORMAT_R32_SINT, 0, 40, D3D11_INPUT_PER_VERTEX_DATA, 0 },
	};
	static const struct parameter vs_in[] = {
		VEC("pos", "POSITION", 4, 1), VEC("color", "COLOR", 4, 1), VEC("uv", "TEXCOORD3", 2, 1), INT("num", "NUM", 1),
	}, vs_out[] = {
		VEC("opos", "SV_Position", 4, 2), VEC("ouv", "TEXCOORD0", 4, 2), INT("onum", "NUM", 2), VEC("ocolor", "COLOR", 4, 2),
	}, ps_in[] = {
		VEC("pos", "SV_Position", 4, 1), VEC("uv", "TEXCOORD0", 4, 1), INT("num", "NUM", 1), VEC("color", "COLOR", 4, 1),
	}, ps_out[] = {
		VEC("first", "SV_Target0", 4, 2), VEC("second", "SV_Target1", 4, 2), VEC("third", "SV_Target2", 4, 2),
	};
	HRESULT (WINAPI *load_module)(const void *, SIZE_T, IUnknown **);
	HRESULT (WINAPI *create_graph)(UINT, IUnknown **);
	D3D11_BUFFER_DESC bd = { sizeof(verts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER };
	D3D11_SAMPLER_DESC sampler_desc = { D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP,
		D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP };
	D3D11_SUBRESOURCE_DATA init = { verts };
	IUnknown *module = NULL, *library = NULL, *graph = NULL, *in, *out, *pick, *search, *scale, *lookup, *sample;
	UINT stride = sizeof(verts[0]), offset = 0, i;
	ID3D11Texture2D *targets[3], *picture;
	ID3D11RenderTargetView *views[3];
	static DWORD px[SIZE * SIZE];
	ID3D11ShaderResourceView *srv;
	ID3DBlob *vs_code, *ps_code, *error = NULL;
	ID3D11SamplerState *sampler;
	ID3D11InputLayout *input;
	ID3D11Buffer *buffer, *constants;
	ID3D11VertexShader *shader;
	ID3D11PixelShader *ps;
	HRESULT hr;

	load_module = (void *)GetProcAddress(GetModuleHandleA("d3dcompiler_47.dll"), "D3DLoadModule");
	create_graph = (void *)GetProcAddress(GetModuleHandleA("d3dcompiler_47.dll"), "D3DCreateFunctionLinkingGraph");
	hr = load_module(link_library, sizeof(link_library), &module);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr != S_OK)
		return;
	CHECK(VTBL(module, 3, const char *, IUnknown **)(module, "lib", &library) == S_OK);

	/* A vertex shader without any function. The texture coordinates fill their register, because the number
	 * would be in it only in this shader: what is interpolated differently is apart in pixel shaders. */
	CHECK(create_graph(0, &graph) == S_OK);
	CHECK(VTBL(graph, 4, const struct parameter *, UINT, IUnknown **)(graph, vs_in, 4, &in) == S_OK);
	CHECK(VTBL(graph, 5, const struct parameter *, UINT, IUnknown **)(graph, vs_out, 4, &out) == S_OK);
	pass(graph, in, 0, NULL, out, 0, NULL);
	pass(graph, in, 2, "xyxy", out, 1, "xyzw");
	pass(graph, in, 3, NULL, out, 2, NULL);
	pass(graph, in, 1, "xyzw", out, 3, "rgba");
	vs_code = link(graph, library, "vs_4_0");
	IUnknown_Release(in);
	IUnknown_Release(out);
	IUnknown_Release(graph);

	/* both constant buffers in one, and others for the texture and the sampler */
	CHECK(VTBL(library, 3, UINT, UINT, UINT)(library, 3, 1, 0) == S_OK);
	CHECK(VTBL(library, 4, const char *, UINT, UINT)(library, "others", 1, 80) == S_OK);
	CHECK(VTBL(library, 5, UINT, UINT, UINT)(library, 2, 4, 1) == S_OK);
	CHECK(VTBL(library, 8, const char *, UINT, UINT)(library, "samp", 3, 1) == S_OK);
	CHECK(VTBL(library, 5, UINT, UINT, UINT)(library, 3, 4, 1) == S_FALSE);

	CHECK(create_graph(0, &graph) == S_OK);
	CHECK(VTBL(graph, 4, const struct parameter *, UINT, IUnknown **)(graph, ps_in, 4, &in) == S_OK);
	search = call(graph, module, "Search");
	pick = call(graph, module, "Pick");
	scale = call(graph, module, "Scale");
	lookup = call(graph, module, "Lookup");
	sample = call(graph, module, "Sample");
	CHECK(VTBL(graph, 5, const struct parameter *, UINT, IUnknown **)(graph, ps_out, 3, &out) == S_OK);
	pass(graph, in, 1, "x", search, 0, "x");
	pass(graph, in, 2, NULL, search, 1, NULL);
	pass(graph, in, 3, NULL, pick, 0, NULL);
	pass(graph, in, 3, "xxyy", pick, 1, "xyzw");
	pass(graph, in, 2, NULL, pick, 3, NULL);
	pass(graph, pick, 1, NULL, scale, 0, NULL);
	pass(graph, search, -1, NULL, scale, 1, NULL);
	pass(graph, in, 2, NULL, lookup, 0, NULL);
	pass(graph, in, 3, "wzyx", lookup, 1, "xyzw");
	pass(graph, in, 1, NULL, sample, 0, NULL);
	pass(graph, scale, -1, NULL, out, 0, NULL);
	pass(graph, lookup, -1, NULL, out, 1, NULL);
	pass(graph, sample, -1, "xy", out, 2, "xy");
	pass(graph, pick, 2, "xy", out, 2, "zw");
	ps_code = link(graph, library, "ps_5_0");

	IUnknown_Release(in);
	IUnknown_Release(search);
	IUnknown_Release(pick);
	IUnknown_Release(scale);
	IUnknown_Release(lookup);
	IUnknown_Release(sample);
	IUnknown_Release(out);
	IUnknown_Release(graph);

	/* a number for a color */
	CHECK(create_graph(0, &graph) == S_OK);
	CHECK(VTBL(graph, 4, const struct parameter *, UINT, IUnknown **)(graph, ps_in, 4, &in) == S_OK);
	CHECK(VTBL(graph, 5, const struct parameter *, UINT, IUnknown **)(graph, ps_out, 3, &out) == S_OK);
	hr = VTBL(graph, 7, IUnknown *, int, IUnknown *, int)(graph, in, 2, out, 0);
	CHECK(hr == E_FAIL, "%#lx", hr);
	CHECK(VTBL(graph, 9, ID3DBlob **)(graph, &error) == S_OK && error);
	if (error) {
		CHECK(strstr(ID3D10Blob_GetBufferPointer(error), "X9012") != NULL, "%s",
		      (char *)ID3D10Blob_GetBufferPointer(error));
		ID3D10Blob_Release(error);
	}
	IUnknown_Release(in);
	IUnknown_Release(out);
	IUnknown_Release(graph);
	IUnknown_Release(library);
	IUnknown_Release(module);
	if (!vs_code || !ps_code)
		return;

	hr = ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vs_code),
		ID3D10Blob_GetBufferSize(vs_code), NULL, &shader);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(ps_code),
		ID3D10Blob_GetBufferSize(ps_code), NULL, &ps);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = ID3D11Device_CreateInputLayout(dev, elements, 4, ID3D10Blob_GetBufferPointer(vs_code),
		ID3D10Blob_GetBufferSize(vs_code), &input);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr != S_OK)
		return;
	CHECK(ID3D11Device_CreateBuffer(dev, &bd, &init, &buffer) == S_OK);
	bd.ByteWidth = sizeof(params);
	bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	init.pSysMem = &params;
	CHECK(ID3D11Device_CreateBuffer(dev, &bd, &init, &constants) == S_OK);
	for (i = 0; i < SIZE * SIZE; i++)
		px[i] = 0xff000000 | i / SIZE << 10 | i % SIZE << 2;
	picture = texture(D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, px);
	CHECK(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)picture, NULL, &srv) == S_OK);
	CHECK(ID3D11Device_CreateSamplerState(dev, &sampler_desc, &sampler) == S_OK);
	for (i = 0; i < 3; i++) {
		targets[i] = texture(D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, NULL);
		CHECK(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)targets[i], NULL, &views[i]) == S_OK);
		clear(views[i], 0, 0, 0);
	}

	ID3D11DeviceContext_OMSetRenderTargets(ctx, 3, views, NULL);
	ID3D11DeviceContext_IASetInputLayout(ctx, input);
	ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &buffer, &stride, &offset);
	ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D11DeviceContext_VSSetShader(ctx, shader, NULL, 0);
	ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
	ID3D11DeviceContext_PSSetConstantBuffers(ctx, 1, 1, &constants);
	ID3D11DeviceContext_PSSetShaderResources(ctx, 4, 1, &srv);
	ID3D11DeviceContext_PSSetSamplers(ctx, 3, 1, &sampler);
	ID3D11DeviceContext_Draw(ctx, 6, 0);

	/* color.wzyx * 0.9, and (color.xxyy + color * tint) * 0.6 where x is 0.5, * 0.9 where it is 0.87 */
	read_pixels(targets[0], px);
	CHECK(close_to(px[40 * SIZE + 8], RGBA(0.72f, 0.54f, 0.36f, 0.18f)), "%#lx", px[40 * SIZE + 8]);
	CHECK(close_to(px[8 * SIZE + 32], RGBA(0.18f, 0.24f, 0.42f, 0.36f)), "%#lx", px[8 * SIZE + 32]);
	CHECK(close_to(px[8 * SIZE + 55], RGBA(0.27f, 0.36f, 0.63f, 0.54f)), "%#lx", px[8 * SIZE + 55]);
	/* one color of the table by a component of color.wzyx, and a quarter of the next one */
	read_pixels(targets[1], px);
	CHECK(close_to(px[40 * SIZE + 8], RGBA(0.45f, 0.2f, 0, 0.45f)), "%#lx", px[40 * SIZE + 8]);
	CHECK(close_to(px[8 * SIZE + 32], RGBA(0, 0.6f, 0.25f, 0.85f)), "%#lx", px[8 * SIZE + 32]);
	/* the texture, and twice the color */
	read_pixels(targets[2], px);
	CHECK(close_to(px[40 * SIZE + 8], RGBA(32 / 255.0f, 160 / 255.0f, 0.4f, 0.8f)), "%#lx", px[40 * SIZE + 8]);
	CHECK(close_to(px[8 * SIZE + 55], RGBA(220 / 255.0f, 32 / 255.0f, 0.4f, 0.8f)), "%#lx", px[8 * SIZE + 55]);

	ID3D11DeviceContext_ClearState(ctx);
	for (i = 0; i < 3; i++) {
		ID3D11RenderTargetView_Release(views[i]);
		ID3D11Texture2D_Release(targets[i]);
	}
	ID3D11SamplerState_Release(sampler);
	ID3D11ShaderResourceView_Release(srv);
	ID3D11Texture2D_Release(picture);
	ID3D11Buffer_Release(constants);
	ID3D11Buffer_Release(buffer);
	ID3D11InputLayout_Release(input);
	ID3D11PixelShader_Release(ps);
	ID3D11VertexShader_Release(shader);
	ID3D10Blob_Release(vs_code);
	ID3D10Blob_Release(ps_code);
}

int main(void)
{
	RUN(test_create);
	if (dev) {
		RUN(test_draw);
		RUN(test_texture);
		RUN(test_compute);
		RUN(test_link);
		IDXGISwapChain_Release(swapchain);
		ID3D11DeviceContext_Release(ctx);
		ID3D11Device_Release(dev);
	}
	DestroyWindow(window);
	return finish("d3d11");
}
