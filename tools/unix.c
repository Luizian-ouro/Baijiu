// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * unix - run a Linux program from a Windows shell
 *
 *	unix [-p] command [arguments...]
 *
 * The program runs where it would run from a Linux shell, with the same
 * standard input, output and error, and the exit status is its own.  With -p,
 * an argument that is a Windows path on Z: becomes the Linux path that it
 * stands for, so that a Windows program can name the files of Linux.
 *
 * This is the other direction of `lsw`: a Windows program starts a Linux one.
 * It goes through Wine's `start /wait /unix`, which is what runs a Unix binary
 * from Windows and hands it the console; LSW's kernel does not start anything
 * for a program that Windows runs.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

static void usage(void)
{
	fputs("usage: unix [-p] command [arguments...]\n"
	      "\n"
	      "  -p   turn Z:\\path in the arguments into /path\n", stderr);
}

struct line {
	WCHAR *text;
	size_t len, size;
};

static void append(struct line *line, const WCHAR *text, size_t count)
{
	if (line->len + count + 1 > line->size) {
		size_t size = (line->len + count + 1) * 2;
		WCHAR *grown = realloc(line->text, size * sizeof(WCHAR));

		if (!grown) {
			fputs("unix: out of memory\n", stderr);
			exit(3);
		}
		line->text = grown;
		line->size = size;
	}
	memcpy(line->text + line->len, text, count * sizeof(WCHAR));
	line->len += count;
	line->text[line->len] = 0;
}

static void append_backslashes(struct line *line, size_t count, int doubled)
{
	while (count) {
		append(line, doubled ? L"\\\\" : L"\\", doubled ? 2 : 1);
		count--;
	}
}

/* The rules that CreateProcess has for the command line that it is given. */
static void append_argument(struct line *line, const WCHAR *argument)
{
	int quote = !argument[0] || wcspbrk(argument, L" \t\n\v\"") != NULL;
	size_t i, backslashes = 0;

	append(line, L" ", 1);
	if (quote)
		append(line, L"\"", 1);
	for (i = 0; argument[i]; i++) {
		if (argument[i] == '\\') {
			backslashes++;
			continue;
		}
		if (argument[i] == '"') {
			/* the backslashes before a quote are doubled, and one more escapes it */
			append_backslashes(line, backslashes, 1);
			backslashes = 0;
			append(line, L"\\\"", 2);
		} else {
			append_backslashes(line, backslashes, 0);
			backslashes = 0;
			append(line, argument + i, 1);
		}
	}
	/* and before the closing quote, which is why they are doubled when there is one */
	append_backslashes(line, backslashes, quote);
	if (quote)
		append(line, L"\"", 1);
}

/* Z:\tmp\x is /tmp/x; anything else is left alone. */
static WCHAR *unix_path(const WCHAR *path)
{
	size_t i, len = wcslen(path);
	WCHAR *ret;

	if (len < 2 || towupper(path[0]) != L'Z' || path[1] != L':') {
		ret = malloc((len + 1) * sizeof(WCHAR));
		if (!ret)
			goto out;
		memcpy(ret, path, (len + 1) * sizeof(WCHAR));
		return ret;
	}
	path += 2;
	len -= 2;
	ret = malloc((len + 2) * sizeof(WCHAR));
	if (!ret)
		goto out;
	for (i = 0; i < len; i++)
		ret[i] = path[i] == L'\\' ? L'/' : path[i];
	ret[len] = 0;
	if (!ret[0]) {
		ret[0] = L'/';
		ret[1] = 0;
	}
	return ret;
out:
	fputs("unix: out of memory\n", stderr);
	exit(3);
}

static WCHAR *copy_of(const WCHAR *text)
{
	size_t len = wcslen(text);
	WCHAR *ret = malloc((len + 1) * sizeof(WCHAR));

	if (!ret) {
		fputs("unix: out of memory\n", stderr);
		exit(3);
	}
	memcpy(ret, text, (len + 1) * sizeof(WCHAR));
	return ret;
}

int wmain(int argc, WCHAR **argv)
{
	struct line line = { 0 };
	STARTUPINFOW info = { 0 };
	PROCESS_INFORMATION process;
	DWORD status = 127;
	int map = 0, i = 1;

	if (argc > 1 && !wcscmp(argv[1], L"-p")) {
		map = 1;
		i = 2;
	} else if (argc > 1 && (!wcscmp(argv[1], L"-h") || !wcscmp(argv[1], L"--help"))) {
		usage();
		return 0;
	}
	if (i >= argc) {
		usage();
		return 1;
	}

	/* start.exe is Wine's, and /unix is what it starts a Unix binary with */
	append(&line, L"start /wait /unix", wcslen(L"start /wait /unix"));
	for (; i < argc; i++) {
		WCHAR *argument = map ? unix_path(argv[i]) : copy_of(argv[i]);

		append_argument(&line, argument);
		free(argument);
	}

	info.cb = sizeof(info);
	info.dwFlags = STARTF_USESTDHANDLES;
	info.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	info.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
	info.hStdError = GetStdHandle(STD_ERROR_HANDLE);
	if (!CreateProcessW(NULL, line.text, NULL, NULL, TRUE, 0, NULL, NULL, &info, &process)) {
		fwprintf(stderr, L"unix: cannot run %ls: %lu\n", line.text, GetLastError());
		return 127;
	}
	CloseHandle(process.hThread);
	WaitForSingleObject(process.hProcess, INFINITE);
	GetExitCodeProcess(process.hProcess, &status);
	CloseHandle(process.hProcess);
	ExitProcess(status);
	return (int)status;
}
