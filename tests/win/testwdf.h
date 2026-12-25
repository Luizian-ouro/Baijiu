/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What wdf.c, testwdf.c and testwdfpnp.c say to each other. */
#ifndef TESTWDF_H
#define TESTWDF_H

#include "testdrv.h"

#define IOCTL_WDF_ECHO		TESTDRV_CTL(20, METHOD_BUFFERED)	/* out = ~in */
#define IOCTL_WDF_DIRECT	TESTDRV_CTL(21, METHOD_OUT_DIRECT)	/* adds 1 to every byte of the output */
#define IOCTL_WDF_NEITHER	TESTDRV_CTL(22, METHOD_NEITHER)		/* out = in + 1, bytes */
#define IOCTL_WDF_PARK		TESTDRV_CTL(23, METHOD_BUFFERED)	/* waits in a manual queue */
#define IOCTL_WDF_RELEASE	TESTDRV_CTL(24, METHOD_BUFFERED)	/* completes one; out: ULONG left */
#define IOCTL_WDF_CANCELABLE	TESTDRV_CTL(25, METHOD_BUFFERED)	/* until it is canceled */
#define IOCTL_WDF_SEQUENTIAL	TESTDRV_CTL(26, METHOD_BUFFERED)	/* out: struct sequence */
#define IOCTL_WDF_FILE		TESTDRV_CTL(27, METHOD_BUFFERED)	/* out: struct file_info */
#define IOCTL_WDF_LATER		TESTDRV_CTL(28, METHOD_BUFFERED)	/* in: ULONG ms, completed by a timer */

/* testwdfpnp.sys */
#define IOCTL_WDF_PNP_STATE	TESTDRV_CTL(40, METHOD_BUFFERED)	/* out: struct pnp_state; does not wake the device */
#define IOCTL_WDF_PNP_WAKE	TESTDRV_CTL(41, METHOD_BUFFERED)	/* out: the same, with the device in D0 */
#define IOCTL_WDF_PNP_PLUG	TESTDRV_CTL(42, METHOD_BUFFERED)	/* in: ULONG serial number */
#define IOCTL_WDF_PNP_UNPLUG	TESTDRV_CTL(43, METHOD_BUFFERED)	/* in: ULONG serial number */
#define IOCTL_WDF_PNP_SERIAL	TESTDRV_CTL(44, METHOD_BUFFERED)	/* of a child; out: ULONG serial number */
#define IOCTL_WDF_PNP_WAIT	TESTDRV_CTL(45, METHOD_BUFFERED)	/* of a child; until it is unplugged */
#define IOCTL_WDF_PNP_BREAK	TESTDRV_CTL(46, METHOD_BUFFERED)	/* of a child; it fails from now on */

/* the number of the request, and how many others were being handled with it */
struct sequence {
	ULONG number, others;
};

struct file_info {
	ULONG ioctls;			/* with this handle */
	ULONG created, cleaned, closed;	/* of all handles */
	WCHAR name[32];
};

/* how often the callbacks ran */
struct pnp_state {
	ULONG prepared, released;	/* EvtDevicePrepareHardware, EvtDeviceReleaseHardware */
	ULONG d0_entries, d0_exits;	/* since then */
	ULONG io_started, io_suspended, io_restarted;	/* self-managed I/O */
	ULONG powered;			/* in D0 now */
	ULONG children_created, children_gone;
	struct report report;
};

#endif
