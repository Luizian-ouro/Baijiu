/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What umdf.c and testumdf.c say to each other. */
#ifndef TESTUMDF_H
#define TESTUMDF_H

#include "testdrv.h"

#define IOCTL_UMDF_STATE	TESTDRV_CTL(60, METHOD_BUFFERED)	/* out: struct umdf_state */
#define IOCTL_UMDF_ECHO		TESTDRV_CTL(61, METHOD_BUFFERED)	/* out = ~in */
#define IOCTL_UMDF_DIRECT	TESTDRV_CTL(62, METHOD_OUT_DIRECT)	/* adds 1 to every byte of the output */
#define IOCTL_UMDF_IN_DIRECT	TESTDRV_CTL(63, METHOD_IN_DIRECT)	/* in: a byte; returns how often it is there */
#define IOCTL_UMDF_NEITHER	TESTDRV_CTL(64, METHOD_NEITHER)		/* out = in + 1, bytes */
#define IOCTL_UMDF_PARK		TESTDRV_CTL(65, METHOD_BUFFERED)	/* waits in a manual queue */
#define IOCTL_UMDF_RELEASE	TESTDRV_CTL(66, METHOD_BUFFERED)	/* completes one; out: ULONG left */
#define IOCTL_UMDF_LATER	TESTDRV_CTL(67, METHOD_BUFFERED)	/* in: ULONG ms, a timer and a work item */
#define IOCTL_UMDF_FILE		TESTDRV_CTL(68, METHOD_BUFFERED)	/* out: struct umdf_file */
#define IOCTL_UMDF_IMPERSONATE	TESTDRV_CTL(69, METHOD_BUFFERED)	/* in: ULONG level, out: struct umdf_client */
#define IOCTL_UMDF_EVENT	TESTDRV_CTL(70, METHOD_BUFFERED)	/* in: data of the event for programs */
#define IOCTL_UMDF_TARGET	TESTDRV_CTL(71, METHOD_BUFFERED)	/* in: WCHAR path[], out: struct report */
#define IOCTL_UMDF_FILTER	TESTDRV_CTL(72, METHOD_BUFFERED)	/* of the filter; out: struct umdf_filter */

/* {3b5a52a1-6d41-4e4a-9c59-0e1d3a2b7711} and others */
#define UMDF_GUID(n) { 0x3b5a52a1, 0x6d41, 0x4e4a, { 0x9c, 0x59, 0x0e, 0x1d, 0x3a, 0x2b, 0x77, (n) } }
#define UMDF_INTERFACE	UMDF_GUID(0x11)
#define UMDF_EVENT	UMDF_GUID(0x12)
#define UMDF_CLASS	UMDF_GUID(0x13)
#define UMDF_PROPERTIES	UMDF_GUID(0x14)	/* 2: of the device, 3: of its interface, both strings */

#define UMDF_LINK	L"\\DosDevices\\Global\\LswUmdfTest"

/* While this key is there, the driver adds a letter to its value "Events" for each callback:
 * Surprise removal, d0 eXit, Release hardware, file Cleanup, cLose, Device destroyed */
#define UMDF_EVENTS	"SOFTWARE\\LswUmdfTest"

struct umdf_state {
	ULONG size;
	ULONG pid;
	ULONG version, client_is_newer;
	ULONG function_count, structure_count;
	ULONG prepared, released;	/* EvtDevicePrepareHardware, EvtDeviceReleaseHardware */
	ULONG d0_entries, d0_exits;
	ULONG io_started;
	ULONG created, cleaned, closed;	/* files */
	ULONG timers;			/* of a periodic timer */
	WCHAR data_directory[MAX_PATH], device_directory[MAX_PATH];
	struct report report;
};

struct umdf_file {
	ULONG ioctls;			/* with this handle */
	WCHAR name[32];
};

struct umdf_client {
	ULONG status;
	ULONG calls;
	ULONG level;			/* of the thread's token */
	ULONG after;			/* there is a token when it is over */
	ULONG pid;
	WCHAR user[64];
};

struct umdf_filter {
	ULONG passed;			/* requests that the filter has sent on */
	ULONG echo;			/* what the driver below made of the test value 0x12345678 */
	ULONG created;			/* status of a file of the filter itself */
	struct umdf_file file;		/* which is this one for the driver */
	struct report report;
};

#endif
