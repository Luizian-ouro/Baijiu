/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * lsw_fast.h - user-space fast paths for LSW objects
 *
 * Every function here either completes the operation with one compare-and-swap
 * on the object's shared state word, or returns LSW_SLOW without having done
 * anything, in which case the caller issues the corresponding ioctl.  See the
 * description of the state word in uapi/lsw.h.
 *
 * All functions are async-signal-safe and accept slot == NULL (always slow).
 */
#ifndef LSW_FAST_H
#define LSW_FAST_H

#include <stdint.h>

enum lsw_fast {
	LSW_SLOW = -1,		/* use the ioctl */
	LSW_DONE = 0,
	LSW_BUSY,		/* acquire: not signaled */
	LSW_LIMIT,		/* semaphore or recursion limit exceeded */
	LSW_NOT_OWNER,		/* mutex not owned by the caller */
};

typedef struct lsw_slot lsw_slot_t;

/* A full barrier even on failure, like the NT primitives. */
static inline int lsw_cas(lsw_slot_t *slot, uint64_t *old, uint64_t val)
{
	return __atomic_compare_exchange_n((uint64_t *)&slot->state, old, val, 0,
					   __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static inline uint64_t lsw_load(lsw_slot_t *slot)
{
	return __atomic_load_n((uint64_t *)&slot->state, __ATOMIC_ACQUIRE);
}

/*
 * Set (@value 1) or reset (@value 0) an event.  Pulsing an event nobody waits
 * for is the same as resetting it, and whether somebody waits is exactly what
 * the kernel bit says.
 */
static inline enum lsw_fast lsw_fast_event(lsw_slot_t *slot, uint32_t value, uint32_t *prev)
{
	uint64_t v;

	if (!slot)
		return LSW_SLOW;
	v = lsw_load(slot);
	do {
		if (v & LSW_STATE_KERNEL)
			return LSW_SLOW;
	} while (!lsw_cas(slot, &v, value));
	*prev = v & 1;
	return LSW_DONE;
}

static inline enum lsw_fast lsw_fast_sem_release(lsw_slot_t *slot, uint32_t max,
						 uint32_t count, uint32_t *prev)
{
	uint64_t v;

	if (!slot)
		return LSW_SLOW;
	v = lsw_load(slot);
	do {
		if (v & LSW_STATE_KERNEL)
			return LSW_SLOW;
		if (v > max || count > max - v)
			return LSW_LIMIT;
	} while (!lsw_cas(slot, &v, v + count));
	*prev = v;
	return LSW_DONE;
}

static inline enum lsw_fast lsw_fast_mutex_release(lsw_slot_t *slot, uint32_t owner,
						   uint32_t *prev)
{
	uint64_t v, next;

	if (!slot || !owner || (owner & ~LSW_STATE_OWNER_MASK))
		return LSW_SLOW;
	v = lsw_load(slot);
	do {
		if (v & (LSW_STATE_KERNEL | LSW_STATE_ABANDONED))
			return LSW_SLOW;
		if ((v >> LSW_STATE_OWNER_SHIFT) != owner)
			return LSW_NOT_OWNER;
		next = v - 1;
		if (!(next & LSW_STATE_COUNT_MASK))
			next = 0;
	} while (!lsw_cas(slot, &v, next));
	*prev = v & LSW_STATE_COUNT_MASK;
	return LSW_DONE;
}

/*
 * Try to satisfy a wait on a single object.  For a wait-any on several objects
 * call this on each in order and stop at the first result other than LSW_BUSY.
 *
 * LSW_BUSY can be told even while the kernel owns the word, so polling an
 * object that others are waiting for stays cheap.  The answer is only good if
 * everything the caller wrote before is visible to whoever signals the object
 * next, hence the fence.
 */
static inline enum lsw_fast lsw_fast_acquire(lsw_slot_t *slot, uint32_t type, int manual,
					     uint32_t owner)
{
	uint64_t v, next = 0;
	int busy, fenced = 0;

	if (!slot)
		return LSW_SLOW;
	v = lsw_load(slot);
	for (;;) {
		switch (type) {
		case LSW_OBJ_EVENT:
			busy = !(v & LSW_STATE_COUNT_MASK);
			next = manual ? v : 0;
			break;
		case LSW_OBJ_SEM:
			busy = !(v & LSW_STATE_COUNT_MASK);
			next = v - 1;
			break;
		case LSW_OBJ_MUTEX:
			if ((v & LSW_STATE_ABANDONED) || !owner ||
			    (owner & ~LSW_STATE_OWNER_MASK))
				return LSW_SLOW;
			busy = (v & LSW_STATE_COUNT_MASK) &&
			       (((v >> LSW_STATE_OWNER_SHIFT) & LSW_STATE_OWNER_MASK) != owner ||
				(v & LSW_STATE_COUNT_MASK) == LSW_STATE_COUNT_MASK);
			next = v ? v + 1 : ((uint64_t)owner << LSW_STATE_OWNER_SHIFT | 1);
			break;
		default:
			return LSW_SLOW;
		}

		if (busy) {
			if (fenced)
				return LSW_BUSY;
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			fenced = 1;
			v = lsw_load(slot);
			continue;
		}
		if (v & LSW_STATE_KERNEL)
			return LSW_SLOW;
		if (lsw_cas(slot, &v, next))
			return LSW_DONE;
	}
}

/*
 * Convert a time as NT has it, in units of 100 ns: relative if it is not
 * positive, else since 1601, and never if it is the highest possible one.
 */
static inline void lsw_timer_due(struct lsw_timer_args *args, int64_t time)
{
	const int64_t epoch = 116444736000000000ll;	/* 1970 */
	uint64_t t = -(uint64_t)time;

	if (time > 0) {
		args->flags |= LSW_TIMER_ABSOLUTE;
		t = time > epoch ? time - epoch : 0;
	}
	args->due = time == INT64_MAX || t > INT64_MAX / 100 ? ~0ull : t * 100;
}

/*
 * What a query returns: the count of a semaphore, the state of an event, the
 * depth of a port.  Works whoever owns the word.
 */
static inline uint32_t lsw_fast_count(lsw_slot_t *slot)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	return lsw_load(slot) & LSW_STATE_COUNT_MASK;
}

#endif /* LSW_FAST_H */
