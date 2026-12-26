// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Direct2D geometries: combinations, outlines, areas, bounds, lengths, arcs.
 * They need no device. What the combinations cover is compared with what the
 * two geometries cover, at random points.
 */
#include "wintest.h"
#include <math.h>
#include <float.h>
#include <d2d1_1.h>
#include <d2d1helper.h>

static ID2D1Factory1 *factory;
static unsigned int seed = 12345;

static float rnd(float limit)
{
	seed = seed * 1103515245 + 12345;
	return ((seed >> 8) & 0xffff) * limit / 65536.0f;
}

static bool near_to(double a, double b, double eps)
{
	return fabs(a - b) <= eps;
}

static ID2D1PathGeometry *begin_path(ID2D1GeometrySink **sink)
{
	ID2D1PathGeometry *path = NULL;

	CHECK(factory->CreatePathGeometry(&path) == S_OK);
	CHECK(path->Open(sink) == S_OK);
	return path;
}

static void end_path(ID2D1GeometrySink *sink)
{
	HRESULT hr = sink->Close();

	CHECK(hr == S_OK, "hr %#lx", hr);
	sink->Release();
}

/* a polygon that may cross itself */
static ID2D1Geometry *random_polygon(int points, D2D1_FILL_MODE mode, bool grid)
{
	ID2D1GeometrySink *sink;
	ID2D1PathGeometry *path = begin_path(&sink);
	int i;

	sink->SetFillMode(mode);
	for (i = 0; i < points; i++) {
		D2D1_POINT_2F p = D2D1::Point2F(rnd(100), rnd(100));

		/* many points and lines of the two geometries are the same then */
		if (grid) p = D2D1::Point2F(floorf(p.x / 10) * 10, floorf(p.y / 10) * 10);
		if (i) sink->AddLine(p);
		else sink->BeginFigure(p, D2D1_FIGURE_BEGIN_FILLED);
	}
	sink->EndFigure(D2D1_FIGURE_END_CLOSED);
	end_path(sink);
	return path;
}

static float area_of(ID2D1Geometry *geometry)
{
	float area = -1;
	HRESULT hr = geometry->ComputeArea(NULL, 0.001f, &area);

	CHECK(hr == S_OK, "hr %#lx", hr);
	return area;
}

static ID2D1Geometry *combine(ID2D1Geometry *a, ID2D1Geometry *b, D2D1_COMBINE_MODE mode)
{
	ID2D1GeometrySink *sink;
	ID2D1PathGeometry *path = begin_path(&sink);
	HRESULT hr = a->CombineWithGeometry(b, mode, NULL, 0.001f, sink);

	CHECK(hr == S_OK, "hr %#lx", hr);
	end_path(sink);
	return path;
}

static bool contains(ID2D1Geometry *geometry, D2D1_POINT_2F p)
{
	BOOL ret = -1;
	HRESULT hr = geometry->FillContainsPoint(p, NULL, 0.0001f, &ret);

	if (hr != S_OK || (ret != TRUE && ret != FALSE)) CHECK(0, "hr %#lx, %d", hr, ret);
	return ret;
}

static bool on_border(ID2D1Geometry *geometry, D2D1_POINT_2F p)
{
	bool in = contains(geometry, p);
	const float d = 0.05f;

	return contains(geometry, D2D1::Point2F(p.x + d, p.y)) != in
			|| contains(geometry, D2D1::Point2F(p.x - d, p.y)) != in
			|| contains(geometry, D2D1::Point2F(p.x, p.y + d)) != in
			|| contains(geometry, D2D1::Point2F(p.x, p.y - d)) != in;
}

static void check_combinations(ID2D1Geometry *a, ID2D1Geometry *b, const char *name, int number)
{
	ID2D1Geometry *result[4], *outline_a, *outline_b;
	D2D1_GEOMETRY_RELATION relation;
	int i, mode, bad[4] = { 0 }, used = 0;
	float area[4], sum, area_a, area_b;
	ID2D1GeometrySink *sink;
	HRESULT hr;

	for (mode = 0; mode < 4; mode++) result[mode] = combine(a, b, (D2D1_COMBINE_MODE)mode);

	for (i = 0; i < 300; i++) {
		D2D1_POINT_2F p = D2D1::Point2F(rnd(110) - 5, rnd(110) - 5);
		bool in_a = contains(a, p), in_b = contains(b, p);

		if (on_border(a, p) || on_border(b, p)) continue;
		used++;
		bad[0] += contains(result[0], p) != (in_a || in_b);
		bad[1] += contains(result[1], p) != (in_a && in_b);
		bad[2] += contains(result[2], p) != (in_a != in_b);
		bad[3] += contains(result[3], p) != (in_a && !in_b);
	}
	CHECK(used > 100, "%s %d: only %d points", name, number, used);
	for (mode = 0; mode < 4; mode++)
		CHECK(!bad[mode], "%s %d, mode %d: %d of %d points", name, number, mode, bad[mode], used);

	/* the outline has the same area, without what is covered twice */
	outline_a = begin_path(&sink);
	hr = a->Outline(NULL, 0.001f, sink);
	CHECK(hr == S_OK, "hr %#lx", hr);
	end_path(sink);
	outline_b = begin_path(&sink);
	hr = b->Outline(NULL, 0.001f, sink);
	CHECK(hr == S_OK, "hr %#lx", hr);
	end_path(sink);
	area_a = area_of(outline_a);
	area_b = area_of(outline_b);

	for (mode = 0; mode < 4; mode++) area[mode] = area_of(result[mode]);
	sum = area_a + area_b;
	CHECK(near_to(area[0] + area[1], sum, 0.2 + sum * 1e-4), "%s %d: %f + %f, expected %f",
			name, number, area[0], area[1], sum);
	CHECK(near_to(area[2] + area[1], area[0], 0.2 + sum * 1e-4), "%s %d: %f + %f, expected %f",
			name, number, area[2], area[1], area[0]);
	CHECK(near_to(area[3] + area[1], area_a, 0.2 + sum * 1e-4), "%s %d: %f + %f, expected %f",
			name, number, area[3], area[1], area_a);

	hr = a->CompareWithGeometry(b, NULL, 0.001f, &relation);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (area[1] > 0.1f && area[3] > 0.1f && area[0] - area_a > 0.1f)
		CHECK(relation == D2D1_GEOMETRY_RELATION_OVERLAP, "%s %d: relation %d", name, number, relation);
	if (area[1] == 0.0f)
		CHECK(relation == D2D1_GEOMETRY_RELATION_DISJOINT, "%s %d: relation %d", name, number, relation);

	for (mode = 0; mode < 4; mode++) result[mode]->Release();
	outline_a->Release();
	outline_b->Release();
}

static void test_combine(void)
{
	ID2D1RectangleGeometry *rect, *rect2;
	ID2D1RoundedRectangleGeometry *round;
	ID2D1EllipseGeometry *ellipse;
	ID2D1Geometry *a, *b;
	int i;

	CHECK(factory->CreateRectangleGeometry(D2D1::RectF(10, 10, 60, 60), &rect) == S_OK);
	CHECK(factory->CreateRectangleGeometry(D2D1::RectF(30, 10, 90, 60), &rect2) == S_OK);
	CHECK(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(D2D1::RectF(20, 5, 80, 90), 12, 20),
			&round) == S_OK);
	CHECK(factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(50, 50), 40, 25), &ellipse) == S_OK);

	check_combinations(rect, rect2, "rectangles", 0);
	check_combinations(rect, rect, "same rectangle", 0);
	check_combinations(rect, round, "rounded", 0);
	check_combinations(round, ellipse, "rounded and ellipse", 0);
	check_combinations(ellipse, rect, "ellipse", 0);
	for (i = 0; i < 40; i++) {
		a = random_polygon(3 + i % 9, i & 1 ? D2D1_FILL_MODE_WINDING : D2D1_FILL_MODE_ALTERNATE, false);
		b = random_polygon(3 + i % 7, i & 2 ? D2D1_FILL_MODE_WINDING : D2D1_FILL_MODE_ALTERNATE, false);
		check_combinations(a, b, "polygons", i);
		a->Release();
		b->Release();
	}
	for (i = 0; i < 40; i++) {
		a = random_polygon(3 + i % 12, i & 1 ? D2D1_FILL_MODE_WINDING : D2D1_FILL_MODE_ALTERNATE, true);
		b = random_polygon(3 + i % 11, i & 2 ? D2D1_FILL_MODE_WINDING : D2D1_FILL_MODE_ALTERNATE, true);
		check_combinations(a, b, "grid", i);
		a->Release();
		b->Release();
	}
	rect->Release();
	rect2->Release();
	round->Release();
	ellipse->Release();
}

/* a border: a rounded rectangle without a smaller one */
static void test_border(void)
{
	ID2D1RoundedRectangleGeometry *outer, *inner;
	ID2D1PathGeometry *path;
	ID2D1GeometrySink *sink;
	UINT32 count = 0;
	ID2D1Geometry *ring;
	float area;

	CHECK(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(D2D1::RectF(0, 0, 100, 40), 8, 8),
			&outer) == S_OK);
	CHECK(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(D2D1::RectF(1, 1, 99, 39), 7, 7),
			&inner) == S_OK);
	ring = combine(outer, inner, D2D1_COMBINE_MODE_EXCLUDE);
	area = area_of(ring);
	/* 100 * 40 - 98 * 38, less what the corners cut off */
	CHECK(near_to(area, 276 - (4 - M_PI) * (64 - 49), 0.05), "area %f", area);
	CHECK(contains(ring, D2D1::Point2F(50, 0.5f)));
	CHECK(!contains(ring, D2D1::Point2F(50, 20)));
	CHECK(!contains(ring, D2D1::Point2F(0.5f, 0.5f)));
	CHECK(ring->QueryInterface(__uuidof(ID2D1PathGeometry), (void **)&path) == S_OK);
	CHECK(path->GetFigureCount(&count) == S_OK && count == 2, "%u figures", count);
	path->Release();

	/* nothing remains */
	path = begin_path(&sink);
	CHECK(inner->CombineWithGeometry(outer, D2D1_COMBINE_MODE_EXCLUDE, NULL, 0.25f, sink) == S_OK);
	end_path(sink);
	CHECK(path->GetFigureCount(&count) == S_OK && !count, "%u figures", count);
	path->Release();

	ring->Release();
	outer->Release();
	inner->Release();
}

static void test_arc(void)
{
	static const struct {
		D2D1_POINT_2F end;
		D2D1_SWEEP_DIRECTION sweep;
		D2D1_ARC_SIZE size;
		D2D1_RECT_F bounds;
		double angle;
	} tests[] = {
		/* from (10, 0), with radius 10 */
		{ { 0, 10 }, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL, { 0, 0, 10, 10 }, 90 },
		{ { 0, 10 }, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_LARGE, { -10, -10, 10, 10 }, 270 },
		{ { 0, 10 }, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL, { 0, 0, 10, 10 }, 90 },
		{ { 0, 10 }, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE, { 0, 0, 20, 20 }, 270 },
		{ { -10, 0 }, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL, { -10, 0, 10, 10 }, 180 },
		{ { -10, 0 }, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL, { -10, -10, 10, 0 }, 180 },
	};
	ID2D1GeometrySink *sink;
	ID2D1PathGeometry *path;
	D2D1_ARC_SEGMENT arc;
	D2D1_POINT_2F p, t;
	D2D1_RECT_F b;
	unsigned int i;
	UINT32 count;
	float length;

	for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		path = begin_path(&sink);
		sink->BeginFigure(D2D1::Point2F(10, 0), D2D1_FIGURE_BEGIN_FILLED);
		arc.point = tests[i].end;
		arc.size = D2D1::SizeF(10, 10);
		arc.rotationAngle = 0;
		arc.sweepDirection = tests[i].sweep;
		arc.arcSize = tests[i].size;
		sink->AddArc(&arc);
		sink->EndFigure(D2D1_FIGURE_END_OPEN);
		end_path(sink);

		CHECK(path->GetSegmentCount(&count) == S_OK && count == 1, "%u: %u segments", i, count);
		CHECK(path->GetBounds(NULL, &b) == S_OK);
		CHECK(near_to(b.left, tests[i].bounds.left, 0.1) && near_to(b.top, tests[i].bounds.top, 0.1)
				&& near_to(b.right, tests[i].bounds.right, 0.1)
				&& near_to(b.bottom, tests[i].bounds.bottom, 0.1),
				"%u: %f, %f, %f, %f", i, b.left, b.top, b.right, b.bottom);
		CHECK(path->ComputeLength(NULL, 0.0001f, &length) == S_OK);
		CHECK(near_to(length, tests[i].angle * M_PI / 18, 0.05), "%u: length %f", i, length);
		CHECK(path->ComputePointAtLength(length / 2, NULL, 0.0001f, &p, &t) == S_OK);
		CHECK(near_to(hypot(t.x, t.y), 1, 0.001), "%u: tangent %f, %f", i, t.x, t.y);
		if (tests[i].angle == 180) CHECK(near_to(p.x, 0, 0.05) && near_to(fabs(p.y), 10, 0.05),
				"%u: %f, %f", i, p.x, p.y);
		path->Release();
	}

	/* too small for the distance */
	path = begin_path(&sink);
	sink->BeginFigure(D2D1::Point2F(0, 0), D2D1_FIGURE_BEGIN_FILLED);
	arc.point = D2D1::Point2F(20, 0);
	arc.size = D2D1::SizeF(1, 1);
	arc.sweepDirection = D2D1_SWEEP_DIRECTION_CLOCKWISE;
	arc.arcSize = D2D1_ARC_SIZE_SMALL;
	sink->AddArc(&arc);
	sink->EndFigure(D2D1_FIGURE_END_CLOSED);
	end_path(sink);
	CHECK(path->GetBounds(NULL, &b) == S_OK);
	CHECK(near_to(b.left, 0, 0.1) && near_to(b.top, -10, 0.1) && near_to(b.right, 20, 0.1)
			&& near_to(b.bottom, 0, 0.1), "%f, %f, %f, %f", b.left, b.top, b.right, b.bottom);
	path->Release();
}

static void check_rect(const D2D1_RECT_F *b, float left, float top, float right, float bottom, int line)
{
	CHECK(near_to(b->left, left, 0.02) && near_to(b->top, top, 0.02) && near_to(b->right, right, 0.02)
			&& near_to(b->bottom, bottom, 0.02), "line %d: %f, %f, %f, %f", line,
			b->left, b->top, b->right, b->bottom);
}

/* what another sink receives of a path */
class recorder : public ID2D1GeometrySink
{
public:
	char log[200] = "";

	void add(const char *text) { strcat(log, text); }
	STDMETHODIMP QueryInterface(REFIID iid, void **out) { *out = NULL; return E_NOINTERFACE; }
	STDMETHODIMP_(ULONG) AddRef() { return 2; }
	STDMETHODIMP_(ULONG) Release() { return 1; }
	STDMETHODIMP_(void) SetFillMode(D2D1_FILL_MODE mode) { add(mode == D2D1_FILL_MODE_WINDING ? "W" : "A"); }
	STDMETHODIMP_(void) SetSegmentFlags(D2D1_PATH_SEGMENT flags) { }
	STDMETHODIMP_(void) BeginFigure(D2D1_POINT_2F p, D2D1_FIGURE_BEGIN begin)
	{ point(begin == D2D1_FIGURE_BEGIN_FILLED ? "F" : "H", p); }
	STDMETHODIMP_(void) AddLines(const D2D1_POINT_2F *p, UINT32 count)
	{ while (count--) point("L", *p++); }
	STDMETHODIMP_(void) AddBeziers(const D2D1_BEZIER_SEGMENT *b, UINT32 count)
	{ while (count--) point("B", (b++)->point3); }
	STDMETHODIMP_(void) EndFigure(D2D1_FIGURE_END end) { add(end == D2D1_FIGURE_END_CLOSED ? "C" : "O"); }
	STDMETHODIMP Close() { add("!"); return S_OK; }
	STDMETHODIMP_(void) AddLine(D2D1_POINT_2F p) { point("L", p); }
	STDMETHODIMP_(void) AddBezier(const D2D1_BEZIER_SEGMENT *b) { point("B", b->point3); }
	STDMETHODIMP_(void) AddQuadraticBezier(const D2D1_QUADRATIC_BEZIER_SEGMENT *b) { point("Q", b->point2); }
	STDMETHODIMP_(void) AddQuadraticBeziers(const D2D1_QUADRATIC_BEZIER_SEGMENT *b, UINT32 count)
	{ while (count--) point("Q", (b++)->point2); }
	STDMETHODIMP_(void) AddArc(const D2D1_ARC_SEGMENT *a) { point("R", a->point); }

private:
	void point(const char *text, D2D1_POINT_2F p)
	{
		sprintf(log + strlen(log), "%s%d,%d ", text, (int)p.x, (int)p.y);
	}
};

static void test_stream(void)
{
	ID2D1PathGeometry *path;
	ID2D1GeometrySink *sink;
	recorder got;

	path = begin_path(&sink);
	CHECK(FAILED(path->Stream(&got)));
	sink->SetFillMode(D2D1_FILL_MODE_WINDING);
	sink->BeginFigure(D2D1::Point2F(1, 2), D2D1_FIGURE_BEGIN_FILLED);
	sink->AddLine(D2D1::Point2F(3, 4));
	sink->AddLine(D2D1::Point2F(5, 6));
	sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(1, 1), D2D1::Point2F(2, 2), D2D1::Point2F(7, 8)));
	sink->EndFigure(D2D1_FIGURE_END_CLOSED);
	sink->BeginFigure(D2D1::Point2F(10, 20), D2D1_FIGURE_BEGIN_HOLLOW);
	sink->AddLine(D2D1::Point2F(30, 40));
	sink->EndFigure(D2D1_FIGURE_END_OPEN);
	end_path(sink);
	got.log[0] = 0;
	CHECK(path->Stream(&got) == S_OK);
	CHECK(!strcmp(got.log, "WF1,2 L3,4 L5,6 B7,8 CH10,20 L30,40 O"), "%s", got.log);
	path->Release();
}

static void test_bounds(void)
{
	ID2D1RoundedRectangleGeometry *round;
	ID2D1RectangleGeometry *rect;
	ID2D1EllipseGeometry *ellipse;
	ID2D1GeometryGroup *group;
	ID2D1Geometry *list[2];
	ID2D1PathGeometry *path;
	ID2D1GeometrySink *sink;
	ID2D1StrokeStyle *style;
	D2D1_MATRIX_3X2_F m;
	D2D1_RECT_F b;

	CHECK(factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(50, 40), 30, 10), &ellipse) == S_OK);
	CHECK(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(D2D1::RectF(10, 20, 50, 60), 5, 5),
			&round) == S_OK);
	CHECK(factory->CreateRectangleGeometry(D2D1::RectF(10, 20, 50, 60), &rect) == S_OK);

	CHECK(ellipse->GetBounds(NULL, &b) == S_OK);
	check_rect(&b, 20, 30, 80, 50, __LINE__);
	m = D2D1::Matrix3x2F::Rotation(90, D2D1::Point2F(50, 40));
	CHECK(ellipse->GetBounds(&m, &b) == S_OK);
	check_rect(&b, 40, 10, 60, 70, __LINE__);
	CHECK(round->GetBounds(NULL, &b) == S_OK);
	check_rect(&b, 10, 20, 50, 60, __LINE__);

	CHECK(rect->GetWidenedBounds(4, NULL, NULL, 0.01f, &b) == S_OK);
	check_rect(&b, 8, 18, 52, 62, __LINE__);
	CHECK(round->GetWidenedBounds(4, NULL, NULL, 0.01f, &b) == S_OK);
	check_rect(&b, 8, 18, 52, 62, __LINE__);
	CHECK(ellipse->GetWidenedBounds(2, NULL, NULL, 0.001f, &b) == S_OK);
	check_rect(&b, 19, 29, 81, 51, __LINE__);
	m = D2D1::Matrix3x2F::Scale(2, 3);
	CHECK(rect->GetWidenedBounds(4, NULL, &m, 0.01f, &b) == S_OK);
	check_rect(&b, 16, 54, 104, 186, __LINE__);

	/* a line, with the three kinds of ends */
	path = begin_path(&sink);
	sink->BeginFigure(D2D1::Point2F(10, 10), D2D1_FIGURE_BEGIN_HOLLOW);
	sink->AddLine(D2D1::Point2F(30, 10));
	sink->EndFigure(D2D1_FIGURE_END_OPEN);
	end_path(sink);
	CHECK(path->GetWidenedBounds(4, NULL, NULL, 0.01f, &b) == S_OK);
	check_rect(&b, 10, 8, 30, 12, __LINE__);
	CHECK(factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_SQUARE, D2D1_CAP_STYLE_ROUND),
			NULL, 0, &style) == S_OK);
	CHECK(path->GetWidenedBounds(4, style, NULL, 0.01f, &b) == S_OK);
	check_rect(&b, 8, 8, 32, 12, __LINE__);
	style->Release();
	path->Release();

	/* the tip of a corner of 90 degrees, and one that is not there because of the limit */
	path = begin_path(&sink);
	sink->BeginFigure(D2D1::Point2F(0, 10), D2D1_FIGURE_BEGIN_HOLLOW);
	sink->AddLine(D2D1::Point2F(10, 0));
	sink->AddLine(D2D1::Point2F(20, 10));
	sink->EndFigure(D2D1_FIGURE_END_OPEN);
	end_path(sink);
	CHECK(path->GetWidenedBounds(2, NULL, NULL, 0.01f, &b) == S_OK);
	CHECK(near_to(b.top, -M_SQRT2, 0.01), "top %f", b.top);
	CHECK(factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
			D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER_OR_BEVEL, 1.0f), NULL, 0, &style) == S_OK);
	CHECK(path->GetWidenedBounds(2, style, NULL, 0.01f, &b) == S_OK);
	CHECK(near_to(b.top, -M_SQRT1_2, 0.01), "top %f", b.top);
	style->Release();
	path->Release();

	/* the group: the ellipse and the rectangle overlap */
	list[0] = ellipse;
	list[1] = rect;
	CHECK(factory->CreateGeometryGroup(D2D1_FILL_MODE_ALTERNATE, list, 2, &group) == S_OK);
	CHECK(contains(group, D2D1::Point2F(15, 25)));
	CHECK(contains(group, D2D1::Point2F(70, 40)));
	CHECK(!contains(group, D2D1::Point2F(45, 40)));
	group->Release();
	CHECK(factory->CreateGeometryGroup(D2D1_FILL_MODE_WINDING, list, 2, &group) == S_OK);
	CHECK(contains(group, D2D1::Point2F(45, 40)));
	group->Release();

	ellipse->Release();
	round->Release();
	rect->Release();
}

int main(void)
{
	HRESULT hr;

	hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&factory);
	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr == S_OK) {
		RUN(test_combine);
		RUN(test_border);
		RUN(test_arc);
		RUN(test_bounds);
		RUN(test_stream);
		factory->Release();
	}
	return finish("d2d");
}
