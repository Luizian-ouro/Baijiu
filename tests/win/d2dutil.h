/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * For the Direct2D tests: a small bitmap as target, and comparison of its
 * pixels with colours that the tests compute.
 */
#ifndef D2DUTIL_H
#define D2DUTIL_H

#define INITGUID
#include "wintest.h"
#include <math.h>
#include <float.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <d2d1helper.h>
#include <algorithm>

using std::min;
using std::max;

#define SIZE 64

static ID2D1Factory1 *factory;
static ID2D1Device *device;
static ID2D1DeviceContext *context;
static ID2D1Bitmap1 *target, *staging;
static UINT32 image[SIZE][SIZE];

struct colour { float r, g, b, a; };

/* premultiplied, as it is in the target */
static colour pixel(int x, int y)
{
	UINT32 p = image[y][x];
	colour c = {((p >> 16) & 0xff) / 255.0f, ((p >> 8) & 0xff) / 255.0f, (p & 0xff) / 255.0f, (p >> 24) / 255.0f};
	return c;
}

static inline colour premultiplied(float r, float g, float b, float a)
{
	colour c = {r * a, g * a, b * a, a};
	return c;
}

static colour times(const colour &c, float f)
{
	colour r = {c.r * f, c.g * f, c.b * f, c.a * f};
	return r;
}

static colour plus(const colour &a, const colour &b)
{
	colour r = {min(a.r + b.r, 1.0f), min(a.g + b.g, 1.0f), min(a.b + b.b, 1.0f), min(a.a + b.a, 1.0f)};
	return r;
}

static inline colour over(const colour &s, const colour &d)
{
	return plus(s, times(d, 1.0f - s.a));
}

static bool same(const colour &a, const colour &b, float limit = 2.5f)
{
	limit /= 255.0f;
	return fabsf(a.r - b.r) <= limit && fabsf(a.g - b.g) <= limit && fabsf(a.b - b.b) <= limit
		&& fabsf(a.a - b.a) <= limit;
}

static void check_pixel(const char *name, int line, int x, int y, const colour &want, float limit = 2.5f)
{
	colour got = pixel(x, y);

	CHECK(same(got, want, limit), "line %d, %s, at %d,%d: got %.3f %.3f %.3f %.3f, want %.3f %.3f %.3f %.3f",
	      line, name, x, y, got.r, got.g, got.b, got.a, want.r, want.g, want.b, want.a);
}
#define PIXEL(x, y, ...) check_pixel(name, __LINE__, x, y, __VA_ARGS__)

static void read_target(void)
{
	D2D1_MAPPED_RECT map;
	HRESULT hr;

	memset(image, 0xcc, sizeof(image));
	hr = staging->CopyFromBitmap(NULL, target, NULL);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = staging->Map(D2D1_MAP_OPTIONS_READ, &map);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr != S_OK)
		return;
	for (int y = 0; y < SIZE; y++)
		memcpy(image[y], map.bits + y * map.pitch, sizeof(image[y]));
	staging->Unmap();
}

static inline ID2D1SolidColorBrush *brush(float r, float g, float b, float a)
{
	static ID2D1SolidColorBrush *solid;

	if (!solid)
		context->CreateSolidColorBrush(D2D1::ColorF(r, g, b, a), &solid);
	solid->SetColor(D2D1::ColorF(r, g, b, a));
	return solid;
}

static void begin(float r, float g, float b, float a)
{
	context->SetTarget(target);
	context->SetTransform(D2D1::Matrix3x2F::Identity());
	context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
	context->SetUnitMode(D2D1_UNIT_MODE_DIPS);
	context->SetDpi(96.0f, 96.0f);
	context->BeginDraw();
	context->Clear(D2D1::ColorF(r, g, b, a));
}

static void end(HRESULT want, int line)
{
	HRESULT hr = context->EndDraw();

	CHECK(hr == want, "line %d: hr %#lx, want %#lx", line, hr, want);
	read_target();
}

static bool create_device(void)
{
	D2D1_BITMAP_PROPERTIES1 properties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
	ID3D11Device *d3d_device;
	IDXGIDevice *dxgi_device;
	HRESULT hr;

	hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
			       NULL, 0, D3D11_SDK_VERSION, &d3d_device, NULL, NULL);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr != S_OK)
		return false;
	hr = d3d_device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_device);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = factory->CreateDevice(dxgi_device, &device);
	CHECK(hr == S_OK, "hr %#lx", hr);
	dxgi_device->Release();
	d3d_device->Release();
	if (hr != S_OK)
		return false;
	hr = device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &context);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = context->CreateBitmap(D2D1::SizeU(SIZE, SIZE), NULL, 0, &properties, &target);
	CHECK(hr == S_OK, "hr %#lx", hr);
	properties.bitmapOptions = D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
	hr = context->CreateBitmap(D2D1::SizeU(SIZE, SIZE), NULL, 0, &properties, &staging);
	CHECK(hr == S_OK, "hr %#lx", hr);
	return hr == S_OK;
}

#endif
