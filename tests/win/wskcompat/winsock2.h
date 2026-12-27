/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What wsk.h, ws2ipdef.h and netioapi.h need of it.  Drivers cannot use the one of mingw-w64, which includes windows.h. */
#ifndef _WINSOCK2API_
#define _WINSOCK2API_

#include "../wfpcompat/types.h"
#include <in6addr.h>
#include <inaddr.h>
#include <ws2def.h>

#define AF_UNSPEC 0
#define AF_INET  2
#define AF_INET6 23

#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_RAW    3

#define SOL_SOCKET 0xffff

#define IPPROTO_IP   0
#define IPPROTO_TCP  6
#define IPPROTO_UDP  17
#define IPPROTO_IPV6 41

#define IOC_IN   0x80000000
#define IOC_OUT  0x40000000
#define IOC_VENDOR 0x18000000
#define IOC_WS2  0x08000000
#ifndef _WSAIO
#define _WSAIO(x,y) (0x20000000 | (x) | (y))
#endif

typedef USHORT ADDRESS_FAMILY;

typedef struct sockaddr {
	ADDRESS_FAMILY sa_family;
	CHAR sa_data[14];
} SOCKADDR, *PSOCKADDR;

typedef struct sockaddr_in {
	ADDRESS_FAMILY sin_family;
	USHORT sin_port;
	IN_ADDR sin_addr;
	CHAR sin_zero[8];
} SOCKADDR_IN, *PSOCKADDR_IN;

typedef struct sockaddr_storage {
	ADDRESS_FAMILY ss_family;
	CHAR __ss_pad1[6];
	LONGLONG __ss_align;
	CHAR __ss_pad2[112];
} SOCKADDR_STORAGE, *PSOCKADDR_STORAGE;

typedef struct _SOCKET_ADDRESS {
	SOCKADDR *lpSockaddr;
	INT iSockaddrLength;
} SOCKET_ADDRESS, *PSOCKET_ADDRESS;

typedef struct _WSACMSGHDR {
	SIZE_T cmsg_len;
	int cmsg_level;
	int cmsg_type;
} WSACMSGHDR, CMSGHDR, *PCMSGHDR;

typedef struct in_pktinfo {
	IN_ADDR ipi_addr;
	ULONG ipi_ifindex;
} IN_PKTINFO;

typedef struct in6_pktinfo {
	IN6_ADDR ipi6_addr;
	ULONG ipi6_ifindex;
} IN6_PKTINFO;

typedef struct addrinfoexW {
	int ai_flags, ai_family, ai_socktype, ai_protocol;
	SIZE_T ai_addrlen;
	WCHAR *ai_canonname;
	SOCKADDR *ai_addr;
	void *ai_blob;
	SIZE_T ai_bloblen;
	GUID *ai_provider;
	struct addrinfoexW *ai_next;
} ADDRINFOEXW, *PADDRINFOEXW;

#endif
