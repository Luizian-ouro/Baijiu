// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Direct2D effects, the second part: transfer functions, masks, borders,
 * kernels, noise, lights, colour management and the effects of Windows 10.
 * The expected values are computed here from the documented formulas. Where
 * Microsoft doesn't say what an effect computes, only what has to be true for
 * any formula is checked.
 */
#include "d2dutil.h"
#include <d2d1effects.h>
#include <wincodec.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define EFFECT(name, ...) DEFINE_GUID(CLSID_D2D1##name, __VA_ARGS__)
/* missing in mingw's headers */
EFFECT(YCbCr, 0x99503cc1,0x66c7,0x45c9,0xa8,0x75,0x8a,0xd8,0xa7,0x91,0x44,0x01);
enum {
	D2D1_HISTOGRAM_PROP_NUM_BINS = 0,
	D2D1_HISTOGRAM_PROP_CHANNEL_SELECT = 1,
	D2D1_HISTOGRAM_PROP_HISTOGRAM_OUTPUT = 2,
};
EFFECT(AlphaMask, 0xc80ecff0,0x3fd5,0x4f05,0x83,0x28,0xc5,0xd1,0x72,0x4b,0x4f,0x0a);
EFFECT(ChromaKey, 0x74c01f5b,0x2a0d,0x408c,0x88,0xe2,0xc7,0xa3,0xc7,0x19,0x77,0x42);
EFFECT(Contrast, 0xb648a78a,0x0ed5,0x4f80,0xa9,0x4a,0x8e,0x82,0x5a,0xca,0x6b,0x77);
EFFECT(CrossFade, 0x12f575e8,0x4db1,0x485f,0x9a,0x84,0x03,0xa0,0x7d,0xd3,0x82,0x9f);
EFFECT(EdgeDetection, 0xeff583ca,0xcb07,0x4aa9,0xac,0x5d,0x2c,0xc4,0x4c,0x76,0x46,0x0f);
EFFECT(Emboss, 0xb1c5eb2b,0x0348,0x43f0,0x81,0x07,0x49,0x57,0xca,0xcb,0xa2,0xae);
EFFECT(Exposure, 0xb56c8cfa,0xf634,0x41ee,0xbe,0xe0,0xff,0xa6,0x17,0x10,0x60,0x04);
EFFECT(HdrToneMap, 0x7b0b748d,0x4610,0x4486,0xa9,0x0c,0x99,0x9d,0x9a,0x2e,0x2b,0x11);
EFFECT(HighlightsShadows, 0xcadc8384,0x323f,0x4c7e,0xa3,0x61,0x2e,0x2b,0x24,0xdf,0x6e,0xe4);
EFFECT(HueToRgb, 0x7b78a6bd,0x0141,0x4def,0x8a,0x52,0x63,0x56,0xee,0x0c,0xbd,0xd5);
EFFECT(Invert, 0xe0c3784d,0xcb39,0x4e84,0xb6,0xfd,0x6b,0x72,0xf0,0x81,0x02,0x63);
EFFECT(LookupTable3D, 0x349e0eda,0x0088,0x4a79,0x9c,0xa3,0xc7,0xe3,0x00,0x20,0x20,0x20);
EFFECT(Opacity, 0x811d79a4,0xde28,0x4454,0x80,0x94,0xc6,0x46,0x85,0xf8,0xbd,0x4c);
EFFECT(Posterize, 0x2188945e,0x33a3,0x4366,0xb7,0xbc,0x08,0x6b,0xd0,0x2d,0x08,0x84);
EFFECT(RgbToHue, 0x23f3e5ec,0x91e8,0x4d3d,0xad,0x0a,0xaf,0xad,0xc1,0x00,0x4a,0xa1);
EFFECT(Sepia, 0x3a1af410,0x5f1d,0x4dbe,0x84,0xdf,0x91,0x5d,0xa7,0x9b,0x71,0x53);
EFFECT(Sharpen, 0xc9b887cb,0xc5ff,0x4dc5,0x97,0x79,0x27,0x3d,0xcf,0x41,0x7c,0x7d);
EFFECT(Straighten, 0x4da47b12,0x79a3,0x4fb0,0x82,0x37,0xbb,0xc3,0xb2,0xa4,0xde,0x08);
EFFECT(TemperatureTint, 0x89176087,0x8af9,0x4a08,0xae,0xb1,0x89,0x5f,0x38,0xdb,0x17,0x66);
EFFECT(Tint, 0x36312b17,0xf7dd,0x4014,0x91,0x5d,0xff,0xca,0x76,0x8c,0xf2,0x11);
EFFECT(Vignette, 0xc00c40be,0x5e67,0x4ca3,0x95,0xb4,0xf4,0xb0,0x2c,0x11,0x51,0x35);
EFFECT(WhiteLevelAdjustment, 0x44a1cadb,0x6cdd,0x4818,0x8f,0xf4,0x26,0xc1,0xcf,0xe9,0x5b,0xdb);

/* nor is d2d1_3.h: ID2D1DeviceContext2 and one of its methods */
DEFINE_GUID(IID_ID2D1DeviceContext2, 0x394ea6a3,0x0c34,0x4321,0x95,0x0b,0x6c,0xa2,0x0f,0x0b,0xe6,0xc7);

static HRESULT create_lookup_table(IUnknown *context2, const UINT32 *extents, const void *data, UINT32 size,
				   const UINT32 *strides, IUnknown **table)
{
	typedef HRESULT (WINAPI *create)(IUnknown *, D2D1_BUFFER_PRECISION, const UINT32 *, const BYTE *, UINT32,
					 const UINT32 *, IUnknown **);
	return (*(create **)context2)[99](context2, D2D1_BUFFER_PRECISION_32BPC_FLOAT, extents, (const BYTE *)data,
					  size, strides, table);
}

struct patch { int left, top, right, bottom; colour c; };
static const colour none = {0, 0, 0, 0};

static UINT32 to_bgra(const colour &c)
{
	return (UINT32)(c.a * 255.0f + 0.5f) << 24 | (UINT32)(c.r * 255.0f + 0.5f) << 16
		| (UINT32)(c.g * 255.0f + 0.5f) << 8 | (UINT32)(c.b * 255.0f + 0.5f);
}

static ID2D1Bitmap1 *bitmap(int width, int height, const UINT32 *data, float dpi = 96.0f)
{
	D2D1_BITMAP_PROPERTIES1 properties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
	ID2D1Bitmap1 *result = NULL;
	HRESULT hr = context->CreateBitmap(D2D1::SizeU(width, height), data, width * 4, &properties, &result);

	CHECK(hr == S_OK, "hr %#lx", hr);
	return result;
}

static ID2D1Bitmap1 *bitmap(int width, int height, const patch *patches, int count, float dpi = 96.0f)
{
	UINT32 *data = (UINT32 *)calloc(width * height, 4);
	ID2D1Bitmap1 *result;

	for (int i = 0; i < count; i++)
		for (int y = patches[i].top; y < patches[i].bottom; y++)
			for (int x = patches[i].left; x < patches[i].right; x++)
				data[y * width + x] = to_bgra(patches[i].c);
	result = bitmap(width, height, data, dpi);
	free(data);
	return result;
}

static ID2D1Bitmap1 *bitmap(int width, int height, const colour &c, float dpi = 96.0f)
{
	patch all = {0, 0, width, height, c};
	return bitmap(width, height, &all, 1, dpi);
}

/* a different colour for each pixel */
static colour pattern(int x, int y)
{
	colour c = {(x * 16 + 8) / 255.0f, (y * 16 + 8) / 255.0f, ((x * 7 + y * 5) % 16 * 16) / 255.0f, 1};
	return c;
}

static ID2D1Bitmap1 *pattern_bitmap(int width, int height, float dpi = 96.0f)
{
	UINT32 *data = (UINT32 *)calloc(width * height, 4);
	ID2D1Bitmap1 *result;

	for (int y = 0; y < height; y++)
		for (int x = 0; x < width; x++)
			data[y * width + x] = to_bgra(pattern(x, y));
	result = bitmap(width, height, data, dpi);
	free(data);
	return result;
}

static ID2D1Effect *effect(const CLSID &id, ID2D1Image *input = NULL, ID2D1Image *second = NULL)
{
	ID2D1Effect *result = NULL;
	HRESULT hr = context->CreateEffect(id, &result);

	CHECK(hr == S_OK, "hr %#lx", hr);
	if (input)
		result->SetInput(0, input);
	if (second)
		result->SetInput(1, second);
	return result;
}

template <class T> static void set(ID2D1Effect *e, UINT32 index, const T &value)
{
	HRESULT hr = e->SetValue(index, value);
	CHECK(hr == S_OK, "property %u: hr %#lx", index, hr);
}

static void set_blob(ID2D1Effect *e, UINT32 index, const float *values, UINT32 count)
{
	HRESULT hr = e->SetValue(index, D2D1_PROPERTY_TYPE_BLOB, (const BYTE *)values, count * sizeof(*values));
	CHECK(hr == S_OK, "property %u: hr %#lx", index, hr);
}

static void set_object(ID2D1Effect *e, UINT32 index, IUnknown *object, D2D1_PROPERTY_TYPE type)
{
	HRESULT hr = e->SetValue(index, type, (const BYTE *)&object, sizeof(object));
	CHECK(hr == S_OK, "property %u: hr %#lx", index, hr);
}

static void draw(ID2D1Effect *e, float x = 0, float y = 0)
{
	ID2D1Image *output;
	D2D1_POINT_2F offset = {x, y};

	e->GetOutput(&output);
	context->DrawImage(output, &offset, NULL, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
			   D2D1_COMPOSITE_MODE_SOURCE_OVER);
	output->Release();
}

static void show(ID2D1Effect *e, int line, float x = 0, float y = 0)
{
	begin(0, 0, 0, 0);
	draw(e, x, y);
	end(S_OK, line);
}
#define SHOW(e, ...) show(e, __LINE__, ##__VA_ARGS__)

static void check_bounds(ID2D1Effect *e, float left, float top, float right, float bottom, int line)
{
	D2D1_RECT_F r = {-1, -1, -1, -1};
	ID2D1Image *output;
	HRESULT hr;

	e->GetOutput(&output);
	hr = context->GetImageLocalBounds(output, &r);
	output->Release();
	CHECK(hr == S_OK, "line %d: hr %#lx", line, hr);
	CHECK(r.left == left && r.top == top && r.right == right && r.bottom == bottom,
	      "line %d: got %.2f %.2f %.2f %.2f, want %.2f %.2f %.2f %.2f",
	      line, r.left, r.top, r.right, r.bottom, left, top, right, bottom);
}
#define BOUNDS(e, l, t, r, b) check_bounds(e, l, t, r, b, __LINE__)

/* All effects of the system can be created, have a name and can be drawn. */
static void test_all(void)
{
	UINT32 returned = 0, registered = 0, i, j, drawn = 0;
	ID2D1Bitmap1 *input = pattern_bitmap(16, 16);
	CLSID ids[200];
	WCHAR name[100];
	HRESULT hr;

	hr = factory->GetRegisteredEffects(ids, ARRAYSIZE(ids), &returned, &registered);
	CHECK(hr == S_OK, "hr %#lx", hr);
	CHECK(returned == registered && returned >= 64, "%u of %u effects", returned, registered);
	for (i = 0; i < returned; i++) {
		ID2D1Effect *e = NULL;

		hr = context->CreateEffect(ids[i], &e);
		CHECK(hr == S_OK, "effect %u: hr %#lx", i, hr);
		if (hr != S_OK)
			continue;
		name[0] = 0;
		hr = e->GetValue(D2D1_PROPERTY_DISPLAYNAME, (BYTE *)name, sizeof(name));
		CHECK(hr == S_OK && name[0], "effect %u: hr %#lx", i, hr);
		for (j = 0; j < e->GetInputCount(); j++)
			e->SetInput(j, input);
		begin(0, 0, 0, 0);
		draw(e);
		hr = context->EndDraw();
		CHECK(hr == S_OK, "%ls: hr %#lx", name, hr);
		drawn += hr == S_OK;
		e->Release();
	}
	CHECK(drawn == registered, "%u of %u effects were drawn", drawn, registered);
	input->Release();
}

static void test_colours(void)
{
	const char *name = "colours";
	colour s = {0.8f, 0.4f, 0.2f, 0.6f}, c = premultiplied(s.r, s.g, s.b, s.a), want;
	ID2D1Bitmap1 *input = bitmap(16, 16, c);
	ID2D1Effect *e;
	float v;

	name = "invert";
	e = effect(CLSID_D2D1Invert, input);
	BOUNDS(e, 0, 0, 16, 16);
	SHOW(e);
	PIXEL(8, 8, premultiplied(1 - s.r, 1 - s.g, 1 - s.b, s.a));
	PIXEL(20, 8, none);
	e->Release();

	name = "luminance to alpha";
	e = effect(CLSID_D2D1LuminanceToAlpha, input);
	SHOW(e);
	want = none;
	want.a = 0.2125f * c.r + 0.7154f * c.g + 0.0721f * c.b;
	PIXEL(8, 8, want);
	e->Release();

	name = "opacity";
	e = effect(CLSID_D2D1Opacity, input);
	SHOW(e);
	PIXEL(8, 8, c);
	set(e, 0, 0.25f);
	SHOW(e);
	PIXEL(8, 8, times(c, 0.25f));
	e->Release();

	name = "tint";
	e = effect(CLSID_D2D1Tint, input);
	SHOW(e);
	PIXEL(8, 8, c);
	set(e, 0, D2D1::Vector4F(0.5f, 1.0f, 0.25f, 0.5f));
	SHOW(e);
	PIXEL(8, 8, premultiplied(s.r * 0.5f, s.g, s.b * 0.25f, s.a * 0.5f));
	e->Release();

	name = "exposure";
	e = effect(CLSID_D2D1Exposure, input);
	SHOW(e);
	PIXEL(8, 8, c);
	set(e, 0, -1.0f);
	SHOW(e);
	PIXEL(8, 8, premultiplied(s.r / 2, s.g / 2, s.b / 2, s.a));
	set(e, 0, 1.0f);
	SHOW(e);
	PIXEL(8, 8, premultiplied(s.r * 2, s.g * 2, s.b * 2, s.a));
	e->Release();

	name = "white level";
	e = effect(CLSID_D2D1WhiteLevelAdjustment, input);
	SHOW(e);
	PIXEL(8, 8, c);
	set(e, 0, 80.0f);
	set(e, 1, 160.0f);
	SHOW(e);
	PIXEL(8, 8, premultiplied(s.r / 2, s.g / 2, s.b / 2, s.a));
	e->Release();

	name = "contrast";
	e = effect(CLSID_D2D1Contrast, input);
	SHOW(e);
	PIXEL(8, 8, c);
	/* s-shaped: dark gets darker, bright gets brighter */
	set(e, 0, 1.0f);
	SHOW(e);
	CHECK(pixel(8, 8).r > c.r + 0.02f && pixel(8, 8).b < c.b - 0.02f, "got %f %f", pixel(8, 8).r, pixel(8, 8).b);
	set(e, 0, -1.0f);
	SHOW(e);
	CHECK(pixel(8, 8).r < c.r - 0.02f && pixel(8, 8).b > c.b + 0.02f, "got %f %f", pixel(8, 8).r, pixel(8, 8).b);
	CHECK(fabsf(pixel(8, 8).a - c.a) < 0.01f, "got %f", pixel(8, 8).a);
	e->Release();

	name = "sepia";
	e = effect(CLSID_D2D1Sepia, input);
	SHOW(e);
	want = pixel(8, 8);
	CHECK(want.r > want.g && want.g > want.b && fabsf(want.a - c.a) < 0.01f, "got %f %f %f %f",
	      want.r, want.g, want.b, want.a);
	e->Release();

	name = "temperature";
	e = effect(CLSID_D2D1TemperatureTint, input);
	SHOW(e);
	PIXEL(8, 8, c);
	set(e, 0, 1.0f);
	SHOW(e);
	CHECK(pixel(8, 8).r > c.r && pixel(8, 8).b < c.b, "got %f %f", pixel(8, 8).r, pixel(8, 8).b);
	e->Release();

	name = "highlights and shadows";
	e = effect(CLSID_D2D1HighlightsShadows, input);
	SHOW(e);
	PIXEL(8, 8, c);
	set(e, 1, 1.0f);
	SHOW(e);
	CHECK(pixel(8, 8).g > c.g, "got %f", pixel(8, 8).g);
	e->Release();

	name = "premultiply";
	e = effect(CLSID_D2D1Premultiply, input);
	SHOW(e);
	PIXEL(8, 8, premultiplied(c.r, c.g, c.b, c.a));
	e->Release();
	e = effect(CLSID_D2D1UnPremultiply, input);
	SHOW(e);
	want = s;
	PIXEL(8, 8, want);
	e->Release();

	name = "posterize";
	e = effect(CLSID_D2D1Posterize, input);
	set(e, 0, (UINT32)2);
	set(e, 1, (UINT32)3);
	set(e, 2, (UINT32)4);
	SHOW(e);
	PIXEL(8, 8, premultiplied(1, 0.5f, 0, s.a));
	e->Release();

	name = "chroma key";
	{
		const patch patches[] = {{0, 0, 8, 16, {0, 1, 0, 1}}, {8, 0, 16, 16, {0.1f, 0.9f, 0.05f, 1}},
					 {16, 0, 24, 16, {0.9f, 0.2f, 0.3f, 1}}};
		ID2D1Bitmap1 *b = bitmap(24, 16, patches, 3);

		e = effect(CLSID_D2D1ChromaKey, b);
		set(e, 0, D2D1::Vector3F(0, 1, 0));
		set(e, 1, 0.2f);
		SHOW(e);
		PIXEL(4, 8, none);
		PIXEL(12, 8, none);
		PIXEL(20, 8, patches[2].c);
		set(e, 2, TRUE);
		SHOW(e);
		PIXEL(4, 8, patches[0].c);
		PIXEL(12, 8, patches[1].c);
		PIXEL(20, 8, none);
		e->Release();
		b->Release();
	}

	name = "hue";
	e = effect(CLSID_D2D1RgbToHue, input);
	ID2D1Effect *back = effect(CLSID_D2D1HueToRgb);
	back->SetInputEffect(0, e);
	for (UINT32 hsl = 0; hsl < 2; hsl++) {
		set(e, 0, hsl);
		set(back, 0, hsl);
		SHOW(e);
		v = (s.g - s.b) / (s.r - s.b) / 6;
		if (hsl)
			PIXEL(8, 8, premultiplied(v, (s.r - s.b) / (1 - fabsf(s.r + s.b - 1)), (s.r + s.b) / 2, s.a));
		else
			PIXEL(8, 8, premultiplied(v, (s.r - s.b) / s.r, s.r, s.a));
		SHOW(back);
		PIXEL(8, 8, c, 4);
	}
	back->Release();
	e->Release();

	name = "tone map";
	e = effect(CLSID_D2D1HdrToneMap, input);
	SHOW(e);
	PIXEL(8, 8, c, 8);
	e->Release();

	name = "opacity metadata";
	e = effect(CLSID_D2D1OpacityMetadata, input);
	BOUNDS(e, 0, 0, 16, 16);
	SHOW(e);
	PIXEL(8, 8, c);
	e->Release();
	input->Release();
}

static void test_transfer(void)
{
	const char *name = "linear transfer";
	const float steps[] = {0, 0.5f, 1, 0.25f}, line[] = {1, 0, 0.5f};
	colour s = {0.8f, 0.4f, 0.2f, 0.6f}, c = premultiplied(s.r, s.g, s.b, s.a);
	ID2D1Bitmap1 *input = bitmap(16, 16, c);
	ID2D1Effect *e;

	e = effect(CLSID_D2D1LinearTransfer, input);
	BOUNDS(e, 0, 0, 16, 16);
	SHOW(e);
	PIXEL(8, 8, c);
	set(e, D2D1_LINEARTRANSFER_PROP_RED_SLOPE, 0.5f);
	set(e, D2D1_LINEARTRANSFER_PROP_RED_Y_INTERCEPT, 0.1f);
	set(e, D2D1_LINEARTRANSFER_PROP_GREEN_SLOPE, -1.0f);
	set(e, D2D1_LINEARTRANSFER_PROP_GREEN_Y_INTERCEPT, 1.0f);
	SHOW(e);
	PIXEL(8, 8, premultiplied(0.5f * s.r + 0.1f, 1 - s.g, s.b, s.a));
	/* the new alpha is for the channels that change */
	set(e, D2D1_LINEARTRANSFER_PROP_ALPHA_SLOPE, 0.5f);
	SHOW(e);
	PIXEL(8, 8, premultiplied(0.5f * s.r + 0.1f, 1 - s.g, s.b, s.a / 2));
	set(e, D2D1_LINEARTRANSFER_PROP_GREEN_DISABLE, TRUE);
	SHOW(e);
	colour want = premultiplied(0.5f * s.r + 0.1f, 0, s.b, s.a / 2);
	want.g = c.g;
	PIXEL(8, 8, want);
	e->Release();

	name = "gamma transfer";
	e = effect(CLSID_D2D1GammaTransfer, input);
	SHOW(e);
	PIXEL(8, 8, c);
	set(e, D2D1_GAMMATRANSFER_PROP_RED_EXPONENT, 2.0f);
	set(e, D2D1_GAMMATRANSFER_PROP_GREEN_EXPONENT, 0.5f);
	set(e, D2D1_GAMMATRANSFER_PROP_GREEN_AMPLITUDE, 0.5f);
	set(e, D2D1_GAMMATRANSFER_PROP_BLUE_OFFSET, 0.3f);
	SHOW(e);
	PIXEL(8, 8, premultiplied(s.r * s.r, 0.5f * sqrtf(s.g), s.b + 0.3f, s.a));
	e->Release();

	name = "discrete transfer";
	e = effect(CLSID_D2D1DiscreteTransfer, input);
	SHOW(e);
	/* the default table has the entries 0 and 1 */
	PIXEL(8, 8, premultiplied(1, 0, 0, 1));
	set_blob(e, D2D1_DISCRETETRANSFER_PROP_RED_TABLE, steps, 4);
	set_blob(e, D2D1_DISCRETETRANSFER_PROP_GREEN_TABLE, steps, 4);
	set_blob(e, D2D1_DISCRETETRANSFER_PROP_BLUE_TABLE, steps, 4);
	set(e, D2D1_DISCRETETRANSFER_PROP_ALPHA_DISABLE, TRUE);
	SHOW(e);
	PIXEL(8, 8, premultiplied(0.25f, 0.5f, 0, s.a));
	e->Release();

	name = "table transfer";
	e = effect(CLSID_D2D1TableTransfer, input);
	SHOW(e);
	PIXEL(8, 8, c);
	set_blob(e, D2D1_TABLETRANSFER_PROP_RED_TABLE, line, 3);
	set_blob(e, D2D1_TABLETRANSFER_PROP_GREEN_TABLE, line, 3);
	set_blob(e, D2D1_TABLETRANSFER_PROP_BLUE_TABLE, line, 3);
	SHOW(e);
	PIXEL(8, 8, premultiplied(0.5f * (2 * s.r - 1), 1 - 2 * s.g, 1 - 2 * s.b, s.a));
	e->Release();
	input->Release();
}

static void test_pairs(void)
{
	const char *name = "alpha mask";
	colour s = premultiplied(0.8f, 0.4f, 0.2f, 0.75f), m = premultiplied(0.1f, 0.9f, 0.3f, 0.5f);
	ID2D1Bitmap1 *first = bitmap(24, 16, s), *second = bitmap(16, 24, m);
	ID2D1Effect *e;

	e = effect(CLSID_D2D1AlphaMask, first, second);
	BOUNDS(e, 0, 0, 16, 16);
	SHOW(e);
	PIXEL(8, 8, times(s, m.a));
	PIXEL(20, 8, none);
	PIXEL(8, 20, none);
	e->Release();

	name = "cross fade";
	e = effect(CLSID_D2D1CrossFade, first, second);
	BOUNDS(e, 0, 0, 24, 24);
	set(e, 0, 0.25f);
	SHOW(e);
	PIXEL(8, 8, plus(times(s, 0.25f), times(m, 0.75f)));
	PIXEL(20, 8, times(s, 0.25f));
	PIXEL(8, 20, times(m, 0.75f));
	e->Release();

	name = "YCbCr";
	{
		/* full range, BT.601; the colour has half of the resolution */
		float y = 0.299f * 0.8f + 0.587f * 0.4f + 0.114f * 0.2f;
		colour luma = {y, 0, 0, 1};
		colour chroma = {(0.2f - y) / 1.772f + 128 / 255.0f, (0.8f - y) / 1.402f + 128 / 255.0f, 0, 1};
		ID2D1Bitmap1 *b1 = bitmap(16, 16, luma), *b2 = bitmap(8, 8, chroma);

		e = effect(CLSID_D2D1YCbCr, b1, b2);
		BOUNDS(e, 0, 0, 16, 16);
		SHOW(e);
		PIXEL(1, 1, premultiplied(0.8f, 0.4f, 0.2f, 1), 4);
		PIXEL(14, 14, premultiplied(0.8f, 0.4f, 0.2f, 1), 4);
		PIXEL(16, 14, none);
		e->Release();
		b1->Release();
		b2->Release();
	}

	name = "displacement";
	{
		/* 48 is 3/16 more than the middle */
		colour shift = {1, 0.5f + 3 / 16.0f, 0, 0.5f - 2 / 16.0f};
		ID2D1Bitmap1 *b1 = pattern_bitmap(16, 16), *b2;
		UINT32 data[32 * 32];

		for (int i = 0; i < 32 * 32; i++)
			data[i] = to_bgra(shift);
		b2 = bitmap(32, 32, data);
		e = effect(CLSID_D2D1DisplacementMap, b1, b2);
		set(e, D2D1_DISPLACEMENTMAP_PROP_SCALE, 16.0f);
		set(e, D2D1_DISPLACEMENTMAP_PROP_X_CHANNEL_SELECT, (UINT32)D2D1_CHANNEL_SELECTOR_G);
		set(e, D2D1_DISPLACEMENTMAP_PROP_Y_CHANNEL_SELECT, (UINT32)D2D1_CHANNEL_SELECTOR_A);
		BOUNDS(e, -8, -8, 24, 24);
		SHOW(e);
		PIXEL(4, 8, pattern(7, 6), 6);
		PIXEL(10, 13, pattern(13, 11), 6);
		PIXEL(14, 8, none);
		e->Release();
		b1->Release();
		b2->Release();
	}
	first->Release();
	second->Release();
}

static int wrap(int x, int n) { return ((x % n) + n) % n; }

static int extended(int x, int n, int mode)
{
	if (mode == D2D1_BORDER_EDGE_MODE_CLAMP)
		return max(0, min(x, n - 1));
	if (mode == D2D1_BORDER_EDGE_MODE_WRAP)
		return wrap(x, n);
	x = wrap(x, 2 * n);
	return x < n ? x : 2 * n - 1 - x;
}

static void test_borders(void)
{
	const char *name = "border";
	ID2D1Bitmap1 *input = pattern_bitmap(16, 12);
	ID2D1Effect *e;
	int bad;

	for (UINT32 mode = 0; mode < 3; mode++) {
		e = effect(CLSID_D2D1Border, input);
		set(e, D2D1_BORDER_PROP_EDGE_MODE_X, mode);
		set(e, D2D1_BORDER_PROP_EDGE_MODE_Y, (mode + 1) % 3);
		SHOW(e, 20, 24);
		bad = 0;
		for (int y = 0; y < SIZE; y++)
			for (int x = 0; x < SIZE; x++)
				bad += !same(pixel(x, y), pattern(extended(x - 20, 16, mode),
								  extended(y - 24, 12, (mode + 1) % 3)));
		CHECK(!bad, "mode %u: %d wrong pixels", mode, bad);
		e->Release();
	}

	name = "tile";
	e = effect(CLSID_D2D1Tile, input);
	set(e, D2D1_TILE_PROP_RECT, D2D1::Vector4F(2, 3, 9, 8));
	SHOW(e, 20, 24);
	bad = 0;
	for (int y = 0; y < SIZE; y++)
		for (int x = 0; x < SIZE; x++)
			bad += !same(pixel(x, y), pattern(2 + wrap(x - 22, 7), 3 + wrap(y - 27, 5)));
	CHECK(!bad, "%d wrong pixels", bad);
	/* a tile that is only partly in the image */
	set(e, D2D1_TILE_PROP_RECT, D2D1::Vector4F(8, 4, 20, 10));
	SHOW(e);
	PIXEL(9, 5, pattern(9, 5));
	PIXEL(18, 5, none);
	PIXEL(21, 11, pattern(9, 5));
	PIXEL(30, 11, none);
	e->Release();

	name = "atlas";
	e = effect(CLSID_D2D1Atlas, input);
	BOUNDS(e, 0, 0, 16, 12);
	set(e, 0, D2D1::Vector4F(3, 2, 10, 8));
	BOUNDS(e, 0, 0, 7, 6);
	SHOW(e, 5, 5);
	PIXEL(5, 5, pattern(3, 2));
	PIXEL(11, 10, pattern(9, 7));
	PIXEL(12, 10, none);
	PIXEL(4, 5, none);
	e->Release();
	input->Release();
}

static void test_kernels(void)
{
	const char *name = "morphology";
	const colour white = {1, 1, 1, 1}, grey = {0.25f, 0.5f, 0.75f, 1};
	const patch patches[] = {{0, 0, 32, 32, grey}, {16, 16, 17, 17, white}};
	ID2D1Bitmap1 *input = bitmap(32, 32, patches, 2);
	ID2D1Effect *e;

	/* The sizes are the ones of the kernel; 4 pixels are two on the left and one on the right. */
	e = effect(CLSID_D2D1Morphology, input);
	BOUNDS(e, 0, 0, 32, 32);
	set(e, D2D1_MORPHOLOGY_PROP_MODE, (UINT32)D2D1_MORPHOLOGY_MODE_DILATE);
	set(e, D2D1_MORPHOLOGY_PROP_WIDTH, (UINT32)4);
	set(e, D2D1_MORPHOLOGY_PROP_HEIGHT, (UINT32)3);
	BOUNDS(e, -1, -1, 34, 33);
	SHOW(e, 8, 8);
	PIXEL(8 + 14, 24, grey);
	PIXEL(8 + 15, 24, white);
	PIXEL(8 + 18, 24, white);
	PIXEL(8 + 19, 24, grey);
	PIXEL(24, 8 + 15, white);
	PIXEL(24, 8 + 17, white);
	PIXEL(24, 8 + 14, grey);
	PIXEL(24, 8 + 18, grey);
	PIXEL(7, 24, grey);
	set(e, D2D1_MORPHOLOGY_PROP_MODE, (UINT32)D2D1_MORPHOLOGY_MODE_ERODE);
	BOUNDS(e, 2, 1, 31, 31);
	SHOW(e, 8, 8);
	PIXEL(24, 24, grey);
	PIXEL(9, 24, none);
	PIXEL(10, 24, grey);
	PIXEL(38, 24, grey);
	PIXEL(39, 24, none);
	e->Release();

	name = "convolution";
	{
		/* as in SVG, the kernel is turned by 180 degrees: a dot becomes a picture of the kernel */
		const float kernel[6] = {0.125f, 0.25f, 0.375f, 0.5f, 0.625f, 0.75f};
		const patch dot = {8, 8, 9, 9, {1, 1, 1, 1}};
		ID2D1Bitmap1 *b = bitmap(16, 16, &dot, 1);

		e = effect(CLSID_D2D1ConvolveMatrix, b);
		SHOW(e);
		PIXEL(8, 8, white);
		PIXEL(7, 8, none);
		set(e, D2D1_CONVOLVEMATRIX_PROP_KERNEL_SIZE_X, (UINT32)3);
		set(e, D2D1_CONVOLVEMATRIX_PROP_KERNEL_SIZE_Y, (UINT32)2);
		set_blob(e, D2D1_CONVOLVEMATRIX_PROP_KERNEL_MATRIX, kernel, 6);
		set(e, D2D1_CONVOLVEMATRIX_PROP_KERNEL_OFFSET, D2D1::Vector2F(0, 0.5f));
		SHOW(e);
		for (int i = 0; i < 6; i++)
			PIXEL(7 + i % 3, 7 + i / 3, times(white, kernel[i]));
		PIXEL(8, 6, none);
		PIXEL(8, 9, none);
		PIXEL(10, 8, none);
		set(e, D2D1_CONVOLVEMATRIX_PROP_DIVISOR, 2.0f);
		set(e, D2D1_CONVOLVEMATRIX_PROP_PRESERVE_ALPHA, TRUE);
		SHOW(e);
		CHECK(fabsf(pixel(8, 8).r - 0.3125f) < 0.01f && fabsf(pixel(8, 8).a - 1) < 0.01f, "got %f %f",
		      pixel(8, 8).r, pixel(8, 8).a);
		CHECK(fabsf(pixel(9, 8).r - 0.375f) < 0.01f && pixel(9, 8).a == 0, "got %f %f",
		      pixel(9, 8).r, pixel(9, 8).a);
		e->Release();
		b->Release();
	}

	name = "flat images";
	e = effect(CLSID_D2D1Sharpen, input);
	set(e, 0, 5.0f);
	SHOW(e);
	PIXEL(4, 4, grey);
	PIXEL(0, 0, grey);
	PIXEL(16, 16, white);
	CHECK(pixel(15, 16).r < grey.r - 0.05f, "got %f", pixel(15, 16).r);
	e->Release();

	e = effect(CLSID_D2D1EdgeDetection, input);
	SHOW(e);
	PIXEL(4, 4, premultiplied(0, 0, 0, 1));
	PIXEL(31, 31, premultiplied(0, 0, 0, 1));
	CHECK(pixel(15, 16).r > 0.1f && pixel(15, 16).a == 1, "got %f", pixel(15, 16).r);
	e->Release();

	e = effect(CLSID_D2D1Emboss, input);
	SHOW(e);
	colour c = pixel(4, 4);
	CHECK(c.r == c.g && c.g == c.b && c.r > 0.5f && c.a == 1, "got %f %f %f %f", c.r, c.g, c.b, c.a);
	PIXEL(28, 28, c);
	PIXEL(16, 16, c, 80);
	CHECK(!same(pixel(16, 15), pixel(16, 17)), "no light from above or below");
	e->Release();

	e = effect(CLSID_D2D1Vignette, input);
	set(e, 0, D2D1::Vector4F(1, 0, 0, 1));
	set(e, 1, 0.5f);
	SHOW(e);
	PIXEL(12, 12, grey);
	CHECK(pixel(0, 0).r > 0.8f && pixel(0, 0).g < 0.1f, "got %f %f", pixel(0, 0).r, pixel(0, 0).g);
	CHECK(pixel(12, 0).r > pixel(12, 4).r && pixel(12, 4).r > pixel(12, 9).r - 0.01f, "got %f %f %f",
	      pixel(12, 0).r, pixel(12, 4).r, pixel(12, 9).r);
	e->Release();
	input->Release();
}

/* The noise of the SVG specification */
static int lattice[514];
static double gradients[4][514][2];

static void init_noise(int seed)
{
	int i, j, k, n;
	auto next = [&seed]() {
		seed = (int)((INT64)seed * 16807 % 2147483647);
		return seed;
	};

	if (seed <= 0)
		seed = -(seed % 2147483646) + 1;
	for (k = 0; k < 4; k++) {
		for (i = 0; i < 256; i++) {
			double x, y, length;

			x = (next() % 512 - 256) / 256.0;
			y = (next() % 512 - 256) / 256.0;
			length = sqrt(x * x + y * y);
			gradients[k][i][0] = x / length;
			gradients[k][i][1] = y / length;
			lattice[i] = i;
		}
	}
	for (i = 255; i; i--) {
		n = lattice[i];
		j = next() % 256;
		lattice[i] = lattice[j];
		lattice[j] = n;
	}
	for (i = 256; i < 514; i++) {
		lattice[i] = lattice[i % 256];
		for (k = 0; k < 4; k++)
			memcpy(gradients[k][i], gradients[k][i % 256], sizeof(gradients[k][i]));
	}
}

static double noise(int channel, double x, double y)
{
	int x0 = (int)floor(x), y0 = (int)floor(y);
	double fx = x - x0, fy = y - y0, sx = fx * fx * (3 - 2 * fx), sy = fy * fy * (3 - 2 * fy);
	auto corner = [&](int dx, int dy) {
		const double *g = gradients[channel][lattice[lattice[(x0 + dx) & 255] + ((y0 + dy) & 255)]];
		return (fx - dx) * g[0] + (fy - dy) * g[1];
	};
	double top = corner(0, 0) + sx * (corner(1, 0) - corner(0, 0));
	double bottom = corner(0, 1) + sx * (corner(1, 1) - corner(0, 1));

	return top + sy * (bottom - top);
}

static void test_turbulence(void)
{
	const char *name = "turbulence";
	ID2D1Effect *e = effect(CLSID_D2D1Turbulence);
	int bad;

	set(e, D2D1_TURBULENCE_PROP_OFFSET, D2D1::Vector2F(4, 8));
	set(e, D2D1_TURBULENCE_PROP_SIZE, D2D1::Vector2F(40, 32));
	set(e, D2D1_TURBULENCE_PROP_BASE_FREQUENCY, D2D1::Vector2F(0.05f, 0.09f));
	BOUNDS(e, 4, 8, 44, 40);
	for (int i = 0; i < 4; i++) {
		int octaves = i + 1, seed = i * 77;

		set(e, D2D1_TURBULENCE_PROP_NUM_OCTAVES, (UINT32)octaves);
		set(e, D2D1_TURBULENCE_PROP_SEED, (UINT32)seed);
		set(e, D2D1_TURBULENCE_PROP_NOISE, (UINT32)(i & 1));
		init_noise(seed);
		SHOW(e);
		bad = 0;
		for (int y = 8; y < 40; y++) {
			for (int x = 4; x < 44; x++) {
				double v[4] = {0};

				for (int k = 0; k < 4; k++) {
					for (int o = 0; o < octaves; o++) {
						double n = noise(k, x * 0.05 * (1 << o), y * 0.09 * (1 << o)) / (1 << o);
						v[k] += i & 1 ? fabs(n) : n;
					}
					if (!(i & 1))
						v[k] = (v[k] + 1) / 2;
				}
				bad += !same(pixel(x, y), premultiplied(v[0], v[1], v[2], v[3]), 4);
			}
		}
		CHECK(!bad, "%d octaves: %d wrong pixels", octaves, bad);
		PIXEL(3, 20, none);
		PIXEL(44, 20, none);
	}

	/* The left and right edges fit together if the noise can be tiled. */
	set(e, D2D1_TURBULENCE_PROP_OFFSET, D2D1::Vector2F(0, 0));
	set(e, D2D1_TURBULENCE_PROP_STITCHABLE, TRUE);
	SHOW(e);
	bad = 0;
	for (int y = 0; y < 32; y++)
		bad += !same(pixel(0, y), pixel(39, y), 60);
	CHECK(bad < 4, "%d rows don't fit", bad);
	e->Release();
}

static void test_lights(void)
{
	const char *name = "distant light";
	/* a flat surface, and a slope */
	UINT32 data[32 * 32];
	ID2D1Bitmap1 *input;
	ID2D1Effect *e;
	float v, el = (float)M_PI / 6, x, y, z, length;

	for (int y = 0; y < 32; y++)
		for (int x = 0; x < 32; x++)
			data[y * 32 + x] = (x < 16 ? 0x80 : 0x80 - (x - 16) * 4) << 24;
	input = bitmap(32, 32, data);

	e = effect(CLSID_D2D1DistantDiffuse, input);
	BOUNDS(e, 0, 0, 32, 32);
	set(e, D2D1_DISTANTDIFFUSE_PROP_ELEVATION, 30.0f);
	set(e, D2D1_DISTANTDIFFUSE_PROP_COLOR, D2D1::Vector3F(1, 0.5f, 0.25f));
	SHOW(e);
	v = sinf(el);
	PIXEL(8, 16, premultiplied(v, v * 0.5f, v * 0.25f, 1));
	/* The slope looks to the light at the right. As in SVG, the normals are the ones of slopes that are
	 * twice as steep. */
	v = 2 * 4 / 255.0f * 20;
	set(e, D2D1_DISTANTDIFFUSE_PROP_SURFACE_SCALE, 20.0f);
	length = sqrtf(v * v + 1);
	v = (v * cosf(el) + sinf(el)) / length;
	SHOW(e);
	PIXEL(24, 16, premultiplied(v, v * 0.5f, v * 0.25f, 1));
	e->Release();

	name = "distant specular light";
	e = effect(CLSID_D2D1DistantSpecular, input);
	set(e, D2D1_DISTANTSPECULAR_PROP_ELEVATION, 60.0f);
	set(e, D2D1_DISTANTSPECULAR_PROP_SPECULAR_EXPONENT, 8.0f);
	SHOW(e);
	v = powf(cosf((float)M_PI / 12), 8);
	PIXEL(8, 16, premultiplied(1, 1, 1, v));
	e->Release();

	name = "point light";
	e = effect(CLSID_D2D1PointDiffuse, input);
	set(e, D2D1_POINTDIFFUSE_PROP_LIGHT_POSITION, D2D1::Vector3F(4, 4, 10));
	SHOW(e);
	for (int i = 0; i < 12; i += 5) {
		x = 4 - (i + 0.5f);
		y = 4 - (10 + 0.5f);
		z = 10 - 0.5f;
		v = z / sqrtf(x * x + y * y + z * z);
		PIXEL(i, 10, premultiplied(v, v, v, 1), 12);
	}
	e->Release();

	name = "spot light";
	e = effect(CLSID_D2D1SpotDiffuse, input);
	set(e, D2D1_SPOTDIFFUSE_PROP_LIGHT_POSITION, D2D1::Vector3F(8, 8, 10));
	set(e, D2D1_SPOTDIFFUSE_PROP_POINTS_AT, D2D1::Vector3F(8, 8, 0));
	set(e, D2D1_SPOTDIFFUSE_PROP_LIMITING_CONE_ANGLE, 30.0f);
	SHOW(e);
	PIXEL(8, 8, premultiplied(1, 1, 1, 1), 6);
	CHECK(pixel(10, 8).r > 0.5f && pixel(10, 8).r < pixel(8, 8).r, "got %f %f", pixel(10, 8).r, pixel(8, 8).r);
	PIXEL(15, 8, premultiplied(0, 0, 0, 1), 6);
	e->Release();

	name = "specular spot light";
	e = effect(CLSID_D2D1SpotSpecular, input);
	set(e, D2D1_SPOTSPECULAR_PROP_LIGHT_POSITION, D2D1::Vector3F(8, 8, 10));
	set(e, D2D1_SPOTSPECULAR_PROP_POINTS_AT, D2D1::Vector3F(8, 8, 0));
	set(e, D2D1_SPOTSPECULAR_PROP_LIMITING_CONE_ANGLE, 30.0f);
	SHOW(e);
	PIXEL(8, 8, premultiplied(1, 1, 1, 1), 6);
	PIXEL(15, 8, none, 6);
	e->Release();
	input->Release();
}

static D2D1_MATRIX_4X4_F translation(float x, float y, float z)
{
	D2D1_MATRIX_4X4_F m = {{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1}}};
	return m;
}

static void test_transforms(void)
{
	const char *name = "3D transform";
	ID2D1Bitmap1 *input = pattern_bitmap(16, 16);
	ID2D1Effect *e;
	D2D1_RECT_F r;
	ID2D1Image *output;

	e = effect(CLSID_D2D13DTransform, input);
	SHOW(e);
	PIXEL(5, 9, pattern(5, 9));
	set(e, 2, translation(7, 11, 3));
	BOUNDS(e, 7, 11, 23, 27);
	SHOW(e);
	PIXEL(7, 11, pattern(0, 0));
	PIXEL(22, 20, pattern(15, 9));
	/* a rotation by 90 degrees around the z axis */
	D2D1_MATRIX_4X4_F turned = translation(20, 0, 0);
	turned._11 = turned._22 = 0;
	turned._12 = 1;
	turned._21 = -1;
	set(e, 0, (UINT32)0);
	set(e, 2, turned);
	SHOW(e);
	PIXEL(19 - 3, 5, pattern(5, 3));
	e->Release();

	name = "straighten";
	e = effect(CLSID_D2D1Straighten, input);
	BOUNDS(e, 0, 0, 16, 16);
	SHOW(e);
	PIXEL(5, 9, pattern(5, 9));
	set(e, 0, 20.0f);
	set(e, 1, TRUE);
	BOUNDS(e, 0, 0, 16, 16);
	SHOW(e);
	/* no empty corners */
	CHECK(pixel(0, 0).a > 0.99f && pixel(15, 0).a > 0.99f && pixel(0, 15).a > 0.99f && pixel(15, 15).a > 0.99f,
	      "got %f %f %f %f", pixel(0, 0).a, pixel(15, 0).a, pixel(0, 15).a, pixel(15, 15).a);
	/* against the clock: what was at the right edge is higher now */
	CHECK(pixel(15, 8).g > pixel(8, 8).g && pixel(0, 8).g < pixel(8, 8).g, "got %f %f %f",
	      pixel(0, 8).g, pixel(8, 8).g, pixel(15, 8).g);
	set(e, 1, FALSE);
	e->GetOutput(&output);
	context->GetImageLocalBounds(output, &r);
	output->Release();
	CHECK(r.right - r.left >= 20 && r.right - r.left <= 23, "got %f %f", r.left, r.right);
	SHOW(e, 8, 8);
	PIXEL((int)r.left + 9, (int)r.top + 9, none);
	e->Release();

	name = "DPI compensation";
	{
		ID2D1Bitmap1 *b = pattern_bitmap(16, 16, 192);

		/* The effect undoes nothing if the input has the resolution of the context. */
		e = effect(CLSID_D2D1DpiCompensation, input);
		BOUNDS(e, 0, 0, 16, 16);
		SHOW(e);
		PIXEL(5, 9, pattern(5, 9));
		e->Release();
		e = effect(CLSID_D2D1DpiCompensation, b);
		set(e, 2, D2D1::Vector2F(192, 192));
		BOUNDS(e, 0, 0, 8, 8);
		e->Release();
		b->Release();
	}
	input->Release();
}

static void test_bitmap_source(void)
{
	const char *name = "bitmap source";
	UINT32 data[12 * 16];
	IWICImagingFactory *wic;
	IWICBitmap *source, *other;
	ID2D1Effect *e;
	HRESULT hr;

	hr = CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, (void **)&wic);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr != S_OK)
		return;
	for (int y = 0; y < 12; y++)
		for (int x = 0; x < 16; x++)
			data[y * 16 + x] = to_bgra(pattern(x, y));
	hr = wic->CreateBitmapFromMemory(16, 12, GUID_WICPixelFormat32bppPBGRA, 64, sizeof(data), (BYTE *)data, &source);
	CHECK(hr == S_OK, "hr %#lx", hr);
	source->SetResolution(96, 96);

	e = effect(CLSID_D2D1BitmapSource);
	BOUNDS(e, 0, 0, 0, 0);
	SHOW(e);
	PIXEL(0, 0, none);
	set_object(e, 0, source, D2D1_PROPERTY_TYPE_IUNKNOWN);
	BOUNDS(e, 0, 0, 16, 12);
	for (UINT32 orientation = 1; orientation <= 8; orientation++) {
		bool turned = orientation >= 5;
		int bad = 0;

		set(e, 5, orientation);
		BOUNDS(e, 0, 0, turned ? 12 : 16, turned ? 16 : 12);
		SHOW(e);
		for (int y = 0; y < 12; y++) {
			for (int x = 0; x < 16; x++) {
				int tx = x, ty = y;

				switch (orientation) {
				case 2: tx = 15 - x; break;
				case 3: tx = 15 - x; ty = 11 - y; break;
				case 4: ty = 11 - y; break;
				/* turned to the left, then the other way round */
				case 5: tx = 11 - y; ty = 15 - x; break;
				case 6: tx = 11 - y; ty = x; break;
				case 7: tx = y; ty = x; break;
				case 8: tx = y; ty = 15 - x; break;
				}
				bad += !same(pixel(tx, ty), pattern(x, y));
			}
		}
		CHECK(!bad, "orientation %u: %d wrong pixels", orientation, bad);
	}
	set(e, 5, (UINT32)1);
	set(e, 1, D2D1::Vector2F(2, 3));
	BOUNDS(e, 0, 0, 32, 36);
	SHOW(e);
	PIXEL(0, 1, pattern(0, 0));
	PIXEL(31, 34, pattern(15, 11));

	/* straight colours in the bitmap */
	colour s = {0.8f, 0.4f, 0.2f, 0.5f};
	for (int i = 0; i < 4; i++)
		data[i] = to_bgra(s);
	hr = wic->CreateBitmapFromMemory(2, 2, GUID_WICPixelFormat32bppBGRA, 8, 16, (BYTE *)data, &other);
	CHECK(hr == S_OK, "hr %#lx", hr);
	set_object(e, 0, other, D2D1_PROPERTY_TYPE_IUNKNOWN);
	BOUNDS(e, 0, 0, 4, 6);
	SHOW(e);
	PIXEL(2, 3, premultiplied(s.r, s.g, s.b, s.a));
	e->Release();
	other->Release();
	source->Release();
	wic->Release();
}

static void test_histogram(void)
{
	const patch patches[] = {{0, 0, 16, 8, {0.1f, 0.6f, 0, 1}}, {0, 8, 16, 12, {0.9f, 0.6f, 0, 1}},
				 {0, 12, 16, 16, {0.35f * 0.5f, 0.3f, 0, 0.5f}}};
	ID2D1Bitmap1 *input = bitmap(16, 16, patches, 3);
	ID2D1Effect *e = effect(CLSID_D2D1Histogram, input);
	const char *name = "histogram";
	float bins[4];
	HRESULT hr;

	set(e, D2D1_HISTOGRAM_PROP_NUM_BINS, (UINT32)4);
	SHOW(e);
	PIXEL(4, 4, patches[0].c);
	CHECK(e->GetValueSize(D2D1_HISTOGRAM_PROP_HISTOGRAM_OUTPUT) == sizeof(bins), "size %u",
	      e->GetValueSize(D2D1_HISTOGRAM_PROP_HISTOGRAM_OUTPUT));
	memset(bins, 0xcc, sizeof(bins));
	hr = e->GetValue(D2D1_HISTOGRAM_PROP_HISTOGRAM_OUTPUT, (BYTE *)bins, sizeof(bins));
	CHECK(hr == S_OK, "hr %#lx", hr);
	CHECK(bins[0] == 0.5f && bins[1] == 0.25f && bins[2] == 0 && bins[3] == 0.25f, "got %f %f %f %f",
	      bins[0], bins[1], bins[2], bins[3]);
	set(e, D2D1_HISTOGRAM_PROP_CHANNEL_SELECT, (UINT32)D2D1_CHANNEL_SELECTOR_G);
	SHOW(e);
	hr = e->GetValue(D2D1_HISTOGRAM_PROP_HISTOGRAM_OUTPUT, (BYTE *)bins, sizeof(bins));
	CHECK(hr == S_OK, "hr %#lx", hr);
	CHECK(bins[2] == 1, "got %f %f %f %f", bins[0], bins[1], bins[2], bins[3]);
	e->Release();
	input->Release();
}

static float srgb_to_linear(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }

static void test_colour_spaces(void)
{
	const char *name = "colour management";
	colour s = {0.8f, 0.4f, 0.2f, 0.6f}, c = premultiplied(s.r, s.g, s.b, s.a);
	ID2D1ColorContext *srgb = NULL, *scrgb = NULL;
	ID2D1Bitmap1 *input = bitmap(16, 16, c);
	ID2D1Effect *e;
	HRESULT hr;

	hr = context->CreateColorContext(D2D1_COLOR_SPACE_SRGB, NULL, 0, &srgb);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = context->CreateColorContext(D2D1_COLOR_SPACE_SCRGB, NULL, 0, &scrgb);
	CHECK(hr == S_OK, "hr %#lx", hr);
	CHECK(srgb->GetColorSpace() == D2D1_COLOR_SPACE_SRGB, "got %d", srgb->GetColorSpace());
	CHECK(scrgb->GetColorSpace() == D2D1_COLOR_SPACE_SCRGB, "got %d", scrgb->GetColorSpace());

	/* bitmaps keep the context that they are created with */
	{
		D2D1_BITMAP_PROPERTIES1 properties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
				D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96, scrgb);
		ID2D1ColorContext *own = scrgb;
		ID2D1Bitmap1 *b = NULL;

		input->GetColorContext(&own);
		CHECK(!own, "got %p", own);
		hr = context->CreateBitmap(D2D1::SizeU(4, 4), NULL, 0, &properties, &b);
		CHECK(hr == S_OK, "hr %#lx", hr);
		b->GetColorContext(&own);
		CHECK(own == scrgb, "got %p, want %p", own, scrgb);
		if (own)
			own->Release();
		b->Release();
	}

	e = effect(CLSID_D2D1ColorManagement, input);
	SHOW(e);
	PIXEL(8, 8, c);
	set_object(e, 0, srgb, D2D1_PROPERTY_TYPE_COLOR_CONTEXT);
	set_object(e, 2, scrgb, D2D1_PROPERTY_TYPE_COLOR_CONTEXT);
	BOUNDS(e, 0, 0, 16, 16);
	SHOW(e);
	PIXEL(8, 8, premultiplied(srgb_to_linear(s.r), srgb_to_linear(s.g), srgb_to_linear(s.b), s.a));
	set_object(e, 0, scrgb, D2D1_PROPERTY_TYPE_COLOR_CONTEXT);
	set_object(e, 2, srgb, D2D1_PROPERTY_TYPE_COLOR_CONTEXT);
	SHOW(e);
	{
		auto from_linear = [](float v) { return 1.055f * powf(v, 1 / 2.4f) - 0.055f; };
		PIXEL(8, 8, premultiplied(from_linear(s.r), from_linear(s.g), from_linear(s.b), s.a));
	}

	/* The profile of sRGB is one with a table or with a function, and gives about the same colours. */
	UINT32 size = srgb->GetProfileSize();
	CHECK(size > 128, "got %u", size);
	if (size > 128) {
		BYTE *profile = (BYTE *)malloc(size);
		ID2D1ColorContext *custom = NULL;

		hr = srgb->GetProfile(profile, size);
		CHECK(hr == S_OK, "hr %#lx", hr);
		CHECK(!memcmp(profile + 36, "acsp", 4), "not a profile");
		/* not the same bytes, so that it isn't found to be sRGB */
		profile[64 + 3] ^= 1;
		hr = context->CreateColorContext(D2D1_COLOR_SPACE_CUSTOM, profile, size, &custom);
		CHECK(hr == S_OK, "hr %#lx", hr);
		if (hr == S_OK) {
			set_object(e, 0, custom, D2D1_PROPERTY_TYPE_COLOR_CONTEXT);
			set_object(e, 2, scrgb, D2D1_PROPERTY_TYPE_COLOR_CONTEXT);
			SHOW(e);
			PIXEL(8, 8, premultiplied(srgb_to_linear(s.r), srgb_to_linear(s.g), srgb_to_linear(s.b), s.a), 4);
			set_object(e, 0, scrgb, D2D1_PROPERTY_TYPE_COLOR_CONTEXT);
			set_object(e, 2, custom, D2D1_PROPERTY_TYPE_COLOR_CONTEXT);
			SHOW(e);
			auto from_linear = [](float v) { return 1.055f * powf(v, 1 / 2.4f) - 0.055f; };
			PIXEL(8, 8, premultiplied(from_linear(s.r), from_linear(s.g), from_linear(s.b), s.a), 4);
			custom->Release();
		}
		free(profile);
	}

	/* Also scRGB has one: the same primaries, but linear. */
	size = scrgb->GetProfileSize();
	CHECK(size > 128, "got %u", size);
	if (size > 128) {
		BYTE *profile = (BYTE *)malloc(size);
		ID2D1ColorContext *custom = NULL;

		hr = scrgb->GetProfile(profile, size - 1);
		CHECK(FAILED(hr), "hr %#lx", hr);
		hr = scrgb->GetProfile(profile, size);
		CHECK(hr == S_OK, "hr %#lx", hr);
		CHECK(!memcmp(profile + 36, "acsp", 4), "not a profile");
		hr = context->CreateColorContext(D2D1_COLOR_SPACE_CUSTOM, profile, size, &custom);
		CHECK(hr == S_OK, "hr %#lx", hr);
		if (hr == S_OK) {
			CHECK(custom->GetColorSpace() == D2D1_COLOR_SPACE_CUSTOM, "got %d", custom->GetColorSpace());
			set_object(e, 0, srgb, D2D1_PROPERTY_TYPE_COLOR_CONTEXT);
			set_object(e, 2, custom, D2D1_PROPERTY_TYPE_COLOR_CONTEXT);
			SHOW(e);
			PIXEL(8, 8, premultiplied(srgb_to_linear(s.r), srgb_to_linear(s.g), srgb_to_linear(s.b), s.a));
			custom->Release();
		}
		free(profile);
	}
	e->Release();
	srgb->Release();
	scrgb->Release();

	name = "lookup table";
	IUnknown *context2;
	hr = context->QueryInterface(IID_ID2D1DeviceContext2, (void **)&context2);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr == S_OK) {
		/* the inverse of red, green stays, blue is the double of red */
		const UINT32 extents[3] = {2, 3, 5}, strides[2] = {2 * 16, 6 * 16};
		IUnknown *table = NULL;
		float data[5][3][2][4];

		for (int r = 0; r < 5; r++)
			for (int g = 0; g < 3; g++)
				for (int b = 0; b < 2; b++) {
					data[r][g][b][0] = 1 - r / 4.0f;
					data[r][g][b][1] = g / 2.0f;
					data[r][g][b][2] = 0.5f * b + 0.5f * r / 4;
					data[r][g][b][3] = 1;
				}
		hr = create_lookup_table(context2, extents, data, sizeof(data), strides, &table);
		CHECK(hr == S_OK, "hr %#lx", hr);
		e = effect(CLSID_D2D1LookupTable3D, input);
		SHOW(e);
		PIXEL(8, 8, c);
		if (hr == S_OK) {
			set_object(e, 0, table, D2D1_PROPERTY_TYPE_IUNKNOWN);
			SHOW(e);
			PIXEL(8, 8, premultiplied(1 - s.r, s.g, 0.5f * s.b + 0.5f * s.r, s.a), 4);
			table->Release();
		}
		e->Release();
		context2->Release();
	}
	input->Release();
}

int main(void)
{
	HRESULT hr;

	CoInitialize(NULL);
	hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&factory);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr != S_OK || !create_device())
		return finish("d2builtin");

	RUN(test_all);
	RUN(test_colours);
	RUN(test_transfer);
	RUN(test_pairs);
	RUN(test_borders);
	RUN(test_kernels);
	RUN(test_turbulence);
	RUN(test_lights);
	RUN(test_transforms);
	RUN(test_bitmap_source);
	RUN(test_histogram);
	RUN(test_colour_spaces);
	return finish("d2builtin");
}
