// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Direct2D drawing: blend modes, layers, clips, units. What is drawn is
 * compared with colours that are computed here.
 */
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

static colour premultiplied(float r, float g, float b, float a)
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

static colour over(const colour &s, const colour &d)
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

static ID2D1SolidColorBrush *brush(float r, float g, float b, float a)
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

static D2D1_LAYER_PARAMETERS1 layer(float opacity = 1.0f, ID2D1Geometry *mask = NULL)
{
	return D2D1::LayerParameters1(D2D1::InfiniteRect(), mask, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
				      D2D1::IdentityMatrix(), opacity, NULL, D2D1_LAYER_OPTIONS1_NONE);
}

static void test_primitive_blend(void)
{
	static const char *names[] = {"source over", "copy", "min", "add", "max"};
	colour s = premultiplied(1.0f, 0.5f, 0.2f, 0.6f), d = premultiplied(0.2f, 0.4f, 1.0f, 0.8f), want;

	for (int i = 0; i < 5; i++) {
		const char *name = names[i];

		begin(0.2f, 0.4f, 1.0f, 0.8f);
		context->SetPrimitiveBlend((D2D1_PRIMITIVE_BLEND)i);
		context->FillRectangle(D2D1::RectF(16, 16, 48, 48), brush(1.0f, 0.5f, 0.2f, 0.6f));
		end(S_OK, __LINE__);

		if (i == 0)
			want = over(s, d);
		else if (i == 1)
			want = s;
		else if (i == 2)
			want = {min(s.r, d.r), min(s.g, d.g), min(s.b, d.b), min(s.a, d.a)};
		else if (i == 3)
			want = plus(s, d);
		else
			want = {max(s.r, d.r), max(s.g, d.g), max(s.b, d.b), max(s.a, d.a)};
		PIXEL(32, 32, want);
		PIXEL(17, 46, want);
		PIXEL(8, 32, d);
	}
}

static void test_layers(void)
{
	colour white = {1, 1, 1, 1}, none = {0, 0, 0, 0};
	colour red = premultiplied(1, 0, 0, 1), green = premultiplied(0, 1, 0, 1);
	ID2D1RectangleGeometry *rect;
	ID2D1RoundedRectangleGeometry *rounded;
	ID2D1EllipseGeometry *ellipse;
	ID2D1LinearGradientBrush *gradient;
	ID2D1GradientStopCollection *stops;
	D2D1_GRADIENT_STOP stop[2];
	D2D1_LAYER_PARAMETERS1 params;
	D2D1_LAYER_PARAMETERS old;
	ID2D1Layer *object;
	const char *name;
	ID2D1Image *image;
	HRESULT hr;

	name = "opacity";
	begin(1, 1, 1, 1);
	params = layer(0.5f);
	context->PushLayer(&params, NULL);
	context->FillRectangle(D2D1::RectF(8, 8, 40, 40), brush(1, 0, 0, 1));
	context->FillRectangle(D2D1::RectF(24, 24, 56, 56), brush(0, 1, 0, 1));
	context->GetTarget(&image);
	CHECK(image == target, "%p, %p", image, target);
	image->Release();
	context->PopLayer();
	context->FillRectangle(D2D1::RectF(0, 0, 4, 4), brush(0, 1, 0, 1));
	end(S_OK, __LINE__);
	PIXEL(16, 16, over(times(red, 0.5f), white));
	PIXEL(32, 32, over(times(green, 0.5f), white));
	PIXEL(50, 50, over(times(green, 0.5f), white));
	PIXEL(60, 60, white);
	PIXEL(2, 2, green);

	name = "clear in a layer";
	begin(1, 0, 0, 1);
	params = layer(0.25f);
	context->PushLayer(&params, NULL);
	context->Clear(D2D1::ColorF(0, 1, 0, 1));
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(16, 16, over(times(green, 0.25f), red));

	name = "the layer starts transparent";
	begin(1, 0, 0, 1);
	params = layer();
	context->PushLayer(&params, NULL);
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(16, 16, red);

	name = "bounds";
	begin(1, 0, 0, 1);
	params = layer();
	params.contentBounds = D2D1::RectF(5, 6, 20, 30);
	context->SetTransform(D2D1::Matrix3x2F::Translation(10, 0));
	context->PushLayer(&params, NULL);
	context->Clear(D2D1::ColorF(0, 1, 0, 1));
	context->SetTransform(D2D1::Matrix3x2F::Identity());
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(15, 6, green);
	PIXEL(29, 29, green);
	PIXEL(14, 6, red);
	PIXEL(15, 5, red);
	PIXEL(30, 29, red);
	PIXEL(29, 30, red);

	name = "rotated bounds";
	begin(1, 0, 0, 1);
	params = layer();
	params.contentBounds = D2D1::RectF(-16, -16, 16, 16);
	context->SetTransform(D2D1::Matrix3x2F::Rotation(45) * D2D1::Matrix3x2F::Translation(32, 32));
	context->PushLayer(&params, NULL);
	context->Clear(D2D1::ColorF(0, 1, 0, 1));
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(32, 32, green);
	PIXEL(32, 12, green);
	PIXEL(52, 32, green);
	PIXEL(18, 18, red);
	PIXEL(46, 46, red);
	PIXEL(16, 46, red);

	name = "mask";
	hr = factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(16, 16), 12, 12), &ellipse);
	CHECK(hr == S_OK, "hr %#lx", hr);
	begin(1, 0, 0, 1);
	params = layer(0.5f, ellipse);
	params.maskTransform = D2D1::Matrix3x2F::Scale(2, 1);
	context->SetTransform(D2D1::Matrix3x2F::Translation(0, 20));
	context->PushLayer(&params, NULL);
	context->SetTransform(D2D1::Matrix3x2F::Identity());
	context->FillRectangle(D2D1::RectF(0, 0, 64, 40), brush(0, 1, 0, 1));
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(32, 36, over(times(green, 0.5f), red));
	PIXEL(52, 36, over(times(green, 0.5f), red));
	PIXEL(32, 26, over(times(green, 0.5f), red));
	PIXEL(12, 26, red);
	PIXEL(32, 44, red);
	PIXEL(32, 22, red);

	name = "mask and rotated bounds";
	begin(1, 0, 0, 1);
	params = layer(1.0f, ellipse);
	params.maskTransform = D2D1::Matrix3x2F::Translation(-16, -16);
	params.contentBounds = D2D1::RectF(0, -32, 32, 32);
	context->SetTransform(D2D1::Matrix3x2F::Rotation(45) * D2D1::Matrix3x2F::Translation(32, 32));
	context->PushLayer(&params, NULL);
	context->Clear(D2D1::ColorF(0, 1, 0, 1));
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(36, 36, green);
	PIXEL(39, 39, green);
	PIXEL(28, 28, red);
	PIXEL(25, 25, red);
	PIXEL(42, 42, red);

	name = "opacity brush";
	stop[0] = {0.0f, {0, 0, 0, 0}};
	stop[1] = {1.0f, {0, 0, 0, 1}};
	hr = context->CreateGradientStopCollection(stop, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &stops);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = context->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0),
				D2D1::Point2F(64, 0)), stops, &gradient);
	CHECK(hr == S_OK, "hr %#lx", hr);
	begin(1, 0, 0, 1);
	params = layer(0.5f);
	params.opacityBrush = gradient;
	context->PushLayer(&params, NULL);
	context->FillRectangle(D2D1::RectF(0, 0, 64, 32), brush(0, 1, 0, 1));
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(16, 16, over(times(green, 0.5f * 16.5f / 64), red), 4);
	PIXEL(48, 16, over(times(green, 0.5f * 48.5f / 64), red), 4);
	PIXEL(48, 40, red);

	name = "nested";
	begin(1, 1, 1, 1);
	context->PushAxisAlignedClip(D2D1::RectF(4, 4, 60, 60), D2D1_ANTIALIAS_MODE_ALIASED);
	params = layer(0.5f);
	context->PushLayer(&params, NULL);
	context->FillRectangle(D2D1::RectF(0, 0, 64, 64), brush(1, 0, 0, 1));
	context->PushAxisAlignedClip(D2D1::RectF(16, 16, 64, 64), D2D1_ANTIALIAS_MODE_ALIASED);
	params = layer(0.5f);
	context->PushLayer(&params, NULL);
	context->FillRectangle(D2D1::RectF(0, 0, 40, 40), brush(0, 1, 0, 1));
	context->PopLayer();
	context->PopAxisAlignedClip();
	context->FillRectangle(D2D1::RectF(50, 10, 64, 14), brush(0, 1, 0, 1));
	context->PopLayer();
	context->PopAxisAlignedClip();
	end(S_OK, __LINE__);
	PIXEL(2, 2, white);
	PIXEL(8, 8, over(times(red, 0.5f), white));
	PIXEL(20, 20, over(times(over(times(green, 0.5f), red), 0.5f), white));
	PIXEL(45, 45, over(times(red, 0.5f), white));
	PIXEL(55, 12, over(times(green, 0.5f), white));
	PIXEL(62, 12, white);

	name = "copy";
	hr = factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(D2D1::RectF(16, 16, 48, 48), 12, 12), &rounded);
	CHECK(hr == S_OK, "hr %#lx", hr);
	begin(1, 0, 0, 1);
	context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
	params = layer();
	context->PushLayer(&params, NULL);
	context->Clear(D2D1::ColorF(0, 0, 0, 0));
	context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
	context->FillGeometry(rounded, brush(0, 1, 0, 0.5f));
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(32, 32, premultiplied(0, 1, 0, 0.5f));
	PIXEL(17, 17, none);
	PIXEL(4, 4, none);
	rounded->Release();

	name = "from the background, without alpha";
	begin(1, 0, 0, 0.5f);
	params = layer();
	params.layerOptions = D2D1_LAYER_OPTIONS1_INITIALIZE_FROM_BACKGROUND;
	params.contentBounds = D2D1::RectF(0, 0, 32, 64);
	context->PushLayer(&params, NULL);
	context->FillRectangle(D2D1::RectF(0, 32, 64, 64), brush(0, 1, 0, 1));
	context->PopLayer();
	params = layer();
	params.layerOptions = D2D1_LAYER_OPTIONS1_IGNORE_ALPHA;
	params.contentBounds = D2D1::RectF(32, 0, 64, 64);
	context->PushLayer(&params, NULL);
	context->FillRectangle(D2D1::RectF(0, 32, 64, 64), brush(0, 1, 0, 0.5f));
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(16, 16, premultiplied(1, 0, 0, 0.75f));
	PIXEL(16, 48, green);
	PIXEL(48, 16, premultiplied(0, 0, 0, 1));
	PIXEL(48, 48, premultiplied(0, 0.5f, 0, 1));

	name = "layer objects";
	hr = context->CreateLayer(NULL, &object);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = factory->CreateRectangleGeometry(D2D1::RectF(10, 10, 20, 20), &rect);
	CHECK(hr == S_OK, "hr %#lx", hr);
	begin(1, 0, 0, 1);
	old = D2D1::LayerParameters(D2D1::InfiniteRect(), rect);
	context->PushLayer(&old, object);
	context->FillRectangle(D2D1::RectF(0, 0, 64, 64), brush(0, 1, 0, 1));
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(10, 10, green);
	PIXEL(19, 19, green);
	PIXEL(9, 10, red);
	PIXEL(20, 19, red);
	rect->Release();
	object->Release();

	gradient->Release();
	stops->Release();
	ellipse->Release();
}

static void test_layer_errors(void)
{
	const char *name = "errors";
	D2D1_LAYER_PARAMETERS1 params = layer();
	colour green = {0, 1, 0, 1};

	begin(0, 1, 0, 1);
	context->PopLayer();
	end(D2DERR_POP_CALL_DID_NOT_MATCH_PUSH, __LINE__);

	begin(0, 1, 0, 1);
	context->PopAxisAlignedClip();
	end(D2DERR_POP_CALL_DID_NOT_MATCH_PUSH, __LINE__);

	begin(0, 1, 0, 1);
	context->PushAxisAlignedClip(D2D1::RectF(0, 0, 8, 8), D2D1_ANTIALIAS_MODE_ALIASED);
	context->PopLayer();
	end(D2DERR_POP_CALL_DID_NOT_MATCH_PUSH, __LINE__);

	begin(0, 1, 0, 1);
	context->PushLayer(&params, NULL);
	context->PopAxisAlignedClip();
	end(D2DERR_POP_CALL_DID_NOT_MATCH_PUSH, __LINE__);

	begin(0, 1, 0, 1);
	context->PushLayer(&params, NULL);
	end(D2DERR_PUSH_POP_UNBALANCED, __LINE__);

	begin(0, 1, 0, 1);
	context->PushAxisAlignedClip(D2D1::RectF(0, 0, 8, 8), D2D1_ANTIALIAS_MODE_ALIASED);
	end(D2DERR_PUSH_POP_UNBALANCED, __LINE__);

	/* nothing is left of them */
	begin(0, 1, 0, 1);
	end(S_OK, __LINE__);
	PIXEL(2, 2, green);
	PIXEL(40, 40, green);
}

static void test_units(void)
{
	colour red = {1, 0, 0, 1}, green = {0, 1, 0, 1};
	const char *name = "dpi";
	D2D1_LAYER_PARAMETERS1 params;
	ID2D1BitmapBrush *bitmap_brush;
	ID2D1Bitmap *bitmap;
	UINT32 data[4] = {0xffff0000, 0xff00ff00, 0xff00ff00, 0xffff0000};
	HRESULT hr;

	begin(1, 0, 0, 1);
	context->SetDpi(192.0f, 192.0f);
	context->SetTransform(D2D1::Matrix3x2F::Translation(4, 8));
	context->PushAxisAlignedClip(D2D1::RectF(0, 0, 10, 10), D2D1_ANTIALIAS_MODE_ALIASED);
	context->Clear(D2D1::ColorF(0, 1, 0, 1));
	context->PopAxisAlignedClip();
	end(S_OK, __LINE__);
	PIXEL(8, 16, green);
	PIXEL(27, 35, green);
	PIXEL(7, 16, red);
	PIXEL(8, 15, red);
	PIXEL(28, 35, red);
	PIXEL(27, 36, red);

	name = "layer with dpi";
	begin(1, 0, 0, 1);
	context->SetDpi(192.0f, 192.0f);
	context->SetTransform(D2D1::Matrix3x2F::Translation(4, 8));
	params = layer();
	params.contentBounds = D2D1::RectF(0, 0, 10, 10);
	context->PushLayer(&params, NULL);
	context->FillRectangle(D2D1::RectF(5, 0, 64, 64), brush(0, 1, 0, 1));
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(18, 16, green);
	PIXEL(27, 35, green);
	PIXEL(17, 20, red);
	PIXEL(18, 15, red);
	PIXEL(28, 35, red);
	PIXEL(27, 36, red);

	name = "pixels";
	begin(1, 0, 0, 1);
	context->SetDpi(192.0f, 192.0f);
	context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
	context->SetTransform(D2D1::Matrix3x2F::Translation(4, 8));
	context->FillRectangle(D2D1::RectF(0, 0, 10, 10), brush(0, 1, 0, 1));
	context->PushAxisAlignedClip(D2D1::RectF(20, 0, 30, 10), D2D1_ANTIALIAS_MODE_ALIASED);
	context->Clear(D2D1::ColorF(0, 1, 0, 1));
	context->PopAxisAlignedClip();
	params = layer();
	params.contentBounds = D2D1::RectF(40, 0, 50, 10);
	context->PushLayer(&params, NULL);
	context->Clear(D2D1::ColorF(0, 1, 0, 1));
	context->PopLayer();
	end(S_OK, __LINE__);
	for (int x = 4; x < 64; x += 20) {
		PIXEL(x, 8, green);
		PIXEL(x + 9, 17, green);
		PIXEL(x - 1, 8, red);
		PIXEL(x, 7, red);
		PIXEL(x + 10, 17, red);
		PIXEL(x + 9, 18, red);
	}

	/* more than one filter in the same frame */
	name = "filters";
	hr = context->CreateBitmap(D2D1::SizeU(2, 2), data, 8, D2D1::BitmapProperties(D2D1::PixelFormat(
				DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &bitmap);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = context->CreateBitmapBrush(bitmap, D2D1::BitmapBrushProperties(), &bitmap_brush);
	CHECK(hr == S_OK, "hr %#lx", hr);
	begin(0, 0, 0, 0);
	context->DrawBitmap(bitmap, D2D1::RectF(0, 0, 32, 32), 1.0f, D2D1_INTERPOLATION_MODE_CUBIC);
	context->DrawBitmap(bitmap, D2D1::RectF(32, 0, 64, 32), 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
	context->DrawBitmap(bitmap, D2D1::RectF(0, 32, 32, 64), 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
	end(S_OK, __LINE__);
	PIXEL(33, 1, red);
	PIXEL(47, 15, red);
	PIXEL(48, 15, green);
	PIXEL(47, 16, green);
	PIXEL(16, 48, premultiplied(0.5f, 0.5f, 0, 1), 12);
	bitmap_brush->Release();
	bitmap->Release();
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

int main(void)
{
	HRESULT hr;

	hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&factory);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr == S_OK && create_device()) {
		RUN(test_primitive_blend);
		RUN(test_layers);
		RUN(test_layer_errors);
		RUN(test_units);
	}
	return finish("d2draw");
}
