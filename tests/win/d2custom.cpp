// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Direct2D effects that programs define: graphs of transforms, with pixel,
 * vertex and compute shaders, resource textures, and pixels from the CPU.
 */
#include "d2dutil.h"
#include <d2d1effects.h>
#include <d2d1effectauthor.h>
#include <d3dcompiler.h>
#include <functional>
#include <vector>

DEFINE_GUID(CLSID_Custom,0x3f2a7c11,0x5b0e,0x4d6a,0x9c,0x21,0x0d,0x4e,0x6f,0x7a,0x8b,0x01);
DEFINE_GUID(TEXTURE_ID,0x3f2a7c11,0x5b0e,0x4d6a,0x9c,0x21,0x0d,0x4e,0x6f,0x7a,0x8b,0x02);
DEFINE_GUID(BUFFER_ID,0x3f2a7c11,0x5b0e,0x4d6a,0x9c,0x21,0x0d,0x4e,0x6f,0x7a,0x8b,0x03);

static const WCHAR custom_xml[] =
	L"<?xml version='1.0'?><Effect>"
	L"<Property name='DisplayName' type='string' value='Custom'/>"
	L"<Property name='Author' type='string' value='LSW'/>"
	L"<Property name='Category' type='string' value='Test'/>"
	L"<Property name='Description' type='string' value='Test'/>"
	L"<Inputs minimum='0' maximum='4'><Input name='A'/></Inputs>"
	L"<Property name='Level' type='float'><Property name='DisplayName' type='string' value='Level'/>"
	L"<Property name='Default' type='float' value='0.5'/></Property>"
	L"</Effect>";

/* missing in mingw's headers */
struct ID2D1ComputeInfo : ID2D1RenderInfo {
	STDMETHOD(SetComputeShaderConstantBuffer)(const BYTE *buffer, UINT32 size) PURE;
	STDMETHOD(SetComputeShader)(REFGUID id) PURE;
	STDMETHOD(SetResourceTexture)(UINT32 index, ID2D1ResourceTexture *texture) PURE;
};

struct ID2D1ComputeTransform : ID2D1Transform {
	STDMETHOD(SetComputeInfo)(ID2D1ComputeInfo *info) PURE;
	STDMETHOD(CalculateThreadgroups)(const D2D1_RECT_L *rect, UINT32 *x, UINT32 *y, UINT32 *z) PURE;
};
__CRT_UUID_DECL(ID2D1ComputeTransform, 0x0d85573c,0x01e3,0x4f7d,0xbf,0xd9,0x0d,0x60,0x60,0x8b,0xf3,0xc3)

struct ID2D1SourceTransform : ID2D1Transform {
	STDMETHOD(SetRenderInfo)(ID2D1RenderInfo *info) PURE;
	STDMETHOD(Draw)(ID2D1Bitmap1 *target, const D2D1_RECT_L *rect, D2D1_POINT_2U origin) PURE;
};
__CRT_UUID_DECL(ID2D1SourceTransform, 0xdb1800dd,0x0c34,0x4cf9,0xbe,0x90,0x31,0xcc,0x0a,0x56,0x53,0xe1)

/* A transform with the functions that the test gives it */
struct Transform : ID2D1DrawTransform, ID2D1ComputeTransform, ID2D1SourceTransform {
	enum Kind { DRAW, COMPUTE, SOURCE } kind;
	LONG refs = 1;
	UINT32 count;
	int infos = 0, draws = 0;
	ID2D1DrawInfo *draw_info = NULL;
	ID2D1ComputeInfo *compute_info = NULL;
	D2D1_RECT_L output = {0, 0, 0, 0};	/* used without inputs */
	int border = 0;				/* how much the output is larger than the inputs */
	D2D1_RECT_L drawn = {0, 0, 0, 0};	/* the last rectangle that was asked for */
	std::function<HRESULT(ID2D1DrawInfo *)> draw_setup;
	std::function<HRESULT(ID2D1ComputeInfo *)> compute_setup;
	std::function<HRESULT(ID2D1Bitmap1 *, const D2D1_RECT_L *, D2D1_POINT_2U)> pixels;

	Transform(Kind k, UINT32 inputs) : kind(k), count(inputs) { }
	virtual ~Transform()
	{
		if (draw_info)
			draw_info->Release();
		if (compute_info)
			compute_info->Release();
	}

	ID2D1TransformNode *node(void) { return static_cast<ID2D1DrawTransform *>(this); }

	STDMETHOD(QueryInterface)(REFIID iid, void **out)
	{
		*out = NULL;
		if (iid == __uuidof(ID2D1DrawTransform) && kind == DRAW)
			*out = static_cast<ID2D1DrawTransform *>(this);
		else if (iid == __uuidof(ID2D1ComputeTransform) && kind == COMPUTE)
			*out = static_cast<ID2D1ComputeTransform *>(this);
		else if (iid == __uuidof(ID2D1SourceTransform) && kind == SOURCE)
			*out = static_cast<ID2D1SourceTransform *>(this);
		else if (iid == __uuidof(ID2D1Transform) || iid == __uuidof(ID2D1TransformNode) || iid == __uuidof(IUnknown))
			*out = static_cast<ID2D1DrawTransform *>(this);
		if (!*out)
			return E_NOINTERFACE;
		AddRef();
		return S_OK;
	}
	STDMETHOD_(ULONG, AddRef)(void) { return InterlockedIncrement(&refs); }
	STDMETHOD_(ULONG, Release)(void)
	{
		ULONG r = InterlockedDecrement(&refs);
		if (!r)
			delete this;
		return r;
	}

	STDMETHOD_(UINT32, GetInputCount)(void) const { return count; }

	STDMETHOD(MapOutputRectToInputRects)(const D2D1_RECT_L *out, D2D1_RECT_L *in, UINT32 n) const
	{
		CHECK(n == count, "%u inputs", n);
		const_cast<Transform *>(this)->drawn = *out;
		for (UINT32 i = 0; i < n; i++) {
			in[i].left = out->left - border;
			in[i].top = out->top - border;
			in[i].right = out->right + border;
			in[i].bottom = out->bottom + border;
		}
		return S_OK;
	}
	STDMETHOD(MapInputRectsToOutputRect)(const D2D1_RECT_L *in, const D2D1_RECT_L *, UINT32 n,
					     D2D1_RECT_L *out, D2D1_RECT_L *opaque)
	{
		CHECK(n == count, "%u inputs", n);
		*out = output;
		if (n) {
			*out = in[0];
			out->left -= border;
			out->top -= border;
			out->right += border;
			out->bottom += border;
		}
		SetRectEmpty(opaque);
		return S_OK;
	}
	STDMETHOD(MapInvalidRect)(UINT32, D2D1_RECT_L invalid, D2D1_RECT_L *out) const
	{
		*out = invalid;
		return S_OK;
	}

	STDMETHOD(SetDrawInfo)(ID2D1DrawInfo *info)
	{
		infos++;
		draw_info = info;
		info->AddRef();
		return draw_setup ? draw_setup(info) : S_OK;
	}
	STDMETHOD(SetComputeInfo)(ID2D1ComputeInfo *info)
	{
		infos++;
		compute_info = info;
		info->AddRef();
		return compute_setup ? compute_setup(info) : S_OK;
	}
	STDMETHOD(CalculateThreadgroups)(const D2D1_RECT_L *out, UINT32 *x, UINT32 *y, UINT32 *z)
	{
		*x = (out->right - out->left + 7) / 8;
		*y = (out->bottom - out->top + 7) / 8;
		*z = 1;
		return S_OK;
	}
	STDMETHOD(SetRenderInfo)(ID2D1RenderInfo *info)
	{
		infos++;
		CHECK(info != NULL, "no information");
		return S_OK;
	}
	STDMETHOD(Draw)(ID2D1Bitmap1 *bitmap, const D2D1_RECT_L *rect, D2D1_POINT_2U origin)
	{
		draws++;
		return pixels(bitmap, rect, origin);
	}
};

/* The effect itself; the tests set what it does before it's created. */
static std::function<HRESULT(ID2D1EffectContext *, ID2D1TransformGraph *)> on_initialize;
static std::function<HRESULT(ID2D1TransformGraph *)> on_graph;
static std::function<HRESULT(D2D1_CHANGE_TYPE)> on_prepare;
static std::vector<D2D1_CHANGE_TYPE> changes;
static ID2D1EffectContext *effect_context;
static float level;
static int effects;

struct Impl : ID2D1EffectImpl {
	LONG refs = 1;
	ID2D1EffectContext *context = NULL;

	Impl() { effects++; }
	virtual ~Impl()
	{
		if (context)
			context->Release();
		effects--;
	}
	STDMETHOD(QueryInterface)(REFIID iid, void **out)
	{
		*out = NULL;
		if (iid != __uuidof(ID2D1EffectImpl) && iid != __uuidof(IUnknown))
			return E_NOINTERFACE;
		*out = static_cast<ID2D1EffectImpl *>(this);
		AddRef();
		return S_OK;
	}
	STDMETHOD_(ULONG, AddRef)(void) { return InterlockedIncrement(&refs); }
	STDMETHOD_(ULONG, Release)(void)
	{
		ULONG r = InterlockedDecrement(&refs);
		if (!r)
			delete this;
		return r;
	}
	STDMETHOD(Initialize)(ID2D1EffectContext *c, ID2D1TransformGraph *graph)
	{
		context = c;
		context->AddRef();
		effect_context = c;
		return on_initialize(c, graph);
	}
	STDMETHOD(PrepareForRender)(D2D1_CHANGE_TYPE type)
	{
		changes.push_back(type);
		return on_prepare ? on_prepare(type) : S_OK;
	}
	STDMETHOD(SetGraph)(ID2D1TransformGraph *graph) { return on_graph ? on_graph(graph) : E_NOTIMPL; }
};

static HRESULT CALLBACK create_impl(IUnknown **out)
{
	*out = new Impl;
	return S_OK;
}

static HRESULT CALLBACK set_level(IUnknown *, const BYTE *data, UINT32 size)
{
	if (size != sizeof(level))
		return E_INVALIDARG;
	memcpy(&level, data, size);
	return S_OK;
}

static HRESULT CALLBACK get_level(const IUnknown *, BYTE *data, UINT32 size, UINT32 *actual)
{
	if (actual)
		*actual = sizeof(level);
	if (data && size >= sizeof(level))
		memcpy(data, &level, sizeof(level));
	return S_OK;
}

static ID2D1Effect *custom(std::function<HRESULT(ID2D1EffectContext *, ID2D1TransformGraph *)> initialize,
			   UINT32 inputs, int line)
{
	ID2D1Effect *result = NULL;
	HRESULT hr;

	changes.clear();
	on_initialize = initialize;
	hr = context->CreateEffect(CLSID_Custom, &result);
	CHECK(hr == S_OK, "line %d: hr %#lx", line, hr);
	if (hr == S_OK && inputs != 1) {
		on_graph = [](ID2D1TransformGraph *graph) { return on_initialize(effect_context, graph); };
		hr = result->SetInputCount(inputs);
		CHECK(hr == S_OK, "line %d: hr %#lx", line, hr);
		on_graph = NULL;
	}
	return result;
}
#define CUSTOM(inputs, ...) custom(__VA_ARGS__, inputs, __LINE__)

static ID2D1Effect *single(Transform *transform, int line)
{
	ID2D1Effect *e;

	e = custom([transform](ID2D1EffectContext *, ID2D1TransformGraph *graph) {
		/* the first graph is for one input */
		HRESULT hr = graph->GetInputCount() == transform->count ? graph->SetSingleTransformNode(transform->node()) : S_OK;
		CHECK(hr == S_OK, "hr %#lx", hr);
		return hr;
	}, transform->count, line);
	return e;
}
#define SINGLE(transform) single(transform, __LINE__)

static GUID load(int type, const char *source, const char *entry, const char *target)
{
	static UINT32 number;
	ID3DBlob *code = NULL, *errors = NULL;
	GUID id = CLSID_Custom;
	HRESULT hr;

	id.Data2 = ++number;
	hr = D3DCompile(source, strlen(source), NULL, NULL, NULL, entry, target, 0, 0, &code, &errors);
	CHECK(hr == S_OK, "%s: hr %#lx, %s", entry, hr, errors ? (char *)errors->GetBufferPointer() : "");
	if (errors)
		errors->Release();
	if (hr != S_OK)
		return id;

	BYTE *data = (BYTE *)code->GetBufferPointer();
	UINT32 size = code->GetBufferSize();
	CHECK(!effect_context->IsShaderLoaded(id), "already loaded");
	hr = type == 0 ? effect_context->LoadPixelShader(id, data, size)
		: type == 1 ? effect_context->LoadVertexShader(id, data, size)
		: effect_context->LoadComputeShader(id, data, size);
	CHECK(hr == S_OK, "%s: hr %#lx", entry, hr);
	CHECK(effect_context->IsShaderLoaded(id), "not loaded");
	code->Release();
	return id;
}

static UINT32 to_bgra(const colour &c)
{
	return (UINT32)(c.a * 255.0f + 0.5f) << 24 | (UINT32)(c.r * 255.0f + 0.5f) << 16
		| (UINT32)(c.g * 255.0f + 0.5f) << 8 | (UINT32)(c.b * 255.0f + 0.5f);
}

static ID2D1Bitmap1 *bitmap(int width, int height, std::function<colour(int, int)> at)
{
	D2D1_BITMAP_PROPERTIES1 properties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
	std::vector<UINT32> data(width * height);
	ID2D1Bitmap1 *result = NULL;
	HRESULT hr;

	for (int i = 0; i < width * height; i++)
		data[i] = to_bgra(at(i % width, i / width));
	hr = context->CreateBitmap(D2D1::SizeU(width, height), data.data(), width * 4, &properties, &result);
	CHECK(hr == S_OK, "hr %#lx", hr);
	return result;
}

static ID2D1Bitmap1 *bitmap(int width, int height, const colour &c)
{
	return bitmap(width, height, [c](int, int) { return c; });
}

static void draw(ID2D1Effect *e, float x = 0, float y = 0, const D2D1_RECT_F *rect = NULL)
{
	D2D1_POINT_2F offset = {x, y};
	ID2D1Image *output;

	e->GetOutput(&output);
	context->DrawImage(output, &offset, rect, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
			   D2D1_COMPOSITE_MODE_SOURCE_OVER);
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

static const colour none = {0, 0, 0, 0}, red = {1, 0, 0, 1}, green = {0, 1, 0, 1}, blue = {0, 0, 1, 1};
static const colour half = {0.5f, 0, 0, 0.5f};

static void test_pixel_shader(void)
{
	static const char source[] =
		"Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
		"Texture2D t1 : register(t1); SamplerState s1 : register(s1);\n"
		"float4 factor; float2 offset;\n"
		"float4 plain(float4 p : SV_POSITION, float4 scene : SCENE_POSITION, float4 uv : TEXCOORD0) : SV_TARGET\n"
		"{ return t0.Sample(s0, uv.xy) * factor; }\n"
		"float4 moved(float4 p : SV_POSITION, float4 scene : SCENE_POSITION, float4 uv : TEXCOORD0) : SV_TARGET\n"
		"{ return t0.Sample(s0, uv.xy + offset * uv.zw); }\n"
		"float4 position(float4 p : SV_POSITION, float4 scene : SCENE_POSITION) : SV_TARGET\n"
		"{ return float4(scene.x / 64.0, scene.y / 64.0, 0.0, 1.0); }\n"
		"float4 two(float4 p : SV_POSITION, float4 scene : SCENE_POSITION, float4 a : TEXCOORD0, float4 b : TEXCOORD1)\n"
		"        : SV_TARGET\n"
		"{ return float4(t0.Sample(s0, a.xy).r, t1.Sample(s1, b.xy).g, 0.0, 1.0); }\n";
	struct { float factor[4], offset[2]; } constants = {{0.5f, 0.25f, 1, 1}, {0, 0}};
	colour c = premultiplied(0.8f, 0.4f, 0.6f, 0.75f);
	ID2D1Bitmap1 *input = bitmap(32, 24, c), *second = bitmap(16, 16, green);
	ID2D1Bitmap1 *steps = bitmap(32, 32, [](int x, int y) { return premultiplied(x / 32.0f, y / 32.0f, 0, 1); });
	const char *name = "constants";
	Transform *transform = new Transform(Transform::DRAW, 1);
	GUID shader;
	HRESULT hr;

	transform->draw_setup = [&](ID2D1DrawInfo *info) {
		D2D1_INPUT_DESCRIPTION description = {D2D1_FILTER_MIN_MAG_MIP_POINT, 0};
		HRESULT r;

		shader = load(0, source, "plain", "ps_4_0");
		r = info->SetInputDescription(0, description);
		CHECK(r == S_OK, "hr %#lx", r);
		r = info->SetInputDescription(1, description);
		CHECK(r == E_INVALIDARG, "hr %#lx", r);
		r = info->SetOutputBuffer(D2D1_BUFFER_PRECISION_UNKNOWN, D2D1_CHANNEL_DEPTH_DEFAULT);
		CHECK(r == S_OK, "hr %#lx", r);
		r = info->SetPixelShaderConstantBuffer((BYTE *)&constants, sizeof(constants));
		CHECK(r == S_OK, "hr %#lx", r);
		return info->SetPixelShader(shader);
	};
	ID2D1Effect *e = SINGLE(transform);
	CHECK(transform->infos == 1, "%d", transform->infos);
	CHECK(changes.empty(), "%u changes", (unsigned int)changes.size());
	e->SetInput(0, input);
	BOUNDS(e, 0, 0, 32, 24);
	begin(0, 0, 0, 0);
	draw(e, 8, 10);
	end(S_OK, __LINE__);
	colour want = {c.r * 0.5f, c.g * 0.25f, c.b, c.a};
	PIXEL(8, 10, want);
	PIXEL(39, 33, want);
	PIXEL(7, 10, none);
	PIXEL(40, 33, none);
	PIXEL(39, 34, none);

	/* effects hear about changes once */
	CHECK(changes.size() == 1 && changes[0] == D2D1_CHANGE_TYPE_PROPERTIES, "%u changes, first %d",
	      (unsigned int)changes.size(), changes.empty() ? -1 : changes[0]);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	CHECK(changes.size() == 1, "%u changes", (unsigned int)changes.size());
	on_prepare = [&](D2D1_CHANGE_TYPE) {
		constants.factor[0] = level;
		return transform->draw_info->SetPixelShaderConstantBuffer((BYTE *)&constants, 16);
	};
	hr = e->SetValue(0, 1.0f);
	CHECK(hr == S_OK, "hr %#lx", hr);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	CHECK(changes.size() == 2, "%u changes", (unsigned int)changes.size());
	name = "changed property";
	want.r = c.r;
	PIXEL(4, 4, want);
	/* the size of the bitmap is in its own units */
	context->SetDpi(192, 192);
	BOUNDS(e, 0, 0, 32, 24);
	CHECK(changes.size() == 3 && changes[2] == D2D1_CHANGE_TYPE_CONTEXT, "%u changes, last %d",
	      (unsigned int)changes.size(), changes.empty() ? -1 : changes.back());
	context->SetDpi(96, 96);
	on_prepare = NULL;
	e->Release();
	CHECK(!effects, "%d effects left", effects);
	CHECK(transform->Release() == 0, "transform still in use");

	/* a shader that looks at other pixels; it gets them because the transform asks for them */
	transform = new Transform(Transform::DRAW, 1);
	transform->border = 4;
	constants.offset[0] = -4;
	constants.offset[1] = 3;
	transform->draw_setup = [&](ID2D1DrawInfo *info) {
		D2D1_INPUT_DESCRIPTION description = {D2D1_FILTER_MIN_MAG_MIP_POINT, 0};

		info->SetInputDescription(0, description);
		info->SetPixelShaderConstantBuffer((BYTE *)&constants, sizeof(constants));
		return info->SetPixelShader(load(0, source, "moved", "ps_4_0"));
	};
	e = SINGLE(transform);
	e->SetInput(0, steps);
	BOUNDS(e, -4, -4, 36, 36);
	D2D1_RECT_F part = {10, 10, 30, 30};
	begin(0, 0, 0, 0);
	draw(e, 20, 20, &part);
	end(S_OK, __LINE__);
	name = "offset";
	CHECK(transform->drawn.left <= 10 && transform->drawn.top <= 10 && transform->drawn.right >= 30
	      && transform->drawn.bottom >= 30 && transform->drawn.left >= 8 && transform->drawn.right <= 32, "drawn %ld,%ld-%ld,%ld", (long)transform->drawn.left,
	      (long)transform->drawn.top, (long)transform->drawn.right, (long)transform->drawn.bottom);
	PIXEL(20, 20, premultiplied(6 / 32.0f, 13 / 32.0f, 0, 1));
	PIXEL(38, 38, premultiplied(24 / 32.0f, 31 / 32.0f, 0, 1));
	PIXEL(38, 39, none);
	PIXEL(40, 30, none);
	e->Release();
	transform->Release();

	/* no inputs, and no limits */
	transform = new Transform(Transform::DRAW, 0);
	SetRect(&transform->output, INT_MIN, INT_MIN, INT_MAX, INT_MAX);
	transform->draw_setup = [&](ID2D1DrawInfo *info) {
		return info->SetPixelShader(load(0, source, "position", "ps_4_0"));
	};
	e = SINGLE(transform);
	begin(0, 0, 0, 0);
	draw(e, 16, 0);
	end(S_OK, __LINE__);
	name = "no input";
	PIXEL(20, 40, premultiplied(4.5f / 64, 40.5f / 64, 0, 1));
	PIXEL(63, 1, premultiplied(47.5f / 64, 1.5f / 64, 0, 1));
	e->Release();
	transform->Release();

	/* two inputs of different sizes */
	transform = new Transform(Transform::DRAW, 2);
	transform->draw_setup = [&](ID2D1DrawInfo *info) {
		return info->SetPixelShader(load(0, source, "two", "ps_4_0"));
	};
	e = SINGLE(transform);
	e->SetInput(0, steps);
	begin(0, 0, 0, 0);
	draw(e);
	end(D2DERR_INVALID_GRAPH_CONFIGURATION, __LINE__);
	e->SetInput(1, second);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	name = "two inputs";
	PIXEL(8, 8, premultiplied(8 / 32.0f, 1, 0, 1));
	PIXEL(24, 8, premultiplied(24 / 32.0f, 0, 0, 1));
	PIXEL(33, 8, none);
	e->Release();
	transform->Release();

	/* a shader that isn't there */
	transform = new Transform(Transform::DRAW, 1);
	transform->draw_setup = [&](ID2D1DrawInfo *info) { return info->SetPixelShader(TEXTURE_ID); };
	e = SINGLE(transform);
	e->SetInput(0, input);
	begin(0, 0, 0, 0);
	draw(e);
	hr = context->EndDraw();
	CHECK(FAILED(hr), "hr %#lx", hr);
	e->Release();
	transform->Release();

	input->Release();
	second->Release();
	steps->Release();
}

static void test_graph(void)
{
	ID2D1Bitmap1 *input = bitmap(16, 16, [](int x, int y) { return x < 8 ? red : y < 8 ? green : half; });
	ID2D1Bitmap1 *other = bitmap(8, 8, blue);
	const char *name = "offset";
	ID2D1Effect *e;

	e = CUSTOM(1, [](ID2D1EffectContext *c, ID2D1TransformGraph *graph) {
		ID2D1OffsetTransform *offset;
		HRESULT hr = c->CreateOffsetTransform(D2D1::Point2L(10, 20), &offset);

		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = graph->SetSingleTransformNode(offset);
		offset->Release();
		return hr;
	});
	e->SetInput(0, input);
	BOUNDS(e, 10, 20, 26, 36);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	PIXEL(9, 20, none);
	PIXEL(10, 20, red);
	PIXEL(18, 20, green);
	PIXEL(25, 35, half);
	PIXEL(26, 35, none);
	e->Release();

	/* the image, extended, in a limited part of the plane */
	static const D2D1_EXTEND_MODE modes[] = {D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_MIRROR};
	for (int i = 0; i < 9; i++) {
		D2D1_EXTEND_MODE x_mode = modes[i % 3], y_mode = modes[i / 3];
		char text[40];

		sprintf(text, "border %d %d", x_mode, y_mode);
		name = text;
		e = CUSTOM(1, [&](ID2D1EffectContext *c, ID2D1TransformGraph *graph) {
			D2D1_RECT_L rect = {-20, -20, 44, 40};
			ID2D1BoundsAdjustmentTransform *bounds;
			ID2D1BorderTransform *border;
			HRESULT hr;

			hr = c->CreateBorderTransform(x_mode, y_mode, &border);
			CHECK(hr == S_OK, "hr %#lx", hr);
			hr = c->CreateBoundsAdjustmentTransform(&rect, &bounds);
			CHECK(hr == S_OK, "hr %#lx", hr);
			hr = graph->AddNode(border);
			CHECK(hr == S_OK, "hr %#lx", hr);
			hr = graph->AddNode(bounds);
			CHECK(hr == S_OK, "hr %#lx", hr);
			hr = graph->ConnectToEffectInput(0, border, 0);
			CHECK(hr == S_OK, "hr %#lx", hr);
			hr = graph->ConnectNode(border, bounds, 0);
			CHECK(hr == S_OK, "hr %#lx", hr);
			hr = graph->SetOutputNode(bounds);
			CHECK(hr == S_OK, "hr %#lx", hr);
			border->Release();
			bounds->Release();
			return S_OK;
		});
		e->SetInput(0, input);
		BOUNDS(e, -20, -20, 44, 40);
		begin(0, 0, 0, 0);
		draw(e, 20, 20);
		end(S_OK, __LINE__);
		for (int y = 1; y < 64; y += 5) {
			for (int x = 0; x < 64; x += 3) {
				int at[2] = {x - 20, y - 20};
				D2D1_EXTEND_MODE m[2] = {x_mode, y_mode};

				for (int k = 0; k < 2; k++) {
					if (m[k] == D2D1_EXTEND_MODE_CLAMP)
						at[k] = min(max(at[k], 0), 15);
					else if (m[k] == D2D1_EXTEND_MODE_WRAP)
						at[k] = (at[k] + 64) % 16;
					else if ((at[k] = (at[k] + 64) % 32) > 15)
						at[k] = 31 - at[k];
				}
				PIXEL(x, y, y >= 60 ? none : at[0] < 8 ? red : at[1] < 8 ? green : half);
			}
		}
		e->Release();
	}

	/* an image that's used twice, and a blend of three */
	name = "blend";
	e = CUSTOM(2, [](ID2D1EffectContext *c, ID2D1TransformGraph *graph) {
		D2D1_BLEND_DESCRIPTION over = {D2D1_BLEND_ONE, D2D1_BLEND_INV_SRC_ALPHA, D2D1_BLEND_OPERATION_ADD,
			D2D1_BLEND_ONE, D2D1_BLEND_INV_SRC_ALPHA, D2D1_BLEND_OPERATION_ADD, {1, 1, 1, 1}};
		ID2D1OffsetTransform *offset;
		ID2D1BlendTransform *blend;
		HRESULT hr;

		if (graph->GetInputCount() != 2)
			return S_OK;
		hr = c->CreateOffsetTransform(D2D1::Point2L(12, 12), &offset);
		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = c->CreateBlendTransform(3, &over, &blend);
		CHECK(hr == S_OK, "hr %#lx", hr);
		graph->AddNode(offset);
		graph->AddNode(blend);
		hr = graph->ConnectToEffectInput(0, offset, 0);
		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = graph->ConnectToEffectInput(1, blend, 0);
		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = graph->ConnectToEffectInput(0, blend, 1);
		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = graph->ConnectNode(offset, blend, 2);
		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = graph->SetOutputNode(blend);
		CHECK(hr == S_OK, "hr %#lx", hr);
		offset->Release();
		blend->Release();
		return S_OK;
	});
	e->SetInput(0, input);
	e->SetInput(1, other);
	BOUNDS(e, 0, 0, 28, 28);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	PIXEL(2, 2, red);
	PIXEL(10, 2, green);
	PIXEL(10, 10, half);
	PIXEL(13, 13, red);
	PIXEL(24, 13, green);
	PIXEL(24, 24, half);
	PIXEL(24, 2, none);
	e->SetInput(1, input);
	e->SetInput(0, other);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	PIXEL(2, 2, blue);
	PIXEL(10, 2, green);
	PIXEL(10, 10, half);
	PIXEL(13, 13, blue);
	e->Release();

	/* only the input */
	name = "passthrough";
	e = CUSTOM(1, [](ID2D1EffectContext *, ID2D1TransformGraph *graph) { return graph->SetPassthroughGraph(0); });
	e->SetInput(0, input);
	BOUNDS(e, 0, 0, 16, 16);
	begin(0, 0, 0, 0);
	draw(e, 3, 3);
	end(S_OK, __LINE__);
	PIXEL(3, 3, red);
	PIXEL(11, 3, green);
	e->Release();

	/* effects inside of the effect: a flood that is cropped, and one that gets the input */
	name = "effects";
	e = CUSTOM(1, [](ID2D1EffectContext *c, ID2D1TransformGraph *graph) {
		D2D1_BLEND_DESCRIPTION plus = {D2D1_BLEND_ONE, D2D1_BLEND_ONE, D2D1_BLEND_OPERATION_ADD,
			D2D1_BLEND_ONE, D2D1_BLEND_ONE, D2D1_BLEND_OPERATION_ADD, {1, 1, 1, 1}};
		ID2D1TransformNode *move_node, *crop_node, *flood_node;
		ID2D1Effect *move, *crop, *flood;
		ID2D1BlendTransform *blend;
		HRESULT hr;

		hr = c->CreateEffect(CLSID_D2D12DAffineTransform, &move);
		CHECK(hr == S_OK, "hr %#lx", hr);
		move->SetValue(D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX, D2D1::Matrix3x2F::Translation(4, 4));
		hr = c->CreateEffect(CLSID_D2D1Crop, &crop);
		CHECK(hr == S_OK, "hr %#lx", hr);
		crop->SetValue(D2D1_CROP_PROP_RECT, D2D1::RectF(0, 0, 32, 8));
		hr = c->CreateEffect(CLSID_D2D1Flood, &flood);
		CHECK(hr == S_OK, "hr %#lx", hr);
		flood->SetValue(D2D1_FLOOD_PROP_COLOR, D2D1::Vector4F(0, 0, 1, 1));
		hr = c->CreateTransformNodeFromEffect(move, &move_node);
		CHECK(hr == S_OK, "hr %#lx", hr);
		CHECK(move_node->GetInputCount() == 1, "%u inputs", move_node->GetInputCount());
		hr = c->CreateTransformNodeFromEffect(crop, &crop_node);
		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = c->CreateTransformNodeFromEffect(flood, &flood_node);
		CHECK(hr == S_OK, "hr %#lx", hr);
		CHECK(flood_node->GetInputCount() == 0, "%u inputs", flood_node->GetInputCount());
		c->CreateBlendTransform(2, &plus, &blend);
		graph->AddNode(move_node);
		graph->AddNode(crop_node);
		graph->AddNode(flood_node);
		graph->AddNode(blend);
		hr = graph->ConnectToEffectInput(0, move_node, 0);
		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = graph->ConnectNode(flood_node, crop_node, 0);
		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = graph->ConnectNode(move_node, blend, 0);
		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = graph->ConnectNode(crop_node, blend, 1);
		CHECK(hr == S_OK, "hr %#lx", hr);
		hr = graph->SetOutputNode(blend);
		CHECK(hr == S_OK, "hr %#lx", hr);
		move_node->Release();
		crop_node->Release();
		flood_node->Release();
		move->Release();
		crop->Release();
		flood->Release();
		blend->Release();
		return S_OK;
	});
	e->SetInput(0, input);
	for (int i = 0; i < 2; i++) {
		BOUNDS(e, 0, 0, 32, 20);
		begin(0, 0, 0, 0);
		draw(e);
		end(S_OK, __LINE__);
		PIXEL(2, 2, blue);
		PIXEL(5, 5, plus(red, blue));
		PIXEL(13, 5, plus(green, blue));
		PIXEL(5, 10, red);
		PIXEL(13, 14, half);
		PIXEL(2, 10, none);
	}
	e->Release();

	CHECK(!effects, "%d effects left", effects);
	input->Release();
	other->Release();
}

static void test_resource_textures(void)
{
	static const char source[] =
		"Texture1D line_ : register(t1); SamplerState line_s : register(s1);\n"
		"Texture2D plane : register(t0); SamplerState plane_s : register(s0);\n"
		"Texture3D space : register(t2); SamplerState space_s : register(s2);\n"
		"float4 one(float4 p : SV_POSITION, float4 scene : SCENE_POSITION) : SV_TARGET\n"
		"{ return float4(line_.Sample(line_s, scene.x / 32.0).r, 0.0, 0.0, 1.0); }\n"
		"float4 two(float4 p : SV_POSITION, float4 scene : SCENE_POSITION) : SV_TARGET\n"
		"{ return plane.Sample(plane_s, scene.xy / float2(32.0, 16.0)); }\n"
		"float4 three(float4 p : SV_POSITION, float4 scene : SCENE_POSITION) : SV_TARGET\n"
		"{ return space.Sample(space_s, float3(scene.xy / 32.0, scene.y < 16.0 ? 0.25 : 0.75)); }\n";
	static const BYTE ramp[4] = {0, 85, 170, 255};
	static const BYTE colours[2][20] = {	/* red, green, blue, white; the rows are longer than the texture */
		{255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255},
		{0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255},
	};
	static const float volume[2][2][2][4] = {
		{{{1, 0, 0, 1}, {0, 1, 0, 1}}, {{0, 0, 1, 1}, {1, 1, 0, 1}}},
		{{{0, 1, 1, 1}, {1, 0, 1, 1}}, {{1, 1, 1, 1}, {0.5f, 0.5f, 0.5f, 1}}},
	};
	D2D1_EXTEND_MODE wrap[3] = {D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP};
	UINT32 extents[3] = {4, 2, 2}, strides[2] = {20, 0};
	ID2D1ResourceTexture *textures[3] = {0}, *found;
	D2D1_RESOURCE_TEXTURE_PROPERTIES properties;
	const char *name;

	properties.extents = extents;
	properties.dimensions = 1;
	properties.bufferPrecision = D2D1_BUFFER_PRECISION_8BPC_UNORM;
	properties.channelDepth = D2D1_CHANNEL_DEPTH_1;
	properties.filter = D2D1_FILTER_MIN_MAG_MIP_POINT;
	properties.extendModes = wrap;

	for (int i = 0; i < 3; i++) {
		static const char *names[] = {"one", "two", "three"};
		Transform *transform = new Transform(Transform::DRAW, 0);
		ID2D1Effect *e;

		SetRect(&transform->output, 0, 0, 64, 32);
		transform->draw_setup = [&](ID2D1DrawInfo *info) {
			HRESULT hr;

			if (i == 0) {
				hr = effect_context->CreateResourceTexture(NULL, &properties, ramp, NULL, 3, &textures[0]);
				CHECK(hr == E_INVALIDARG, "hr %#lx", hr);
				hr = effect_context->CreateResourceTexture(NULL, &properties, ramp, NULL, sizeof(ramp),
									   &textures[0]);
				CHECK(hr == S_OK, "hr %#lx", hr);
				hr = info->SetResourceTexture(1, textures[0]);
			} else if (i == 1) {
				properties.dimensions = 2;
				properties.channelDepth = D2D1_CHANNEL_DEPTH_4;
				hr = effect_context->FindResourceTexture(&TEXTURE_ID, &found);
				CHECK(hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND), "hr %#lx", hr);
				hr = effect_context->CreateResourceTexture(&TEXTURE_ID, &properties, colours[0], strides,
									   sizeof(colours), &textures[1]);
				CHECK(hr == S_OK, "hr %#lx", hr);
				hr = effect_context->FindResourceTexture(&TEXTURE_ID, &found);
				CHECK(hr == S_OK && found == textures[1], "hr %#lx, %p %p", hr, found, textures[1]);
				if (hr == S_OK)
					found->Release();
				hr = info->SetResourceTexture(0, textures[1]);
			} else {
				properties.dimensions = 3;
				properties.bufferPrecision = D2D1_BUFFER_PRECISION_32BPC_FLOAT;
				extents[0] = 2;
				strides[0] = 32;
				strides[1] = 64;
				hr = effect_context->CreateResourceTexture(NULL, &properties, (const BYTE *)volume, strides,
									   sizeof(volume), &textures[2]);
				CHECK(hr == S_OK, "hr %#lx", hr);
				hr = info->SetResourceTexture(2, textures[2]);
			}
			CHECK(hr == S_OK, "hr %#lx", hr);
			return info->SetPixelShader(load(0, source, names[i], "ps_4_0"));
		};
		e = SINGLE(transform);
		name = names[i];
		begin(0, 0, 0, 0);
		draw(e);
		end(S_OK, __LINE__);
		if (i == 0) {
			for (int x = 4; x < 64; x += 8)
				PIXEL(x, 3, premultiplied(ramp[x / 8 % 4] / 255.0f, 0, 0, 1));

			UINT32 from = 1, to = 3;
			BYTE data[2] = {255, 0};
			HRESULT hr = textures[0]->Update(&from, &to, NULL, 1, data, 2);
			CHECK(hr == S_OK, "hr %#lx", hr);
			hr = textures[0]->Update(&from, &to, NULL, 2, data, 2);
			CHECK(hr == E_INVALIDARG, "hr %#lx", hr);
			begin(0, 0, 0, 0);
			draw(e);
			end(S_OK, __LINE__);
			PIXEL(4, 3, premultiplied(0, 0, 0, 1));
			PIXEL(12, 3, premultiplied(1, 0, 0, 1));
			PIXEL(20, 3, premultiplied(0, 0, 0, 1));
			PIXEL(28, 3, premultiplied(1, 0, 0, 1));
		} else if (i == 1) {
			static const colour row[] = {red, green, blue, {1, 1, 1, 1}};

			for (int x = 4; x < 64; x += 8) {
				PIXEL(x, 3, row[x / 8 % 4]);
				PIXEL(x, 20, premultiplied(0, 0, 0, 1));
			}
		} else {
			for (int k = 0; k < 8; k++) {
				const float *v = volume[k / 4][k / 2 % 2][k % 2];

				/* the depth depends on the half */
				if (k / 4 == k / 2 % 2)
					PIXEL(k % 2 * 16 + 8, k / 2 % 2 * 16 + 8, premultiplied(v[0], v[1], v[2], 1));
			}
		}
		e->Release();
		textures[i]->Release();
		transform->Release();
	}
}

struct vertex { float x, y, z, r, g, b; };

static void test_vertex_shader(void)
{
	static const char source[] =
		"cbuffer transforms : register(b0) { float2x1 out_x; float2x1 out_y; float2x1 in_x; float2x1 in_y; };\n"
		"cbuffer constants : register(b1) { float2 move; };\n"
		"struct mesh { float4 p : SV_POSITION; float4 c : COLOR; float4 uv : TEXCOORD0; };\n"
		"mesh vs(float3 position : MESH_POSITION, float3 c : MESH_COLOR)\n"
		"{\n"
		"    mesh o; float2 s = position.xy + move;\n"
		"    o.p = float4(s.x * out_x[0] + out_x[1], s.y * out_y[0] + out_y[1], position.z, 1.0);\n"
		"    o.c = float4(c, 1.0);\n"
		"    o.uv = float4(s.x * in_x[0] + in_x[1], s.y * in_y[0] + in_y[1], in_x[0], in_y[0]);\n"
		"    return o;\n"
		"}\n"
		"Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
		"float4 ps(mesh i) : SV_TARGET { return i.c + t0.Sample(s0, i.uv.xy); }\n"
		"float4 add(float4 p : SV_POSITION, float4 scene : SCENE_POSITION, float4 uv : TEXCOORD0) : SV_TARGET\n"
		"{ return float4(0.25, 0.0, 0.0, 0.25); }\n";
	/* two overlapping rectangles, the first one is nearer */
	static const vertex vertices[12] = {
		{8, 8, 0.2f, 1, 0, 0}, {24, 8, 0.2f, 1, 0, 0}, {8, 24, 0.2f, 1, 0, 0},
		{8, 24, 0.2f, 1, 0, 0}, {24, 8, 0.2f, 1, 0, 0}, {24, 24, 0.2f, 1, 0, 0},
		{16, 16, 0.6f, 0, 1, 0}, {40, 16, 0.6f, 0, 1, 0}, {16, 40, 0.6f, 0, 1, 0},
		{16, 40, 0.6f, 0, 1, 0}, {40, 16, 0.6f, 0, 1, 0}, {40, 40, 0.6f, 0, 1, 0},
	};
	static const D2D1_INPUT_ELEMENT_DESC elements[] = {
		{"MESH_POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0},
		{"MESH_COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12},
	};
	ID2D1Bitmap1 *input = bitmap(48, 48, [](int, int y) { return y < 20 ? blue : none; });
	ID2D1VertexBuffer *buffer = NULL, *found;
	float move[2] = {4, 0};
	const char *name;

	for (int i = 0; i < 4; i++) {
		static const char *names[] = {"mesh", "mesh with depth", "range of a mesh", "quads"};
		Transform *transform = new Transform(Transform::DRAW, 1);
		HRESULT hr;

		transform->draw_setup = [&](ID2D1DrawInfo *info) {
			D2D1_VERTEX_BUFFER_PROPERTIES properties = {1, D2D1_VERTEX_USAGE_STATIC, (const BYTE *)vertices,
				sizeof(vertices)};
			D2D1_CUSTOM_VERTEX_BUFFER_PROPERTIES custom_properties;
			D2D1_VERTEX_RANGE range = {6, 6};
			D2D1_BLEND_DESCRIPTION plus = {D2D1_BLEND_ONE, D2D1_BLEND_ONE, D2D1_BLEND_OPERATION_ADD,
				D2D1_BLEND_ONE, D2D1_BLEND_ONE, D2D1_BLEND_OPERATION_ADD, {1, 1, 1, 1}};
			ID3DBlob *code;
			GUID vs;
			HRESULT r;

			if (i == 3) {
				/* vertices for Direct2D's own shader, two rectangles that overlap */
				float quads[12][3][4];
				static const float corners[4][4] = {{-1, 1, 0, 0}, {0.5f, -0.5f, 0, 0},
					{-0.5f, 0.5f, 0, 0}, {1, -1, 0, 0}};

				memset(quads, 0, sizeof(quads));
				for (int k = 0; k < 12; k++) {
					const float *a = corners[k / 6 * 2], *b = corners[k / 6 * 2 + 1];
					int corner = "012213"[k % 6] - '0';

					quads[k][0][0] = corner & 1 ? b[0] : a[0];
					quads[k][0][1] = corner & 2 ? b[1] : a[1];
					quads[k][0][3] = 1;
				}
				properties.data = (const BYTE *)quads;
				properties.byteWidth = sizeof(quads);
				r = effect_context->CreateVertexBuffer(&properties, NULL, NULL, &buffer);
				CHECK(r == S_OK, "hr %#lx", r);
				r = info->SetVertexProcessing(buffer, D2D1_VERTEX_OPTIONS_DO_NOT_CLEAR, &plus);
				CHECK(FAILED(r), "hr %#lx", r);
				r = info->SetVertexProcessing(buffer, D2D1_VERTEX_OPTIONS_NONE, &plus);
				CHECK(r == S_OK, "hr %#lx", r);
				return info->SetPixelShader(load(0, source, "add", "ps_4_0"));
			}

			vs = load(1, source, "vs", "vs_4_0");
			r = D3DCompile(source, strlen(source), NULL, NULL, NULL, "vs", "vs_4_0", 0, 0, &code, NULL);
			CHECK(r == S_OK, "hr %#lx", r);
			custom_properties.shaderBufferWithInputSignature = (const BYTE *)code->GetBufferPointer();
			custom_properties.shaderBufferSize = code->GetBufferSize();
			custom_properties.inputElements = elements;
			custom_properties.elementCount = 2;
			custom_properties.stride = sizeof(vertex);
			if (i == 0) {
				r = effect_context->FindVertexBuffer(&BUFFER_ID, &found);
				CHECK(r == HRESULT_FROM_WIN32(ERROR_NOT_FOUND), "hr %#lx", r);
				r = effect_context->CreateVertexBuffer(&properties, &BUFFER_ID, &custom_properties, &buffer);
			} else {
				r = effect_context->FindVertexBuffer(&BUFFER_ID, &buffer);
			}
			CHECK(r == S_OK, "hr %#lx", r);
			code->Release();
			r = info->SetVertexShaderConstantBuffer((BYTE *)move, sizeof(move));
			CHECK(r == S_OK, "hr %#lx", r);
			r = info->SetVertexProcessing(buffer, i == 1 ? D2D1_VERTEX_OPTIONS_USE_DEPTH_BUFFER
						      : D2D1_VERTEX_OPTIONS_NONE, NULL, i == 2 ? &range : NULL, &vs);
			CHECK(r == S_OK, "hr %#lx", r);
			return info->SetPixelShader(load(0, source, "ps", "ps_4_0"));
		};
		ID2D1Effect *e = SINGLE(transform);
		e->SetInput(0, input);
		name = names[i];
		begin(0, 0, 0, 0);
		draw(e, 2, 0);
		end(S_OK, __LINE__);
		if (i == 3) {
			colour once = {0.25f, 0, 0, 0.25f};

			PIXEL(4, 4, once);
			PIXEL(24, 24, plus(once, once));
			PIXEL(46, 46, once);
			PIXEL(46, 4, none);
		} else {
			/* both offsets move it to the right by 6 */
			PIXEL(15, 9, i == 2 ? none : plus(red, blue));
			PIXEL(13, 9, none);
			PIXEL(15, 22, i == 2 ? none : red);
			PIXEL(24, 18, i == 1 ? plus(red, blue) : plus(green, blue));
			PIXEL(24, 22, i == 1 ? red : green);
			PIXEL(40, 38, green);
			PIXEL(45, 38, green);
			PIXEL(47, 38, none);
		}

		/* the vertices can be changed */
		if (i == 0) {
			vertex *data = NULL;

			hr = buffer->Map((BYTE **)&data, sizeof(vertices));
			CHECK(hr == S_OK && data, "hr %#lx", hr);
			if (hr == S_OK) {
				for (int k = 0; k < 6; k++) {
					data[k].x += 16;
					data[k].g = 1;
				}
				buffer->Unmap();
			}
			begin(0, 0, 0, 0);
			draw(e, 2, 0);
			end(S_OK, __LINE__);
			PIXEL(15, 9, none);
			colour want = {1, 1, 1, 1};
			PIXEL(32, 9, want);
			if (data) {
				buffer->Map((BYTE **)&data, sizeof(vertices));
				memcpy(data, vertices, sizeof(vertices));
				buffer->Unmap();
			}
		}
		e->Release();
		buffer->Release();
		transform->Release();
	}
	input->Release();
}

static void test_compute_shader(void)
{
	static const char source5[] =
		"cbuffer system : register(b0) { int4 rect; int2 offset; float2 x0; float2 y0; };\n"
		"cbuffer constants : register(b1) { float4 factor; };\n"
		"Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
		"RWTexture2D<float4> output : register(u0);\n"
		"[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
		"{\n"
		"    if (id.x < uint(rect.z - rect.x) && id.y < uint(rect.w - rect.y))\n"
		"    {\n"
		"        float2 scene = id.xy + rect.xy + 0.5;\n"
		"        float2 uv = float2(scene.x * x0[0] + x0[1], scene.y * y0[0] + y0[1]);\n"
		"        output[id.xy + offset] = t0.SampleLevel(s0, uv, 0.0) * factor;\n"
		"    }\n"
		"}\n";
	static const char source4[] =
		"cbuffer system : register(b0) { int4 rect; float2 x0; float2 y0; };\n"
		"cbuffer constants : register(b1) { float4 factor; };\n"
		"Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
		"RWStructuredBuffer<float4> output : register(u0);\n"
		"[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
		"{\n"
		"    uint width = rect.z - rect.x;\n"
		"    if (id.x < width && id.y < uint(rect.w - rect.y))\n"
		"    {\n"
		"        float2 scene = id.xy + rect.xy + 0.5;\n"
		"        float2 uv = float2(scene.x * x0[0] + x0[1], scene.y * y0[0] + y0[1]);\n"
		"        output[id.y * width + id.x] = t0.SampleLevel(s0, uv, 0.0) * factor;\n"
		"    }\n"
		"}\n";
	ID2D1Bitmap1 *steps = bitmap(32, 32, [](int x, int y) { return premultiplied(x / 32.0f, y / 32.0f, 0, 1); });
	float factor[4] = {1, 0.5f, 1, 1};

	for (int i = 0; i < 2; i++) {
		const char *name = i ? "cs_4_0" : "cs_5_0";
		Transform *transform = new Transform(Transform::COMPUTE, 1);
		D2D1_RECT_F part = {5, 3, 30, 29};

		transform->compute_setup = [&](ID2D1ComputeInfo *info) {
			D2D1_INPUT_DESCRIPTION description = {D2D1_FILTER_MIN_MAG_MIP_POINT, 0};
			HRESULT hr;

			hr = info->SetInputDescription(0, description);
			CHECK(hr == S_OK, "hr %#lx", hr);
			hr = info->SetComputeShaderConstantBuffer((BYTE *)factor, sizeof(factor));
			CHECK(hr == S_OK, "hr %#lx", hr);
			return info->SetComputeShader(load(2, i ? source4 : source5, "main", name));
		};
		ID2D1Effect *e = SINGLE(transform);
		e->SetInput(0, steps);
		BOUNDS(e, 0, 0, 32, 32);
		begin(0, 0, 0, 0);
		draw(e, 0, 0, &part);
		end(S_OK, __LINE__);
		PIXEL(0, 0, premultiplied(5 / 32.0f, 3 / 64.0f, 0, 1));
		PIXEL(24, 25, premultiplied(29 / 32.0f, 28 / 64.0f, 0, 1));
		PIXEL(10, 20, premultiplied(15 / 32.0f, 23 / 64.0f, 0, 1));
		PIXEL(25, 25, none);
		PIXEL(24, 26, none);
		e->Release();
		transform->Release();
	}
	steps->Release();
}

/* What one pass has drawn is what the next one reads. */
static void test_chains(void)
{
	static const char source[] =
		"Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
		"float4 swap(float4 p : SV_POSITION, float4 scene : SCENE_POSITION, float4 uv : TEXCOORD0) : SV_TARGET\n"
		"{ return t0.Sample(s0, uv.xy).gbra; }\n";
	static const char compute[] =
		"cbuffer system : register(b0) { int4 rect; int2 offset; float2 x0; float2 y0; };\n"
		"Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
		"RWTexture2D<float4> output : register(u0);\n"
		"[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
		"{\n"
		"    if (id.x < uint(rect.z - rect.x) && id.y < uint(rect.w - rect.y))\n"
		"    {\n"
		"        float2 scene = id.xy + rect.xy + 0.5;\n"
		"        float2 uv = float2(scene.x * x0[0] + x0[1], scene.y * y0[0] + y0[1]);\n"
		"        output[id.xy + offset] = t0.SampleLevel(s0, uv, 0.0).gbra;\n"
		"    }\n"
		"}\n";
	static const colour c = {0.8f, 0.4f, 0.2f, 1.0f};
	/* each pass moves the channels by one */
	static const colour want[] = {{0.4f, 0.2f, 0.8f, 1.0f}, {0.2f, 0.8f, 0.4f, 1.0f}, c};
	ID2D1Bitmap1 *input = bitmap(24, 24, c);

	/* bit n: pass n is a compute shader */
	for (int kinds = 0; kinds < 8; kinds++) {
		Transform *transforms[3];
		ID2D1Effect *effects[3];
		char name[32];

		sprintf(name, "kinds %d", kinds);
		for (int i = 0; i < 3; i++) {
			bool is_compute = kinds >> i & 1;

			transforms[i] = new Transform(is_compute ? Transform::COMPUTE : Transform::DRAW, 1);
			transforms[i]->draw_setup = [&](ID2D1DrawInfo *info) {
				return info->SetPixelShader(load(0, source, "swap", "ps_4_0"));
			};
			transforms[i]->compute_setup = [&](ID2D1ComputeInfo *info) {
				return info->SetComputeShader(load(2, compute, "main", "cs_5_0"));
			};
			effects[i] = SINGLE(transforms[i]);
			if (i)
				effects[i]->SetInputEffect(0, effects[i - 1]);
			else
				effects[i]->SetInput(0, input);
		}
		for (int i = 0; i < 3; i++) {
			begin(0, 0, 0, 0);
			draw(effects[i], 8, 8);
			end(S_OK, __LINE__);
			PIXEL(20, 20, want[i]);
			PIXEL(9, 30, want[i]);
			PIXEL(4, 4, none);
		}

		/* a picture recorded by the program */
		ID2D1CommandList *list;
		context->CreateCommandList(&list);
		begin(0, 0, 0, 0);
		context->SetTarget(list);
		context->FillRectangle(D2D1::RectF(0, 0, 24, 24), brush(c.r, c.g, c.b, c.a));
		draw(effects[1], 24, 0);
		context->SetTarget(target);
		list->Close();
		effects[0]->SetInput(0, list);
		draw(effects[2]);
		end(S_OK, __LINE__);
		PIXEL(12, 12, want[2]);
		PIXEL(36, 12, want[1]);
		effects[0]->SetInput(0, NULL);
		list->Release();

		for (int i = 0; i < 3; i++) {
			effects[i]->Release();
			transforms[i]->Release();
		}
	}
	input->Release();
}

static void test_source(void)
{
	Transform *transform = new Transform(Transform::SOURCE, 0);
	const char *name = "source";
	ID2D1Effect *e;

	SetRect(&transform->output, 4, 4, 28, 20);
	transform->pixels = [](ID2D1Bitmap1 *bitmap, const D2D1_RECT_L *rect, D2D1_POINT_2U origin) {
		D2D1_PIXEL_FORMAT format = bitmap->GetPixelFormat();
		D2D1_SIZE_U size = bitmap->GetPixelSize();
		D2D1_MAPPED_RECT map;
		HRESULT hr;

		CHECK(format.format == DXGI_FORMAT_B8G8R8A8_UNORM, "format %d", format.format);
		CHECK(size.width >= (UINT32)(rect->right - rect->left) && size.height >= (UINT32)(rect->bottom - rect->top),
		      "size %u %u", size.width, size.height);
		hr = bitmap->Map(D2D1_MAP_OPTIONS_WRITE | D2D1_MAP_OPTIONS_DISCARD, &map);
		CHECK(hr == S_OK, "hr %#lx", hr);
		if (hr != S_OK)
			return hr;
		for (int y = rect->top; y < rect->bottom; y++)
			for (int x = rect->left; x < rect->right; x++)
				((UINT32 *)(map.bits + (y - rect->top + origin.y) * map.pitch))[x - rect->left + origin.x] =
					0xff000000 | x * 8 << 16 | y * 8 << 8;
		return bitmap->Unmap();
	};
	e = SINGLE(transform);
	BOUNDS(e, 4, 4, 28, 20);
	begin(0, 0, 0, 0);
	draw(e, 1, 2);
	end(S_OK, __LINE__);
	CHECK(transform->draws == 1, "%d", transform->draws);
	PIXEL(5, 6, premultiplied(32 / 255.0f, 32 / 255.0f, 0, 1));
	PIXEL(28, 21, premultiplied(27 * 8 / 255.0f, 19 * 8 / 255.0f, 0, 1));
	PIXEL(4, 6, none);
	PIXEL(29, 21, none);
	e->Release();
	transform->Release();
}

/* values that eight bits can't hold are kept between effects when the program asks for it */
static void test_precision(void)
{
	static const char source[] =
		"Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
		"float4 ps(float4 p : SV_POSITION, float4 scene : SCENE_POSITION, float4 uv : TEXCOORD0) : SV_TARGET\n"
		"{ float4 c = t0.Sample(s0, uv.xy); return float4(c.r * 4.0, c.g - 1.0, 0.0, 1.0); }\n";
	ID2D1Bitmap1 *input = bitmap(16, 16, premultiplied(0.5f, 0.5f, 0, 1));
	static const D2D1_BUFFER_PRECISION precisions[] = {D2D1_BUFFER_PRECISION_UNKNOWN, D2D1_BUFFER_PRECISION_8BPC_UNORM,
		D2D1_BUFFER_PRECISION_16BPC_FLOAT, D2D1_BUFFER_PRECISION_32BPC_FLOAT};
	/* a quarter of the red, and one more green */
	D2D1_MATRIX_5X4_F matrix = D2D1::Matrix5x4F(0.25f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 0, 0);

	for (unsigned int i = 0; i < 4; i++) {
		Transform *transform = new Transform(Transform::DRAW, 1);
		ID2D1Effect *e, *after;
		char name[20];

		sprintf(name, "precision %u", precisions[i]);
		transform->draw_setup = [&](ID2D1DrawInfo *info) {
			HRESULT hr = info->SetOutputBuffer(precisions[i], D2D1_CHANNEL_DEPTH_4);

			CHECK(hr == S_OK, "hr %#lx", hr);
			hr = info->SetOutputBuffer((D2D1_BUFFER_PRECISION)17, D2D1_CHANNEL_DEPTH_4);
			CHECK(hr == E_INVALIDARG, "hr %#lx", hr);
			return info->SetPixelShader(load(0, source, "ps", "ps_4_0"));
		};
		e = SINGLE(transform);
		e->SetInput(0, input);
		context->CreateEffect(CLSID_D2D1ColorMatrix, &after);
		after->SetInputEffect(0, e);
		after->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, matrix);
		begin(0, 0, 0, 0);
		draw(after);
		end(S_OK, __LINE__);
		if (i < 2)
			PIXEL(8, 8, premultiplied(0.25f, 1, 0, 1));
		else
			PIXEL(8, 8, premultiplied(0.5f, 0.5f, 0, 1));
		after->Release();
		e->Release();
		transform->Release();
	}
	input->Release();
}

/* transforms that stay the same while the graph changes */
static void test_input_count(void)
{
	Transform *transform = new Transform(Transform::DRAW, 1);
	ID2D1Bitmap1 *input = bitmap(16, 16, red);
	ID2D1EffectContext *c;
	ID2D1Effect *e;
	HRESULT hr;

	e = SINGLE(transform);
	c = effect_context;
	e->SetInput(0, input);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	const char *name = "no shader";
	PIXEL(8, 8, red);

	hr = e->SetInputCount(5);
	CHECK(hr == E_INVALIDARG, "hr %#lx", hr);
	on_graph = [&](ID2D1TransformGraph *graph) {
		ID2D1OffsetTransform *offset;

		CHECK(graph->GetInputCount() == 2, "%u inputs", graph->GetInputCount());
		c->CreateOffsetTransform(D2D1::Point2L(0, 32), &offset);
		graph->AddNode(transform->node());
		graph->AddNode(offset);
		graph->ConnectToEffectInput(1, transform->node(), 0);
		graph->ConnectNode(transform->node(), offset, 0);
		graph->SetOutputNode(offset);
		offset->Release();
		return S_OK;
	};
	changes.clear();
	hr = e->SetInputCount(2);
	CHECK(hr == S_OK, "hr %#lx", hr);
	on_graph = NULL;
	e->SetInput(1, input);
	begin(0, 0, 0, 0);
	draw(e);
	end(S_OK, __LINE__);
	name = "new graph";
	PIXEL(8, 8, none);
	PIXEL(8, 40, red);
	CHECK(changes.size() == 1 && changes[0] == D2D1_CHANGE_TYPE_GRAPH, "%u changes, first %d",
	      (unsigned int)changes.size(), changes.empty() ? -1 : changes[0]);
	e->Release();
	CHECK(transform->Release() == 0, "transform still in use");
	input->Release();
}

static void test_context(void)
{
	static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_10_0};
	D3D_FEATURE_LEVEL found = (D3D_FEATURE_LEVEL)0;
	ID2D1Effect *e;
	HRESULT hr;

	e = CUSTOM(1, [](ID2D1EffectContext *, ID2D1TransformGraph *graph) { return graph->SetPassthroughGraph(0); });
	hr = effect_context->GetMaximumSupportedFeatureLevel(levels, 2, &found);
	CHECK(hr == S_OK && found == D3D_FEATURE_LEVEL_10_0, "hr %#lx, level %#x", hr, found);
	BOOL compute = FALSE;
	hr = effect_context->CheckFeatureSupport(D2D1_FEATURE_D3D10_X_HARDWARE_OPTIONS, &compute, sizeof(compute));
	CHECK(hr == S_OK, "hr %#lx", hr);
	e->Release();
}

int main(void)
{
	D2D1_PROPERTY_BINDING bindings[] = {{L"Level", set_level, get_level}};
	HRESULT hr;

	hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&factory);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr == S_OK && create_device()) {
		hr = factory->RegisterEffectFromString(CLSID_Custom, custom_xml, bindings, 1, create_impl);
		CHECK(hr == S_OK, "hr %#lx", hr);
		RUN(test_pixel_shader);
		RUN(test_graph);
		RUN(test_resource_textures);
		RUN(test_vertex_shader);
		RUN(test_compute_shader);
		RUN(test_chains);
		RUN(test_source);
		RUN(test_precision);
		RUN(test_input_count);
		RUN(test_context);
	}
	return finish("d2custom");
}
