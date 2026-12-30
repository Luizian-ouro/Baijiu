// SPDX-License-Identifier: GPL-2.0-only
/*
 * lsw_sync.c - NT dispatcher objects and I/O completion ports
 *
 * Semantics (and the NTSYNC_IOC_* ABI) follow drivers/misc/ntsync.c by
 * Elizabeth Figura.  The implementation differs in that
 *
 *  - an object's state lives in a word shared with user space whenever nobody
 *    is waiting on it, so uncontended operations need no system call at all;
 *  - a wait queues itself and tests each object in one pass, and the waker
 *    dequeues the thread it wakes, so the wakee does not have to come back
 *    for a lock the waker is likely still holding;
 *  - wake-ups are issued after the object lock has been dropped.
 */
#include <linux/anon_inodes.h>
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/nsproxy.h>
#include <linux/overflow.h>
#include <linux/sched/signal.h>
#include <linux/sched/stat.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/time_namespace.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "lsw.h"

static struct kmem_cache *lsw_obj_cache;
static struct kmem_cache *lsw_msg_cache;

/* ---- waiters ------------------------------------------------------ */

#define W_WAITING	(-1)
#define W_CLAIMED	(-2)	/* a waker won the race and is finishing up */
#define W_QUEUED	(-3)	/* wait packets only: is in the port */
#define W_IDLE		0	/* wait packets only: can be used */

struct lsw_waiter;

struct lsw_wentry {
	struct list_head node;
	struct lsw_waiter *w;
	struct lsw_obj *obj;
	u32 index;
	bool queued;		/* protected by the lock that guards the list */
};

/*
 * Lives on the waiting thread's stack (or heap, for long lists).  It may
 * disappear as soon as ->state becomes >= 0, so that is always the last thing
 * a waker writes.
 */
struct lsw_waiter {
	struct task_struct *task;
	u32 owner;
	u32 count;		/* objects, not counting the alert event */
	bool all;
	bool dead;		/* acquired an abandoned mutex */
	bool remove;		/* wants a packet from a port */
	bool shutdown;		/* the port went away */
	atomic_t state;		/* W_* or the index of the signaled object */
	struct lsw_msg *msg;
	struct lsw_wentry *entries;
	struct lsw_wpkt *wpkt;	/* it is this packet that waits, not a thread */
};

/*
 * A wait packet.  While it is associated, w.state goes from W_WAITING, when
 * ->entry is queued on the target, to W_CLAIMED, when somebody signaled the
 * target and is on the way to the port, to W_QUEUED, when ->msg is in the port.
 * The latter two steps, and the one back to W_IDLE when the message is removed,
 * are made with the lock of the port held.
 */
struct lsw_wpkt {
	struct kref ref;
	struct mutex mutex;	/* serialises associating and cancelling */
	struct lsw_waiter w;
	struct lsw_wentry entry;
	struct lsw_msg *msg;
	struct lsw_obj *port;	/* these two are kept until the next use */
	struct lsw_obj *target;
	struct lsw_wpkt *next;	/* on the list of a struct lsw_wake */
	bool closed;		/* protected by the lock of the port */
};

/* Threads to wake and packets to queue once the locks are dropped. */
struct lsw_wake {
	unsigned int nr;
	struct task_struct *tasks[8];
	struct lsw_wpkt *wpkts, *last_wpkt;
};

/*
 * An event that is a timer.  Everything but the hrtimers, which have locks of
 * their own, is protected by the lock of the object.
 *
 * If it is periodic and nobody takes notice of it, being signaled once more
 * makes no difference.  Then it stops, and goes on when its state is consumed,
 * which user space can't do on its own in this case.
 */
struct lsw_timer {
	struct hrtimer mono, real;
	struct lsw_obj *obj;
	ktime_t due;		/* the next time; KTIME_MAX: never */
	u32 period;		/* in ms */
	bool realtime;		/* due is CLOCK_REALTIME */
	bool armed;
	bool reserved;
};

/*
 * These two are private to the scheduler, but default_wake_function() is there
 * for everybody and takes them.  They have had these values since Linux 6.6;
 * look them up in kernel/sched/sched.h before raising the version below.
 */
#define WF_SYNC		0x10	/* the waker is about to sleep */
#define WF_CURRENT_CPU	0x40	/* run the wakee on this CPU */

/*
 * Wake @task and drop the reference to it.  With @sync, the caller is about to
 * sleep: if nothing else runs here, @task takes over this CPU.  To wake another
 * one from its idle state takes longer than whatever it may be about to do.
 */
void lsw_wake_task(struct task_struct *task, bool sync)
{
	struct wait_queue_entry entry = { .private = task };
	int flags = 0;

	if (LINUX_VERSION_CODE < KERNEL_VERSION(7, 5, 0) && sync)
		flags = single_task_running() ? WF_SYNC | WF_CURRENT_CPU : WF_SYNC;
	default_wake_function(&entry, TASK_NORMAL, flags, NULL);
	put_task_struct(task);
}

static void wake_threads(struct lsw_wake *wake, bool sync)
{
	unsigned int i;

	for (i = 0; i < wake->nr; i++)
		lsw_wake_task(wake->tasks[i], sync);
	wake->nr = 0;
}

static bool waiter_claim(struct lsw_waiter *w)
{
	int old = W_WAITING;

	return atomic_try_cmpxchg(&w->state, &old, W_CLAIMED);
}

/* Finish a claimed waiter.  @w must not be touched afterwards. */
static void waiter_complete(struct lsw_waiter *w, int index, struct lsw_wake *wake)
{
	struct task_struct *task = w->task;

	if (!wake) {	/* completing ourselves */
		atomic_set(&w->state, index);
		return;
	}

	if (w->wpkt) {
		/* stays claimed until it is in the port, see wpkt_post() */
		kref_get(&w->wpkt->ref);
		w->wpkt->next = NULL;
		if (wake->wpkts)
			wake->last_wpkt->next = w->wpkt;
		else
			wake->wpkts = w->wpkt;
		wake->last_wpkt = w->wpkt;
		return;
	}

	if (wake->nr == ARRAY_SIZE(wake->tasks))
		wake_threads(wake, false);
	wake->tasks[wake->nr++] = get_task_struct(task);
	atomic_set_release(&w->state, index);
}

/* ---- object state ------------------------------------------------- */

static void obj_load(struct lsw_obj *obj)
{
	u64 v;

	lockdep_assert_held(&obj->lock);
	if (obj->kowned)
		return;

	/* Stop user space from changing the word, then take what it left. */
	v = (u64)atomic64_fetch_or((s64)LSW_STATE_KERNEL, obj->state);

	/* User space can write anything here; force it into a valid state. */
	obj->count = v & LSW_STATE_COUNT_MASK;
	switch (obj->type) {
	case LSW_OBJ_EVENT:
		obj->count = !!obj->count;
		break;
	case LSW_OBJ_SEM:
		obj->count = min(obj->count, obj->max);
		break;
	case LSW_OBJ_MUTEX:
		obj->owner = (v >> LSW_STATE_OWNER_SHIFT) & LSW_STATE_OWNER_MASK;
		obj->dead = !!(v & LSW_STATE_ABANDONED);
		if (!obj->owner || !obj->count)
			obj->owner = obj->count = 0;
		break;
	}
}

static void obj_store(struct lsw_obj *obj)
{
	u64 v = obj->count;

	lockdep_assert_held(&obj->lock);

	obj->kowned = !list_empty(&obj->any_waiters) || obj->all_count ||
		      obj->type == LSW_OBJ_PORT || (obj->timer && obj->timer->period);

	if (obj->type == LSW_OBJ_MUTEX) {
		if (obj->owner & ~(u32)LSW_STATE_OWNER_MASK)
			obj->kowned = true;	/* does not fit */
		v |= (obj->owner & LSW_STATE_OWNER_MASK) << LSW_STATE_OWNER_SHIFT;
		if (obj->dead)
			v |= LSW_STATE_ABANDONED;
	}
	if (obj->kowned)
		v |= LSW_STATE_KERNEL;
	atomic64_set_release(obj->state, (s64)v);
}

/*
 * Lock one object.  If somebody is queued on it for a wait-all, changing its
 * state may satisfy that wait, which needs all objects of the wait locked;
 * so take all_lock first in that case.  Returns whether that happened.
 */
static bool obj_lock(struct lsw_obj *obj)
{
	struct lsw_inst *inst = obj->inst;

	for (;;) {
		if (unlikely(READ_ONCE(obj->all_count))) {
			spin_lock_bh(&inst->all_lock);
			spin_lock_nest_lock(&obj->lock, &inst->all_lock);
			obj_load(obj);
			return true;
		}
		spin_lock_bh(&obj->lock);
		if (likely(!obj->all_count)) {
			obj_load(obj);
			return false;
		}
		spin_unlock_bh(&obj->lock);
	}
}

static void obj_unlock(struct lsw_obj *obj, bool all)
{
	obj_store(obj);
	if (all) {
		spin_unlock(&obj->lock);
		spin_unlock_bh(&obj->inst->all_lock);
	} else {
		spin_unlock_bh(&obj->lock);
	}
}

static bool obj_signaled(const struct lsw_obj *obj, u32 owner)
{
	switch (obj->type) {
	case LSW_OBJ_MUTEX:
		if (obj->owner && obj->owner != owner)
			return false;
		return obj->count < U32_MAX;
	case LSW_OBJ_PORT:
		return obj->count || obj->shutdown;
	default:
		return obj->count;
	}
}

/* Take the first message out of a port.  It belongs to the caller then. */
static struct lsw_msg *port_pop(struct lsw_obj *port)
{
	struct lsw_msg *msg = list_first_entry(&port->msgs, struct lsw_msg, node);
	struct lsw_wpkt *p = msg->wpkt;

	lockdep_assert_held(&port->lock);
	list_del(&msg->node);
	port->count--;
	if (p) {
		msg->wpkt = NULL;
		p->msg = NULL;
		atomic_set_release(&p->w.state, W_IDLE);	/* can be used again */
	}
	return msg;
}

static void timer_start(struct lsw_timer *t)
{
	t->armed = true;
	hrtimer_start(t->realtime ? &t->real : &t->mono, t->due, HRTIMER_MODE_ABS_SOFT);
}

/* Set ->due of a periodic timer to the next time that is not over yet. */
static void timer_advance(struct lsw_timer *t)
{
	u64 period = (u64)t->period * NSEC_PER_MSEC;
	ktime_t now = ktime_get();

	if (t->due <= now)
		t->due += (div64_u64(now - t->due, period) + 1) * period;
}

/* @obj is not signaled any more. */
static void timer_resume(struct lsw_obj *obj)
{
	struct lsw_timer *t = obj->timer;

	if (t && t->period && !t->armed) {
		timer_advance(t);
		timer_start(t);
	}
}

/* A wait by @w has been satisfied by @obj: apply the side effects. */
static void obj_consume(struct lsw_obj *obj, struct lsw_waiter *w)
{
	switch (obj->type) {
	case LSW_OBJ_SEM:
		obj->count--;
		break;
	case LSW_OBJ_MUTEX:
		if (obj->dead)
			w->dead = true;
		obj->dead = false;
		obj->owner = w->owner;
		obj->count++;
		break;
	case LSW_OBJ_EVENT:
		if (obj->manual)
			break;
		obj->count = 0;
		timer_resume(obj);
		break;
	case LSW_OBJ_PORT:
		if (!w->remove)
			break;		/* plain wait on the port handle */
		if (obj->count) {
			w->msg = port_pop(obj);
		} else {
			w->shutdown = true;
		}
		break;
	}
}

static void wake_any(struct lsw_obj *obj, struct lsw_wake *wake)
{
	struct lsw_wentry *e, *next;

	lockdep_assert_held(&obj->lock);

	list_for_each_entry_safe(e, next, &obj->any_waiters, node) {
		struct lsw_waiter *w = e->w;

		if (!obj_signaled(obj, w->owner)) {
			/* Only for mutexes does the answer depend on the thread. */
			if (obj->type == LSW_OBJ_MUTEX)
				continue;
			break;
		}
		if (!waiter_claim(w))
			continue;	/* woken by another object already */
		obj_consume(obj, w);
		list_del(&e->node);
		e->queued = false;
		waiter_complete(w, e->index, wake);
	}
}

/*
 * Try to satisfy the wait-all @w.  @locked, if any, is already locked by the
 * caller.  @wake is NULL if @w is the calling thread's.
 */
static bool try_wake_all(struct lsw_inst *inst, struct lsw_waiter *w,
			 struct lsw_obj *locked, struct lsw_wake *wake)
{
	bool ready = true;
	u32 i;

	lockdep_assert_held(&inst->all_lock);

	for (i = 0; i < w->count; i++) {
		struct lsw_obj *obj = w->entries[i].obj;

		if (obj != locked) {
			spin_lock_nest_lock(&obj->lock, &inst->all_lock);
			obj_load(obj);
		}
		ready = ready && obj_signaled(obj, w->owner);
	}

	if (ready && waiter_claim(w)) {
		for (i = 0; i < w->count; i++) {
			struct lsw_wentry *e = &w->entries[i];

			obj_consume(e->obj, w);
			if (e->queued) {
				list_del(&e->node);
				e->queued = false;
				WRITE_ONCE(e->obj->all_count, e->obj->all_count - 1);
			}
		}
	} else {
		ready = false;
	}

	for (i = w->count; i--; ) {
		struct lsw_obj *obj = w->entries[i].obj;

		if (obj != locked) {
			obj_store(obj);
			spin_unlock(&obj->lock);
		}
	}

	if (ready)
		waiter_complete(w, 0, wake);
	return ready;
}

/* The state of @obj changed in a way that may satisfy waiters. */
static void obj_wake(struct lsw_obj *obj, bool all, struct lsw_wake *wake)
{
	struct lsw_wentry *e, *next;

	if (all)
		list_for_each_entry_safe(e, next, &obj->all_waiters, node)
			try_wake_all(obj->inst, e->w, obj, wake);
	wake_any(obj, wake);
}

static void put_obj(struct lsw_obj *obj)
{
	fput(obj->file);
}

static void wpkt_free(struct kref *ref)
{
	struct lsw_wpkt *p = container_of(ref, struct lsw_wpkt, ref);

	if (p->msg)
		kmem_cache_free(lsw_msg_cache, p->msg);
	if (p->port)
		put_obj(p->port);
	if (p->target)
		put_obj(p->target);
	kfree(p);
}

static void msg_free(struct lsw_inst *inst, struct lsw_msg *msg)
{
	if (msg->charged)
		lsw_uncharge(inst->user, sizeof(*msg));
	kmem_cache_free(lsw_msg_cache, msg);
}

/* Queue the message of a claimed packet to its port. */
static void wpkt_post(struct lsw_wpkt *p, struct lsw_wake *wake)
{
	struct lsw_obj *port = p->port;
	bool all;

	/* once the message is out, @p may be used with another port */
	get_file(port->file);
	all = obj_lock(port);
	if (!p->closed) {
		p->msg->wpkt = p;
		list_add_tail(&p->msg->node, &port->msgs);
		port->count++;
		atomic_set(&p->w.state, W_QUEUED);
		obj_wake(port, all, wake);
	}
	obj_unlock(port, all);
	put_obj(port);
}

/* To be called without any lock. */
static void wake_flush(struct lsw_wake *wake, bool sync)
{
	struct lsw_wpkt *p;

	wake_threads(wake, sync);
	while ((p = wake->wpkts)) {
		wake->wpkts = p->next;
		wpkt_post(p, wake);
		kref_put(&p->ref, wpkt_free);
		if (in_task())	/* any number of them can wait for one object */
			cond_resched();
	}
	wake_threads(wake, sync);
}

/* ---- operations --------------------------------------------------- */

static int sem_release(struct lsw_obj *obj, u32 count, u32 *prev,
		       struct lsw_wake *wake)
{
	bool all;
	u32 sum;
	int ret = 0;

	if (obj->type != LSW_OBJ_SEM)
		return -EINVAL;

	all = obj_lock(obj);
	*prev = obj->count;
	if (check_add_overflow(obj->count, count, &sum) || sum > obj->max) {
		ret = -EOVERFLOW;
	} else {
		obj->count = sum;
		obj_wake(obj, all, wake);
	}
	obj_unlock(obj, all);
	return ret;
}

static int mutant_release(struct lsw_obj *obj, u32 owner, u32 *prev,
			 struct lsw_wake *wake)
{
	bool all;
	int ret = 0;

	if (obj->type != LSW_OBJ_MUTEX || !owner)
		return -EINVAL;

	all = obj_lock(obj);
	*prev = obj->count;
	if (obj->owner != owner) {
		ret = -EPERM;
	} else {
		if (!--obj->count)
			obj->owner = 0;
		/* also when still owned: ->count may have been at its maximum */
		obj_wake(obj, all, wake);
	}
	obj_unlock(obj, all);
	return ret;
}

static int mutant_kill(struct lsw_obj *obj, u32 owner, struct lsw_wake *wake)
{
	bool all;
	int ret = 0;

	if (obj->type != LSW_OBJ_MUTEX || !owner)
		return -EINVAL;

	all = obj_lock(obj);
	if (obj->owner != owner) {
		ret = -EPERM;
	} else {
		obj->dead = true;
		obj->owner = 0;
		obj->count = 0;
		obj_wake(obj, all, wake);
	}
	obj_unlock(obj, all);
	return ret;
}

/* A thread has ended: whoever waits for one of its mutexes has to know. */
long lsw_abandon(struct lsw_inst *inst, void __user *argp)
{
	struct lsw_obj *obj;
	u32 owner;

	if (get_user(owner, (u32 __user *)argp))
		return -EFAULT;
	if (!owner)
		return -EINVAL;

	mutex_lock(&inst->mutants_lock);
	list_for_each_entry(obj, &inst->mutants, mutant) {
		u64 word = atomic64_read(obj->state);

		/* it has hardly any of them */
		if (((word >> LSW_STATE_OWNER_SHIFT ^ owner) & LSW_STATE_OWNER_MASK) == 0) {
			struct lsw_wake wake = { };

			mutant_kill(obj, owner, &wake);
			wake_flush(&wake, false);
		}
		cond_resched();
	}
	mutex_unlock(&inst->mutants_lock);
	return 0;
}

enum event_op { EVENT_SET, EVENT_RESET, EVENT_PULSE };

static int event_op(struct lsw_obj *obj, enum event_op op, u32 *prev,
		    struct lsw_wake *wake)
{
	bool all;

	if (obj->type != LSW_OBJ_EVENT)
		return -EINVAL;

	all = obj_lock(obj);
	*prev = obj->count;
	if (op == EVENT_RESET) {
		obj->count = 0;
	} else {
		obj->count = 1;
		obj_wake(obj, all, wake);
		if (op == EVENT_PULSE)
			obj->count = 0;
	}
	if (!obj->count)
		timer_resume(obj);
	obj_unlock(obj, all);
	return 0;
}

/* ---- timers ------------------------------------------------------- */

/* The time has come.  Called with the object locked. */
static void timer_expire(struct lsw_timer *t, bool all, struct lsw_wake *wake)
{
	struct lsw_obj *obj = t->obj;

	t->armed = false;
	if (t->period && t->realtime) {
		/* only the first time was that of a clock which can be set */
		t->realtime = false;
		t->due = ktime_get();
	}
	obj->count = 1;
	obj_wake(obj, all, wake);	/* starts it again if somebody waits */
}

static enum hrtimer_restart timer_fn(struct lsw_timer *t, bool realtime)
{
	struct lsw_wake wake = { };
	bool all;

	all = obj_lock(t->obj);
	/* somebody may have been faster and stopped it or set it anew */
	if (t->armed && t->realtime == realtime) {
		if ((realtime ? ktime_get_real() : ktime_get()) >= t->due)
			timer_expire(t, all, &wake);
		else
			timer_start(t);
	}
	obj_unlock(t->obj, all);
	wake_flush(&wake, false);
	return HRTIMER_NORESTART;
}

static enum hrtimer_restart timer_mono_fn(struct hrtimer *timer)
{
	return timer_fn(container_of(timer, struct lsw_timer, mono), false);
}

static enum hrtimer_restart timer_real_fn(struct hrtimer *timer)
{
	return timer_fn(container_of(timer, struct lsw_timer, real), true);
}

static void timer_stop(struct lsw_timer *t)
{
	/* if it runs already, it waits for the lock and will see this */
	t->armed = false;
	hrtimer_try_to_cancel(t->realtime ? &t->real : &t->mono);
}

static long timer_set(struct lsw_obj *obj, void __user *argp)
{
	struct lsw_timer_args __user *uargs = argp;
	struct lsw_timer *t = obj->timer;
	struct lsw_wake wake = { };
	struct lsw_timer_args args;
	ktime_t now, due;
	bool all;

	if (!t)
		return -EINVAL;
	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (args.pad || (args.flags & ~(LSW_TIMER_ABSOLUTE | LSW_TIMER_OVERRIDE |
					LSW_TIMER_RESERVE)))
		return -EINVAL;
	due = min_t(u64, args.due, KTIME_MAX);

	all = obj_lock(obj);
	if (t->reserved && !(args.flags & LSW_TIMER_OVERRIDE)) {
		obj_unlock(obj, all);
		return -EBUSY;
	}
	timer_stop(t);
	args.signaled = obj->count;
	obj->count = 0;
	t->reserved = args.flags & LSW_TIMER_RESERVE;
	t->realtime = args.flags & LSW_TIMER_ABSOLUTE;
	t->period = obj->manual || t->reserved ? 0 : args.period;
	now = t->realtime ? ktime_get_real() : ktime_get();
	t->due = t->realtime ? due : ktime_add_safe(now, due);
	if (t->reserved || t->due == KTIME_MAX)
		t->period = 0;
	else if (t->due <= now)
		timer_expire(t, all, &wake);
	else
		timer_start(t);
	obj_unlock(obj, all);
	wake_flush(&wake, false);
	return put_user(args.signaled, &uargs->signaled);
}

static long timer_cancel(struct lsw_obj *obj, u32 __user *argp)
{
	struct lsw_timer *t = obj->timer;
	u32 signaled;
	bool all;

	if (!t)
		return -EINVAL;
	all = obj_lock(obj);
	if (t->reserved) {
		obj_unlock(obj, all);
		return -EBUSY;
	}
	timer_stop(t);
	t->period = 0;
	signaled = obj->count;
	obj_unlock(obj, all);
	return put_user(signaled, argp);
}

static long timer_query(struct lsw_obj *obj, void __user *argp)
{
	struct lsw_timer *t = obj->timer;
	struct lsw_timer_info info = { };
	bool all;

	if (!t)
		return -EINVAL;
	all = obj_lock(obj);
	if (t->reserved) {
		obj_unlock(obj, all);
		return -EBUSY;
	}
	if (t->period && !t->armed)
		timer_advance(t);
	if (t->due == KTIME_MAX)
		info.remaining = S64_MAX;
	else
		info.remaining = t->due - (t->realtime ? ktime_get_real() : ktime_get());
	info.signaled = obj->count;
	obj_unlock(obj, all);
	return copy_to_user(argp, &info, sizeof(info)) ? -EFAULT : 0;
}

/* The "signal" half of SignalObjectAndWait. */
static int signal_obj(struct lsw_obj *obj, u32 owner, struct lsw_wake *wake)
{
	u32 prev;

	switch (obj->type) {
	case LSW_OBJ_SEM:
		return sem_release(obj, 1, &prev, wake);
	case LSW_OBJ_MUTEX:
		return mutant_release(obj, owner, &prev, wake);
	case LSW_OBJ_EVENT:
		return event_op(obj, EVENT_SET, &prev, wake);
	default:
		return -EINVAL;
	}
}

/* ---- completion ports --------------------------------------------- */

static long port_post(struct lsw_obj *obj, void __user *argp)
{
	struct lsw_wake wake = { };
	struct lsw_msg *msg;
	bool all;

	if (obj->type != LSW_OBJ_PORT)
		return -EINVAL;

	if (!lsw_charge(obj->inst->user, sizeof(*msg), false))
		return -ENOMEM;
	msg = kmem_cache_alloc(lsw_msg_cache, GFP_KERNEL_ACCOUNT);
	if (!msg) {
		lsw_uncharge(obj->inst->user, sizeof(*msg));
		return -ENOMEM;
	}
	msg->charged = true;
	if (copy_from_user(&msg->pkt, argp, sizeof(msg->pkt))) {
		msg_free(obj->inst, msg);
		return -EFAULT;
	}
	msg->pkt.pad = 0;
	msg->wpkt = NULL;

	all = obj_lock(obj);
	list_add_tail(&msg->node, &obj->msgs);
	obj->count++;
	obj_wake(obj, all, &wake);
	obj_unlock(obj, all);
	wake_flush(&wake, false);
	return 0;
}

static long port_shutdown(struct lsw_obj *obj)
{
	struct lsw_wake wake = { };
	bool all;

	if (obj->type != LSW_OBJ_PORT)
		return -EINVAL;

	all = obj_lock(obj);
	obj->shutdown = true;
	obj_wake(obj, all, &wake);
	obj_unlock(obj, all);
	wake_flush(&wake, false);
	return 0;
}

/* ---- waiting ------------------------------------------------------ */

/* Convert a CLOCK_MONOTONIC time from the caller's time namespace. */
static ktime_t monotonic_to_host(ktime_t t)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
	return timens_ktime_to_host(CLOCK_MONOTONIC, t);
#elif defined(CONFIG_TIME_NS)
	/* the helper's slow path is not exported yet */
	ktime_t offset = timespec64_to_ktime(current->nsproxy->time_ns->offsets.monotonic);

	return t < offset ? 0 : ktime_sub(t, offset);
#else
	return t;
#endif
}

static int lsw_sleep(struct lsw_waiter *w, u64 timeout, bool realtime)
{
	clockid_t clock = realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC;
	ktime_t expires = ns_to_ktime(timeout);
	ktime_t *ptr = timeout == U64_MAX ? NULL : &expires;
	int ret = 0;

	if (!realtime && ptr)
		expires = monotonic_to_host(expires);

	for (;;) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (atomic_read(&w->state) != W_WAITING)
			break;
		if (ret == 0 && ptr && timeout == 0)
			ret = -ETIMEDOUT;
		if (ret)
			break;
		if (signal_pending(current)) {
			ret = -ERESTARTSYS;
			break;
		}
		if (!schedule_hrtimeout_range_clock(ptr, 0, HRTIMER_MODE_ABS, clock))
			ret = -ETIMEDOUT;	/* but look at ->state once more */
	}
	__set_current_state(TASK_RUNNING);
	return ret;
}

/* Take @w off every list it is still on and settle races with wakers. */
static void waiter_dequeue(struct lsw_inst *inst, struct lsw_waiter *w, u32 total)
{
	int state = atomic_read_acquire(&w->state);
	u32 i;

	/*
	 * A single entry was dequeued by whoever completed it, and nobody else
	 * knows about us.  This is the common case and needs no lock.
	 */
	if (total == 1 && state >= 0)
		return;

	if (w->all) {
		spin_lock_bh(&inst->all_lock);
		for (i = 0; i < w->count; i++) {
			struct lsw_wentry *e = &w->entries[i];

			if (!e->queued)
				continue;
			spin_lock_nest_lock(&e->obj->lock, &inst->all_lock);
			obj_load(e->obj);
			list_del(&e->node);
			e->queued = false;
			WRITE_ONCE(e->obj->all_count, e->obj->all_count - 1);
			obj_store(e->obj);
			spin_unlock(&e->obj->lock);
		}
		spin_unlock_bh(&inst->all_lock);
		i = w->count;		/* the alert event is on an "any" list */
	} else {
		i = 0;
	}

	/*
	 * Wakers claim and complete us under the object lock, so after having
	 * held each lock once ->state is final and nobody refers to us.
	 */
	for (; i < total; i++) {
		struct lsw_wentry *e = &w->entries[i];
		bool all;

		all = obj_lock(e->obj);
		if (e->queued) {
			list_del(&e->node);
			e->queued = false;
		}
		obj_unlock(e->obj, all);
	}
}

/*
 * Test entries [first, total) in order and queue @w on those that are not
 * signaled.  Stops early once @w is satisfied.
 */
static void queue_any(struct lsw_waiter *w, u32 first, u32 total, bool queue)
{
	u32 i;

	for (i = first; i < total; i++) {
		struct lsw_wentry *e = &w->entries[i];
		struct lsw_obj *obj = e->obj;
		bool all;

		if (atomic_read(&w->state) != W_WAITING)
			return;

		all = obj_lock(obj);
		if (obj_signaled(obj, w->owner)) {
			if (waiter_claim(w)) {
				obj_consume(obj, w);
				waiter_complete(w, i, NULL);
			}
		} else if (queue) {
			/*
			 * Completion ports hand packets to the most recent
			 * waiter first: its cache is warm.
			 */
			if (w->remove && obj->type == LSW_OBJ_PORT)
				list_add(&e->node, &obj->any_waiters);
			else
				list_add_tail(&e->node, &obj->any_waiters);
			e->queued = true;
		}
		obj_unlock(obj, all);
	}
}

static void queue_all(struct lsw_inst *inst, struct lsw_waiter *w, bool queue)
{
	u32 i;

	spin_lock_bh(&inst->all_lock);
	if (!try_wake_all(inst, w, NULL, NULL) && queue) {
		for (i = 0; i < w->count; i++) {
			struct lsw_wentry *e = &w->entries[i];
			struct lsw_obj *obj = e->obj;

			spin_lock_nest_lock(&obj->lock, &inst->all_lock);
			obj_load(obj);
			list_add_tail(&e->node, &obj->all_waiters);
			e->queued = true;
			WRITE_ONCE(obj->all_count, obj->all_count + 1);
			obj_store(obj);
			spin_unlock(&obj->lock);
		}
		/*
		 * User space may have changed an object between the test and
		 * the moment queueing made it kernel owned.  Test again now
		 * that nothing can change behind our back.
		 */
		try_wake_all(inst, w, NULL, NULL);
	}
	spin_unlock_bh(&inst->all_lock);
}

/*
 * Common wait path.  @entries has @total entries with ->obj filled in; entries
 * past w->count (at most one) are the alert event.  Returns 0 with the index
 * in *index, or a negative error.
 */
static int do_wait(struct lsw_inst *inst, struct lsw_waiter *w, u32 total,
		   u64 timeout, bool realtime, u32 *index)
{
	bool queue = timeout != 0;
	int ret, state;
	u32 i;

	w->task = current;
	atomic_set(&w->state, W_WAITING);
	for (i = 0; i < total; i++) {
		w->entries[i].w = w;
		w->entries[i].index = i;
		w->entries[i].queued = false;
	}

	if (w->all) {
		queue_all(inst, w, queue);
		queue_any(w, w->count, total, queue);
	} else {
		queue_any(w, 0, total, queue);
	}

	ret = lsw_sleep(w, timeout, realtime);
	if (queue)
		waiter_dequeue(inst, w, total);

	/* A wake-up that raced with a signal or the timeout wins. */
	state = atomic_read_acquire(&w->state);
	if (state >= 0) {
		*index = state;
		return 0;
	}
	return ret;
}

static const struct file_operations lsw_obj_fops;

bool lsw_is_obj(struct file *file)
{
	return file->f_op == &lsw_obj_fops;
}

static struct lsw_obj *get_obj(struct lsw_inst *inst, int fd)
{
	struct file *file = fget(fd);
	struct lsw_obj *obj;

	if (!file)
		return NULL;
	obj = file->private_data;
	if (file->f_op != &lsw_obj_fops || obj->inst != inst) {
		fput(file);
		return NULL;
	}
	return obj;
}

#define LSW_STACK_ENTRIES 4

static int wait_objs(struct lsw_inst *inst, struct lsw_wait_args *args, bool *signaled)
{
	struct lsw_wentry stack_entries[LSW_STACK_ENTRIES];
	int fds[NTSYNC_MAX_WAIT_COUNT + 1];
	struct lsw_waiter w = {
		.owner = args->owner,
		.count = args->count,
		.all = args->flags & LSW_WAIT_ALL,
		.entries = stack_entries,
	};
	struct lsw_obj *sig = NULL;
	u32 i, j, total = args->count;
	int ret;

	if (!args->owner || args->count > NTSYNC_MAX_WAIT_COUNT)
		return -EINVAL;
	if (copy_from_user(fds, u64_to_user_ptr(args->objs), args->count * sizeof(*fds)))
		return -EFAULT;
	if (args->alert)
		fds[total++] = args->alert;

	/*
	 * An empty wait-all is satisfied at once in ntsync; an empty wait-any
	 * just sleeps.  Both fall out of the code below.
	 */
	if (total > ARRAY_SIZE(stack_entries)) {
		w.entries = kmalloc_array(total, sizeof(*w.entries), GFP_KERNEL_ACCOUNT);
		if (!w.entries)
			return -ENOMEM;
	}

	ret = -EINVAL;
	for (i = 0; i < total; i++) {
		struct lsw_obj *obj = get_obj(inst, fds[i]);

		if (!obj)
			goto out;
		w.entries[i].obj = obj;
		if (!w.all)
			continue;
		for (j = 0; j < i; j++) {
			if (w.entries[j].obj == obj) {
				i++;		/* also drop this one */
				goto out;
			}
		}
	}

	if (args->flags & LSW_WAIT_SIGNAL) {
		struct lsw_wake wake = { };

		sig = get_obj(inst, args->signal_fd);
		if (!sig)
			goto out;
		ret = signal_obj(sig, args->owner, &wake);
		wake_flush(&wake, true);
		if (ret)
			goto out;
		*signaled = true;
	}

	ret = do_wait(inst, &w, total, args->timeout, args->flags & LSW_WAIT_REALTIME,
		      &args->index);
	if (!ret && w.dead)
		ret = -EOWNERDEAD;
out:
	while (i--)
		put_obj(w.entries[i].obj);
	if (sig)
		put_obj(sig);
	if (w.entries != stack_entries)
		kfree(w.entries);
	return ret;
}

long lsw_wait(struct lsw_inst *inst, void __user *argp)
{
	struct lsw_wait_args __user *uargs = argp;
	struct lsw_wait_args args;
	bool signaled = false;
	int ret;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (args.flags & ~(LSW_WAIT_REALTIME | LSW_WAIT_ALL | LSW_WAIT_SIGNAL))
		return -EINVAL;

	ret = wait_objs(inst, &args, &signaled);

	/*
	 * If we are going to be restarted (by the kernel or by the caller after
	 * EINTR), the signal half must not run twice.
	 */
	if (signaled && put_user(args.flags & ~LSW_WAIT_SIGNAL, &uargs->flags))
		return -EFAULT;
	if ((!ret || ret == -EOWNERDEAD) && put_user(args.index, &uargs->index))
		return -EFAULT;
	return ret;
}

long lsw_ntsync_wait(struct lsw_inst *inst, void __user *argp, bool all)
{
	struct ntsync_wait_args __user *uargs = argp;
	struct ntsync_wait_args args;
	struct lsw_wait_args lsw;
	bool signaled = false;
	int ret;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (args.pad || (args.flags & ~NTSYNC_WAIT_REALTIME))
		return -EINVAL;

	lsw = (struct lsw_wait_args) {
		.timeout = args.timeout,
		.objs = args.objs,
		.count = args.count,
		.flags = args.flags | (all ? LSW_WAIT_ALL : 0),
		.owner = args.owner,
		.alert = args.alert,
	};
	ret = wait_objs(inst, &lsw, &signaled);
	if ((!ret || ret == -EOWNERDEAD) && put_user(lsw.index, &uargs->index))
		return -EFAULT;
	return ret;
}

#define LSW_MAX_BATCH 1024u

static long port_remove(struct lsw_obj *port, void __user *argp)
{
	struct lsw_port_remove_args __user *uargs = argp;
	struct lsw_packet __user *out;
	struct lsw_port_remove_args args;
	struct lsw_wentry entries[2];
	struct lsw_waiter w = {
		.count = 1,
		.remove = true,
		.entries = entries,
	};
	struct lsw_obj *alert = NULL;
	struct lsw_msg *msg, *next;
	LIST_HEAD(msgs);
	u32 index, total = 1, count = 0;
	int ret;

	if (port->type != LSW_OBJ_PORT)
		return -EINVAL;
	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (!args.max || (args.flags & ~LSW_WAIT_REALTIME) || args.pad)
		return -EINVAL;

	entries[0].obj = port;
	if (args.alert) {
		alert = get_obj(port->inst, args.alert);
		if (!alert)
			return -EINVAL;
		if (alert->type != LSW_OBJ_EVENT) {
			put_obj(alert);
			return -EINVAL;
		}
		entries[total++].obj = alert;
	}

	ret = do_wait(port->inst, &w, total, args.timeout,
		      args.flags & LSW_WAIT_REALTIME, &index);
	if (alert)
		put_obj(alert);
	if (ret)
		return ret;
	if (w.shutdown)
		return -EOWNERDEAD;

	if (w.msg) {
		list_add_tail(&w.msg->node, &msgs);

		/*
		 * The rest of a batch is whatever is there right now, up to
		 * what is reasonable to do with a spinlock held.
		 */
		if (args.max > 1) {
			bool all = obj_lock(port);
			u32 want = min(args.max, LSW_MAX_BATCH) - 1;

			while (want-- && port->count)
				list_add_tail(&port_pop(port)->node, &msgs);
			obj_unlock(port, all);
		}
	}

	/*
	 * Packets that cannot be delivered because of a bad pointer are lost.
	 * The same happens on NT, where they are dequeued before the probe.
	 */
	out = u64_to_user_ptr(args.packets);
	list_for_each_entry_safe(msg, next, &msgs, node) {
		if (!ret && copy_to_user(&out[count], &msg->pkt, sizeof(msg->pkt)))
			ret = -EFAULT;
		if (!ret)
			count++;
		msg_free(port->inst, msg);
	}
	if (put_user(count, &uargs->count) || put_user(index == 1, &uargs->alerted))
		ret = -EFAULT;
	return ret;
}

/* ---- wait packets ------------------------------------------------- */

static long wpkt_associate(struct lsw_obj *obj, void __user *argp)
{
	struct lsw_associate_args __user *uargs = argp;
	struct lsw_obj *port, *target = NULL;
	struct lsw_associate_args args;
	struct lsw_wpkt *p = obj->wpkt;
	struct lsw_wake wake = { };
	struct lsw_msg *msg = NULL;
	bool all, signaled;
	int ret = -EINVAL;

	if (obj->type != LSW_OBJ_WAIT_PACKET)
		return -EINVAL;
	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (args.pad)
		return -EINVAL;

	port = get_obj(obj->inst, args.port);
	if (!port || port->type != LSW_OBJ_PORT)
		goto out;
	target = get_obj(obj->inst, args.target);
	if (!target)
		goto out;
	ret = -EOPNOTSUPP;
	if (target->type == LSW_OBJ_MUTEX || target->type == LSW_OBJ_WAIT_PACKET)
		goto out;
	ret = -ENOMEM;
	msg = kmem_cache_alloc(lsw_msg_cache, GFP_KERNEL_ACCOUNT);
	if (!msg)
		goto out;
	msg->pkt = args.packet;
	msg->pkt.pad = 0;
	msg->wpkt = NULL;
	msg->charged = false;	/* there is only one for each packet */

	mutex_lock(&p->mutex);
	ret = -EBUSY;
	if (atomic_read_acquire(&p->w.state) != W_IDLE) {
		mutex_unlock(&p->mutex);
		goto out;
	}
	swap(p->port, port);		/* the old ones are released below */
	swap(p->target, target);
	p->msg = msg;
	msg = NULL;
	p->entry.obj = p->target;
	atomic_set(&p->w.state, W_WAITING);

	all = obj_lock(p->target);
	signaled = obj_signaled(p->target, 0);
	if (signaled) {
		waiter_claim(&p->w);	/* nobody else knows about it */
		obj_consume(p->target, &p->w);
		waiter_complete(&p->w, 0, &wake);
	} else {
		list_add_tail(&p->entry.node, &p->target->any_waiters);
		p->entry.queued = true;
	}
	obj_unlock(p->target, all);
	mutex_unlock(&p->mutex);

	wake_flush(&wake, false);
	ret = put_user(signaled, &uargs->signaled);
out:
	if (msg)
		kmem_cache_free(lsw_msg_cache, msg);
	if (port)
		put_obj(port);
	if (target)
		put_obj(target);
	return ret;
}

/* Returns LSW_CANCEL_*.  With @close whoever still works on it will notice. */
static int wpkt_cancel(struct lsw_wpkt *p, bool remove, bool close)
{
	struct lsw_msg *msg = NULL;
	int state, ret = LSW_CANCEL_NOT_IN_USE;
	bool all;

	lockdep_assert_held(&p->mutex);

	if (waiter_claim(&p->w)) {
		all = obj_lock(p->target);
		list_del(&p->entry.node);
		p->entry.queued = false;
		obj_unlock(p->target, all);
		swap(msg, p->msg);
		atomic_set(&p->w.state, W_IDLE);
		ret = LSW_CANCEL_DONE;
	} else if (atomic_read(&p->w.state) != W_IDLE) {
		all = obj_lock(p->port);
		state = atomic_read(&p->w.state);
		if (state == W_CLAIMED) {
			p->closed = close;
			ret = LSW_CANCEL_PENDING;
		} else if (state == W_QUEUED && !remove) {
			ret = LSW_CANCEL_PENDING;
		} else if (state == W_QUEUED) {
			swap(msg, p->msg);
			list_del(&msg->node);
			p->port->count--;
			atomic_set(&p->w.state, W_IDLE);
			ret = LSW_CANCEL_DONE;
		}
		obj_unlock(p->port, all);
	}
	if (msg)
		kmem_cache_free(lsw_msg_cache, msg);
	return ret;
}

static long wpkt_cancel_ioctl(struct lsw_obj *obj, u32 __user *argp)
{
	struct lsw_wpkt *p = obj->wpkt;
	unsigned int tries = 0;
	u32 remove, ret;

	if (obj->type != LSW_OBJ_WAIT_PACKET)
		return -EINVAL;
	if (get_user(remove, argp))
		return -EFAULT;

	for (;;) {
		mutex_lock(&p->mutex);
		ret = wpkt_cancel(p, remove, false);
		mutex_unlock(&p->mutex);
		if (!remove || ret != LSW_CANCEL_PENDING || tries++ == 100)
			break;
		/* somebody is about to queue it: it can be taken back then */
		usleep_range(10, 50);
	}
	return put_user(ret, argp);
}

/* ---- object files ------------------------------------------------- */

static long obj_ioctl(struct file *file, unsigned int cmd, unsigned long parm)
{
	struct lsw_obj *obj = file->private_data;
	void __user *argp = (void __user *)parm;
	struct lsw_wake wake = { };
	u32 val, prev;
	bool all;
	int ret;

	switch (cmd) {
	case NTSYNC_IOC_SEM_RELEASE:
		if (get_user(val, (u32 __user *)argp))
			return -EFAULT;
		ret = sem_release(obj, val, &prev, &wake);
		break;

	case NTSYNC_IOC_MUTEX_UNLOCK: {
		struct ntsync_mutex_args __user *args = argp;

		if (get_user(val, &args->owner))
			return -EFAULT;
		ret = mutant_release(obj, val, &prev, &wake);
		argp = &args->count;
		break;
	}

	case NTSYNC_IOC_MUTEX_KILL:
		if (get_user(val, (u32 __user *)argp))
			return -EFAULT;
		ret = mutant_kill(obj, val, &wake);
		wake_flush(&wake, false);
		return ret;

	case NTSYNC_IOC_EVENT_SET:
		ret = event_op(obj, EVENT_SET, &prev, &wake);
		break;
	case NTSYNC_IOC_EVENT_RESET:
		ret = event_op(obj, EVENT_RESET, &prev, &wake);
		break;
	case NTSYNC_IOC_EVENT_PULSE:
		ret = event_op(obj, EVENT_PULSE, &prev, &wake);
		break;

	case NTSYNC_IOC_SEM_READ: {
		struct ntsync_sem_args args;

		if (obj->type != LSW_OBJ_SEM)
			return -EINVAL;
		all = obj_lock(obj);
		args.count = obj->count;
		args.max = obj->max;
		obj_unlock(obj, all);
		return copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0;
	}
	case NTSYNC_IOC_MUTEX_READ: {
		struct ntsync_mutex_args args;

		if (obj->type != LSW_OBJ_MUTEX)
			return -EINVAL;
		all = obj_lock(obj);
		args.count = obj->count;
		args.owner = obj->owner;
		ret = obj->dead ? -EOWNERDEAD : 0;
		obj_unlock(obj, all);
		return copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : ret;
	}
	case NTSYNC_IOC_EVENT_READ: {
		struct ntsync_event_args args;

		if (obj->type != LSW_OBJ_EVENT)
			return -EINVAL;
		all = obj_lock(obj);
		args.manual = obj->manual;
		args.signaled = obj->count;
		obj_unlock(obj, all);
		return copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0;
	}

	case LSW_IOC_OBJ_INFO: {
		struct lsw_obj_info info = {
			.type = obj->type,
			.slot = obj->slot,
			.manual = obj->manual,
			.max = obj->max,
		};

		return copy_to_user(argp, &info, sizeof(info)) ? -EFAULT : 0;
	}

	case LSW_IOC_PORT_POST:
		return port_post(obj, argp);
	case LSW_IOC_PORT_REMOVE:
		return port_remove(obj, argp);
	case LSW_IOC_PORT_SHUTDOWN:
		return port_shutdown(obj);
	case LSW_IOC_PORT_QUERY:
		if (obj->type != LSW_OBJ_PORT)
			return -EINVAL;
		return put_user(READ_ONCE(obj->count), (u32 __user *)argp);

	case LSW_IOC_WAIT_PACKET_ASSOCIATE:
		return wpkt_associate(obj, argp);
	case LSW_IOC_WAIT_PACKET_CANCEL:
		return wpkt_cancel_ioctl(obj, argp);

	case LSW_IOC_TIMER_SET:
		return timer_set(obj, argp);
	case LSW_IOC_TIMER_CANCEL:
		return timer_cancel(obj, argp);
	case LSW_IOC_TIMER_QUERY:
		return timer_query(obj, argp);

	default:
		return -ENOIOCTLCMD;
	}

	wake_flush(&wake, false);
	if (!ret && put_user(prev, (u32 __user *)argp))
		ret = -EFAULT;
	return ret;
}

static void free_obj(struct lsw_obj *obj)
{
	struct lsw_msg *msg, *next;

	if (!list_empty(&obj->mutant)) {
		mutex_lock(&obj->inst->mutants_lock);
		list_del(&obj->mutant);
		mutex_unlock(&obj->inst->mutants_lock);
	}
	if (obj->wpkt) {
		mutex_lock(&obj->wpkt->mutex);
		wpkt_cancel(obj->wpkt, true, true);
		mutex_unlock(&obj->wpkt->mutex);
		kref_put(&obj->wpkt->ref, wpkt_free);
	}
	if (obj->timer) {
		hrtimer_cancel(&obj->timer->mono);
		hrtimer_cancel(&obj->timer->real);
		kfree(obj->timer);
	}
	/* those of wait packets are gone, they hold a reference to the port */
	list_for_each_entry_safe(msg, next, &obj->msgs, node) {
		msg_free(obj->inst, msg);
		cond_resched();
	}
	lsw_slot_free(obj->inst, obj);
	lsw_inst_put(obj->inst);
	kmem_cache_free(lsw_obj_cache, obj);
}

static int obj_release(struct inode *inode, struct file *file)
{
	free_obj(file->private_data);
	return 0;
}

static const struct file_operations lsw_obj_fops = {
	.owner		= THIS_MODULE,
	.release	= obj_release,
	.unlocked_ioctl	= obj_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static struct lsw_obj *alloc_obj(struct lsw_inst *inst, enum lsw_obj_type type)
{
	struct lsw_obj *obj;

	obj = kmem_cache_zalloc(lsw_obj_cache, GFP_KERNEL_ACCOUNT);
	if (!obj)
		return NULL;
	spin_lock_init(&obj->lock);
	INIT_LIST_HEAD(&obj->any_waiters);
	INIT_LIST_HEAD(&obj->all_waiters);
	INIT_LIST_HEAD(&obj->msgs);
	INIT_LIST_HEAD(&obj->mutant);
	obj->type = type;
	obj->inst = inst;
	lsw_inst_get(inst);

	/* Without a slot the object still works, just never without a syscall. */
	obj->slot = LSW_NO_SLOT;
	obj->state = &obj->private_state;
	if (type != LSW_OBJ_WAIT_PACKET)
		lsw_slot_alloc(inst, obj);
	return obj;
}

/* Publish the initial state and return a new file for @obj, consuming it. */
static struct file *open_obj(struct lsw_obj *obj)
{
	struct file *file;

	spin_lock_bh(&obj->lock);
	obj_store(obj);
	spin_unlock_bh(&obj->lock);

	file = anon_inode_getfile("lsw", &lsw_obj_fops, obj, O_RDWR);
	if (IS_ERR(file))
		free_obj(obj);
	else
		obj->file = file;
	return file;
}

static long install_file(struct file *file)
{
	int fd;

	if (IS_ERR(file))
		return PTR_ERR(file);
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		fput(file);
	else
		fd_install(fd, file);
	return fd;
}

static long install_obj(struct lsw_obj *obj)
{
	return install_file(open_obj(obj));
}

/* @param is the maximum of a semaphore, the owner of a mutex, or if an event is a manual one. */
struct file *lsw_create_obj(struct lsw_inst *inst, u32 type, u32 count, u32 param)
{
	struct lsw_obj *obj;

	switch (type) {
	case LSW_OBJ_SEM:
		if (count > param)
			return ERR_PTR(-EINVAL);
		break;
	case LSW_OBJ_MUTEX:
		if (!param != !count)
			return ERR_PTR(-EINVAL);
		break;
	case LSW_OBJ_EVENT:
		break;
	default:
		return ERR_PTR(-EINVAL);
	}
	obj = alloc_obj(inst, type);
	if (!obj)
		return ERR_PTR(-ENOMEM);
	obj->count = count;
	switch (type) {
	case LSW_OBJ_SEM:
		obj->max = param;
		break;
	case LSW_OBJ_MUTEX:
		obj->owner = param;
		mutex_lock(&inst->mutants_lock);
		list_add(&obj->mutant, &inst->mutants);
		mutex_unlock(&inst->mutants_lock);
		break;
	case LSW_OBJ_EVENT:
		obj->count = !!count;
		obj->manual = !!param;
		break;
	}
	return open_obj(obj);
}

long lsw_create_sem(struct lsw_inst *inst, void __user *argp)
{
	struct ntsync_sem_args args;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	return install_file(lsw_create_obj(inst, LSW_OBJ_SEM, args.count, args.max));
}

long lsw_create_mutex(struct lsw_inst *inst, void __user *argp)
{
	struct ntsync_mutex_args args;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	return install_file(lsw_create_obj(inst, LSW_OBJ_MUTEX, args.count, args.owner));
}

long lsw_create_event(struct lsw_inst *inst, void __user *argp)
{
	struct ntsync_event_args args;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	return install_file(lsw_create_obj(inst, LSW_OBJ_EVENT, args.signaled, args.manual));
}

long lsw_create_port(struct lsw_inst *inst)
{
	struct lsw_obj *obj = alloc_obj(inst, LSW_OBJ_PORT);

	return obj ? install_obj(obj) : -ENOMEM;
}

long lsw_create_wait_packet(struct lsw_inst *inst)
{
	struct lsw_obj *obj;
	struct lsw_wpkt *p;

	p = kzalloc(sizeof(*p), GFP_KERNEL_ACCOUNT);
	if (!p)
		return -ENOMEM;
	kref_init(&p->ref);
	mutex_init(&p->mutex);
	p->w.wpkt = p;
	p->w.count = 1;
	p->w.entries = &p->entry;
	p->entry.w = &p->w;
	atomic_set(&p->w.state, W_IDLE);

	obj = alloc_obj(inst, LSW_OBJ_WAIT_PACKET);
	if (!obj) {
		kfree(p);
		return -ENOMEM;
	}
	obj->wpkt = p;
	return install_obj(obj);
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 13, 0)
static void hrtimer_setup(struct hrtimer *timer,
			  enum hrtimer_restart (*function)(struct hrtimer *),
			  clockid_t clock, enum hrtimer_mode mode)
{
	hrtimer_init(timer, clock, mode);
	timer->function = function;
}
#endif

long lsw_create_timer(struct lsw_inst *inst, void __user *argp)
{
	struct lsw_timer *t;
	struct lsw_obj *obj;
	u32 manual;

	if (get_user(manual, (u32 __user *)argp))
		return -EFAULT;
	t = kzalloc(sizeof(*t), GFP_KERNEL_ACCOUNT);
	if (!t)
		return -ENOMEM;
	hrtimer_setup(&t->mono, timer_mono_fn, CLOCK_MONOTONIC, HRTIMER_MODE_ABS_SOFT);
	hrtimer_setup(&t->real, timer_real_fn, CLOCK_REALTIME, HRTIMER_MODE_ABS_SOFT);

	obj = alloc_obj(inst, LSW_OBJ_EVENT);
	if (!obj) {
		kfree(t);
		return -ENOMEM;
	}
	obj->manual = !!manual;
	obj->timer = t;
	t->obj = obj;
	return install_obj(obj);
}

int __init lsw_sync_init(void)
{
	lsw_obj_cache = KMEM_CACHE(lsw_obj, SLAB_HWCACHE_ALIGN);
	if (!lsw_obj_cache)
		return -ENOMEM;
	lsw_msg_cache = KMEM_CACHE(lsw_msg, 0);
	if (!lsw_msg_cache) {
		kmem_cache_destroy(lsw_obj_cache);
		return -ENOMEM;
	}
	return 0;
}

void lsw_sync_exit(void)
{
	kmem_cache_destroy(lsw_msg_cache);
	kmem_cache_destroy(lsw_obj_cache);
}
