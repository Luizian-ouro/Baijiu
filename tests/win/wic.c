// SPDX-License-Identifier: LGPL-2.1-or-later
/* Pixel formats, converters and color transforms of windowscodecs.dll. */
#define COBJMACROS
#define INITGUID
#include "wintest.h"
#include <wincodec.h>
#include <math.h>

/* 6fddc324-4e03-4bfe-b185-3d77768dc9xx */
#define FORMAT(name, last) \
	static const GUID __attribute__((unused)) name = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, last}}
FORMAT(bgr555, 0x09); FORMAT(bgr565, 0x0a); FORMAT(bgr24, 0x0c); FORMAT(rgb24, 0x0d);
FORMAT(bgr32, 0x0e); FORMAT(bgra32, 0x0f); FORMAT(pbgra32, 0x10); FORMAT(gray8, 0x08); FORMAT(gray4, 0x07);
FORMAT(gray2, 0x06); FORMAT(bw, 0x05); FORMAT(indexed1, 0x01); FORMAT(indexed2, 0x02); FORMAT(indexed4, 0x03);
FORMAT(indexed8, 0x04); FORMAT(gray16, 0x0b); FORMAT(gray_fixed16, 0x13); FORMAT(gray_float, 0x11);
FORMAT(bgr101010, 0x14); FORMAT(rgb48, 0x15); FORMAT(rgba64, 0x16); FORMAT(prgba64, 0x17);
FORMAT(rgba128float, 0x19); FORMAT(prgba128float, 0x1a); FORMAT(rgb128float, 0x1b); FORMAT(cmyk32, 0x1c);
FORMAT(rgba128fixed, 0x1e); FORMAT(rgba64fixed, 0x1d); FORMAT(rgba64half, 0x3a); FORMAT(rgb48half, 0x3b);
FORMAT(gray_half, 0x3e); FORMAT(rgbe, 0x3d); FORMAT(cmyk64, 0x1f);
static const GUID prgba32 = {0x3cc4a650, 0xa527, 0x4d37, {0xa9, 0x16, 0x31, 0x42, 0xc7, 0xeb, 0xed, 0xba}};
static const GUID rgba32 = {0xf5c7ad2d, 0x6a8d, 0x43dd, {0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9}};
static const GUID prgba64half = {0x58ad26c2, 0xc623, 0x4d9d, {0xb3, 0x20, 0x38, 0x7e, 0x49, 0xf8, 0xc4, 0x42}};
static const GUID high_color = {0xac75d454, 0x9f37, 0x48f8, {0xb9, 0x72, 0x4e, 0x19, 0xbc, 0x85, 0x60, 0x11}};

static IWICImagingFactory *factory;

static void test_infos(void)
{
	static const struct {
		const GUID *format;
		UINT bits, channels;
		WICPixelFormatNumericRepresentation numbers;
		BOOL alpha;
		DWORD first_mask;
	} tests[] = {
		{&bw, 1, 1, WICPixelFormatNumericRepresentationUnsignedInteger, FALSE, 0x01},
		{&indexed8, 8, 1, WICPixelFormatNumericRepresentationIndexed, FALSE, 0xff},
		{&bgr565, 16, 3, WICPixelFormatNumericRepresentationUnsignedInteger, FALSE, 0x001f},
		{&bgr24, 24, 3, WICPixelFormatNumericRepresentationUnsignedInteger, FALSE, 0x0000ff},
		{&pbgra32, 32, 4, WICPixelFormatNumericRepresentationUnsignedInteger, TRUE, 0x000000ff},
		{&bgr101010, 32, 3, WICPixelFormatNumericRepresentationUnsignedInteger, FALSE, 0x000003ff},
		{&rgb48, 48, 3, WICPixelFormatNumericRepresentationUnsignedInteger, FALSE, 0x0000ffff},
		{&gray_fixed16, 16, 1, WICPixelFormatNumericRepresentationFixed, FALSE, 0xffff},
		{&rgba64half, 64, 4, WICPixelFormatNumericRepresentationFloat, TRUE, 0x0000ffff},
		{&prgba64half, 64, 4, WICPixelFormatNumericRepresentationFloat, TRUE, 0x0000ffff},
		{&rgba128float, 128, 4, WICPixelFormatNumericRepresentationFloat, TRUE, 0xffffffff},
		{&rgb128float, 128, 3, WICPixelFormatNumericRepresentationFloat, FALSE, 0xffffffff},
		{&cmyk32, 32, 4, WICPixelFormatNumericRepresentationUnsignedInteger, FALSE, 0x000000ff},
	};
	unsigned int i;

	for (i = 0; i < ARRAYSIZE(tests); i++) {
		WICPixelFormatNumericRepresentation numbers = 0;
		IWICPixelFormatInfo2 *info = NULL;
		IWICComponentInfo *component;
		BYTE mask[16] = {0};
		UINT value = 0, size;
		BOOL alpha = 2;
		DWORD first;
		HRESULT hr;

		hr = IWICImagingFactory_CreateComponentInfo(factory, tests[i].format, &component);
		CHECK(hr == S_OK, "%u: %#lx", i, hr);
		if (FAILED(hr))
			continue;
		hr = IWICComponentInfo_QueryInterface(component, &IID_IWICPixelFormatInfo2, (void **)&info);
		CHECK(hr == S_OK, "%u: %#lx", i, hr);
		hr = IWICPixelFormatInfo2_GetBitsPerPixel(info, &value);
		CHECK(hr == S_OK && value == tests[i].bits, "%u: %#lx, %u", i, hr, value);
		hr = IWICPixelFormatInfo2_GetChannelCount(info, &value);
		CHECK(hr == S_OK && value == tests[i].channels, "%u: %#lx, %u", i, hr, value);
		hr = IWICPixelFormatInfo2_GetNumericRepresentation(info, &numbers);
		CHECK(hr == S_OK && numbers == tests[i].numbers, "%u: %#lx, %d", i, hr, numbers);
		hr = IWICPixelFormatInfo2_SupportsTransparency(info, &alpha);
		CHECK(hr == S_OK && alpha == tests[i].alpha, "%u: %#lx, %d", i, hr, alpha);
		hr = IWICPixelFormatInfo2_GetChannelMask(info, 0, sizeof(mask), mask, &size);
		CHECK(hr == S_OK && size == (tests[i].bits + 7) / 8, "%u: %#lx, %u", i, hr, size);
		memcpy(&first, mask, sizeof(first));
		CHECK(first == tests[i].first_mask, "%u: %#lx", i, first);
		IWICPixelFormatInfo2_Release(info);
		IWICComponentInfo_Release(component);
	}
}

static IWICBitmapSource *create_source(const GUID *format, UINT width, UINT height, UINT stride, const void *bits)
{
	IWICBitmap *bitmap = NULL;
	HRESULT hr;

	hr = IWICImagingFactory_CreateBitmapFromMemory(factory, width, height, format, stride, stride * height,
						       (BYTE *)bits, &bitmap);
	CHECK(hr == S_OK, "%#lx", hr);
	return (IWICBitmapSource *)bitmap;
}

static HRESULT convert(const CLSID *clsid, const GUID *from, const void *in, UINT in_size, const GUID *to,
		       void *out, UINT out_size)
{
	IWICBitmapSource *source = create_source(from, 1, 1, in_size, in);
	IWICFormatConverter *converter;
	BOOL possible = 2;
	HRESULT hr, hr2;

	if (!source)
		return E_FAIL;
	if (clsid)
		hr = CoCreateInstance(clsid, NULL, CLSCTX_INPROC_SERVER, &IID_IWICFormatConverter, (void **)&converter);
	else
		hr = IWICImagingFactory_CreateFormatConverter(factory, &converter);
	if (FAILED(hr))
		return hr;
	hr = IWICFormatConverter_CanConvert(converter, from, to, &possible);
	hr2 = IWICFormatConverter_Initialize(converter, source, to, WICBitmapDitherTypeNone, NULL, 0,
					     WICBitmapPaletteTypeCustom);
	CHECK((hr == S_OK && possible) == (hr2 == S_OK), "%#lx, %d, %#lx", hr, possible, hr2);
	if (hr2 == S_OK) {
		memset(out, 0xcc, out_size);
		hr2 = IWICFormatConverter_CopyPixels(converter, NULL, out_size, out_size, out);
	}
	IWICFormatConverter_Release(converter);
	IWICBitmapSource_Release(source);
	return hr2;
}

static float to_linear(float v)
{
	return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

static float from_half(WORD v)
{
	int e = (v >> 10) & 31, m = v & 1023;
	float f = e ? ldexpf(1024 + m, e - 25) : ldexpf(m, -24);

	return v & 0x8000 ? -f : f;
}

/* one color in many formats: red 0x80, green 0x40, blue 0xff, alpha 0x80 */
static void test_one_color(void)
{
	static const BYTE in_bgra[] = {0xff, 0x40, 0x80, 0x80};
	static const struct {
		const GUID *format;
		UINT size;
		BYTE bytes[8];
	} exact[] = {
		{&bgra32, 4, {0xff, 0x40, 0x80, 0x80}},
		{&rgba32, 4, {0x80, 0x40, 0xff, 0x80}},
		{&pbgra32, 4, {0x80, 0x20, 0x40, 0x80}},
		{&prgba32, 4, {0x40, 0x20, 0x80, 0x80}},
		{&bgr24, 3, {0xff, 0x40, 0x80}},
		{&rgb24, 3, {0x80, 0x40, 0xff}},
		/* 5, 6 and 10 bits: 128 / 255 * 31 = 15.56, 64 / 255 * 63 = 15.81, 64 / 255 * 31 = 7.78 */
		{&bgr565, 2, {0x1f | (16 << 5 & 0xff), (16 << 11 | 16 << 5) >> 8}},
		{&bgr555, 2, {0x1f | (8 << 5 & 0xff), (16 << 10 | 8 << 5) >> 8}},
		{&rgba64, 8, {0x80, 0x80, 0x40, 0x40, 0xff, 0xff, 0x80, 0x80}},
		{&rgb48, 6, {0x80, 0x80, 0x40, 0x40, 0xff, 0xff}},
	};
	const float r = to_linear(0x80 / 255.0f), g = to_linear(0x40 / 255.0f), a = 0x80 / 255.0f;
	union { BYTE b[16]; WORD w[8]; short s[8]; int i[4]; float f[4]; DWORD d[4]; } out;
	unsigned int i;
	HRESULT hr;

	for (i = 0; i < ARRAYSIZE(exact); i++) {
		hr = convert(&CLSID_WICDefaultFormatConverter, &bgra32, in_bgra, 4, exact[i].format, &out, exact[i].size);
		if (exact[i].format == &bgra32) {
			CHECK(hr == S_OK && !memcmp(&out, in_bgra, 4), "%#lx, %#lx", hr, out.d[0]);
			continue;
		}
		CHECK(hr == S_OK, "%u: %#lx", i, hr);
		CHECK(!memcmp(&out, exact[i].bytes, exact[i].size), "%u: %#lx %#lx", i, out.d[0], out.d[1]);
	}

	/* floating point is linear light */
	hr = convert(&CLSID_WICDefaultFormatConverter, &bgra32, in_bgra, 4, &rgba128float, &out, 16);
	CHECK(hr == S_OK && fabsf(out.f[0] - r) < 1e-4f && fabsf(out.f[1] - g) < 1e-4f && fabsf(out.f[2] - 1) < 1e-4f &&
	      fabsf(out.f[3] - a) < 1e-4f, "%#lx: %f %f %f %f", hr, out.f[0], out.f[1], out.f[2], out.f[3]);
	hr = convert(&CLSID_WICDefaultFormatConverter, &bgra32, in_bgra, 4, &gray_float, &out, 4);
	CHECK(hr == S_OK && fabsf(out.f[0] - (0.2126f * r + 0.7152f * g + 0.0722f)) < 1e-4f, "%#lx: %f", hr, out.f[0]);

	/* these only with the high color converter */
	hr = convert(&CLSID_WICDefaultFormatConverter, &bgra32, in_bgra, 4, &rgba64half, &out, 8);
	CHECK(hr == WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT, "%#lx", hr);
	hr = convert(&high_color, &bgra32, in_bgra, 4, &rgba64half, &out, 8);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(fabsf(from_half(out.w[0]) - r) < 2e-4f && fabsf(from_half(out.w[1]) - g) < 1e-4f && out.w[2] == 0x3c00 &&
	      fabsf(from_half(out.w[3]) - a) < 5e-4f, "%#x %#x %#x %#x", out.w[0], out.w[1], out.w[2], out.w[3]);
	hr = convert(&high_color, &bgra32, in_bgra, 4, &prgba64half, &out, 8);
	CHECK(hr == S_OK, "%#lx", hr);
	CHECK(fabsf(from_half(out.w[0]) - r * a) < 2e-4f && fabsf(from_half(out.w[1]) - g * a) < 1e-4f &&
	      fabsf(from_half(out.w[2]) - a) < 5e-4f, "%#x %#x %#x %#x", out.w[0], out.w[1], out.w[2], out.w[3]);
	hr = convert(&high_color, &bgra32, in_bgra, 4, &rgba64fixed, &out, 8);
	CHECK(hr == S_OK && abs(out.s[0] - (int)(r * 8192 + 0.5f)) <= 1 && abs(out.s[1] - (int)(g * 8192 + 0.5f)) <= 1 &&
	      out.s[2] == 8192, "%#lx: %d %d %d", hr, out.s[0], out.s[1], out.s[2]);
	hr = convert(&high_color, &bgra32, in_bgra, 4, &rgba128fixed, &out, 16);
	CHECK(hr == S_OK && abs(out.i[0] - (int)(r * 16777216)) < 1024 && abs(out.i[1] - (int)(g * 16777216)) < 1024 &&
	      abs(out.i[2] - 16777216) < 4, "%#lx: %d %d %d", hr, out.i[0], out.i[1], out.i[2]);
}

/* values that only high color formats can hold */
static void test_range(void)
{
	static const float bright[4] = {2.5f, -0.25f, 0.5f, 1.0f};
	union { BYTE b[16]; WORD w[8]; short s[8]; float f[4]; DWORD d[4]; } out, in;
	HRESULT hr;

	hr = convert(&CLSID_WICDefaultFormatConverter, &rgba128float, bright, 16, &bgra32, &out, 4);
	/* linear 0.5 is 188 */
	CHECK(hr == S_OK && out.d[0] == 0xffff00bc, "%#lx: %#lx", hr, out.d[0]);
	hr = convert(&high_color, &rgba128float, bright, 16, &rgba64half, &out, 8);
	CHECK(hr == S_OK && out.w[0] == 0x4100 && out.w[1] == 0xb400 && out.w[2] == 0x3800 && out.w[3] == 0x3c00,
	      "%#lx: %#x %#x %#x %#x", hr, out.w[0], out.w[1], out.w[2], out.w[3]);
	hr = convert(&high_color, &rgba128float, bright, 16, &rgba64fixed, &out, 8);
	CHECK(hr == S_OK && out.s[0] == 20480 && out.s[1] == -2048 && out.s[2] == 4096 && out.s[3] == 8192,
	      "%#lx: %d %d %d %d", hr, out.s[0], out.s[1], out.s[2], out.s[3]);

	/* shared exponent: 0x80 * 2^(0x82 - 0x88) = 2, 0x40 -> 1, 0x20 -> 0.5 */
	in.d[0] = 0x82204080;
	hr = convert(&high_color, &rgbe, &in, 4, &rgba128float, &out, 16);
	CHECK(hr == S_OK && fabsf(out.f[0] - 2) < 0.02f && fabsf(out.f[1] - 1) < 0.02f && fabsf(out.f[2] - 0.5f) < 0.02f,
	      "%#lx: %f %f %f", hr, out.f[0], out.f[1], out.f[2]);

	/* blue is in the lowest bits */
	in.d[0] = 0x3ff;
	hr = convert(&CLSID_WICDefaultFormatConverter, &bgr101010, &in, 4, &bgr32, &out, 4);
	if (hr == WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT)
		hr = convert(&high_color, &bgr101010, &in, 4, &bgr32, &out, 4);
	CHECK(hr == S_OK && (out.d[0] & 0xffffff) == 0x0000ff, "%#lx: %#lx", hr, out.d[0]);

	/* no ink is white */
	in.d[0] = 0;
	hr = convert(&CLSID_WICDefaultFormatConverter, &cmyk32, &in, 4, &bgr24, &out, 3);
	CHECK(hr == WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT, "%#lx", hr);
	hr = convert(NULL, &cmyk32, &in, 4, &bgr24, &out, 3);
	CHECK(hr == S_OK && (out.d[0] & 0xffffff) == 0xffffff, "%#lx: %#lx", hr, out.d[0]);
	in.d[0] = 0xff000000;
	hr = convert(NULL, &cmyk32, &in, 4, &bgr24, &out, 3);
	CHECK(hr == S_OK && !(out.d[0] & 0xffffff), "%#lx: %#lx", hr, out.d[0]);

	/* the function finds a converter itself */
	{
		IWICBitmapSource *source = create_source(&cmyk32, 1, 1, 4, &in), *converted = NULL;

		hr = WICConvertBitmapSource(&bgra32, source, &converted);
		CHECK(hr == S_OK && converted, "%#lx", hr);
		if (hr == S_OK) {
			hr = IWICBitmapSource_CopyPixels(converted, NULL, 4, 4, out.b);
			CHECK(hr == S_OK && out.d[0] == 0xff000000, "%#lx: %#lx", hr, out.d[0]);
			IWICBitmapSource_Release(converted);
		}
		IWICBitmapSource_Release(source);
	}
}

static unsigned int count_bits(const BYTE *data, unsigned int size)
{
	unsigned int count = 0;

	for (; size; size--, data++)
		count += __builtin_popcount(*data);
	return count;
}

static void test_dither(void)
{
	static const WICBitmapDitherType types[] = {
		WICBitmapDitherTypeOrdered4x4, WICBitmapDitherTypeOrdered8x8, WICBitmapDitherTypeOrdered16x16,
		WICBitmapDitherTypeSpiral4x4, WICBitmapDitherTypeSpiral8x8, WICBitmapDitherTypeDualSpiral4x4,
		WICBitmapDitherTypeDualSpiral8x8, WICBitmapDitherTypeErrorDiffusion,
	};
	IWICFormatConverter *converter;
	IWICBitmapSource *source;
	static BYTE gray[64 * 64];
	BYTE out[64 * 8];
	unsigned int i, white;
	HRESULT hr;

	memset(gray, 0x60, sizeof(gray));
	source = create_source(&gray8, 64, 64, 64, gray);

	for (i = 0; i <= ARRAYSIZE(types); i++) {
		WICBitmapDitherType type = i ? types[i - 1] : WICBitmapDitherTypeNone;

		hr = IWICImagingFactory_CreateFormatConverter(factory, &converter);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = IWICFormatConverter_Initialize(converter, source, &bw, type, NULL, 0, WICBitmapPaletteTypeFixedBW);
		CHECK(hr == S_OK, "%u: %#lx", i, hr);
		memset(out, 0xcc, sizeof(out));
		hr = IWICFormatConverter_CopyPixels(converter, NULL, 8, sizeof(out), out);
		CHECK(hr == S_OK, "%u: %#lx", i, hr);
		white = count_bits(out, sizeof(out));
		if (!i)
			CHECK(white == 0 || white == 64 * 64, "%u", white);
		else	/* somewhere between linear light and stored values, not one color */
			CHECK(white > 64 * 64 / 16 && white < 64 * 64 / 2, "%u: %u", i, white);
		IWICFormatConverter_Release(converter);
	}
	IWICBitmapSource_Release(source);
}

static void test_palettes(void)
{
	static const DWORD pixels[4] = {0xfff00810, 0xff0810f0, 0x10f0f0f0, 0xff202020};
	WICColor colors[4] = {0xff000000, 0xffff0000, 0xff0000ff, 0x00000000}, got[256];
	static const struct { const GUID *format; BYTE bits[4]; } tests[] = {
		{&indexed8, {1, 2, 3, 0}}, {&indexed4, {0x12, 0x30}}, {&indexed2, {1 << 6 | 2 << 4 | 3 << 2}},
	};
	IWICFormatConverter *converter;
	IWICBitmapSource *source;
	IWICPalette *palette;
	BYTE out[4];
	unsigned int i;
	UINT count;
	HRESULT hr;

	source = create_source(&bgra32, 4, 1, 16, pixels);
	hr = IWICImagingFactory_CreatePalette(factory, &palette);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICPalette_InitializeCustom(palette, colors, 4);
	CHECK(hr == S_OK, "%#lx", hr);

	for (i = 0; i < ARRAYSIZE(tests); i++) {
		IWICImagingFactory_CreateFormatConverter(factory, &converter);
		hr = IWICFormatConverter_Initialize(converter, source, tests[i].format, WICBitmapDitherTypeNone, palette,
						    50.0, WICBitmapPaletteTypeCustom);
		CHECK(hr == S_OK, "%u: %#lx", i, hr);
		memset(out, 0, sizeof(out));
		hr = IWICFormatConverter_CopyPixels(converter, NULL, 4, sizeof(out), out);
		CHECK(hr == S_OK && !memcmp(out, tests[i].bits, 4), "%u: %#lx, %02x%02x%02x%02x", i, hr,
		      out[0], out[1], out[2], out[3]);
		IWICFormatConverter_Release(converter);
	}

	/* a palette made from the picture */
	IWICImagingFactory_CreateFormatConverter(factory, &converter);
	hr = IWICFormatConverter_Initialize(converter, source, &indexed4, WICBitmapDitherTypeNone, NULL, 0,
					    WICBitmapPaletteTypeMedianCut);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICFormatConverter_CopyPalette(converter, palette);
	CHECK(hr == S_OK, "%#lx", hr);
	count = 0;
	hr = IWICPalette_GetColors(palette, 256, got, &count);
	CHECK(hr == S_OK && count >= 3 && count <= 16, "%#lx, %u", hr, count);
	IWICFormatConverter_Release(converter);

	IWICPalette_Release(palette);
	IWICBitmapSource_Release(source);
}

static IWICColorContext *create_context(UINT exif)
{
	IWICColorContext *context;
	HRESULT hr;

	hr = IWICImagingFactory_CreateColorContext(factory, &context);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICColorContext_InitializeFromExifColorSpace(context, exif);
	CHECK(hr == S_OK, "%#lx", hr);
	return context;
}

static void transform(DWORD color, UINT from, UINT to, DWORD expected)
{
	IWICColorContext *source_context = create_context(from), *target_context = create_context(to);
	IWICBitmapSource *source = create_source(&bgra32, 1, 1, 4, &color);
	IWICColorTransform *transform;
	DWORD out = 0xcccccccc;
	HRESULT hr;
	int i;

	hr = IWICImagingFactory_CreateColorTransformer(factory, &transform);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICColorTransform_Initialize(transform, source, source_context, target_context, &bgra32);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICColorTransform_CopyPixels(transform, NULL, 4, 4, (BYTE *)&out);
	CHECK(hr == S_OK, "%#lx", hr);
	for (i = 0; i < 4; i++)
		CHECK(abs((int)((out >> i * 8) & 0xff) - (int)((expected >> i * 8) & 0xff)) <= 2,
		      "%#lx from %u to %u: %#lx instead of %#lx", color, from, to, out, expected);
	IWICColorTransform_Release(transform);
	IWICBitmapSource_Release(source);
	IWICColorContext_Release(source_context);
	IWICColorContext_Release(target_context);
}

static void test_transforms(void)
{
	enum { srgb = 1, adobe = 2 };
	static const UINT spaces[] = {srgb, adobe};
	unsigned int i;

	transform(0xff336699, srgb, srgb, 0xff336699);
	/* well known values of Adobe RGB (1998) */
	transform(0xffffffff, srgb, adobe, 0xffffffff);
	transform(0xffff0000, srgb, adobe, 0xffdb0000);
	transform(0xff00ff00, srgb, adobe, 0xff90ff3c);
	transform(0xff0000ff, srgb, adobe, 0xff0000fa);
	transform(0xffdb0000, adobe, srgb, 0xffff0000);
	transform(0x80808080, adobe, srgb, 0x807f7f7f);

	/* programs want a profile from both */
	for (i = 0; i < ARRAYSIZE(spaces); i++) {
		IWICColorContext *context = create_context(spaces[i]);
		WICColorContextType type = 0;
		static BYTE profile[65536];
		UINT size = 0, value = 0;
		HRESULT hr;

		hr = IWICColorContext_GetType(context, &type);
		CHECK(hr == S_OK && type == WICColorContextExifColorSpace, "%#lx, %d", hr, type);
		hr = IWICColorContext_GetExifColorSpace(context, &value);
		CHECK(hr == S_OK && value == spaces[i], "%#lx, %u", hr, value);
		hr = IWICColorContext_GetProfileBytes(context, sizeof(profile), profile, &size);
		if (hr == S_OK)
			CHECK(size >= 128 && !memcmp(profile + 36, "acsp", 4), "%u", size);
		IWICColorContext_Release(context);
	}
}

/* the frame's palette is what a source is converted with */
static void test_encoder(void)
{
	static const DWORD pixels[4] = {0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff};
	WICColor colors[4] = {0xffffffff, 0xff0000ff, 0xff00ff00, 0xffff0000};
	IWICBitmapFrameEncode *frame;
	IWICBitmapFrameDecode *read;
	IWICBitmapDecoder *decoder;
	IWICBitmapEncoder *encoder;
	IWICBitmapSource *source;
	IWICPalette *palette;
	GUID format = indexed8;
	LARGE_INTEGER zero = {{0}};
	IStream *stream;
	BYTE out[4] = {0};
	HRESULT hr;

	source = create_source(&bgra32, 4, 1, 16, pixels);
	IWICImagingFactory_CreatePalette(factory, &palette);
	IWICPalette_InitializeCustom(palette, colors, 4);
	CreateStreamOnHGlobal(NULL, TRUE, &stream);

	hr = IWICImagingFactory_CreateEncoder(factory, &GUID_ContainerFormatPng, NULL, &encoder);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICBitmapEncoder_Initialize(encoder, stream, WICBitmapEncoderNoCache);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICBitmapEncoder_CreateNewFrame(encoder, &frame, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICBitmapFrameEncode_Initialize(frame, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICBitmapFrameEncode_SetPixelFormat(frame, &format);
	CHECK(hr == S_OK && IsEqualGUID(&format, &indexed8), "%#lx", hr);
	hr = IWICBitmapFrameEncode_SetPalette(frame, palette);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICBitmapFrameEncode_WriteSource(frame, source, NULL);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICBitmapFrameEncode_Commit(frame);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = IWICBitmapEncoder_Commit(encoder);
	CHECK(hr == S_OK, "%#lx", hr);
	IWICBitmapFrameEncode_Release(frame);
	IWICBitmapEncoder_Release(encoder);

	IStream_Seek(stream, zero, STREAM_SEEK_SET, NULL);
	hr = IWICImagingFactory_CreateDecoderFromStream(factory, stream, NULL, WICDecodeMetadataCacheOnDemand, &decoder);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr == S_OK) {
		hr = IWICBitmapDecoder_GetFrame(decoder, 0, &read);
		CHECK(hr == S_OK, "%#lx", hr);
		hr = IWICBitmapFrameDecode_CopyPixels(read, NULL, 4, 4, out);
		CHECK(hr == S_OK && out[0] == 3 && out[1] == 2 && out[2] == 1 && out[3] == 0, "%#lx: %u %u %u %u", hr,
		      out[0], out[1], out[2], out[3]);
		IWICBitmapFrameDecode_Release(read);
		IWICBitmapDecoder_Release(decoder);
	}
	IStream_Release(stream);
	IWICPalette_Release(palette);
	IWICBitmapSource_Release(source);
}

int main(void)
{
	HRESULT hr;

	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	hr = CoCreateInstance(&CLSID_WICImagingFactory1, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
			      (void **)&factory);
	CHECK(hr == S_OK, "%#lx", hr);
	if (hr == S_OK) {
		RUN(test_infos);
		RUN(test_one_color);
		RUN(test_range);
		RUN(test_dither);
		RUN(test_palettes);
		RUN(test_transforms);
		RUN(test_encoder);
	}
	return finish("wic");
}
