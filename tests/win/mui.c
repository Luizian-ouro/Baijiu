// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Resources in separate files for each language ("MUI files"): a module with a
 * "MUI" resource that names the types, and en-US\module.dll.mui beside it.
 */
#include "wintest.h"
#include <stddef.h>

struct mui
{
	DWORD signature, size, version, path_type, file_type, attributes, fallback_location;
	BYTE service_checksum[16], checksum[16];
	DWORD unk1[2], path_off, path_size, unk2[2];
	DWORD ln_name_off, ln_name_size, ln_id_off, ln_id_size;
	DWORD mui_name_off, mui_name_size, mui_id_off, mui_id_size;
	DWORD lang_off, lang_size, fallback_off, fallback_size;
	DWORD ids[2];
	WCHAR names[10];
	WCHAR lang[6];
};

static WCHAR dir[MAX_PATH];

/* a block of 16 strings with one at the given index */
static int string_block(BYTE *buf, int index, const WCHAR *s)
{
	WORD *p = (WORD *)buf;
	int i, j;

	for (i = 0; i < 16; i++) {
		int len = i == index ? lstrlenW(s) : 0;

		*p++ = len;
		for (j = 0; j < len; j++)
			*p++ = s[j];
	}
	return (BYTE *)p - buf;
}

static void add_strings(HANDLE upd, const WCHAR *neutral, const WCHAR *named, WORD lang)
{
	BYTE buf[256];
	int len;

	len = string_block(buf, 5, neutral);	/* string 21 */
	CHECK(UpdateResourceW(upd, (WCHAR *)RT_STRING, MAKEINTRESOURCEW(2), lang, buf, len), "string: %lu", GetLastError());
	CHECK(UpdateResourceW(upd, L"TEXTS", L"HELLO", lang, (void *)named, lstrlenW(named) * 2), "text: %lu",
	      GetLastError());
}

static void make_module(const WCHAR *src, const WCHAR *path, const WCHAR *lang)
{
	struct mui mui = {0xfecdfecd, sizeof(mui), 0x10000};
	HANDLE upd;

	CHECK(CopyFileW(src, path, FALSE), "copy to %ls: %lu", path, GetLastError());
	upd = BeginUpdateResourceW(path, FALSE);
	CHECK(upd != NULL, "BeginUpdateResource: %lu", GetLastError());

	mui.file_type = lang ? 2 : 1;
	mui.ids[0] = 6;		/* RT_STRING */
	mui.ids[1] = 4;		/* RT_MENU */
	memcpy(mui.names, L"OTHER\0TEXTS", sizeof(mui.names));
	if (lang) {
		mui.ln_name_off = offsetof(struct mui, names);
		mui.ln_id_off = offsetof(struct mui, ids);
		mui.ln_name_size = sizeof(mui.names);
		mui.ln_id_size = sizeof(mui.ids);
		mui.lang_off = offsetof(struct mui, lang);
		mui.lang_size = sizeof(mui.lang);
		lstrcpyW(mui.lang, lang);
	} else {
		mui.mui_name_off = offsetof(struct mui, names);
		mui.mui_id_off = offsetof(struct mui, ids);
		mui.mui_name_size = sizeof(mui.names);
		mui.mui_id_size = sizeof(mui.ids);
		mui.fallback_off = offsetof(struct mui, lang);
		mui.fallback_size = sizeof(mui.lang);
		lstrcpyW(mui.lang, L"en-US");
	}
	CHECK(UpdateResourceW(upd, L"MUI", MAKEINTRESOURCEW(1), 0, &mui, sizeof(mui)), "MUI: %lu", GetLastError());

	if (!lang) {
		/* the module has a type of its own, and one string that the other files lack */
		BYTE buf[256];
		int len = string_block(buf, 0, L"in module");	/* string 32 */

		CHECK(UpdateResourceW(upd, (WCHAR *)RT_STRING, MAKEINTRESOURCEW(3), 0, buf, len), "string");
		CHECK(UpdateResourceW(upd, L"OWN", L"HELLO", 0, L"own", 6), "own");
	} else if (!lstrcmpW(lang, L"en-US"))
		add_strings(upd, L"colors", L"hello", MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US));
	else
		add_strings(upd, L"Farben", L"hallo", MAKELANGID(LANG_GERMAN, SUBLANG_GERMAN));
	CHECK(EndUpdateResourceW(upd, FALSE), "EndUpdateResource: %lu", GetLastError());
}

static void check_text(HMODULE mod, HRSRC res, const WCHAR *expect)
{
	const WCHAR *text;

	CHECK(res != NULL, "FindResource: %lu", GetLastError());
	if (!res)
		return;
	CHECK(SizeofResource(mod, res) == lstrlenW(expect) * 2, "size %lu", SizeofResource(mod, res));
	text = LockResource(LoadResource(mod, res));
	CHECK(text && !memcmp(text, expect, lstrlenW(expect) * 2), "text %.5ls, expected %ls", text ? text : L"", expect);
}

static BOOL CALLBACK enum_name(HMODULE mod, const WCHAR *type, WCHAR *name, LONG_PTR arg)
{
	if (!IS_INTRESOURCE(name) && !lstrcmpW(name, L"HELLO"))
		++*(int *)arg;
	return TRUE;
}

static void check_module(HMODULE mod, const char *how)
{
	WCHAR buf[64];
	int n;

	printf("%s\n", how);
	CHECK(mod != NULL, "load: %lu", GetLastError());
	if (!mod)
		return;
	n = LoadStringW(mod, 21, buf, 64);
	CHECK(n == 6 && !lstrcmpW(buf, L"colors"), "string 21: %d %ls", n, n ? buf : L"");
	n = LoadStringW(mod, 32, buf, 64);
	CHECK(n == 9 && !lstrcmpW(buf, L"in module"), "string 32: %d %ls", n, n ? buf : L"");
	SetLastError(0);
	n = LoadStringW(mod, 100, buf, 64);
	CHECK(!n && GetLastError() == ERROR_RESOURCE_NAME_NOT_FOUND, "string 100: %d %lu", n, GetLastError());

	check_text(mod, FindResourceW(mod, L"HELLO", L"TEXTS"), L"hello");
	check_text(mod, FindResourceExW(mod, L"TEXTS", L"HELLO", MAKELANGID(LANG_GERMAN, SUBLANG_GERMAN)), L"hallo");
	check_text(mod, FindResourceW(mod, L"HELLO", L"OWN"), L"own");
	CHECK(!FindResourceW(mod, L"HELLO", L"NONE") && GetLastError() == ERROR_RESOURCE_TYPE_NOT_FOUND, "unknown type: %lu",
	      GetLastError());

	n = 0;
	CHECK(EnumResourceNamesW(mod, L"TEXTS", enum_name, (LONG_PTR)&n), "EnumResourceNames: %lu", GetLastError());
	CHECK(n == 1, "%d names", n);
}

int main(void)
{
	WCHAR src[MAX_PATH], module[MAX_PATH], en[MAX_PATH], de[MAX_PATH], path[MAX_PATH];
	HMODULE mod;
	int i;

	/* any library will do as the image; this one is beside the program */
	GetModuleFileNameW(NULL, src, MAX_PATH);
	*wcsrchr(src, '\\') = 0;
	lstrcatW(src, sizeof(void *) == 8 ? L"\\testdll64.dll" : L"\\testdll32.dll");

	GetTempPathW(MAX_PATH, dir);
	lstrcatW(dir, L"lswmui");
	CreateDirectoryW(dir, NULL);
	wsprintfW(module, L"%s\\muimod.dll", dir);
	wsprintfW(path, L"%s\\en-US", dir);
	CreateDirectoryW(path, NULL);
	wsprintfW(en, L"%s\\muimod.dll.mui", path);
	wsprintfW(path, L"%s\\de-DE", dir);
	CreateDirectoryW(path, NULL);
	wsprintfW(de, L"%s\\muimod.dll.mui", path);

	make_module(src, module, NULL);
	make_module(src, en, L"en-US");
	make_module(src, de, L"de-DE");

	/* twice: the files must be let go with the module */
	for (i = 0; i < 2; i++) {
		mod = LoadLibraryW(module);
		check_module(mod, "library");
		FreeLibrary(mod);
		mod = LoadLibraryExW(module, NULL, LOAD_LIBRARY_AS_DATAFILE);
		check_module(mod, "data file");
		FreeLibrary(mod);
		mod = LoadLibraryExW(module, NULL, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
		check_module(mod, "image resource");
		FreeLibrary(mod);
	}

	CHECK(DeleteFileW(en), "delete en-US: %lu", GetLastError());
	mod = LoadLibraryW(module);
	SetLastError(0);
	CHECK(!FindResourceW(mod, L"HELLO", L"TEXTS") && GetLastError() == ERROR_RESOURCE_TYPE_NOT_FOUND,
	      "without the file: %lu", GetLastError());
	check_text(mod, FindResourceExW(mod, L"TEXTS", L"HELLO", MAKELANGID(LANG_GERMAN, SUBLANG_GERMAN)), L"hallo");
	FreeLibrary(mod);

	CHECK(DeleteFileW(de), "delete de-DE: %lu", GetLastError());
	CHECK(DeleteFileW(module), "delete module: %lu", GetLastError());
	wsprintfW(path, L"%s\\en-US", dir);
	RemoveDirectoryW(path);
	wsprintfW(path, L"%s\\de-DE", dir);
	RemoveDirectoryW(path);
	RemoveDirectoryW(dir);
	return finish("mui");
}
