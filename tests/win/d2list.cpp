// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Direct2D command lists: recording, drawing them as images, as inputs of
 * effects and with brushes. Also image brushes, meshes and opacity masks.
 * Mostly the same scene gets drawn directly and through a list.
 */
#define INITGUID
#include <windows.h>
#include <dwrite.h>
#include <d2d1effects.h>
#include <wincodec.h>
#include "d2dutil.h"

static IDWriteTextFormat *text_format;
static UINT32 reference[SIZE][SIZE];

typedef D2D1::Matrix3x2F M;

static ID2D1CommandList *new_list(void)
{
	ID2D1CommandList *list = NULL;
	HRESULT hr = context->CreateCommandList(&list);

	CHECK(hr == S_OK, "hr %#lx", hr);
	return list;
}

/* Compares the target with the reference. */
static void compare(const char *name, int line, int limit = 1)
{
	int count = 0, fx = 0, fy = 0, most = 0;

	for (int y = 0; y < SIZE; y++)
		for (int x = 0; x < SIZE; x++)
			for (int i = 0; i < 32; i += 8) {
				int d = abs((int)(image[y][x] >> i & 0xff) - (int)(reference[y][x] >> i & 0xff));
				if (d > limit && !count++) {
					fx = x;
					fy = y;
				}
				most = max(most, d);
			}
	CHECK(!count, "line %d, %s: %d values differ by up to %d, first at %d,%d: got %08x, want %08x",
	      line, name, count, most, fx, fy, image[fy][fx], reference[fy][fx]);
}

static bool is_blank(void)
{
	for (int y = 0; y < SIZE; y++)
		for (int x = 0; x < SIZE; x++)
			if (image[y][x] != image[0][0])
				return false;
	return true;
}

static ID2D1Bitmap1 *small_bitmap(UINT width, UINT height, D2D1_BITMAP_OPTIONS options, const UINT32 *data,
				  float dpi = 96.0f, D2D1_ALPHA_MODE alpha = D2D1_ALPHA_MODE_PREMULTIPLIED)
{
	D2D1_BITMAP_PROPERTIES1 properties = D2D1::BitmapProperties1(options,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, alpha), dpi, dpi);
	ID2D1Bitmap1 *bitmap = NULL;
	HRESULT hr = context->CreateBitmap(D2D1::SizeU(width, height), data, width * 4, &properties, &bitmap);

	CHECK(hr == S_OK, "hr %#lx", hr);
	return bitmap;
}

/* Two rows with three pixels: red, green, blue; white, black, half transparent red */
static const UINT32 six[] = {0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff, 0xff000000, 0x80800000};

static colour six_colour(int x, int y)
{
	UINT32 p = six[y * 3 + x];
	colour c = {((p >> 16) & 0xff) / 255.0f, ((p >> 8) & 0xff) / 255.0f, (p & 0xff) / 255.0f, (p >> 24) / 255.0f};
	return c;
}

static void test_state(void)
{
	colour red = {1, 0, 0, 1}, white = {1, 1, 1, 1};
	ID2D1CommandList *list, *other;
	ID2D1DeviceContext *context2;
	ID2D1Device *device2;
	IDXGIDevice *dxgi_device;
	ID3D11Device *d3d_device;
	const char *name;
	ID2D1Image *object;
	HRESULT hr;

	/* The device context tells when it isn't in the right state. */
	hr = context->Flush();
	CHECK(hr == (HRESULT)D2DERR_WRONG_STATE, "hr %#lx", hr);
	hr = context->EndDraw();
	CHECK(hr == (HRESULT)D2DERR_WRONG_STATE, "hr %#lx", hr);
	context->SetTarget(target);
	context->BeginDraw();
	hr = context->Flush();
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = context->EndDraw();
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = context->Flush();
	CHECK(hr == (HRESULT)D2DERR_WRONG_STATE, "hr %#lx", hr);

	name = "a list that becomes the target while drawing";
	begin(1, 1, 1, 1);
	list = new_list();
	context->SetTarget(list);
	context->GetTarget(&object);
	CHECK(object == list, "%p, %p", object, list);
	object->Release();
	context->FillRectangle(D2D1::RectF(8, 8, 24, 24), brush(1, 0, 0, 1));
	hr = list->Close();
	CHECK(hr == S_OK, "hr %#lx", hr);
	context->GetTarget(&object);
	CHECK(!object, "%p", object);
	context->SetTarget(target);
	context->DrawImage(list);
	end(S_OK, __LINE__);
	PIXEL(10, 10, red);
	PIXEL(30, 30, white);
	hr = list->Close();
	CHECK(hr == (HRESULT)D2DERR_WRONG_STATE, "hr %#lx", hr);

	name = "a closed list can't be the target";
	begin(1, 1, 1, 1);
	context->SetTarget(list);
	end(D2DERR_WRONG_STATE, __LINE__);
	begin(1, 1, 1, 1);
	context->DrawImage(list);
	end(S_OK, __LINE__);
	PIXEL(10, 10, red);
	list->Release();

	name = "lists that are still open can't be drawn";
	list = new_list();
	begin(1, 1, 1, 1);
	context->DrawImage(list);
	end(D2DERR_WRONG_STATE, __LINE__);
	hr = list->Close();
	CHECK(hr == S_OK, "hr %#lx", hr);
	begin(1, 1, 1, 1);
	context->DrawImage(list);
	end(S_OK, __LINE__);
	PIXEL(10, 10, white);
	list->Release();

	/* An error while recording sticks to the list. */
	list = new_list();
	context->SetTarget(list);
	context->BeginDraw();
	context->FillRectangle(D2D1::RectF(8, 8, 24, 24), brush(1, 0, 0, 1));
	context->PopLayer();
	hr = context->EndDraw();
	CHECK(FAILED(hr), "hr %#lx", hr);
	context->SetTarget(target);
	CHECK(FAILED(list->Close()), "no error");
	begin(1, 1, 1, 1);
	context->DrawImage(list);
	hr = context->EndDraw();
	CHECK(FAILED(hr), "hr %#lx", hr);
	list->Release();

	name = "drawing in two steps";
	list = new_list();
	context->SetTarget(list);
	context->SetTransform(M::Translation(8, 0));
	context->BeginDraw();
	context->FillRectangle(D2D1::RectF(0, 0, 8, 8), brush(1, 0, 0, 1));
	hr = context->EndDraw();
	CHECK(hr == S_OK, "hr %#lx", hr);
	context->SetTransform(M::Translation(32, 0));
	context->BeginDraw();
	context->FillRectangle(D2D1::RectF(0, 0, 8, 8), brush(0, 1, 0, 1));
	hr = context->EndDraw();
	CHECK(hr == S_OK, "hr %#lx", hr);
	context->SetTarget(NULL);
	hr = list->Close();
	CHECK(hr == S_OK, "hr %#lx", hr);
	begin(1, 1, 1, 1);
	context->DrawImage(list);
	end(S_OK, __LINE__);
	PIXEL(4, 4, white);
	PIXEL(12, 4, red);
	PIXEL(20, 4, white);
	PIXEL(36, 4, {0, 1, 0, 1});

	/* Lists belong to a device. */
	hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
			       NULL, 0, D3D11_SDK_VERSION, &d3d_device, NULL, NULL);
	CHECK(hr == S_OK, "hr %#lx", hr);
	d3d_device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_device);
	hr = factory->CreateDevice(dxgi_device, &device2);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = device2->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &context2);
	CHECK(hr == S_OK, "hr %#lx", hr);
	other = new_list();
	context2->SetTarget(other);
	context2->GetTarget(&object);
	CHECK(!object, "%p", object);
	other->Release();
	context2->Release();
	device2->Release();
	dxgi_device->Release();
	d3d_device->Release();
	list->Release();
	context->SetTarget(target);
}

/* Scenes: they set transforms with put(), so that they can be drawn with another transform around them. */
static M outer;

static void put(const M &m)
{
	context->SetTransform(m * outer);
}

static ID2D1LinearGradientBrush *gradient(float x0, float y0, float x1, float y1)
{
	D2D1_GRADIENT_STOP stops[2] = {{0.0f, D2D1::ColorF(1, 0, 0, 1)}, {1.0f, D2D1::ColorF(0, 0, 1, 0.5f)}};
	ID2D1GradientStopCollection *collection;
	ID2D1LinearGradientBrush *ret = NULL;
	ID2D1RenderTarget *rt = context;

	rt->CreateGradientStopCollection(stops, 2, &collection);
	rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1)),
				      collection, &ret);
	collection->Release();
	return ret;
}

static void scene_shapes(void)
{
	ID2D1LinearGradientBrush *g = gradient(0, 0, 30, 10);
	ID2D1EllipseGeometry *ellipse;

	put(M::Identity());
	context->FillRectangle(D2D1::RectF(4, 4, 20, 12), brush(1, 0, 0, 1));
	put(M::Translation(20, 6));
	context->FillEllipse(D2D1::Ellipse(D2D1::Point2F(10, 10), 9, 6), g);
	put(M::Rotation(20) * M::Translation(10, 24));
	context->DrawRectangle(D2D1::RectF(0, 0, 20, 10), brush(0, 0.5f, 0, 0.5f), 3.0f);
	context->DrawLine(D2D1::Point2F(0, 0), D2D1::Point2F(20, 10), brush(0, 0, 1, 1), 2.0f);
	factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(8, 8), 8, 5), &ellipse);
	put(M::Translation(30, 30));
	context->DrawGeometry(ellipse, g, 4.0f);
	context->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(2, 18, 22, 28), 4, 3), brush(1, 0, 1, 0.7f));
	/* The brush may change afterwards. */
	brush(0, 0, 0, 0);
	ellipse->Release();
	g->Release();
}

static void scene_clips(void)
{
	D2D1_LAYER_PARAMETERS1 params = D2D1::LayerParameters1(D2D1::InfiniteRect(), NULL,
			D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), 0.5f, NULL, D2D1_LAYER_OPTIONS1_NONE);
	ID2D1EllipseGeometry *ellipse;
	ID2D1Layer *layer;

	put(M::Translation(3, 5));
	context->PushAxisAlignedClip(D2D1::RectF(2, 2, 30, 20), D2D1_ANTIALIAS_MODE_ALIASED);
	put(M::Rotation(30) * M::Translation(20, 0));
	context->FillRectangle(D2D1::RectF(0, 0, 40, 40), brush(1, 0, 0, 1));
	put(M::Identity());
	context->PushAxisAlignedClip(D2D1::RectF(0, 0, 14, 40), D2D1_ANTIALIAS_MODE_ALIASED);
	context->FillRectangle(D2D1::RectF(0, 0, 40, 40), brush(0, 1, 0, 0.5f));
	context->PopAxisAlignedClip();
	context->PopAxisAlignedClip();

	factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(40, 40), 16, 10), &ellipse);
	params.geometricMask = ellipse;
	context->CreateLayer(NULL, &layer);
	context->PushLayer(&params, layer);
	context->FillRectangle(D2D1::RectF(20, 20, 60, 42), brush(0, 0, 1, 1));
	context->FillRectangle(D2D1::RectF(38, 20, 60, 60), brush(1, 1, 0, 1));
	context->PopLayer();
	layer->Release();
	ellipse->Release();
}

static void scene_bitmaps(void)
{
	ID2D1Bitmap1 *bitmap = small_bitmap(3, 2, D2D1_BITMAP_OPTIONS_NONE, six);
	ID2D1BitmapBrush1 *tiles;

	put(M::Identity());
	context->DrawBitmap(bitmap, D2D1::RectF(2, 2, 32, 22), 0.8f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, NULL);
	put(M::Rotation(-15) * M::Translation(4, 40));
	context->DrawBitmap(bitmap, D2D1::RectF(0, 0, 30, 20), 1.0f, D2D1_INTERPOLATION_MODE_LINEAR,
			    D2D1::RectF(1, 0, 3, 1));
	put(M::Translation(40, 4));
	context->DrawImage(bitmap);
	context->DrawImage(bitmap, D2D1::Point2F(5, 5), D2D1::RectF(1, 0, 3, 2));
	context->CreateBitmapBrush(bitmap, D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_MIRROR,
				   D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR),
				   D2D1::BrushProperties(1.0f, M::Rotation(90) * M::Scale(2, 2)), &tiles);
	context->FillRectangle(D2D1::RectF(0, 20, 20, 50), tiles);
	/* These are references. */
	tiles->SetOpacity(0.0f);
	tiles->Release();
	bitmap->Release();
}

static void scene_text(void)
{
	put(M::Translation(2, 2));
	context->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
	context->DrawText(L"List", 4, text_format, D2D1::RectF(0, 0, 60, 60), brush(0, 0, 0, 1));
	put(M::Rotation(45) * M::Translation(30, 20));
	context->DrawText(L"Rot", 3, text_format, D2D1::RectF(0, 0, 60, 60), brush(0.5f, 0, 0, 1));
}

static void scene_blends(void)
{
	put(M::Identity());
	context->FillRectangle(D2D1::RectF(8, 8, 40, 40), brush(1, 0, 0, 0.5f));
	context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
	context->FillRectangle(D2D1::RectF(16, 16, 50, 30), brush(0, 1, 0, 0.25f));
	context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_ADD);
	context->FillRectangle(D2D1::RectF(20, 4, 30, 60), brush(0, 0, 1, 0.5f));
	context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
}

static void scene_clear(void)
{
	put(M::Identity());
	context->FillRectangle(D2D1::RectF(0, 0, 64, 64), brush(1, 0, 0, 1));
	context->PushAxisAlignedClip(D2D1::RectF(10, 10, 40, 40), D2D1_ANTIALIAS_MODE_ALIASED);
	context->Clear(D2D1::ColorF(0, 1, 0, 0.5f));
	context->PopAxisAlignedClip();
	context->PushAxisAlignedClip(D2D1::RectF(20, 20, 30, 60), D2D1_ANTIALIAS_MODE_ALIASED);
	context->Clear();
	context->PopAxisAlignedClip();
}

static const struct {
	const char *name;
	void (*draw)(void);
	bool plain;
} scenes[] = {
	{"shapes", scene_shapes, true},
	{"clips and layers", scene_clips, true},
	{"bitmaps", scene_bitmaps, true},
	{"text", scene_text, true},
	{"blend modes", scene_blends, false},
	{"clear", scene_clear, false},
};

static ID2D1CommandList *record(void (*draw)(void))
{
	ID2D1CommandList *list = new_list();
	HRESULT hr;

	outer = M::Identity();
	context->SetTarget(list);
	context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
	context->BeginDraw();
	draw();
	hr = context->EndDraw();
	CHECK(hr == S_OK, "hr %#lx", hr);
	context->SetTarget(target);
	hr = list->Close();
	CHECK(hr == S_OK, "hr %#lx", hr);
	return list;
}

/* The same drawing without a list, as a bitmap. */
static ID2D1Bitmap1 *rasterize(void (*draw)(void))
{
	ID2D1Bitmap1 *bitmap = small_bitmap(SIZE, SIZE, D2D1_BITMAP_OPTIONS_TARGET, NULL);
	HRESULT hr;

	outer = M::Identity();
	context->SetTarget(bitmap);
	context->BeginDraw();
	context->Clear();
	draw();
	hr = context->EndDraw();
	CHECK(hr == S_OK, "hr %#lx", hr);
	context->SetTarget(target);
	return bitmap;
}

static void test_scenes(void)
{
	static const struct {
		const char *name;
		M matrix;
	} transforms[] = {
		{"identity", M::Identity()},
		{"translation", M::Translation(7, -3)},
		{"scale", M::Scale(1.5f, 0.5f)},
		{"rotation", M::Rotation(90) * M::Translation(60, 0)},
		{"mirror", M(-1, 0, 0, 1, 64, 0)},
	};
	char name[80];

	for (size_t i = 0; i < sizeof(scenes) / sizeof(*scenes); i++) {
		ID2D1CommandList *list = record(scenes[i].draw);
		ID2D1Bitmap1 *bitmap = rasterize(scenes[i].draw);

		for (size_t t = 0; t < sizeof(transforms) / sizeof(*transforms); t++) {
			sprintf(name, "%s, %s", scenes[i].name, transforms[t].name);

			begin(0.5f, 0.8f, 0.9f, 1);
			if (scenes[i].plain) {
				outer = transforms[t].matrix;
				scenes[i].draw();
			} else {
				context->SetTransform(transforms[t].matrix);
				context->DrawImage(bitmap, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
			}
			end(S_OK, __LINE__);
			memcpy(reference, image, sizeof(image));
			CHECK(!is_blank(), "%s: nothing drawn", name);

			begin(0.5f, 0.8f, 0.9f, 1);
			context->SetTransform(transforms[t].matrix);
			context->DrawImage(list);
			end(S_OK, __LINE__);
			compare(name, __LINE__, scenes[i].plain ? 1 : 2);
		}
		list->Release();
		bitmap->Release();
	}
	outer = M::Identity();
}

/* Everything around the drawing of a list stays as it was. */
static void test_drawing_state(void)
{
	ID2D1CommandList *list = record(scene_blends);
	D2D1_DRAWING_STATE_DESCRIPTION1 before, after;
	ID2D1DrawingStateBlock1 *block;
	const char *name = "state";
	D2D1_TAG tag1, tag2;
	HRESULT hr;

	hr = factory->CreateDrawingStateBlock(NULL, NULL, &block);
	CHECK(hr == S_OK, "hr %#lx", hr);
	begin(1, 1, 1, 1);
	context->SetTags(5, 6);
	context->SetTransform(M::Translation(1, 2));
	context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
	context->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_ALIASED);
	context->PushAxisAlignedClip(D2D1::RectF(0, 0, 20, 20), D2D1_ANTIALIAS_MODE_ALIASED);
	context->SaveDrawingState(block);
	block->GetDescription(&before);
	context->DrawImage(list);
	context->SaveDrawingState(block);
	block->GetDescription(&after);
	CHECK(!memcmp(&before, &after, sizeof(before)), "different state");
	context->GetTags(&tag1, &tag2);
	CHECK(tag1 == 5 && tag2 == 6, "tags %d, %d", (int)tag1, (int)tag2);
	context->FillRectangle(D2D1::RectF(0, 0, 64, 64), brush(0, 0, 1, 1));
	context->PopAxisAlignedClip();
	context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
	context->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_DEFAULT);
	context->SetTags(0, 0);
	end(S_OK, __LINE__);
	PIXEL(10, 10, {0, 0, 1, 1});
	PIXEL(20, 21, {0, 0, 1, 1});
	PIXEL(22, 21, {1, 1, 1, 1});
	block->Release();
	list->Release();
}

static void test_images(void)
{
	static const D2D1_COMPOSITE_MODE modes[] = {
		D2D1_COMPOSITE_MODE_SOURCE_OVER, D2D1_COMPOSITE_MODE_DESTINATION_OVER, D2D1_COMPOSITE_MODE_SOURCE_IN,
		D2D1_COMPOSITE_MODE_DESTINATION_IN, D2D1_COMPOSITE_MODE_SOURCE_OUT, D2D1_COMPOSITE_MODE_DESTINATION_OUT,
		D2D1_COMPOSITE_MODE_SOURCE_ATOP, D2D1_COMPOSITE_MODE_DESTINATION_ATOP, D2D1_COMPOSITE_MODE_XOR,
		D2D1_COMPOSITE_MODE_PLUS, D2D1_COMPOSITE_MODE_SOURCE_COPY, D2D1_COMPOSITE_MODE_MASK_INVERT,
	};
	ID2D1Bitmap1 *bitmap = rasterize(scene_clips);
	ID2D1CommandList *list = record(scene_clips), *nested;
	D2D1_RECT_F source = D2D1::RectF(6, 8, 45, 38);
	D2D1_POINT_2F offset = D2D1::Point2F(11, 13);
	char name[60];
	HRESULT hr;

	for (size_t i = 0; i < sizeof(modes) / sizeof(*modes); i++) {
		for (int part = 0; part < 2; part++) {
			sprintf(name, "composite mode %d, part %d", modes[i], part);
			for (int j = 0; j < 2; j++) {
				ID2D1Image *object = j ? (ID2D1Image *)list : (ID2D1Image *)bitmap;

				begin(0.2f, 0.4f, 1, 0.8f);
				if (part)
					context->DrawImage(object, &offset, &source,
							   D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, modes[i]);
				else
					context->DrawImage(object, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, modes[i]);
				end(S_OK, __LINE__);
				if (!j)
					memcpy(reference, image, sizeof(image));
			}
			compare(name, __LINE__, 2);
		}
	}

	/* The image rectangle is no axis aligned clip then. */
	for (int j = 0; j < 2; j++) {
		begin(1, 1, 1, 1);
		context->SetTransform(M::Rotation(30) * M::Translation(20, 0));
		if (!j)
			context->SetTransform(M::Translation(5, 5) * M::Rotation(30) * M::Translation(20, 0));
		context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
		if (j)
			context->DrawImage(list, D2D1::Point2F(5, 5), D2D1::RectF(8, 8, 20, 20));
		else
			context->FillRectangle(D2D1::RectF(0, 0, 12, 12), brush(1, 0, 0, 1));
		context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
		end(S_OK, __LINE__);
		if (!j)
			memcpy(reference, image, sizeof(image));
	}
	/* Compare only where nothing of the picture can be seen outside of the part. */
	CHECK((image[4][50] & 0xffffff) == 0xffffff, "got %08x", image[4][50]);
	CHECK((image[60][60] & 0xffffff) == 0xffffff, "got %08x", image[60][60]);

	/* A list in a list */
	nested = new_list();
	context->SetTarget(nested);
	context->SetTransform(M::Translation(4, 4));
	context->BeginDraw();
	context->DrawImage(list, D2D1::Point2F(2, 3));
	context->EndDraw();
	context->SetTarget(target);
	hr = nested->Close();
	CHECK(hr == S_OK, "hr %#lx", hr);
	for (int j = 0; j < 2; j++) {
		begin(1, 1, 1, 1);
		context->SetTransform(M::Translation(1, 1));
		if (j)
			context->DrawImage(nested);
		else
			context->DrawImage(bitmap, D2D1::Point2F(6, 7), D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
		end(S_OK, __LINE__);
		if (!j)
			memcpy(reference, image, sizeof(image));
	}
	compare("nested", __LINE__, 2);
	nested->Release();

	/* A list that contains itself */
	nested = new_list();
	context->SetTarget(nested);
	context->SetTransform(M::Identity());
	context->BeginDraw();
	context->DrawImage(nested);
	context->EndDraw();
	context->SetTarget(target);
	hr = nested->Close();
	if (hr == S_OK) {
		begin(1, 1, 1, 1);
		context->DrawImage(nested);
		hr = context->EndDraw();
		CHECK(FAILED(hr), "hr %#lx", hr);
	}

	list->Release();
	bitmap->Release();
}

static void scene_one(void)
{
	context->SetTransform(M::Identity());
	context->FillRectangle(D2D1::RectF(10, 10, 20.5f, 30), brush(1, 0, 0, 1));
}

static void scene_pixels(void)
{
	context->SetTransform(M::Identity());
	context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
	context->FillRectangle(D2D1::RectF(10, 10, 20, 30), brush(1, 0, 0, 1));
	context->SetUnitMode(D2D1_UNIT_MODE_DIPS);
	context->FillRectangle(D2D1::RectF(2, 2, 4, 4), brush(0, 0, 1, 1));
}

static void test_dpi(void)
{
	colour red = {1, 0, 0, 1}, blue = {0, 0, 1, 1}, white = {1, 1, 1, 1};
	ID2D1CommandList *list = record(scene_one);
	const char *name = "a list in 192 dpi";

	begin(1, 1, 1, 1);
	context->SetDpi(192, 192);
	context->DrawImage(list);
	end(S_OK, __LINE__);
	PIXEL(19, 30, white);
	PIXEL(20, 20, red);
	PIXEL(40, 59, red);
	PIXEL(41, 59, white);
	PIXEL(40, 60, white);

	name = "with an offset";
	begin(1, 1, 1, 1);
	context->SetDpi(192, 192);
	context->SetTransform(M::Translation(1, 1));
	context->DrawImage(list, D2D1::Point2F(-5, -5));
	end(S_OK, __LINE__);
	PIXEL(11, 12, white);
	PIXEL(12, 12, red);
	PIXEL(32, 51, red);
	PIXEL(33, 51, white);
	list->Release();

	name = "units";
	list = record(scene_pixels);
	begin(1, 1, 1, 1);
	context->SetDpi(192, 192);
	context->DrawImage(list);
	end(S_OK, __LINE__);
	PIXEL(10, 10, red);
	PIXEL(19, 29, red);
	PIXEL(20, 10, white);
	PIXEL(3, 4, white);
	PIXEL(4, 4, blue);
	PIXEL(7, 7, blue);
	PIXEL(8, 8, white);

	name = "units with an offset";
	begin(1, 1, 1, 1);
	context->SetDpi(192, 192);
	context->DrawImage(list, D2D1::Point2F(4, 0));
	end(S_OK, __LINE__);
	PIXEL(17, 10, white);
	PIXEL(18, 10, red);
	PIXEL(27, 29, red);
	PIXEL(28, 10, white);
	PIXEL(12, 4, blue);
	PIXEL(15, 7, blue);
	PIXEL(16, 7, white);
	list->Release();
}

static void check_bounds(int line, ID2D1Image *object, float left, float top, float right, float bottom)
{
	D2D1_RECT_F r = {1, 2, 3, 4};
	HRESULT hr = context->GetImageLocalBounds(object, &r);

	CHECK(hr == S_OK, "line %d: hr %#lx", line, hr);
	CHECK(r.left == left && r.top == top && r.right == right && r.bottom == bottom,
	      "line %d: got %g,%g-%g,%g, want %g,%g-%g,%g", line, r.left, r.top, r.right, r.bottom,
	      left, top, right, bottom);
}

static void scene_bounds(void)
{
	ID2D1EllipseGeometry *ellipse;

	context->SetTransform(M::Translation(10, 10));
	context->DrawRectangle(D2D1::RectF(0, 0, 20, 10), brush(1, 0, 0, 1), 4.0f);
	context->PushAxisAlignedClip(D2D1::RectF(0, 0, 30, 12), D2D1_ANTIALIAS_MODE_ALIASED);
	context->SetTransform(M::Identity());
	factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(40, 10), 20, 20), &ellipse);
	context->FillGeometry(ellipse, brush(1, 0, 0, 1));
	ellipse->Release();
	context->PopAxisAlignedClip();
}

static void scene_line(void)
{
	context->SetTransform(M::Scale(2, 1));
	context->DrawLine(D2D1::Point2F(5, 10), D2D1::Point2F(20, 10), brush(1, 0, 0, 1), 4.0f);
}

static void scene_bitmap_bounds(void)
{
	ID2D1Bitmap1 *bitmap = small_bitmap(3, 2, D2D1_BITMAP_OPTIONS_NONE, six);

	context->SetTransform(M::Translation(5, 6));
	context->DrawBitmap(bitmap);
	context->DrawImage(bitmap, D2D1::Point2F(10, 0), D2D1::RectF(1, 1, 9, 9));
	bitmap->Release();
}

static void scene_layer_bounds(void)
{
	D2D1_LAYER_PARAMETERS1 params = D2D1::LayerParameters1(D2D1::RectF(5, 5, 30, 25), NULL,
			D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), 0.5f, NULL, D2D1_LAYER_OPTIONS1_NONE);

	context->SetTransform(M::Identity());
	context->PushLayer(&params, NULL);
	context->Clear(D2D1::ColorF(1, 0, 0, 1));
	context->PopLayer();
}

static void scene_nothing(void)
{
}

static void test_bounds(void)
{
	ID2D1CommandList *list;

	context->SetDpi(96, 96);
	list = record(scene_one);
	check_bounds(__LINE__, list, 10, 10, 21, 30);
	context->SetDpi(192, 192);
	check_bounds(__LINE__, list, 10, 10, 20.5f, 30);
	context->SetDpi(96, 96);
	list->Release();
	list = record(scene_bounds);
	check_bounds(__LINE__, list, 8, 8, 40, 22);
	list->Release();
	list = record(scene_line);
	check_bounds(__LINE__, list, 10, 8, 40, 12);
	list->Release();
	list = record(scene_bitmap_bounds);
	check_bounds(__LINE__, list, 5, 6, 17, 8);
	list->Release();
	list = record(scene_layer_bounds);
	check_bounds(__LINE__, list, 5, 5, 30, 25);
	list->Release();
	list = record(scene_nothing);
	check_bounds(__LINE__, list, 0, 0, 0, 0);
	list->Release();
}

static void test_effects(void)
{
	static const struct {
		const char *name;
		const CLSID *id;
	} effects[] = {
		{"blur", &CLSID_D2D1GaussianBlur},
		{"saturation", &CLSID_D2D1Saturation},
		{"transform", &CLSID_D2D12DAffineTransform},
	};
	ID2D1Effect *effect;
	char name[80];
	HRESULT hr;

	for (size_t e = 0; e < sizeof(effects) / sizeof(*effects); e++) {
		hr = context->CreateEffect(*effects[e].id, &effect);
		CHECK(hr == S_OK, "hr %#lx", hr);
		if (e == 0)
			hr = effect->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 2.0f);
		else if (e == 1)
			hr = effect->SetValue(0, 0.25f);
		else
			hr = effect->SetValue(D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX, M::Translation(3, 4));
		CHECK(hr == S_OK, "hr %#lx", hr);

		for (size_t i = 0; i < sizeof(scenes) / sizeof(*scenes); i++) {
			ID2D1CommandList *list = record(scenes[i].draw);
			ID2D1Bitmap1 *bitmap = rasterize(scenes[i].draw);

			/* What is outside of the bitmap can be seen with lists. */
			for (int j = 0; j < 2; j++) {
				effect->SetInput(0, j ? (ID2D1Image *)list : (ID2D1Image *)bitmap);
				begin(1, 1, 1, 1);
				context->PushAxisAlignedClip(D2D1::RectF(6, 6, 50, 50), D2D1_ANTIALIAS_MODE_ALIASED);
				context->DrawImage(effect);
				context->PopAxisAlignedClip();
				end(S_OK, __LINE__);
				if (!j)
					memcpy(reference, image, sizeof(image));
			}
			sprintf(name, "%s of %s", effects[e].name, scenes[i].name);
			compare(name, __LINE__, 3);
			CHECK(!is_blank(), "%s: nothing drawn", name);
			effect->SetInput(0, NULL);
			list->Release();
			bitmap->Release();
		}
		effect->Release();
	}

	/* Bounds follow the input. */
	hr = context->CreateEffect(CLSID_D2D1Saturation, &effect);
	CHECK(hr == S_OK, "hr %#lx", hr);
	ID2D1CommandList *list = record(scene_one);
	effect->SetInput(0, list);
	ID2D1Image *output;
	effect->GetOutput(&output);
	check_bounds(__LINE__, output, 10, 10, 21, 30);
	output->Release();
	list->Release();
	effect->Release();
}

static ID2D1ImageBrush *image_brush(ID2D1Image *object, const D2D1_RECT_F &source,
				    D2D1_EXTEND_MODE x = D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE y = D2D1_EXTEND_MODE_CLAMP,
				    const M &transform = M::Identity(), float opacity = 1.0f)
{
	ID2D1ImageBrush *ret = NULL;
	HRESULT hr = context->CreateImageBrush(object, D2D1::ImageBrushProperties(source, x, y,
					       D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR),
					       D2D1::BrushProperties(opacity, transform), &ret);

	CHECK(hr == S_OK, "hr %#lx", hr);
	return ret;
}

static int wrap(int v, int n)
{
	return (v % n + n) % n;
}

static int mirror(int v, int n)
{
	v = wrap(v, 2 * n);
	return v < n ? v : 2 * n - 1 - v;
}

static void test_image_brushes(void)
{
	colour white = {1, 1, 1, 1}, red = {1, 0, 0, 1};
	ID2D1Bitmap1 *bitmap = small_bitmap(3, 2, D2D1_BITMAP_OPTIONS_NONE, six);
	ID2D1CommandList *list;
	D2D1_RECT_F source;
	ID2D1ImageBrush *b;
	ID2D1Effect *effect;
	ID2D1Image *output;
	const char *name;
	HRESULT hr;

	name = "a whole bitmap, repeated";
	b = image_brush(bitmap, D2D1::RectF(0, 0, 3, 2), D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_MIRROR);
	begin(1, 1, 1, 1);
	context->FillRectangle(D2D1::RectF(0, 0, 64, 64), b);
	end(S_OK, __LINE__);
	for (int i = 0; i < 40; i++)
		PIXEL(i * 7 % 64, i * 5 % 64, over(six_colour(wrap(i * 7 % 64, 3), mirror(i * 5 % 64, 2)), white));
	b->Release();

	name = "a part of a bitmap";
	b = image_brush(bitmap, D2D1::RectF(1, 0, 3, 2), D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_CLAMP,
			M::Scale(4, 4) * M::Translation(8, 8));
	begin(1, 1, 1, 1);
	context->FillRectangle(D2D1::RectF(0, 0, 64, 64), b);
	end(S_OK, __LINE__);
	for (int i = 0; i < 40; i++) {
		int x = i * 7 % 64, y = i * 5 % 64;
		PIXEL(x, y, over(six_colour(1 + wrap((x >> 2) - 2, 2), min(max((y >> 2) - 2, 0), 1)), white));
	}
	source = D2D1::RectF(0, 1, 1, 2);
	b->SetSourceRectangle(&source);
	begin(1, 0, 0, 1);
	context->FillRectangle(D2D1::RectF(0, 0, 32, 64), b);
	end(S_OK, __LINE__);
	PIXEL(1, 1, white);
	PIXEL(30, 60, white);
	PIXEL(33, 1, red);
	b->Release();

	name = "more than the bitmap";
	b = image_brush(bitmap, D2D1::RectF(-1, -1, 4, 3), D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
			M::Scale(4, 4));
	begin(1, 1, 1, 1);
	context->FillRectangle(D2D1::RectF(0, 0, 64, 64), b);
	end(S_OK, __LINE__);
	for (int i = 0; i < 40; i++) {
		int x = i * 7 % 64, y = i * 5 % 64, u = wrap(x >> 2, 5) - 1, v = wrap(y >> 2, 4) - 1;
		PIXEL(x, y, u >= 0 && u < 3 && v >= 0 && v < 2 ? over(six_colour(u, v), white) : white);
	}
	b->Release();

	name = "a turned brush";
	b = image_brush(bitmap, D2D1::RectF(0, 0, 3, 2), D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
			M::Scale(8, 8) * M::Rotation(90) * M::Translation(16, 0), 0.5f);
	begin(1, 1, 1, 1);
	context->FillRectangle(D2D1::RectF(0, 0, 16, 24), b);
	end(S_OK, __LINE__);
	for (int y = 0; y < 3; y++)
		for (int x = 0; x < 2; x++)
			PIXEL(x * 8 + 4, y * 8 + 4, over(times(six_colour(y, 1 - x), 0.5f), white));
	b->Release();

	/* Bitmap brushes do the same. */
	name = "a turned bitmap brush";
	ID2D1BitmapBrush1 *bb;
	hr = context->CreateBitmapBrush(bitmap, D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
					D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR), D2D1::BrushProperties(1.0f,
					M::Scale(8, 8) * M::Rotation(90) * M::Translation(16, 0)), &bb);
	CHECK(hr == S_OK, "hr %#lx", hr);
	begin(1, 1, 1, 1);
	context->FillRectangle(D2D1::RectF(0, 0, 16, 24), bb);
	end(S_OK, __LINE__);
	for (int y = 0; y < 3; y++)
		for (int x = 0; x < 2; x++)
			PIXEL(x * 8 + 4, y * 8 + 4, over(six_colour(y, 1 - x), white));
	bb->Release();

	name = "no image";
	b = image_brush(NULL, D2D1::RectF(0, 0, 3, 2));
	begin(1, 1, 1, 1);
	context->FillRectangle(D2D1::RectF(0, 0, 64, 64), b);
	end(S_OK, __LINE__);
	PIXEL(1, 1, white);
	b->Release();

	name = "a list, repeated";
	list = record(scene_one);
	b = image_brush(list, D2D1::RectF(5, 5, 25, 35), D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP);
	begin(1, 1, 1, 1);
	context->FillRectangle(D2D1::RectF(0, 0, 64, 64), b);
	end(S_OK, __LINE__);
	PIXEL(4, 10, white);
	PIXEL(5, 5, red);
	PIXEL(14, 24, red);
	PIXEL(16, 10, white);
	PIXEL(14, 25, white);
	PIXEL(24, 34, white);
	PIXEL(25, 35, red);
	PIXEL(54, 54, red);
	b->Release();

	/* Lists are drawn in the resolution of the target. */
	name = "an enlarged list";
	b = image_brush(list, D2D1::RectF(10, 10, 21, 30), D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
			M::Scale(2, 2));
	begin(1, 1, 1, 1);
	context->SetTransform(M::Translation(4, 4));
	context->FillRectangle(D2D1::RectF(0, 0, 60, 60), b);
	end(S_OK, __LINE__);
	PIXEL(3, 10, white);
	PIXEL(4, 4, red);
	PIXEL(24, 10, red);
	PIXEL(25, 10, white);
	b->Release();

	name = "a list in 192 dpi";
	b = image_brush(list, D2D1::RectF(10, 10, 21, 30));
	begin(1, 1, 1, 1);
	context->SetDpi(192, 192);
	context->FillRectangle(D2D1::RectF(0, 0, 32, 32), b);
	end(S_OK, __LINE__);
	PIXEL(0, 0, red);
	PIXEL(20, 10, red);
	PIXEL(21, 10, white);
	b->Release();

	name = "a huge source rectangle";
	b = image_brush(list, D2D1::RectF(0, 0, 100000, 100000));
	begin(1, 1, 1, 1);
	context->FillRectangle(D2D1::RectF(0, 0, 64, 64), b);
	end(S_OK, __LINE__);
	PIXEL(9, 10, white);
	PIXEL(10, 10, red);
	PIXEL(19, 29, red);
	PIXEL(22, 29, white);
	PIXEL(12, 31, white);
	b->Release();

	/* As the brush of an outline, and as an opacity brush */
	name = "outline";
	b = image_brush(list, D2D1::RectF(0, 0, 64, 64));
	begin(1, 1, 1, 1);
	context->DrawRectangle(D2D1::RectF(12, 5, 40, 40), b, 4.0f);
	end(S_OK, __LINE__);
	PIXEL(11, 20, red);
	PIXEL(13, 20, red);
	PIXEL(15, 20, white);
	PIXEL(11, 5, white);
	name = "layer opacity";
	begin(1, 1, 1, 1);
	context->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), NULL, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
			   D2D1::IdentityMatrix(), 1.0f, b, D2D1_LAYER_OPTIONS1_NONE), NULL);
	context->Clear(D2D1::ColorF(0, 0, 1, 1));
	context->PopLayer();
	end(S_OK, __LINE__);
	PIXEL(9, 10, white);
	PIXEL(10, 10, {0, 0, 1, 1});
	PIXEL(19, 29, {0, 0, 1, 1});
	PIXEL(22, 29, white);
	b->Release();

	name = "an effect";
	hr = context->CreateEffect(CLSID_D2D1Flood, &effect);
	CHECK(hr == S_OK, "hr %#lx", hr);
	effect->SetValue(D2D1_FLOOD_PROP_COLOR, D2D1::Vector4F(0, 0.5f, 0, 0.5f));
	effect->GetOutput(&output);
	b = image_brush(output, D2D1::RectF(0, 0, 10, 10));
	begin(1, 1, 1, 1);
	context->FillRectangle(D2D1::RectF(0, 0, 32, 64), b);
	end(S_OK, __LINE__);
	PIXEL(1, 1, {0.5f, 1, 0.5f, 1});
	PIXEL(31, 63, {0.5f, 1, 0.5f, 1});
	PIXEL(32, 1, white);
	b->Release();
	output->Release();
	effect->Release();

	list->Release();
	bitmap->Release();
}

static void test_meshes(void)
{
	static const D2D1_TRIANGLE triangles[] = {
		{{10, 10}, {40, 10}, {10, 40}},
		{{60, 60}, {60, 40}, {40, 60}},
	};
	colour white = {1, 1, 1, 1}, red = {1, 0, 0, 1};
	ID2D1TessellationSink *sink;
	ID2D1CommandList *list;
	const char *name;
	ID2D1Mesh *mesh;
	HRESULT hr;

	hr = context->CreateMesh(&mesh);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = mesh->Open(&sink);
	CHECK(hr == S_OK, "hr %#lx", hr);
	sink->AddTriangles(triangles, 2);
	hr = sink->Close();
	CHECK(hr == S_OK, "hr %#lx", hr);
	sink->Release();

	name = "with antialiasing";
	begin(1, 1, 1, 1);
	context->FillMesh(mesh, brush(1, 0, 0, 1));
	end(D2DERR_WRONG_STATE, __LINE__);

	for (int i = 0; i < 2; i++) {
		name = i ? "in a list" : "mesh";
		list = new_list();
		begin(1, 1, 1, 1);
		if (i)
			context->SetTarget(list);
		context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
		context->SetTransform(M::Translation(2, 0));
		context->FillMesh(mesh, brush(1, 0, 0, 1));
		if (i) {
			hr = list->Close();
			CHECK(hr == S_OK, "hr %#lx", hr);
			context->SetTarget(target);
			context->SetTransform(M::Identity());
			check_bounds(__LINE__, list, 12, 10, 62, 60);
			context->DrawImage(list);
		}
		context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
		end(S_OK, __LINE__);
		PIXEL(11, 11, white);
		PIXEL(13, 11, red);
		PIXEL(38, 11, red);
		PIXEL(13, 36, red);
		PIXEL(35, 35, white);
		PIXEL(60, 58, red);
		PIXEL(46, 58, red);
		PIXEL(46, 42, white);
		list->Release();
	}
	mesh->Release();
}

static void test_masks(void)
{
	static const UINT32 alpha[4] = {0xffffffff, 0, 0x80808080, 0xffffffff};
	ID2D1Bitmap1 *mask = small_bitmap(2, 2, D2D1_BITMAP_OPTIONS_NONE, alpha);
	colour white = {1, 1, 1, 1}, red = {1, 0, 0, 1};
	ID2D1RenderTarget *rt = context;
	ID2D1CommandList *list;
	const char *name;
	HRESULT hr;

	name = "with antialiasing";
	begin(1, 1, 1, 1);
	context->FillOpacityMask(mask, brush(1, 0, 0, 1));
	end(D2DERR_WRONG_STATE, __LINE__);

	for (int i = 0; i < 2; i++) {
		name = i ? "in a list" : "mask";
		list = new_list();
		begin(1, 1, 1, 1);
		if (i)
			context->SetTarget(list);
		context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
		context->FillOpacityMask(mask, brush(1, 0, 0, 1), D2D1::RectF(0, 0, 32, 32));
		context->SetTransform(M::Translation(40, 40));
		rt->FillOpacityMask(mask, brush(1, 0, 0, 1), D2D1_OPACITY_MASK_CONTENT_GRAPHICS,
				    D2D1::RectF(0, 0, 16, 16), D2D1::RectF(0, 0, 1, 1));
		context->SetTransform(M::Translation(0, 60));
		context->FillOpacityMask(mask, brush(1, 0, 0, 1));
		if (i) {
			hr = list->Close();
			CHECK(hr == S_OK, "hr %#lx", hr);
			context->SetTarget(target);
			context->SetTransform(M::Identity());
			check_bounds(__LINE__, list, 0, 0, 56, 62);
			context->DrawImage(list);
		}
		context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
		end(S_OK, __LINE__);
		PIXEL(2, 2, red);
		PIXEL(30, 2, white);
		PIXEL(2, 30, over(times(red, 0.5f), white));
		PIXEL(30, 30, red);
		PIXEL(32, 32, white);
		PIXEL(41, 41, red);
		PIXEL(39, 41, white);
		PIXEL(57, 41, white);
		PIXEL(0, 60, red);
		PIXEL(1, 60, white);
		PIXEL(0, 61, over(times(red, 0.5f), white));
		PIXEL(1, 61, red);
		list->Release();
	}
	mask->Release();
}

/* Gradients: the colour at a position, computed here. */

static float to_linear(float v)
{
	return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

static float to_srgb(float v)
{
	return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
}

struct gradient_case {
	const char *name;
	D2D1_COLOR_SPACE before, after;
	D2D1_EXTEND_MODE extend;
	D2D1_COLOR_INTERPOLATION_MODE mode;
};

static colour gradient_colour(const gradient_case &test, const D2D1_GRADIENT_STOP *stops, unsigned count, float t)
{
	bool premultiply = test.mode == D2D1_COLOR_INTERPOLATION_MODE_PREMULTIPLIED;
	float c[4];

	if (test.extend == D2D1_EXTEND_MODE_WRAP) {
		t -= floorf(t);
	} else if (test.extend == D2D1_EXTEND_MODE_MIRROR) {
		t = fabsf(t);
		t -= 2.0f * floorf(t / 2.0f);
		if (t > 1.0f)
			t = 2.0f - t;
	} else {
		t = max(0.0f, min(1.0f, t));
	}

	unsigned next = 0;
	while (next < count && stops[next].position <= t)
		next++;
	const D2D1_GRADIENT_STOP &a = stops[next ? next - 1 : 0], &b = stops[next < count ? next : count - 1];
	float f = b.position > a.position ? (t - a.position) / (b.position - a.position) : 0.0f;
	float pa = premultiply ? a.color.a : 1.0f, pb = premultiply ? b.color.a : 1.0f;

	c[0] = a.color.r * pa * (1.0f - f) + b.color.r * pb * f;
	c[1] = a.color.g * pa * (1.0f - f) + b.color.g * pb * f;
	c[2] = a.color.b * pa * (1.0f - f) + b.color.b * pb * f;
	c[3] = a.color.a * (1.0f - f) + b.color.a * f;
	for (int i = 0; i < 3; i++) {
		if (premultiply && c[3] > 0.0f)
			c[i] /= c[3];
		if (test.before != test.after)
			c[i] = test.after == D2D1_COLOR_SPACE_SRGB ? to_srgb(c[i]) : to_linear(c[i]);
	}
	return premultiplied(c[0], c[1], c[2], c[3]);
}

static const D2D1_COLOR_SPACE SRGB = D2D1_COLOR_SPACE_SRGB, SCRGB = D2D1_COLOR_SPACE_SCRGB;

static void test_gradients(void)
{
	static const D2D1_COLOR_INTERPOLATION_MODE STRAIGHT = D2D1_COLOR_INTERPOLATION_MODE_STRAIGHT,
			PREMULTIPLIED = D2D1_COLOR_INTERPOLATION_MODE_PREMULTIPLIED;
	static const gradient_case tests[] = {
		{"plain", SRGB, SRGB, D2D1_EXTEND_MODE_CLAMP, STRAIGHT},
		{"wrap", SRGB, SRGB, D2D1_EXTEND_MODE_WRAP, STRAIGHT},
		{"mirror", SRGB, SRGB, D2D1_EXTEND_MODE_MIRROR, STRAIGHT},
		{"premultiplied", SRGB, SRGB, D2D1_EXTEND_MODE_CLAMP, PREMULTIPLIED},
		{"premultiplied wrap", SRGB, SRGB, D2D1_EXTEND_MODE_WRAP, PREMULTIPLIED},
		{"linear", SCRGB, SCRGB, D2D1_EXTEND_MODE_CLAMP, STRAIGHT},
		{"linear to sRGB", SCRGB, SRGB, D2D1_EXTEND_MODE_CLAMP, STRAIGHT},
		{"linear to sRGB premultiplied", SCRGB, SRGB, D2D1_EXTEND_MODE_MIRROR, PREMULTIPLIED},
		{"sRGB to linear", SRGB, SCRGB, D2D1_EXTEND_MODE_CLAMP, STRAIGHT},
		{"sRGB to linear premultiplied", SRGB, SCRGB, D2D1_EXTEND_MODE_WRAP, PREMULTIPLIED},
	};
	/* in the order of their positions, with a hard change of the colour */
	static const D2D1_GRADIENT_STOP stops[] = {
		{0.0f, {1.0f, 0.2f, 0.0f, 1.0f}}, {0.3f, {0.1f, 0.9f, 0.4f, 0.25f}}, {0.6f, {0.0f, 0.3f, 1.0f, 0.8f}},
		{0.6f, {0.9f, 0.9f, 0.1f, 0.6f}}, {1.0f, {0.3f, 0.0f, 0.7f, 0.1f}},
	};
	static const unsigned order[] = {2, 0, 4, 1, 3};
	const unsigned count = sizeof(stops) / sizeof(*stops);
	D2D1_GRADIENT_STOP mixed[count], got[count + 1];
	ID2D1GradientStopCollection1 *collection, *collection1;
	ID2D1LinearGradientBrush *lines;
	ID2D1RadialGradientBrush *rings;
	ID2D1GradientStopCollection *old;
	ID2D1RenderTarget *rt = context;
	HRESULT hr;

	for (unsigned i = 0; i < count; i++)
		mixed[i] = stops[order[i]];
	for (const gradient_case &test : tests) {
		const char *name = test.name;

		hr = context->CreateGradientStopCollection(mixed, count, test.before, test.after,
				D2D1_BUFFER_PRECISION_16BPC_FLOAT, test.extend, test.mode, &collection);
		CHECK(hr == S_OK, "%s: hr %#lx", name, hr);
		if (hr != S_OK)
			continue;
		CHECK(collection->GetGradientStopCount() == count, "%s: %u stops", name, collection->GetGradientStopCount());
		got[count].position = 123.0f;
		collection->GetGradientStops1(got, count + 1);
		CHECK(!memcmp(got, stops, sizeof(stops)), "%s: other stops", name);
		collection->GetGradientStops(got, count + 1);
		CHECK(!memcmp(got, stops, sizeof(stops)), "%s: other stops", name);
		CHECK(got[count].position == 123.0f, "%s: %f", name, got[count].position);
		CHECK(collection->GetPreInterpolationSpace() == test.before, "%s: got %d", name,
		      collection->GetPreInterpolationSpace());
		CHECK(collection->GetPostInterpolationSpace() == test.after, "%s: got %d", name,
		      collection->GetPostInterpolationSpace());
		CHECK(collection->GetBufferPrecision() == D2D1_BUFFER_PRECISION_16BPC_FLOAT, "%s: got %d", name,
		      collection->GetBufferPrecision());
		CHECK(collection->GetExtendMode() == test.extend, "%s: got %d", name, collection->GetExtendMode());
		CHECK(collection->GetColorInterpolationMode() == test.mode, "%s: got %d", name,
		      collection->GetColorInterpolationMode());
		CHECK(collection->GetColorInterpolationGamma() == (test.after == SRGB ? D2D1_GAMMA_2_2 : D2D1_GAMMA_1_0),
		      "%s: got %d", name, collection->GetColorInterpolationGamma());

		hr = context->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(16.25f, 7),
				D2D1::Point2F(48.25f, 7)), D2D1::BrushProperties(0.5f), collection, &lines);
		CHECK(hr == S_OK, "%s: hr %#lx", name, hr);
		lines->GetGradientStopCollection(&old);
		CHECK(old == collection, "%s: got %p, not %p", name, old, collection);
		old->Release();
		begin(0, 0, 0, 0);
		context->FillRectangle(D2D1::RectF(0, 0, SIZE, 10), lines);
		lines->SetOpacity(1.0f);
		context->FillRectangle(D2D1::RectF(0, 10, SIZE, SIZE), lines);
		end(S_OK, __LINE__);
		for (int x = 0; x < SIZE; x++) {
			colour want = gradient_colour(test, stops, count, (x + 0.5f - 16.25f) / 32.0f);
			PIXEL(x, 40, want);
			PIXEL(x, 5, times(want, 0.5f));
		}
		lines->Release();

		hr = context->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(D2D1::Point2F(32, 32),
				D2D1::Point2F(0, 0), 20.25f, 10.25f), collection, &rings);
		CHECK(hr == S_OK, "%s: hr %#lx", name, hr);
		begin(0, 0, 0, 0);
		context->FillRectangle(D2D1::RectF(0, 0, SIZE, SIZE), rings);
		end(S_OK, __LINE__);
		for (int y = 0; y < SIZE; y += 7) {
			for (int x = 0; x < SIZE; x += 3) {
				float dx = (x + 0.5f - 32) / 20.25f, dy = (y + 0.5f - 32) / 10.25f;
				PIXEL(x, y, gradient_colour(test, stops, count, sqrtf(dx * dx + dy * dy)));
			}
		}
		rings->Release();
		collection->Release();
	}

	/* stops outside of 0.0 to 1.0: what is there isn't visible, also when the gradient repeats */
	{
		static const gradient_case test = {"outside", SRGB, SRGB, D2D1_EXTEND_MODE_WRAP, STRAIGHT};
		static const D2D1_GRADIENT_STOP outside[] = {
			{-1.0f, {0.0f, 0.0f, 1.0f, 1.0f}}, {-0.5f, {0.0f, 0.0f, 0.0f, 1.0f}}, {0.5f, {1.0f, 0.5f, 0.0f, 1.0f}},
			{2.0f, {0.0f, 0.0f, 0.0f, 0.0f}}, {3.0f, {1.0f, 0.0f, 0.0f, 1.0f}},
		};
		const char *name = test.name;

		hr = context->CreateGradientStopCollection(outside, 5, SRGB, SRGB, D2D1_BUFFER_PRECISION_8BPC_UNORM,
				test.extend, test.mode, &collection);
		CHECK(hr == S_OK, "%s: hr %#lx", name, hr);
		hr = context->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(16.25f, 7),
				D2D1::Point2F(48.25f, 7)), collection, &lines);
		CHECK(hr == S_OK, "%s: hr %#lx", name, hr);
		begin(0, 0, 0, 0);
		context->FillRectangle(D2D1::RectF(0, 0, SIZE, SIZE), lines);
		end(S_OK, __LINE__);
		for (int x = 0; x < SIZE; x++)
			PIXEL(x, 40, gradient_colour(test, outside, 5, (x + 0.5f - 16.25f) / 32.0f));
		lines->Release();
		collection->Release();
	}

	/* The older method: the colours of the stops are in sRGB, also if the interpolation isn't. */
	for (int linear = 0; linear < 2; linear++) {
		const gradient_case test = {linear ? "gamma 1.0" : "gamma 2.2", linear ? SCRGB : SRGB, SRGB,
				D2D1_EXTEND_MODE_MIRROR, STRAIGHT};
		D2D1_GRADIENT_STOP converted[count];
		const char *name = test.name;

		memcpy(converted, stops, sizeof(stops));
		for (unsigned i = 0; linear && i < count; i++) {
			converted[i].color.r = to_linear(stops[i].color.r);
			converted[i].color.g = to_linear(stops[i].color.g);
			converted[i].color.b = to_linear(stops[i].color.b);
		}
		hr = rt->CreateGradientStopCollection(mixed, count, linear ? D2D1_GAMMA_1_0 : D2D1_GAMMA_2_2, test.extend, &old);
		CHECK(hr == S_OK, "%s: hr %#lx", name, hr);
		CHECK(old->GetColorInterpolationGamma() == (linear ? D2D1_GAMMA_1_0 : D2D1_GAMMA_2_2), "%s: got %d", name,
		      old->GetColorInterpolationGamma());
		CHECK(old->GetExtendMode() == test.extend, "%s: got %d", name, old->GetExtendMode());
		hr = old->QueryInterface(__uuidof(ID2D1GradientStopCollection1), (void **)&collection1);
		CHECK(hr == S_OK, "%s: hr %#lx", name, hr);
		if (hr == S_OK) {
			CHECK(collection1->GetPreInterpolationSpace() == test.before, "%s: got %d", name,
			      collection1->GetPreInterpolationSpace());
			CHECK(collection1->GetPostInterpolationSpace() == SRGB, "%s: got %d", name,
			      collection1->GetPostInterpolationSpace());
			CHECK(collection1->GetBufferPrecision() == D2D1_BUFFER_PRECISION_8BPC_UNORM, "%s: got %d", name,
			      collection1->GetBufferPrecision());
			collection1->GetGradientStops1(got, count);
			for (unsigned i = 0; i < count; i++)
				CHECK(fabsf(got[i].color.r - converted[i].color.r) < 0.0001f
				      && fabsf(got[i].color.b - converted[i].color.b) < 0.0001f && got[i].color.a == stops[i].color.a
				      && got[i].position == stops[i].position, "%s: stop %u: got %f %f %f %f", name, i,
				      got[i].color.r, got[i].color.g, got[i].color.b, got[i].color.a);
			collection1->Release();
		}
		hr = context->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(16.25f, 7),
				D2D1::Point2F(48.25f, 7)), old, &lines);
		CHECK(hr == S_OK, "%s: hr %#lx", name, hr);
		begin(0, 0, 0, 0);
		context->FillRectangle(D2D1::RectF(0, 0, SIZE, SIZE), lines);
		end(S_OK, __LINE__);
		for (int x = 0; x < SIZE; x++)
			PIXEL(x, 40, gradient_colour(test, converted, count, (x + 0.5f - 16.25f) / 32.0f));
		lines->Release();
		old->Release();
	}

	collection = (ID2D1GradientStopCollection1 *)0xdeadbeef;
	hr = context->CreateGradientStopCollection(stops, count, SRGB, SRGB, (D2D1_BUFFER_PRECISION)17,
			D2D1_EXTEND_MODE_CLAMP, STRAIGHT, &collection);
	CHECK(FAILED(hr), "hr %#lx", hr);
}

static void test_formats(void)
{
	static const DXGI_FORMAT good[] = {
		DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
		DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8X8_UNORM,
		DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
		DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC3_UNORM,
	};
	static const DXGI_FORMAT bad[] = {
		DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_NV12,
		DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_B8G8R8A8_TYPELESS,
	};

	for (size_t i = 0; i < sizeof(good) / sizeof(*good); i++)
		CHECK(context->IsDxgiFormatSupported(good[i]), "format %d isn't supported", good[i]);
	for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++)
		CHECK(!context->IsDxgiFormatSupported(bad[i]), "format %d is supported", bad[i]);
}

/* Pictures of WIC keep their format where Direct2D can draw it. */
static void test_wic_bitmaps(void)
{
	static const UINT32 pbgra = 0x80204060, bgra = 0x804080c0, bgr = 0x004080c0;
	static const BYTE alpha = 0x40;
	static const USHORT prgba16[4] = {0x2000, 0x4000, 0x6000, 0x8000};
	static const USHORT prgba_half[4] = {0x3400, 0x3800, 0x3a00, 0x3c00};	/* 0.25, 0.5, 0.75, 1 */
	static const float prgba_float[4] = {0.25f, 0.5f, 0.75f, 1.0f};
	const HRESULT unsupported = (HRESULT)0x88982f80;	/* WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT */
	const struct {
		const GUID *format;
		const void *pixel;
		UINT size;
		HRESULT hr;
		DXGI_FORMAT dxgi;
		D2D1_ALPHA_MODE mode;
		colour want;
	} tests[] = {
		{&GUID_WICPixelFormat32bppPBGRA, &pbgra, 4, S_OK, DXGI_FORMAT_B8G8R8A8_UNORM,
			D2D1_ALPHA_MODE_PREMULTIPLIED, {0x20 / 255.0f, 0x40 / 255.0f, 0x60 / 255.0f, 0x80 / 255.0f}},
		{&GUID_WICPixelFormat32bppPRGBA, &pbgra, 4, S_OK, DXGI_FORMAT_R8G8B8A8_UNORM,
			D2D1_ALPHA_MODE_PREMULTIPLIED, {0x60 / 255.0f, 0x40 / 255.0f, 0x20 / 255.0f, 0x80 / 255.0f}},
		{&GUID_WICPixelFormat32bppBGR, &bgr, 4, S_OK, DXGI_FORMAT_B8G8R8A8_UNORM,
			D2D1_ALPHA_MODE_IGNORE, {0x40 / 255.0f, 0x80 / 255.0f, 0xc0 / 255.0f, 1}},
		{&GUID_WICPixelFormat8bppAlpha, &alpha, 1, S_OK, DXGI_FORMAT_A8_UNORM,
			D2D1_ALPHA_MODE_PREMULTIPLIED, {0, 0, 0, 0x40 / 255.0f}},
		{&GUID_WICPixelFormat64bppPRGBA, prgba16, 8, S_OK, DXGI_FORMAT_R16G16B16A16_UNORM,
			D2D1_ALPHA_MODE_PREMULTIPLIED, {0.125f, 0.25f, 0.375f, 0.5f}},
		{&GUID_WICPixelFormat64bppPRGBAHalf, prgba_half, 8, S_OK, DXGI_FORMAT_R16G16B16A16_FLOAT,
			D2D1_ALPHA_MODE_PREMULTIPLIED, {0.25f, 0.5f, 0.75f, 1}},
		{&GUID_WICPixelFormat128bppPRGBAFloat, prgba_float, 16, S_OK, DXGI_FORMAT_R32G32B32A32_FLOAT,
			D2D1_ALPHA_MODE_PREMULTIPLIED, {0.25f, 0.5f, 0.75f, 1}},
		{&GUID_WICPixelFormat32bppBGRA, &bgra, 4, unsupported},
		{&GUID_WICPixelFormat32bppRGBA, &bgra, 4, unsupported},
		{&GUID_WICPixelFormat24bppBGR, &bgra, 3, unsupported},
		{&GUID_WICPixelFormat32bppCMYK, &bgra, 4, unsupported},
	};
	IWICImagingFactory *wic;
	HRESULT hr;

	hr = CoCreateInstance(CLSID_WICImagingFactory1, NULL, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), (void **)&wic);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr != S_OK)
		return;

	for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
		const int width = 8, height = 6;
		BYTE bits[width * height * 16];
		IWICBitmap *source = NULL;
		ID2D1Bitmap1 *bitmap = NULL;
		char name[32];

		sprintf(name, "format %u", (unsigned int)i);
		for (int j = 0; j < width * height; j++)
			memcpy(bits + j * tests[i].size, tests[i].pixel, tests[i].size);
		hr = wic->CreateBitmapFromMemory(width, height, *tests[i].format, width * tests[i].size,
						 width * height * tests[i].size, bits, &source);
		CHECK(hr == S_OK, "%s: hr %#lx", name, hr);
		if (hr != S_OK)
			continue;
		hr = context->CreateBitmapFromWicBitmap(source, (const D2D1_BITMAP_PROPERTIES1 *)NULL, &bitmap);
		CHECK(hr == tests[i].hr, "%s: hr %#lx", name, hr);
		source->Release();
		if (hr != S_OK)
			continue;
		CHECK((int)bitmap->GetPixelFormat().format == (int)tests[i].dxgi, "%s: format %d", name, bitmap->GetPixelFormat().format);
		CHECK((int)bitmap->GetPixelFormat().alphaMode == (int)tests[i].mode, "%s: alpha %d", name,
		      bitmap->GetPixelFormat().alphaMode);
		CHECK(bitmap->GetPixelSize().width == (UINT32)width && bitmap->GetPixelSize().height == (UINT32)height);

		begin(0, 0, 0, 0);
		context->DrawBitmap(bitmap, D2D1::RectF(10, 10, 10 + width, 10 + height), 1.0f,
				    D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
		end(S_OK, __LINE__);
		PIXEL(10, 10, tests[i].want);
		PIXEL(17, 15, tests[i].want);
		PIXEL(18, 15, colour{0, 0, 0, 0});
		bitmap->Release();
	}
	wic->Release();
}

/* Drawing goes over what is in the device context, also through the interface for device contexts. */
/* Text may be anywhere, only what is in the target gets drawn. */
static void test_text_positions(void)
{
	static const D2D1_TEXT_ANTIALIAS_MODE modes[] = {
		D2D1_TEXT_ANTIALIAS_MODE_ALIASED, D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE, D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE,
	};
	static const float far_away[] = {-2147483648.0f, 2147483648.0f, 1e6f, -1e6f, 4e9f, -4e9f, 1e20f, -1e20f};
	static UINT32 whole[SIZE][SIZE];
	ID2D1SolidColorBrush *black;
	D2D1_RECT_F box = D2D1::RectF(4, 4, 500, 60);
	HRESULT hr;

	context->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &black);
	context->SetTarget(target);
	for (unsigned int m = 0; m < ARRAYSIZE(modes); m++) {
		int dark = 0, wrong = 0, outside = 0;

		context->SetTextAntialiasMode(modes[m]);
		for (unsigned int i = 0; i < ARRAYSIZE(far_away) * 3; i++) {
			float d = far_away[i / 3];

			context->BeginDraw();
			context->Clear(D2D1::ColorF(1, 1, 1, 1));
			context->SetTransform(D2D1::Matrix3x2F::Translation(i % 3 == 1 ? 0 : d, i % 3 == 2 ? 0 : d));
			context->DrawText(L"Far away", 8, text_format, box, black);
			context->SetTransform(D2D1::Matrix3x2F::Identity());
			hr = context->EndDraw();
			CHECK(hr == S_OK, "%08lx", hr);
			read_target();
			for (int y = 0; y < SIZE; y++)
				for (int x = 0; x < SIZE; x++)
					outside += image[y][x] != 0xffffffff;
		}
		CHECK(!outside, "mode %u: %d", m, outside);

		/* a long text and a part of it */
		context->BeginDraw();
		context->Clear(D2D1::ColorF(1, 1, 1, 1));
		context->DrawText(L"Text that leaves the target", 27, text_format, box, black);
		hr = context->EndDraw();
		CHECK(hr == S_OK, "%08lx", hr);
		read_target();
		memcpy(whole, image, sizeof(whole));

		context->BeginDraw();
		context->Clear(D2D1::ColorF(1, 1, 1, 1));
		context->PushAxisAlignedClip(D2D1::RectF(10, 8, 33, 17), D2D1_ANTIALIAS_MODE_ALIASED);
		context->DrawText(L"Text that leaves the target", 27, text_format, box, black);
		context->PopAxisAlignedClip();
		hr = context->EndDraw();
		CHECK(hr == S_OK, "%08lx", hr);
		read_target();
		for (int y = 0; y < SIZE; y++) {
			for (int x = 0; x < SIZE; x++) {
				bool inside = x >= 10 && x < 33 && y >= 8 && y < 17;

				dark += (whole[y][x] & 0xff) < 0x80;
				wrong += image[y][x] != (inside ? whole[y][x] : 0xffffffff);
			}
		}
		CHECK(dark > 50 && !wrong, "mode %u: %d %d", m, dark, wrong);
	}
	context->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_DEFAULT);
	context->SetTarget(NULL);
	black->Release();
}

static void test_dc_target(void)
{
	D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
	BITMAPINFO info = {{sizeof(BITMAPINFOHEADER), 40, -30, 1, 32, BI_RGB}};
	const RECT area = {5, 5, 35, 25};
	ID2D1DCRenderTarget *dc_target;
	ID2D1DeviceContext *dc_context;
	ID2D1SolidColorBrush *solid;
	UINT32 *bits;
	HRESULT hr;
	HDC hdc;

	hdc = CreateCompatibleDC(NULL);
	SelectObject(hdc, CreateDIBSection(hdc, &info, DIB_RGB_COLORS, (void **)&bits, NULL, 0));
	hr = factory->CreateDCRenderTarget(&properties, &dc_target);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = dc_target->QueryInterface(__uuidof(ID2D1DeviceContext), (void **)&dc_context);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = dc_target->CreateSolidColorBrush(D2D1::ColorF(0, 0, 1, 0.5f), &solid);
	CHECK(hr == S_OK, "hr %#lx", hr);
#define AT(x, y) (GdiFlush(), bits[(y) * 40 + (x)] & 0xffffff)

	for (int i = 0; i < 4; i++) {
		ID2D1RenderTarget *used = i & 1 ? (ID2D1RenderTarget *)dc_context : (ID2D1RenderTarget *)dc_target;

		for (int j = 0; j < 40 * 30; j++)
			bits[j] = i & 2 ? 0x804020 : 0x206040;
		hr = dc_target->BindDC(hdc, &area);
		CHECK(hr == S_OK, "%d: hr %#lx", i, hr);

		used->BeginDraw();
		used->FillRectangle(D2D1::RectF(0, 0, 10, 10), solid);
		hr = used->EndDraw();
		CHECK(hr == S_OK, "%d: hr %#lx", i, hr);

		UINT32 old = i & 2 ? 0x804020 : 0x206040, mixed = AT(5, 5);
		CHECK(abs((int)(mixed & 0xff) - (int)((old & 0xff) + 0xff) / 2) <= 1 &&
		      abs((int)(mixed >> 16) - (int)(old >> 16) / 2) <= 1, "%d: %#x", i, mixed);
		CHECK(AT(14, 14) == mixed, "%d: %#x", i, (UINT32)AT(14, 14));
		CHECK(AT(4, 5) == old, "%d: %#x", i, (UINT32)AT(4, 5));
		CHECK(AT(15, 14) == old, "%d: %#x", i, (UINT32)AT(15, 14));
		CHECK(AT(34, 24) == old, "%d: %#x", i, (UINT32)AT(34, 24));

		/* what GDI draws between two pictures stays, too */
		SetPixel(hdc, 20, 20, RGB(1, 2, 3));
		used->BeginDraw();
		used->FillRectangle(D2D1::RectF(0, 0, 2, 2), solid);
		hr = used->EndDraw();
		CHECK(hr == S_OK, "%d: hr %#lx", i, hr);
		CHECK(AT(20, 20) == 0x010203, "%d: %#x", i, (UINT32)AT(20, 20));
		CHECK(AT(14, 14) == mixed, "%d: %#x", i, (UINT32)AT(14, 14));
	}
#undef AT
	solid->Release();
	dc_context->Release();
	dc_target->Release();
	DeleteDC(hdc);
}

int main(void)
{
	IDWriteFactory *dwrite;
	HRESULT hr;

	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&factory);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&dwrite);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = dwrite->CreateTextFormat(L"Arial", NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
				      DWRITE_FONT_STRETCH_NORMAL, 20.0f, L"en-us", &text_format);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (create_device()) {
		RUN(test_state);
		RUN(test_scenes);
		RUN(test_drawing_state);
		RUN(test_images);
		RUN(test_dpi);
		RUN(test_bounds);
		RUN(test_effects);
		RUN(test_image_brushes);
		RUN(test_meshes);
		RUN(test_masks);
		RUN(test_gradients);
		RUN(test_formats);
		RUN(test_wic_bitmaps);
		RUN(test_dc_target);
		RUN(test_text_positions);
	}
	return finish("d2list");
}
