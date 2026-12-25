// SPDX-License-Identifier: LGPL-2.1-or-later
/* Direct3D 8: draw with the fixed functions and a vertex shader, then look at the pixels. */
#define COBJMACROS
#include "wintest.h"
#include <d3d8.h>
#include "d3dtest.h"

static IDirect3D8 *d3d;
static IDirect3DDevice8 *dev;

/* vs.1.1: dcl_position v0, dcl_color v5; mov oPos, v0; mov oD0, c0 */
static const DWORD declaration[] = {
	D3DVSD_STREAM(0), D3DVSD_REG(0, D3DVSDT_FLOAT4), D3DVSD_END()
};
static const DWORD vertex_shader[] = {
	D3DVS_VERSION(1, 1),
	D3DSIO_MOV, 0xc00f0000, 0x90e40000,	/* oPos, v0 */
	D3DSIO_MOV, 0xd00f0000, 0xa0e40000,	/* oD0, c0 */
	D3DVS_END()
};

static void read_back_buffer(void)
{
	IDirect3DSurface8 *back = NULL;
	D3DLOCKED_RECT rect;
	HRESULT hr;
	int y;

	CHECK(!IDirect3DDevice8_GetBackBuffer(dev, 0, D3DBACKBUFFER_TYPE_MONO, &back));
	memset(px, 0xcc, sizeof(px));
	if (!back)
		return;
	hr = IDirect3DSurface8_LockRect(back, &rect, NULL, D3DLOCK_READONLY);
	CHECK(!hr, "%#lx", hr);
	if (!hr) {
		for (y = 0; y < SIZE; y++)
			memcpy(px + y * SIZE, (BYTE *)rect.pBits + y * rect.Pitch, SIZE * 4);
		IDirect3DSurface8_UnlockRect(back);
	}
	IDirect3DSurface8_Release(back);
}

static void draw(const void *vertices, UINT stride)
{
	HRESULT hr;

	CHECK(!IDirect3DDevice8_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff400000, 1, 0));
	CHECK(!IDirect3DDevice8_BeginScene(dev));
	hr = IDirect3DDevice8_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1, vertices, stride);
	CHECK(!hr, "%#lx", hr);
	CHECK(!IDirect3DDevice8_EndScene(dev));
	read_back_buffer();
}

static void test_create(void)
{
	D3DPRESENT_PARAMETERS params = {
		.BackBufferWidth = SIZE, .BackBufferHeight = SIZE, .BackBufferFormat = D3DFMT_X8R8G8B8,
		.BackBufferCount = 1, .SwapEffect = D3DSWAPEFFECT_DISCARD, .hDeviceWindow = window,
		.Windowed = TRUE, .Flags = D3DPRESENTFLAG_LOCKABLE_BACKBUFFER,
	};
	/* there is no import library for 64-bit programs */
	IDirect3D8 *(WINAPI *create)(UINT) =
		(void *)GetProcAddress(LoadLibraryA("d3d8.dll"), "Direct3DCreate8");
	D3DADAPTER_IDENTIFIER8 id;
	HRESULT hr;

	CHECK(create != NULL);
	if (!create)
		return;
	d3d = create(D3D_SDK_VERSION);
	CHECK(d3d != NULL);
	if (!d3d)
		return;
	CHECK(!IDirect3D8_GetAdapterIdentifier(d3d, 0, D3DENUM_NO_WHQL_LEVEL, &id));
	printf("     version 8 on %s\n", id.Description);
	hr = IDirect3D8_CreateDevice(d3d, 0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING,
				     &params, &dev);
	CHECK(!hr, "%#lx", hr);
	/* Wine's own implementation, for OpenGL */
	if (!getenv("LSW_WINED3D"))
		CHECK(!GetModuleHandleA("wined3d.dll"));
}

static void test_draw(void)
{
	static const float corners[3][4] = { { -1, -1, 0.5f, 1 }, { -1, 1, 0.5f, 1 }, { 1, -1, 0.5f, 1 } };
	static const float color[4] = { 0, 0.5f, 1, 1 };
	DWORD shader = 0;
	HRESULT hr;

	IDirect3DDevice8_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
	IDirect3DDevice8_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
	CHECK(!IDirect3DDevice8_SetVertexShader(dev, VERTEX_FVF));
	draw(half, sizeof(half[0]));
	check_half(0x00ff80, 0x400000);

	hr = IDirect3DDevice8_CreateVertexShader(dev, declaration, vertex_shader, &shader, 0);
	CHECK(!hr, "%#lx", hr);
	CHECK(!IDirect3DDevice8_SetVertexShader(dev, shader));
	CHECK(!IDirect3DDevice8_SetVertexShaderConstant(dev, 0, color, 1));
	draw(corners, sizeof(corners[0]));
	check_half(0x0080ff, 0x400000);

	hr = IDirect3DDevice8_Present(dev, NULL, NULL, NULL, NULL);
	CHECK(!hr, "%#lx", hr);
	IDirect3DDevice8_SetVertexShader(dev, VERTEX_FVF);
	IDirect3DDevice8_DeleteVertexShader(dev, shader);
}

int main(void)
{
	open_window();
	RUN(test_create);
	if (dev) {
		RUN(test_draw);
		CHECK(!IDirect3DDevice8_Release(dev));
	}
	if (d3d)
		IDirect3D8_Release(d3d);
	DestroyWindow(window);
	return finish("d3d8");
}
