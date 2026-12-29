// SPDX-License-Identifier: LGPL-2.1-or-later
/* Display modes: which ones a program sees */
#include "wintest.h"

#define SUPPORTED(guid) "<supportedOS Id=\"{" guid "}\"/>"
#define WINDOWS_7 SUPPORTED("35138b9a-5d96-4fbd-8e2d-a2440225f93a")
#define WINDOWS_8 SUPPORTED("4a2f28e3-53b9-4441-ba9c-d69d4a4a6e38")
#define WINDOWS_8_1 SUPPORTED("1f676c76-80e1-4239-95bb-83d0f6d0da78")
#define WINDOWS_10 SUPPORTED("8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a")

static const char manifest_start[] =
	"<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
	"<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">"
	"<compatibility xmlns=\"urn:schemas-microsoft-com:compatibility.v1\"><application>";
static const char manifest_end[] = "</application></compatibility></assembly>";

/* what a started copy sees: the number of modes with 32 bits per pixel, and in the upper half those with less */
static DWORD count_modes(void)
{
	DEVMODEW modew = { .dmSize = sizeof(modew) };
	DEVMODEA modea = { .dmSize = sizeof(modea) };
	DWORD i, high = 0, low = 0;

	for (i = 0; EnumDisplaySettingsW(NULL, i, &modew); i++) {
		if (modew.dmBitsPerPel >= 32)
			high++;
		else
			low++;
		if (!EnumDisplaySettingsA(NULL, i, &modea) || modea.dmBitsPerPel != modew.dmBitsPerPel ||
		    modea.dmPelsWidth != modew.dmPelsWidth || modea.dmPelsHeight != modew.dmPelsHeight)
			return ~0u;
	}
	/* the current one is always there */
	if (!EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &modew) || !modew.dmBitsPerPel)
		return ~0u;
	return low << 16 | high;
}

/* starts a copy of this program with a manifest beside it */
static DWORD modes_with_manifest(const char *versions, int number)
{
	WCHAR self[MAX_PATH], dir[MAX_PATH], path[MAX_PATH], manifest[MAX_PATH + 10], cmd[MAX_PATH + 10];
	STARTUPINFOW si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	DWORD ret = ~0u, size;
	HANDLE file;

	GetModuleFileNameW(NULL, self, MAX_PATH);
	GetTempPathW(MAX_PATH, dir);
	/* the system remembers the manifest of a path, so each gets its own */
	swprintf(path, MAX_PATH, L"%ls\\lswdisplay%lu_%d.exe", dir, GetCurrentProcessId(), number);
	swprintf(manifest, MAX_PATH + 10, L"%ls.manifest", path);
	CHECK(CopyFileW(self, path, FALSE));
	if (versions) {
		file = CreateFileW(manifest, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
		CHECK(file != INVALID_HANDLE_VALUE);
		WriteFile(file, manifest_start, sizeof(manifest_start) - 1, &size, NULL);
		WriteFile(file, versions, strlen(versions), &size, NULL);
		WriteFile(file, manifest_end, sizeof(manifest_end) - 1, &size, NULL);
		CloseHandle(file);
	}
	swprintf(cmd, MAX_PATH + 10, L"\"%ls\" modes", path);
	if (CreateProcessW(path, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		CHECK(!WaitForSingleObject(pi.hProcess, 30000));
		GetExitCodeProcess(pi.hProcess, &ret);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	} else {
		CHECK(0, "CreateProcess failed");
	}
	DeleteFileW(path);
	if (versions)
		DeleteFileW(manifest);
	return ret;
}

/*
 * The modes with less than 32 bits per pixel are emulated since Windows 8, for programs that don't say in their
 * manifest that they know Windows 8 or later. For the others they don't exist.
 */
static void low_color_modes(void)
{
	static const struct {
		const char *versions;
		BOOL low;
	} tests[] = {
		{ NULL, TRUE },
		{ "", TRUE },
		{ WINDOWS_7, TRUE },
		{ WINDOWS_8, FALSE },
		{ WINDOWS_8_1, FALSE },
		{ WINDOWS_10, FALSE },
		{ WINDOWS_7 WINDOWS_8 WINDOWS_8_1 WINDOWS_10, FALSE },
	};
	DWORD modes, first = 0;
	unsigned int i;

	for (i = 0; i < ARRAYSIZE(tests); i++) {
		modes = modes_with_manifest(tests[i].versions, i);
		CHECK(modes != ~0u, "%u", i);
		CHECK(LOWORD(modes), "%u: no modes", i);
		if (!i)
			first = modes;
		CHECK(LOWORD(modes) == LOWORD(first), "%u: %u modes instead of %u", i, LOWORD(modes), LOWORD(first));
		CHECK(!!HIWORD(modes) == tests[i].low, "%u: %u modes with few colors", i, HIWORD(modes));
	}
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "modes"))
		return count_modes();

	RUN(low_color_modes);
	return finish("display");
}
