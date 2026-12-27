/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What wsk.c wants testwsk.sys to do; the same for 32- and 64-bit programs. */
#ifndef TESTWSK_H
#define TESTWSK_H

#define TESTWSK_NAME "lswtestwsk"
#define IOCTL_COMMAND CTL_CODE(FILE_DEVICE_UNKNOWN, 0x930, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define MAX_SOCKETS 32
#define MAX_SLOTS 64
#define MAX_DATA 0x40000

enum {
	/* these take a slot, and OP_WAIT tells how they ended */
	OP_SOCKET,		/* args: category, family, type, protocol */
	OP_SOCKET_CONNECT,	/* args: -, -, type, protocol; addr: local, remote */
	OP_CLOSE,
	OP_BIND,
	OP_LISTEN,
	OP_CONNECT,
	OP_CONNECT_EX,		/* with data */
	OP_ACCEPT,
	OP_INSPECT,		/* args: action */
	OP_SEND,		/* args: number of MDLs; flags */
	OP_RECEIVE,
	OP_DISCONNECT,		/* data if size isn't 0 */
	OP_SEND_TO,		/* control in args: CONTROL_*, interface; addr: remote, local */
	OP_SEND_MESSAGES,	/* as before, and args[2], args[3]: size of each but the last, messages */
	OP_RECEIVE_FROM,
	OP_LOCAL,
	OP_REMOTE,
	OP_CONTROL,		/* args: type, code, level, size of the output */
	OP_ADDRESS_INFO,	/* data: name */
	OP_NAME_INFO,
	OP_LIST_CHANGE,
	/* these don't */
	OP_WAIT,		/* args: milliseconds */
	OP_CANCEL,
	OP_CONTROL_NOW,		/* OP_CONTROL without an IRP */
	OP_CLIENT,		/* WskControlClient, args: code, size of the output */
	OP_MODE,		/* args: MODE_*, bytes */
	OP_STATE,		/* data: struct socket_state */
	OP_EVENTS,		/* data: struct event[] since the last time */
	OP_RELEASE,		/* what the socket has kept */
	OP_NO_IRP,
	OP_IF_ENTRY,		/* args: index */
	OP_BEST_ROUTE,		/* addr: remote, answer */
	OP_IF_TABLE,
	OP_NOTIFY,		/* args: on or off */
	OP_VERSION,
};

struct address {
	USHORT family;
	USHORT port;
	union {
		ULONG v4;
		struct {
			ULONG flow;
			UCHAR addr[16];
			ULONG scope;
		} v6;
	} u;
};

struct message {
	LONG op, socket, slot;
	ULONG flags;
	ULONG args[4];
	/* the answer */
	LONG returned;		/* by the function */
	LONG status;		/* of the IRP */
	ULONGLONG information;
	LONG completed;
	LONG irql;
	/* both */
	struct address addr[2];
	ULONG control_flags, control_length;
	ULONG size;
	ULONG pad;
	UCHAR data[1];
};

#define MESSAGE_SIZE(size) (FIELD_OFFSET(struct message, data) + (size))

#define CONTROL_ADDRESS 1	/* IP_PKTINFO or IPV6_PKTINFO */
#define CONTROL_TTL	2
#define CONTROL_TOS	4
#define CONTROL_EMPTY	8	/* options without any, as WireGuard has it */

/* what event callbacks do */
enum { MODE_TAKE, MODE_KEEP, MODE_REFUSE, MODE_PART, MODE_SLEEP, MODE_INSPECT_PEND, MODE_INSPECT_REJECT };

struct socket_state {
	ULONGLONG received;	/* bytes that events have brought */
	ULONGLONG wrong;	/* the ones that don't belong there, see pattern() */
	ULONGLONG first_wrong;	/* its position */
	ULONG receive_events, datagrams, accept_events, inspect_events, disconnect_events;
	ULONG disconnect_flags, kept, open;
};

struct event {
	LONG socket;
	ULONG type;
	ULONG flags;
	ULONG size;
	struct address remote, local;
	ULONG control_length;
	ULONG ifindex;
	LONG accepted;		/* the new socket */
	LONG irql;
	UCHAR data[64];
};

#define EVENT_RECEIVE 1
#define EVENT_DATAGRAM 2
#define EVENT_ACCEPT 3
#define EVENT_INSPECT 4
#define EVENT_DISCONNECT 5
#define EVENT_ABORT 6
#define EVENT_CHANGE 7		/* of an interface; flags: type of the notification */
#define MAX_EVENTS 512

/* what streams consist of */
static __inline UCHAR pattern(ULONGLONG pos)
{
	return (UCHAR)(pos * 7 + (pos >> 8) * 13 + (pos >> 16));
}

#endif
