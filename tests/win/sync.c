// SPDX-License-Identifier: LGPL-2.1-or-later
/* NT dispatcher objects as a Windows program sees them. */
#include "wintest.h"

static void test_events(void)
{
	HANDLE a = CreateEventW(NULL, FALSE, FALSE, NULL);
	HANDLE m = CreateEventW(NULL, TRUE, FALSE, NULL);

	CHECK(WaitForSingleObject(a, 0) == WAIT_TIMEOUT);
	CHECK(SetEvent(a));
	CHECK(SetEvent(a));
	CHECK(WaitForSingleObject(a, 0) == WAIT_OBJECT_0);
	CHECK(WaitForSingleObject(a, 0) == WAIT_TIMEOUT);
	CHECK(SetEvent(a));
	CHECK(ResetEvent(a));
	CHECK(WaitForSingleObject(a, 10) == WAIT_TIMEOUT);

	CHECK(SetEvent(m));
	CHECK(WaitForSingleObject(m, 0) == WAIT_OBJECT_0);
	CHECK(WaitForSingleObject(m, INFINITE) == WAIT_OBJECT_0);
	CHECK(PulseEvent(m));
	CHECK(WaitForSingleObject(m, 0) == WAIT_TIMEOUT);
	CloseHandle(a);
	CHECK(WaitForSingleObject(a, 0) == WAIT_FAILED && GetLastError() == ERROR_INVALID_HANDLE);
	CHECK(!SetEvent(a) && GetLastError() == ERROR_INVALID_HANDLE);
	CloseHandle(m);
}

static void test_semaphore(void)
{
	HANDLE s = CreateSemaphoreW(NULL, 1, 3, NULL);
	LONG prev = -1;

	CHECK(WaitForSingleObject(s, 0) == WAIT_OBJECT_0);
	CHECK(WaitForSingleObject(s, 0) == WAIT_TIMEOUT);
	CHECK(ReleaseSemaphore(s, 2, &prev) && prev == 0, "prev %ld", prev);
	CHECK(!ReleaseSemaphore(s, 2, &prev) && GetLastError() == ERROR_TOO_MANY_POSTS);
	CHECK(ReleaseSemaphore(s, 1, &prev) && prev == 2, "prev %ld", prev);
	CHECK(!SetEvent(s) && GetLastError() == ERROR_INVALID_HANDLE);
	CloseHandle(s);
}

static DWORD WINAPI abandon_thread(void *arg)
{
	CHECK(WaitForSingleObject(arg, 0) == WAIT_OBJECT_0);
	CHECK(WaitForSingleObject(arg, 0) == WAIT_OBJECT_0);
	return 0;
}

static DWORD WINAPI not_owner_thread(void *arg)
{
	CHECK(WaitForSingleObject(arg, 0) == WAIT_TIMEOUT);
	CHECK(!ReleaseMutex(arg) && GetLastError() == ERROR_NOT_OWNER);
	return 0;
}

static void test_mutex(void)
{
	HANDLE m = CreateMutexW(NULL, TRUE, NULL), t;

	CHECK(WaitForSingleObject(m, 0) == WAIT_OBJECT_0);
	t = CreateThread(NULL, 0, not_owner_thread, m, 0, NULL);
	CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
	CloseHandle(t);
	CHECK(ReleaseMutex(m));
	CHECK(ReleaseMutex(m));
	CHECK(!ReleaseMutex(m) && GetLastError() == ERROR_NOT_OWNER);

	t = CreateThread(NULL, 0, abandon_thread, m, 0, NULL);
	CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
	CloseHandle(t);
	CHECK(WaitForSingleObject(m, 1000) == WAIT_ABANDONED);
	CHECK(ReleaseMutex(m));
	CHECK(WaitForSingleObject(m, 0) == WAIT_OBJECT_0);
	CHECK(ReleaseMutex(m));
	CloseHandle(m);
}

static void test_multiple(void)
{
	HANDLE h[MAXIMUM_WAIT_OBJECTS];
	int i;

	for (i = 0; i < MAXIMUM_WAIT_OBJECTS; i++)
		h[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
	CHECK(WaitForMultipleObjects(64, h, FALSE, 0) == WAIT_TIMEOUT);
	SetEvent(h[63]);
	SetEvent(h[17]);
	CHECK(WaitForMultipleObjects(64, h, FALSE, 1000) == WAIT_OBJECT_0 + 17);
	CHECK(WaitForMultipleObjects(64, h, FALSE, 1000) == WAIT_OBJECT_0 + 63);
	for (i = 0; i < 63; i++)
		SetEvent(h[i]);
	CHECK(WaitForMultipleObjects(64, h, TRUE, 20) == WAIT_TIMEOUT);
	CHECK(WaitForSingleObject(h[5], 0) == WAIT_OBJECT_0);	/* must not be eaten */
	SetEvent(h[5]);
	SetEvent(h[63]);
	CHECK(WaitForMultipleObjects(64, h, TRUE, 1000) == WAIT_OBJECT_0);
	CHECK(WaitForMultipleObjects(64, h, FALSE, 0) == WAIT_TIMEOUT);
	for (i = 0; i < MAXIMUM_WAIT_OBJECTS; i++)
		CloseHandle(h[i]);
}

struct pingpong {
	HANDLE ping, pong;
	int rounds;
	BOOL saw;
};

static DWORD WINAPI pong_thread(void *arg)
{
	struct pingpong *p = arg;
	int i;

	for (i = 0; i < p->rounds; i++) {
		if (WaitForSingleObject(p->ping, 10000) != WAIT_OBJECT_0)
			return 1;
		SetEvent(p->pong);
	}
	return 0;
}

static void test_signal_and_wait(void)
{
	struct pingpong p = { .rounds = 2000 };
	DWORD ret = 0, code = 99;
	HANDLE t, m;
	int i;

	p.ping = CreateEventW(NULL, FALSE, FALSE, NULL);
	p.pong = CreateEventW(NULL, FALSE, FALSE, NULL);
	t = CreateThread(NULL, 0, pong_thread, &p, 0, NULL);
	for (i = 0; i < p.rounds && !ret; i++)
		ret = SignalObjectAndWait(p.ping, p.pong, 10000, FALSE);
	CHECK(!ret, "ret %lu in round %d", ret, i);
	CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
	GetExitCodeThread(t, &code);
	CHECK(!code);
	CloseHandle(t);

	CHECK(SignalObjectAndWait(p.ping, p.pong, 0, FALSE) == WAIT_TIMEOUT);
	CHECK(WaitForSingleObject(p.ping, 0) == WAIT_OBJECT_0);
	m = CreateMutexW(NULL, FALSE, NULL);
	SetEvent(p.pong);
	CHECK(SignalObjectAndWait(m, p.pong, 0, FALSE) == WAIT_FAILED &&
	      GetLastError() == ERROR_NOT_OWNER);
	CHECK(WaitForSingleObject(p.pong, 0) == WAIT_OBJECT_0);	/* wait did not happen */
	CloseHandle(m);
	CloseHandle(p.ping);
	CloseHandle(p.pong);
}

static LONG apc_ran;
static void WINAPI apc(ULONG_PTR arg)
{
	apc_ran += arg;
}

static DWORD WINAPI apc_thread(void *arg)
{
	/* alertable infinite wait, ended by an APC from the main thread */
	return WaitForSingleObjectEx(arg, INFINITE, TRUE);
}

static void test_apc(void)
{
	HANDLE e = CreateEventW(NULL, FALSE, FALSE, NULL), t;
	DWORD code = 0;

	CHECK(WaitForSingleObjectEx(e, 0, TRUE) == WAIT_TIMEOUT);
	QueueUserAPC(apc, GetCurrentThread(), 1);
	CHECK(WaitForSingleObject(e, 0) == WAIT_TIMEOUT);
	CHECK(!apc_ran);
	CHECK(WaitForSingleObjectEx(e, 0, TRUE) == WAIT_IO_COMPLETION);
	CHECK(apc_ran == 1);
	QueueUserAPC(apc, GetCurrentThread(), 1);
	SetEvent(e);
	CHECK(WaitForSingleObjectEx(e, 0, TRUE) == WAIT_OBJECT_0 || apc_ran == 2);
	SleepEx(0, TRUE);
	CHECK(apc_ran == 2);
	ResetEvent(e);

	t = CreateThread(NULL, 0, apc_thread, e, 0, NULL);
	Sleep(50);
	QueueUserAPC(apc, t, 1);
	CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
	GetExitCodeThread(t, &code);
	CHECK(code == WAIT_IO_COMPLETION, "code %#lx", code);
	CHECK(apc_ran == 3);
	CloseHandle(t);
	CloseHandle(e);
}

static HANDLE contended;
static volatile LONG shared_count;

static DWORD WINAPI contend_thread(void *arg)
{
	int i;

	for (i = 0; i < 3000; i++) {
		if (WaitForSingleObject(contended, INFINITE))
			break;
		shared_count = shared_count + 1;	/* a race unless the mutex works */
		ReleaseMutex(contended);
	}
	return 0;
}

static void test_contention(void)
{
	HANDLE t[8];
	int i;

	contended = CreateMutexW(NULL, FALSE, NULL);
	for (i = 0; i < 8; i++)
		t[i] = CreateThread(NULL, 0, contend_thread, NULL, 0, NULL);
	CHECK(WaitForMultipleObjects(8, t, TRUE, 120000) == WAIT_OBJECT_0);
	CHECK(shared_count == 8 * 3000, "%ld", shared_count);
	for (i = 0; i < 8; i++)
		CloseHandle(t[i]);
	CloseHandle(contended);
}

/* Timers, threads and processes are waitable, too. */
static void test_timer(void)
{
	HANDLE t = CreateWaitableTimerW(NULL, FALSE, NULL);
	LARGE_INTEGER due = { .QuadPart = -300000 };	/* 30 ms */
	double start = seconds(), took;

	CHECK(WaitForSingleObject(t, 0) == WAIT_TIMEOUT);
	CHECK(SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE));
	CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
	took = seconds() - start;
	CHECK(took > 0.025, "%f", took);
	CloseHandle(t);
}

#define NAME L"lsw-test-named-mutex"
#define EVNAME L"lsw-test-named-event"

static NTSTATUS (WINAPI *pNtClose)(HANDLE);
static NTSTATUS (WINAPI *pNtCreateEvent)(HANDLE *, ACCESS_MASK, void *, int, BOOLEAN);
static NTSTATUS (WINAPI *pNtSetEvent)(HANDLE, LONG *);
static NTSTATUS (WINAPI *pNtWaitForSingleObject)(HANDLE, BOOLEAN, LARGE_INTEGER *);
static NTSTATUS (WINAPI *pNtDuplicateObject)(HANDLE, HANDLE, HANDLE, HANDLE *, ACCESS_MASK, ULONG, ULONG);
static NTSTATUS (WINAPI *pNtQueryInformationFile)(HANDLE, void *, void *, ULONG, int);

/* only system calls, because the locks of the C library or the heap would be lost with the thread on Windows, too */
static DWORD WINAPI busy_thread(void *arg)
{
	static HANDLE file;
	LARGE_INTEGER zero = { .QuadPart = 0 }, info[3];
	void *iosb[2];
	HANDLE h;

	if (!file)
		file = CreateFileW(L"C:\\windows\\system32\\ntdll.dll", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, 0);
	for (;; InterlockedIncrement(arg)) {
		if (!pNtCreateEvent(&h, EVENT_ALL_ACCESS, NULL, 1, FALSE)) {
			pNtSetEvent(h, NULL);
			pNtWaitForSingleObject(h, FALSE, &zero);
			pNtClose(h);
		}
		if (!pNtDuplicateObject(GetCurrentProcess(), file, GetCurrentProcess(), &h, 0, 0, DUPLICATE_SAME_ACCESS)) {
			pNtQueryInformationFile(h, iosb, info, sizeof(info), 5 /* FileStandardInformation */);
			pNtClose(h);
		}
	}
	return 0;
}

/* Threads that are terminated at any time don't take locks with them that the system calls of others need. */
static void test_terminate(void)
{
	HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	volatile LONG rounds;
	HANDLE thread, event;
	unsigned int i, j;

	pNtClose = (void *)GetProcAddress(ntdll, "NtClose");
	pNtCreateEvent = (void *)GetProcAddress(ntdll, "NtCreateEvent");
	pNtSetEvent = (void *)GetProcAddress(ntdll, "NtSetEvent");
	pNtWaitForSingleObject = (void *)GetProcAddress(ntdll, "NtWaitForSingleObject");
	pNtDuplicateObject = (void *)GetProcAddress(ntdll, "NtDuplicateObject");
	pNtQueryInformationFile = (void *)GetProcAddress(ntdll, "NtQueryInformationFile");

	for (i = 0; i < 400; i++) {
		rounds = 0;
		thread = CreateThread(NULL, 0, busy_thread, (void *)&rounds, i % 2 ? CREATE_SUSPENDED : 0, NULL);
		CHECK(thread != NULL);
		if (!thread) {
			printf("no thread in round %u\n", i);
			break;
		}
		if (!(i % 2)) {
			while (!rounds)
				Sleep(0);
			for (j = 0; j < i * 50; j++)
				YieldProcessor();
		}
		CHECK(TerminateThread(thread, 5));
		CHECK(WaitForSingleObject(thread, 20000) == WAIT_OBJECT_0);
		CloseHandle(thread);
		event = CreateEventW(NULL, FALSE, TRUE, NULL);
		CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
		CloseHandle(event);
	}
}

static int child(void)
{
	HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, NAME);
	HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, EVNAME);

	if (!m || !e)
		return 1;
	if (WaitForSingleObject(e, 0) != WAIT_FAILED || GetLastError() != ERROR_ACCESS_DENIED)
		return 2;	/* no SYNCHRONIZE access */
	if (WaitForSingleObject(m, 1000))
		return 3;
	SetEvent(e);
	Sleep(INFINITE);
	return 4;
}

/* Shared between processes, abandoned when one of them is killed. */
static void test_processes(void)
{
	HANDLE m = CreateMutexW(NULL, FALSE, NAME);
	HANDLE e = CreateEventW(NULL, FALSE, FALSE, EVNAME);
	STARTUPINFOW si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	WCHAR cmd[MAX_PATH + 16], path[MAX_PATH];
	HANDLE both[2];

	GetModuleFileNameW(NULL, path, MAX_PATH);
	swprintf(cmd, ARRAYSIZE(cmd), L"\"%ls\" child", path);
	CHECK(CreateProcessW(path, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
	both[0] = e;
	both[1] = pi.hProcess;
	CHECK(WaitForMultipleObjects(2, both, FALSE, 60000) == WAIT_OBJECT_0);
	CHECK(WaitForSingleObject(m, 0) == WAIT_TIMEOUT);
	CHECK(TerminateProcess(pi.hProcess, 5));
	CHECK(WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0);
	CHECK(WaitForSingleObject(m, 10000) == WAIT_ABANDONED);
	CHECK(ReleaseMutex(m));
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	CloseHandle(m);
	CloseHandle(e);
}

int main(int argc, char **argv)
{
	if (argc > 1)
		return child();
	RUN(test_events);
	RUN(test_semaphore);
	RUN(test_mutex);
	RUN(test_multiple);
	RUN(test_signal_and_wait);
	RUN(test_apc);
	RUN(test_contention);
	RUN(test_timer);
	RUN(test_terminate);
	RUN(test_processes);
	return finish("sync");
}
