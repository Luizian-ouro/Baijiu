// SPDX-License-Identifier: LGPL-2.1-or-later
/* Prints its arguments and stdin; exits with 42.  For testing the launcher. */
#include <windows.h>
#include <stdio.h>

int main(int argc, char **argv)
{
	WCHAR cwd[MAX_PATH];
	char line[64];
	int i;

	GetCurrentDirectoryW(MAX_PATH, cwd);
	printf("%d-bit pid %s cwd=%ls\n", (int)sizeof(void *) * 8,
	       GetCurrentProcessId() ? "ok" : "zero", cwd);
	for (i = 1; i < argc; i++)
		printf("arg%d=[%s]\n", i, argv[i]);
	if (fgets(line, sizeof(line), stdin))
		printf("stdin=[%s]\n", line);
	return 42;
}
