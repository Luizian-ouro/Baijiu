/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Shared by teststm.c, a driver with callouts for the data of connections, and streams.c. */
#ifndef TESTSTM_H
#define TESTSTM_H

#define TESTSTM_NAME L"lswteststm"

/* Layers that it has a callout for.  Those for IPv6 are the next ones.  This is the end of the callout's key. */
enum layer { L_STREAM, L_FLOW = 2, L_OTHER = 4 /* a second callout for the data */, LAYERS = 6 };
#define CALLOUT_KEY(layer) { 0x6c737773, 0x7465, 0x7374, { 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x63, (layer) } }

/* what the callout does, in the context of the filter */
enum action {
	A_CONTINUE,
	A_PERMIT,
	A_HARD_PERMIT,		/* takes the right to decide away */
	A_BLOCK_SOME,		/* of the first data, .count bytes */
	A_REPLACE,		/* .find with .replace, while it is called */
	A_LATER,		/* blocks everything, and a thread sends copies of it */
	A_NEED,			/* wants to see .count bytes more until there are that many */
	A_PIECES,		/* permits .count bytes at a time */
	A_DEFER,		/* the first data, and continues later */
	A_ALLOW,		/* doesn't want to see more after the first data */
	A_DROP,			/* the connection when it sees .find */
	A_INSERT,		/* .replace in front of the first data */
	A_FINISH,		/* sends .replace and ends the direction when it sees .find */
	A_ANSWER,		/* sends .replace back when it sees .find, which the other side doesn't get */
	A_CONTEXT,		/* attaches .context to the connection for the layer with the data */
	A_SLOW_PIECES,		/* like A_PIECES, but needs some time for each */
};

struct settings {
	ULONG delay;		/* for the thread, in ms */
	ULONG gap;		/* between the things that it does at once */
	ULONG count, context;
	char find[16], replace[16];
};

struct record {
	ULONGLONG filter, flow, context;
	ULONG layer, action, irql, metadata;
	ULONG stream_flags, size, missed, out_flags, type_before, rights_before;
	ULONG has_list, chain_size;	/* data of all buffers */
	ULONG local_port, remote_port, flags, direction, address_type, compartment;
	UCHAR local[16], remote[16];
	UCHAR data[32];
};

#define MAX_RECORDS 512

struct state {
	ULONG ids[LAYERS];
	ULONG calls, injected, completed, deleted_contexts, last_deleted;
	LONG last_error;
	ULONG line, stream_flags;	/* where that was, and what it was about */
	ULONGLONG bytes[2];	/* seen, in both directions */
};

/* what FwpsStreamInjectAsync0 returns for wrong parameters */
struct errors {
	ULONGLONG flow;
	NTSTATUS no_list, wrong_direction, both_directions, no_flow, no_completion, no_handle;
	NTSTATUS continue_no_flow;
};

struct flow {
	ULONGLONG id;
};

#define TESTSTM_IOCTL(nr) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x960 + (nr), METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_REGISTER   TESTSTM_IOCTL(0)
#define IOCTL_UNREGISTER TESTSTM_IOCTL(1)
#define IOCTL_RECORDS    TESTSTM_IOCTL(2)	/* -> records, which are then forgotten */
#define IOCTL_STATE      TESTSTM_IOCTL(3)	/* -> state */
#define IOCTL_SETTINGS   TESTSTM_IOCTL(4)	/* settings -> */
#define IOCTL_ERRORS     TESTSTM_IOCTL(5)	/* errors <-> */
#define IOCTL_ABORT      TESTSTM_IOCTL(6)	/* flow ->: ends the connection */

#endif
