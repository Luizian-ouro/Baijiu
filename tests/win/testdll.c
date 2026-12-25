// SPDX-License-Identifier: LGPL-2.1-or-later
/* A DLL to run directly: writes what it was called with to a file. */
#include <windows.h>
#include <stdio.h>

static int attached;

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved)
{
	if (reason == DLL_PROCESS_ATTACH)
		attached = 1;
	return TRUE;
}

__declspec(dllexport) void CALLBACK Entry(HWND hwnd, HINSTANCE inst, LPSTR cmd, int show)
{
	printf("dll %d-bit attached=%d args=[%s]\n", (int)sizeof(void *) * 8, attached, cmd);
	fflush(stdout);
}
