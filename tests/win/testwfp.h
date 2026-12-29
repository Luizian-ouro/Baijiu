/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Shared by testwfp.c, a driver with callouts for packets, and callout.c. */
#ifndef TESTWFP_H
#define TESTWFP_H

#define TESTWFP_NAME L"lswtestwfp"

/* the layers that it has a callout for, whose key ends with this */
enum layer {
	L_IN4, L_IN6, L_OUT4, L_OUT6,
	L_TRANSPORT_IN4, L_TRANSPORT_IN6, L_TRANSPORT_OUT4, L_TRANSPORT_OUT6,
	L_DATAGRAM4, L_DATAGRAM6,
	L_FLOW4, L_FLOW6,	/* gives flows a context for the layers above */
	LAYERS
};
#define CALLOUT_KEY(layer) { 0x6c737766, 0x7465, 0x7374, { 0x63, 0x61, 0x6c, 0x6c, 0x6f, 0x75, 0x74, (layer) } }

/* what the callout does with a packet, in the context of the filter */
enum action {
	A_CONTINUE,
	A_PERMIT,
	A_HARD_PERMIT,	/* takes the right to decide away */
	A_BLOCK,
	A_HARD_BLOCK,
	A_CHANGE,	/* sends another one, with the first two words of the UDP data exchanged */
	A_CLONE,	/* sends a clone from a thread, and keeps the original for that long */
	A_DEEP_CLONE,
};

struct record {
	ULONGLONG filter, luid;
	ULONG layer, action, metadata;
	ULONG header_size, compartment;
	ULONG type_before, rights_before;
	ULONG state, context;		/* of its injection */
	ULONG local, remote;		/* IPv4 */
	UCHAR local6[16], remote6[16];
	ULONG address_type, interface_index, flags, interface_type;
	ULONG buffers, irql;
	ULONG size;			/* from where the data starts */
	UCHAR data[200];
	/* transport protocols and datagrams */
	ULONGLONG flow, flow_context, endpoint;
	ULONG outbound, protocol, local_port, remote_port;
	ULONG transport_header_size, scope, icmp;
	ULONG whole;			/* size with all headers */
	UCHAR first;			/* byte of it */
};

#define MAX_RECORDS 256

struct state {
	ULONG ids[LAYERS];
	ULONG added, deleted, committed;	/* calls of the notify function */
	ULONG injected, completed, failed;
	LONG last_error;
	LONG lost;
	ULONG flows, flows_deleted;	/* contexts */
};

struct registration {
	ULONG version, flags;
	ULONG conditional;		/* mask of layers whose callouts want only flows with a context */
};

struct injection {
	ULONG inbound, interface_index, size;
	UCHAR data[2000];
};

struct selftest {
	ULONG checks, failures;
	char text[2000];
};

#define TESTWFP_IOCTL(nr) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900 + (nr), METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_REGISTER   TESTWFP_IOCTL(0)	/* registration -> */
#define IOCTL_UNREGISTER TESTWFP_IOCTL(1)	/* [mask of layers] -> */
#define IOCTL_RECORDS    TESTWFP_IOCTL(2)	/* -> records, which are then forgotten */
#define IOCTL_STATE      TESTWFP_IOCTL(3)	/* -> state */
#define IOCTL_INJECT     TESTWFP_IOCTL(4)	/* injection -> */
#define IOCTL_SELFTEST   TESTWFP_IOCTL(5)	/* -> selftest */

#endif
