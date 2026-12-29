/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What testlwf.sys and netfilter.c have in common */
#define TESTLWF_NAME "testlwf"		/* the service, device and driver; a second one can have another name */

#define LWF_IOCTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x940 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

/* all but the first two start with the number of the module, which is a driver and an adapter */
#define IOCTL_LWF_SELF_TEST LWF_IOCTL(0)	/* struct lwf_result */
#define IOCTL_LWF_MODULES LWF_IOCTL(1)		/* struct module_info[] */
#define IOCTL_LWF_RULE LWF_IOCTL(2)		/* struct lwf_rule */
#define IOCTL_LWF_READ LWF_IOCTL(3)		/* ULONG -> struct lwf_frame */
#define IOCTL_LWF_SEND LWF_IOCTL(4)		/* struct lwf_send */
#define IOCTL_LWF_OID LWF_IOCTL(5)		/* struct lwf_oid */
#define IOCTL_LWF_OPTIONS LWF_IOCTL(6)		/* struct lwf_options */
#define IOCTL_LWF_RESTART LWF_IOCTL(7)		/* ULONG: ask NDIS to stop and start it */
#define IOCTL_LWF_RELEASE LWF_IOCTL(8)		/* ULONG: pass on what RULE_KEEP has kept */
#define IOCTL_LWF_EVENTS LWF_IOCTL(9)		/* ULONG: pass events in both directions */
#define IOCTL_LWF_CONFIG LWF_IOCTL(10)		/* struct lwf_config */

#define MAX_MODULES 16

#define TYPE_TEST 0x88b5

struct lwf_result {
	ULONG checks, failures;
	char report[2000];
};

struct module_info {
	ULONG used, attached, running;
	ULONG revision, size;		/* of the attach parameters */
	ULONG index, base_index, lower_index, luid_type, luid_index, base_luid_index;
	ULONG media, physical, connect_state, duplex, mac_length, connector;
	ULONGLONG xmit_speed;
	UCHAR mac[8];
	WCHAR name[100], base_name[80], instance[100];
	/* when it was started */
	ULONG attributes, mtu, lookahead, filters, mac_options, max_multicast, oids;
	ULONGLONG restart_speed;
	/* what has happened */
	ULONG options_set, pauses, restarts, pause_reason;
	ULONG frames[2], given_back[2];		/* 1: those that are sent */
	ULONG resources;			/* frames that it couldn't keep */
	ULONG oids_seen, packet_filter, multicast_bytes;
	ULONG statuses, connects, disconnects, events, device_events, cancels, cancelled_oids;
	ULONGLONG speed;
	ULONG kept, own_pending;
	ULONG bad;		/* things that must not happen */
	char bad_text[100];
};

#define RULE_PASS 0
#define RULE_DROP 1
#define RULE_CHANGE 2		/* the last byte becomes 'value' */
#define RULE_COPY 3		/* pass on a copy, and give the frame back at once */
#define RULE_TWICE 4		/* the frame and a copy */
#define RULE_KEEP 5		/* until IOCTL_LWF_RELEASE */
#define RULE_ANSWER 6		/* send it back to where it came from */

/* for test frames, and for UDP packets from or to a port */
struct lwf_rule {
	ULONG module, outgoing, action;
	USHORT port;
	UCHAR value;
};

struct lwf_frame {
	ULONG length;		/* 0: there is none */
	ULONG outgoing, parts, type;
	UCHAR data[2048];
};

#define SEND_UP 1		/* as if it had been received */
#define SEND_AT_DISPATCH 2
#define SEND_RESOURCES 4	/* the driver wants the frames back at once */

struct lwf_send {
	ULONG module;
	ULONG lists, buffers, parts, length, flags;	/* lists * buffers frames; byte 14 tells them apart */
	LONG status;
	ULONG completed, failed;
	UCHAR data[2048];
};

#define OID_DIRECT 0x100	/* with NdisFDirectOidRequest() */

struct lwf_oid {
	ULONG module;
	ULONG type, oid, length;	/* an NDIS_REQUEST_TYPE */
	LONG status;
	ULONG done, needed;
	UCHAR data[2048];
};

#define OPT_PEND_PAUSE 0x01
#define OPT_PEND_RESTART 0x02
#define OPT_FAIL_RESTART 0x04
#define OPT_NO_RECEIVE 0x08	/* no functions for frames that arrive */
#define OPT_NO_FRAMES 0x10
#define OPT_ANSWER_OID 0x20	/* say something about OID_GEN_VENDOR_DESCRIPTION */
#define OPT_PEND_OID 0x40	/* all requests of others */

struct lwf_options {
	ULONG module, flags;
};

struct lwf_config {
	ULONG module, instance, set, value;
	LONG status;
};
