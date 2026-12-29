/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What testpass.sys and netconfig.c have in common */
#define TESTPASS_NAME "testpass"	/* the service, device and driver */

#define PASS_IOCTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, 0xb40 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_PASS_STATE PASS_IOCTL(0)	/* struct pass_state */
#define IOCTL_PASS_RULE PASS_IOCTL(1)	/* struct pass_rule */
#define IOCTL_PASS_SEND PASS_IOCTL(2)	/* struct pass_send */
#define IOCTL_PASS_OID PASS_IOCTL(3)	/* struct pass_oid */

#define MAX_PASS 8

#define PASS_ALL 0
#define PASS_DROP 1
#define PASS_CHANGE 2		/* the last byte becomes 'value' */
#define PASS_KEEP 3		/* frames that arrive: until the rule changes */

/* for UDP packets from or to a port, and for frames of type 0x88b5 */
struct pass_rule {
	ULONG outgoing, action;
	USHORT port;
	UCHAR value;
};

struct pass_send {
	ULONG adapter, up;		/* up: as if it had been received */
	ULONG length;
	LONG status;
	UCHAR data[1514];
};

struct pass_oid {
	ULONG adapter;
	ULONG oid, length, done;
	LONG status;
	UCHAR data[64];
};

struct pass_info {
	ULONG used;			/* the adapter below is open */
	ULONG started, halted;		/* the one above */
	ULONG frames[2], tests[2];	/* 1: those that are sent; tests: what the rules are for */
	ULONG completed, returned;
	ULONG requests, pended;		/* from above */
	ULONG connects, disconnects;
	ULONG sending, kept;
	WCHAR lower[80], upper[80], description[100];
};

struct pass_state {
	ULONG binds, unbinds, events;
	ULONG bad;		/* things that must not happen */
	char bad_text[120];
	struct pass_info adapters[MAX_PASS];
};
