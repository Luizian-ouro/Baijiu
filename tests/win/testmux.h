/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What testmux.sys and netmux.c have in common */
#define TESTMUX_NAME "testmux"		/* the service for the adapters */
#define TESTMUX_PROTOCOL "testmuxp"	/* and that for the protocol, which has the same image */

#define MUX_IOCTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, 0xb00 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_MUX_STATE MUX_IOCTL(0)	/* struct mux_state */
#define IOCTL_MUX_HALT MUX_IOCTL(1)	/* ULONG: end an adapter -> LONG */
#define IOCTL_MUX_START MUX_IOCTL(2)	/* ULONG: start it again -> LONG */
#define IOCTL_MUX_NOTIFY MUX_IOCTL(3)	/* ULONG: tell the protocols above it -> LONG */
#define IOCTL_MUX_CANCEL MUX_IOCTL(4)	/* struct cancel_request: for a device that isn't there */
#define IOCTL_MUX_READ MUX_IOCTL(5)	/* look at UpperBindings again */

/* kinds of drivers, in the value "Mode" of the first service */
#define MODE_NDIS5 0
#define MODE_NDIS6 1
#define MODES 2

#define MAX_UPPER 4
#define MUX_EVENT_SIZE 24		/* bytes of what IOCTL_MUX_NOTIFY tells */

struct upper_info {
	ULONG used, started;		/* asked for; has been initialized */
	ULONG halted, sent, received;	/* how often; frames */
	ULONG forwarded;		/* requests that went to the adapter below */
	ULONG context;			/* the driver got back what it had passed */
	ULONG opened, binding_context;	/* the protocol above has it; and found the driver's data */
	ULONG events;			/* that this protocol got */
	ULONG enabled;			/* events that the device is there again */
	ULONG index;			/* of the interface, for NDIS 6 */
	UCHAR mac[6];
	WCHAR name[80];
};

struct mux_state {
	ULONG mode;
	ULONG loads;			/* DriverEntry calls */
	ULONG bound, reconfigured;	/* adapters below; events */
	ULONG packet_stacks;		/* packets that had a place for the driver's data */
	struct upper_info upper[MAX_UPPER];
	ULONG bad;			/* things that were not as they should be */
	char bad_text[120];
};

struct cancel_request {
	LONG ask, cancel, again;	/* status of the calls */
};
