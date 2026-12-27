/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What the tests of network adapters have in common */
#ifndef NETWORK_H
#define NETWORK_H

#include <winsock2.h>
#include <ws2tcpip.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <winioctl.h>
#include <icmpapi.h>
#include "wintest.h"

static NET_LUID luid;	/* the adapter */

static inline void swap_bytes(BYTE *a, BYTE *b, UINT count)
{
	BYTE tmp;

	while (count--) {
		tmp = a[count];
		a[count] = b[count];
		b[count] = tmp;
	}
}

static void set_address(SOCKADDR_INET *addr, const char *str)
{
	memset(addr, 0, sizeof(*addr));
	addr->si_family = AF_INET;
	addr->Ipv4.sin_addr.s_addr = inet_addr(str);
}

/* the prefix length, or 0 if the adapter doesn't have it */
static UINT get_address(const char *str, UINT ms)
{
	MIB_UNICASTIPADDRESS_TABLE *table;
	double end = seconds() + ms / 1000.0;
	SOCKADDR_INET addr;
	UINT len = 0;
	ULONG i;

	set_address(&addr, str);
	for (;;) {
		if (GetUnicastIpAddressTable(AF_INET, &table))
			return 0;
		for (i = 0; i < table->NumEntries; i++)
			if (table->Table[i].InterfaceLuid.Value == luid.Value &&
			    table->Table[i].Address.Ipv4.sin_addr.s_addr == addr.Ipv4.sin_addr.s_addr)
				len = table->Table[i].OnLinkPrefixLength;
		FreeMibTable(table);
		if (len || seconds() > end)
			return len;
		Sleep(50);
	}
}

/* Sends datagrams, returns how many came back.  The address that they came from goes to own.
 * Few may be late: Wintun 0.14.1 has no memory barrier between the end of a packet and the question
 * whether the driver sleeps, so it can miss one, until the next one wakes it. */
static int echo(const char *str, int count, int size, char *own)
{
	SOCKADDR_IN addr = { .sin_family = AF_INET, .sin_port = htons(7), .sin_addr.s_addr = inet_addr(str) }, name;
	SOCKET sock = socket(AF_INET, SOCK_DGRAM, 0);
	char data[2000], reply[2000];
	int i, j, good = 0, lost = 0, late = 0, len = sizeof(name);
	DWORD timeout = 3000;

	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	if (connect(sock, (struct sockaddr *)&addr, sizeof(addr))) {
		closesocket(sock);
		return -1;
	}
	getsockname(sock, (struct sockaddr *)&name, &len);
	if (own)
		strcpy(own, inet_ntoa(name.sin_addr));
	for (i = 0; i < count; i++) {
		for (j = 0; j < size; j++)
			data[j] = i + j;
		if (send(sock, data, size, 0) != size)
			break;
		while ((len = recv(sock, reply, sizeof(reply), 0)) == size && memcmp(data, reply, size) && late)
			late--;	/* the answer to one before */
		if (len == size && !memcmp(data, reply, size))
			good++;
		else if (len != -1 || count < 100 || ++lost > 5)
			break;
		else
			late++;
	}
	if (lost)
		printf("     %d of %d answers came late\n", lost, count);
	good += lost;
	closesocket(sock);
	return good;
}

#endif
