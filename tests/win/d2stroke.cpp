// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * What a pen covers in Direct2D: caps, joins, miter limits, dashes, widths that ignore the transform,
 * segments that are not drawn. The test finds out itself for points of a grid whether they belong to a
 * stroke, and compares that with ID2D1Geometry::Widen(), StrokeContainsPoint(), GetWidenedBounds() and
 * with what DrawGeometry() draws.
 */
#include "d2dutil.h"
#include <vector>

struct vec { double x, y; };

static vec operator+(vec a, vec b) { return {a.x + b.x, a.y + b.y}; }
static vec operator-(vec a, vec b) { return {a.x - b.x, a.y - b.y}; }
static vec operator*(vec a, double f) { return {a.x * f, a.y * f}; }
static double dot(vec a, vec b) { return a.x * b.x + a.y * b.y; }
static double cross(vec a, vec b) { return a.x * b.y - a.y * b.x; }
static double size(vec a) { return hypot(a.x, a.y); }

struct pen {
	double width;
	D2D1_STROKE_STYLE_PROPERTIES1 style;
	std::vector<float> dashes;
};

static struct pen make_pen(double width)
{
	struct pen p;

	p.width = width;
	memset(&p.style, 0, sizeof(p.style));
	p.style.miterLimit = 10;
	return p;
}

static ID2D1StrokeStyle1 *create_style(const struct pen &pen)
{
	ID2D1StrokeStyle1 *style = NULL;
	HRESULT hr;

	hr = factory->CreateStrokeStyle(&pen.style, pen.dashes.empty() ? NULL : pen.dashes.data(),
					(UINT32)pen.dashes.size(), &style);
	CHECK(hr == S_OK, "hr %#lx", hr);
	return style;
}

/* p is relative to the end of a line with the direction d */
static bool in_cap(D2D1_CAP_STYLE cap, vec p, vec d, double r)
{
	double along = dot(p, d), side = fabs(cross(p, d));

	if (along < 0)
		return false;
	switch (cap) {
	case D2D1_CAP_STYLE_SQUARE: return along <= r && side <= r;
	case D2D1_CAP_STYLE_ROUND: return size(p) <= r;
	case D2D1_CAP_STYLE_TRIANGLE: return along + side <= r;
	default: return false;
	}
}

/* p is relative to a corner between lines with the directions a and b */
static bool in_join(const struct pen &pen, vec p, vec a, vec b, double r)
{
	double outer = cross(a, b) > 0 ? -1 : 1, half = sqrt(max(0.0, (1 + dot(a, b)) / 2)), limit = pen.style.miterLimit;
	vec na = {-a.y * outer, a.x * outer}, nb = {-b.y * outer, b.x * outer}, m = na + nb;
	D2D1_LINE_JOIN join = pen.style.lineJoin;

	if (dot(p, a) < 0 || dot(p, b) > 0)
		return false;
	if (join == D2D1_LINE_JOIN_ROUND)
		return size(p) <= r;
	if (size(m) < 1e-6)
		m = a;
	m = m * (1 / size(m));
	if (join == D2D1_LINE_JOIN_BEVEL || (join == D2D1_LINE_JOIN_MITER_OR_BEVEL && half * limit < 1))
		return dot(p, m) <= r * half;
	return dot(p, na) <= r && dot(p, nb) <= r && dot(p, m) <= r * max(limit, 1.0);
}

/* lines that follow each other, with ends or closed */
struct run {
	std::vector<vec> v, dir;
	std::vector<double> length;
	D2D1_CAP_STYLE start, end;
	bool closed;

	run(const std::vector<vec> &points, bool is_closed, D2D1_CAP_STYLE start_cap, D2D1_CAP_STYLE end_cap)
		: v(points), start(start_cap), end(end_cap), closed(is_closed)
	{
		for (size_t i = 0; i < (closed ? v.size() : v.size() - 1); i++) {
			vec d = v[(i + 1) % v.size()] - v[i];

			length.push_back(size(d));
			dir.push_back(d * (1 / size(d)));
		}
	}

	bool contains(const struct pen &pen, vec p, double r) const
	{
		size_t count = dir.size();

		for (size_t i = 0; i < count; i++) {
			double along = dot(p - v[i], dir[i]);

			if (along >= 0 && along <= length[i] && fabs(cross(p - v[i], dir[i])) <= r)
				return true;
		}
		for (size_t i = closed ? 0 : 1; i < count; i++)
			if (in_join(pen, p - v[i], dir[(i + count - 1) % count], dir[i], r))
				return true;
		return !closed && (in_cap(start, p - v[0], dir[0] * -1, r) || in_cap(end, p - v.back(), dir.back(), r));
	}
};

/* the part of the lines between two distances from the start; the start is a corner like others if they are closed */
static std::vector<vec> get_part(const std::vector<vec> &v, bool closed, double from, double to)
{
	size_t n = v.size(), count = closed ? n : n - 1;
	std::vector<vec> ret;
	double pos = 0;

	for (size_t i = 0; pos < to - 1e-9; i++) {
		vec a = v[i % count], b = v[(i % count + 1) % n];
		double length = size(b - a);

		if (pos + length > from + 1e-9) {
			ret.push_back(pos >= from ? a : a + (b - a) * ((from - pos) / length));
			if (pos + length >= to - 1e-9) {
				ret.push_back(a + (b - a) * ((to - pos) / length));
				break;
			}
		}
		pos += length;
	}
	return ret;
}

/* The dashes. None of them may begin or end exactly at a corner. */
static std::vector<run> get_runs(const struct pen &pen, const std::vector<vec> &v, bool closed, double r)
{
	double total = 0, pattern = 0, pos;
	std::vector<double> dashes;
	size_t n = v.size(), i;
	std::vector<run> ret;

	if (pen.dashes.empty()) {
		ret.push_back(run(v, closed, pen.style.startCap, pen.style.endCap));
		return ret;
	}

	for (i = 0; i < (closed ? n : n - 1); i++)
		total += size(v[(i + 1) % n] - v[i]);
	for (int k = 0; k < 2; k++)
		for (float d : pen.dashes)
			dashes.push_back(d * r * 2);
	for (double d : dashes)
		pattern += d;

	pos = -fmod(pen.style.dashOffset * r * 2, pattern);
	if (pos > 0)
		pos -= pattern;
	/* intervals of distances */
	std::vector<std::pair<double, double>> on;
	for (i = 0; pos < total; pos += dashes[i], i = (i + 1) % dashes.size())
		if (!(i & 1) && pos + dashes[i] > 0)
			on.push_back({max(pos, 0.0), min(pos + dashes[i], total)});
	bool starts = !on.empty() && on[0].first == 0, ends = !on.empty() && on.back().second == total;

	if (closed && starts && ends) {
		if (on.size() == 1) {
			ret.push_back(run(v, true, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT));
			return ret;
		}
		/* goes on at the other side of the start */
		on.back().second = total + on[0].second;
		on.erase(on.begin());
	}
	for (i = 0; i < on.size(); i++) {
		D2D1_CAP_STYLE start = pen.style.dashCap, end = pen.style.dashCap;

		if (!closed && !i && starts)
			start = pen.style.startCap;
		if (!closed && i == on.size() - 1 && ends)
			end = pen.style.endCap;
		ret.push_back(run(get_part(v, closed, on[i].first, on[i].second), false, start, end));
	}
	return ret;
}

static vec apply(const D2D1_MATRIX_3X2_F &m, vec p)
{
	return {p.x * m._11 + p.y * m._21 + m._31, p.x * m._12 + p.y * m._22 + m._32};
}

/* a pen that follows some lines, at a resolution */
struct stroke {
	const struct pen &pen;
	D2D1_MATRIX_3X2_F inverse;
	std::vector<run> runs;
	double r;

	stroke(const struct pen &pen, const std::vector<vec> &v, bool closed, const D2D1_MATRIX_3X2_F &m, double dpi)
		: pen(pen), inverse(m), r(pen.width / 2)
	{
		std::vector<vec> points = v;

		D2D1InvertMatrix(&inverse);
		if (pen.style.transformType != D2D1_STROKE_TRANSFORM_TYPE_NORMAL)
			for (vec &q : points)
				q = apply(m, q);
		if (pen.style.transformType == D2D1_STROKE_TRANSFORM_TYPE_HAIRLINE)
			r = 48 / dpi;
		runs = get_runs(pen, points, closed, r);
	}

	/* 1: inside, 0: outside, -1: too close to the edge */
	int side(vec p, double margin) const
	{
		int ret = -1;

		for (int i = 0; i < 25; i++) {
			vec q = {p.x + (i % 5 - 2) * margin / 2, p.y + (i / 5 - 2) * margin / 2};
			int in = 0;

			if (pen.style.transformType == D2D1_STROKE_TRANSFORM_TYPE_NORMAL)
				q = apply(inverse, q);
			for (const run &run : runs)
				if ((in = run.contains(pen, q, r)))
					break;
			if (i && in != ret)
				return -1;
			ret = in;
		}
		return ret;
	}
};

static ID2D1PathGeometry *create_figure(const std::vector<vec> &v, bool closed)
{
	ID2D1PathGeometry *path;
	ID2D1GeometrySink *sink;

	CHECK(factory->CreatePathGeometry(&path) == S_OK);
	CHECK(path->Open(&sink) == S_OK);
	sink->BeginFigure(D2D1::Point2F((float)v[0].x, (float)v[0].y), D2D1_FIGURE_BEGIN_HOLLOW);
	for (size_t i = 1; i < v.size(); i++)
		sink->AddLine(D2D1::Point2F((float)v[i].x, (float)v[i].y));
	sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
	CHECK(sink->Close() == S_OK);
	sink->Release();
	return path;
}

static ID2D1PathGeometry *widen(ID2D1Geometry *geometry, double width, ID2D1StrokeStyle *style,
				const D2D1_MATRIX_3X2_F *m)
{
	ID2D1PathGeometry *path;
	ID2D1GeometrySink *sink;
	HRESULT hr;

	CHECK(factory->CreatePathGeometry(&path) == S_OK);
	CHECK(path->Open(&sink) == S_OK);
	hr = geometry->Widen((float)width, style, m, 0.01f, sink);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = sink->Close();
	CHECK(hr == S_OK, "hr %#lx", hr);
	sink->Release();
	return path;
}

/* the bounds of a stroke, from its outline */
static void check_bounds(const char *name, ID2D1Geometry *geometry, double width, ID2D1StrokeStyle *style,
			 const D2D1_MATRIX_3X2_F *m)
{
	ID2D1PathGeometry *path = widen(geometry, width, style, m);
	D2D1_RECT_F got, want;
	HRESULT hr;

	hr = geometry->GetWidenedBounds((float)width, style, m, 0.01f, &got);
	CHECK(hr == S_OK, "hr %#lx", hr);
	CHECK(path->GetBounds(NULL, &want) == S_OK);
	CHECK((got.left > got.right && want.left > want.right)
	      || (fabsf(got.left - want.left) < 0.03f && fabsf(got.top - want.top) < 0.03f
	      && fabsf(got.right - want.right) < 0.03f && fabsf(got.bottom - want.bottom) < 0.03f),
	      "%s: got %f,%f - %f,%f, want %f,%f - %f,%f", name, got.left, got.top, got.right, got.bottom,
	      want.left, want.top, want.right, want.bottom);
	path->Release();
}

static void check_figure(const char *name, const struct pen &pen, const std::vector<vec> &v, bool closed,
			 const D2D1_MATRIX_3X2_F &m, float dpi = 96)
{
	ID2D1PathGeometry *path = create_figure(v, closed), *widened;
	const struct stroke want(pen, v, closed, m, 96), want_drawn(pen, v, closed, m, dpi);
	ID2D1StrokeStyle1 *style = create_style(pen);
	int in = 0, bad_widen = 0, bad_contains = 0, bad_draw = 0;
	static int number;
	BOOL contains;

	widened = widen(path, pen.width, style, &m);
	begin(0, 0, 0, 0);
	context->SetDpi(dpi, dpi);
	context->SetTransform(m);
	context->DrawGeometry(path, brush(1, 0.5f, 0, 0.5f), (float)pen.width, style);
	end(S_OK, __LINE__);
	number++;

	for (int y = 0; y < SIZE; y++) {
		for (int x = 0; x < SIZE; x++) {
			/* the slow ones only for a part of the points */
			bool all = (x + y * 5 + number) % 13 == 0;
			vec p = {(x + 0.5) * 96 / dpi, (y + 0.5) * 96 / dpi};
			D2D1_POINT_2F q = D2D1::Point2F((float)p.x, (float)p.y);
			int side;

			/* Widen() doesn't know a resolution */
			side = all ? want.side(p, 0.03) : -1;
			if (side >= 0) {
				if (widened->FillContainsPoint(q, NULL, 0.001f, &contains) != S_OK || !contains != !side)
					bad_widen++;
				if (path->StrokeContainsPoint(q, (float)pen.width, style, &m, 0.001f, &contains) != S_OK
				    || !contains != !side)
					bad_contains++;
			}
			side = want_drawn.side(p, 0.15 * 96 / dpi);
			if (side >= 0) {
				in += side;
				if (!same(pixel(x, y), side ? premultiplied(1, 0.5f, 0, 0.5f) : premultiplied(0, 0, 0, 0)))
					bad_draw++;
			}
		}
	}
	CHECK(!bad_widen, "%s: %d wrong points with Widen()", name, bad_widen);
	CHECK(!bad_contains, "%s: %d wrong points with StrokeContainsPoint()", name, bad_contains);
	CHECK(!bad_draw, "%s: %d wrong pixels, %d inside", name, bad_draw, in);
	check_bounds(name, path, pen.width, style, &m);

	widened->Release();
	style->Release();
	path->Release();
}

static const D2D1_CAP_STYLE caps[] = {
	D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_SQUARE, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_TRIANGLE
};

static const D2D1_LINE_JOIN joins[] = {
	D2D1_LINE_JOIN_MITER, D2D1_LINE_JOIN_BEVEL, D2D1_LINE_JOIN_ROUND, D2D1_LINE_JOIN_MITER_OR_BEVEL
};

static const D2D1_STROKE_TRANSFORM_TYPE types[] = {
	D2D1_STROKE_TRANSFORM_TYPE_NORMAL, D2D1_STROKE_TRANSFORM_TYPE_FIXED, D2D1_STROKE_TRANSFORM_TYPE_HAIRLINE
};

static void test_simple(void)
{
	const D2D1_MATRIX_3X2_F identity = D2D1::Matrix3x2F::Identity();
	const std::vector<vec> line = {{12.3, 20.2}, {47.7, 40.6}};
	const std::vector<vec> corner = {{12.3, 50.2}, {33.7, 12.6}, {52.1, 48.3}};
	const std::vector<vec> sharp = {{12.3, 40.2}, {45.7, 33.6}, {14.1, 29.3}};
	const std::vector<vec> back = {{12.3, 30.2}, {40.7, 30.2}, {20.1, 30.2}};
	char name[100];

	for (D2D1_CAP_STYLE start : caps) {
		for (D2D1_CAP_STYLE last : caps) {
			struct pen pen = make_pen(9);

			pen.style.startCap = start;
			pen.style.endCap = last;
			sprintf(name, "caps %d %d", start, last);
			check_figure(name, pen, line, false, identity);
			check_figure(name, pen, corner, false, identity);
		}
	}
	for (D2D1_LINE_JOIN join : joins) {
		for (float limit : {0.5f, 1.5f, 3.0f, 10.0f}) {
			struct pen pen = make_pen(5);

			pen.style.lineJoin = join;
			pen.style.miterLimit = limit;
			sprintf(name, "join %d limit %.1f", join, limit);
			for (int closed = 0; closed < 2; closed++) {
				check_figure(name, pen, corner, closed, identity);
				check_figure(name, pen, sharp, closed, identity);
			}
			check_figure(name, pen, back, false, identity);
		}
	}
}

static void test_dashes(void)
{
	const D2D1_MATRIX_3X2_F identity = D2D1::Matrix3x2F::Identity();
	const std::vector<vec> triangle = {{10.3, 52.2}, {31.7, 9.6}, {55.1, 50.3}};
	static const std::vector<float> patterns[] = {
		{2, 2}, {3, 1.5f}, {1}, {4, 1, 1, 1}, {2.5f, 1, 0.7f}, {100, 1}, {1, 100},
	};
	char name[100];

	for (const std::vector<float> &dashes : patterns) {
		for (float offset : {0.0f, 1.1f, 2.7f, -0.6f, 31.4f}) {
			for (D2D1_CAP_STYLE cap : caps) {
				struct pen pen = make_pen(4);

				pen.style.dashStyle = D2D1_DASH_STYLE_CUSTOM;
				pen.style.dashOffset = offset;
				pen.style.dashCap = cap;
				pen.style.endCap = D2D1_CAP_STYLE_TRIANGLE;
				pen.dashes = dashes;
				sprintf(name, "%d dashes of %.1f, offset %.1f, cap %d", (int)dashes.size(), dashes[0],
					offset, cap);
				check_figure(name, pen, triangle, false, identity);
				check_figure(name, pen, triangle, true, identity);
			}
		}
	}
}

static void test_transforms(void)
{
	const std::vector<vec> figure = {{2.3, 11.2}, {7.7, 2.6}, {12.1, 9.3}, {5.2, 6.1}};
	const D2D1_MATRIX_3X2_F matrices[] = {
		D2D1::Matrix3x2F::Scale(4, 4) * D2D1::Matrix3x2F::Translation(2, 3),
		D2D1::Matrix3x2F::Scale(2, 5),
		D2D1::Matrix3x2F::Rotation(30) * D2D1::Matrix3x2F::Scale(3, 3) * D2D1::Matrix3x2F::Translation(20, 3),
		D2D1::Matrix3x2F::Skew(30, 0) * D2D1::Matrix3x2F::Scale(3, 3),
		D2D1::Matrix3x2F::Scale(-4, 3) * D2D1::Matrix3x2F::Translation(58, 3),
	};
	char name[100];

	for (D2D1_STROKE_TRANSFORM_TYPE type : types) {
		for (size_t i = 0; i < sizeof(matrices) / sizeof(matrices[0]); i++) {
			for (int dashed = 0; dashed < 2; dashed++) {
				struct pen pen = make_pen(type == D2D1_STROKE_TRANSFORM_TYPE_NORMAL ? 1.7 : 4.3);

				pen.style.transformType = type;
				pen.style.lineJoin = joins[i % 4];
				pen.style.startCap = D2D1_CAP_STYLE_ROUND;
				pen.style.endCap = D2D1_CAP_STYLE_SQUARE;
				if (dashed) {
					pen.style.dashStyle = D2D1_DASH_STYLE_CUSTOM;
					pen.style.dashCap = D2D1_CAP_STYLE_TRIANGLE;
					pen.dashes = {2, 1.3f};
				}
				sprintf(name, "type %d, matrix %d, dashed %d", type, (int)i, dashed);
				check_figure(name, pen, figure, false, matrices[i]);
				check_figure(name, pen, figure, true, matrices[i]);
			}
		}
	}

	/* the width of a hairline is one pixel, and others get larger with the resolution */
	for (D2D1_STROKE_TRANSFORM_TYPE type : types) {
		struct pen pen = make_pen(2);

		pen.style.transformType = type;
		sprintf(name, "type %d, 192 dpi", type);
		check_figure(name, pen, figure, true, D2D1::Matrix3x2F::Scale(2, 2), 192);
	}
}

static double next_random(void)
{
	static UINT32 state = 12345;

	state = state * 1103515245 + 12345;
	return ((state >> 8) & 0xffff) / 65536.0;
}

static void test_random(void)
{
	int shapes = getenv("FUZZ") ? atoi(getenv("FUZZ")) : 150;
	char name[100];

	for (int i = 0; i < shapes; i++) {
		struct pen pen = make_pen(0.5 + next_random() * 12);
		std::vector<vec> v;
		int count = 2 + (int)(next_random() * 5);
		bool closed = count > 2 && next_random() < 0.5;

		for (int k = 0; k < count; k++)
			v.push_back({5 + next_random() * 54, 5 + next_random() * 54});
		pen.style.startCap = caps[(int)(next_random() * 4)];
		pen.style.endCap = caps[(int)(next_random() * 4)];
		pen.style.dashCap = caps[(int)(next_random() * 4)];
		pen.style.lineJoin = joins[(int)(next_random() * 4)];
		pen.style.miterLimit = (float)(next_random() * 8);
		if (next_random() < 0.6) {
			count = 1 + (int)(next_random() * 5);
			pen.style.dashStyle = D2D1_DASH_STYLE_CUSTOM;
			pen.style.dashOffset = (float)(next_random() * 20 - 10);
			for (int k = 0; k < count; k++)
				pen.dashes.push_back((float)(0.2 + next_random() * 4));
		}
		sprintf(name, "random %d", i);
		check_figure(name, pen, v, closed, D2D1::Matrix3x2F::Identity());
	}
}

static double get_area(ID2D1Geometry *geometry)
{
	float area = -1;

	CHECK(geometry->ComputeArea(NULL, 0.001f, &area) == S_OK);
	return area;
}

/* Curves consist of lines, so that they are a bit smaller. */
static void check_area(int line, ID2D1Geometry *geometry, double width, ID2D1StrokeStyle *style, double want,
		       double error = 0.002)
{
	ID2D1PathGeometry *path = widen(geometry, width, style, NULL);
	double got = get_area(path);

	CHECK(fabs(got - want) <= want * error + 0.001, "line %d: area %f, want %f", line, got, want);
	path->Release();
}

static ID2D1StrokeStyle *simple_style(D2D1_DASH_STYLE dash, D2D1_CAP_STYLE cap, D2D1_LINE_JOIN join = D2D1_LINE_JOIN_MITER,
				      float offset = 0)
{
	D2D1_STROKE_STYLE_PROPERTIES properties = D2D1::StrokeStyleProperties(cap, cap, cap, join, 10, dash, offset);
	ID2D1StrokeStyle *style;

	CHECK(factory->CreateStrokeStyle(&properties, NULL, 0, &style) == S_OK);
	return style;
}

/* Dashes that meet corners and ends, points, all types of geometries. */
static void test_areas(void)
{
	ID2D1RoundedRectangleGeometry *round;
	ID2D1TransformedGeometry *transformed, *nested;
	ID2D1RectangleGeometry *rect, *thin;
	ID2D1EllipseGeometry *ellipse;
	ID2D1GeometryGroup *group;
	ID2D1PathGeometry *path;
	ID2D1StrokeStyle *style;
	ID2D1Geometry *list[2];
	D2D1_MATRIX_3X2_F m;
	BOOL contains;

	CHECK(factory->CreateRectangleGeometry(D2D1::RectF(10, 10, 50, 50), &rect) == S_OK);
	CHECK(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(D2D1::RectF(10, 10, 50, 40), 8, 8), &round) == S_OK);
	CHECK(factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(30, 30), 20, 20), &ellipse) == S_OK);

	check_area(__LINE__, rect, 4, NULL, 44 * 44 - 36 * 36);
	check_area(__LINE__, round, 4, NULL, 4 * (2 * 24 + 2 * 14 + 2 * M_PI * 8));
	check_area(__LINE__, ellipse, 4, NULL, 4 * 2 * M_PI * 20);
	/* thicker than the ellipse */
	check_area(__LINE__, ellipse, 50, NULL, M_PI * 45 * 45);

	/* 20 dashes and 20 gaps of 2 * 2; they end at the corners */
	style = simple_style(D2D1_DASH_STYLE_DASH, D2D1_CAP_STYLE_FLAT);
	check_area(__LINE__, rect, 2, style, 20 * 8);
	check_area(__LINE__, ellipse, 2, style, 16 * 8);
	style->Release();

	/* 40 points at each distance of 4, those at the corners only at one side of them */
	style = simple_style(D2D1_DASH_STYLE_DOT, D2D1_CAP_STYLE_SQUARE);
	check_area(__LINE__, rect, 2, style, 40 * 4);
	style->Release();
	style = simple_style(D2D1_DASH_STYLE_DOT, D2D1_CAP_STYLE_ROUND);
	check_area(__LINE__, rect, 2, style, 40 * M_PI, 0.015);
	style->Release();

	/* an open line that ends with a gap has a point there */
	path = create_figure({{10, 10}, {18, 10}}, false);
	style = simple_style(D2D1_DASH_STYLE_DASH, D2D1_CAP_STYLE_SQUARE);
	check_area(__LINE__, path, 2, style, 6 * 2 + 2 * 2);
	style->Release();
	path->Release();

	/* points */
	path = create_figure({{10, 10}, {10, 10}}, false);
	check_area(__LINE__, path, 4, NULL, 0);
	for (D2D1_CAP_STYLE cap : caps) {
		static const double areas[] = {0, 16, 4 * M_PI, 8};

		style = simple_style(D2D1_DASH_STYLE_SOLID, cap);
		check_area(__LINE__, path, 4, style, areas[cap], 0.01);
		style->Release();
	}
	path->Release();

	/* a rectangle without a height is a line that is longer by the width */
	CHECK(factory->CreateRectangleGeometry(D2D1::RectF(10, 10, 50, 10), &thin) == S_OK);
	check_area(__LINE__, thin, 4, NULL, 44 * 4);
	begin(0, 0, 0, 0);
	context->DrawGeometry(thin, brush(1, 0, 0, 1), 4);
	end(S_OK, __LINE__);
	{
		const char *name = "thin rectangle";

		PIXEL(8, 9, premultiplied(1, 0, 0, 1));
		PIXEL(7, 9, premultiplied(0, 0, 0, 0));
		PIXEL(51, 9, premultiplied(1, 0, 0, 1));
		PIXEL(52, 9, premultiplied(0, 0, 0, 0));
	}
	thin->Release();

	/* The width is not subject to the transform of the geometry, not even of two. */
	m = D2D1::Matrix3x2F::Scale(0.5f, 0.25f);
	CHECK(factory->CreateTransformedGeometry(rect, m, &transformed) == S_OK);
	check_area(__LINE__, transformed, 2, NULL, 22 * 12 - 18 * 8);
	m = D2D1::Matrix3x2F::Scale(1, 2);
	CHECK(factory->CreateTransformedGeometry(transformed, m, &nested) == S_OK);
	check_area(__LINE__, nested, 2, NULL, 22 * 22 - 18 * 18);
	CHECK(fabs(get_area(nested) - 400) < 0.01, "area %f", get_area(nested));
	CHECK(nested->StrokeContainsPoint(D2D1::Point2F(5.9f, 15), 2, NULL, NULL, 0.001f, &contains) == S_OK && contains);
	CHECK(nested->StrokeContainsPoint(D2D1::Point2F(6.1f, 15), 2, NULL, NULL, 0.001f, &contains) == S_OK && !contains);
	CHECK(nested->FillContainsPoint(D2D1::Point2F(24.9f, 24.9f), NULL, 0.001f, &contains) == S_OK && contains);
	CHECK(nested->FillContainsPoint(D2D1::Point2F(25.1f, 24.9f), NULL, 0.001f, &contains) == S_OK && !contains);
	nested->Release();
	transformed->Release();

	/* a group is drawn like all of its geometries together */
	list[0] = ellipse;
	list[1] = rect;
	CHECK(factory->CreateGeometryGroup(D2D1_FILL_MODE_ALTERNATE, list, 2, &group) == S_OK);
	begin(0, 0, 0, 0);
	context->FillGeometry(group, brush(1, 0, 0, 1));
	context->DrawGeometry(group, brush(0, 1, 0, 1), 2);
	end(S_OK, __LINE__);
	{
		const char *name = "group";

		PIXEL(30, 30, premultiplied(0, 0, 0, 0));
		PIXEL(12, 12, premultiplied(1, 0, 0, 1));
		PIXEL(47, 47, premultiplied(1, 0, 0, 1));
		PIXEL(9, 20, premultiplied(0, 1, 0, 1));
		PIXEL(8, 20, premultiplied(0, 0, 0, 0));
		PIXEL(44, 15, premultiplied(0, 1, 0, 1));
	}
	CHECK(group->StrokeContainsPoint(D2D1::Point2F(10.5f, 12), 2, NULL, NULL, 0.001f, &contains) == S_OK && contains);
	CHECK(group->StrokeContainsPoint(D2D1::Point2F(13, 13), 2, NULL, NULL, 0.001f, &contains) == S_OK && !contains);
	group->Release();

	/* the types of ID2D1RenderTarget's own functions */
	style = simple_style(D2D1_DASH_STYLE_DASH, D2D1_CAP_STYLE_FLAT);
	begin(0, 0, 0, 0);
	context->DrawLine(D2D1::Point2F(4, 4), D2D1::Point2F(60, 4), brush(1, 0, 0, 1), 2, style);
	context->DrawRectangle(D2D1::RectF(4, 10, 60, 60), brush(1, 0, 0, 1), 2, style);
	context->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(30, 35), 20, 20), brush(1, 0, 0, 1), 2, style);
	end(S_OK, __LINE__);
	{
		const char *name = "dashed";
		int count = 0;

		for (int x = 0; x < SIZE; x++) {
			PIXEL(x, 4, premultiplied(x >= 4 && x < 60 && !((x - 4) & 4) ? 1 : 0, 0, 0,
						  x >= 4 && x < 60 && !((x - 4) & 4) ? 1 : 0));
			if (x > 4 && x < 60)
				count += image[10][x] >> 24 ? 1 : 0;
		}
		CHECK(count >= 27 && count <= 29, "%d pixels", count);
		count = 0;
		for (int y = 12; y < 59; y++)
			for (int x = 6; x < 59; x++)
				count += image[y][x] >> 24 ? 1 : 0;
		CHECK(abs(count - 126) < 12, "%d pixels", count);
	}
	style->Release();

	rect->Release();
	round->Release();
	ellipse->Release();
}

class flag_sink : public ID2D1SimplifiedGeometrySink {
public:
	std::vector<int> flags;
	int current = 0;

	STDMETHOD(QueryInterface)(REFIID, void **) override { return E_NOINTERFACE; }
	STDMETHOD_(ULONG, AddRef)() override { return 2; }
	STDMETHOD_(ULONG, Release)() override { return 1; }
	STDMETHOD_(void, SetFillMode)(D2D1_FILL_MODE) override { }
	STDMETHOD_(void, SetSegmentFlags)(D2D1_PATH_SEGMENT f) override { current = f; }
	STDMETHOD_(void, BeginFigure)(D2D1_POINT_2F, D2D1_FIGURE_BEGIN) override { }
	STDMETHOD_(void, AddLines)(const D2D1_POINT_2F *, UINT32 count) override { while (count--) flags.push_back(current); }
	STDMETHOD_(void, AddBeziers)(const D2D1_BEZIER_SEGMENT *, UINT32 count) override { while (count--) flags.push_back(current); }
	STDMETHOD_(void, EndFigure)(D2D1_FIGURE_END) override { flags.push_back(current); }
	STDMETHOD(Close)() override { return S_OK; }
};

/* Lines that are not drawn, and those with a round corner before them. */
static void test_flags(void)
{
	ID2D1PathGeometry *path;
	ID2D1GeometrySink *sink;
	flag_sink flags;
	BOOL contains;

	CHECK(factory->CreatePathGeometry(&path) == S_OK);
	CHECK(path->Open(&sink) == S_OK);
	sink->BeginFigure(D2D1::Point2F(10, 10), D2D1_FIGURE_BEGIN_FILLED);
	sink->SetSegmentFlags(D2D1_PATH_SEGMENT_FORCE_UNSTROKED);
	sink->AddLine(D2D1::Point2F(50, 10));
	sink->SetSegmentFlags(D2D1_PATH_SEGMENT_NONE);
	sink->AddLine(D2D1::Point2F(50, 50));
	sink->SetSegmentFlags(D2D1_PATH_SEGMENT_FORCE_ROUND_LINE_JOIN);
	sink->AddLine(D2D1::Point2F(10, 50));
	sink->SetSegmentFlags(D2D1_PATH_SEGMENT_NONE);
	sink->EndFigure(D2D1_FIGURE_END_CLOSED);
	CHECK(sink->Close() == S_OK);
	sink->Release();

	begin(0, 0, 0, 0);
	context->FillGeometry(path, brush(1, 0, 0, 1));
	context->DrawGeometry(path, brush(0, 1, 0, 1), 8);
	end(S_OK, __LINE__);
	{
		const char *name = "flags";
		colour red = premultiplied(1, 0, 0, 1), green = premultiplied(0, 1, 0, 1), none = premultiplied(0, 0, 0, 0);

		PIXEL(30, 10, red);
		PIXEL(30, 9, none);
		PIXEL(50, 10, green);
		PIXEL(50, 9, none);
		PIXEL(53, 30, green);
		PIXEL(54, 30, none);
		/* the corner at 50,50 is round, the one at 10,50 is not */
		PIXEL(53, 53, none);
		PIXEL(51, 52, green);
		PIXEL(6, 53, green);
		PIXEL(6, 10, green);
		PIXEL(6, 9, none);
	}
	CHECK(path->StrokeContainsPoint(D2D1::Point2F(30, 10), 8, NULL, NULL, 0.01f, &contains) == S_OK && !contains);
	CHECK(path->StrokeContainsPoint(D2D1::Point2F(50, 30), 8, NULL, NULL, 0.01f, &contains) == S_OK && contains);
	CHECK(path->Simplify(D2D1_GEOMETRY_SIMPLIFICATION_OPTION_LINES, NULL, 0, &flags) == S_OK);
	CHECK(flags.flags == std::vector<int>({1, 0, 2, 0}), "%d flags", (int)flags.flags.size());
	path->Release();
}

/* Curves, with the ends of dashes at right angles to them. */
static void test_curves(void)
{
	ID2D1PathGeometry *path;
	ID2D1GeometrySink *sink;
	ID2D1StrokeStyle *style;

	CHECK(factory->CreatePathGeometry(&path) == S_OK);
	CHECK(path->Open(&sink) == S_OK);
	sink->BeginFigure(D2D1::Point2F(12, 32), D2D1_FIGURE_BEGIN_FILLED);
	sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(52, 32), D2D1::SizeF(20, 20), 0, D2D1_SWEEP_DIRECTION_CLOCKWISE,
				      D2D1_ARC_SIZE_SMALL));
	sink->EndFigure(D2D1_FIGURE_END_OPEN);
	CHECK(sink->Close() == S_OK);
	sink->Release();

	for (int dashed = 0; dashed < 2; dashed++) {
		int in = 0, bad = 0;

		style = simple_style(dashed ? D2D1_DASH_STYLE_DASH : D2D1_DASH_STYLE_SOLID, D2D1_CAP_STYLE_FLAT);
		begin(0, 0, 0, 0);
		context->DrawGeometry(path, brush(1, 0, 0, 1), 6, style);
		end(S_OK, __LINE__);
		for (int y = 0; y < SIZE; y++) {
			for (int x = 0; x < SIZE; x++) {
				int first = -1;

				for (int i = 0; i < 9; i++) {
					double dx = x + 0.5 - 32 + (i % 3 - 1) * 0.3, dy = y + 0.5 - 32 + (i / 3 - 1) * 0.3;
					double d = hypot(dx, dy), along = (M_PI - atan2(-dy, dx)) * 20;
					int side = d >= 17 && d <= 23 && dy <= 0 && (!dashed || fmod(along, 24) <= 12);

					if (first != -1 && first != side) {
						first = -2;
						break;
					}
					first = side;
				}
				if (first < 0)
					continue;
				in += first;
				if ((image[y][x] >> 24 != 0) != first)
					bad++;
			}
		}
		CHECK(!bad && in > 100, "dashed %d: %d bad pixels, %d inside", dashed, bad, in);
		check_bounds("arc", path, 6, style, NULL);
		style->Release();
	}
	path->Release();
}

/* Styles have the newer interface as well. */
static void test_style(void)
{
	ID2D1StrokeStyle1 *style, *other;
	struct pen pen = make_pen(1);
	ID2D1StrokeStyle *old;
	HRESULT hr;

	pen.style.transformType = D2D1_STROKE_TRANSFORM_TYPE_HAIRLINE;
	style = create_style(pen);
	hr = style->QueryInterface(__uuidof(ID2D1StrokeStyle), (void **)&old);
	CHECK(hr == S_OK, "hr %#lx", hr);
	hr = old->QueryInterface(__uuidof(ID2D1StrokeStyle1), (void **)&other);
	CHECK(hr == S_OK, "hr %#lx", hr);
	CHECK(other->GetStrokeTransformType() == D2D1_STROKE_TRANSFORM_TYPE_HAIRLINE);
	other->Release();
	old->Release();
	style->Release();
}

static void print_time(const char *name, int count, LARGE_INTEGER start)
{
	LARGE_INTEGER now, frequency;

	context->Flush();
	QueryPerformanceCounter(&now);
	QueryPerformanceFrequency(&frequency);
	printf("%s: %.3f ms\n", name, (now.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart / count);
}

/* Many dashes, and shapes that are drawn often. */
static void test_speed(void)
{
	D2D1_STROKE_STYLE_PROPERTIES properties = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
			D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10, D2D1_DASH_STYLE_DOT);
	ID2D1EllipseGeometry *ellipse;
	ID2D1StrokeStyle *style;
	LARGE_INTEGER start;
	int i;

	CHECK(factory->CreateStrokeStyle(&properties, NULL, 0, &style) == S_OK);
	CHECK(factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(500, 500), 490, 490), &ellipse) == S_OK);
	check_area(__LINE__, ellipse, 1.5, style, floor(M_PI * 980 / 3 + 1) * M_PI * 0.75 * 0.75, 0.02);

	begin(0, 0, 0, 0);
	context->DrawGeometry(ellipse, brush(1, 0, 0, 1), 1.5f, style);
	context->Flush();
	QueryPerformanceCounter(&start);
	for (i = 0; i < 10; i++)
		context->DrawGeometry(ellipse, brush(1, 0, 0, 1), 1.5f, style);
	print_time("1027 dots", 10, start);
	for (int k = 0; k < 2; k++) {
		float a = k ? 1 : 0.5f;

		printf("%s:\n", k ? "opaque" : "translucent");
		QueryPerformanceCounter(&start);
		for (i = 0; i < 1000; i++)
			context->DrawLine(D2D1::Point2F(4, 4), D2D1::Point2F(60, 40), brush(1, 0, 0, a), 2);
		print_time("line", i, start);
		QueryPerformanceCounter(&start);
		for (i = 0; i < 1000; i++)
			context->DrawRectangle(D2D1::RectF(4, 4, 60, 40), brush(1, 0, 0, a), 2);
		print_time("rectangle", i, start);
		QueryPerformanceCounter(&start);
		for (i = 0; i < 300; i++)
			context->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(4, 4, 60, 40), 5, 5), brush(1, 0, 0, a), 2);
		print_time("rounded rectangle", i, start);
		QueryPerformanceCounter(&start);
		for (i = 0; i < 300; i++)
			context->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(30, 30), 20, 20), brush(1, 0, 0, a), 2);
		print_time("ellipse", i, start);
	}
	end(S_OK, __LINE__);
	ellipse->Release();
	style->Release();
}

int main(void)
{
	HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&factory);

	CHECK(hr == S_OK, "hr %#lx", hr);
	if (hr == S_OK && create_device()) {
		RUN(test_style);
		RUN(test_simple);
		RUN(test_dashes);
		RUN(test_transforms);
		RUN(test_random);
		RUN(test_areas);
		RUN(test_flags);
		RUN(test_curves);
		RUN(test_speed);
	}
	return finish("d2stroke");
}
