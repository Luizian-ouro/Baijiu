/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LSW_H
#define _LSW_H

#include <linux/atomic.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/percpu_counter.h>
#include <linux/refcount.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/version.h>

#include "../include/uapi/lsw.h"

#undef pr_fmt
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

/*
 * vm_flags_mod() and vm_flags_clear() came with the helpers that keep a
 * mapping's flags behind an accessor in 6.3.  Before that there was nothing
 * between the caller and the field, and setting it directly was the way.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 3, 0)
static inline void vm_flags_mod(struct vm_area_struct *vma, vm_flags_t add,
				vm_flags_t del)
{
	vma->vm_flags = (vma->vm_flags | add) & ~del;
}

static inline void vm_flags_clear(struct vm_area_struct *vma, vm_flags_t flags)
{
	vma->vm_flags &= ~flags;
}
#endif

#define LSW_SLOTS_PER_PAGE	(PAGE_SIZE / sizeof(struct lsw_slot))
#define LSW_ARENA_PAGES		(1u << 14)	/* 64 MiB, 1M objects */
#define LSW_MAX_SLOTS		(LSW_ARENA_PAGES * LSW_SLOTS_PER_PAGE)
#define LSW_CHUNK_PAGES		(PAGE_SIZE / sizeof(struct page *))
#define LSW_ARENA_CHUNKS	(LSW_ARENA_PAGES / LSW_CHUNK_PAGES)

/* What a user has in memory here that no file descriptor or process shows. */
struct lsw_user {
	struct list_head node;
	refcount_t ref;
	kuid_t uid;
	struct percpu_counter bytes;
};

/* One open of /dev/lsw: a private namespace of objects, like an ntsync fd. */
struct lsw_inst {
	struct kref ref;

	/*
	 * Serialises everything that has to look at several objects at once.
	 * Lock order: all_lock, then any number of obj->lock.  Nobody who
	 * holds only an obj->lock ever waits for all_lock, so the order in
	 * which obj->locks are taken under it is irrelevant.  Timers expire in
	 * softirqs, so all of them are taken with those disabled.
	 */
	spinlock_t all_lock;

	struct lsw_user *user;
	struct mutex mutants_lock;	/* the list, not what is in it */
	struct list_head mutants;
	struct mutex arena_lock;	/* allocation of arena pages */
	struct ida slots;
	atomic64_t last_id;		/* of an object with a slot */
	struct page **arena[LSW_ARENA_CHUNKS];	/* LSW_CHUNK_PAGES each */
};

struct lsw_wpkt;
struct lsw_timer;

struct lsw_msg {
	struct list_head node;
	struct lsw_wpkt *wpkt;		/* the wait packet it belongs to, if any */
	struct lsw_packet pkt;
	bool charged;			/* to the user */
};

struct lsw_obj {
	spinlock_t lock;
	u8 type;			/* enum lsw_obj_type */
	bool manual;			/* event */
	bool shutdown;			/* port */

	/*
	 * True while the kernel copy below stays authoritative between two
	 * operations, i.e. while there are waiters or the state cannot be
	 * expressed in the shared word.
	 */
	bool kowned;
	bool dead;			/* mutex was abandoned */
	u32 owner;			/* mutex */
	u32 count;			/* signaled / count / recursion / depth */
	u32 max;			/* semaphore */
	u32 access;			/* of its only handle, see lsw_handle.c */
	u32 all_count;			/* length of all_waiters */

	atomic64_t *state;		/* shared word, or &private_state */
	struct list_head any_waiters;
	struct list_head all_waiters;

	struct lsw_inst *inst;
	struct file *file;
	u32 slot;
	struct list_head msgs;		/* port */
	struct list_head mutant;	/* mutex, on inst->mutants */
	struct lsw_wpkt *wpkt;		/* wait packet */
	struct lsw_timer *timer;	/* event that is a timer */
	atomic64_t private_state;
};

/* lsw_main.c */
struct lsw_user *lsw_user_get(void);
void lsw_user_put(struct lsw_user *user);
bool lsw_charge(struct lsw_user *user, size_t size, bool force);
void lsw_uncharge(struct lsw_user *user, size_t size);
void lsw_inst_get(struct lsw_inst *inst);
void lsw_inst_put(struct lsw_inst *inst);
int lsw_slot_alloc(struct lsw_inst *inst, struct lsw_obj *obj);
void lsw_slot_free(struct lsw_inst *inst, struct lsw_obj *obj);

/* lsw_sync.c */
int lsw_sync_init(void);
void lsw_sync_exit(void);
struct file *lsw_create_obj(struct lsw_inst *inst, u32 type, u32 count, u32 param);
long lsw_create_sem(struct lsw_inst *inst, void __user *argp);
long lsw_create_mutex(struct lsw_inst *inst, void __user *argp);
long lsw_create_event(struct lsw_inst *inst, void __user *argp);
long lsw_create_port(struct lsw_inst *inst);
long lsw_create_wait_packet(struct lsw_inst *inst);
long lsw_create_timer(struct lsw_inst *inst, void __user *argp);
long lsw_abandon(struct lsw_inst *inst, void __user *argp);
long lsw_ntsync_wait(struct lsw_inst *inst, void __user *argp, bool all);
long lsw_wait(struct lsw_inst *inst, void __user *argp);
void lsw_wake_task(struct task_struct *task, bool sync);
bool lsw_is_obj(struct file *file);

/* lsw_call.c */
long lsw_create_server(struct lsw_inst *inst);

/* lsw_handle.c */
struct lsw_handles *lsw_handles_alloc(struct lsw_inst *inst);
void lsw_handles_destroy(struct lsw_handles *h);
void lsw_handles_get(struct lsw_handles *h);
void lsw_handles_put(struct lsw_handles *h);
void lsw_handles_set_id(struct lsw_handles *h, u32 id);
u32 lsw_handles_id(struct lsw_handles *h);
long lsw_handle_create(struct lsw_handles *h, void __user *argp);
long lsw_handle_close(struct lsw_handles *h, void __user *argp);
long lsw_handle_take(struct lsw_handles *h, struct lsw_handle_args *args, bool next,
		     void __user *argp);
long lsw_handle_reserve(struct lsw_handles *h, u32 index);
long lsw_handle_free(struct lsw_handles *h, u32 index);
long lsw_handle_count(struct lsw_handles *h, struct lsw_handle_count_args *args);
void lsw_handle_set_late(struct lsw_handles *h, u32 nr);
bool lsw_handle_clear_late(struct lsw_handles *h, u32 nr);
void lsw_handles_clear_late(struct lsw_handles *h);

/* lsw_binfmt.c */
void lsw_binfmt_init(void);
void lsw_binfmt_exit(void);

/* lsw_syscall.c */
int lsw_syscall_init(void);
void lsw_syscall_exit(void);
bool lsw_syscall_available(void);

/* lsw_hw.c */
int lsw_hw_parse(void);
void lsw_hw_init(void);
void lsw_hw_exit(void);

#endif
