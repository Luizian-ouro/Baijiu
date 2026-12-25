/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What registry.c and testreg.c say to each other. */
#ifndef TESTREG_H
#define TESTREG_H

/* The callbacks look only at this key and those below it.  What they do with a key or a value
 * depends on its name. */
#define REG_ROOT		L"\\REGISTRY\\MACHINE\\SYSTEM\\lswreg"

/* and at a hive with this name, which cannot be loaded there; here REG_HIVES is left out of names */
#define REG_HIVES		L"\\REGISTRY\\MACHINE\\"
#define REG_HIVE		L"lswreghive"

/* in this order the callbacks get an operation */
#define REG_HIGH_ALTITUDE	L"385100.5"
#define REG_LOW_ALTITUDE	L"99100"

/*
 * keys, by the last part of their names:
 *	deny		cannot be created or opened
 *	lowdeny		the same, but only the low callback thinks so
 *	bypass		the high callback opens "real" instead, before the operation
 *	missing		the same after the operation has failed
 *	postfail	fails after the operation
 *	keep		cannot be deleted or renamed
 *	ctx...		the callbacks attach something to every handle of it
 *	slow		it takes a while to query a value
 * values:
 *	readonly	cannot be set
 *	swallow		setting it does nothing
 *	doubled		the high callback sets twice the number
 *	virtual		has VIRTUAL_VALUE, but doesn't exist
 *	changed		every byte is inverted when it is read
 *	postfail	set, but the program gets an error
 *	keep		cannot be deleted
 */
#define VIRTUAL_VALUE		0x12345678
#define POSTFAIL_STATUS		0xc000007fL	/* STATUS_DISK_FULL */

#define REG_IOCTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_REGISTER		REG_IOCTL(0)	/* ULONG: which callback */
#define IOCTL_UNREGISTER	REG_IOCTL(1)	/* ULONG */
#define IOCTL_LOG		REG_IOCTL(2)	/* struct entry[]; they are deleted */
#define IOCTL_REPORT		REG_IOCTL(3)	/* struct report */
#define IOCTL_COUNTS		REG_IOCTL(4)	/* struct counts */
#define IOCTL_KERNEL		REG_IOCTL(5)	/* use the registry in the driver */

struct report {
	ULONG checks, failures;
	char text[4000];
};

struct entry {
	UCHAR class;		/* REG_NOTIFY_CLASS */
	UCHAR low;		/* the low callback */
	UCHAR other;		/* by another program than the one that has opened the device */
	UCHAR context;		/* there is something attached to the key */
	ULONG status;		/* afterwards */
	ULONG access;
	ULONG type;		/* or information class */
	ULONG size;
	ULONG index;
	ULONG disposition;
	WCHAR key[40];		/* after REG_ROOT */
	WCHAR name[40];		/* of a value, or a new name */
};

struct counts {
	ULONG contexts[2], cleanups[2];
	ULONG calls;		/* operations between the two calls for them */
	ULONG operations;
};

#endif
