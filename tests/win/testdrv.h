/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What driver.c and testdrv.c say to each other. */
#ifndef TESTDRV_H
#define TESTDRV_H

#define TESTDRV_CTL(n, method) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800 + (n), method, FILE_ANY_ACCESS)

#define IOCTL_SELF_TEST		TESTDRV_CTL(0, METHOD_BUFFERED)	/* out: struct report */
#define IOCTL_DIRECT		TESTDRV_CTL(1, METHOD_OUT_DIRECT) /* adds 1 to every byte of the output */
#define IOCTL_NEITHER		TESTDRV_CTL(2, METHOD_NEITHER)	/* in: struct pointers */
#define IOCTL_COPY		TESTDRV_CTL(3, METHOD_BUFFERED)	/* in: struct memory, MmCopyVirtualMemory */
#define IOCTL_ATTACH		TESTDRV_CTL(4, METHOD_BUFFERED)	/* in: struct memory, KeStackAttachProcess */
#define IOCTL_WATCH		TESTDRV_CTL(5, METHOD_BUFFERED)	/* in: ULONG on */
#define IOCTL_GET_EVENTS	TESTDRV_CTL(6, METHOD_BUFFERED)	/* out: struct event[] */
#define IOCTL_PROTECT		TESTDRV_CTL(7, METHOD_BUFFERED)	/* in: ULONG pid, or 0 */
#define IOCTL_PEND		TESTDRV_CTL(8, METHOD_BUFFERED)	/* completed by a timer after 100 ms */
#define IOCTL_PEND_FOREVER	TESTDRV_CTL(9, METHOD_BUFFERED)	/* until it is canceled */
#define IOCTL_PROCESS_INFO	TESTDRV_CTL(10, METHOD_BUFFERED) /* in: ULONG pid, out: struct process_info */
#define IOCTL_HARDWARE		TESTDRV_CTL(11, METHOD_BUFFERED) /* in, out: struct hardware */
#define IOCTL_READ_KEY		TESTDRV_CTL(12, METHOD_BUFFERED) /* in, out: struct key */
#define IOCTL_USER_BUFFER	TESTDRV_CTL(13, METHOD_BUFFERED) /* out: struct buffers */
#define IOCTL_LOAD_TWICE	TESTDRV_CTL(14, METHOD_BUFFERED) /* in: WCHAR service key[], out: struct load */
#define IOCTL_LOAD		TESTDRV_CTL(15, METHOD_BUFFERED) /* in: WCHAR service key[], out: ULONG status */
#define IOCTL_IN_DIRECT		TESTDRV_CTL(16, METHOD_IN_DIRECT) /* in: UCHAR first value, returns how many bytes count up */
#define IOCTL_WAIT		TESTDRV_CTL(17, METHOD_BUFFERED) /* in: struct wait, out: ULONG status; returns after that */
#define IOCTL_WAKE		TESTDRV_CTL(18, METHOD_BUFFERED) /* in: struct wait, out: ULONG number of those that wait */
#define IOCTL_DETECT		TESTDRV_CTL(19, METHOD_BUFFERED) /* out: struct report; there is a device after that */
#define IOCTL_NOTIFIED		TESTDRV_CTL(20, METHOD_BUFFERED) /* out: struct notified, since the last time */
#define IOCTL_NOTHING		TESTDRV_CTL(21, METHOD_BUFFERED) /* succeeds if the driver gets no buffer */
#define IOCTL_NOTHING_DIRECT	TESTDRV_CTL(22, METHOD_OUT_DIRECT) /* the same */
#define IOCTL_SECURE		TESTDRV_CTL(23, METHOD_BUFFERED) /* in, out: struct secure */

/* The driver has asked for neither buffers nor MDLs, so it gets the addresses of the program.  What is
 * written to it starts with the address, and all but these 8 bytes are said to be written.  Of what is
 * read, the first half counts up from the position.  A write also sets this event, a read resets it. */
#define TESTDRV_EVENT L"LswTestEvent"

struct report {
	ULONG checks, failures;
	char text[4000];
};

/* what the driver has been told about devices */
struct notified {
	ULONG arrivals, removals;	/* interfaces */
	ULONG queries, cancels, completes; /* its own device */
	ULONG custom, other;
	ULONG surprise_irps, remove_irps;
};

/* {5f8a3f0e-2f0d-4a51-9a4e-0c5f6b1d7e21}: the interface of the detected device */
#define TESTDRV_INTERFACE { 0x5f8a3f0e, 0x2f0d, 0x4a51, { 0x9a, 0x4e, 0x0c, 0x5f, 0x6b, 0x1d, 0x7e, 0x21 } }

#define WAIT_EVENTS 16
enum { WAIT_KERNEL, WAIT_ALERTABLE, WAIT_DELAY, WAIT_PUSH_LOCK, WAKE_COUNT, WAKE_LOCK, WAKE_UNLOCK,
       SLOW_CLOSE, /* of the file used for this */ CLOSE_OVERLAPS };

struct wait {
	ULONG how;
	ULONG event;
};

/* reads *in, writes *in + 1 to *out */
struct pointers {
	ULONGLONG in, out;
};

/* writes both addresses of the output, and "direct" to the program's memory */
struct buffers {
	ULONGLONG user, system;
	ULONG direct;
};

/* every ULONG in [address, address + size) gets "add" added */
struct memory {
	ULONGLONG address;
	ULONG pid, size, add;
};

/* opens the key "Parameters" of the driver's service and reads "value" */
struct key {
	ULONG attributes, access;
	ULONG open, query, value;	/* two statuses */
};

/* a second device, with security */
enum { SECURE_NONE, SECURE_CREATE, /* IoCreateDeviceSecure */ SECURE_LATER, /* what it consists of on Windows */ SECURE_UNNAMED };

struct secure {
	ULONG how, characteristics;
	WCHAR sddl[200];
	ULONG use_class;
	GUID class;
	/* statuses, the last two of ZwOpenFile in the driver */
	ULONG create, open, forced_open;
	ULONG type, exclusive;
	WCHAR name[40];
};

/* statuses of two threads that load a driver at once, and what happens then */
struct load {
	ULONG first, second, again, unload;
	ULONG ready;	/* how many of the two have found its device afterwards */
};

enum event_type { EV_PROCESS_START, EV_PROCESS_EXIT, EV_THREAD_START, EV_THREAD_EXIT, EV_IMAGE };

struct event {
	ULONG type, pid, other;		/* parent, or thread */
	ULONGLONG base;
	WCHAR name[100], command[100];
};

struct process_info {
	ULONGLONG peb, base;
	ULONG exists, wow64;
	char name[16];
};

enum hardware_op {
	HW_MSR_READ, HW_MSR_WRITE,
	HW_PORT_READ, HW_PORT_WRITE, HW_PORT_STRING,
	HW_PCI_READ, HW_PCI_WRITE,	/* address: slot number << 16 | offset */
	HW_MAP_READ, HW_MAP_WRITE,
};

struct hardware {
	ULONG op, size;
	ULONGLONG address, value;
	ULONG status;
};

/* processes whose command line has this are not allowed to start */
#define FORBIDDEN L"forbidden-by-driver"

#endif
