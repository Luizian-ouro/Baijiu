/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What testprot.sys and protocol.c have in common */
#define TESTPROT_NAME "testprot"

#define PROT_IOCTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_PROT_SELF_TEST PROT_IOCTL(0)	/* struct test_result */
#define IOCTL_PROT_BINDINGS PROT_IOCTL(1)	/* struct binding_info[] */
#define IOCTL_PROT_OPEN PROT_IOCTL(2)		/* ULONG: open the adapter of another one with PROT_NDIS4 -> ULONG */
#define IOCTL_PROT_CLOSE PROT_IOCTL(3)		/* ULONG */
#define IOCTL_PROT_OID PROT_IOCTL(4)		/* struct oid_request */
#define IOCTL_PROT_SEND PROT_IOCTL(5)		/* struct send_request */
#define IOCTL_PROT_READ PROT_IOCTL(6)		/* ULONG -> struct frame_info */
#define IOCTL_PROT_MODE PROT_IOCTL(7)		/* struct mode_request */
#define IOCTL_PROT_STATE PROT_IOCTL(8)		/* struct driver_state */
#define IOCTL_PROT_UNBIND PROT_IOCTL(9)		/* ULONG: ask NDIS to unbind it */
#define IOCTL_PROT_REBIND PROT_IOCTL(10)	/* ask NDIS to bind to all again */
#define IOCTL_PROT_REFUSE PROT_IOCTL(11)	/* ULONG: whether PROT_NDIS6 wants no more adapters */

/* the protocols that the driver has */
#define PROT_NDIS6 0
#define PROT_NDIS5 1		/* gets packets */
#define PROT_NDIS4 2		/* gets the start of the data and asks for the rest; isn't told of adapters */
#define PROTOCOLS 3

#define MAX_BINDINGS 16

/* the frame types that the protocol for NDIS 6 wants */
#define TYPE_TEST 0x88b5
#define TYPE_OTHER 0x88b6

struct test_result {
	ULONG checks, failures;
	char report[2000];
};

struct binding_info {
	ULONG used, protocol, open;	/* open: the adapter has been opened */
	LONG status;			/* of the attempt to do that */
	ULONG index, luid_index, luid_type, mtu, medium, physical, connected, filters, max_multicast, mac_options;
	ULONG mac_length, selected_medium, type, connector;
	ULONGLONG xmit_speed;
	UCHAR mac[8];
	WCHAR name[80], section[200], bound_name[80], instance[100];
};

struct oid_request {
	ULONG adapter;
	ULONG set, oid, length;
	LONG status;
	ULONG done, needed;
	UCHAR data[2048];
};

#define SEND_LOOPBACK 1		/* tell NDIS to look whether the adapter's own protocols want it */
#define SEND_AT_DISPATCH 2
#define SEND_PACKETS 4		/* with NdisSendPackets(), for NDIS 5 */

struct send_request {
	ULONG adapter;
	ULONG lists, buffers, parts, length, flags;	/* lists * buffers frames; byte 14 tells them apart */
	LONG status;
	ULONG completed, failed;
	UCHAR data[2048];
};

struct frame_info {
	ULONG length;		/* 0: there is none */
	ULONG flags, parts, header, loopback, type;
	UCHAR data[2048];
};

#define MODE_KEEP 1		/* keep what is received until the mode changes */
#define MODE_TRANSFER 2		/* NDIS 4: ask for everything but the first bytes */

struct mode_request {
	ULONG adapter;
	ULONG mode;
};

struct driver_state {
	ULONG refused;			/* adapters that the driver didn't want */
	ULONG binds[PROTOCOLS], unbinds[PROTOCOLS], opens[PROTOCOLS];
	ULONG reinit, reinit_count, reinit_early;	/* the routine that is called after DriverEntry */
	ULONG pauses, restarts, binds_complete, power_events, other_events;
	ULONG reconfigured, reconfig_index, reconfig_size;	/* index 0: for all adapters */
	UCHAR reconfig_data[16];				/* if it starts with 0xff the answer is an error */
	ULONG connects[PROTOCOLS], disconnects[PROTOCOLS], status_complete;
	ULONG last_connect_state;
	ULONGLONG last_speed;
	ULONG kept, received[PROTOCOLS], transferred, dropped, receive_complete;
	ULONG bad;		/* things that must not happen */
	char bad_text[200];
};
