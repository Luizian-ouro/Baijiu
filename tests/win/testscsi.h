/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What scsi.c and its SCSI adapter, testscsi.c, tell each other */
#ifndef TESTSCSI_H
#define TESTSCSI_H

#define TESTSCSI_TARGETS 3
#define TESTSCSI_LUNS    2
#define TESTSCSI_DATA    0x8000

#define TESTSCSI_SIGNATURE "LSWSCSI"

/* the data of IOCTL_SCSI_MINIPORT, in both directions */
struct testscsi_command {
	SRB_IO_CONTROL header;	/* the code is one of the following */
	ULONG target;
	ULONG lun;
	union {
		struct {
			ULONG cdrom;
			ULONG sector_size;
			ULONG sectors;
		} plug;
		struct {
			ULONG offset;
			ULONG size;
			UCHAR data[TESTSCSI_DATA];
		} put;
		struct {
			ULONG opcode;	/* of the commands that are going to have an error */
			ULONG count;
			ULONG kind;	/* TESTSCSI_ERROR_... */
		} error;
		struct {
			ULONG mode;	/* TESTSCSI_AT_ONCE... */
			ULONG several;	/* ask for more requests to the same unit while it has some */
		} mode;
		struct {
			ULONG legacy;		/* found without the PnP manager */
			ULONG adapters;		/* of this driver */
			ULONG find_adapter;
			ULONG initialize;
			ULONG start_io;
			ULONG timer;
			ULONG at_once;		/* most commands of one unit at the same time */
			ULONG bus_resets;
			ULONG senses;		/* REQUEST SENSE */
			ULONG report_luns;
			ULONG tagged;
			ULONG largest;		/* transfer */
			ULONG not_wanted;	/* requests that the driver hadn't asked for */
			ULONG not_locked;	/* two of its functions at the same time */
			ULONG bad_srbs;		/* requests that ScsiPortGetSrb() doesn't find, wrong extensions... */
			ULONG others;		/* functions that the driver doesn't know */
			char  argument[64];	/* the string for HwFindAdapter */
		} counts;
	} u;
};

enum {
	TESTSCSI_PLUG = 1,
	TESTSCSI_UNPLUG,
	TESTSCSI_PUT,		/* bytes onto a disk or disc */
	TESTSCSI_ERROR,
	TESTSCSI_MODE,
	TESTSCSI_COUNTS,	/* and start again from 0 */
	TESTSCSI_FUNCTIONS,	/* the result is the line of the first one that has failed */
};

enum {
	TESTSCSI_AT_ONCE,	/* in HwStartIo */
	TESTSCSI_TIMER,		/* in the timer routine */
	TESTSCSI_THREAD,	/* in a thread, which isn't allowed, but common */
};

enum {
	TESTSCSI_ERROR_BUSY = 1,
	TESTSCSI_ERROR_MEDIUM,		/* unreadable sector */
	TESTSCSI_ERROR_LOST,		/* the command never ends */
};

#endif
