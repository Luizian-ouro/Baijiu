/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What the tests of Direct3D 8 and 9 have in common; include it after the header of one of them. */
#ifndef D3DTEST_H
#define D3DTEST_H

#define SIZE 64

static HWND window;
static DWORD px[SIZE * SIZE];

struct vertex {
	float x, y, z, w;
	DWORD color;
	float u, v;
};

#define VERTEX_FVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1)

/* the lower left half of the target */
static const struct vertex half[3] = {
	{ 0, SIZE, 0.5f, 1, 0xff00ff80, 0, 1 },
	{ 0, 0, 0.5f, 1, 0xff00ff80, 0, 0 },
	{ SIZE, SIZE, 0.5f, 1, 0xff00ff80, 1, 1 },
};

static BOOL close_to(DWORD a, DWORD b)
{
	int i;

	for (i = 0; i < 24; i += 8)
		if (abs((int)(a >> i & 255) - (int)(b >> i & 255)) > 3)
			return FALSE;
	return TRUE;
}

static void check_half(DWORD inside, DWORD outside)
{
	CHECK(close_to(px[(SIZE - 4) * SIZE + 4], inside), "%#lx", px[(SIZE - 4) * SIZE + 4]);
	CHECK(close_to(px[4 * SIZE + SIZE - 4], outside), "%#lx", px[4 * SIZE + SIZE - 4]);
}

static void open_window(void)
{
	window = CreateWindowExW(0, L"static", L"lsw d3d", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
				 0, 0, 200, 200, NULL, NULL, NULL, NULL);
	CHECK(window != NULL);
}

#endif
