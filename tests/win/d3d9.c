// SPDX-License-Identifier: LGPL-2.1-or-later
/* Direct3D 9 and 10: draw with and without shaders, then look at the pixels. */
#define COBJMACROS
#define INITGUID
#include "wintest.h"
#include <d3d10.h>
#include <d3dcompiler.h>
#include <d3d9.h>
#include "d3dtest.h"

/* implemented by DXVK only */
DEFINE_GUID(IID_ID3D9VkInteropInterface, 0x3461a81b, 0xce41, 0x485b,
	    0xb6, 0xb5, 0xfc, 0xf0, 0x8b, 0xa6, 0xa6, 0xbd);
DEFINE_GUID(IID_IDXGIVkInteropDevice, 0xe2ef5fa5, 0xdc21, 0x4af7,
	    0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x23);

static DWORD image[SIZE * SIZE];

static int wrong_texels(void)
{
	int x, y, bad = 0;

	for (y = 0; y < SIZE; y++)
		for (x = 0; x < y - 1; x++)
			bad += !close_to(px[y * SIZE + x], image[y * SIZE + x]);
	return bad;
}

static ID3DBlob *compile(const char *hlsl, const char *entry, const char *target)
{
	ID3DBlob *code = NULL, *errors = NULL;
	HRESULT hr = D3DCompile(hlsl, strlen(hlsl), NULL, NULL, NULL, entry, target, 0, 0, &code, &errors);

	CHECK(hr == S_OK, "%s: %#lx %s", entry, hr,
	      errors ? (char *)ID3D10Blob_GetBufferPointer(errors) : "");
	return code;
}

/* ---- version 9 ---- */

static IDirect3D9 *d3d9;
static IDirect3DDevice9 *dev9;

static const char hlsl9[] =
	"float4 scale : register(c0); float4 tint : register(c1); sampler2D tex : register(s0);\n"
	"struct v2p { float4 pos : POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };\n"
	"v2p vs(float4 pos : POSITION, float4 col : COLOR0, float2 uv : TEXCOORD0)\n"
	"{ v2p o; o.pos = float4(pos.xy * scale.xy + scale.zw, 0.5, 1); o.col = col; o.uv = uv; return o; }\n"
	"float4 ps(v2p i) : COLOR { return i.col * tint; }\n"
	"float4 ps_tex(v2p i) : COLOR { return tex2D(tex, i.uv); }\n"
	"float4 ps3(v2p i) : COLOR\n"
	"{ float4 c = 0; for (int n = 0; n < 4; n++) if (i.uv.x >= 0) c += i.col * 0.25; return c.bgra; }\n";

static void read_target9(void)
{
	IDirect3DSurface9 *target = NULL, *copy = NULL;
	D3DLOCKED_RECT rect;
	int y;

	CHECK(!IDirect3DDevice9_GetRenderTarget(dev9, 0, &target));
	CHECK(!IDirect3DDevice9_CreateOffscreenPlainSurface(dev9, SIZE, SIZE, D3DFMT_X8R8G8B8,
							    D3DPOOL_SYSTEMMEM, &copy, NULL));
	memset(px, 0xcc, sizeof(px));
	CHECK(!IDirect3DDevice9_GetRenderTargetData(dev9, target, copy));
	if (!IDirect3DSurface9_LockRect(copy, &rect, NULL, D3DLOCK_READONLY)) {
		for (y = 0; y < SIZE; y++)
			memcpy(px + y * SIZE, (BYTE *)rect.pBits + y * rect.Pitch, SIZE * 4);
		IDirect3DSurface9_UnlockRect(copy);
	}
	IDirect3DSurface9_Release(copy);
	IDirect3DSurface9_Release(target);
}

static void draw9(void)
{
	HRESULT hr;

	CHECK(!IDirect3DDevice9_Clear(dev9, 0, NULL, D3DCLEAR_TARGET, 0xff400000, 1, 0));
	CHECK(!IDirect3DDevice9_BeginScene(dev9));
	hr = IDirect3DDevice9_DrawPrimitiveUP(dev9, D3DPT_TRIANGLELIST, 1, half, sizeof(half[0]));
	CHECK(!hr, "%#lx", hr);
	CHECK(!IDirect3DDevice9_EndScene(dev9));
	read_target9();
}

static void d3d9_create(void)
{
	D3DPRESENT_PARAMETERS params = {
		.BackBufferWidth = SIZE, .BackBufferHeight = SIZE, .BackBufferFormat = D3DFMT_X8R8G8B8,
		.BackBufferCount = 1, .SwapEffect = D3DSWAPEFFECT_DISCARD, .hDeviceWindow = window,
		.Windowed = TRUE, .PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE,
	};
	D3DADAPTER_IDENTIFIER9 id;
	IUnknown *interop = NULL;
	D3DCAPS9 caps;
	HRESULT hr;

	d3d9 = Direct3DCreate9(D3D_SDK_VERSION);
	CHECK(d3d9 != NULL);
	if (!d3d9)
		return;
	CHECK(!IDirect3D9_GetAdapterIdentifier(d3d9, 0, 0, &id));
	hr = IDirect3D9_QueryInterface(d3d9, &IID_ID3D9VkInteropInterface, (void **)&interop);
	printf("     version 9 on %s, %s\n", id.Description, hr ? "not DXVK" : "DXVK");
	if (!getenv("LSW_WINED3D"))
		CHECK(!hr, "%#lx", hr);
	if (interop)
		IUnknown_Release(interop);
	CHECK(!IDirect3D9_GetDeviceCaps(d3d9, 0, D3DDEVTYPE_HAL, &caps));
	CHECK(caps.VertexShaderVersion >= D3DVS_VERSION(3, 0) && caps.PixelShaderVersion >= D3DPS_VERSION(3, 0),
	      "%#lx %#lx", caps.VertexShaderVersion, caps.PixelShaderVersion);

	hr = IDirect3D9_CreateDevice(d3d9, 0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING,
				     &params, &dev9);
	CHECK(!hr, "%#lx", hr);
	if (!dev9)
		return;
	IDirect3DDevice9_SetRenderState(dev9, D3DRS_CULLMODE, D3DCULL_NONE);
	IDirect3DDevice9_SetRenderState(dev9, D3DRS_LIGHTING, FALSE);
	CHECK(IDirect3DDevice9_Reset(dev9, &params) == D3D_OK);
	IDirect3DDevice9_SetRenderState(dev9, D3DRS_CULLMODE, D3DCULL_NONE);
	IDirect3DDevice9_SetRenderState(dev9, D3DRS_LIGHTING, FALSE);
}

static void d3d9_fixed_function(void)
{
	IDirect3DTexture9 *tex = NULL;
	D3DLOCKED_RECT rect;
	int i, y;

	CHECK(!IDirect3DDevice9_SetFVF(dev9, VERTEX_FVF));
	draw9();
	check_half(0x00ff80, 0x400000);

	/* blending with what is there */
	IDirect3DDevice9_SetRenderState(dev9, D3DRS_ALPHABLENDENABLE, TRUE);
	IDirect3DDevice9_SetRenderState(dev9, D3DRS_SRCBLEND, D3DBLEND_ONE);
	IDirect3DDevice9_SetRenderState(dev9, D3DRS_DESTBLEND, D3DBLEND_ONE);
	draw9();
	check_half(0x40ff80, 0x400000);
	IDirect3DDevice9_SetRenderState(dev9, D3DRS_ALPHABLENDENABLE, FALSE);

	CHECK(!IDirect3DDevice9_CreateTexture(dev9, SIZE, SIZE, 1, 0, D3DFMT_X8R8G8B8, D3DPOOL_MANAGED,
					      &tex, NULL));
	CHECK(!IDirect3DTexture9_LockRect(tex, 0, &rect, NULL, 0));
	for (y = 0; y < SIZE; y++)
		memcpy((BYTE *)rect.pBits + y * rect.Pitch, image + y * SIZE, SIZE * 4);
	IDirect3DTexture9_UnlockRect(tex, 0);
	CHECK(!IDirect3DDevice9_SetTexture(dev9, 0, (IDirect3DBaseTexture9 *)tex));
	IDirect3DDevice9_SetTextureStageState(dev9, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	draw9();
	CHECK(!wrong_texels(), "%d", wrong_texels());

	for (i = 0; i < 3; i++) {
		HRESULT hr = IDirect3DDevice9_Present(dev9, NULL, NULL, NULL, NULL);

		CHECK(!hr, "%#lx", hr);
	}
	IDirect3DDevice9_SetTexture(dev9, 0, NULL);
	IDirect3DTexture9_Release(tex);
}

static IDirect3DPixelShader9 *pixel_shader9(const char *entry, const char *target)
{
	ID3DBlob *code = compile(hlsl9, entry, target);
	IDirect3DPixelShader9 *ps = NULL;
	HRESULT hr;

	if (!code)
		return NULL;
	hr = IDirect3DDevice9_CreatePixelShader(dev9, ID3D10Blob_GetBufferPointer(code), &ps);
	CHECK(!hr, "%s: %#lx", entry, hr);
	ID3D10Blob_Release(code);
	return ps;
}

static void d3d9_shaders(void)
{
	static const D3DVERTEXELEMENT9 elements[] = {
		{ 0, 0, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_POSITION, 0 },
		{ 0, 16, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_COLOR, 0 },
		{ 0, 20, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0 },
		D3DDECL_END()
	};
	static const float scale[4] = { 2.0f / SIZE, -2.0f / SIZE, -1, 1 }, tint[4] = { 1, 0.5f, 1, 1 };
	static const struct { const char *vs, *ps; } models[] = { { "vs_2_0", "ps_2_0" }, { "vs_3_0", "ps_3_0" } };
	IDirect3DVertexDeclaration9 *decl = NULL;
	IDirect3DVertexShader9 *vs;
	IDirect3DPixelShader9 *ps;
	IDirect3DQuery9 *query = NULL;
	DWORD samples = 0, i;
	ID3DBlob *code;

	CHECK(!IDirect3DDevice9_CreateVertexDeclaration(dev9, elements, &decl));
	for (i = 0; i < ARRAYSIZE(models); i++) {
		if (!(code = compile(hlsl9, "vs", models[i].vs)))
			continue;
		vs = NULL;
		CHECK(!IDirect3DDevice9_CreateVertexShader(dev9, ID3D10Blob_GetBufferPointer(code), &vs));
		ID3D10Blob_Release(code);
		ps = pixel_shader9("ps", models[i].ps);
		IDirect3DDevice9_SetVertexDeclaration(dev9, decl);
		IDirect3DDevice9_SetVertexShader(dev9, vs);
		IDirect3DDevice9_SetPixelShader(dev9, ps);
		IDirect3DDevice9_SetVertexShaderConstantF(dev9, 0, scale, 1);
		IDirect3DDevice9_SetPixelShaderConstantF(dev9, 1, tint, 1);
		draw9();
		check_half(0x008080, 0x400000);
		if (ps)
			IDirect3DPixelShader9_Release(ps);
		if (i == 1 && (ps = pixel_shader9("ps3", models[i].ps))) {
			IDirect3DDevice9_SetPixelShader(dev9, ps);
			CHECK(!IDirect3DDevice9_CreateQuery(dev9, D3DQUERYTYPE_OCCLUSION, &query));
			IDirect3DQuery9_Issue(query, D3DISSUE_BEGIN);
			draw9();
			IDirect3DQuery9_Issue(query, D3DISSUE_END);
			while (IDirect3DQuery9_GetData(query, &samples, sizeof(samples), D3DGETDATA_FLUSH) == S_FALSE)
				Sleep(1);
			CHECK(samples > SIZE * SIZE / 2 - SIZE && samples < SIZE * SIZE / 2 + SIZE, "%lu", samples);
			IDirect3DQuery9_Release(query);
			check_half(0x80ff00, 0x400000);
			IDirect3DPixelShader9_Release(ps);
		}
		IDirect3DDevice9_SetVertexShader(dev9, NULL);
		IDirect3DDevice9_SetPixelShader(dev9, NULL);
		if (vs)
			IDirect3DVertexShader9_Release(vs);
	}
	IDirect3DVertexDeclaration9_Release(decl);
	i = IDirect3DDevice9_Release(dev9);
	CHECK(!i, "%lu", i);
	IDirect3D9_Release(d3d9);
}

/* ---- version 10 ---- */

static const char hlsl10[] =
	"cbuffer cb { float4 tint; };\n"
	"struct v2p { float4 pos : SV_Position; float4 col : COLOR; };\n"
	"v2p vs(uint id : SV_VertexID)\n"
	"{ v2p o; o.pos = float4(id == 2 ? 1 : -1, id == 1 ? 1 : -1, 0.5, 1); o.col = float4(0, 1, 0.5, 1); return o; }\n"
	"float4 ps(v2p i) : SV_Target { return i.col * tint; }\n"
	"Texture2D tex;\n"
	"float4 ps_tex(v2p i) : SV_Target { return tex.Load(int3(i.pos.xy, 0)); }\n";

static void read_target10(ID3D10Device *dev, ID3D10Texture2D *target)
{
	ID3D10Texture2D *staging = NULL;
	D3D10_MAPPED_TEXTURE2D map;
	D3D10_TEXTURE2D_DESC desc;
	int y;

	ID3D10Texture2D_GetDesc(target, &desc);
	desc.Usage = D3D10_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D10_CPU_ACCESS_READ;
	desc.MiscFlags = 0;
	CHECK(!ID3D10Device_CreateTexture2D(dev, &desc, NULL, &staging));
	memset(px, 0xcc, sizeof(px));
	if (!staging)
		return;
	ID3D10Device_CopyResource(dev, (ID3D10Resource *)staging, (ID3D10Resource *)target);
	CHECK(!ID3D10Texture2D_Map(staging, 0, D3D10_MAP_READ, 0, &map));
	for (y = 0; y < SIZE; y++)
		memcpy(px + y * SIZE, (BYTE *)map.pData + y * map.RowPitch, SIZE * 4);
	ID3D10Texture2D_Unmap(staging, 0);
	ID3D10Texture2D_Release(staging);
}

static void dispatch(int ms)
{
	DWORD end = GetTickCount() + ms;
	MSG msg;

	while ((int)(end - GetTickCount()) > 0) {
		while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
			DispatchMessageW(&msg);
		Sleep(10);
	}
}

/* what a game sees of its window when the user leaves the full screen and comes back */
static void d3d9_fullscreen(void)
{
	D3DPRESENT_PARAMETERS params = {
		.BackBufferWidth = 640, .BackBufferHeight = 480, .BackBufferFormat = D3DFMT_X8R8G8B8,
		.BackBufferCount = 1, .SwapEffect = D3DSWAPEFFECT_DISCARD,
		.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE,
	};
	IDirect3DDevice9 *dev;
	IDirect3D9 *d3d;
	HRESULT hr;
	HWND win;
	RECT r;

	win = CreateWindowExW(0, L"static", L"lsw d3d full screen", WS_POPUP | WS_VISIBLE,
			      0, 0, 640, 480, NULL, NULL, NULL, NULL);
	CHECK(win != NULL);
	SetForegroundWindow(win);
	d3d = Direct3DCreate9(D3D_SDK_VERSION);
	params.hDeviceWindow = win;
	hr = IDirect3D9_CreateDevice(d3d, 0, D3DDEVTYPE_HAL, win, D3DCREATE_HARDWARE_VERTEXPROCESSING,
				     &params, &dev);
	CHECK(!hr, "%#lx", hr);
	if (hr)
		goto done;
	dispatch(500);
	CHECK(!IsIconic(win));
	GetClientRect(win, &r);
	CHECK(r.right == 640 && r.bottom == 480, "%ld x %ld", r.right, r.bottom);

	SetForegroundWindow(GetDesktopWindow());
	dispatch(500);
	CHECK(IsIconic(win));
	GetClientRect(win, &r);
	CHECK(!r.right && !r.bottom, "%ld x %ld", r.right, r.bottom);

	ShowWindow(win, SW_RESTORE);
	SetForegroundWindow(win);
	dispatch(500);
	CHECK(!IsIconic(win));
	GetClientRect(win, &r);
	CHECK(r.right == 640 && r.bottom == 480, "%ld x %ld", r.right, r.bottom);
	hr = IDirect3DDevice9_Reset(dev, &params);
	CHECK(!hr, "%#lx", hr);
	IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff400000, 1, 0);
	hr = IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
	CHECK(!hr, "%#lx", hr);
	IDirect3DDevice9_Release(dev);
done:
	IDirect3D9_Release(d3d);
	DestroyWindow(win);
}

static void d3d10(void)
{
	static const float clear[4] = { 0.25f, 0, 0, 1 }, tint[4] = { 1, 0.5f, 1, 1 };
	DXGI_SWAP_CHAIN_DESC desc = {
		.BufferDesc = { SIZE, SIZE, { 60, 1 }, DXGI_FORMAT_B8G8R8A8_UNORM },
		.SampleDesc = { 1, 0 }, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
		.BufferCount = 1, .OutputWindow = window, .Windowed = TRUE,
	};
	D3D10_BUFFER_DESC bd = { sizeof(tint), D3D10_USAGE_DEFAULT, D3D10_BIND_CONSTANT_BUFFER };
	D3D10_TEXTURE2D_DESC td = {
		.Width = SIZE, .Height = SIZE, .MipLevels = 1, .ArraySize = 1,
		.Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = { 1, 0 }, .BindFlags = D3D10_BIND_SHADER_RESOURCE,
	};
	D3D10_SUBRESOURCE_DATA init = { tint }, texels = { image, SIZE * 4 };
	D3D10_VIEWPORT vp = { 0, 0, SIZE, SIZE, 0, 1 };
	ID3D10ShaderResourceView *srv = NULL;
	ID3D10RenderTargetView *rtv = NULL;
	ID3D10Texture2D *back = NULL, *tex = NULL;
	ID3D10PixelShader *ps[2] = { NULL };
	ID3D10VertexShader *vs = NULL;
	IDXGISwapChain *swapchain = NULL;
	ID3D10Device *dev = NULL;
	IUnknown *interop = NULL;
	ID3D10Buffer *cb = NULL;
	ID3DBlob *code[3];
	HRESULT hr;
	int i;

	hr = D3D10CreateDeviceAndSwapChain(NULL, D3D10_DRIVER_TYPE_HARDWARE, NULL, 0, D3D10_SDK_VERSION,
					   &desc, &swapchain, &dev);
	CHECK(!hr, "%#lx", hr);
	if (!dev)
		return;
	hr = ID3D10Device_QueryInterface(dev, &IID_IDXGIVkInteropDevice, (void **)&interop);
	if (!getenv("LSW_WINED3D"))
		CHECK(!hr, "%#lx", hr);
	if (interop)
		IUnknown_Release(interop);

	code[0] = compile(hlsl10, "vs", "vs_4_0");
	code[1] = compile(hlsl10, "ps", "ps_4_0");
	code[2] = compile(hlsl10, "ps_tex", "ps_4_0");
	if (!code[0] || !code[1] || !code[2])
		return;
	CHECK(!ID3D10Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(code[0]),
					       ID3D10Blob_GetBufferSize(code[0]), &vs));
	for (i = 0; i < 2; i++)
		CHECK(!ID3D10Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(code[i + 1]),
						      ID3D10Blob_GetBufferSize(code[i + 1]), &ps[i]));
	CHECK(!ID3D10Device_CreateBuffer(dev, &bd, &init, &cb));
	CHECK(!ID3D10Device_CreateTexture2D(dev, &td, &texels, &tex));
	CHECK(!ID3D10Device_CreateShaderResourceView(dev, (ID3D10Resource *)tex, NULL, &srv));
	CHECK(!IDXGISwapChain_GetBuffer(swapchain, 0, &IID_ID3D10Texture2D, (void **)&back));
	CHECK(!ID3D10Device_CreateRenderTargetView(dev, (ID3D10Resource *)back, NULL, &rtv));

	ID3D10Device_OMSetRenderTargets(dev, 1, &rtv, NULL);
	ID3D10Device_RSSetViewports(dev, 1, &vp);
	ID3D10Device_IASetPrimitiveTopology(dev, D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D10Device_VSSetShader(dev, vs);
	ID3D10Device_PSSetConstantBuffers(dev, 0, 1, &cb);
	ID3D10Device_PSSetShaderResources(dev, 0, 1, &srv);
	for (i = 0; i < 2; i++) {
		ID3D10Device_ClearRenderTargetView(dev, rtv, clear);
		ID3D10Device_PSSetShader(dev, ps[i]);
		ID3D10Device_Draw(dev, 3, 0);
		read_target10(dev, back);
		if (i)
			CHECK(!wrong_texels(), "%d", wrong_texels());
		else
			check_half(0x008080, 0x400000);
	}
	hr = IDXGISwapChain_Present(swapchain, 0, 0);
	CHECK(!hr, "%#lx", hr);

	ID3D10Device_ClearState(dev);
	for (i = 0; i < 3; i++)
		ID3D10Blob_Release(code[i]);
	for (i = 0; i < 2; i++)
		ID3D10PixelShader_Release(ps[i]);
	ID3D10VertexShader_Release(vs);
	ID3D10RenderTargetView_Release(rtv);
	ID3D10ShaderResourceView_Release(srv);
	ID3D10Texture2D_Release(tex);
	ID3D10Texture2D_Release(back);
	ID3D10Buffer_Release(cb);
	IDXGISwapChain_Release(swapchain);
	ID3D10Device_Release(dev);
}

int main(void)
{
	int x, y;

	for (y = 0; y < SIZE; y++)
		for (x = 0; x < SIZE; x++)
			image[y * SIZE + x] = 0xff000000 | (x * 4) | (y * 4) << 8 | ((x ^ y) * 4) << 16;
	open_window();
	RUN(d3d9_create);
	if (dev9) {
		RUN(d3d9_fixed_function);
		RUN(d3d9_shaders);
	}
	RUN(d3d9_fullscreen);
	RUN(d3d10);
	DestroyWindow(window);
	return finish("d3d9");
}
