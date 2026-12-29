// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A console program whose standard handles are all redirected.  Windows gives
 * it a console all the same, and .NET, for one, opens it by name.
 */
#include "wintest.h"

static DWORD type(DWORD which)
{
	return GetFileType(GetStdHandle(which));
}

int main(int argc, char **argv)
{
	HANDLE in, out, before = GetStdHandle(STD_OUTPUT_HANDLE);
	CONSOLE_SCREEN_BUFFER_INFO info;
	WCHAR text[] = L"hidden", back[6];
	DWORD mode, n;
	COORD at = {0, 0};

	/* only meaningful without a terminal */
	CHECK(type(STD_INPUT_HANDLE) != FILE_TYPE_CHAR || !GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode));
	CHECK(!GetConsoleMode(before, &mode));

	/* GLib gives up with a fatal error if this fails for any other reason than
	 * a missing console */
	SetLastError(0xdeadbeef);
	CHECK(GetConsoleOutputCP() || GetLastError() == ERROR_INVALID_HANDLE);

	out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_WRITE,
			  NULL, OPEN_EXISTING, 0, NULL);
	CHECK(out != INVALID_HANDLE_VALUE);
	in = CreateFileA("conin$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
			 NULL, OPEN_EXISTING, 0, NULL);
	CHECK(in != INVALID_HANDLE_VALUE);
	CHECK(GetConsoleMode(in, &mode));
	CHECK(GetConsoleMode(out, &mode));
	CHECK(GetConsoleScreenBufferInfo(out, &info) && info.dwSize.X > 0);
	CHECK(WriteConsoleOutputCharacterW(out, text, 6, at, &n) && n == 6);
	CHECK(ReadConsoleOutputCharacterW(out, back, 6, at, &n) && n == 6);
	CHECK(!memcmp(text, back, sizeof(back)));
	CHECK(GetConsoleOutputCP() != 0);
	CHECK(SetConsoleTitleW(L"title"));
	CHECK(!AllocConsole() && GetLastError() == ERROR_ACCESS_DENIED);

	/* and the redirected handles stay as they are */
	CHECK(GetStdHandle(STD_OUTPUT_HANDLE) == before);
	CHECK(!GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode));

	CloseHandle(in);
	CloseHandle(out);
	CHECK(FreeConsole());
	CHECK(CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, NULL,
			  OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE);
	return finish("console");
}
