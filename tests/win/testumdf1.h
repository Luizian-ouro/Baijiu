/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What umdf1.c and testumdf1.c say to each other, besides the requests of testumdf.h. */
#ifndef TESTUMDF1_H
#define TESTUMDF1_H

#include "testumdf.h"

#define IOCTL_UMDF1_BUFFERS	TESTDRV_CTL(100, METHOD_BUFFERED)	/* succeeds if input and output are two buffers */
#define IOCTL_UMDF1_OVERLAP	TESTDRV_CTL(101, METHOD_BUFFERED)	/* out: ULONG, how many ran at the same time */
#define IOCTL_UMDF1_CANCELABLE	TESTDRV_CTL(102, METHOD_BUFFERED)	/* until it is canceled, or IOCTL_UMDF1_UNMARK */
#define IOCTL_UMDF1_UNMARK	TESTDRV_CTL(103, METHOD_BUFFERED)	/* completes that */
#define IOCTL_UMDF1_QUEUES	TESTDRV_CTL(104, METHOD_BUFFERED)	/* out: struct report */
#define IOCTL_UMDF1_ERROR	TESTDRV_CTL(105, METHOD_BUFFERED)	/* in: HRESULT to complete it with */
#define IOCTL_UMDF1_SEEN	TESTDRV_CTL(106, METHOD_BUFFERED)	/* out: struct umdf1_seen, since the last time */
#define IOCTL_UMDF1_PARAMS	TESTDRV_CTL(107, METHOD_BUFFERED)	/* out: struct umdf1_params */
#define IOCTL_UMDF1_PASS_ON	TESTDRV_CTL(109, METHOD_BUFFERED)	/* in: path to pass this request on to, out: its name there */
#define IOCTL_UMDF1_USB		TESTDRV_CTL(108, METHOD_BUFFERED)	/* in: nothing for the tests, or a size to read; out: struct report */

#define IOCTL_UMDF1_REMOTE	TESTDRV_CTL(110, METHOD_BUFFERED)	/* in: enum umdf1_remote, out: struct umdf1_remotes */
#define IOCTL_UMDF1_HOLD	TESTDRV_CTL(111, METHOD_BUFFERED)	/* until the queue is stopped, which fails it */
#define IOCTL_UMDF1_POWER	TESTDRV_CTL(112, METHOD_BUFFERED)	/* in: enum umdf1_idle, out: struct umdf1_power */

/* The devices are smart card readers, too; the ATR of the card offers T=0 and T=1. */
#define IOCTL_UMDF1_CARD	TESTDRV_CTL(113, METHOD_BUFFERED)	/* in: ULONG, whether there is a card */
#define UMDF1_READER		{ 0x50dd5230, 0xba8a, 0x11d1, { 0xbf, 0x5d, 0x00, 0x00, 0xf8, 0x05, 0xf5, 0x30 } }
#define UMDF1_READER_VENDOR	"LSW"
#define UMDF1_READER_TYPE	"Test Reader"
#define UMDF1_ATR		0x3b, 0x82, 0x80, 0x01, 'L', 'S', 0x1c

/* tells whether the co-installer has been called */
#define UMDF1_KEY "Software\\LswUmdf1"

/* DriverCLSID of the drivers in one DLL: {3b5a52a1-6d41-4e4a-9c59-0e1d3a2b7721}, ...22} and ...23} */
#define UMDF1_DRIVER	UMDF_GUID(0x21)
#define UMDF1_FILTER	UMDF_GUID(0x22)
#define UMDF1_USB	UMDF_GUID(0x23)

/* "Synchronized" in the device's key of the registry: the callbacks of the device are never called at the same time */

struct umdf1_seen {
	ULONG canceled_on_queue;	/* requests that were canceled while they waited */
	ULONG canceled;			/* IRequestCallbackCancel */
	ULONG flushes, queries, sets;
	ULONG query_class, set_class;
	ULONG query_size, set_size;
	ULONGLONG position;		/* that was set */
	ULONG io_stops, io_resumes;
};

struct umdf1_params {
	ULONG options, sharing, attributes, access; /* of the last file that was opened */
	ULONG read_size, read_key;
	ULONGLONG read_offset;
	ULONG write_size, write_key;
	ULONGLONG write_offset;
	ULONG is_32bit, pid, initiator;
	ULONG mode, from_driver, io_type;
};

/* An interface of the device that the driver itself watches as if it were of another one. */
#define UMDF1_REMOTE	UMDF_GUID(0x24)

enum umdf1_remote {
	UMDF1_REMOTE_LOOK, UMDF1_REMOTE_ENABLE, UMDF1_REMOTE_POST, UMDF1_REMOTE_DISABLE
};

struct umdf1_remotes {
	struct report report;
	ULONG arrivals, events, removals, cleanups;
};

/* the USB driver */
enum umdf1_idle {
	UMDF1_IDLE_LOOK, UMDF1_IDLE_SLEEP, UMDF1_IDLE_STAY_AWAKE, UMDF1_IDLE_SLEEP_AGAIN
};

struct umdf1_power {
	ULONG entries, exits, state;	/* OnD0Entry, OnD0Exit, what the last of them has got: */
#define UMDF1_D2	3
#define UMDF1_D3_FINAL	5
	ULONG armed, disarmed, woken;
};

#endif
