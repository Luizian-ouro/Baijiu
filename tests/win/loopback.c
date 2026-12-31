// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * The loopback interface is Linux's: a Windows program and a program of Linux
 * reach each other at 127.0.0.1, without any forwarding.
 *
 *   loopback64.exe server PORTFILE	bound to 127.0.0.1, serves one exchange
 *   loopback64.exe client PORT		connects and exchanges
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int server(const char *portfile)
{
	struct sockaddr_in addr;
	SOCKET s, c;
	int len = sizeof(addr);
	FILE *f;
	char buf[8];
	int n;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s == INVALID_SOCKET)
		return 1;
	if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR)
		return 2;
	if (listen(s, 1) == SOCKET_ERROR)
		return 3;
	if (getsockname(s, (struct sockaddr *)&addr, &len) == SOCKET_ERROR)
		return 4;
	f = fopen(portfile, "w");
	if (!f)
		return 5;
	fprintf(f, "%u\n", (unsigned)ntohs(addr.sin_port));
	fclose(f);
	c = accept(s, NULL, NULL);
	if (c == INVALID_SOCKET)
		return 6;
	n = recv(c, buf, sizeof(buf), 0);
	if (n != 4 || memcmp(buf, "ping", 4))
		return 7;
	if (send(c, "pong", 4, 0) != 4)
		return 8;
	closesocket(c);
	closesocket(s);
	return 0;
}

static int client(int port)
{
	struct sockaddr_in addr;
	SOCKET s;
	char buf[8];
	int n;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((unsigned short)port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s == INVALID_SOCKET)
		return 1;
	if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR)
		return 2;
	if (send(s, "ping", 4, 0) != 4)
		return 3;
	n = recv(s, buf, sizeof(buf), 0);
	closesocket(s);
	if (n != 4 || memcmp(buf, "pong", 4))
		return 4;
	puts("loopback ok");
	return 0;
}

int main(int argc, char **argv)
{
	WSADATA wsa;

	if (WSAStartup(MAKEWORD(2, 2), &wsa))
		return 1;
	if (argc == 3 && !strcmp(argv[1], "server"))
		return server(argv[2]);
	if (argc == 3 && !strcmp(argv[1], "client"))
		return client(atoi(argv[2]));
	fprintf(stderr, "usage: %s server PORTFILE | client PORT\n", argv[0]);
	return 2;
}
