/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What stor.c and its virtual storage adapter, teststor.c, tell each other */
#ifndef TESTSTOR_H
#define TESTSTOR_H

#define TESTSTOR_TARGETS 3
#define TESTSTOR_LUNS    2

/* the data of IOCTL_MINIPORT_PROCESS_SERVICE_IRP, in both directions */
struct teststor_command {
	ULONG code;
	ULONG target;
	ULONG lun;
	ULONG result;		/* of the driver, 0 when it has done it */
	union {
		struct {
			ULONG cdrom;
			ULONG removable;
			ULONG read_only;
			ULONG sector_size;
			ULONG sectors;
			ULONG vpd;		/* tell more: names, limits, thin provisioning */
		} plug;
		struct {
			ULONG opcode;	/* of the commands that are going to have an error */
			ULONG after;	/* others that work first */
			ULONG count;
			ULONG kind;	/* TESTSTOR_ERROR_... */
		} error;
		struct {
			ULONG delay;	/* ms, 0: finish commands at once */
		} delay;
		struct {
			ULONG present;
		} medium;
		struct {
			ULONG find_adapter;
			ULONG passive;
			ULONG initialize;
			ULONG build_io;
			ULONG start_io;
			ULONG at_once;		/* most commands that were there at the same time */
			ULONG bus_resets;
			ULONG unit_resets;
			ULONG flushes;
			ULONG unmapped;		/* sectors */
			ULONG io_controls;
			ULONG units_started;
			ULONG units_removed;
			ULONG largest;		/* transfer */
			ULONG no_extension;	/* calls without the zeroed memory they should get */
			ULONG extended;		/* requests in a STORAGE_REQUEST_BLOCK */
			ULONG shutdowns;
		} counts;
	} u;
};

enum {
	TESTSTOR_PLUG = 1,
	TESTSTOR_UNPLUG,
	TESTSTOR_ERROR,
	TESTSTOR_DELAY,
	TESTSTOR_MEDIUM,
	TESTSTOR_COUNTS,	/* and start again from 0 */
	TESTSTOR_WAIT,		/* finished by the next TESTSTOR_WAKE */
	TESTSTOR_WAKE,
	TESTSTOR_PAUSE,		/* no commands until this comes again with a delay of 0 */
	TESTSTOR_FUNCTIONS,	/* the result is the line of the first one that has failed */
};

enum {
	TESTSTOR_ERROR_BUSY = 1,
	TESTSTOR_ERROR_ATTENTION,	/* bus reset */
	TESTSTOR_ERROR_MEDIUM,		/* unreadable sector */
	TESTSTOR_ERROR_LOST,		/* the command never ends */
	TESTSTOR_ERROR_ABORTED,
};

/* IOCTL_SCSI_MINIPORT: adds one to every byte */
#define TESTSTOR_SIGNATURE "LSWSTOR"
#define TESTSTOR_ADD_ONE   0x1234

#endif
