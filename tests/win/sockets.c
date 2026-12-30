// SPDX-License-Identifier: LGPL-2.1-or-later
/* Sending and receiving when the data fits or is there already, which LSW does without its server:
 * nothing else may be different.  Order, events, completions, errors, several processes. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include "wintest.h"

#ifndef FILE_SKIP_COMPLETION_PORT_ON_SUCCESS
#define FILE_SKIP_COMPLETION_PORT_ON_SUCCESS 1
#define FILE_SKIP_SET_EVENT_ON_HANDLE 2
#endif
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

static char self[MAX_PATH];
static int in_process_events;	/* can events be changed without a request? */

static struct sockaddr_in loopback(int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };

	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	return a;
}

static SOCKET new_socket(int type)
{
	SOCKET s = WSASocketW(AF_INET, type, 0, NULL, 0, WSA_FLAG_OVERLAPPED);

	CHECK(s != INVALID_SOCKET, "%d", WSAGetLastError());
	return s;
}

static SOCKET listener(struct sockaddr_in *addr)
{
	SOCKET s = new_socket(SOCK_STREAM);
	int len = sizeof(*addr);

	*addr = loopback(0);
	CHECK(!bind(s, (void *)addr, len));
	CHECK(!listen(s, 5));
	CHECK(!getsockname(s, (void *)addr, &len));
	return s;
}

static void tcp_pair(SOCKET *a, SOCKET *b)
{
	struct sockaddr_in addr;
	SOCKET l = listener(&addr);
	BOOL on = TRUE;

	*a = new_socket(SOCK_STREAM);
	CHECK(!connect(*a, (void *)&addr, sizeof(addr)));
	*b = accept(l, NULL, NULL);
	CHECK(*b != INVALID_SOCKET);
	setsockopt(*a, IPPROTO_TCP, TCP_NODELAY, (void *)&on, sizeof(on));
	setsockopt(*b, IPPROTO_TCP, TCP_NODELAY, (void *)&on, sizeof(on));
	closesocket(l);
}

static SOCKET udp_socket(struct sockaddr_in *addr)
{
	SOCKET s = new_socket(SOCK_DGRAM);
	int len = sizeof(*addr);

	*addr = loopback(0);
	CHECK(!bind(s, (void *)addr, len));
	CHECK(!getsockname(s, (void *)addr, &len));
	return s;
}

static void set_nonblocking(SOCKET s, u_long on)
{
	CHECK(!ioctlsocket(s, FIONBIO, &on));
}

/* wait until something can be received */
static BOOL readable(SOCKET s, int ms)
{
	struct timeval tv = { ms / 1000, ms % 1000 * 1000 };
	fd_set set;

	FD_ZERO(&set);
	FD_SET(s, &set);
	return select(0, &set, NULL, NULL, &tv) == 1;
}

static BOOL recv_all(SOCKET s, char *buf, int len)
{
	while (len) {
		int n = recv(s, buf, len, 0);

		if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK && readable(s, 5000))
			continue;
		if (n <= 0)
			return FALSE;
		buf += n;
		len -= n;
	}
	return TRUE;
}

/* The server sleeps between two requests if there is nothing else to do.  How often it does that is
 * what Linux counts, so this tells about how many requests there have been. */
static DWORD server_pid;
static double server_ticks;	/* it also wakes up by itself, to set the time; how often in a millisecond */

static long long server_sleeps(DWORD pid)
{
	char path[64], buf[4096], *p;
	DWORD n = 0;
	HANDLE f;

	snprintf(path, sizeof(path), "Z:\\proc\\%lu\\status", pid);
	f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return -1;
	ReadFile(f, buf, sizeof(buf) - 1, &n, NULL);
	CloseHandle(f);
	buf[n] = 0;
	if (strncmp(buf, "Name:\twineserver", 16) || !(p = strstr(buf, "\nvoluntary_ctxt_switches:")))
		return -1;
	return _atoi64(p + 25);
}

static void find_server(void)
{
	static struct { DWORD pid; long long before; } s[64];
	WIN32_FIND_DATAA d;
	int i, k, count = 0;
	DWORD code;
	HANDLE h = FindFirstFileA("Z:\\proc\\*", &d);

	if (h == INVALID_HANDLE_VALUE)
		return;
	do {
		DWORD pid = strtoul(d.cFileName, NULL, 10);
		long long n = pid ? server_sleeps(pid) : -1;

		if (n >= 0 && count < 64) {
			s[count].pid = pid;
			s[count++].before = n;
		}
	} while (FindNextFileA(h, &d));
	FindClose(h);
	/* it doesn't sleep if the next one is there already */
	for (k = 0; k < 20000 && !server_pid; k++) {
		GetExitCodeProcess(GetCurrentProcess(), &code);
		if (k % 1000 == 999)
			for (i = 0; i < count; i++)
				if (server_sleeps(s[i].pid) - s[i].before > 1000)
					server_pid = s[i].pid;
	}
}

#define ROUNDS 400
#define COUNT_REQUESTS(what, limit, ...) do { \
	long long before_ = server_sleeps(server_pid), count_; \
	ULONGLONG start_ = GetTickCount64(); \
	int i; \
	for (i = 0; i < ROUNDS; i++) { __VA_ARGS__; } \
	count_ = server_sleeps(server_pid) - before_ - (GetTickCount64() - start_) * server_ticks; \
	printf("     %-44s %.2f requests\n", what, (double)count_ / ROUNDS); \
	CHECK(count_ < (limit) * ROUNDS + ROUNDS / 4, "%s", what); \
} while (0)

static void test_requests(void)
{
	struct sockaddr_in ua, ub, from;
	OVERLAPPED ov = {0}, *pov;
	SOCKET a, b, u, v;
	char buf[100];
	HANDLE event, port;
	ULONG_PTR key;
	DWORD n, fl;
	WSABUF w = { 100, buf };
	int len, extra, in_process_ports;

	find_server();
	CHECK(server_pid, "can't count requests");
	if (!server_pid)
		return;
	{
		long long before = server_sleeps(server_pid);
		ULONGLONG start = GetTickCount64();

		Sleep(1000);
		server_ticks = (double)(server_sleeps(server_pid) - before) / (GetTickCount64() - start);
	}
	memset(buf, 1, sizeof(buf));
	event = CreateEventW(NULL, TRUE, FALSE, NULL);
	SetEvent(event);
	{
		long long before = server_sleeps(server_pid);
		int i;

		for (i = 0; i < ROUNDS; i++)
			SetEvent(event);
		in_process_events = server_sleeps(server_pid) - before < ROUNDS / 2;
	}
	extra = in_process_events ? 0 : 5;
	tcp_pair(&a, &b);
	COUNT_REQUESTS("send, recv", 0, CHECK(send(a, buf, 100, 0) == 100); CHECK(recv(b, buf, 100, 0) == 100));
	COUNT_REQUESTS("WSASend, WSARecv", 0,
		CHECK(!WSASend(a, &w, 1, &n, 0, NULL, NULL) && n == 100); fl = 0;
		CHECK(!WSARecv(b, &w, 1, &n, &fl, NULL, NULL) && n == 100));
	ov.hEvent = event;
	COUNT_REQUESTS("with an event", extra,
		CHECK(!WSASend(a, &w, 1, &n, 0, &ov, NULL)); fl = 0; CHECK(!WSARecv(b, &w, 1, &n, &fl, &ov, NULL)));
	set_nonblocking(a, 1);
	set_nonblocking(b, 1);
	COUNT_REQUESTS("nonblocking, recv until there is no more", 0,
		CHECK(send(a, buf, 100, 0) == 100); CHECK(recv(b, buf, 100, 0) == 100);
		CHECK(recv(b, buf, 100, 0) == -1 && WSAGetLastError() == WSAEWOULDBLOCK));
	port = CreateIoCompletionPort((HANDLE)a, NULL, 1, 0);
	CHECK(port && CreateIoCompletionPort((HANDLE)b, port, 2, 0) == port);
	ov.hEvent = NULL;
	{
		/* with fsync there are such events, but no such ports */
		long long before = server_sleeps(server_pid);
		int i;

		for (i = 0; i < ROUNDS; i++) {
			PostQueuedCompletionStatus(port, 0, 0, NULL);
			GetQueuedCompletionStatus(port, &n, &key, &pov, 0);
		}
		in_process_ports = server_sleeps(server_pid) - before < ROUNDS / 2;
	}
	COUNT_REQUESTS("with a completion port", in_process_ports ? 0 : 4,
		CHECK(!WSASend(a, &w, 1, &n, 0, &ov, NULL)); fl = 0; CHECK(!WSARecv(b, &w, 1, &n, &fl, &ov, NULL));
		CHECK(GetQueuedCompletionStatus(port, &n, &key, &pov, 1000) && key == 1 && n == 100 && pov == &ov);
		CHECK(GetQueuedCompletionStatus(port, &n, &key, &pov, 1000) && key == 2 && n == 100 && pov == &ov));
	CHECK(SetFileCompletionNotificationModes((HANDLE)a, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS | FILE_SKIP_SET_EVENT_ON_HANDLE));
	CHECK(SetFileCompletionNotificationModes((HANDLE)b, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS | FILE_SKIP_SET_EVENT_ON_HANDLE));
	COUNT_REQUESTS("without notifications", 0,
		CHECK(!WSASend(a, &w, 1, &n, 0, &ov, NULL)); fl = 0; CHECK(!WSARecv(b, &w, 1, &n, &fl, &ov, NULL)));
	CHECK(!GetQueuedCompletionStatus(port, &n, &key, &pov, 0) && GetLastError() == WAIT_TIMEOUT);

	u = udp_socket(&ua);
	v = udp_socket(&ub);
	COUNT_REQUESTS("sendto, recvfrom", 0,
		CHECK(sendto(u, buf, 100, 0, (void *)&ub, sizeof(ub)) == 100); len = sizeof(from);
		CHECK(recvfrom(v, buf, 100, 0, (void *)&from, &len) == 100 && from.sin_port == ua.sin_port));
	closesocket(u);
	closesocket(v);
	closesocket(a);
	closesocket(b);
	CloseHandle(port);
	CloseHandle(event);
}

/* a child does something with a socket of ours */
static HANDLE run_child(const char *what, SOCKET s, HANDLE *in, HANDLE *out)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	STARTUPINFOA si = { sizeof(si), .dwFlags = STARTF_USESTDHANDLES };
	PROCESS_INFORMATION pi = {0};
	HANDLE cin, cout;
	char cmd[MAX_PATH + 100];

	CreatePipe(&cin, in, &sa, 0);
	CreatePipe(out, &cout, &sa, 0);
	SetHandleInformation(*in, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(*out, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	si.hStdInput = cin;
	si.hStdOutput = cout;
	si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
	snprintf(cmd, sizeof(cmd), "\"%s\" %s %llu", self, what, (unsigned long long)s);
	CHECK(CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi));
	CloseHandle(cin);
	CloseHandle(cout);
	CloseHandle(pi.hThread);
	return pi.hProcess;
}

/* child: for each line do that and tell the result */
static int child_commands(SOCKET s)
{
	char line[100], buf[1000];
	int n;

	while (fgets(line, sizeof(line), stdin)) {
		if (line[0] == 'r') {
			n = recv(s, buf, sizeof(buf) - 1, 0);
			if (n < 0)
				printf("error %d\n", WSAGetLastError());
			else
				printf("%d %.*s\n", n, n, buf);
		} else if (line[0] == 's') {
			n = send(s, line + 2, (int)strcspn(line + 2, "\r\n"), 0);
			printf("%d %d\n", n, n < 0 ? WSAGetLastError() : 0);
		} else if (line[0] == 'd') {
			printf("%d\n", shutdown(s, SD_SEND));
		} else {
			break;
		}
		fflush(stdout);
	}
	return 0;
}

static const char *ask(HANDLE in, HANDLE out, const char *cmd)
{
	static char buf[1100];
	DWORD n, len = 0;

	WriteFile(in, cmd, (DWORD)strlen(cmd), &n, NULL);
	WriteFile(in, "\n", 1, &n, NULL);
	while (len < sizeof(buf) - 1 && ReadFile(out, buf + len, 1, &n, NULL) && n && buf[len] != '\n')
		len++;
	while (len && buf[len - 1] == '\r')
		len--;
	buf[len] = 0;
	return buf;
}

/* what waits already goes first, whoever has asked for it */
static void test_recv_order(void)
{
	OVERLAPPED ov = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) }, ov2 = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
	char first[4] = "", second[4] = "", buf[20] = "";
	WSABUF w = { 3, first }, w2 = { 3, second };
	DWORD n, fl = 0;
	SOCKET a, b, dup;
	HANDLE child, in, out;
	const char *r;

	tcp_pair(&a, &b);
	child = run_child("commands", b, &in, &out);
	/* both know the socket */
	send(a, "123", 3, 0);
	r = ask(in, out, "r");
	CHECK(!strcmp(r, "3 123"), "%s", r);
	send(a, "456", 3, 0);
	CHECK(recv(b, buf, 20, 0) == 3 && !memcmp(buf, "456", 3));
	CHECK(DuplicateHandle(GetCurrentProcess(), (HANDLE)b, GetCurrentProcess(), (HANDLE *)&dup, 0, FALSE, DUPLICATE_SAME_ACCESS));
	set_nonblocking(b, 1);
	CHECK(recv(dup, buf, 20, 0) == -1 && WSAGetLastError() == WSAEWOULDBLOCK);

	SetEvent(ov.hEvent);
	CHECK(WSARecv(b, &w, 1, NULL, &fl, &ov, NULL) == -1 && WSAGetLastError() == WSA_IO_PENDING);
	CHECK(WaitForSingleObject(ov.hEvent, 0) == WAIT_TIMEOUT);
	CHECK(WSARecv(b, &w2, 1, NULL, &fl, &ov2, NULL) == -1 && WSAGetLastError() == WSA_IO_PENDING);
	r = ask(in, out, "r");
	CHECK(!strcmp(r, "error 10035"), "%s", r);
	send(a, "abcdefghi", 9, 0);
	CHECK(WaitForSingleObject(ov2.hEvent, 5000) == WAIT_OBJECT_0);
	CHECK(GetOverlappedResult((HANDLE)b, &ov, &n, FALSE) && n == 3 && !memcmp(first, "abc", 3), "%s", first);
	CHECK(GetOverlappedResult((HANDLE)b, &ov2, &n, FALSE) && n == 3 && !memcmp(second, "def", 3), "%s", second);
	r = ask(in, out, "r");
	CHECK(!strcmp(r, "3 ghi"), "%s", r);

	/* and the same the other way round: the child waits, blocked */
	set_nonblocking(b, 0);
	WriteFile(in, "r\n", 2, &n, NULL);
	Sleep(300);
	w.buf = first;
	CHECK(WSARecv(b, &w, 1, NULL, &fl, &ov, NULL) == -1 && WSAGetLastError() == WSA_IO_PENDING);
	send(a, "1", 1, 0);
	r = ask(in, out, "x");
	CHECK(!strcmp(r, "1 1"), "%s", r);
	CHECK(WaitForSingleObject(ov.hEvent, 100) == WAIT_TIMEOUT);
	send(a, "2", 1, 0);
	CHECK(WaitForSingleObject(ov.hEvent, 5000) == WAIT_OBJECT_0 && first[0] == '2');
	CHECK(WaitForSingleObject(child, 5000) == WAIT_OBJECT_0);
	/* nothing waits any more */
	send(a, "3", 1, 0);
	CHECK(recv(dup, buf, 20, 0) == 1 && buf[0] == '3');
	CloseHandle(child);
	CloseHandle(in);
	CloseHandle(out);
	closesocket(dup);
	closesocket(a);
	closesocket(b);
	CloseHandle(ov.hEvent);
	CloseHandle(ov2.hEvent);
}

#define BIG (24 * 1024 * 1024)

static void fill(char *p, int len, int from)
{
	int i;

	for (i = 0; i < len; i++)
		p[i] = (char)((from + i) * 7 + ((from + i) >> 9));
}

/* take everything until the other end is closed, and compare */
static int drain(SOCKET s, int len, const char *tail)
{
	static char buf[65536], expect[65536];
	int n, total = 0, bad = 0, tail_len = (int)strlen(tail);

	for (;;) {
		n = recv(s, buf, sizeof(buf), 0);
		if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK && readable(s, 10000))
			continue;
		if (n <= 0)
			break;
		if (total + n <= len) {
			fill(expect, n, total);
			bad += !!memcmp(expect, buf, n);
		} else {
			int i;

			for (i = 0; i < n; i++) {
				int pos = total + i;

				if (pos < len)
					fill(expect, 1, pos);
				else
					expect[0] = pos - len < tail_len ? tail[pos - len] : 0;
				bad += buf[i] != expect[0];
			}
		}
		total += n;
	}
	CHECK(!n, "%d", WSAGetLastError());
	CHECK(!bad, "%d", bad);
	return total;
}

static void test_send_order(void)
{
	char *big = malloc(BIG);
	OVERLAPPED ov = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) }, ov2 = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
	WSABUF w = { BIG, big }, w2 = { 4, (char *)"tail" };
	SOCKET a, b, dup;
	HANDLE child, in, out;
	const char *r;
	DWORD n, fl;
	int ret;

	fill(big, BIG, 0);

	/* one that waits for room, then a small one by the other handle, and one by another process */
	tcp_pair(&a, &b);
	child = run_child("commands", a, &in, &out);
	r = ask(in, out, "s hello");
	CHECK(!strcmp(r, "5 0"), "%s", r);
	CHECK(recv_all(b, (char[5]){0}, 5));
	CHECK(DuplicateHandle(GetCurrentProcess(), (HANDLE)a, GetCurrentProcess(), (HANDLE *)&dup, 0, FALSE, DUPLICATE_SAME_ACCESS));
	CHECK(send(dup, "x", 1, 0) == 1 && recv_all(b, (char[1]){0}, 1));
	CHECK(WSASend(a, &w, 1, NULL, 0, &ov, NULL) == -1 && WSAGetLastError() == WSA_IO_PENDING, "%d", WSAGetLastError());
	ret = WSASend(dup, &w2, 1, NULL, 0, &ov2, NULL);
	CHECK(ret == -1 && WSAGetLastError() == WSA_IO_PENDING, "%d", WSAGetLastError());
	WriteFile(in, "s child\n", 8, &n, NULL);
	Sleep(300);
	WriteFile(in, "x\n", 2, &n, NULL);
	CHECK(!shutdown(a, SD_SEND));
	ret = drain(b, BIG, "tailchild");
	CHECK(ret == BIG + 9, "%d", ret);
	CHECK(WaitForSingleObject(child, 5000) == WAIT_OBJECT_0);
	CHECK(ReadFile(out, big, 3, &n, NULL) && n == 3 && !memcmp(big, "5 0", 3));
	CHECK(WaitForSingleObject(ov.hEvent, 0) == WAIT_OBJECT_0 && ov.InternalHigh == BIG && !ov.Internal);
	CHECK(WaitForSingleObject(ov2.hEvent, 0) == WAIT_OBJECT_0 && ov2.InternalHigh == 4 && !ov2.Internal);
	closesocket(dup);
	closesocket(a);
	closesocket(b);
	CloseHandle(child);
	CloseHandle(in);
	CloseHandle(out);

	/* nonblocking: Windows takes everything, and what follows comes later; so does the end */
	fill(big, BIG, 0);
	tcp_pair(&a, &b);
	set_nonblocking(a, 1);
	ret = send(a, big, BIG, 0);
	CHECK(ret == BIG, "%d", ret);
	memset(big, 0, BIG);
	ret = send(a, "tail", 4, 0);
	CHECK(ret == 4 || (ret == -1 && WSAGetLastError() == WSAEWOULDBLOCK), "%d", ret);
	CHECK(!shutdown(a, SD_SEND));
	CHECK(send(a, "x", 1, 0) == -1 && WSAGetLastError() == WSAESHUTDOWN, "%d", WSAGetLastError());
	n = drain(b, BIG, "tail");
	CHECK(n == (DWORD)(BIG + (ret > 0 ? 4 : 0)), "%lu", n);
	CHECK(send(b, "back", 4, 0) == 4);
	CHECK(readable(a, 5000) && recv(a, big, 10, 0) == 4);
	closesocket(a);
	closesocket(b);

	/* blocking: it returns when everything has been taken */
	fill(big, BIG, 0);
	tcp_pair(&a, &b);
	child = run_child("sendbig", a, &in, &out);
	closesocket(a);
	ret = drain(b, BIG, "end");
	CHECK(ret == BIG + 3, "%d", ret);
	closesocket(b);
	WaitForSingleObject(child, 5000);
	GetExitCodeProcess(child, &n);
	CHECK(!n, "%lu", n);
	CloseHandle(child);
	CloseHandle(in);
	CloseHandle(out);

	/* a file, then a small one */
	{
		char dir[MAX_PATH], name[MAX_PATH];
		HANDLE f;

		GetTempPathA(sizeof(dir), dir);
		GetTempFileNameA(dir, "skt", 0, name);
		f = CreateFileA(name, GENERIC_READ | GENERIC_WRITE | DELETE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
		fill(big, BIG / 4, 0);
		CHECK(WriteFile(f, big, BIG / 4, &n, NULL) && n == BIG / 4);
		SetFilePointer(f, 0, NULL, FILE_BEGIN);
		tcp_pair(&a, &b);
		ResetEvent(ov.hEvent);
		ret = TransmitFile(a, f, 0, 0, &ov, NULL, 0);
		CHECK(ret || WSAGetLastError() == ERROR_IO_PENDING, "%d", WSAGetLastError());
		w2.buf = (char *)"tail";
		ret = WSASend(a, &w2, 1, NULL, 0, &ov2, NULL);
		CHECK(!ret || WSAGetLastError() == WSA_IO_PENDING, "%d", WSAGetLastError());
		{
			char *p = malloc(BIG / 4 + 4);

			CHECK(recv_all(b, p, BIG / 4 + 4));
			CHECK(!memcmp(p, big, BIG / 4) && !memcmp(p + BIG / 4, "tail", 4));
			free(p);
		}
		CHECK(WSAGetOverlappedResult(a, &ov, &n, TRUE, &fl) && n == BIG / 4, "%lu", n);
		CHECK(WSAGetOverlappedResult(a, &ov2, &n, TRUE, &fl) && n == 4, "%lu", n);
		closesocket(a);
		closesocket(b);
		CloseHandle(f);
	}
	CloseHandle(ov.hEvent);
	CloseHandle(ov2.hEvent);
	free(big);
}

static int child_sendbig(SOCKET s)
{
	char *big = malloc(BIG);

	fill(big, BIG, 0);
	if (send(s, big, BIG, 0) != BIG)
		return 1;
	if (send(s, "end", 3, 0) != 3)
		return 2;
	return 0;
}

static long next_events(SOCKET s, HANDLE event, int ms)
{
	WSANETWORKEVENTS ev = {0};

	WaitForSingleObject(event, ms);
	CHECK(!WSAEnumNetworkEvents(s, event, &ev));
	return ev.lNetworkEvents;
}

/* FD_READ and FD_WRITE come again only after a call that allows it */
static void test_events(void)
{
	HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL);
	char buf[100], *big = calloc(1, 65536);
	long ev;
	SOCKET a, b;
	int i, n;

	tcp_pair(&a, &b);
	/* something has come and gone before */
	send(a, "12", 2, 0);
	CHECK(recv(b, buf, 1, 0) == 1);
	CHECK(!WSAEventSelect(b, event, FD_READ | FD_WRITE | FD_CLOSE));
	ev = next_events(b, event, 1000);
	CHECK(ev == (FD_READ | FD_WRITE), "%lx", ev);
	ev = next_events(b, event, 50);
	CHECK(!ev, "%lx", ev);
	/* more data, but the program hasn't read yet */
	send(a, "3", 1, 0);
	ev = next_events(b, event, 100);
	CHECK(!ev, "%lx", ev);
	CHECK(recv(b, buf, 1, 0) == 1 && buf[0] == '2');
	ev = next_events(b, event, 1000);
	CHECK(ev == FD_READ, "%lx", ev);
	CHECK(recv(b, buf, 1, MSG_PEEK) == 1 && buf[0] == '3');
	ev = next_events(b, event, 1000);
	CHECK(ev == FD_READ, "%lx", ev);
	CHECK(recv(b, buf, 100, 0) == 1 && buf[0] == '3');
	ev = next_events(b, event, 50);
	CHECK(!ev, "%lx", ev);
	CHECK(recv(b, buf, 100, 0) == -1 && WSAGetLastError() == WSAEWOULDBLOCK);
	for (i = 0; i < 20; i++) {
		send(a, "x", 1, 0);
		ev = next_events(b, event, 1000);
		CHECK(ev == FD_READ, "%d: %lx", i, ev);
		if (i % 3 == 0) {	/* until there is nothing any more, or only what is there */
			while ((n = recv(b, buf, 100, 0)) > 0)
				;
			CHECK(WSAGetLastError() == WSAEWOULDBLOCK);
		} else {
			CHECK(recv(b, buf, 100, 0) == 1);
		}
	}
	/* it is sent, so there is nothing to tell */
	for (i = 0; i < 5; i++)
		CHECK(send(b, "y", 1, 0) == 1);
	ev = next_events(b, event, 50);
	CHECK(!ev, "%lx", ev);
	for (i = 0; i < 4000 && send(b, big, 65536, 0) > 0; i++)
		;
	CHECK(WSAGetLastError() == WSAEWOULDBLOCK, "%d %d", i, WSAGetLastError());
	ev = next_events(b, event, 50);
	CHECK(!ev, "%lx", ev);
	set_nonblocking(a, 1);
	while (readable(a, 200))
		while (recv(a, big, 65536, 0) > 0)
			;
	ev = next_events(b, event, 1000);
	CHECK(ev == FD_WRITE, "%lx", ev);
	CHECK(send(b, "y", 1, 0) == 1);
	ev = next_events(b, event, 50);
	CHECK(!ev, "%lx", ev);
	/* a pending receive takes the data, then it's like before */
	{
		OVERLAPPED ov = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
		WSABUF w = { 1, buf };
		DWORD fl = 0;

		CHECK(WSARecv(b, &w, 1, NULL, &fl, &ov, NULL) == -1 && WSAGetLastError() == WSA_IO_PENDING);
		send(a, "zz", 2, 0);
		CHECK(WaitForSingleObject(ov.hEvent, 1000) == WAIT_OBJECT_0);
		ev = next_events(b, event, 1000);
		CHECK(ev == FD_READ, "%lx", ev);
		CHECK(recv(b, buf, 100, 0) == 1);
		CloseHandle(ov.hEvent);
	}
	while (recv(a, big, 65536, 0) > 0)
		;
	closesocket(a);
	ev = next_events(b, event, 1000);
	CHECK(ev == FD_CLOSE, "%lx", ev);
	CHECK(!recv(b, buf, 100, 0), "%d", WSAGetLastError());
	closesocket(b);
	CloseHandle(event);
	free(big);
}

static LONG called;
static DWORD called_error, called_bytes;
static OVERLAPPED *called_ov;

static void CALLBACK routine(DWORD error, DWORD bytes, OVERLAPPED *ov, DWORD flags)
{
	called++;
	called_error = error;
	called_bytes = bytes;
	called_ov = ov;
}

static void test_completions(void)
{
	HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL), port;
	OVERLAPPED ov = {0}, ovs[40], *pov;
	WSABUF w, w1;
	char buf[100] = "0123456789", got[100];
	ULONG_PTR key;
	DWORD n, fl;
	SOCKET a, b;
	int i, round;

	tcp_pair(&a, &b);
	w.buf = buf;
	w.len = 10;
	w1.buf = got;
	w1.len = 10;

	/* the socket is signaled only if there is no event */
	ov.hEvent = event;
	ov.Internal = ov.InternalHigh = 0x1234;
	CHECK(!WSASend(a, &w, 1, &n, 0, &ov, NULL) && n == 10);
	CHECK(!ov.Internal && ov.InternalHigh == 10);
	CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
	CHECK(WaitForSingleObject((HANDLE)a, 0) == WAIT_TIMEOUT);
	fl = 0;
	CHECK(!WSARecv(b, &w1, 1, &n, &fl, &ov, NULL) && n == 10 && !memcmp(got, buf, 10));
	CHECK(WaitForSingleObject((HANDLE)b, 0) == WAIT_TIMEOUT);
	ov.hEvent = NULL;
	for (round = 0; round < 3; round++) {
		CHECK(!WSASend(a, &w, 1, &n, 0, &ov, NULL));
		CHECK(WaitForSingleObject((HANDLE)a, 0) == WAIT_OBJECT_0, "%d", round);
		CHECK(!WSARecv(b, &w1, 1, &n, &fl, &ov, NULL));
		CHECK(WaitForSingleObject((HANDLE)b, 0) == WAIT_OBJECT_0, "%d", round);
		CHECK(WSARecv(b, &w1, 1, NULL, &fl, &ov, NULL) == -1 && WSAGetLastError() == WSA_IO_PENDING);
		CHECK(ov.Internal == STATUS_PENDING);
		CHECK(WaitForSingleObject((HANDLE)b, 0) == WAIT_TIMEOUT, "%d", round);
		CHECK(send(a, "a", 1, 0) == 1);
		CHECK(WaitForSingleObject((HANDLE)a, 0) == WAIT_TIMEOUT, "%d", round);
		CHECK(GetOverlappedResult((HANDLE)b, &ov, &n, TRUE) && n == 1);
		CHECK(WaitForSingleObject((HANDLE)b, 0) == WAIT_OBJECT_0, "%d", round);
	}

	/* routines are called when the thread lets them */
	CHECK(!WSASend(a, &w, 1, &n, 0, &ov, routine));
	CHECK(!called);
	CHECK(SleepEx(0, TRUE) == WAIT_IO_COMPLETION && called == 1);
	CHECK(!called_error && called_bytes == 10 && called_ov == &ov);
	CHECK(!WSARecv(b, &w1, 1, &n, &fl, &ov, routine));
	CHECK(called == 1);
	CHECK(SleepEx(0, TRUE) == WAIT_IO_COMPLETION && called == 2 && called_bytes == 10);

	/* packets come in the order of the calls, also if some had to wait */
	port = CreateIoCompletionPort((HANDLE)a, NULL, 77, 0);
	CHECK(port && CreateIoCompletionPort((HANDLE)b, port, 88, 0) == port);
	memset(ovs, 0, sizeof(ovs));
	for (i = 0; i < 40; i++) {
		w.len = i + 1;
		CHECK(!WSASend(a, &w, 1, NULL, 0, &ovs[i], NULL));
	}
	for (i = 0; i < 40; i++) {
		CHECK(GetQueuedCompletionStatus(port, &n, &key, &pov, 1000));
		CHECK(key == 77 && pov == &ovs[i] && n == (DWORD)i + 1 && pov->InternalHigh == n && !pov->Internal, "%d", i);
	}
	CHECK(!GetQueuedCompletionStatus(port, &n, &key, &pov, 0) && GetLastError() == WAIT_TIMEOUT);
	CHECK(recv_all(b, malloc(1000), 40 * 41 / 2));
	memset(ovs, 0, sizeof(ovs));
	w1.len = 1;
	for (i = 0; i < 20; i++)
		CHECK(WSARecv(b, &w1, 1, NULL, &fl, &ovs[i], NULL) == -1 && WSAGetLastError() == WSA_IO_PENDING);
	CHECK(send(a, buf, 40, 0) == 40);
	CHECK(GetQueuedCompletionStatus(port, &n, &key, &pov, 1000) && pov == &ovs[0]);
	Sleep(100);
	for (i = 20; i < 40; i++)
		CHECK(!WSARecv(b, &w1, 1, NULL, &fl, &ovs[i], NULL), "%d", WSAGetLastError());
	for (i = 1; i < 40; i++)
		CHECK(GetQueuedCompletionStatus(port, &n, &key, &pov, 1000) && pov == &ovs[i] && key == 88 && n == 1, "%d", i);
	CHECK(!GetQueuedCompletionStatus(port, &n, &key, &pov, 0) && GetLastError() == WAIT_TIMEOUT);

	/* a call without OVERLAPPED is nobody's business */
	CHECK(send(a, buf, 5, 0) == 5 && recv(b, got, 5, 0) == 5);
	CHECK(!GetQueuedCompletionStatus(port, &n, &key, &pov, 50) && GetLastError() == WAIT_TIMEOUT);
	/* no packet, but the event */
	ResetEvent(event);
	memset(&ov, 0, sizeof(ov));
	ov.hEvent = (HANDLE)((ULONG_PTR)event | 1);
	w.len = 10;
	CHECK(!WSASend(a, &w, 1, &n, 0, &ov, NULL));
	CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
	w1.len = 10;
	CHECK(!WSARecv(b, &w1, 1, &n, &fl, &ov, NULL) && n == 10);
	CHECK(!GetQueuedCompletionStatus(port, &n, &key, &pov, 50) && GetLastError() == WAIT_TIMEOUT);
	/* both */
	ResetEvent(event);
	ov.hEvent = event;
	CHECK(!WSASend(a, &w, 1, &n, 0, &ov, NULL));
	CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
	CHECK(GetQueuedCompletionStatus(port, &n, &key, &pov, 1000) && pov == &ov && n == 10 && key == 77);
	/* routines and ports don't go together */
	CHECK(WSASend(a, &w, 1, &n, 0, &ov, routine) == -1 && WSAGetLastError() == WSAEINVAL, "%d", WSAGetLastError());
	CHECK(SleepEx(0, TRUE) == 0 && called == 2);
	CHECK(!GetQueuedCompletionStatus(port, &n, &key, &pov, 0) && GetLastError() == WAIT_TIMEOUT);
	CHECK(recv_all(b, got, 10));

	/* no packet for what succeeds at once */
	CHECK(SetFileCompletionNotificationModes((HANDLE)b, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS));
	ov.hEvent = NULL;
	CHECK(send(a, buf, 10, 0) == 10);
	CHECK(!WSARecv(b, &w1, 1, &n, &fl, &ov, NULL) && n == 10);
	CHECK(!GetQueuedCompletionStatus(port, &n, &key, &pov, 50) && GetLastError() == WAIT_TIMEOUT);
	CHECK(WaitForSingleObject((HANDLE)b, 0) == WAIT_OBJECT_0);
	CHECK(WSARecv(b, &w1, 1, &n, &fl, &ov, NULL) == -1 && WSAGetLastError() == WSA_IO_PENDING);
	CHECK(send(a, buf, 10, 0) == 10);
	CHECK(GetQueuedCompletionStatus(port, &n, &key, &pov, 1000) && pov == &ov && n == 10 && key == 88);
	CHECK(SetFileCompletionNotificationModes((HANDLE)b, FILE_SKIP_SET_EVENT_ON_HANDLE));
	CHECK(WaitForSingleObject((HANDLE)b, 0) == WAIT_TIMEOUT);
	CHECK(send(a, buf, 10, 0) == 10);
	CHECK(!WSARecv(b, &w1, 1, &n, &fl, &ov, NULL) && n == 10);
	CHECK(WaitForSingleObject((HANDLE)b, 0) == WAIT_TIMEOUT);

	/* the handle of the port is closed and another one is open */
	{
		HANDLE dup, other;

		CHECK(DuplicateHandle(GetCurrentProcess(), port, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS));
		CloseHandle(port);
		other = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);	/* most likely with the same handle */
		for (i = 0; i < 3; i++) {
			CHECK(!WSASend(a, &w, 1, &n, 0, &ov, NULL));
			CHECK(GetQueuedCompletionStatus(dup, &n, &key, &pov, 1000) && pov == &ov && key == 77, "%d", i);
			CHECK(!GetQueuedCompletionStatus(other, &n, &key, &pov, 0) && GetLastError() == WAIT_TIMEOUT);
		}
		CloseHandle(dup);
		CloseHandle(other);
		CHECK(!WSASend(a, &w, 1, &n, 0, &ov, NULL));	/* for nobody */
	}
	closesocket(a);
	closesocket(b);
	CloseHandle(event);
}

static void test_errors(void)
{
	struct sockaddr_in ua, ub, from;
	struct linger linger = { 1, 0 };
	char buf[100], *big = calloc(1, 65536);
	OVERLAPPED ov = {0};
	WSABUF w = { 4, buf };
	SOCKET a, b;
	DWORD ms, n, fl;
	double start;
	int i, len, r;
	BOOL off = FALSE;

	/* the other end is gone: first what there still is, then the end, again and again */
	tcp_pair(&a, &b);
	send(a, "abc", 3, 0);
	closesocket(a);
	CHECK(recv(b, buf, 2, 0) == 2 && recv(b, buf, 2, 0) == 1);
	for (i = 0; i < 3; i++)
		CHECK(!recv(b, buf, 2, 0), "%d %d", i, WSAGetLastError());
	for (i = 0; i < 20 && send(b, "x", 1, 0) == 1; i++)
		Sleep(10);
	CHECK(WSAGetLastError() == WSAECONNRESET || WSAGetLastError() == WSAECONNABORTED, "%d", WSAGetLastError());
	closesocket(b);

	/* reset */
	tcp_pair(&a, &b);
	CHECK(send(b, "x", 1, 0) == 1);
	setsockopt(a, SOL_SOCKET, SO_LINGER, (void *)&linger, sizeof(linger));
	closesocket(a);
	Sleep(100);
	r = recv(b, buf, 2, 0);
	CHECK(r == -1 && WSAGetLastError() == WSAECONNRESET, "%d %d", r, WSAGetLastError());
	r = send(b, "x", 1, 0);
	CHECK(r == -1 && (WSAGetLastError() == WSAECONNRESET || WSAGetLastError() == WSAECONNABORTED), "%d %d", r, WSAGetLastError());
	closesocket(b);

	/* the program doesn't want to go on */
	tcp_pair(&a, &b);
	CHECK(send(a, "abc", 3, 0) == 3 && recv(b, buf, 1, 0) == 1);
	CHECK(!shutdown(b, SD_RECEIVE));
	CHECK(recv(b, buf, 1, 0) == -1 && WSAGetLastError() == WSAESHUTDOWN, "%d", WSAGetLastError());
	CHECK(send(b, "x", 1, 0) == 1 && recv(a, buf, 1, 0) == 1);
	CHECK(!shutdown(b, SD_SEND));
	CHECK(send(b, "x", 1, 0) == -1 && WSAGetLastError() == WSAESHUTDOWN, "%d", WSAGetLastError());
	CHECK(!recv(a, buf, 1, 0));
	closesocket(a);
	closesocket(b);

	/* limits for the time */
	tcp_pair(&a, &b);
	ms = 300;
	CHECK(!setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, (void *)&ms, sizeof(ms)));
	CHECK(!setsockopt(a, SOL_SOCKET, SO_SNDTIMEO, (void *)&ms, sizeof(ms)));
	send(a, "x", 1, 0);
	CHECK(recv(b, buf, 1, 0) == 1);
	start = seconds();
	CHECK(recv(b, buf, 1, 0) == -1 && WSAGetLastError() == WSAETIMEDOUT, "%d", WSAGetLastError());
	CHECK(seconds() - start > 0.25 && seconds() - start < 3, "%f", seconds() - start);
	send(a, "y", 1, 0);
	CHECK(recv(b, buf, 1, 0) == 1 && buf[0] == 'y');
	for (i = 0; i < 4000; i++) {
		start = seconds();
		if ((r = send(a, big, 65536, 0)) != 65536)
			break;
	}
	CHECK(r == -1 && WSAGetLastError() == WSAETIMEDOUT, "%d %d", r, WSAGetLastError());
	CHECK(seconds() - start > 0.25 && seconds() - start < 3, "%f", seconds() - start);
	closesocket(a);
	closesocket(b);

	/* datagrams */
	a = udp_socket(&ua);
	b = udp_socket(&ub);
	CHECK(sendto(a, "abcdef", 6, 0, (void *)&ub, sizeof(ub)) == 6);
	CHECK(sendto(a, "", 0, 0, (void *)&ub, sizeof(ub)) == 0);
	CHECK(sendto(a, "ghijkl", 6, 0, (void *)&ub, sizeof(ub)) == 6);
	len = sizeof(from);
	r = recvfrom(b, buf, 4, 0, (void *)&from, &len);
	CHECK(r == -1 && WSAGetLastError() == WSAEMSGSIZE && !memcmp(buf, "abcd", 4), "%d %d", r, WSAGetLastError());
	CHECK(from.sin_port == ua.sin_port && len == sizeof(from));
	CHECK(!recvfrom(b, buf, 4, 0, NULL, NULL));
	ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	fl = 0;
	r = WSARecvFrom(b, &w, 1, &n, &fl, (void *)&from, &len, &ov, NULL);
	CHECK(r == -1 && WSAGetLastError() == WSAEMSGSIZE, "%d %d", r, WSAGetLastError());
	CHECK(WaitForSingleObject(ov.hEvent, 0) == WAIT_OBJECT_0);
	CHECK(!memcmp(buf, "ghij", 4) && ov.InternalHigh == 4, "%d", (int)ov.InternalHigh);
	/* nobody there */
	closesocket(b);
	CHECK(sendto(a, "1", 1, 0, (void *)&ub, sizeof(ub)) == 1);
	CHECK(sendto(a, "2", 1, 0, (void *)&ub, sizeof(ub)) == 1, "%d", WSAGetLastError());
	CHECK(!WSAIoctl(a, SIO_UDP_CONNRESET, &off, sizeof(off), NULL, 0, &n, NULL, NULL), "%d", WSAGetLastError());
	set_nonblocking(a, 1);
	b = udp_socket(&ub);
	CHECK(sendto(b, "3", 1, 0, (void *)&ua, sizeof(ua)) == 1);
	CHECK(readable(a, 1000));
	for (i = 0; i < 3 && (r = recv(a, buf, 4, 0)) == -1; i++)
		;
	CHECK(r == 1 && buf[0] == '3', "%d %d", r, WSAGetLastError());
	/* a socket gets an address with the first datagram that it sends */
	closesocket(a);
	a = new_socket(SOCK_DGRAM);
	CHECK(sendto(a, "4", 1, 0, (void *)&ub, sizeof(ub)) == 1);
	len = sizeof(from);
	CHECK(recvfrom(b, buf, 4, 0, (void *)&from, &len) == 1 && buf[0] == '4');
	len = sizeof(ua);
	CHECK(!getsockname(a, (void *)&ua, &len) && ua.sin_port == from.sin_port);
	CHECK(!connect(a, (void *)&ub, sizeof(ub)));
	CHECK(send(a, "5", 1, 0) == 1 && recv(b, buf, 4, 0) == 1 && buf[0] == '5');
	closesocket(a);
	closesocket(b);

	/* bad memory */
	tcp_pair(&a, &b);
	send(a, "xyz", 3, 0);
	CHECK(readable(b, 1000));
	CHECK(recv(b, (void *)0x10, 3, 0) == -1 && WSAGetLastError() == WSAEFAULT, "%d", WSAGetLastError());
	CHECK(recv(b, buf, 3, 0) == 3 && !memcmp(buf, "xyz", 3));
	CHECK(send(a, (void *)0x10, 3, 0) == -1 && WSAGetLastError() == WSAEFAULT, "%d", WSAGetLastError());
	CHECK(send(a, "", 0, 0) == 0);
	CHECK(send(a, "ok", 2, 0) == 2 && recv(b, buf, 10, 0) == 2);
	closesocket(a);
	closesocket(b);
	CloseHandle(ov.hEvent);
	free(big);
}

/* the options for control messages take effect at once */
static void test_control(void)
{
	GUID guid = WSAID_WSARECVMSG;
	LPFN_WSARECVMSG recvmsg = NULL;
	struct sockaddr_in ua, ub, from;
	char buf[10], control[100];
	SOCKET a = udp_socket(&ua), b = udp_socket(&ub);
	WSABUF w = { sizeof(buf), buf };
	WSAMSG msg = {0};
	WSACMSGHDR *h;
	DWORD n, on;
	int i;

	CHECK(!WSAIoctl(b, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid), &recvmsg, sizeof(recvmsg), &n, NULL, NULL));
	for (i = 0; i < 4 && recvmsg; i++) {
		on = i & 1;
		CHECK(!setsockopt(b, IPPROTO_IP, IP_PKTINFO, (void *)&on, sizeof(on)));
		CHECK(sendto(a, "abc", 3, 0, (void *)&ub, sizeof(ub)) == 3);
		msg.name = (void *)&from;
		msg.namelen = sizeof(from);
		msg.lpBuffers = &w;
		msg.dwBufferCount = 1;
		msg.Control.buf = control;
		msg.Control.len = sizeof(control);
		msg.dwFlags = 0;
		CHECK(!recvmsg(b, &msg, &n, NULL, NULL) && n == 3 && from.sin_port == ua.sin_port, "%d", WSAGetLastError());
		h = msg.Control.len ? (WSACMSGHDR *)control : NULL;
		CHECK(!!h == (int)on, "%d %lu", i, msg.Control.len);
		if (h)
			CHECK(h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_PKTINFO);
	}
	closesocket(a);
	closesocket(b);
}

static void test_accept_connect(void)
{
	GUID guid_accept = WSAID_ACCEPTEX, guid_connect = WSAID_CONNECTEX;
	LPFN_ACCEPTEX accept_ex = NULL;
	LPFN_CONNECTEX connect_ex = NULL;
	struct sockaddr_in addr, any = loopback(0);
	OVERLAPPED ov = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) }, cov = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
	char out[200] = "", buf[20];
	SOCKET l = listener(&addr), s, c;
	DWORD n, fl;
	int i;

	CHECK(!WSAIoctl(l, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid_accept, sizeof(guid_accept), &accept_ex, sizeof(accept_ex), &n, NULL, NULL));
	CHECK(!WSAIoctl(l, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid_connect, sizeof(guid_connect), &connect_ex, sizeof(connect_ex), &n, NULL, NULL));
	for (i = 0; i < 4; i++) {
		s = new_socket(SOCK_STREAM);
		c = new_socket(SOCK_STREAM);
		CHECK(!accept_ex(l, s, out, 3, sizeof(addr) + 16, sizeof(addr) + 16, &n, &ov) && WSAGetLastError() == ERROR_IO_PENDING);
		CHECK(!bind(c, (void *)&any, sizeof(any)));
		if (i & 1) {	/* with data, which goes before everything else */
			BOOL r = connect_ex(c, (void *)&addr, sizeof(addr), "abcd", 4, &n, &cov);

			CHECK(r || WSAGetLastError() == ERROR_IO_PENDING, "%d", WSAGetLastError());
			CHECK(WSAGetOverlappedResult(c, &cov, &n, TRUE, &fl) && n == 4);
			CHECK(!setsockopt(c, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0));
			CHECK(send(c, "efg", 3, 0) == 3);
		} else {
			CHECK(!connect(c, (void *)&addr, sizeof(addr)));
			CHECK(WaitForSingleObject(ov.hEvent, 50) == WAIT_TIMEOUT);
			CHECK(send(c, "abcdefg", 7, 0) == 7);
		}
		CHECK(WSAGetOverlappedResult(l, &ov, &n, TRUE, &fl) && n >= 1 && n <= 3, "%lu", n);
		CHECK(!memcmp(out, "abc", n));
		CHECK(!setsockopt(s, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, (void *)&l, sizeof(l)));
		CHECK(recv_all(s, buf, 7 - n) && !memcmp(buf, "abcdefg" + n, 7 - n));
		CHECK(send(s, "back", 4, 0) == 4 && recv_all(c, buf, 4) && !memcmp(buf, "back", 4));
		if (i & 2) {	/* use it again */
			CHECK(!closesocket(c));
			CHECK(!recv(s, buf, 1, 0));
		} else {
			closesocket(c);
		}
		closesocket(s);
	}
	closesocket(l);
	CloseHandle(ov.hEvent);
	CloseHandle(cov.hEvent);
}

/* handles and what belongs to them are used again */
static void test_reuse(void)
{
	static SOCKET s[600];
	struct sockaddr_in addr, from;
	char buf[10];
	int i, round, len, r;
	SOCKET a, b;

	for (round = 0; round < 3; round++) {
		for (i = 0; i < 600; i += 2) {
			tcp_pair(&s[i], &s[i + 1]);
			CHECK(send(s[i], "x", 1, 0) == 1 && recv(s[i + 1], buf, 10, 0) == 1);
		}
		for (i = 0; i < 600; i++)
			closesocket(s[i]);
		/* these aren't connected, and don't have an address yet */
		for (i = 0; i < 20; i++) {
			s[i] = new_socket(i & 1 ? SOCK_STREAM : SOCK_DGRAM);
			r = send(s[i], "x", 1, 0);
			CHECK(r == -1 && (i & 1 || WSAGetLastError() == WSAENOTCONN), "%d %d %d", i, r, WSAGetLastError());
		}
		for (i = 0; i < 20; i++)
			closesocket(s[i]);
	}
	a = udp_socket(&addr);
	b = new_socket(SOCK_DGRAM);
	CHECK(sendto(b, "x", 1, 0, (void *)&addr, sizeof(addr)) == 1);
	len = sizeof(from);
	CHECK(recvfrom(a, buf, 10, 0, (void *)&from, &len) == 1);
	closesocket(a);
	closesocket(b);
}

static void child_traffic(SOCKET s)
{
	char buf[1000] = "";

	set_nonblocking(s, 1);
	printf("go\n");
	fflush(stdout);
	for (;;) {
		send(s, buf, sizeof(buf), 0);
		recv(s, buf, sizeof(buf), 0);
	}
}

/* skip what is still on the way */
static BOOL recv_until(SOCKET s, const char *end)
{
	char c, last[4] = "";

	while (strcmp(last, end)) {
		if (!recv_all(s, &c, 1))
			return FALSE;
		last[0] = last[1];
		last[1] = last[2];
		last[2] = c;
	}
	return TRUE;
}

/* a process that ends in the middle leaves nothing behind that others would wait for */
static void test_kill(void)
{
	char buf[2000] = "";
	HANDLE child, in, out;
	SOCKET a, b;
	DWORD n;
	int i;

	for (i = 0; i < 5; i++) {
		tcp_pair(&a, &b);
		child = run_child("traffic", a, &in, &out);
		CHECK(ReadFile(out, buf, 2, &n, NULL) && n == 2);
		for (n = 0; n < 200; n++) {
			CHECK(send(b, buf, 500, 0) == 500);
			CHECK(recv(b, buf, sizeof(buf), 0) > 0);
		}
		TerminateProcess(child, 1);
		CHECK(WaitForSingleObject(child, 5000) == WAIT_OBJECT_0);
		set_nonblocking(b, 1);
		while (recv(b, buf, sizeof(buf), 0) > 0)
			;
		set_nonblocking(a, 1);
		CHECK(send(b, "abc", 3, 0) == 3 && recv_until(a, "abc"));
		CHECK(send(a, "def", 3, 0) == 3 && recv_until(b, "def"));
		CHECK(send(b, "ghi", 3, 0) == 3 && readable(a, 5000) && recv(a, buf, 10, 0) == 3 && !memcmp(buf, "ghi", 3));
		closesocket(a);
		closesocket(b);
		CloseHandle(child);
		CloseHandle(in);
		CloseHandle(out);
	}
}

static DWORD WINAPI echo_thread(void *arg)
{
	SOCKET s = (SOCKET)arg;
	char buf[4096];
	int n;

	while ((n = recv(s, buf, sizeof(buf), 0)) > 0)
		if (send(s, buf, n, 0) != n)
			return 1;
	return n ? 2 : 0;
}

static DWORD WINAPI ask_thread(void *arg)
{
	SOCKET s = (SOCKET)arg;
	char buf[4096], back[4096];
	int i, len;

	for (i = 0; i < 1000; i++) {
		len = 1 + i * 37 % 4096;
		fill(buf, len, i);
		if (send(s, buf, len, 0) != len || !recv_all(s, back, len) || memcmp(buf, back, len))
			return 1;
	}
	return shutdown(s, SD_SEND) ? 2 : 0;
}

static void test_threads(void)
{
	HANDLE t[16];
	SOCKET s[16];
	DWORD code;
	double start;
	int i;

	for (i = 0; i < 16; i += 2)
		tcp_pair(&s[i], &s[i + 1]);
	start = seconds();
	for (i = 0; i < 16; i++)
		t[i] = CreateThread(NULL, 0, i & 1 ? echo_thread : ask_thread, (void *)s[i], 0, NULL);
	CHECK(WaitForMultipleObjects(16, t, TRUE, 120000) == WAIT_OBJECT_0);
	printf("     8 x 1000 questions and answers in %.2f s\n", seconds() - start);
	for (i = 0; i < 16; i++) {
		GetExitCodeThread(t[i], &code);
		CHECK(!code, "%d: %lu", i, code);
		CloseHandle(t[i]);
		closesocket(s[i]);
	}
}

/* Two threads are told about data and take it.  Each datagram arrives once, and nobody waits for one
 * that nobody has told about. */
static void test_event_threads(void)
{
	HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
	struct sockaddr_in ua, ub;
	SOCKET a = udp_socket(&ua), b = udp_socket(&ub);
	WSANETWORKEVENTS ev;
	int i, got = 0, value, last = -1, bad = 0, idle = 0;

	CHECK(!WSAEventSelect(b, event, FD_READ));
	for (i = 0; i < 2000; i++) {
		CHECK(sendto(a, (void *)&i, 4, 0, (void *)&ub, sizeof(ub)) == 4);
		if (i % 7)
			continue;
		while (got <= i) {
			if (WaitForSingleObject(event, 5000) != WAIT_OBJECT_0) {
				idle++;
				break;
			}
			WSAEnumNetworkEvents(b, NULL, &ev);
			while (recv(b, (void *)&value, 4, 0) == 4) {
				bad += value != last + 1;
				last = value;
				got++;
			}
		}
		if (idle)
			break;
	}
	CHECK(!bad && !idle, "%d %d", bad, idle);
	closesocket(a);
	closesocket(b);
	CloseHandle(event);
}

struct half_close {
	SOCKET s;
	char *data;
	int size, ret;
};

static DWORD WINAPI blocking_send(void *arg)
{
	struct half_close *h = arg;

	h->ret = send(h->s, h->data, h->size, 0);
	return 0;
}

/* who has nothing more to say can still listen */
static void test_half_close(void)
{
	const int size = 16 * 1024 * 1024;
	DWORD timeout = 5000;
	char *data = malloc(size), *buffer = malloc(65536);
	int i, j, ret, received, errors;
	struct half_close h;
	OVERLAPPED ov, read_ov;
	DWORD done, flags;
	WSABUF buf;
	SOCKET a, b;
	HANDLE thread;
	char c;

	for (i = 0; i < size; i++)
		data[i] = i * 7 + (i >> 8);
	for (i = 0; i < 3; i++) {
		tcp_pair(&a, &b);
		CHECK(!setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, (void *)&timeout, sizeof(timeout)));
		/* something has to wait for the end */
		memset(&read_ov, 0, sizeof(read_ov));
		read_ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		buf.buf = &c;
		buf.len = 1;
		flags = 0;
		CHECK(WSARecv(a, &buf, 1, NULL, &flags, &read_ov, NULL) == SOCKET_ERROR && WSAGetLastError() == WSA_IO_PENDING);

		thread = NULL;
		memset(&ov, 0, sizeof(ov));
		ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		if (i) {
			buf.buf = data;
			buf.len = size;
			ret = WSASend(a, &buf, 1, NULL, 0, &ov, NULL);
			CHECK(!ret || WSAGetLastError() == WSA_IO_PENDING);
		} else {
			h = (struct half_close){ a, data, size };
			thread = CreateThread(NULL, 0, blocking_send, &h, 0, NULL);
			Sleep(200);
		}
		if (i == 2) {
			/* this is not an end that anybody likes */
			closesocket(b);
			CHECK(!WaitForSingleObject(ov.hEvent, 5000));
			CHECK(!WSAGetOverlappedResult(a, &ov, &done, FALSE, &flags));
		} else {
			CHECK(!shutdown(b, SD_SEND));
			CHECK(!WaitForSingleObject(read_ov.hEvent, 5000));
			CHECK(WSAGetOverlappedResult(a, &read_ov, &done, FALSE, &flags) && !done, "%lu", done);
			if (thread)
				CHECK(WaitForSingleObject(thread, 300) == WAIT_TIMEOUT);
			else
				CHECK(WaitForSingleObject(ov.hEvent, 300) == WAIT_TIMEOUT);
			received = errors = 0;
			while (received < size && (ret = recv(b, buffer, 65536, 0)) > 0) {
				for (j = 0; j < ret; j++)
					errors += buffer[j] != data[received + j];
				received += ret;
			}
			CHECK(received == size && !errors, "%d %d", received, errors);
			if (thread) {
				CHECK(!WaitForSingleObject(thread, 5000));
				CHECK(h.ret == size, "%d", h.ret);
			} else {
				CHECK(!WaitForSingleObject(ov.hEvent, 5000));
				CHECK(WSAGetOverlappedResult(a, &ov, &done, FALSE, &flags) && done == size, "%lu", done);
			}
			closesocket(b);
		}
		closesocket(a);
		if (thread)
			CloseHandle(thread);
		CloseHandle(ov.hEvent);
		CloseHandle(read_ov.hEvent);
	}
	free(data);
	free(buffer);
}

int main(int argc, char **argv)
{
	WSADATA data;

	WSAStartup(MAKEWORD(2, 2), &data);
	GetModuleFileNameA(NULL, self, sizeof(self));
	if (argc > 2) {
		SOCKET s = (SOCKET)_strtoui64(argv[2], NULL, 10);

		if (!strcmp(argv[1], "commands"))
			return child_commands(s);
		if (!strcmp(argv[1], "sendbig"))
			return child_sendbig(s);
		if (!strcmp(argv[1], "traffic"))
			child_traffic(s);
		return 99;
	}
	RUN(test_requests);
	RUN(test_recv_order);
	RUN(test_send_order);
	RUN(test_events);
	RUN(test_completions);
	RUN(test_errors);
	RUN(test_half_close);
	RUN(test_control);
	RUN(test_accept_connect);
	RUN(test_reuse);
	RUN(test_kill);
	RUN(test_threads);
	RUN(test_event_threads);
	return finish("sockets");
}
