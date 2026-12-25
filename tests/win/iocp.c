// SPDX-License-Identifier: LGPL-2.1-or-later
/* I/O completion ports: posted packets, file I/O, threads, APCs, closing. */
#include "wintest.h"

static void test_basic(void)
{
	HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
	OVERLAPPED_ENTRY e[8];
	OVERLAPPED *ov;
	ULONG_PTR key;
	DWORD n, i;
	ULONG got;

	CHECK(port != NULL);
	CHECK(!GetQueuedCompletionStatus(port, &n, &key, &ov, 0) && GetLastError() == WAIT_TIMEOUT);
	CHECK(!GetQueuedCompletionStatus(port, &n, &key, &ov, 20) && GetLastError() == WAIT_TIMEOUT);
	CHECK(WaitForSingleObject(port, 0) == WAIT_TIMEOUT);
	for (i = 0; i < 5; i++)
		CHECK(PostQueuedCompletionStatus(port, 100 + i, i, (OVERLAPPED *)(ULONG_PTR)(0x1000 + i)));
	CHECK(WaitForSingleObject(port, 0) == WAIT_OBJECT_0);
	CHECK(GetQueuedCompletionStatus(port, &n, &key, &ov, 0));
	CHECK(n == 100 && key == 0 && ov == (void *)0x1000);
	CHECK(GetQueuedCompletionStatusEx(port, e, 8, &got, 0, FALSE));
	CHECK(got == 4, "%lu", got);
	for (i = 0; i < got; i++)
		CHECK(e[i].dwNumberOfBytesTransferred == 101 + i && e[i].lpCompletionKey == 1 + i);
	CHECK(WaitForSingleObject(port, 0) == WAIT_TIMEOUT);
	CloseHandle(port);
	CHECK(!PostQueuedCompletionStatus(port, 0, 0, NULL) && GetLastError() == ERROR_INVALID_HANDLE);
}

static HANDLE queue;
static LONG received, posted_sum, received_sum;

static DWORD WINAPI worker(void *arg)
{
	OVERLAPPED *ov;
	ULONG_PTR key;
	DWORD n;

	while (GetQueuedCompletionStatus(queue, &n, &key, &ov, INFINITE)) {
		if (key == ~(ULONG_PTR)0)
			return 0;
		InterlockedExchangeAdd(&received_sum, (LONG)key);
		InterlockedIncrement(&received);
	}
	return 1;
}

static DWORD WINAPI producer(void *arg)
{
	int i;

	for (i = 1; i <= 2000; i++) {
		if (!PostQueuedCompletionStatus(queue, 0, i, NULL))
			return 1;
		InterlockedExchangeAdd(&posted_sum, i);
	}
	return 0;
}

static void test_threads(void)
{
	HANDLE t[8], p[4];
	DWORD code;
	int i;

	queue = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 4);
	for (i = 0; i < 8; i++)
		t[i] = CreateThread(NULL, 0, worker, NULL, 0, NULL);
	for (i = 0; i < 4; i++)
		p[i] = CreateThread(NULL, 0, producer, NULL, 0, NULL);
	CHECK(WaitForMultipleObjects(4, p, TRUE, 60000) == WAIT_OBJECT_0);
	for (i = 0; i < 8; i++)
		PostQueuedCompletionStatus(queue, 0, ~(ULONG_PTR)0, NULL);
	CHECK(WaitForMultipleObjects(8, t, TRUE, 60000) == WAIT_OBJECT_0);
	CHECK(received == 8000, "%ld", received);
	CHECK(received_sum == posted_sum);
	for (i = 0; i < 8; i++) {
		GetExitCodeThread(t[i], &code);
		CHECK(!code);
		CloseHandle(t[i]);
	}
	for (i = 0; i < 4; i++)
		CloseHandle(p[i]);
	CloseHandle(queue);
}

/* Overlapped file and pipe I/O completes to a port through the server. */
static void test_io(void)
{
	WCHAR dir[MAX_PATH], path[MAX_PATH];
	char out[4096], in[4096];
	OVERLAPPED ov = { 0 }, ov2 = { 0 }, *done;
	HANDLE f, port, srv, cli;
	ULONG_PTR key = 0;
	DWORD n = 0;
	int i;

	for (i = 0; i < (int)sizeof(out); i++)
		out[i] = i * 7;
	GetTempPathW(MAX_PATH, dir);
	GetTempFileNameW(dir, L"lsw", 0, path);
	f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
			FILE_FLAG_OVERLAPPED | FILE_FLAG_DELETE_ON_CLOSE, NULL);
	CHECK(f != INVALID_HANDLE_VALUE);
	port = CreateIoCompletionPort(f, NULL, 42, 0);
	CHECK(port != NULL);
	CHECK(WriteFile(f, out, sizeof(out), NULL, &ov) || GetLastError() == ERROR_IO_PENDING);
	CHECK(GetQueuedCompletionStatus(port, &n, &key, &done, 5000));
	CHECK(n == sizeof(out) && key == 42 && done == &ov);
	CHECK(ReadFile(f, in, sizeof(in), NULL, &ov) || GetLastError() == ERROR_IO_PENDING);
	CHECK(GetQueuedCompletionStatus(port, &n, &key, &done, 5000));
	CHECK(n == sizeof(in) && done == &ov && !memcmp(in, out, sizeof(in)));
	CloseHandle(f);

	/* a read that really has to wait */
	srv = CreateNamedPipeW(L"\\\\.\\pipe\\lsw-test", PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
			       PIPE_TYPE_BYTE, 1, 4096, 4096, 0, NULL);
	CHECK(srv != INVALID_HANDLE_VALUE);
	cli = CreateFileW(L"\\\\.\\pipe\\lsw-test", GENERIC_READ | GENERIC_WRITE, 0, NULL,
			  OPEN_EXISTING, 0, NULL);
	CHECK(cli != INVALID_HANDLE_VALUE);
	CHECK(CreateIoCompletionPort(srv, port, 43, 0) == port);
	CHECK(!ReadFile(srv, in, 5, NULL, &ov2) && GetLastError() == ERROR_IO_PENDING);
	CHECK(!GetQueuedCompletionStatus(port, &n, &key, &done, 20));
	CHECK(WriteFile(cli, "hello", 5, &n, NULL));
	CHECK(GetQueuedCompletionStatus(port, &n, &key, &done, 5000));
	CHECK(n == 5 && key == 43 && done == &ov2 && !memcmp(in, "hello", 5));
	CloseHandle(cli);
	CloseHandle(srv);
	CloseHandle(port);
}

static int apcs;
static void WINAPI apc(ULONG_PTR arg)
{
	apcs++;
}

static void test_apc(void)
{
	HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
	OVERLAPPED_ENTRY e[2];
	ULONG got;

	QueueUserAPC(apc, GetCurrentThread(), 0);
	CHECK(!GetQueuedCompletionStatusEx(port, e, 2, &got, 0, FALSE) && GetLastError() == WAIT_TIMEOUT);
	CHECK(!apcs);
	CHECK(!GetQueuedCompletionStatusEx(port, e, 2, &got, 1000, TRUE) &&
	      GetLastError() == WAIT_IO_COMPLETION);
	CHECK(apcs == 1);
	CloseHandle(port);
}

static DWORD WINAPI closed_thread(void *arg)
{
	OVERLAPPED *ov;
	ULONG_PTR key;
	DWORD n;

	if (GetQueuedCompletionStatus(arg, &n, &key, &ov, INFINITE))
		return 0;
	return GetLastError();
}

static void test_close(void)
{
	HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
	HANDLE t = CreateThread(NULL, 0, closed_thread, port, 0, NULL);
	DWORD code = 0;

	Sleep(100);
	CloseHandle(port);
	CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
	GetExitCodeThread(t, &code);
	CHECK(code == ERROR_ABANDONED_WAIT_0, "code %lu", code);
	CloseHandle(t);
}

static LONG work_done;
static DWORD WINAPI work(void *arg)
{
	if (InterlockedIncrement(&work_done) == 1000)
		SetEvent(arg);
	return 0;
}

/* The system thread pool is built on completion ports. */
static void test_threadpool(void)
{
	HANDLE e = CreateEventW(NULL, FALSE, FALSE, NULL);
	int i;

	for (i = 0; i < 1000; i++)
		CHECK(QueueUserWorkItem(work, e, 0));
	CHECK(WaitForSingleObject(e, 30000) == WAIT_OBJECT_0, "%ld", work_done);
	CloseHandle(e);
}

int main(void)
{
	RUN(test_basic);
	RUN(test_threads);
	RUN(test_io);
	RUN(test_apc);
	RUN(test_close);
	RUN(test_threadpool);
	return finish("iocp");
}
