// SPDX-License-Identifier: LGPL-2.1-or-later
/* Cost of the operations LSW moves out of wineserver, signals and ioctls. */
#include "wintest.h"

static double run_for = 0.5;
static const char *only;	/* those with this in their names */

#define BENCH(name, body) do { \
	if (only && !strstr(name, only)) \
		break; \
	double start_ = seconds(), t_; \
	unsigned long n_ = 0, i_; \
	do { \
		for (i_ = 0; i_ < 200; i_++) { body; } \
		n_ += 200; \
		t_ = seconds() - start_; \
	} while (t_ < run_for); \
	printf("%-40s %10.1f ns\n", name, t_ / n_ * 1e9); \
	fflush(stdout); \
} while (0)

static HANDLE ping, pong;
static volatile LONG stop;

static DWORD WINAPI pong_thread(void *arg)
{
	while (!WaitForSingleObject(ping, INFINITE) && !stop)
		SetEvent(pong);
	return 0;
}

static HANDLE port;
static DWORD WINAPI port_thread(void *arg)
{
	OVERLAPPED *ov;
	ULONG_PTR key;
	DWORD n;

	while (GetQueuedCompletionStatus(port, &n, &key, &ov, INFINITE) && key)
		SetEvent(pong);
	return 0;
}

int main(int argc, char **argv)
{
	HANDLE a = CreateEventW(NULL, FALSE, FALSE, NULL), m = CreateMutexW(NULL, FALSE, NULL);
	HANDLE s = CreateSemaphoreW(NULL, 0, 100, NULL), h[8], t;
	OVERLAPPED *ov;
	ULONG_PTR key;
	DWORD n;
	int i;

	if (argc > 1)
		run_for = atof(argv[1]);
	if (argc > 2)
		only = argv[2];
	printf("%d-bit\n", (int)sizeof(void *) * 8);
	for (i = 0; i < 8; i++)
		h[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
	BENCH("SetEvent", SetEvent(a));
	ResetEvent(a);
	BENCH("SetEvent + WaitForSingleObject", SetEvent(a); WaitForSingleObject(a, INFINITE));
	BENCH("WaitForSingleObject(0) not signaled", WaitForSingleObject(a, 0));
	BENCH("mutex acquire + release", WaitForSingleObject(m, INFINITE); ReleaseMutex(m));
	BENCH("semaphore release + acquire", ReleaseSemaphore(s, 1, NULL); WaitForSingleObject(s, INFINITE));
	BENCH("WaitForMultipleObjects any of 8", SetEvent(h[7]); WaitForMultipleObjects(8, h, FALSE, INFINITE));

	ping = CreateEventW(NULL, FALSE, FALSE, NULL);
	pong = CreateEventW(NULL, FALSE, FALSE, NULL);
	t = CreateThread(NULL, 0, pong_thread, NULL, 0, NULL);
	BENCH("event round trip between threads", SetEvent(ping); WaitForSingleObject(pong, INFINITE));
	BENCH("same with SignalObjectAndWait", SignalObjectAndWait(ping, pong, INFINITE, FALSE));
	stop = 1;
	SetEvent(ping);
	WaitForSingleObject(t, INFINITE);
	ResetEvent(pong);

	port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
	BENCH("completion port post + get",
	      PostQueuedCompletionStatus(port, 0, 1, NULL);
	      GetQueuedCompletionStatus(port, &n, &key, &ov, INFINITE));
	BENCH("completion port poll, empty", GetQueuedCompletionStatus(port, &n, &key, &ov, 0));
	t = CreateThread(NULL, 0, port_thread, NULL, 0, NULL);
	BENCH("completion port to another thread",
	      PostQueuedCompletionStatus(port, 0, 1, NULL); WaitForSingleObject(pong, INFINITE));
	PostQueuedCompletionStatus(port, 0, 0, NULL);
	WaitForSingleObject(t, INFINITE);

#ifdef _WIN64
	{
		static const BYTE tmpl[] = { 0x4c, 0x8b, 0xd1, 0xb8, 0, 0, 0, 0, 0x0f, 0x05, 0xc3 };
		BYTE *code = VirtualAlloc(NULL, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		NTSTATUS (NTAPI *nt)(HANDLE, LONG *) =
			(void *)GetProcAddress(GetModuleHandleW(L"ntdll"), "NtSetEvent");
		NTSTATUS (NTAPI *raw)(HANDLE, LONG *) = (void *)code;

		memcpy(code, tmpl, sizeof(tmpl));
		memcpy(code + 4, (BYTE *)nt + 4, 4);
		BENCH("NtSetEvent through ntdll", nt(a, NULL));
		BENCH("NtSetEvent by raw syscall", raw(a, NULL));
	}
#endif
	{
		LARGE_INTEGER pos = { 0 };
		WCHAR path[MAX_PATH];
		HANDLE f;

		GetModuleFileNameW(NULL, path, MAX_PATH);
		f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		BENCH("SetFilePointerEx + ReadFile of 16 bytes", char buf[16];
		      SetFilePointerEx(f, pos, NULL, FILE_BEGIN); ReadFile(f, buf, 16, &n, NULL));
	}
	/* what wineserver does; each of these is one request or more */
	{
		WCHAR path[MAX_PATH];
		HWND win;
		HKEY key;
		MSG msg;

		BENCH("open and close a registry key",
		      if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft", 0, KEY_READ, &key))
			      RegCloseKey(key));
		RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows NT\\CurrentVersion", 0,
			      KEY_READ, &key);
		BENCH("read a registry value", n = sizeof(path);
		      RegQueryValueExW(key, L"ProductName", NULL, NULL, (BYTE *)path, &n));
		RegCloseKey(key);
		BENCH("create and close an event", CloseHandle(CreateEventW(NULL, FALSE, FALSE, NULL)));
		GetModuleFileNameW(NULL, path, MAX_PATH);
		BENCH("open and close a file",
		      CloseHandle(CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL)));
		win = CreateWindowW(L"static", NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
		BENCH("post a message and get it", PostMessageW(win, WM_USER, 0, 0);
		      GetMessageW(&msg, win, WM_USER, WM_USER));
		DestroyWindow(win);
	}
	return 0;
}
