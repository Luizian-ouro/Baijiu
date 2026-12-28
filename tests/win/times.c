// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * CPU times and cycle counts of threads and processes, running and ended ones.
 * Tools that measure other programs, benchmarks and task managers need them.
 */
#define _WIN32_WINNT 0x0a00
#include <windows.h>
#include <winternl.h>
#include <intrin.h>
#include "wintest.h"

#define MS 10000		/* in units of 100 ns */

static ULONGLONG value(FILETIME time)
{
	return time.dwLowDateTime | (ULONGLONG)time.dwHighDateTime << 32;
}

static ULONGLONG process_time(HANDLE process)
{
	FILETIME create, end, kernel, user;

	CHECK(GetProcessTimes(process, &create, &end, &kernel, &user), "%lu", GetLastError());
	return value(kernel) + value(user);
}

static ULONGLONG thread_time(HANDLE thread)
{
	FILETIME create, end, kernel, user;

	CHECK(GetThreadTimes(thread, &create, &end, &kernel, &user), "%lu", GetLastError());
	return value(kernel) + value(user);
}

static ULONG64 process_cycles(HANDLE process)
{
	ULONG64 cycles = 0;

	CHECK(QueryProcessCycleTime(process, &cycles), "%lu", GetLastError());
	return cycles;
}

static ULONG64 thread_cycles(HANDLE thread)
{
	ULONG64 cycles = 0;

	CHECK(QueryThreadCycleTime(thread, &cycles), "%lu", GetLastError());
	return cycles;
}

/* use the processor for some milliseconds, even if the machine is busy */
static void burn(unsigned ms)
{
	FILETIME create, end, kernel, user;
	ULONGLONG start = thread_time(GetCurrentThread());

	do {
		for (volatile int i = 0; i < 100000; i++) ;
		if (!GetThreadTimes(GetCurrentThread(), &create, &end, &kernel, &user))
			break;
	} while (value(kernel) + value(user) < start + ms * MS);
}

static HANDLE event;

static DWORD WINAPI burn_thread(void *arg)
{
	burn((ULONG_PTR)arg);
	return 0;
}

static DWORD WINAPI wait_thread(void *arg)
{
	burn((ULONG_PTR)arg);
	SetEvent(event);
	Sleep(INFINITE);
	return 0;
}

static ULONG64 cycles_per_ms;

static void test_current(void)
{
	ULONGLONG time = thread_time(GetCurrentThread()), all = process_time(GetCurrentProcess());
	ULONG64 cycles = thread_cycles(GetCurrentThread()), process = process_cycles(GetCurrentProcess()), used, tsc = __rdtsc();
	HANDLE thread, self;

	burn(200);
	used = thread_cycles(GetCurrentThread()) - cycles;
	tsc = __rdtsc() - tsc;
	time = thread_time(GetCurrentThread()) - time;
	CHECK(time >= 200 * MS && time < 1000 * MS, "%llu", time);
	CHECK(process_time(GetCurrentProcess()) - all >= 200 * MS);
	cycles_per_ms = used * MS / time;
	printf("     %llu cycles per millisecond\n", cycles_per_ms);
	/* it can't have more than the time that has passed */
	CHECK(used <= tsc + tsc / 20, "%llu, %llu", used, tsc);
	CHECK(cycles_per_ms > 100000 && cycles_per_ms < 20000000, "%llu", cycles_per_ms);
	used = process_cycles(GetCurrentProcess()) - process;
	CHECK(used >= 190 * cycles_per_ms, "%llu", used);

	/* a sleeping one uses nothing */
	cycles = thread_cycles(GetCurrentThread());
	Sleep(200);
	used = thread_cycles(GetCurrentThread()) - cycles;
	CHECK(used < 50 * cycles_per_ms, "%llu", used);

	/* with real handles */
	DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
	DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self, 0, FALSE, DUPLICATE_SAME_ACCESS);
	CHECK(thread_cycles(thread) >= cycles);
	CHECK(process_cycles(self) >= 190 * cycles_per_ms);
	CHECK(thread_time(thread) >= 190 * MS, "%llu", thread_time(thread));
	CHECK(process_time(self) >= 190 * MS, "%llu", process_time(self));
	CloseHandle(thread);
	CloseHandle(self);

	CHECK(!QueryThreadCycleTime(NULL, &cycles) && GetLastError() == ERROR_INVALID_HANDLE);
	CHECK(!QueryProcessCycleTime(NULL, &cycles) && GetLastError() == ERROR_INVALID_HANDLE);
}

static void test_other_threads(void)
{
	ULONGLONG time;
	ULONG64 cycles;
	HANDLE thread;

	/* one that ends by itself */
	thread = CreateThread(NULL, 0, burn_thread, (void *)150, 0, NULL);
	CHECK(WaitForSingleObject(thread, 20000) == WAIT_OBJECT_0);
	time = thread_time(thread);
	cycles = thread_cycles(thread);
	CHECK(time >= 150 * MS && time < 1000 * MS, "%llu", time);
	CHECK(cycles >= 130 * cycles_per_ms && cycles < 1000 * cycles_per_ms, "%llu", cycles);
	CloseHandle(thread);

	/* one that still runs, and is then ended */
	event = CreateEventW(NULL, FALSE, FALSE, NULL);
	thread = CreateThread(NULL, 0, wait_thread, (void *)150, 0, NULL);
	CHECK(WaitForSingleObject(event, 20000) == WAIT_OBJECT_0);
	time = thread_time(thread);
	cycles = thread_cycles(thread);
	CHECK(time >= 130 * MS && time < 1000 * MS, "%llu", time);
	CHECK(cycles >= 130 * cycles_per_ms && cycles < 1000 * cycles_per_ms, "%llu", cycles);
	CHECK(TerminateThread(thread, 1));
	CHECK(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
	time = thread_time(thread);
	CHECK(time >= 130 * MS && time < 1000 * MS, "%llu", time);
	CloseHandle(thread);
	CloseHandle(event);
}

static HANDLE start_child(const char *how, HANDLE *ready)
{
	SECURITY_ATTRIBUTES attr = { sizeof(attr), NULL, TRUE };
	char name[MAX_PATH], cmd[MAX_PATH + 50];
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi = {0};

	*ready = CreateEventA(&attr, FALSE, FALSE, NULL);
	GetModuleFileNameA(NULL, name, sizeof(name));
	sprintf(cmd, "\"%s\" %s %lu", name, how, (ULONG)(ULONG_PTR)*ready);
	CHECK(CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi), "%lu", GetLastError());
	CloseHandle(pi.hThread);
	return pi.hProcess;
}

/* its number in the list of processes */
static ULONGLONG listed_cycles(DWORD pid)
{
	/* the official declaration calls it reserved */
	struct { ULONG next, threads; LARGE_INTEGER size; ULONG faults, high; ULONGLONG cycles; } *info;
	ULONGLONG ret = 0;
	ULONG size = 0;
	char *buffer;

	NtQuerySystemInformation(SystemProcessInformation, NULL, 0, &size);
	buffer = malloc(size += 65536);
	if (!NtQuerySystemInformation(SystemProcessInformation, buffer, size, &size))
		for (info = (void *)buffer; ; info = (void *)((char *)info + info->next)) {
			if ((DWORD)(ULONG_PTR)((SYSTEM_PROCESS_INFORMATION *)info)->UniqueProcessId == pid)
				ret = info->cycles;
			if (!info->next)
				break;
		}
	free(buffer);
	return ret;
}

static void test_processes(void)
{
	static const char *how[] = { "exit", "thread", "wait", "abort" };
	ULONGLONG own = process_time(GetCurrentProcess()), time;
	HANDLE process, ready;
	ULONG64 cycles;
	DWORD code;

	for (unsigned i = 0; i < ARRAYSIZE(how); i++) {
		process = start_child(how[i], &ready);
		CHECK(WaitForSingleObject(ready, 60000) == WAIT_OBJECT_0);
		if (!strcmp(how[i], "wait")) {
			time = process_time(process);
			cycles = process_cycles(process);
			CHECK(time >= 280 * MS && time < 10000 * MS, "%s: %llu", how[i], time);
			CHECK(cycles >= 280 * cycles_per_ms, "%s: %llu", how[i], cycles);
			cycles = listed_cycles(GetProcessId(process));
			CHECK(cycles >= 280 * cycles_per_ms, "%s: %llu", how[i], cycles);
			CHECK(TerminateProcess(process, 7));
		}
		CHECK(WaitForSingleObject(process, 20000) == WAIT_OBJECT_0);
		CHECK(GetExitCodeProcess(process, &code) && code == 7, "%s: %lu", how[i], code);
		time = process_time(process);
		cycles = process_cycles(process);
		CHECK(time >= 280 * MS && time < 10000 * MS, "%s: %llu", how[i], time);
		CHECK(cycles >= 280 * cycles_per_ms, "%s: %llu", how[i], cycles);
		CloseHandle(process);
		CloseHandle(ready);
	}
	time = process_time(GetCurrentProcess()) - own;
	CHECK(time < 400 * MS, "%llu", time);
}

static void test_groups(void)
{
	USHORT count = 0, groups[8] = { 9, 9 };
	HANDLE process, ready;

	CHECK(!GetProcessGroupAffinity(GetCurrentProcess(), &count, groups) && GetLastError() == ERROR_INSUFFICIENT_BUFFER, "%lu",
	      GetLastError());
	CHECK(count >= 1 && count <= 8, "%u", count);
	count = 8;
	CHECK(GetProcessGroupAffinity(GetCurrentProcess(), &count, groups), "%lu", GetLastError());
	CHECK(count >= 1 && count <= 8 && groups[0] < 8, "%u, %u", count, groups[0]);

	process = start_child("wait", &ready);
	count = 8;
	CHECK(GetProcessGroupAffinity(process, &count, groups) && count >= 1, "%lu", GetLastError());
	TerminateProcess(process, 0);
	CloseHandle(process);
	CloseHandle(ready);
	count = 8;
	CHECK(!GetProcessGroupAffinity(NULL, &count, groups) && GetLastError() == ERROR_INVALID_HANDLE, "%lu", GetLastError());
}

static int child(const char *how, HANDLE ready)
{
	HANDLE thread = CreateThread(NULL, 0, burn_thread, (void *)100, 0, NULL);

	burn(200);
	WaitForSingleObject(thread, INFINITE);
	SetEvent(ready);
	if (!strcmp(how, "wait"))
		Sleep(INFINITE);
	if (!strcmp(how, "thread"))
		ExitThread(7);
	if (!strcmp(how, "abort"))
		TerminateProcess(GetCurrentProcess(), 7);
	return 7;
}

int main(int argc, char **argv)
{
	if (argc == 3)
		return child(argv[1], (HANDLE)(ULONG_PTR)strtoull(argv[2], NULL, 10));
	RUN(test_current);
	RUN(test_other_threads);
	RUN(test_processes);
	RUN(test_groups);
	return finish("times");
}
