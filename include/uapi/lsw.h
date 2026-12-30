/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * LSW - Linux Subsystem for Windows
 * Kernel <-> user ABI for /dev/lsw.
 *
 * /dev/lsw is a strict superset of mainline /dev/ntsync: every NTSYNC_IOC_*
 * request below has the same number, layout and semantics, so a client written
 * for ntsync works unmodified.  Everything prefixed LSW_ is an extension.
 */
#ifndef _UAPI_LSW_H
#define _UAPI_LSW_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* ------------------------------------------------------------------ */
/* ntsync-compatible part                                              */
/* ------------------------------------------------------------------ */
#ifndef NTSYNC_IOC_CREATE_SEM

struct ntsync_sem_args {
	__u32 count;
	__u32 max;
};

struct ntsync_mutex_args {
	__u32 owner;
	__u32 count;
};

struct ntsync_event_args {
	__u32 manual;
	__u32 signaled;
};

#define NTSYNC_WAIT_REALTIME	0x1

struct ntsync_wait_args {
	__u64 timeout;
	__u64 objs;
	__u32 count;
	__u32 index;
	__u32 flags;
	__u32 owner;
	__u32 alert;
	__u32 pad;
};

#define NTSYNC_MAX_WAIT_COUNT 64

#define NTSYNC_IOC_CREATE_SEM		_IOW ('N', 0x80, struct ntsync_sem_args)
#define NTSYNC_IOC_SEM_RELEASE		_IOWR('N', 0x81, __u32)
#define NTSYNC_IOC_WAIT_ANY		_IOWR('N', 0x82, struct ntsync_wait_args)
#define NTSYNC_IOC_WAIT_ALL		_IOWR('N', 0x83, struct ntsync_wait_args)
#define NTSYNC_IOC_CREATE_MUTEX		_IOW ('N', 0x84, struct ntsync_mutex_args)
#define NTSYNC_IOC_MUTEX_UNLOCK		_IOWR('N', 0x85, struct ntsync_mutex_args)
#define NTSYNC_IOC_MUTEX_KILL		_IOW ('N', 0x86, __u32)
#define NTSYNC_IOC_CREATE_EVENT		_IOW ('N', 0x87, struct ntsync_event_args)
#define NTSYNC_IOC_EVENT_SET		_IOR ('N', 0x88, __u32)
#define NTSYNC_IOC_EVENT_RESET		_IOR ('N', 0x89, __u32)
#define NTSYNC_IOC_EVENT_PULSE		_IOR ('N', 0x8a, __u32)
#define NTSYNC_IOC_SEM_READ		_IOR ('N', 0x8b, struct ntsync_sem_args)
#define NTSYNC_IOC_MUTEX_READ		_IOR ('N', 0x8c, struct ntsync_mutex_args)
#define NTSYNC_IOC_EVENT_READ		_IOR ('N', 0x8d, struct ntsync_event_args)

#endif /* NTSYNC_IOC_CREATE_SEM */

/* ------------------------------------------------------------------ */
/* LSW extensions                                                      */
/* ------------------------------------------------------------------ */
#define LSW_ABI_VERSION		1

#define LSW_FEAT_ARENA		(1u << 0)	/* shared state words, mmap at 0 */
#define LSW_FEAT_PORTS		(1u << 1)	/* I/O completion ports */
#define LSW_FEAT_SIGNAL_WAIT	(1u << 2)	/* one-call SignalObjectAndWait */
#define LSW_FEAT_SYSCALL	(1u << 3)	/* signal-free raw NT syscalls */
#define LSW_FEAT_WAIT_PACKETS	(1u << 4)	/* waits that end in a port */
#define LSW_FEAT_CALLS		(1u << 5)	/* calls to a server process */
#define LSW_FEAT_TIMERS		(1u << 6)	/* waitable timers */
#define LSW_FEAT_ABANDON	(1u << 7)	/* LSW_IOC_ABANDON */
#define LSW_FEAT_BIND		(1u << 8)	/* LSW_IOC_BIND */
#define LSW_FEAT_CALL_FDS	(1u << 9)	/* files that come with replies */
#define LSW_FEAT_HANDLES	(1u << 10)	/* LSW_IOC_CREATE_HANDLE */
#define LSW_FEAT_LATE_CLOSE	(1u << 11)	/* LSW_CALL_CLOSE */

struct lsw_version_args {
	__u32 abi;
	__u32 features;
	__u64 arena_size;	/* bytes to map at offset 0 */
};

enum lsw_obj_type {
	LSW_OBJ_SEM	= 1,
	LSW_OBJ_MUTEX	= 2,
	LSW_OBJ_EVENT	= 3,
	LSW_OBJ_PORT	= 4,
	LSW_OBJ_WAIT_PACKET = 5,
};

/*
 * Shared state.
 *
 * Each object owns one slot in an arena that every process holding the
 * instance fd can map.  While LSW_STATE_KERNEL is clear, user space owns the
 * word and may change it with a 64-bit compare-and-swap; no system call is
 * needed for an uncontended operation.  The kernel sets LSW_STATE_KERNEL when
 * it works on the object and leaves it set for as long as somebody is queued
 * on it, which forces everyone else onto the ioctl path.  Nothing in the arena
 * is trusted by the kernel: a process scribbling over it can only confuse
 * processes that already share its instance.
 *
 * The rest of the word stays readable while LSW_STATE_KERNEL is set: it holds
 * the state as of the last completed kernel operation.
 *
 *   event      [31:0] 0/1 signaled
 *   semaphore  [31:0] count
 *   mutex      [31:0] recursion count, [61:32] owner, [62] abandoned
 *   port       [31:0] queue depth (informational; always kernel owned)
 */
#define LSW_STATE_KERNEL	(1ull << 63)
#define LSW_STATE_ABANDONED	(1ull << 62)
#define LSW_STATE_OWNER_SHIFT	32
#define LSW_STATE_OWNER_MASK	0x3fffffffull
#define LSW_STATE_COUNT_MASK	0xffffffffull

struct lsw_slot {
	__u64 state;
	__u64 id;		/* never reused, unlike the slot itself */
	__u64 reserved[6];	/* one cache line per object */
};

#define LSW_NO_SLOT		0xffffffffu

struct lsw_obj_info {
	__u32 type;		/* enum lsw_obj_type */
	__u32 slot;		/* index into the arena or LSW_NO_SLOT */
	__u32 manual;		/* events */
	__u32 max;		/* semaphores */
};

#define LSW_WAIT_REALTIME	0x1	/* timeout is CLOCK_REALTIME */
#define LSW_WAIT_ALL		0x2
#define LSW_WAIT_SIGNAL		0x4	/* signal signal_fd first */

struct lsw_wait_args {
	__u64 timeout;		/* absolute ns; ~0 infinite; 0 poll */
	__u64 objs;		/* __s32 fds[count] */
	__u32 count;
	__u32 index;		/* out */
	__u32 flags;
	__u32 owner;
	__u32 alert;		/* event fd, 0 for none */
	__u32 signal_fd;	/* with LSW_WAIT_SIGNAL */
};

struct lsw_packet {
	__u64 key;
	__u64 value;
	__u64 information;
	__u32 status;
	__u32 pad;
};

struct lsw_port_remove_args {
	__u64 timeout;		/* as in lsw_wait_args */
	__u64 packets;		/* struct lsw_packet[max] */
	__u32 max;
	__u32 count;		/* out: may be less than there are */
	__u32 flags;		/* LSW_WAIT_REALTIME */
	__u32 alert;
	__u32 alerted;		/* out: woken by the alert event */
	__u32 pad;
};

/*
 * A wait completion packet waits for one object in place of a thread: once the
 * object is signaled the wait is satisfied, with the usual effect on the
 * object, and a packet is queued to a port.  From then on until that has been
 * removed from the port the wait packet cannot be used again (-EBUSY).
 * Mutexes need a thread to own them and are refused (-EOPNOTSUPP).  Closing a
 * wait packet cancels everything.
 */
struct lsw_associate_args {
	struct lsw_packet packet;	/* what to queue */
	__u32 port;			/* fd */
	__u32 target;			/* fd */
	__u32 signaled;			/* out: the target was signaled already */
	__u32 pad;
};

/* LSW_IOC_WAIT_PACKET_CANCEL takes a boolean, whether to take back a packet
 * that is in the port already, and returns one of these in its place. */
#define LSW_CANCEL_DONE		0
#define LSW_CANCEL_PENDING	1	/* signaled and not removed from the port */
#define LSW_CANCEL_NOT_IN_USE	2

/*
 * A timer (LSW_FEAT_TIMERS) is an event that also becomes signaled when its time
 * has come.  LSW_IOC_CREATE_TIMER takes a boolean, whether it is a manual reset
 * event; those have no period.  Setting it makes it nonsignaled first.
 *
 * A timer that has to do more than that, such as queueing an APC, belongs to a
 * server.  That reserves it: it then does not run, and whoever has not set
 * LSW_TIMER_OVERRIDE gets -EBUSY and is supposed to ask the server.
 */
#define LSW_TIMER_ABSOLUTE	0x1	/* due is CLOCK_REALTIME */
#define LSW_TIMER_OVERRIDE	0x2	/* also if it is reserved, which ends that */
#define LSW_TIMER_RESERVE	0x4	/* only stop it */

struct lsw_timer_args {
	__u64 due;		/* in ns; ~0 never */
	__u32 period;		/* in ms */
	__u32 flags;
	__u32 signaled;		/* out: whether it was */
	__u32 pad;
};

struct lsw_timer_info {
	__s64 remaining;	/* in ns, negative if it has expired */
	__u32 signaled;
	__u32 pad;
};

/*
 * Signal-free raw NT system calls (LSW_FEAT_SYSCALL).
 *
 * Windows code that contains a bare "syscall" instruction must not reach the
 * Linux system call table.  Arm Syscall User Dispatch on the thread so that
 * calls from Windows code are blocked, with the selector pointing at one of
 * these instead of at a plain byte:
 *
 *	prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON,
 *	      native_start, native_len, &desc.selector);
 *
 * The kernel then does not raise SIGSYS but behaves as if the instruction had
 * been "call dispatcher": it pushes the address of the next instruction and
 * continues at dispatcher with %rax and all argument registers intact; %rcx
 * and %r11 are clobbered as for any system call.  Without the module, or with
 * a different magic, the thread gets the usual SIGSYS.
 */
#define LSW_SYSCALL_MAGIC	0x4c4c4143534c4157ull

struct lsw_syscall_desc {
	__u8  selector;		/* SYSCALL_DISPATCH_FILTER_BLOCK */
	__u8  pad[7];
	__u64 magic;
	__u64 dispatcher;
};

/*
 * Calls to a server process (LSW_FEAT_CALLS).
 *
 * LSW_IOC_CREATE_SERVER returns a file for the server, which creates another
 * one, a channel, for each thread that is going to call it, and passes it on
 * over a socket.  LSW_IOC_CALL on a channel sends a request, which consists of
 * LSW_CALL_HEADER bytes and a variable amount of data, and returns when the
 * reply, of the same form, has arrived.  Signals don't make it fail: it is
 * restarted, with the same arguments, and continues to wait.  When the server
 * has gone away or has destroyed the channel, it fails with -EPIPE.
 *
 * Threads that wait for something else don't notice that the server has gone
 * away.  A process that can't do anything without it uses LSW_IOC_BIND
 * (LSW_FEAT_BIND) on one of its channels: it gets a SIGKILL then, unless the
 * server has destroyed this channel before.
 *
 * A reply can bring a file along (LSW_FEAT_CALL_FDS), which is then open in the
 * calling process, with close-on-exec set.  Both sides have to want that: the
 * caller sets LSW_CALL_FD, and the server names the file.  -EOPNOTSUPP tells
 * the server, before anything has been sent, that this caller doesn't, or that
 * it is not a regular file, directory, pipe, internet socket or object of this
 * module.  It has to use its socket then, as for everything else.
 */
#define LSW_CALL_HEADER		64
#define LSW_CALL_MAX_SIZE	0x10000		/* of request or reply, with the header */
#define LSW_CALL_MAX_VECS	8

struct lsw_call_vec {
	__u64 base;
	__u32 size;
	__u32 pad;		/* ignored */
};

#define LSW_CALL_SIGMASK	0x1		/* block signals in the meantime */
#define LSW_CALL_FD		0x2		/* there is a place for a file */
#define LSW_CALL_CLOSE		0x4		/* closes a handle, not together with LSW_CALL_FD */

#define LSW_NO_FD		(-1)
#define LSW_FD_LOST		(-2)	/* too many files are open, for example */

struct lsw_call_args {
	__u64 request;		/* LSW_CALL_HEADER bytes */
	__u64 vecs;		/* struct lsw_call_vec[count]: data of the request */
	__u64 reply;		/* LSW_CALL_HEADER bytes; may be the same as request */
	__u64 reply_data;
	__u32 reply_max;	/* size of reply_data; the rest is dropped */
	__u32 count;
	__u32 flags;
	union {
		__s32 fd;	/* with LSW_CALL_FD; set only if there is a file */
		__u32 close;	/* with LSW_CALL_CLOSE: number of the handle */
	};
	__u64 sigmask;		/* with LSW_CALL_SIGMASK */
};

/* LSW_IOC_CALL returns this if only reply_data could not be written to */
#define LSW_CALL_DATA_FAULT	1
/* and this if it was enough to take note of the handle to close; there is no reply */
#define LSW_CALL_CLOSED		2

struct lsw_channel_args {
	__u64 cookie;		/* comes with each request */
	__u32 id;		/* out */
	__u32 table;		/* of handles, or 0 */
};

#define LSW_SERVE_NOTHING	0	/* timeout or signal */
#define LSW_SERVE_REQUEST	1
#define LSW_SERVE_POLL		2	/* the file of LSW_IOC_SERVER_POLL is ready */

struct lsw_serve_args {
	__u64 cookie;		/* out */
	__u64 reply;		/* LSW_CALL_HEADER bytes */
	__u64 reply_data;
	__u64 request;		/* at least LSW_CALL_MAX_SIZE bytes */
	__u64 timeout;		/* relative, in ns; ~0 infinite */
	__u32 reply_size;	/* of reply_data */
	__u32 request_max;
	__u32 request_size;	/* out, with the header */
	__u32 id;		/* the channel to reply to, or 0; out: that of the request */
	__u32 event;		/* out: LSW_SERVE_* */
	__u32 reply_fd;		/* a file for the caller, plus 1; or 0 */
	/* the rest exists with LSW_FEAT_LATE_CLOSE only */
	__u64 closed;		/* struct lsw_closed[LSW_MAX_CLOSED] */
	__u32 closed_count;	/* out */
	__u32 late;		/* number of a handle to be closed late, or 0 */
};
#define LSW_SERVE_ARGS_SIZE0	64		/* without LSW_FEAT_LATE_CLOSE */

/*
 * Closing handles without waiting for the server (LSW_FEAT_LATE_CLOSE).
 *
 * Often nobody can tell whether a handle has been closed already or is going to
 * be before the server does anything else.  The server knows for which ones
 * that is so, and names them with the reply that brings them to the client, by
 * a number below LSW_MAX_LATE.  Only a process with a table of handles can have
 * such.  When a request to close one is made with LSW_CALL_CLOSE and its number,
 * LSW_IOC_CALL returns LSW_CALL_CLOSED at once.  For other handles, it is a
 * request like all others.
 *
 * What has been closed comes with everything that LSW_IOC_SERVER_SERVE returns,
 * and has been closed before that request was made.  When the server has been
 * told about its other file, and has looked what is ready there, it has to use
 * LSW_IOC_SERVER_GET_CLOSED before it does anything about it, because it may
 * have happened after a handle was closed.  LSW_IOC_SERVER_KEEP_HANDLE is for
 * when the server changes its mind.  Handles that have been closed before are
 * returned by the next LSW_IOC_SERVER_GET_CLOSED then.
 */
#define LSW_MAX_LATE		0x4000
#define LSW_MAX_CLOSED		128

struct lsw_closed {
	__u32 table;
	__u32 handle;		/* its number */
};

/*
 * Handles that a client makes without asking its server (LSW_FEAT_HANDLES).
 *
 * The server creates a table for each process, and names it when it creates the
 * channels of that process.  LSW_IOC_CREATE_HANDLE on one of these makes a
 * semaphore, mutex or event, an entry for it, whose index becomes the value of
 * the handle somehow, and a file descriptor.  LSW_IOC_CLOSE_HANDLE removes the
 * entry and closes a file descriptor.
 *
 * When the server is asked about a handle that it doesn't know, it takes it
 * with LSW_IOC_SERVER_TAKE_HANDLE.  It gets the object, and the handle belongs
 * to it: LSW_IOC_CLOSE_HANDLE has no effect any more, and returns
 * LSW_HANDLE_TAKEN, to tell that it is the server that has to close it.  The
 * index is not used again before LSW_IOC_SERVER_FREE_HANDLE.  The server can
 * reserve one that is not in use, for a handle that the process has inherited.
 */
#define LSW_MAX_HANDLES		0x00ffffff

struct lsw_handle_args {
	__u32 table;		/* only for the server */
	__u32 index;		/* out, except for LSW_IOC_SERVER_TAKE_HANDLE */
	__s32 fd;		/* out */
	__u32 access;		/* whatever the client says; not used here */
	__u32 type;		/* enum lsw_obj_type */
	__u32 count;		/* initial state of the object */
	__u32 param;		/* maximum of a semaphore, owner of a mutex, or if an event is a manual one */
	__u32 slot;		/* out: as in struct lsw_obj_info */
};

struct lsw_handle_close_args {
	__u32 index;
	__s32 fd;		/* to close, too, unless it is negative */
};

/* LSW_IOC_CLOSE_HANDLE returns this if the server has to do it; nothing is closed */
#define LSW_HANDLE_TAKEN	1

struct lsw_handle_id {
	__u32 table;
	__u32 index;
};

struct lsw_handle_count_args {
	__u32 table;
	__u32 semaphores;	/* out: how many the server doesn't know */
	__u32 mutexes;
	__u32 events;
};

#define LSW_IOC_MAGIC	0xF7

#define LSW_IOC_VERSION		_IOR (LSW_IOC_MAGIC, 0x00, struct lsw_version_args)
#define LSW_IOC_WAIT		_IOWR(LSW_IOC_MAGIC, 0x01, struct lsw_wait_args)
#define LSW_IOC_CREATE_PORT	_IO  (LSW_IOC_MAGIC, 0x02)
#define LSW_IOC_CREATE_WAIT_PACKET	_IO  (LSW_IOC_MAGIC, 0x03)
#define LSW_IOC_CREATE_SERVER	_IO  (LSW_IOC_MAGIC, 0x04)
#define LSW_IOC_CREATE_TIMER	_IOW (LSW_IOC_MAGIC, 0x05, __u32)
/* NTSYNC_IOC_MUTEX_KILL for all mutexes, also those that only waiting threads refer to */
#define LSW_IOC_ABANDON		_IOW (LSW_IOC_MAGIC, 0x06, __u32)

#define LSW_IOC_OBJ_INFO	_IOR (LSW_IOC_MAGIC, 0x20, struct lsw_obj_info)
#define LSW_IOC_PORT_POST	_IOW (LSW_IOC_MAGIC, 0x21, struct lsw_packet)
#define LSW_IOC_PORT_REMOVE	_IOWR(LSW_IOC_MAGIC, 0x22, struct lsw_port_remove_args)
#define LSW_IOC_PORT_QUERY	_IOR (LSW_IOC_MAGIC, 0x23, __u32)
#define LSW_IOC_PORT_SHUTDOWN	_IO  (LSW_IOC_MAGIC, 0x24)
#define LSW_IOC_WAIT_PACKET_ASSOCIATE	_IOWR(LSW_IOC_MAGIC, 0x25, struct lsw_associate_args)
#define LSW_IOC_WAIT_PACKET_CANCEL	_IOWR(LSW_IOC_MAGIC, 0x26, __u32)
#define LSW_IOC_TIMER_SET	_IOWR(LSW_IOC_MAGIC, 0x27, struct lsw_timer_args)
#define LSW_IOC_TIMER_CANCEL	_IOR (LSW_IOC_MAGIC, 0x28, __u32)	/* whether it is signaled */
#define LSW_IOC_TIMER_QUERY	_IOR (LSW_IOC_MAGIC, 0x29, struct lsw_timer_info)

/* on a server; the two without a structure take a number in place of a pointer */
#define LSW_IOC_SERVER_SERVE		_IOWR(LSW_IOC_MAGIC, 0x30, struct lsw_serve_args)
#define LSW_IOC_SERVER_POLL		_IO  (LSW_IOC_MAGIC, 0x31)	/* epoll fd to wait for as well */
#define LSW_IOC_SERVER_CREATE_CHANNEL	_IOWR(LSW_IOC_MAGIC, 0x32, struct lsw_channel_args)
#define LSW_IOC_SERVER_DESTROY_CHANNEL	_IO  (LSW_IOC_MAGIC, 0x33)	/* id */
#define LSW_IOC_SERVER_CREATE_TABLE	_IO  (LSW_IOC_MAGIC, 0x34)	/* returns its id */
#define LSW_IOC_SERVER_DESTROY_TABLE	_IO  (LSW_IOC_MAGIC, 0x35)	/* id */
#define LSW_IOC_SERVER_TAKE_HANDLE	_IOWR(LSW_IOC_MAGIC, 0x36, struct lsw_handle_args)
/* the same for the first one that it doesn't know, from this index on */
#define LSW_IOC_SERVER_TAKE_NEXT_HANDLE	_IOWR(LSW_IOC_MAGIC, 0x37, struct lsw_handle_args)
#define LSW_IOC_SERVER_RESERVE_HANDLE	_IOW (LSW_IOC_MAGIC, 0x40, struct lsw_handle_id)
#define LSW_IOC_SERVER_FREE_HANDLE	_IOW (LSW_IOC_MAGIC, 0x41, struct lsw_handle_id)
#define LSW_IOC_SERVER_COUNT_HANDLES	_IOWR(LSW_IOC_MAGIC, 0x42, struct lsw_handle_count_args)
/* takes struct lsw_closed[LSW_MAX_CLOSED], returns how many of them have been set */
#define LSW_IOC_SERVER_GET_CLOSED	_IO  (LSW_IOC_MAGIC, 0x43)
#define LSW_IOC_SERVER_KEEP_HANDLE	_IOW (LSW_IOC_MAGIC, 0x44, struct lsw_handle_id)
#define LSW_IOC_SERVER_KEEP_HANDLES	_IO  (LSW_IOC_MAGIC, 0x45)	/* of all tables */
#define LSW_IOC_SERVER_SERVE0		_IOC(_IOC_READ | _IOC_WRITE, LSW_IOC_MAGIC, 0x30, LSW_SERVE_ARGS_SIZE0)

/* on a channel */
#define LSW_IOC_CALL			_IOW (LSW_IOC_MAGIC, 0x38, struct lsw_call_args)
#define LSW_IOC_BIND			_IO  (LSW_IOC_MAGIC, 0x39)
#define LSW_IOC_CREATE_HANDLE		_IOWR(LSW_IOC_MAGIC, 0x3a, struct lsw_handle_args)
#define LSW_IOC_CLOSE_HANDLE		_IOW (LSW_IOC_MAGIC, 0x3b, struct lsw_handle_close_args)

#endif /* _UAPI_LSW_H */
