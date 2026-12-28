// SPDX-License-Identifier: LGPL-2.1-or-later
/* Libraries that programs bring with them under the names of Windows' own, as mods do: which one is loaded? */
#include "wintest.h"

enum { OURS = 1, PROGRAMS, NEITHER };

static WCHAR dir[MAX_PATH];

/* the part of a program that is started from the directory with the libraries */
static int child(const WCHAR *name)
{
	WCHAR path[MAX_PATH];
	HMODULE mod, sys;

	mod = LoadLibraryW(name);
	if (!mod)
		return NEITHER;
	if (!GetProcAddress(mod, "Entry"))
		return OURS;

	/* such a library hands most calls to the one it stands for */
	GetSystemDirectoryW(path, MAX_PATH);
	lstrcatW(path, L"\\");
	lstrcatW(path, name);
	sys = LoadLibraryW(path);
	if (!sys || sys == mod || GetProcAddress(sys, "Entry"))
		return NEITHER;
	return PROGRAMS;
}

static BYTE *block(BYTE *p, const WCHAR *key, WORD type, const void *value, WORD bytes, WORD length)
{
	WORD *head = (WORD *)p;

	head[1] = length;
	head[2] = type;
	lstrcpyW((WCHAR *)(head + 3), key);
	p += (6 + (lstrlenW(key) + 1) * sizeof(WCHAR) + 3) & ~3;
	if (bytes)
		memcpy(p, value, bytes);
	return p + ((bytes + 3) & ~3);
}

/* a version resource with nothing but the name of the maker */
static DWORD make_version(BYTE *buf, const WCHAR *company)
{
	VS_FIXEDFILEINFO info = { .dwSignature = 0xfeef04bd, .dwStrucVersion = 0x10000, .dwFileVersionMS = 0x10000,
				  .dwFileOS = 0x40004, .dwFileType = 2 };
	BYTE *strings, *table, *string, *end;
	WORD len = lstrlenW(company) + 1;

	strings = block(buf, L"VS_VERSION_INFO", 0, &info, sizeof(info), sizeof(info));
	table = block(strings, L"StringFileInfo", 1, NULL, 0, 0);
	string = block(table, L"040904B0", 1, NULL, 0, 0);
	end = block(string, L"CompanyName", 1, company, len * sizeof(WCHAR), len);
	*(WORD *)string = end - string;
	*(WORD *)table = end - table;
	*(WORD *)strings = end - strings;
	*(WORD *)buf = end - buf;
	return end - buf;
}

static void check_library(const WCHAR *program, const WCHAR *source, const WCHAR *name, const WCHAR *company, DWORD expect)
{
	PROCESS_INFORMATION pi;
	STARTUPINFOW si = { sizeof(si) };
	WCHAR path[MAX_PATH], cmd[MAX_PATH * 2];
	DWORD code = 0;

	wsprintfW(path, L"%s\\%s", dir, name);
	CHECK(CopyFileW(source, path, FALSE), "copy %ls", path);
	if (company) {
		BYTE version[1024] = { 0 };
		DWORD size = make_version(version, company);
		HANDLE update = BeginUpdateResourceW(path, FALSE);

		CHECK(update != NULL);
		CHECK(UpdateResourceW(update, (WCHAR *)RT_VERSION, MAKEINTRESOURCEW(1), 0x409, version, size));
		CHECK(EndUpdateResourceW(update, FALSE));
	}

	wsprintfW(cmd, L"\"%s\" child %s", program, name);
	if (CreateProcessW(program, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		WaitForSingleObject(pi.hProcess, 60000);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	CHECK(code == expect, "%ls by %ls: %lu instead of %lu", name, company ? company : L"nobody", code, expect);
	CHECK(DeleteFileW(path), "delete %ls", path);
}

int main(void)
{
	WCHAR self[MAX_PATH], source[MAX_PATH], program[MAX_PATH], **argv;
	int argc;

	argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (argc == 3 && !lstrcmpW(argv[1], L"child"))
		return child(argv[2]);

	/* any library will do; this one is beside the program */
	GetModuleFileNameW(NULL, self, MAX_PATH);
	lstrcpyW(source, self);
	lstrcpyW(wcsrchr(source, '\\'), sizeof(void *) == 8 ? L"\\testdll64.dll" : L"\\testdll32.dll");
	GetTempPathW(MAX_PATH, dir);
	lstrcatW(dir, sizeof(void *) == 8 ? L"lswside64" : L"lswside32");
	CreateDirectoryW(dir, NULL);
	wsprintfW(program, L"%s\\program.exe", dir);
	CHECK(CopyFileW(self, program, FALSE), "copy the program");

	check_library(program, source, L"version.dll", NULL, PROGRAMS);
	check_library(program, source, L"dinput8.dll", NULL, PROGRAMS);
	check_library(program, source, L"winhttp.dll", L"Somebody else", PROGRAMS);
	check_library(program, source, L"dinput8.dll", L"Somebody else", PROGRAMS);
	/* libraries of Windows that a program brings along are older than ours */
	check_library(program, source, L"version.dll", L"Microsoft Corporation", OURS);
	check_library(program, source, L"winhttp.dll", L"Microsoft Corporation", OURS);
	/* ours makes way for any other */
	check_library(program, source, L"dinput8.dll", L"Microsoft Corporation", PROGRAMS);
	/* these would need a driver of Windows */
	check_library(program, source, L"vulkan-1.dll", NULL, OURS);
	check_library(program, source, L"vulkan-1.dll", L"LunarG, Inc.", OURS);
	/* always there before the program starts */
	check_library(program, source, L"kernel32.dll", NULL, OURS);

	CHECK(DeleteFileW(program), "delete the program");
	RemoveDirectoryW(dir);
	return finish("sideload");
}
