/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What filter.c and testflt.c say to each other. */
#ifndef TESTFLT_H
#define TESTFLT_H

#define FLT_PORT_NAME		L"\\LswFltPort"
#define FLT_ALTITUDE		L"385777"
#define FLT_SECOND_ALTITUDE	L"370777"

/* The filter looks only at files in directories with this name.  What it does with a file
 * depends on how the name of the file starts. */
#define FLT_DIR			L"\\lswflt\\"

enum behaviour {
	B_NONE,
	B_DENY,		/* cannot be opened */
	B_NOEXEC,	/* cannot be opened for execution */
	B_REDIRECT,	/* is target.txt */
	B_XOR,		/* on the disk, every byte is xor'ed with XOR_KEY */
	B_VIRTUAL,	/* has VIRTUAL_SIZE bytes that the filter makes up */
	B_KEEP,		/* cannot be renamed or deleted */
	B_SCAN,		/* the program decides whether it can be opened */
	B_PEND,		/* reads are held back for a while */
	B_WORKER,	/* reads are held back, and completed by a worker */
	B_SYNC,		/* the filter wants to be called in the same thread afterwards */
	B_NOMAP,	/* cannot be mapped */
	B_SIZE,		/* pretends to have FAKE_SIZE bytes */
	B_HIDDEN,	/* isn't in the list of files */
	B_NOTARGET,	/* nothing can be renamed to this */
	B_FAIL,		/* closed again after it has been opened */
	B_SHORT,	/* reads get half of what they ask for */
	B_LOCKS,	/* the filter keeps the locks itself */
	B_WAIT,		/* reads wait until somebody cancels them */
	B_QUEUE,	/* reads are queued until the program says CMD_RELEASE */
	B_ECP,		/* one instance tells the next one something about the new file */
	B_SLOW,		/* it takes a while until it is closed, with a lock */
	B_BELOW,	/* the second instance says that it is target.txt */
	B_LATE,		/* like B_WORKER, but the worker is the first to look at the buffer; for both instances */
	B_SWAPPED,	/* like B_XOR, but the second instance takes HELD_TIME for each read or write; for directories,
			 * the filter wants to have the changes in a buffer of its own */
	B_COUNT
};

#define BEHAVIOURS \
	L"", L"deny", L"noexec", L"redirect", L"xor", L"virtual", L"keep", L"scan", L"pend", L"worker", \
	L"sync", L"nomap", L"size", L"hidden", L"notarget", L"fail", L"short", \
	L"locks", L"wait", L"queue", L"ecp", L"slow", L"below", L"late", L"swapped"

#define ECP_VALUE	0x12345678

#define SLOW_SIZE	5	/* reads of that many bytes take a while with B_SLOW */
#define HELD_TIME	1000	/* ms */
#define XOR_KEY		0x5a
#define VIRTUAL_SIZE	3000
#define VIRTUAL_BYTE(offset) ((UCHAR)((offset) * 7 + 3))
#define FAKE_SIZE	0x123456789LL

/* the filter tells programs that wait for changes in a "virtual" directory that this has been added */
#define VIRTUAL_CHANGE	L"made up"

/* answered by the filter: every byte of the input is inverted */
#define FSCTL_LSW_INVERT CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0xe77, METHOD_BUFFERED, FILE_ANY_ACCESS)

enum command_code {
	CMD_REPORT,	/* struct report */
	CMD_LOG,	/* struct entry[]; they are deleted */
	CMD_KERNEL_IO,	/* work with a file in the driver; path is its directory */
	CMD_COUNTS,	/* struct counts */
	CMD_RELEASE,	/* go on with the operations in the queue */
	CMD_GENERATED,	/* work with a file in the driver, below the instance number param; path is its directory */
	CMD_REFUSE	/* fails with STATUS_ACCESS_DENIED */
};

struct command {
	ULONG code;
	ULONG watched;		/* another process to look at */
	ULONG param;
	WCHAR path[260];
};

struct report {
	ULONG checks, failures;
	char text[4000];
};

struct entry {
	UCHAR major, minor, post, instance;
	ULONG flags;		/* OperationFlags */
	ULONG status;		/* afterwards */
	ULONG access;		/* or information class, or control code */
	ULONG length;
	ULONGLONG offset;
	ULONGLONG information;
	ULONG generated;	/* by a driver */
	WCHAR name[60];		/* after FLT_DIR */
	WCHAR target[60];
};

struct counts {
	ULONG setups, teardown_starts, teardowns;
	ULONG contexts[3], cleanups[3];	/* instances, streams, handles */
	ULONG disconnects;
	ULONG synchronized;
	ULONG locks, unlocks;		/* that have been completed, or gone at the end */
	ULONG canceled, queued, drained;
	ULONG ecps, ecp_cleanups, acknowledged;
	ULONG swapped, swapped_back, held;
	ULONG slow_closes, slow_reads, slow_requests, reentered;	/* requests of a thread that is still closing a file */
};

/* the filter asks whether this is good */
struct question {
	ULONG length;
	UCHAR data[64];
	WCHAR name[60];
};

struct answer {
	ULONG good;
};

struct connect {
	ULONG magic;
	ULONG pid;
};
#define CONNECT_MAGIC 0x4c535746

#endif
