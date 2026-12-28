/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What fwpmu.h and fwpsk.h need of it.  Drivers cannot use the one of mingw-w64, which includes windows.h. */
#ifndef _WINSOCK2API_
#define _WINSOCK2API_

#include "types.h"
#include <in6addr.h>
#include <inaddr.h>
#include <ws2def.h>

#define AF_UNSPEC 0
#define AF_INET  2
#define AF_INET6 23

typedef USHORT ADDRESS_FAMILY;
typedef int IPPROTO;

typedef struct sockaddr {
	ADDRESS_FAMILY sa_family;
	CHAR sa_data[14];
} SOCKADDR;

typedef struct sockaddr_storage {
	ADDRESS_FAMILY ss_family;
	CHAR __ss_pad1[6];
	LONGLONG __ss_align;
	CHAR __ss_pad2[112];
} SOCKADDR_STORAGE;

typedef struct sockaddr_in {
	ADDRESS_FAMILY sin_family;
	USHORT sin_port;
	IN_ADDR sin_addr;
	CHAR sin_zero[8];
} SOCKADDR_IN;

typedef struct sockaddr_in6 {
	ADDRESS_FAMILY sin6_family;
	USHORT sin6_port;
	ULONG sin6_flowinfo;
	IN6_ADDR sin6_addr;
	ULONG sin6_scope_id;
} SOCKADDR_IN6;

typedef struct _WSACMSGHDR {
	SIZE_T cmsg_len;
	int cmsg_level;
	int cmsg_type;
} WSACMSGHDR;

typedef struct _IP_ADDRESS_PREFIX {
	union {
		ADDRESS_FAMILY si_family;
		ULONG data[7];
	} Prefix;
	UCHAR PrefixLength;
} IP_ADDRESS_PREFIX;

#endif
