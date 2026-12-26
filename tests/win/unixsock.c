// SPDX-License-Identifier: LGPL-2.1-or-later
/* Unix sockets (AF_UNIX) of Windows 10 1803 and later.
 *
 *   unixsock              all tests
 *   unixsock echo PATH    answer one connection, for programs on the other side
 *   unixsock send PATH    connect, send a line and print the answer
 */
#include <winsock2.h>
#include <mswsock.h>
#include <stddef.h>
#include "wintest.h"

typedef struct { ADDRESS_FAMILY sun_family; char sun_path[108]; } UNIX_ADDR;
#define UNIX_GETPEERPID _WSAIOR(IOC_VENDOR, 256)
#ifndef IO_REPARSE_TAG_AF_UNIX
#define IO_REPARSE_TAG_AF_UNIX 0x80000023
#endif

static const char *name = "lsw-test.sock";

static UNIX_ADDR address(const char *path)
{
	UNIX_ADDR addr = {AF_UNIX};

	lstrcpynA(addr.sun_path, path, sizeof(addr.sun_path));
	return addr;
}

static SOCKET listen_on(const char *path)
{
	SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
	UNIX_ADDR addr = address(path);
	int ret;

	DeleteFileA(path);
	ret = bind(s, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(!ret, "%s: %d", path, WSAGetLastError());
	ret = listen(s, 5);
	CHECK(!ret, "%s: %d", path, WSAGetLastError());
	return s;
}

static SOCKET connect_to(const char *path)
{
	SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
	UNIX_ADDR addr = address(path);
	int ret = connect(s, (struct sockaddr *)&addr, sizeof(addr));

	CHECK(!ret, "%s: %d", path, WSAGetLastError());
	return s;
}

static void make_pair(SOCKET *client, SOCKET *server)
{
	SOCKET listener = listen_on(name);

	*client = connect_to(name);
	*server = accept(listener, NULL, NULL);
	CHECK(*server != INVALID_SOCKET, "%d", WSAGetLastError());
	closesocket(listener);
	CHECK(DeleteFileA(name), "%lu", GetLastError());
}

static void test_errors(void)
{
	WSAPROTOCOL_INFOW info[32];
	DWORD size = sizeof(info);
	char dir[MAX_PATH];
	UNIX_ADDR addr;
	BOOL found = FALSE;
	SOCKET s, s2;
	HANDLE file;
	int ret;

	ret = WSAEnumProtocolsW(NULL, info, &size);
	CHECK(ret > 0, "%d", WSAGetLastError());
	for (int i = 0; i < ret; i++) {
		if (info[i].iAddressFamily != AF_UNIX)
			continue;
		CHECK(info[i].iSocketType == SOCK_STREAM && !info[i].iProtocol && info[i].iMaxSockAddr == sizeof(addr) &&
		      !lstrcmpW(info[i].szProtocol, L"AF_UNIX"), "wrong protocol %ls", info[i].szProtocol);
		found = TRUE;
	}
	CHECK(found, "AF_UNIX isn't in the list of protocols");

	s = socket(AF_UNIX, SOCK_DGRAM, 0);
	CHECK(s == INVALID_SOCKET, "datagram socket was created");

	/* names that nobody listens on */
	s = socket(AF_UNIX, SOCK_STREAM, 0);
	DeleteFileA(name);
	addr = address(name);
	ret = connect(s, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(ret == -1 && WSAGetLastError() == WSAECONNREFUSED, "%d, %d", ret, WSAGetLastError());
	file = CreateFileA(name, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
	CHECK(file != INVALID_HANDLE_VALUE, "%lu", GetLastError());
	CloseHandle(file);
	ret = connect(s, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(ret == -1 && WSAGetLastError() == WSAECONNREFUSED, "%d, %d", ret, WSAGetLastError());
	ret = bind(s, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(ret == -1 && WSAGetLastError() == WSAEADDRINUSE, "%d, %d", ret, WSAGetLastError());
	DeleteFileA(name);

	GetTempPathA(sizeof(dir), dir);
	lstrcatA(dir, "lsw-missing\\x.sock");
	addr = address(dir);
	ret = bind(s, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(ret == -1 && WSAGetLastError() == WSAENETDOWN, "%d, %d", ret, WSAGetLastError());

	/* the same socket works after all that; after the listener is gone, its file is still there */
	s2 = listen_on(name);
	addr = address(name);
	ret = connect(s, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(!ret, "%d", WSAGetLastError());
	ret = connect(s, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(ret == -1 && WSAGetLastError() == WSAEISCONN, "%d, %d", ret, WSAGetLastError());
	closesocket(s);
	closesocket(s2);
	s = socket(AF_UNIX, SOCK_STREAM, 0);
	ret = connect(s, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(ret == -1 && WSAGetLastError() == WSAECONNREFUSED, "%d, %d", ret, WSAGetLastError());
	closesocket(s);
	CHECK(DeleteFileA(name), "%lu", GetLastError());
}

static void test_files(void)
{
	char dir[MAX_PATH], path[MAX_PATH], full[MAX_PATH], old[MAX_PATH], buffer[64];
	BY_HANDLE_FILE_INFORMATION info;
	WIN32_FILE_ATTRIBUTE_DATA data;
	WIN32_FIND_DATAA find;
	SOCKET s, s2, s3;
	UNIX_ADDR addr;
	HANDLE file;
	int len, ret;

	s = listen_on(name);
	file = FindFirstFileA("lsw-test.*", &find);
	CHECK(file != INVALID_HANDLE_VALUE, "%lu", GetLastError());
	CHECK(!lstrcmpA(find.cFileName, name) && (find.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
	      find.dwReserved0 == IO_REPARSE_TAG_AF_UNIX, "%s, attributes %lx, tag %lx", find.cFileName,
	      find.dwFileAttributes, find.dwReserved0);
	FindClose(file);
	CHECK(GetFileAttributesExA(name, GetFileExInfoStandard, &data) &&
	      data.dwFileAttributes == (FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_REPARSE_POINT) && !data.nFileSizeLow,
	      "error %lu, attributes %lx, size %lu", GetLastError(), data.dwFileAttributes, data.nFileSizeLow);

	file = CreateFileA(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_CANT_ACCESS_FILE, "%lu", GetLastError());
	file = CreateFileA(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
			   FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	CHECK(file != INVALID_HANDLE_VALUE, "%lu", GetLastError());
	CHECK(GetFileInformationByHandle(file, &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT),
	      "error %lu, attributes %lx", GetLastError(), info.dwFileAttributes);
	CloseHandle(file);

	/* the socket moves with its file */
	DeleteFileA("lsw-moved.sock");
	CHECK(MoveFileA(name, "lsw-moved.sock"), "%lu", GetLastError());
	s2 = connect_to("lsw-moved.sock");
	s3 = accept(s, NULL, NULL);
	CHECK(s3 != INVALID_SOCKET, "%d", WSAGetLastError());
	closesocket(s2);
	closesocket(s3);
	closesocket(s);
	CHECK(DeleteFileA("lsw-moved.sock"), "%lu", GetLastError());

	/* The full name may be longer than an address, if the program uses a relative one. */
	GetCurrentDirectoryA(sizeof(old), old);
	GetTempPathA(sizeof(dir), dir);
	lstrcatA(dir, "lsw-a-directory-with-a-name-that-is-longer-than-what-fits-into-the-address-of-a-socket-"
		 "together-with-the-rest");
	CreateDirectoryA(dir, NULL);
	CHECK(SetCurrentDirectoryA(dir), "%lu", GetLastError());
	s = listen_on(name);
	SetCurrentDirectoryA(old);
	wsprintfA(full, "%s\\%s", dir, name);
	CHECK(GetFileAttributesA(full) != INVALID_FILE_ATTRIBUTES, "%lu", GetLastError());
	SetCurrentDirectoryA(dir);
	s2 = connect_to(name);
	len = sizeof(addr);
	s3 = accept(s, (struct sockaddr *)&addr, &len);
	CHECK(s3 != INVALID_SOCKET && addr.sun_family == AF_UNIX && !addr.sun_path[0], "%d", WSAGetLastError());
	ret = send(s2, "hello", 5, 0);
	CHECK(ret == 5, "%d, %d", ret, WSAGetLastError());
	ret = recv(s3, buffer, sizeof(buffer), 0);
	CHECK(ret == 5 && !memcmp(buffer, "hello", 5), "%d, %d", ret, WSAGetLastError());
	closesocket(s2);
	closesocket(s3);
	closesocket(s);
	CHECK(DeleteFileA(name), "%lu", GetLastError());
	SetCurrentDirectoryA(old);
	CHECK(RemoveDirectoryA(dir), "%lu", GetLastError());

	/* names are UTF-8 */
	GetTempPathA(sizeof(path), path);
	lstrcatA(path, "lsw-\xc3\xa4\xe6\x97\xa5.sock");
	s = socket(AF_UNIX, SOCK_STREAM, 0);
	addr = address(path);
	ret = bind(s, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(!ret, "%d", WSAGetLastError());
	closesocket(s);
	{
		WCHAR pathW[MAX_PATH];

		GetTempPathW(MAX_PATH, pathW);
		lstrcatW(pathW, L"lsw-\u00e4\u65e5.sock");
		CHECK(DeleteFileW(pathW), "%lu", GetLastError());
	}
}

/* a client that has a name */
static void test_names(void)
{
	SOCKET listener = listen_on(name), client = socket(AF_UNIX, SOCK_STREAM, 0), server;
	UNIX_ADDR addr = address("lsw-client.sock"), ret_addr;
	int len, ret;

	DeleteFileA("lsw-client.sock");
	ret = bind(client, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(!ret, "%d", WSAGetLastError());
	addr = address(name);
	ret = connect(client, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(!ret, "%d", WSAGetLastError());
	len = sizeof(ret_addr);
	server = accept(listener, (struct sockaddr *)&ret_addr, &len);
	CHECK(server != INVALID_SOCKET, "%d", WSAGetLastError());
	CHECK(ret_addr.sun_family == AF_UNIX && !lstrcmpA(ret_addr.sun_path, "lsw-client.sock") &&
	      len == (int)offsetof(UNIX_ADDR, sun_path) + 16, "%s, length %d", ret_addr.sun_path, len);
	closesocket(client);
	closesocket(server);
	closesocket(listener);
	DeleteFileA(name);
	DeleteFileA("lsw-client.sock");
}

static DWORD WINAPI delayed_send(void *arg)
{
	Sleep(200);
	send((SOCKET)arg, "late", 4, 0);
	return 0;
}

/* data that is sent before the other side closes arrives */
static void test_close(void)
{
	static char out[300000], in[300000];
	SOCKET client, server;
	WSAPOLLFD fd;
	fd_set set;
	struct timeval tv = {5, 0};
	int ret, total;
	HANDLE thread;
	u_long one = 1;

	for (unsigned int i = 0; i < sizeof(out); i++)
		out[i] = i * 7;

	for (int mode = 0; mode < 4; mode++) {
		make_pair(&client, &server);
		if (mode & 1)
			ioctlsocket(client, FIONBIO, &one);
		ret = send(server, out, 60000, 0);
		CHECK(ret == 60000, "mode %d: %d, %d", mode, ret, WSAGetLastError());
		if (mode & 2)
			closesocket(server);
		else
			shutdown(server, SD_SEND);

		for (total = 0;;) {
			fd.fd = client;
			fd.events = POLLIN;
			fd.revents = 0;
			ret = WSAPoll(&fd, 1, 5000);
			CHECK(ret == 1 && (fd.revents & (POLLIN | POLLHUP)) && !(fd.revents & POLLERR),
			      "mode %d: %d, events %x at %d", mode, ret, fd.revents, total);
			FD_ZERO(&set);
			FD_SET(client, &set);
			ret = select(0, &set, NULL, NULL, &tv);
			CHECK(ret == 1, "mode %d: %d, %d", mode, ret, WSAGetLastError());
			ret = recv(client, in + total, 7000, 0);
			if (ret <= 0)
				break;
			total += ret;
		}
		CHECK(!ret && total == 60000 && !memcmp(in, out, total), "mode %d: %d, %d, error %d", mode, ret, total,
		      WSAGetLastError());
		ret = recv(client, in, 1, 0);
		CHECK(!ret, "mode %d: %d, error %d", mode, ret, WSAGetLastError());
		if (!(mode & 2)) {
			ret = send(client, out, 10, 0);
			CHECK(ret == 10, "mode %d: %d, error %d", mode, ret, WSAGetLastError());
			ret = recv(server, in, 100, 0);
			CHECK(ret == 10, "mode %d: %d, error %d", mode, ret, WSAGetLastError());
			closesocket(server);
		} else {
			ret = send(client, out, 10, 0);
			CHECK(ret == -1 && (WSAGetLastError() == WSAECONNRESET || WSAGetLastError() == WSAECONNABORTED),
			      "mode %d: %d, error %d", mode, ret, WSAGetLastError());
		}
		closesocket(client);
	}

	/* data that comes while a thread waits */
	make_pair(&client, &server);
	thread = CreateThread(NULL, 0, delayed_send, (void *)server, 0, NULL);
	ret = recv(client, in, 100, 0);
	CHECK(ret == 4 && !memcmp(in, "late", 4), "%d, error %d", ret, WSAGetLastError());
	WaitForSingleObject(thread, INFINITE);
	CloseHandle(thread);
	closesocket(server);
	closesocket(client);
}

static void test_events(void)
{
	SOCKET listener = listen_on(name), client = socket(AF_UNIX, SOCK_STREAM, 0), server;
	HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL), event2 = CreateEventW(NULL, FALSE, FALSE, NULL);
	UNIX_ADDR addr = address(name);
	WSANETWORKEVENTS events;
	char buffer[100];
	long seen = 0;
	DWORD start;
	int ret;

	ret = WSAEventSelect(listener, event, FD_ACCEPT);
	CHECK(!ret, "%d", WSAGetLastError());
	ret = WSAEventSelect(client, event2, FD_CONNECT | FD_READ | FD_WRITE | FD_CLOSE);
	CHECK(!ret, "%d", WSAGetLastError());
	CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT, "event is set");
	ret = connect(client, (struct sockaddr *)&addr, sizeof(addr));
	CHECK(!ret || WSAGetLastError() == WSAEWOULDBLOCK, "%d", WSAGetLastError());
	CHECK(!WaitForSingleObject(event, 5000), "no event");
	ret = WSAEnumNetworkEvents(listener, event, &events);
	CHECK(!ret && events.lNetworkEvents == FD_ACCEPT, "%d, %lx", ret, events.lNetworkEvents);
	server = accept(listener, NULL, NULL);
	CHECK(server != INVALID_SOCKET, "%d", WSAGetLastError());

	for (start = GetTickCount(); (seen & (FD_CONNECT | FD_WRITE)) != (FD_CONNECT | FD_WRITE) &&
	     GetTickCount() - start < 5000;) {
		WaitForSingleObject(event2, 1000);
		WSAEnumNetworkEvents(client, event2, &events);
		CHECK(!(events.lNetworkEvents & FD_CONNECT) || !events.iErrorCode[FD_CONNECT_BIT], "%d",
		      events.iErrorCode[FD_CONNECT_BIT]);
		seen |= events.lNetworkEvents;
	}
	CHECK(seen == (FD_CONNECT | FD_WRITE), "events %lx", seen);

	ret = send(server, "0123456789", 10, 0);
	CHECK(ret == 10, "%d", WSAGetLastError());
	closesocket(server);
	memset(buffer, 0, sizeof(buffer));
	for (start = GetTickCount(), seen = 0, ret = 0; !(seen & FD_CLOSE) && GetTickCount() - start < 5000;) {
		WaitForSingleObject(event2, 1000);
		WSAEnumNetworkEvents(client, event2, &events);
		seen |= events.lNetworkEvents;
		if (events.lNetworkEvents & FD_READ) {
			int len = recv(client, buffer + ret, 3, 0);
			CHECK(len > 0, "%d, %d", len, WSAGetLastError());
			ret += len;
		}
		if (events.lNetworkEvents & FD_CLOSE)
			CHECK(!events.iErrorCode[FD_CLOSE_BIT], "%d", events.iErrorCode[FD_CLOSE_BIT]);
	}
	while ((int)(start = recv(client, buffer + ret, 3, 0)) > 0)
		ret += start;
	CHECK(seen == (FD_READ | FD_CLOSE) && !start && ret == 10 && !strcmp(buffer, "0123456789"),
	      "events %lx, last %ld, got %d: %s", seen, start, ret, buffer);
	closesocket(client);
	closesocket(listener);
	DeleteFileA(name);
	CloseHandle(event);
	CloseHandle(event2);
}

static void *get_function(SOCKET s, GUID id)
{
	void *func = NULL;
	DWORD size;
	int ret = WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof(id), &func, sizeof(func), &size, NULL, NULL);

	CHECK(!ret && func, "%d", WSAGetLastError());
	return func;
}

/* what servers do: AcceptEx, ConnectEx and transfers with a completion port */
static void test_overlapped(void)
{
	SOCKET listener = listen_on(name), client = socket(AF_UNIX, SOCK_STREAM, 0), server = socket(AF_UNIX, SOCK_STREAM, 0);
	LPFN_GETACCEPTEXSOCKADDRS get_addrs = get_function(listener, (GUID)WSAID_GETACCEPTEXSOCKADDRS);
	LPFN_CONNECTEX connect_ex = get_function(listener, (GUID)WSAID_CONNECTEX);
	LPFN_ACCEPTEX accept_ex = get_function(listener, (GUID)WSAID_ACCEPTEX);
	HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
	OVERLAPPED accept_ov = {0}, connect_ov = {0}, recv_ov = {0}, send_ov = {0}, *ov;
	char addrs[2 * (sizeof(UNIX_ADDR) + 16)], in[100], out[] = "overlapped";
	UNIX_ADDR addr = address(name), *local, *remote;
	int local_len, remote_len, ret, seen = 0;
	WSABUF buf_in = {sizeof(in), in}, buf_out = {sizeof(out), out};
	DWORD flags = 0, size;
	ULONG_PTR key;

	CreateIoCompletionPort((HANDLE)listener, port, 1, 0);
	CreateIoCompletionPort((HANDLE)client, port, 2, 0);
	CreateIoCompletionPort((HANDLE)server, port, 3, 0);

	ret = accept_ex(listener, server, addrs, 0, sizeof(addrs) / 2, sizeof(addrs) / 2, &size, &accept_ov);
	CHECK(!ret && WSAGetLastError() == ERROR_IO_PENDING, "%d, %d", ret, WSAGetLastError());
	ret = connect_ex(client, (struct sockaddr *)&addr, sizeof(addr), NULL, 0, &size, &connect_ov);
	CHECK(ret || WSAGetLastError() == ERROR_IO_PENDING, "%d", WSAGetLastError());
	for (int i = 0; i < 2; i++) {
		ret = GetQueuedCompletionStatus(port, &size, &key, &ov, 5000);
		CHECK(ret, "%lu", GetLastError());
		if (ov == &accept_ov && key == 1)
			seen |= 1;
		if (ov == &connect_ov && key == 2)
			seen |= 2;
	}
	CHECK(seen == 3, "completions %x", seen);
	ret = setsockopt(server, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, (char *)&listener, sizeof(listener));
	CHECK(!ret, "%d", WSAGetLastError());
	ret = setsockopt(client, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0);
	CHECK(!ret, "%d", WSAGetLastError());
	get_addrs(addrs, 0, sizeof(addrs) / 2, sizeof(addrs) / 2, (struct sockaddr **)&local, &local_len,
		  (struct sockaddr **)&remote, &remote_len);
	CHECK(local->sun_family == AF_UNIX && !lstrcmpA(local->sun_path, name), "%s, length %d", local->sun_path, local_len);
	CHECK(remote->sun_family == AF_UNIX && !remote->sun_path[0], "%s, length %d", remote->sun_path, remote_len);

	ret = WSARecv(server, &buf_in, 1, NULL, &flags, &recv_ov, NULL);
	CHECK(ret == -1 && WSAGetLastError() == ERROR_IO_PENDING, "%d, %d", ret, WSAGetLastError());
	ret = WSASend(client, &buf_out, 1, NULL, 0, &send_ov, NULL);
	CHECK(!ret || WSAGetLastError() == ERROR_IO_PENDING, "%d", WSAGetLastError());
	seen = 0;
	for (int i = 0; i < 2; i++) {
		ret = GetQueuedCompletionStatus(port, &size, &key, &ov, 5000);
		CHECK(ret && size == sizeof(out), "%lu, size %lu", GetLastError(), size);
		seen |= ov == &recv_ov ? 1 : ov == &send_ov ? 2 : 4;
	}
	CHECK(seen == 3 && !lstrcmpA(in, out), "completions %x, %s", seen, in);

	/* a waiting read ends when the other side closes */
	memset(&recv_ov, 0, sizeof(recv_ov));
	ret = WSARecv(server, &buf_in, 1, NULL, &flags, &recv_ov, NULL);
	CHECK(ret == -1 && WSAGetLastError() == ERROR_IO_PENDING, "%d, %d", ret, WSAGetLastError());
	closesocket(client);
	ret = GetQueuedCompletionStatus(port, &size, &key, &ov, 5000);
	CHECK(ret && ov == &recv_ov && !size, "%d, %lu, size %lu", ret, GetLastError(), size);
	closesocket(server);

	/* no listener */
	closesocket(listener);
	client = socket(AF_UNIX, SOCK_STREAM, 0);
	memset(&connect_ov, 0, sizeof(connect_ov));
	connect_ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	ret = connect_ex(client, (struct sockaddr *)&addr, sizeof(addr), NULL, 0, &size, &connect_ov);
	if (!ret && WSAGetLastError() == ERROR_IO_PENDING)
		ret = WSAGetOverlappedResult(client, &connect_ov, &size, TRUE, &flags);
	CHECK(!ret && WSAGetLastError() == WSAECONNREFUSED, "%d, %d", ret, WSAGetLastError());
	closesocket(client);
	CloseHandle(connect_ov.hEvent);
	CloseHandle(port);
	DeleteFileA(name);
}

static void test_other_process(void)
{
	SOCKET listener = listen_on(name), server;
	STARTUPINFOA si = {sizeof(si)};
	char cmd[MAX_PATH * 2], exe[MAX_PATH], buffer[100] = "";
	PROCESS_INFORMATION pi;
	DWORD size, code;
	ULONG pid = 0;
	int ret;

	GetModuleFileNameA(NULL, exe, sizeof(exe));
	wsprintfA(cmd, "\"%s\" child %s", exe, name);
	CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi), "%lu", GetLastError());
	server = accept(listener, NULL, NULL);
	CHECK(server != INVALID_SOCKET, "%d", WSAGetLastError());
	ret = WSAIoctl(server, UNIX_GETPEERPID, NULL, 0, &pid, sizeof(pid), &size, NULL, NULL);
	CHECK(!ret && pid == pi.dwProcessId, "%d, error %d, got %lu, expected %lu", ret, WSAGetLastError(), pid, pi.dwProcessId);
	ret = recv(server, buffer, sizeof(buffer) - 1, 0);
	CHECK(ret > 0 && strtoul(buffer, NULL, 10) == GetCurrentProcessId(), "%d, %s", ret, buffer);
	send(server, "ok", 2, 0);
	WaitForSingleObject(pi.hProcess, 10000);
	GetExitCodeProcess(pi.hProcess, &code);
	CHECK(!code, "%lu", code);
	closesocket(server);
	closesocket(listener);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	DeleteFileA(name);
}

static void test_speed(void)
{
	static char buffer[65536];
	SOCKET client, server;
	double start;
	int count = 0;

	make_pair(&client, &server);
	for (start = seconds(); seconds() - start < 1; count++) {
		send(client, buffer, 64, 0);
		recv(server, buffer, 64, 0);
		send(server, buffer, 64, 0);
		recv(client, buffer, 64, 0);
	}
	printf("  %d round trips per second\n", count);
	closesocket(client);
	closesocket(server);
}

int main(int argc, char **argv)
{
	WSADATA wsa;

	WSAStartup(MAKEWORD(2, 2), &wsa);
	if (argc == 3) {
		char buffer[100] = "";
		SOCKET s, s2;
		int len;

		if (!strcmp(argv[1], "child")) {
			ULONG pid = 0;
			DWORD size;

			s = connect_to(argv[2]);
			WSAIoctl(s, UNIX_GETPEERPID, NULL, 0, &pid, sizeof(pid), &size, NULL, NULL);
			wsprintfA(buffer, "%lu", pid);
			send(s, buffer, strlen(buffer), 0);
			return recv(s, buffer, sizeof(buffer), 0) != 2;
		}
		if (!strcmp(argv[1], "send")) {
			s = connect_to(argv[2]);
			send(s, "from Windows\n", 13, 0);
			len = recv(s, buffer, sizeof(buffer) - 1, 0);
			printf("%d: %s", len, buffer);
			return len <= 0;
		}
		s = listen_on(argv[2]);
		s2 = accept(s, NULL, NULL);
		while ((len = recv(s2, buffer, sizeof(buffer), 0)) > 0)
			send(s2, buffer, len, 0);
		return len;
	}

	RUN(test_errors);
	RUN(test_files);
	RUN(test_names);
	RUN(test_close);
	RUN(test_events);
	RUN(test_overlapped);
	RUN(test_other_process);
	RUN(test_speed);
	return finish("unixsock");
}
