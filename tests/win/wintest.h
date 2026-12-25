/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Minimal test harness for Windows programs; exit code = number of failures. */
#ifndef WINTEST_H
#define WINTEST_H

#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <stdlib.h>

static LONG failures, checks;

#define CHECK(cond, ...) do { \
	InterlockedIncrement(&checks); \
	if (!(cond)) { \
		InterlockedIncrement(&failures); \
		printf("%s:%d: %s: ", __FILE__, __LINE__, #cond); \
		printf("" __VA_ARGS__); \
		printf(" (last error %lu)\n", GetLastError()); \
		fflush(stdout); \
	} \
} while (0)

#define RUN(fn) do { \
	LONG before = failures; \
	fn(); \
	printf("%-4s %s\n", failures == before ? "ok" : "FAIL", #fn); \
	fflush(stdout); \
} while (0)

static inline int finish(const char *name)
{
	printf("%s (%d-bit): %ld checks, %ld failures\n", name, (int)sizeof(void *) * 8,
	       checks, failures);
	fflush(stdout);
	return failures > 125 ? 125 : failures;
}

static inline double seconds(void)
{
	static LARGE_INTEGER freq;
	LARGE_INTEGER now;

	if (!freq.QuadPart)
		QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&now);
	return (double)now.QuadPart / freq.QuadPart;
}

#endif
