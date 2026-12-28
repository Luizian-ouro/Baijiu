/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Shared by testale.c, a driver with callouts for sockets and connections, and connections.c. */
#ifndef TESTALE_H
#define TESTALE_H

#define TESTALE_NAME L"lswtestale"

/* Layers that it has a callout for.  Those for IPv6 are the next ones.  This is the end of the callout's key. */
enum layer { L_BIND, L_LISTEN = 2, L_ACCEPT = 4, L_CONNECT = 6, L_BIND_REDIRECT = 8, L_CONNECT_REDIRECT = 10, L_FLOW = 12,
	     L_RELEASE = 14, L_CLOSE = 16, LAYERS = 18 };
#define CALLOUT_KEY(layer) { 0x6c737766, 0x7465, 0x7374, { 0x61, 0x6c, 0x65, 0x6c, 0x6f, 0x75, 0x74, (layer) } }

/* what the callout does, in the context of the filter */
enum action {
	A_CONTINUE,
	A_PERMIT,
	A_HARD_PERMIT,		/* takes the right to decide away */
	A_BLOCK,
	A_HARD_BLOCK,
	A_PEND,			/* finishes later, and decides like the settings say when it is asked again */
	A_PEND_LOST,		/* the same, without giving the first packet back */
	A_PEND_CLASSIFY,	/* decides later */
	A_REDIRECT,
	A_REDIRECT_LATER,
	A_CONTEXT,		/* attaches something to the connection */
};

struct record {
	ULONGLONG filter, flow, endpoint, parent, context;
	ULONG layer, action, metadata, pid, target_pid;
	ULONG type_before, rights_before, irql;
	ULONG user_ok, token_ok;	/* does it look like one? */
	ULONG local_port, remote_port, protocol, flags, address_type, direction;
	ULONG original_port, original_address;	/* in the metadata */
	ULONG versions, modifiers;	/* of the request */
	ULONG first_port, last_port;	/* in the oldest and the latest one */
	ULONG redirect_state, redirect_context;
	ULONG injection_state;
	ULONG packet_size, header_size, transport_size;
	UCHAR local[16], remote[16];
	UCHAR packet[64];		/* with the headers */
	WCHAR app[200];
};

#define MAX_RECORDS 128

struct settings {
	ULONG delay;			/* for what is done later, in ms */
	ULONG answer;			/* enum action, when something is finished */
	ULONG port, target_pid;		/* for redirections */
	ULONG change_address, change_local;	/* that of the other end, or our own */
	UCHAR address[16];
	ULONG context;
	ULONG use_handle;
};

struct state {
	ULONG ids[LAYERS];
	ULONG deleted_contexts, last_deleted, pended;
	LONG last_error;
	LONG lost;
};

struct flow {
	ULONGLONG id;
	ULONG layer;
};

#define TESTALE_IOCTL(nr) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x940 + (nr), METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_REGISTER   TESTALE_IOCTL(0)
#define IOCTL_UNREGISTER TESTALE_IOCTL(1)
#define IOCTL_RECORDS    TESTALE_IOCTL(2)	/* -> records, which are then forgotten */
#define IOCTL_STATE      TESTALE_IOCTL(3)	/* -> state */
#define IOCTL_SETTINGS   TESTALE_IOCTL(4)	/* settings -> */
#define IOCTL_REMOVE     TESTALE_IOCTL(5)	/* flow ->: removes the context */
#define IOCTL_ABORT      TESTALE_IOCTL(6)	/* flow ->: ends the connection */

#endif
