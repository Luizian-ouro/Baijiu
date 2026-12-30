/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What testnetcx.sys and netcx.c have in common */
#include "testdrv.h"

#define TESTNETCX_NAME "testnetcx"

#define IOCTL_NETCX_STATE	TESTDRV_CTL(60, METHOD_BUFFERED)	/* out: struct netcx_state */
#define IOCTL_NETCX_CONNECT	TESTDRV_CTL(61, METHOD_BUFFERED)	/* in: ULONG, is there a connection? */
#define IOCTL_NETCX_STOP	TESTDRV_CTL(62, METHOD_BUFFERED)	/* in: ULONG, stops or starts the adapter */
#define IOCTL_NETCX_MTU		TESTDRV_CTL(63, METHOD_BUFFERED)	/* in: ULONG */
#define IOCTL_NETCX_ADDRESS	TESTDRV_CTL(64, METHOD_BUFFERED)	/* in: UCHAR[6] */

/* kinds of adapters, in the value "Mode" of the service */
#define MODE_ETHERNET 0		/* made when the device is, with the system's memory for what it receives */
#define MODE_IP 1		/* two for one device, made with its hardware, with memory of the driver */
#define MODES 2

/* what the driver leaves behind when it goes, a struct netcx_state with its name */
#define NETCX_KEY "System\\CurrentControlSet\\Control\\LSW test"
#define NETCX_KERNEL_KEY L"\\Registry\\Machine\\System\\CurrentControlSet\\Control\\LSW test"

#define NETCX_MULTICAST 32

struct netcx_queues {
	ULONG created, started, canceled, stopped, deleted;
};

struct netcx_state {
	ULONG mode, adapters;
	struct netcx_queues tx, rx;
	ULONG prepared, released, d0_entries, d0_exits, stopped;	/* of the device */
	ULONG sent, sent_later, received, ignored, fragments;		/* packets; two fragments */
	ULONG buffers, buffers_returned;				/* of the driver */
	ULONG other;							/* packets that it has no answer to */
	ULONG filter, multicast_count, filters_set;
	UCHAR multicast[NETCX_MULTICAST][6];
	ULONG checksums_set;
	NET_LUID luid;
	struct report report;
};
