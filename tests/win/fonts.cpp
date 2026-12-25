// SPDX-License-Identifier: LGPL-2.1-or-later
// The fonts that programs expect on every Windows: their files, their registry
// entries, and what GDI and DirectWrite make of them.
#include "wintest.h"
#include <dwrite.h>
#include <initializer_list>

static const struct {
	const wchar_t *family, *file[4];	// regular, bold, italic, bold italic
	unsigned widths[3];			// of "0", "A" and "W" for 2048 units per em
} fonts[] = {
	{ L"Arial", { L"arial.ttf", L"arialbd.ttf", L"ariali.ttf", L"arialbi.ttf" }, { 1139, 1366, 1933 } },
	{ L"Times New Roman", { L"times.ttf", L"timesbd.ttf", L"timesi.ttf", L"timesbi.ttf" }, { 1024, 1479, 1933 } },
	{ L"Courier New", { L"cour.ttf", L"courbd.ttf", L"couri.ttf", L"courbi.ttf" }, { 1229, 1229, 1229 } },
	{ L"Consolas", { L"consola.ttf", L"consolab.ttf", L"consolai.ttf", L"consolaz.ttf" }, {} },
	{ L"Segoe UI", { L"segoeui.ttf", L"segoeuib.ttf", L"segoeuii.ttf", L"segoeuiz.ttf" }, {} },
	{ L"Lucida Console", { L"lucon.ttf" }, {} },
	{ L"Microsoft Sans Serif", { L"micross.ttf" }, {} },
	{ L"Tahoma", { L"tahoma.ttf", L"tahomabd.ttf" }, {} },
};
static const wchar_t *const styles[4] = { L"", L" Bold", L" Italic", L" Bold Italic" };

static void test_files(void)
{
	wchar_t dir[MAX_PATH], path[MAX_PATH + 32], name[64], value[MAX_PATH];
	HKEY key = 0;

	GetWindowsDirectoryW(dir, MAX_PATH);
	CHECK(!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Fonts",
			     0, KEY_READ, &key));
	for (auto &f : fonts)
		for (int i = 0; i < 4; i++) {
			BYTE head[4] = {};
			DWORD size = sizeof(value), type = 0, read = 0;

			if (!f.file[i])
				continue;
			swprintf(path, ARRAYSIZE(path), L"%ls\\Fonts\\%ls", dir, f.file[i]);
			HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, 0);
			CHECK(file != INVALID_HANDLE_VALUE, "%ls", path);
			CHECK(ReadFile(file, head, 4, &read, NULL) && !memcmp(head, "\0\1\0\0", 4));
			CloseHandle(file);

			swprintf(name, ARRAYSIZE(name), L"%ls%ls (TrueType)", f.family, styles[i]);
			value[0] = 0;
			CHECK(!RegQueryValueExW(key, name, NULL, &type, (BYTE *)value, &size), "%ls", name);
			CHECK(!wcsicmp(value, f.file[i]), "%ls: %ls", name, value);
		}
	RegCloseKey(key);
}

static int CALLBACK count_font(const LOGFONTW *, const TEXTMETRICW *, DWORD, LPARAM count)
{
	++*(int *)count;
	return 1;
}

static int families(HDC dc, const wchar_t *name, BYTE charset)
{
	LOGFONTW lf = {};
	int count = 0;

	lf.lfCharSet = charset;
	lstrcpyW(lf.lfFaceName, name);
	EnumFontFamiliesExW(dc, &lf, (FONTENUMPROCW)count_font, (LPARAM)&count, 0);
	return count;
}

static void test_gdi(void)
{
	HDC dc = CreateCompatibleDC(NULL);
	wchar_t face[LF_FACESIZE];

	for (auto &f : fonts) {
		CHECK(families(dc, f.family, ANSI_CHARSET), "%ls", f.family);
		CHECK(families(dc, f.family, RUSSIAN_CHARSET), "%ls", f.family);
		for (int i = 0; i < 4; i++) {
			TEXTMETRICW tm = {};
			HFONT font = CreateFontW(-2048, 0, 0, 0, i & 1 ? FW_BOLD : FW_NORMAL, i & 2, 0, 0,
						 DEFAULT_CHARSET, 0, 0, 0, 0, f.family);
			HGDIOBJ old = SelectObject(dc, font);

			CHECK(GetTextFaceW(dc, LF_FACESIZE, face) && !lstrcmpW(face, f.family));
			CHECK(GetTextMetricsW(dc, &tm));
			CHECK(!!tm.tmItalic == !!(i & 2), "%ls %d", f.family, i);
			CHECK((tm.tmWeight >= 600) == (i & 1), "%ls %d: %ld", f.family, i, tm.tmWeight);
			for (int c = 0; !i && f.widths[0] && c < 3; c++) {
				INT width = 0;
				CHECK(GetCharWidth32W(dc, L"0AW"[c], L"0AW"[c], &width));
				CHECK(width == (int)f.widths[c], "%ls %lc: %d", f.family, L"0AW"[c], width);
			}
			SelectObject(dc, old);
			DeleteObject(font);
		}
	}
	// other fonts are there under their names, whatever they look like
	for (const wchar_t *name : { L"Verdana", L"Calibri", L"Cambria", L"Georgia", L"Trebuchet MS",
				     L"Comic Sans MS", L"Impact", L"Segoe UI Light", L"Segoe UI Semibold",
				     L"Palatino Linotype", L"Symbol", L"Webdings", L"Wingdings", L"Marlett" })
		CHECK(families(dc, name, DEFAULT_CHARSET), "%ls", name);
	DeleteDC(dc);
}

static void test_dwrite(void)
{
	IDWriteFactory *factory = NULL;
	IDWriteFontCollection *collection = NULL;
	UINT32 index;
	BOOL exists;

	CHECK(DWriteCreateFactory(DWRITE_FACTORY_TYPE_ISOLATED, __uuidof(IDWriteFactory), (IUnknown **)&factory) == S_OK);
	if (!factory)
		return;
	CHECK(factory->GetSystemFontCollection(&collection, FALSE) == S_OK);
	for (auto &f : fonts) {
		exists = FALSE;
		CHECK(collection->FindFamilyName(f.family, &index, &exists) == S_OK);
		CHECK(exists, "%ls", f.family);
		if (!exists)
			continue;
		for (int i = 0; i < 4; i++) {
			DWRITE_FONT_WEIGHT weight = i & 1 ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
			DWRITE_FONT_STYLE style = i & 2 ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
			IDWriteFontFamily *family = NULL;
			IDWriteFont *font = NULL;
			IDWriteFontFace *face = NULL;
			UINT32 count = 0, chars[4] = { '0', 'A', 'W', 0x416 };
			UINT16 glyphs[4] = {};
			DWRITE_GLYPH_METRICS metrics[4] = {};
			DWRITE_FONT_METRICS fm = {};

			CHECK(collection->GetFontFamily(index, &family) == S_OK);
			CHECK((count = family->GetFontCount()) >= (f.file[3] ? 4 : f.file[1] ? 2 : 1));
			CHECK(family->GetFirstMatchingFont(weight, DWRITE_FONT_STRETCH_NORMAL, style, &font) == S_OK);
			if (f.file[i]) {
				CHECK(font->GetWeight() == weight && font->GetStyle() == style &&
					  !font->GetSimulations(), "%ls %d", f.family, i);
			}
			CHECK(font->CreateFontFace(&face) == S_OK);
			CHECK(face->GetGlyphIndices(chars, 4, glyphs) == S_OK);
			CHECK(glyphs[0] && glyphs[1] && glyphs[2] && glyphs[3], "%ls %d", f.family, i);
			CHECK(face->GetDesignGlyphMetrics(glyphs, 4, metrics, FALSE) == S_OK);
			face->GetMetrics(&fm);
			CHECK(fm.designUnitsPerEm == 2048);
			for (int c = 0; !i && f.widths[0] && c < 3; c++)
				CHECK(metrics[c].advanceWidth == f.widths[c], "%ls %lc: %u", f.family,
					  L"0AW"[c], metrics[c].advanceWidth);
			face->Release();
			font->Release();
			family->Release();
		}
	}
	for (const wchar_t *name : { L"Verdana", L"Calibri", L"Georgia", L"Segoe UI Light", L"Segoe UI Semibold" }) {
		exists = FALSE;
		CHECK(collection->FindFamilyName(name, &index, &exists) == S_OK);
		CHECK(exists, "%ls", name);
	}
	collection->Release();
	factory->Release();
}

int main(void)
{
	RUN(test_files);
	RUN(test_gdi);
	RUN(test_dwrite);
	return finish("fonts");
}
