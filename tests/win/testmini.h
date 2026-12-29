/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What testmini.sys and miniport.c have in common */
#define TESTMINI_NAME "testmini"

#define MINI_IOCTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa00 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_MINI_STATE MINI_IOCTL(0)		/* struct mini_state */
#define IOCTL_MINI_CONNECT MINI_IOCTL(1)	/* ULONG: is there a connection? */
#define IOCTL_MINI_HANG MINI_IOCTL(2)		/* wants a reset the next time that it is asked */

/* kinds of drivers, in the value "Mode" of the service */
#define MODE_SEND 0		/* NDIS 4: gets packets one by one, shows the start of the frames that it receives */
#define MODE_PACKETS 1		/* NDIS 5: gets several packets, and can refuse some */
#define MODE_DESERIALIZED 2	/* NDIS 5.1: can be called several times at once */
#define MODES 3

#define MINI_MULTICAST 32

struct mini_state {
	ULONG mode;
	ULONG started, filter, lookahead, multicast_count;
	UCHAR multicast[MINI_MULTICAST][6];
	ULONG sent, sent_later, sent_inside, refused, calls, most;	/* packets; most of them in one call */
	ULONG received, kept, transfers, transfers_later;		/* frames; packets that were not given back at once */
	ULONG requests, requests_later;
	ULONG hang_checks, resets, ticks, power;
	ULONG other;		/* frames that it has no answer to */
	LONG number;		/* from the configuration */
	WCHAR name[40];
	ULONG bad;		/* things that were not as they should be */
	char bad_text[120];
};

/* what the driver leaves behind when it goes, in values of this key with the names of the fields */
#define MINI_KEY "System\\CurrentControlSet\\Control\\LSW test"
#define MINI_KERNEL_KEY L"\\Registry\\Machine\\System\\CurrentControlSet\\Control\\LSW test"

struct mini_end {
	ULONG halted, unloaded, bad, out;	/* out: packets that didn't come back */
};
