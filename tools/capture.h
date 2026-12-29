/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * What lsw-net and Wine's fwpkclnt.sys tell each other about packets.  Wine has a copy of this in
 * dlls/fwpkclnt.sys/capture.h.
 */
#ifndef LSW_CAPTURE_H
#define LSW_CAPTURE_H

#include <stdint.h>

#define CAPTURE_VERSION 2	/* the argument of "lsw-net capture" */
#define CAPTURE_MAX_PACKET 0xffff

/* where a packet is */
enum capture_hook {
	CAPTURE_IN,
	CAPTURE_FORWARD,
	CAPTURE_OUT,
	CAPTURE_HOOKS
};

#define CAPTURE_LAYER(hook, ipv6) (1u << ((hook) * 2 + !!(ipv6)))
#define CAPTURE_LOOPBACK 0x40	/* incoming packets of the loopback interface as well, which go out first */
#define CAPTURE_ALL_LAYERS 0x7f

enum capture_type {
	/* from lsw-net */
	CAPTURE_PACKET,		/* id, hook, in_index, out_index, data */
	CAPTURE_CONFIGURED,	/* id: an error number */
	/* to lsw-net */
	CAPTURE_CONFIGURE,	/* id: the layers whose packets are wanted */
	CAPTURE_VERDICT,	/* id, verdict */
	CAPTURE_INJECT,		/* hook, in_index or, for link-local addresses, out_index, data */
};

enum capture_verdict {
	CAPTURE_ACCEPT,
	CAPTURE_DROP,
	CAPTURE_HOLD,		/* drop it, but something similar may be injected soon */
};

struct capture_msg {
	uint32_t type;
	uint32_t id;
	uint32_t hook;
	uint32_t verdict;
	uint32_t in_index;
	uint32_t out_index;
	/* the data follows, which begins with the IP header */
};

#endif /* LSW_CAPTURE_H */
