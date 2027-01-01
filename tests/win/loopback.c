// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * The loopback interface is Linux's: a Windows program and a program of Linux
 * reach each other at 127.0.0.1 and at ::1, without any forwarding.
 *
 *   loopback64.exe server PORTFILE [ADDRESS]	bound to ADDRESS (127.0.0.1 by
 *						default), serves one exchange
 *   loopback64.exe client PORT [ADDRESS]	connects there and exchanges
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_ADDRESS "127.0.0.1"

static int parse(const char *text, struct sockaddr_storage *addr, socklen_t *len)
{
	struct sockaddr_in *in = (struct sockaddr_in *)addr;
	struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)addr;

	memset(addr, 0, sizeof(*addr));
	if (inet_pton(AF_INET, text, &in->sin_addr) == 1) {
		in->sin_family = AF_INET;
		*len = sizeof(*in);
		return 1;
	}
	if (inet_pton(AF_INET6, text, &in6->sin6_addr) == 1) {
		in6->sin6_family = AF_INET6;
		*len = sizeof(*in6);
		return 1;
	}
	return 0;
}

static unsigned int port_of(const struct sockaddr_storage *addr)
{
	const struct sockaddr_in *in = (const struct sockaddr_in *)addr;
	const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)addr;

	return ntohs(in->sin_family == AF_INET6 ? in6->sin6_port : in->sin_port);
}

static void put_port(struct sockaddr_storage *addr, int port)
{
	struct sockaddr_in *in = (struct sockaddr_in *)addr;
	struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)addr;

	if (in->sin_family == AF_INET6)
		in6->sin6_port = htons((unsigned short)port);
	else
		in->sin_port = htons((unsigned short)port);
}

static int server(const char *portfile, const char *address)
{
	struct sockaddr_storage addr;
	socklen_t len;
	SOCKET s, c;
	FILE *f;
	char buf[8];
	int n;

	if (!parse(address, &addr, &len))
		return 1;
	s = socket(addr.ss_family, SOCK_STREAM, 0);
	if (s == INVALID_SOCKET)
		return 2;
	if (bind(s, (struct sockaddr *)&addr, len) == SOCKET_ERROR)
		return 3;
	if (listen(s, 1) == SOCKET_ERROR)
		return 4;
	if (getsockname(s, (struct sockaddr *)&addr, &len) == SOCKET_ERROR)
		return 5;
	f = fopen(portfile, "w");
	if (!f)
		return 6;
	fprintf(f, "%u\n", port_of(&addr));
	fclose(f);
	c = accept(s, NULL, NULL);
	if (c == INVALID_SOCKET)
		return 7;
	n = recv(c, buf, sizeof(buf), 0);
	if (n != 4 || memcmp(buf, "ping", 4))
		return 8;
	if (send(c, "pong", 4, 0) != 4)
		return 9;
	closesocket(c);
	closesocket(s);
	return 0;
}

static int client(int port, const char *address)
{
	struct sockaddr_storage addr;
	socklen_t len;
	SOCKET s;
	char buf[8];
	int n;

	if (!parse(address, &addr, &len))
		return 1;
	put_port(&addr, port);
	s = socket(addr.ss_family, SOCK_STREAM, 0);
	if (s == INVALID_SOCKET)
		return 2;
	if (connect(s, (struct sockaddr *)&addr, len) == SOCKET_ERROR)
		return 3;
	if (send(s, "ping", 4, 0) != 4)
		return 4;
	n = recv(s, buf, sizeof(buf), 0);
	closesocket(s);
	if (n != 4 || memcmp(buf, "pong", 4))
		return 5;
	puts("loopback ok");
	return 0;
}

int main(int argc, char **argv)
{
	WSADATA wsa;

	if (WSAStartup(MAKEWORD(2, 2), &wsa))
		return 1;
	if ((argc == 3 || argc == 4) && !strcmp(argv[1], "server"))
		return server(argv[2], argc == 4 ? argv[3] : DEFAULT_ADDRESS);
	if ((argc == 3 || argc == 4) && !strcmp(argv[1], "client"))
		return client(atoi(argv[2]), argc == 4 ? argv[3] : DEFAULT_ADDRESS);
	fprintf(stderr, "usage: %s server PORTFILE [ADDRESS] | client PORT [ADDRESS]\n", argv[0]);
	return 2;
}
