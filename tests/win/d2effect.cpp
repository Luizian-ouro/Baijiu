// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Direct2D effects: the pixels and bounds that the built-in effects give.
 * The expected values are computed here from the documented formulas.
 */
#include "d2dutil.h"
#include <d2d1effects.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* missing in mingw's headers */
enum {
	D2D1_3DPERSPECTIVETRANSFORM_PROP_BORDER_MODE = 1,
	D2D1_3DPERSPECTIVETRANSFORM_PROP_DEPTH = 2,
	D2D1_3DPERSPECTIVETRANSFORM_PROP_PERSPECTIVE_ORIGIN = 3,
	D2D1_3DPERSPECTIVETRANSFORM_PROP_ROTATION_ORIGIN = 6,
	D2D1_3DPERSPECTIVETRANSFORM_PROP_ROTATION = 7,

	D2D1_BRIGHTNESS_PROP_WHITE_POINT = 0,
	D2D1_BRIGHTNESS_PROP_BLACK_POINT = 1,

	D2D1_HUEROTATION_PROP_ANGLE = 0,
	D2D1_SATURATION_PROP_SATURATION = 0,

	D2D1_SCALE_PROP_SCALE = 0,
	D2D1_SCALE_PROP_CENTER_POINT = 1,
	D2D1_SCALE_PROP_INTERPOLATION_MODE = 2,
	D2D1_SCALE_PROP_BORDER_MODE = 3,
};

DEFINE_GUID(CLSID_D2D1Grayscale,0x36dde0eb,0x3725,0x42e0,0x83,0x6d,0x52,0xfb,0x20,0xae,0xe6,0x44);

/* what a program would draw: a straight colour in part of a bitmap */
struct patch { int left, top, right, bottom; colour c; };

static UINT32 to_bgra(const colour &c)
{
	return (UINT32)(c.a * 255.0f + 0.5f) << 24 | (UINT32)(c.r * 255.0f + 0.5f) << 16
		| (UINT32)(c.g * 255.0f + 0.5f) << 8 | (UINT32)(c.b * 255.0f + 0.5f);
}

static ID2D1Bitmap1 *bitmap(int width, int height, const patch *patches, int count, float dpi = 96.0f)
{
	D2D1_BITMAP_PROPERTIES1 properties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
	UINT32 *data = (UINT32 *)calloc(width * height, 4);
	ID2D1Bitmap1 *result = NULL;
	HRESULT hr;

	for (int i = 0; i < count; i++)
		for (int y = patches[i].top; y < patches[i].bottom; y++)
			for (int x = patches[i].left; x < patches[i].right; x++)
				data[y * width + x] = to_bgra(patches[i].c);
	hr = context->CreateBitmap(D2D1::SizeU(width, height), data, width * 4, &properties, &result);
	CHECK(hr == S_OK, "hr %#lx", hr);
	free(data);
	return result;
}

static ID2D1Bitmap1 *bitmap(int width, int height, const colour &c, float dpi = 96.0f)
{
	patch all = {0, 0, width, height, c};
	return bitmap(width, height, &all, 1, dpi);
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

static void draw(ID2D1Effect *e, float x = 0, float y = 0, const D2D1_RECT_F *rect = NULL,
		 D2D1_COMPOSITE_MODE mode = D2D1_COMPOSITE_MODE_SOURCE_OVER)
{
	ID2D1Image *output;
	D2D1_POINT_2F offset = {x, y};

	e->GetOutput(&output);
	context->DrawImage(output, &offset, rect, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, mode);
	output->Release();
}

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

static const colour none = {0, 0, 0, 0};

/* What composition gives for one pixel. "inside" is about the bounds of the source. */
static colour composed(int mode, const colour &s, const colour &d, bool inside)
{
	switch (mode) {
	case D2D1_COMPOSITE_MODE_SOURCE_OVER: return over(s, d);
	case D2D1_COMPOSITE_MODE_DESTINATION_OVER: return over(d, s);
	case D2D1_COMPOSITE_MODE_SOURCE_IN: return times(s, d.a);
	case D2D1_COMPOSITE_MODE_DESTINATION_IN: return times(d, s.a);
	case D2D1_COMPOSITE_MODE_SOURCE_OUT: return times(s, 1 - d.a);
	case D2D1_COMPOSITE_MODE_DESTINATION_OUT: return times(d, 1 - s.a);
	case D2D1_COMPOSITE_MODE_SOURCE_ATOP: return plus(times(s, d.a), times(d, 1 - s.a));
	case D2D1_COMPOSITE_MODE_DESTINATION_ATOP: return plus(times(d, s.a), times(s, 1 - d.a));
	case D2D1_COMPOSITE_MODE_XOR: return plus(times(s, 1 - d.a), times(d, 1 - s.a));
	case D2D1_COMPOSITE_MODE_PLUS: return plus(s, d);
	case D2D1_COMPOSITE_MODE_SOURCE_COPY: return s;
	case D2D1_COMPOSITE_MODE_BOUNDED_SOURCE_COPY: return inside ? s : d;
	}
	colour r = {s.r * (1 - d.r) + d.r * (1 - s.a), s.g * (1 - d.g) + d.g * (1 - s.a),
		    s.b * (1 - d.b) + d.b * (1 - s.a), d.a};
	return r;
}

static void test_composite(void)
{
	colour d1 = premultiplied(0.8f, 0.4f, 0.2f, 0.75f), d2 = premultiplied(0, 0.5f, 1, 1);
	colour s1 = premultiplied(0.2f, 0.6f, 1, 0.5f), s2 = premultiplied(1, 0.2f, 0, 1);
	/* columns: d1, d2, nothing; rows: s1, s2, nothing; the source has bounds of 40x40 */
	patch columns[] = {{0, 0, 16, 64, d1}, {16, 0, 32, 64, d2}}, rows[] = {{0, 0, 40, 16, s1}, {0, 16, 40, 32, s2}};
	ID2D1Bitmap1 *destination = bitmap(64, 64, columns, 2), *source = bitmap(40, 40, rows, 2);
	ID2D1Effect *composite = effect(CLSID_D2D1Composite, destination, source);
	ID2D1Effect *flood = effect(CLSID_D2D1Flood), *crop = effect(CLSID_D2D1Crop);
	char name[40];

	for (int mode = 0; mode <= (int)D2D1_COMPOSITE_MODE_MASK_INVERT; mode++) {
		for (int method = 0; method < 3; method++) {
			sprintf(name, "mode %d, %s", mode, method == 0 ? "effect" : method == 1 ? "bitmap" : "clipped image");
			begin(0, 0, 0, 0);
			if (method == 0) {
				set(composite, D2D1_COMPOSITE_PROP_MODE, (D2D1_COMPOSITE_MODE)mode);
				draw(composite);
			} else if (method == 1) {
				context->DrawImage(destination);
				context->DrawImage(source, NULL, NULL, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
						   (D2D1_COMPOSITE_MODE)mode);
			} else {
				ID2D1Effect *copy = effect(CLSID_D2D12DAffineTransform, source);

				context->DrawImage(destination);
				context->PushAxisAlignedClip(D2D1::RectF(0, 0, 64, 60), D2D1_ANTIALIAS_MODE_ALIASED);
				draw(copy, 0, 0, NULL, (D2D1_COMPOSITE_MODE)mode);
				context->PopAxisAlignedClip();
				copy->Release();
			}
			end(S_OK, __LINE__);
			for (int i = 0; i < 16; i++) {
				static const int at[] = {4, 20, 36, 50};
				int x = at[i % 4], y = at[i / 4];
				colour d = x < 16 ? d1 : x < 32 ? d2 : none;
				colour s = x >= 40 || y >= 32 ? none : y < 16 ? s1 : s2;

				PIXEL(x, y, composed(mode, s, d, x < 40 && y < 40));
			}
			if (method == 2) {
				PIXEL(4, 62, d1);
				PIXEL(20, 62, d2);
			}
		}
	}

	set(composite, D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_SOURCE_OVER);
	BOUNDS(composite, 0, 0, 64, 64);
	set(composite, D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_SOURCE_IN);
	BOUNDS(composite, 0, 0, 40, 40);
	set(composite, D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_SOURCE_OUT);
	BOUNDS(composite, 0, 0, 40, 40);
	set(composite, D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_DESTINATION_OUT);
	BOUNDS(composite, 0, 0, 64, 64);

	/* three inputs, one of them without limits */
	set(flood, D2D1_FLOOD_PROP_COLOR, D2D1::Vector4F(0, 0.25f, 0, 0.25f));
	crop->SetInputEffect(0, flood);
	set(crop, D2D1_CROP_PROP_RECT, D2D1::RectF(8, 8, 24, 24));
	set(composite, D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_SOURCE_OVER);
	HRESULT hr = composite->SetInputCount(3);
	CHECK(hr == S_OK, "hr %#lx", hr);
	composite->SetInputEffect(2, crop);
	strcpy(name, "three inputs");
	begin(0, 0, 0, 0);
	draw(composite);
	end(S_OK, __LINE__);
	PIXEL(4, 4, over(s1, d1));
	PIXEL(12, 12, over(premultiplied(0, 1, 0, 0.25f), over(s1, d1)));
	PIXEL(20, 20, over(premultiplied(0, 1, 0, 0.25f), s2));
	composite->SetInputEffect(0, flood);
	BOUNDS(composite, -2147483648.0f, -2147483648.0f, 2147483648.0f, 2147483648.0f);

	crop->Release();
	flood->Release();
	composite->Release();
	source->Release();
	destination->Release();
}

/* Blend modes, from the formulas in Microsoft's documentation */

static float luminance(const colour &c) { return 0.3f * c.r + 0.59f * c.g + 0.11f * c.b; }
static float clamp(float v) { return min(max(v, 0.0f), 1.0f); }

static float blended(int mode, float f, float b)
{
	switch (mode) {
	case D2D1_BLEND_MODE_MULTIPLY: return f * b;
	case D2D1_BLEND_MODE_SCREEN: return f + b - f * b;
	case D2D1_BLEND_MODE_COLOR_BURN: return b == 1 ? 1 : f == 0 ? 0 : clamp(1 - (1 - b) / f);
	case D2D1_BLEND_MODE_LINEAR_BURN: return clamp(f + b - 1);
	case D2D1_BLEND_MODE_COLOR_DODGE: return b == 0 ? 0 : f == 1 ? 1 : clamp(b / (1 - f));
	case D2D1_BLEND_MODE_LINEAR_DODGE: return clamp(f + b);
	case D2D1_BLEND_MODE_OVERLAY: return b < 0.5f ? 2 * f * b : 1 - 2 * (1 - f) * (1 - b);
	case D2D1_BLEND_MODE_SOFT_LIGHT:
		if (f < 0.5f) return b * (1 + (1 - b) * (2 * f - 1));
		return b < 9 / 64.0f ? ((9 - 18 * f) * b + 5.76f * f - 1.88f) * b : b + (sqrtf(b) - b) * (2 * f - 1);
	case D2D1_BLEND_MODE_HARD_LIGHT: return f < 0.5f ? 2 * f * b : 1 - 2 * (1 - f) * (1 - b);
	case D2D1_BLEND_MODE_VIVID_LIGHT:
		if (f == 0) return 0;
		return f < 0.5f ? clamp((2 * f + b - 1) / (2 * f)) : f < 1 ? clamp(b / (2 * (1 - f))) : 1;
	case D2D1_BLEND_MODE_LINEAR_LIGHT: return clamp(b + 2 * f - 1);
	case D2D1_BLEND_MODE_PIN_LIGHT: return f > 0.5f ? max(b, 2 * f - 1) : min(b, 2 * f);
	case D2D1_BLEND_MODE_HARD_MIX: return f + b < 0.999f ? 0 : f + b > 1.001f ? 1 : b >= f;
	case D2D1_BLEND_MODE_DIFFERENCE: return fabsf(f - b);
	case D2D1_BLEND_MODE_EXCLUSION: return f + b - 2 * f * b;
	case D2D1_BLEND_MODE_SUBTRACT: return clamp(b - f);
	case D2D1_BLEND_MODE_DIVISION: return b == 0 ? 0 : f == 0 ? 1 : clamp(b / f);
	}
	return -1;
}

static void test_blend(void)
{
	/* straight colours, foreground and background */
	static const colour f[] = {{0.8f, 0.2f, 0.4f, 1}, {0.2f, 0.6f, 1, 0.6f}, {0, 1, 0.6f, 1}, {0.4f, 0.4f, 0.4f, 0.8f}};
	static const colour b[] = {{0.6f, 0.4f, 0.2f, 1}, {0.6f, 0.2f, 0.8f, 0.8f}, {0.4f, 1, 0, 0.6f}, {0.1f, 0.6f, 0.8f, 1}};
	colour fp[4], bp[4];
	patch rows[4], columns[4];

	for (int i = 0; i < 4; i++) {
		fp[i] = premultiplied(f[i].r, f[i].g, f[i].b, f[i].a);
		bp[i] = premultiplied(b[i].r, b[i].g, b[i].b, b[i].a);
		rows[i] = {0, i * 12, 56, i * 12 + 12, fp[i]};
		columns[i] = {i * 12, 0, i * 12 + 12, 56, bp[i]};
	}
	ID2D1Bitmap1 *foreground = bitmap(56, 56, rows, 4), *background = bitmap(56, 56, columns, 4);
	ID2D1Effect *blend = effect(CLSID_D2D1Blend, background, foreground);
	char name[20];

	BOUNDS(blend, 0, 0, 56, 56);
	for (int mode = 0; mode <= (int)D2D1_BLEND_MODE_DIVISION; mode++) {
		sprintf(name, "blend mode %d", mode);
		set(blend, D2D1_BLEND_PROP_MODE, (D2D1_BLEND_MODE)mode);
		begin(0, 0, 0, 0);
		draw(blend);
		end(S_OK, __LINE__);

		for (int i = 0; i < 16; i++) {
			const colour &F = f[i / 4], &B = b[i % 4], &Fp = fp[i / 4], &Bp = bp[i % 4];
			colour c, want;
			int x = i % 4 * 12 + 6, y = i / 4 * 12 + 6;

			if (mode == D2D1_BLEND_MODE_DARKEN || mode == D2D1_BLEND_MODE_LIGHTEN) {
				colour o1 = over(Fp, Bp), o2 = over(Bp, Fp);
				bool dark = mode == D2D1_BLEND_MODE_DARKEN;

				want = {dark ? min(o1.r, o2.r) : max(o1.r, o2.r), dark ? min(o1.g, o2.g) : max(o1.g, o2.g),
					dark ? min(o1.b, o2.b) : max(o1.b, o2.b), o1.a};
				PIXEL(x, y, want);
				continue;
			}
			if (mode == D2D1_BLEND_MODE_DARKER_COLOR || mode == D2D1_BLEND_MODE_LIGHTER_COLOR) {
				c = (luminance(F) < luminance(B)) == (mode == D2D1_BLEND_MODE_DARKER_COLOR) ? F : B;
			} else if (blended(mode, 0.5f, 0.5f) < 0) {
				/* dissolve and the modes with hue, saturation and luminosity */
				colour got = pixel(x, y), s;

				if (mode == D2D1_BLEND_MODE_DISSOLVE) {
					CHECK(same(got, premultiplied(F.r, F.g, F.b, 1)) || same(got, Bp), "%s, at %d,%d", name, x, y);
				} else if (F.a == 1 && B.a == 1) {
					/* the luminosity is the one of the background or the foreground */
					s = mode == D2D1_BLEND_MODE_LUMINOSITY ? F : B;
					CHECK(fabsf(luminance(got) - luminance(s)) < 0.01f, "%s, at %d,%d: %.3f, want %.3f",
					      name, x, y, luminance(got), luminance(s));
				}
				continue;
			} else {
				c = {blended(mode, F.r, B.r), blended(mode, F.g, B.g), blended(mode, F.b, B.b), 1};
			}
			want = {c.r * F.a * B.a + Fp.r * (1 - B.a) + Bp.r * (1 - F.a),
				c.g * F.a * B.a + Fp.g * (1 - B.a) + Bp.g * (1 - F.a),
				c.b * F.a * B.a + Fp.b * (1 - B.a) + Bp.b * (1 - F.a), F.a + B.a - F.a * B.a};
			/* exact halves can go either way */
			if (mode != D2D1_BLEND_MODE_HARD_MIX)
				PIXEL(x, y, want, 4);
		}
		PIXEL(52, 52, none);
		PIXEL(52, 6, fp[0]);
		PIXEL(6, 52, bp[0]);
	}
	blend->Release();
	foreground->Release();
	background->Release();
}

/* How much of a box from a to b reaches the pixel at x after a Gaussian blur */
static float blurred(float x, float a, float b, float deviation)
{
	float f = 1 / (deviation * sqrtf(2));
	return 0.5f * (erff((b - x) * f) - erff((a - x) * f));
}

static void test_blur(void)
{
	colour c = premultiplied(1, 0.5f, 0.25f, 1);
	ID2D1Bitmap1 *box = bitmap(16, 20, c), *wide = bitmap(64, 64, c);
	ID2D1Effect *blur = effect(CLSID_D2D1GaussianBlur, box), *shadow = effect(CLSID_D2D1Shadow, box);
	ID2D1Effect *directional = effect(CLSID_D2D1DirectionalBlur, box);
	const char *name;

	name = "Gaussian blur";
	BOUNDS(blur, -9, -9, 25, 29);
	for (float deviation : {1.0f, 2.5f, 6.0f, 10.0f, 20.0f}) {
		float worst = 0;

		set(blur, D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, deviation);
		begin(0, 0, 0, 0);
		draw(blur, 24, 22);
		end(S_OK, __LINE__);
		for (int y = 0; y < SIZE; y++) {
			for (int x = 0; x < SIZE; x++) {
				float f = blurred(x + 0.5f, 24, 40, deviation) * blurred(y + 0.5f, 22, 42, deviation);

				worst = max(worst, fabsf(pixel(x, y).r - c.r * f));
				worst = max(worst, fabsf(pixel(x, y).b - c.b * f));
				worst = max(worst, fabsf(pixel(x, y).a - c.a * f));
			}
		}
		CHECK(worst < 0.02f, "deviation %.1f: difference %.3f", deviation, worst);
	}
	set(blur, D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 0.0f);
	BOUNDS(blur, 0, 0, 16, 20);
	begin(0, 0, 0, 0);
	draw(blur);
	end(S_OK, __LINE__);
	PIXEL(15, 19, c);
	PIXEL(16, 10, none);

	/* colours go on behind hard edges */
	name = "hard edges";
	for (float deviation : {3.0f, 12.0f}) {
		set(blur, D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, deviation);
		set(blur, D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
		BOUNDS(blur, 0, 0, 16, 20);
		begin(0, 0, 0, 0);
		draw(blur, 10, 10);
		end(S_OK, __LINE__);
		PIXEL(10, 10, c);
		PIXEL(25, 29, c);
		PIXEL(18, 20, c);
		PIXEL(9, 20, none);
		PIXEL(26, 20, none);
	}

	name = "shadow";
	set(shadow, D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, 2.0f);
	set(shadow, D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(0, 0.5f, 1, 0.5f));
	BOUNDS(shadow, -6, -6, 22, 26);
	begin(0, 0, 0, 0);
	draw(shadow, 20, 20);
	end(S_OK, __LINE__);
	for (int i = 14; i < 42; i++) {
		float f = blurred(i + 0.5f, 20, 36, 2) * blurred(30.5f, 20, 40, 2);
		PIXEL(i, 30, premultiplied(0, 0.5f, 1, 0.5f * f), 4);
	}

	name = "directional blur";
	set(directional, D2D1_DIRECTIONALBLUR_PROP_STANDARD_DEVIATION, 4.0f);
	BOUNDS(directional, -12, 0, 28, 20);
	begin(0, 0, 0, 0);
	draw(directional, 20, 20);
	end(S_OK, __LINE__);
	for (int i = 10; i < 46; i += 3)
		PIXEL(i, 21, times(c, blurred(i + 0.5f, 20, 36, 4)), 4);
	PIXEL(28, 19, none);
	set(directional, D2D1_DIRECTIONALBLUR_PROP_ANGLE, 90.0f);
	BOUNDS(directional, 0, -12, 16, 32);
	begin(0, 0, 0, 0);
	draw(directional, 20, 20);
	end(S_OK, __LINE__);
	for (int i = 10; i < 46; i += 3)
		PIXEL(21, i, times(c, blurred(i + 0.5f, 20, 40, 4)), 4);

	/* only a part of a larger image is drawn */
	name = "clipped blur";
	blur->SetInput(0, wide);
	set(blur, D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 4.0f);
	set(blur, D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT);
	begin(0, 0, 0, 0);
	context->PushAxisAlignedClip(D2D1::RectF(30, 30, 34, 34), D2D1_ANTIALIAS_MODE_ALIASED);
	draw(blur);
	context->PopAxisAlignedClip();
	end(S_OK, __LINE__);
	PIXEL(30, 30, c);
	PIXEL(33, 33, c);
	PIXEL(29, 30, none);
	PIXEL(34, 30, none);

	directional->Release();
	shadow->Release();
	blur->Release();
	wide->Release();
	box->Release();
}

static void test_transforms(void)
{
	colour red = {1, 0, 0, 1}, green = {0, 1, 0, 1}, blue = {0, 0, 1, 1}, white = {1, 1, 1, 1};
	patch quarters[] = {{0, 0, 8, 8, red}, {8, 0, 16, 8, green}, {0, 8, 8, 16, blue}, {8, 8, 16, 16, white}};
	ID2D1Bitmap1 *image = bitmap(16, 16, quarters, 4), *checkers;
	ID2D1Effect *affine = effect(CLSID_D2D12DAffineTransform, image), *scale = effect(CLSID_D2D1Scale, image);
	ID2D1Effect *perspective = effect(CLSID_D2D13DPerspectiveTransform, image);
	const char *name;
	patch *squares;

	name = "moved";
	set(affine, D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX, D2D1::Matrix3x2F::Translation(10, -4));
	begin(0, 0, 0, 0);
	draw(affine, 2, 10);
	end(S_OK, __LINE__);
	PIXEL(12, 6, red);
	PIXEL(27, 6, green);
	PIXEL(12, 21, blue);
	PIXEL(27, 21, white);
	PIXEL(11, 6, none);
	PIXEL(28, 21, none);
	PIXEL(12, 22, none);

	name = "rotated";
	set(affine, D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX, D2D1::Matrix3x2F::Rotation(90));
	set(affine, D2D1_2DAFFINETRANSFORM_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
	BOUNDS(affine, -16, 0, 0, 16);
	begin(0, 0, 0, 0);
	draw(affine, 20, 4);
	end(S_OK, __LINE__);
	PIXEL(4, 4, blue);
	PIXEL(19, 4, red);
	PIXEL(4, 19, white);
	PIXEL(19, 19, green);
	PIXEL(3, 4, none);
	PIXEL(20, 4, none);

	name = "enlarged, hard";
	set(affine, D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX, D2D1::Matrix3x2F::Scale(4, 4));
	BOUNDS(affine, 0, 0, 64, 64);
	begin(0, 0, 0, 0);
	draw(affine);
	end(S_OK, __LINE__);
	PIXEL(0, 0, red);
	PIXEL(63, 0, green);
	PIXEL(20, 20, red);
	PIXEL(31, 10, {0.625f, 0.375f, 0, 1}, 4);
	PIXEL(32, 10, {0.375f, 0.625f, 0, 1}, 4);
	PIXEL(40, 40, white);
	name = "enlarged, soft";
	set(affine, D2D1_2DAFFINETRANSFORM_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT);
	BOUNDS(affine, -2, -2, 66, 66);
	begin(0, 0, 0, 0);
	draw(affine);
	end(S_OK, __LINE__);
	PIXEL(0, 10, times(red, 0.625f), 4);
	PIXEL(1, 10, times(red, 0.875f), 4);
	PIXEL(2, 10, red);
	name = "enlarged, nearest";
	set(affine, D2D1_2DAFFINETRANSFORM_PROP_INTERPOLATION_MODE, D2D1_2DAFFINETRANSFORM_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
	begin(0, 0, 0, 0);
	draw(affine);
	end(S_OK, __LINE__);
	PIXEL(0, 0, red);
	PIXEL(31, 31, red);
	PIXEL(32, 31, green);
	PIXEL(31, 32, blue);

	name = "scale";
	set(scale, D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(2, 0.5f));
	set(scale, D2D1_SCALE_PROP_CENTER_POINT, D2D1::Vector2F(8, 8));
	set(scale, D2D1_SCALE_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
	BOUNDS(scale, -8, 4, 24, 12);
	begin(0, 0, 0, 0);
	draw(scale, 8, 0);
	end(S_OK, __LINE__);
	PIXEL(0, 4, red);
	PIXEL(31, 4, green);
	PIXEL(0, 11, blue);
	PIXEL(31, 11, white);
	PIXEL(16, 3, none);
	PIXEL(16, 12, none);

	/* a pattern of black and white pixels has to become grey */
	name = "reduced";
	squares = (patch *)calloc(64 * 32, sizeof(*squares));
	for (int i = 0; i < 64 * 32; i++) {
		int y = i / 32, x = i % 32 * 2 + y % 2;
		squares[i] = {x, y, x + 1, y + 1, white};
	}
	checkers = bitmap(64, 64, squares, 64 * 32);
	free(squares);
	scale->SetInput(0, checkers);
	set(scale, D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(0.125f, 0.125f));
	set(scale, D2D1_SCALE_PROP_CENTER_POINT, D2D1::Vector2F(0, 0));
	set(scale, D2D1_SCALE_PROP_INTERPOLATION_MODE, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
	BOUNDS(scale, 0, 0, 8, 8);
	begin(0, 0, 0, 0);
	draw(scale);
	end(S_OK, __LINE__);
	PIXEL(0, 0, times(white, 0.5f), 8);
	PIXEL(4, 4, times(white, 0.5f), 8);
	PIXEL(7, 7, times(white, 0.5f), 8);
	PIXEL(8, 4, none);

	/* turned around the vertical axis through the middle: x' = 8 + dx * cos / w, w = 1 + dx * sin / depth */
	name = "perspective";
	set(perspective, D2D1_3DPERSPECTIVETRANSFORM_PROP_ROTATION_ORIGIN, D2D1::Vector3F(8, 8, 0));
	set(perspective, D2D1_3DPERSPECTIVETRANSFORM_PROP_PERSPECTIVE_ORIGIN, D2D1::Vector2F(8, 8));
	set(perspective, D2D1_3DPERSPECTIVETRANSFORM_PROP_ROTATION, D2D1::Vector3F(0, 60, 0));
	set(perspective, D2D1_3DPERSPECTIVETRANSFORM_PROP_DEPTH, 20.0f);
	set(perspective, D2D1_3DPERSPECTIVETRANSFORM_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
	{
		float s = sinf(M_PI / 3), left = 8 - 4 / (1 - 8 * s / 20), right = 8 + 4 / (1 + 8 * s / 20);
		float high = 8 / (1 - 8 * s / 20);

		BOUNDS(perspective, ceilf(left - 0.5f), ceilf(8 - high - 0.5f), ceilf(right - 0.5f), ceilf(8 + high - 0.5f));
		begin(0, 0, 0, 0);
		draw(perspective, 20, 20);
		end(S_OK, __LINE__);
		PIXEL(20 + (int)ceilf(left), 20 + (int)ceilf(8 - high + 1), red);
		PIXEL(20 + (int)ceilf(left), 20 + (int)floorf(8 + high - 2), blue);
		PIXEL(20 + (int)floorf(right - 1), 20 + (int)ceilf(8 - high + 1), none);
		PIXEL(20 + (int)floorf(right - 1), 24, green);
		PIXEL(20 + (int)floorf(right - 1), 32, white);
	}

	name = "pixels of the target are not squares of the image";
	begin(0, 0, 0, 0);
	context->SetTransform(D2D1::Matrix3x2F::Scale(2, 3) * D2D1::Matrix3x2F::Translation(5, 6));
	set(affine, D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX, D2D1::Matrix3x2F::Identity());
	draw(affine);
	end(S_OK, __LINE__);
	PIXEL(5, 6, red);
	PIXEL(20, 29, red);
	PIXEL(21, 29, green);
	PIXEL(36, 53, white);
	PIXEL(37, 53, none);

	checkers->Release();
	perspective->Release();
	scale->Release();
	affine->Release();
	image->Release();
}

static void test_colours(void)
{
	colour c = {0.8f, 0.4f, 0.2f, 0.5f}, p = premultiplied(c.r, c.g, c.b, c.a);
	ID2D1Bitmap1 *image = bitmap(32, 32, p), *other = bitmap(32, 48, premultiplied(0.5f, 1, 0.5f, 1));
	ID2D1Effect *e;
	const char *name;

	name = "matrix, straight colours";
	e = effect(CLSID_D2D1ColorMatrix, image);
	/* swap red and blue, half of the alpha, a bit more green */
	set(e, D2D1_COLORMATRIX_PROP_COLOR_MATRIX, D2D1::Matrix5x4F(0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0.5f, 0, 0.2f, 0, 0.25f));
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	PIXEL(10, 10, premultiplied(0.2f, 0.6f, 0.8f, 0.5f));
	PIXEL(33, 10, none);
	name = "matrix, premultiplied colours";
	set(e, D2D1_COLORMATRIX_PROP_ALPHA_MODE, D2D1_COLORMATRIX_ALPHA_MODE_STRAIGHT);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	PIXEL(10, 10, {0.1f, 0.4f, 0.4f, 0.5f});
	e->Release();

	name = "saturation";
	e = effect(CLSID_D2D1Saturation, image);
	for (float s : {0.0f, 0.5f, 1.0f}) {
		float l = 0.213f * p.r + 0.715f * p.g + 0.072f * p.b;

		set(e, D2D1_SATURATION_PROP_SATURATION, s);
		begin(0, 0, 0, 0);
		draw(e);
		end(S_OK, __LINE__);
		PIXEL(10, 10, {l + s * (p.r - l), l + s * (p.g - l), l + s * (p.b - l), p.a});
	}
	e->Release();

	name = "hue";
	e = effect(CLSID_D2D1HueRotation, image);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	PIXEL(10, 10, p);
	set(e, D2D1_HUEROTATION_PROP_ANGLE, 180.0f);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	{
		/* the opposite of a colour is at the other side of the grey with the same luminance */
		float l = 2 * (0.213f * p.r + 0.715f * p.g + 0.072f * p.b);
		PIXEL(10, 10, {clamp(l - p.r), clamp(l - p.g), clamp(l - p.b), p.a});
	}
	e->Release();

	name = "grayscale";
	e = effect(CLSID_D2D1Grayscale, image);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	{
		float l = 0.299f * p.r + 0.587f * p.g + 0.114f * p.b;
		PIXEL(10, 10, {l, l, l, p.a});
	}
	e->Release();

	name = "brightness";
	e = effect(CLSID_D2D1Brightness, image);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	PIXEL(10, 10, p);
	set(e, D2D1_BRIGHTNESS_PROP_BLACK_POINT, D2D1::Vector2F(0, 0.5f));
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	PIXEL(10, 10, premultiplied(0.9f, 0.7f, 0.6f, 0.5f));
	set(e, D2D1_BRIGHTNESS_PROP_BLACK_POINT, D2D1::Vector2F(0, 0));
	set(e, D2D1_BRIGHTNESS_PROP_WHITE_POINT, D2D1::Vector2F(0.8f, 1));
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	{
		colour got = pixel(10, 10);

		/* the largest value becomes white, the others are brighter than before */
		CHECK(fabsf(got.r - got.a) < 0.01f, "got %.3f, %.3f", got.r, got.a);
		CHECK(got.g > p.g && got.b > p.b && got.g < got.r, "got %.3f, %.3f", got.g, got.b);
	}
	e->Release();

	name = "arithmetic";
	e = effect(CLSID_D2D1ArithmeticComposite, image, other);
	BOUNDS(e, 0, 0, 32, 32);
	set(e, D2D1_ARITHMETICCOMPOSITE_PROP_COEFFICIENTS, D2D1::Vector4F(1, 0.5f, 0.25f, 0.1f));
	BOUNDS(e, 0, 0, 32, 48);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	{
		colour d = {0.5f, 1, 0.5f, 1};
		PIXEL(10, 10, {p.r * d.r + 0.5f * p.r + 0.25f * d.r + 0.1f, p.g * d.g + 0.5f * p.g + 0.25f * d.g + 0.1f,
			       p.b * d.b + 0.5f * p.b + 0.25f * d.b + 0.1f, min(p.a * d.a + 0.5f * p.a + 0.25f * d.a + 0.1f, 1.0f)});
		PIXEL(10, 40, {0.225f, 0.35f, 0.225f, 0.35f});
	}
	set(e, D2D1_ARITHMETICCOMPOSITE_PROP_COEFFICIENTS, D2D1::Vector4F(0, 0, 1, 0));
	BOUNDS(e, 0, 0, 32, 48);
	set(e, D2D1_ARITHMETICCOMPOSITE_PROP_COEFFICIENTS, D2D1::Vector4F(0, 0, 0, 0));
	BOUNDS(e, 0, 0, 0, 0);
	e->Release();

	name = "point specular";
	{
		ID2D1Bitmap1 *flat = bitmap(48, 48, {1, 1, 1, 1});

		e = effect(CLSID_D2D1PointSpecular, flat);
		set(e, D2D1_POINTSPECULAR_PROP_LIGHT_POSITION, D2D1::Vector3F(24, 24, 11));
		set(e, D2D1_POINTSPECULAR_PROP_SPECULAR_EXPONENT, 4.0f);
		set(e, D2D1_POINTSPECULAR_PROP_COLOR, D2D1::Vector3F(1, 0.5f, 0));
		BOUNDS(e, 0, 0, 48, 48);
		begin(0, 0, 0, 0);
		draw(e);
		end(S_OK, __LINE__);
		for (int x = 1; x < 47; x += 5) {
			/* the angle between the normal and the vector in the middle is half of the light's */
			float angle = atan2f(hypotf(x + 0.5f - 24, 0.5f), 10) / 2, f = powf(cosf(angle), 4);
			PIXEL(x, 24, {f, f * 0.5f, 0, f}, 3);
		}
		e->Release();
		flat->Release();
	}
	other->Release();
	image->Release();
}

static void test_graph(void)
{
	colour red = {1, 0, 0, 1}, half = {0.5f, 0, 0, 0.5f};
	ID2D1Bitmap1 *image = bitmap(16, 16, red), *large = bitmap(16, 16, red, 48.0f);
	ID2D1Effect *crop = effect(CLSID_D2D1Crop, image), *flood = effect(CLSID_D2D1Flood);
	ID2D1Effect *first, *second;
	ID2D1Image *output;
	D2D1_RECT_F r;
	const char *name;
	HRESULT hr;

	name = "soft crop";
	set(crop, D2D1_CROP_PROP_RECT, D2D1::RectF(2.5f, 4, 10.25f, 12));
	BOUNDS(crop, 2, 4, 11, 12);
	begin(0, 0, 0, 0);
	draw(crop);
	end(S_OK, __LINE__);
	PIXEL(2, 6, half);
	PIXEL(3, 6, red);
	PIXEL(10, 6, times(red, 0.25f));
	PIXEL(11, 6, none);
	PIXEL(5, 3, none);
	PIXEL(5, 11, red);
	PIXEL(5, 12, none);

	/* The rectangle's corner is what the offset is for. */
	name = "rectangle and offset";
	set(crop, D2D1_CROP_PROP_RECT, D2D1::RectF(4, 4, 12, 12));
	r = D2D1::RectF(2, 0, 10, 10);
	begin(0, 0, 0, 0);
	draw(crop, 20, 30, &r);
	end(S_OK, __LINE__);
	PIXEL(21, 34, none);
	PIXEL(22, 33, none);
	PIXEL(22, 34, red);
	PIXEL(27, 39, red);
	PIXEL(28, 39, none);
	PIXEL(27, 40, none);

	name = "infinite image";
	set(flood, D2D1_FLOOD_PROP_COLOR, D2D1::Vector4F(0.5f, 0, 0, 0.5f));
	begin(0, 0, 0, 0);
	context->SetTransform(D2D1::Matrix3x2F::Rotation(30));
	draw(flood);
	end(S_OK, __LINE__);
	PIXEL(0, 0, half);
	PIXEL(63, 63, half);
	PIXEL(0, 63, half);

	/* 2^24 ways through the graph */
	name = "shared inputs";
	first = flood;
	first->AddRef();
	for (int i = 0; i < 24; i++) {
		second = effect(CLSID_D2D1ArithmeticComposite);
		set(second, D2D1_ARITHMETICCOMPOSITE_PROP_COEFFICIENTS, D2D1::Vector4F(0, 0.25f, 0.75f, 0));
		second->SetInputEffect(0, first);
		second->SetInputEffect(1, first);
		first->Release();
		first = second;
	}
	begin(0, 0, 0, 0);
	draw(first);
	end(S_OK, __LINE__);
	PIXEL(20, 20, half, 5);
	first->Release();

	name = "units";
	begin(0, 0, 0, 0);
	context->SetDpi(192, 192);
	set(crop, D2D1_CROP_PROP_RECT, D2D1::RectF(4, 4, 12, 12));
	BOUNDS(crop, 4, 4, 12, 12);
	draw(crop, 8, 8);
	end(S_OK, __LINE__);
	PIXEL(23, 24, none);
	PIXEL(24, 23, none);
	PIXEL(24, 24, red);
	PIXEL(39, 39, red);
	PIXEL(40, 39, none);
	begin(0, 0, 0, 0);
	crop->SetInput(0, large);
	set(crop, D2D1_CROP_PROP_RECT, D2D1::RectF(4, 4, 100, 100));
	BOUNDS(crop, 4, 4, 32, 32);
	draw(crop, 0, 0);
	end(S_OK, __LINE__);
	PIXEL(3, 4, none);
	PIXEL(4, 4, red);
	PIXEL(31, 31, red);
	PIXEL(32, 31, none);

	name = "errors";
	crop->SetInput(0, NULL);
	crop->GetOutput(&output);
	hr = context->GetImageLocalBounds(output, &r);
	CHECK(hr == D2DERR_INVALID_GRAPH_CONFIGURATION, "hr %#lx", hr);
	begin(0, 0, 0, 0);
	draw(crop);
	end(D2DERR_INVALID_GRAPH_CONFIGURATION, __LINE__);
	first = effect(CLSID_D2D1Crop, output);
	crop->SetInputEffect(0, first);
	begin(0, 0, 0, 0);
	draw(crop);
	end(D2DERR_CYCLIC_GRAPH, __LINE__);
	crop->SetInput(0, NULL);
	first->Release();
	output->Release();

	flood->Release();
	crop->Release();
	large->Release();
	image->Release();
}

int main(void)
{
	HRESULT hr;

	hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&factory);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr == S_OK && create_device()) {
		RUN(test_composite);
		RUN(test_blend);
		RUN(test_blur);
		RUN(test_transforms);
		RUN(test_colours);
		RUN(test_graph);
	}
	return finish("d2effect");
}
