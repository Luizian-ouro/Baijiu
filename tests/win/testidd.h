/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What idd.c and testidd.c say to each other. */
#ifndef TESTIDD_H
#define TESTIDD_H

#include "testdrv.h"

#define IOCTL_IDD_STATE		TESTDRV_CTL(80, METHOD_BUFFERED)	/* out: struct idd_state */
#define IOCTL_IDD_CONNECT	TESTDRV_CTL(81, METHOD_BUFFERED)	/* in: ULONG connector */
#define IOCTL_IDD_DISCONNECT	TESTDRV_CTL(82, METHOD_BUFFERED)	/* in: ULONG connector */
#define IOCTL_IDD_MODES		TESTDRV_CTL(83, METHOD_BUFFERED)	/* in: ULONG connector, which gets one more mode */
#define IOCTL_IDD_PIXELS	TESTDRV_CTL(84, METHOD_BUFFERED)	/* in: ULONG connector, out: struct idd_pixels */
#define IOCTL_IDD_ABANDON	TESTDRV_CTL(85, METHOD_BUFFERED)	/* in: ULONG connector, deletes its swap chain */

/* {3b5a52a1-6d41-4e4a-9c59-0e1d3a2b7721} */
#define IDD_INTERFACE { 0x3b5a52a1, 0x6d41, 0x4e4a, { 0x9c, 0x59, 0x0e, 0x1d, 0x3a, 0x2b, 0x77, 0x21 } }

#define IDD_MONITORS	2	/* the first one has an EDID and Direct3D surfaces, the other one has neither */

struct idd_monitor {
	ULONG connected;
	ULONG target_id;
	LUID luid;		/* of the adapter for the system */
	ULONG active;		/* what the system has set last */
	ULONG width, height, frequency, denominator;
	ULONG commits;		/* EvtIddCxAdapterCommitModes with a change of this monitor */
	ULONG assigned, unassigned;	/* swap chains */
	ULONG frames;		/* with new contents, and those that are only repeated */
	ULONG repeated;
	ULONG frame_width, frame_height;
	RECT dirty;		/* of the last frame with new contents */
	ULONG dirty_count;
};

struct idd_state {
	ULONG size;
	ULONG pid;
	ULONG version;		/* of IddCx */
	ULONG ready;		/* EvtIddCxAdapterInitFinished */
	struct idd_monitor monitors[IDD_MONITORS];
	struct report report;
};

struct idd_pixels {
	ULONG frame;
	ULONG width, height;
	ULONG data[1280 * 800];
};

#endif
