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

#define LSW_IOC_MAGIC	0xF7

#define LSW_IOC_VERSION		_IOR (LSW_IOC_MAGIC, 0x00, struct lsw_version_args)
#define LSW_IOC_WAIT		_IOWR(LSW_IOC_MAGIC, 0x01, struct lsw_wait_args)
#define LSW_IOC_CREATE_PORT	_IO  (LSW_IOC_MAGIC, 0x02)
#define LSW_IOC_CREATE_WAIT_PACKET	_IO  (LSW_IOC_MAGIC, 0x03)

#define LSW_IOC_OBJ_INFO	_IOR (LSW_IOC_MAGIC, 0x20, struct lsw_obj_info)
#define LSW_IOC_PORT_POST	_IOW (LSW_IOC_MAGIC, 0x21, struct lsw_packet)
#define LSW_IOC_PORT_REMOVE	_IOWR(LSW_IOC_MAGIC, 0x22, struct lsw_port_remove_args)
#define LSW_IOC_PORT_QUERY	_IOR (LSW_IOC_MAGIC, 0x23, __u32)
#define LSW_IOC_PORT_SHUTDOWN	_IO  (LSW_IOC_MAGIC, 0x24)
#define LSW_IOC_WAIT_PACKET_ASSOCIATE	_IOWR(LSW_IOC_MAGIC, 0x25, struct lsw_associate_args)
#define LSW_IOC_WAIT_PACKET_CANCEL	_IOWR(LSW_IOC_MAGIC, 0x26, __u32)

#endif /* _UAPI_LSW_H */
