// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tests for what /dev/lsw adds to the ntsync ABI, and above all for the
 * interplay of lock-free user-space operations with the kernel's.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <sys/wait.h>

#include "../../lib/lsw_client.h"
#include "upstream/kselftest_harness.h"

#define MS 1000000ull

static struct lsw_dev dev;	/* also the name of the fixture */

static void sleep_ms(int ms)
{
	usleep(ms * 1000);
}

static uint64_t in_ms(int ms)
{
	return lsw_now() + ms * MS;
}

/* Run fn(arg) in a thread; the thread's result ends up in the struct. */
struct job {
	pthread_t thread;
	struct lsw_handle *objs[4];
	int n, all, alertable;
	uint32_t owner;
	uint64_t timeout;
	struct lsw_handle *alert;
	uint32_t dead_index;
	volatile int done;
	int ret;
	struct lsw_packet pkts[8];
};

static void *wait_fn(void *arg)
{
	struct job *j = arg;

	j->ret = lsw_wait_objs(&dev, j->objs, j->n, j->all, j->owner, j->timeout,
			       j->alert, &j->dead_index);
	__atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void *remove_fn(void *arg)
{
	struct job *j = arg;

	j->ret = lsw_remove(j->objs[0], j->pkts, j->n, j->timeout, j->alert);
	__atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static int kernel_owned(struct lsw_handle *h)
{
	return !!(lsw_load(h->slot) & LSW_STATE_KERNEL);
}

FIXTURE(dev) { int unused; };

FIXTURE_SETUP(dev)
{
	ASSERT_EQ(0, lsw_open_dev(&dev, "/dev/lsw"));
	ASSERT_NE(NULL, dev.arena);
}

FIXTURE_TEARDOWN(dev)
{
	lsw_close_dev(&dev);
}

/* ---- fast path ---------------------------------------------------- */

/* What user space does to the word is what the kernel sees, and vice versa. */
TEST_F(dev, state_is_shared)
{
	struct ntsync_mutex_args margs;
	struct ntsync_event_args eargs;
	struct ntsync_sem_args sargs;
	struct lsw_handle e, s, m;
	uint32_t prev;

	ASSERT_EQ(0, lsw_event(&dev, &e, 0, 0));
	ASSERT_EQ(0, lsw_sem(&dev, &s, 2, 5));
	ASSERT_EQ(0, lsw_mutex(&dev, &m, 0, 0));
	ASSERT_NE(NULL, e.slot);
	ASSERT_NE(NULL, s.slot);
	ASSERT_NE(NULL, m.slot);
	EXPECT_EQ(LSW_OBJ_EVENT, e.type);
	EXPECT_EQ(LSW_OBJ_SEM, s.type);
	EXPECT_EQ(5, s.max);
	EXPECT_EQ(LSW_OBJ_MUTEX, m.type);

	EXPECT_EQ(LSW_DONE, lsw_fast_event(e.slot, 1, &prev));
	EXPECT_EQ(0, prev);
	EXPECT_EQ(0, ioctl(e.fd, NTSYNC_IOC_EVENT_READ, &eargs));
	EXPECT_EQ(1, eargs.signaled);
	EXPECT_EQ(0, ioctl(e.fd, NTSYNC_IOC_EVENT_RESET, &prev));
	EXPECT_EQ(1, prev);
	EXPECT_EQ(LSW_BUSY, lsw_fast_acquire(e.slot, e.type, e.manual, 1));

	EXPECT_EQ(LSW_DONE, lsw_fast_sem_release(s.slot, s.max, 3, &prev));
	EXPECT_EQ(2, prev);
	EXPECT_EQ(LSW_LIMIT, lsw_fast_sem_release(s.slot, s.max, 1, &prev));
	EXPECT_EQ(LSW_LIMIT, lsw_fast_sem_release(s.slot, s.max, ~0u, &prev));
	EXPECT_EQ(LSW_DONE, lsw_fast_acquire(s.slot, s.type, 0, 1));
	EXPECT_EQ(0, ioctl(s.fd, NTSYNC_IOC_SEM_READ, &sargs));
	EXPECT_EQ(4, sargs.count);

	EXPECT_EQ(LSW_DONE, lsw_fast_acquire(m.slot, m.type, 0, 77));
	EXPECT_EQ(LSW_DONE, lsw_fast_acquire(m.slot, m.type, 0, 77));
	EXPECT_EQ(LSW_BUSY, lsw_fast_acquire(m.slot, m.type, 0, 78));
	EXPECT_EQ(0, ioctl(m.fd, NTSYNC_IOC_MUTEX_READ, &margs));
	EXPECT_EQ(77, margs.owner);
	EXPECT_EQ(2, margs.count);
	EXPECT_EQ(LSW_NOT_OWNER, lsw_fast_mutex_release(m.slot, 78, &prev));
	margs.owner = 77;
	EXPECT_EQ(0, ioctl(m.fd, NTSYNC_IOC_MUTEX_UNLOCK, &margs));
	EXPECT_EQ(2, margs.count);
	EXPECT_EQ(LSW_DONE, lsw_fast_mutex_release(m.slot, 77, &prev));
	EXPECT_EQ(1, prev);
	EXPECT_EQ(LSW_DONE, lsw_fast_acquire(m.slot, m.type, 0, 78));

	close(e.fd);
	close(s.fd);
	close(m.fd);
}

/* While somebody waits the word belongs to the kernel, and only then. */
TEST_F(dev, ownership_follows_waiters)
{
	struct lsw_handle a, b;
	struct job j = { .n = 2, .owner = 1, .timeout = ~0ull };
	int all;

	for (all = 0; all < 2; all++) {
		ASSERT_EQ(0, lsw_event(&dev, &a, 0, 0));
		ASSERT_EQ(0, lsw_event(&dev, &b, 0, 0));
		j.objs[0] = &a;
		j.objs[1] = &b;
		j.all = all;
		j.done = 0;
		EXPECT_EQ(0, kernel_owned(&a));
		pthread_create(&j.thread, NULL, wait_fn, &j);
		while (!kernel_owned(&a) || !kernel_owned(&b))
			sched_yield();
		sleep_ms(20);
		EXPECT_EQ(0, j.done);
		/* polling needs no system call even then */
		EXPECT_EQ(LSW_BUSY, lsw_fast_acquire(a.slot, a.type, 0, 2));
		EXPECT_EQ(LSW_BUSY, lsw_fast_acquire(b.slot, b.type, 0, 2));
		EXPECT_EQ(0, lsw_set_event(&b));
		if (all) {
			EXPECT_EQ(LSW_SLOW, lsw_fast_acquire(b.slot, b.type, 0, 2));
			EXPECT_EQ(1, lsw_fast_count(b.slot));
			sleep_ms(20);
			EXPECT_EQ(0, j.done);
			/* b stays signaled and kernel owned until a follows */
			EXPECT_EQ(1, kernel_owned(&b));
			EXPECT_EQ(0, lsw_set_event(&a));
		}
		pthread_join(j.thread, NULL);
		EXPECT_EQ(all ? 0 : 1, j.ret);
		EXPECT_EQ(0, lsw_load(a.slot));
		EXPECT_EQ(0, lsw_load(b.slot));
		close(a.fd);
		close(b.fd);
	}
}

TEST_F(dev, abandoned_mutex)
{
	struct ntsync_mutex_args margs;
	struct lsw_handle m;
	uint32_t owner = 5, dead = ~0u;
	struct lsw_handle *objs[1] = { &m };

	ASSERT_EQ(0, lsw_mutex(&dev, &m, 0, 0));
	EXPECT_EQ(0, lsw_wait_one(&dev, &m, 5, 0));
	EXPECT_EQ(0, ioctl(m.fd, NTSYNC_IOC_MUTEX_KILL, &owner));
	/* no fast path for abandoned mutexes */
	EXPECT_EQ(LSW_SLOW, lsw_fast_acquire(m.slot, m.type, 0, 6));
	EXPECT_EQ(-1, ioctl(m.fd, NTSYNC_IOC_MUTEX_READ, &margs));
	EXPECT_EQ(EOWNERDEAD, errno);
	EXPECT_EQ(-EOWNERDEAD, lsw_wait_objs(&dev, objs, 1, 0, 6, 0, NULL, &dead));
	EXPECT_EQ(0, dead);
	/* acquired all the same, and no longer abandoned */
	EXPECT_EQ(1, lsw_release_mutex(&m, 6));
	EXPECT_EQ(0, lsw_wait_one(&dev, &m, 7, 0));
	close(m.fd);
}

/* Slots are recycled, ids are not. */
TEST_F(dev, slot_ids)
{
	struct lsw_handle p;
	uint64_t last = 0;
	uint32_t i;

	for (i = 0; i < 100; i++) {
		ASSERT_EQ(0, lsw_port(&dev, &p));
		ASSERT_NE(NULL, p.slot);
		EXPECT_LT(last, p.slot->id);
		last = p.slot->id;
		EXPECT_EQ(0, lsw_fast_count(p.slot));
		EXPECT_EQ(0, lsw_post(&p, 1, 2, 3, 4));
		EXPECT_EQ(0, lsw_post(&p, 1, 2, 3, 4));
		EXPECT_EQ(2, lsw_fast_count(p.slot));
		close(p.fd);
	}
}

/* Owner ids that do not fit the shared word must still work. */
TEST_F(dev, large_owner)
{
	struct ntsync_mutex_args margs;
	struct lsw_handle m;

	ASSERT_EQ(0, lsw_mutex(&dev, &m, 0, 0));
	EXPECT_EQ(0, lsw_wait_one(&dev, &m, 0xfffffff0, 0));
	EXPECT_EQ(1, kernel_owned(&m));
	EXPECT_EQ(0, ioctl(m.fd, NTSYNC_IOC_MUTEX_READ, &margs));
	EXPECT_EQ(0xfffffff0, margs.owner);
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &m, 0x3ffffff0, 0));
	EXPECT_EQ(1, lsw_release_mutex(&m, 0xfffffff0));
	EXPECT_EQ(0, kernel_owned(&m));
	close(m.fd);
}

/* Slots are recycled; a new object must not inherit the old one's state. */
TEST_F(dev, slot_reuse)
{
	struct lsw_handle h[200];
	int i, round;

	for (round = 0; round < 20; round++) {
		for (i = 0; i < 200; i++) {
			ASSERT_EQ(0, lsw_event(&dev, &h[i], 1, i & 1));
			ASSERT_NE(NULL, h[i].slot);
			EXPECT_EQ(i & 1, lsw_load(h[i].slot));
		}
		for (i = 0; i < 200; i++) {
			lsw_set_event(&h[i]);
			close(h[i].fd);
		}
	}
}

/*
 * The arena is writable by every process of the instance, so the kernel must
 * survive any contents.  Correct results are not expected here, only that
 * nothing hangs or crashes.
 */
static volatile int stop;

static void *scribble_fn(void *arg)
{
	struct lsw_handle *h = arg;
	unsigned int seed = 1;

	while (!stop) {
		int i = rand_r(&seed) % 4;
		uint64_t v = (uint64_t)rand_r(&seed) << 33 ^ rand_r(&seed);

		__atomic_store_n(&h[i].slot->state, v, __ATOMIC_RELAXED);
	}
	return NULL;
}

static void *abuse_fn(void *arg)
{
	struct lsw_handle *h = arg, *objs[4] = { &h[0], &h[1], &h[2], &h[3] };
	unsigned int seed = (uintptr_t)&objs;

	while (!stop) {
		switch (rand_r(&seed) % 6) {
		case 0: lsw_set_event(&h[0]); break;
		case 1: lsw_release_sem(&h[1], 1); break;
		case 2: lsw_release_mutex(&h[2], 9); break;
		case 3: lsw_post(&h[3], 1, 2, 3, 4); break;
		case 4: lsw_wait_objs(&dev, objs, 4, 0, 9, lsw_now() + 100000, NULL, NULL); break;
		case 5: lsw_wait_objs(&dev, objs, 4, 1, 9, lsw_now() + 100000, NULL, NULL); break;
		}
	}
	return NULL;
}

TEST_F(dev, hostile_arena)
{
	struct lsw_handle h[4];
	pthread_t t[5];
	int i;

	ASSERT_EQ(0, lsw_event(&dev, &h[0], 0, 0));
	ASSERT_EQ(0, lsw_sem(&dev, &h[1], 0, 10));
	ASSERT_EQ(0, lsw_mutex(&dev, &h[2], 0, 0));
	ASSERT_EQ(0, lsw_port(&dev, &h[3]));
	stop = 0;
	pthread_create(&t[0], NULL, scribble_fn, h);
	for (i = 1; i < 5; i++)
		pthread_create(&t[i], NULL, abuse_fn, h);
	sleep(3);
	stop = 1;
	for (i = 0; i < 5; i++)
		pthread_join(t[i], NULL);
	for (i = 0; i < 4; i++)
		close(h[i].fd);
}

TEST_F(dev, mmap_limits)
{
	size_t page = sysconf(_SC_PAGESIZE);

	EXPECT_EQ(MAP_FAILED, mmap(NULL, page, PROT_READ, MAP_PRIVATE, dev.fd, 0));
	EXPECT_EQ(MAP_FAILED, mmap(NULL, page, PROT_READ | PROT_EXEC, MAP_SHARED, dev.fd, 0));
	EXPECT_EQ(MAP_FAILED, mmap(NULL, 2 * page, PROT_READ, MAP_SHARED, dev.fd,
				   dev.arena_size - page));
	/* pages that no object lives in yet are not there */
	if (!fork()) {
		signal(SIGBUS, SIG_DFL);
		(void)lsw_load(&dev.arena[dev.arena_size / 64 - 1]);
		_exit(0);
	} else {
		int status;

		wait(&status);
		EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
	}
}

/* ---- stress: nothing lost, nothing duplicated --------------------- */

#define THREADS 6
#define ROUNDS	20000

static struct lsw_handle g_mutex, g_sem, g_auto[2], g_port;
static volatile long g_plain;
static long g_acquired;
static int g_errors;

static void *mutex_stress_fn(void *arg)
{
	uint32_t owner = 100 + (uintptr_t)arg;
	int i;

	for (i = 0; i < ROUNDS; i++) {
		if (lsw_wait_one(&dev, &g_mutex, owner, ~0ull) != 0)
			__atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
		g_plain++;		/* not atomic on purpose */
		if (i % 64 == 0) {	/* recursion */
			lsw_wait_one(&dev, &g_mutex, owner, ~0ull);
			lsw_release_mutex(&g_mutex, owner);
		}
		if (lsw_release_mutex(&g_mutex, owner) != 1)
			__atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

TEST_F_TIMEOUT(dev, stress_mutex, 300)
{
	pthread_t t[THREADS];
	long i;

	g_plain = g_errors = 0;
	ASSERT_EQ(0, lsw_mutex(&dev, &g_mutex, 0, 0));
	for (i = 0; i < THREADS; i++)
		pthread_create(&t[i], NULL, mutex_stress_fn, (void *)i);
	for (i = 0; i < THREADS; i++)
		pthread_join(t[i], NULL);
	EXPECT_EQ(THREADS * ROUNDS, g_plain);
	EXPECT_EQ(0, g_errors);
	EXPECT_EQ(0, lsw_load(g_mutex.slot));
	close(g_mutex.fd);
}

static void *sem_consumer_fn(void *arg)
{
	long n = 0;
	int i = (uintptr_t)arg;

	for (;;) {
		/* mix infinite, short and polling waits */
		uint64_t timeout = i % 3 == 0 ? ~0ull : i % 3 == 1 ? lsw_now() + 20000 : 0;
		int ret = lsw_wait_one(&dev, &g_sem, 1, timeout);

		i++;
		if (ret == 0)
			n++;
		else if (ret != -ETIMEDOUT)
			__atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
		if (ret == 0 && __atomic_load_n(&stop, __ATOMIC_ACQUIRE) == 2)
			break;		/* the extra token that ends us */
	}
	__atomic_fetch_add(&g_acquired, n, __ATOMIC_RELAXED);
	return NULL;
}

static void *sem_producer_fn(void *arg)
{
	int i;

	for (i = 0; i < ROUNDS; i++)
		if (lsw_release_sem(&g_sem, 1 + i % 2) < 0)
			__atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
	return NULL;
}

TEST_F_TIMEOUT(dev, stress_semaphore, 300)
{
	const long produced = 2 * (ROUNDS + ROUNDS / 2);
	struct ntsync_sem_args sargs;
	pthread_t prod[2], cons[4];
	long i;

	g_acquired = g_errors = stop = 0;
	ASSERT_EQ(0, lsw_sem(&dev, &g_sem, 0, 0x7fffffff));
	for (i = 0; i < 4; i++)
		pthread_create(&cons[i], NULL, sem_consumer_fn, (void *)i);
	for (i = 0; i < 2; i++)
		pthread_create(&prod[i], NULL, sem_producer_fn, NULL);
	for (i = 0; i < 2; i++)
		pthread_join(prod[i], NULL);
	do {
		sleep_ms(10);
		ioctl(g_sem.fd, NTSYNC_IOC_SEM_READ, &sargs);
	} while (sargs.count);
	__atomic_store_n(&stop, 2, __ATOMIC_RELEASE);
	lsw_release_sem(&g_sem, 4);
	for (i = 0; i < 4; i++)
		pthread_join(cons[i], NULL);
	EXPECT_EQ(produced + 4, g_acquired);
	EXPECT_EQ(0, g_errors);
	EXPECT_EQ(0, lsw_load(g_sem.slot));
	close(g_sem.fd);
}

/* Lost wake-ups show up as a hang of this ping-pong. */
static void *pong_fn(void *arg)
{
	int i;

	for (i = 0; i < ROUNDS; i++) {
		if (lsw_wait_one(&dev, &g_auto[0], 1, ~0ull))
			__atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
		if (i & 1)
			sched_yield();
		lsw_set_event(&g_auto[1]);
	}
	return NULL;
}

TEST_F_TIMEOUT(dev, stress_ping_pong, 300)
{
	pthread_t t;
	int i;

	g_errors = 0;
	ASSERT_EQ(0, lsw_event(&dev, &g_auto[0], 0, 0));
	ASSERT_EQ(0, lsw_event(&dev, &g_auto[1], 0, 0));
	pthread_create(&t, NULL, pong_fn, NULL);
	for (i = 0; i < ROUNDS; i++) {
		if (i % 3 == 0) {
			EXPECT_EQ(0, lsw_signal_and_wait(&dev, &g_auto[0], &g_auto[1], 2, ~0ull));
		} else {
			EXPECT_EQ(0, lsw_set_event(&g_auto[0]));
			EXPECT_EQ(0, lsw_wait_one(&dev, &g_auto[1], 2, ~0ull));
		}
	}
	pthread_join(t, NULL);
	EXPECT_EQ(0, g_errors);
	close(g_auto[0].fd);
	close(g_auto[1].fd);
}

/*
 * Dining philosophers with wait-all: forks are auto-reset events that are put
 * back lock-free.  Checks atomicity (no fork held twice) and progress.
 */
static struct lsw_handle forks[5];
static int fork_users[5];

static void *philosopher_fn(void *arg)
{
	int me = (uintptr_t)arg, i;
	int left = me, right = (me + 1) % 5;
	struct lsw_handle *objs[2] = { &forks[left], &forks[right] };

	for (i = 0; i < ROUNDS / 5; i++) {
		int ret = lsw_wait_objs(&dev, objs, 2, 1, 1 + me,
					i % 4 ? ~0ull : lsw_now() + 50000, NULL, NULL);
		if (ret == -ETIMEDOUT) {
			i--;
			continue;
		}
		if (ret || __atomic_add_fetch(&fork_users[left], 1, __ATOMIC_SEQ_CST) != 1 ||
		    __atomic_add_fetch(&fork_users[right], 1, __ATOMIC_SEQ_CST) != 1)
			__atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
		__atomic_fetch_sub(&fork_users[left], 1, __ATOMIC_SEQ_CST);
		__atomic_fetch_sub(&fork_users[right], 1, __ATOMIC_SEQ_CST);
		lsw_set_event(&forks[left]);
		lsw_set_event(&forks[right]);
	}
	return NULL;
}

TEST_F_TIMEOUT(dev, stress_wait_all, 300)
{
	pthread_t t[5];
	long i;

	g_errors = 0;
	for (i = 0; i < 5; i++)
		ASSERT_EQ(0, lsw_event(&dev, &forks[i], 0, 1));
	for (i = 0; i < 5; i++)
		pthread_create(&t[i], NULL, philosopher_fn, (void *)i);
	for (i = 0; i < 5; i++)
		pthread_join(t[i], NULL);
	EXPECT_EQ(0, g_errors);
	for (i = 0; i < 5; i++) {
		EXPECT_EQ(1, lsw_load(forks[i].slot));
		close(forks[i].fd);
	}
}

/* ---- signal and wait ---------------------------------------------- */

TEST_F(dev, signal_and_wait)
{
	struct lsw_handle e, s, m, full;

	ASSERT_EQ(0, lsw_event(&dev, &e, 1, 0));
	ASSERT_EQ(0, lsw_sem(&dev, &s, 0, 1));
	ASSERT_EQ(0, lsw_mutex(&dev, &m, 3, 1));
	ASSERT_EQ(0, lsw_sem(&dev, &full, 1, 1));

	/* the object signaled may be the one waited for */
	EXPECT_EQ(0, lsw_signal_and_wait(&dev, &s, &s, 3, 0));
	EXPECT_EQ(-ETIMEDOUT, lsw_signal_and_wait(&dev, &e, &s, 3, in_ms(5)));
	EXPECT_EQ(1, lsw_load(e.slot));

	/* if the signal fails, nothing is waited for or consumed */
	EXPECT_EQ(-EPERM, lsw_signal_and_wait(&dev, &m, &full, 4, 0));
	EXPECT_EQ(-EOVERFLOW, lsw_signal_and_wait(&dev, &full, &full, 4, 0));
	EXPECT_EQ(1, lsw_load(full.slot));
	EXPECT_EQ(0, lsw_signal_and_wait(&dev, &m, &full, 3, 0));
	EXPECT_EQ(0, lsw_load(m.slot));
	EXPECT_EQ(0, lsw_load(full.slot));

	close(e.fd);
	close(s.fd);
	close(m.fd);
	close(full.fd);
}

static void nop_handler(int sig)
{
}

static struct lsw_handle eintr_sem, eintr_event;

static void *eintr_fn(void *arg)
{
	return (void *)(long)lsw_signal_and_wait(&dev, &eintr_sem, &eintr_event, 1, ~0ull);
}

/* A signal handler interrupting the wait must not repeat the signal half. */
TEST_F(dev, signal_and_wait_signals_once)
{
	struct sigaction sa = { .sa_handler = nop_handler };
	int i, restart;
	pthread_t t;
	void *ret;

	for (restart = 0; restart < 2; restart++) {
		sa.sa_flags = restart ? SA_RESTART : 0;
		sigaction(SIGUSR1, &sa, NULL);
		ASSERT_EQ(0, lsw_sem(&dev, &eintr_sem, 0, 100));
		ASSERT_EQ(0, lsw_event(&dev, &eintr_event, 0, 0));
		pthread_create(&t, NULL, eintr_fn, NULL);
		for (i = 0; i < 10; i++) {
			sleep_ms(10);
			pthread_kill(t, SIGUSR1);
		}
		sleep_ms(10);
		EXPECT_EQ(1, lsw_load(eintr_sem.slot));
		lsw_set_event(&eintr_event);
		pthread_join(t, &ret);
		EXPECT_EQ(NULL, ret);
		EXPECT_EQ(1, lsw_load(eintr_sem.slot));
		close(eintr_sem.fd);
		close(eintr_event.fd);
	}
}

/* ---- completion ports --------------------------------------------- */

TEST_F(dev, port_basic)
{
	struct lsw_packet pkts[8];
	struct lsw_handle port, *objs[1] = { &port };
	struct ntsync_event_args dummy;
	uint32_t depth;
	int i;

	ASSERT_EQ(0, lsw_port(&dev, &port));
	EXPECT_EQ(LSW_OBJ_PORT, port.type);
	EXPECT_EQ(-ETIMEDOUT, lsw_remove(&port, pkts, 8, 0, NULL));
	EXPECT_EQ(-ETIMEDOUT, lsw_remove(&port, pkts, 8, in_ms(5), NULL));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_objs(&dev, objs, 1, 0, 1, 0, NULL, NULL));

	for (i = 0; i < 5; i++)
		EXPECT_EQ(0, lsw_post(&port, i, i * 10, 0xc0000000 + i, 1ull << 40));
	EXPECT_EQ(0, ioctl(port.fd, LSW_IOC_PORT_QUERY, &depth));
	EXPECT_EQ(5, depth);
	EXPECT_EQ(5, lsw_load(port.slot) & LSW_STATE_COUNT_MASK);
	EXPECT_EQ(1, kernel_owned(&port));

	/* waiting on the handle takes nothing off the queue */
	EXPECT_EQ(0, lsw_wait_objs(&dev, objs, 1, 0, 1, 0, NULL, NULL));

	EXPECT_EQ(1, lsw_remove(&port, pkts, 1, 0, NULL));
	EXPECT_EQ(0, pkts[0].key);
	EXPECT_EQ(4, lsw_remove(&port, pkts, 8, 0, NULL));
	for (i = 0; i < 4; i++) {
		EXPECT_EQ(i + 1, pkts[i].key);
		EXPECT_EQ((i + 1) * 10, pkts[i].value);
		EXPECT_EQ(0xc0000001 + i, pkts[i].status);
		EXPECT_EQ(1ull << 40, pkts[i].information);
	}
	EXPECT_EQ(-ETIMEDOUT, lsw_remove(&port, pkts, 8, 0, NULL));

	/* wrong object types */
	EXPECT_EQ(-1, ioctl(port.fd, NTSYNC_IOC_EVENT_READ, &dummy));
	EXPECT_EQ(EINVAL, errno);
	/* packets still queued when the port goes away are freed */
	EXPECT_EQ(0, lsw_post(&port, 1, 2, 3, 4));
	close(port.fd);
}

/* Most recent waiter first, one packet each. */
TEST_F(dev, port_lifo_waiters)
{
	struct lsw_handle port;
	struct job j[3] = { };
	int i;

	ASSERT_EQ(0, lsw_port(&dev, &port));
	for (i = 0; i < 3; i++) {
		j[i].objs[0] = &port;
		j[i].n = 8;
		j[i].timeout = ~0ull;
		pthread_create(&j[i].thread, NULL, remove_fn, &j[i]);
		sleep_ms(100);
	}
	for (i = 2; i >= 0; i--) {
		EXPECT_EQ(0, lsw_post(&port, i, 0, 0, 0));
		pthread_join(j[i].thread, NULL);
		EXPECT_EQ(1, j[i].ret);
		EXPECT_EQ(i, j[i].pkts[0].key);
	}
	close(port.fd);
}

TEST_F(dev, port_alert)
{
	struct lsw_handle port, alert;
	struct lsw_packet pkts[2];
	struct job j = { .n = 1, .timeout = ~0ull };

	ASSERT_EQ(0, lsw_port(&dev, &port));
	ASSERT_EQ(0, lsw_event(&dev, &alert, 1, 0));
	j.objs[0] = &port;
	j.alert = &alert;
	pthread_create(&j.thread, NULL, remove_fn, &j);
	sleep_ms(50);
	EXPECT_EQ(0, j.done);
	EXPECT_EQ(0, lsw_set_event(&alert));
	pthread_join(j.thread, NULL);
	EXPECT_EQ(0, j.ret);

	/* packets win over the alert */
	EXPECT_EQ(0, lsw_post(&port, 1, 2, 3, 4));
	EXPECT_EQ(1, lsw_remove(&port, pkts, 2, 0, &alert));
	EXPECT_EQ(0, lsw_remove(&port, pkts, 2, 0, &alert));
	close(port.fd);
	close(alert.fd);
}

TEST_F(dev, port_alert_type)
{
	struct lsw_handle port, mutex, other;
	struct lsw_packet pkt = { .key = 1 };
	uint32_t prev;

	ASSERT_EQ(0, lsw_port(&dev, &port));
	ASSERT_EQ(0, lsw_port(&dev, &other));
	ASSERT_EQ(0, lsw_mutex(&dev, &mutex, 0, 0));
	ASSERT_EQ(0, ioctl(other.fd, LSW_IOC_PORT_POST, &pkt));

	EXPECT_EQ(-EINVAL, lsw_remove(&port, &pkt, 1, in_ms(10), &mutex));
	EXPECT_EQ(-EINVAL, lsw_remove(&port, &pkt, 1, in_ms(10), &other));
	/* neither has lost anything */
	EXPECT_EQ(0, ioctl(other.fd, LSW_IOC_PORT_QUERY, &prev));
	EXPECT_EQ(1, prev);
	EXPECT_EQ(0, lsw_load(mutex.slot) & ~LSW_STATE_KERNEL);
	close(other.fd);
	close(mutex.fd);
	close(port.fd);
}

static int write_param(const char *name, const char *value)
{
	char path[100];
	int fd, ret;

	snprintf(path, sizeof(path), "/sys/module/lsw/parameters/%s", name);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	ret = write(fd, value, strlen(value)) == strlen(value) ? 0 : -1;
	close(fd);
	return ret;
}

/* How much can be queued: as much as one user may have, not more. */
TEST_F_TIMEOUT(dev, user_limit, 300)
{
	struct lsw_handle port, port2;
	struct lsw_packet pkts[64] = { };
	struct lsw_dev dev2;
	uint32_t depth;
	int n, status;
	pid_t pid;

	if (write_param("max_user_mb", "1"))
		SKIP(return, "not root");
	ASSERT_EQ(0, lsw_port(&dev, &port));
	for (n = 0; n < 100000; n++)
		if (ioctl(port.fd, LSW_IOC_PORT_POST, &pkts[0]))
			break;
	EXPECT_EQ(ENOMEM, errno);
	EXPECT_GT(n, 4000);
	EXPECT_LT(n, 40000);

	/* also with another file */
	ASSERT_EQ(0, lsw_open_dev(&dev2, "/dev/lsw"));
	ASSERT_EQ(0, lsw_port(&dev2, &port2));
	EXPECT_EQ(-1, ioctl(port2.fd, LSW_IOC_PORT_POST, &pkts[0]));
	close(port2.fd);
	lsw_close_dev(&dev2);

	/* somebody else's packets don't count */
	pid = fork();
	if (!pid) {
		if (setgid(65534) || setuid(65534) || lsw_open_dev(&dev2, "/dev/lsw") ||
		    lsw_port(&dev2, &port2))
			_exit(1);
		_exit(ioctl(port2.fd, LSW_IOC_PORT_POST, &pkts[0]) ? 2 : 0);
	}
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_EQ(0, status);

	/* and there is space again for each that is taken out, or dropped */
	EXPECT_EQ(64, lsw_remove(&port, pkts, 64, 0, NULL));
	for (depth = 0; depth < 100; depth++)
		if (ioctl(port.fd, LSW_IOC_PORT_POST, &pkts[0]))
			break;
	EXPECT_EQ(64, depth);
	close(port.fd);
	ASSERT_EQ(0, lsw_port(&dev, &port));
	EXPECT_EQ(0, ioctl(port.fd, LSW_IOC_PORT_POST, &pkts[0]));
	EXPECT_EQ(0, write_param("max_user_mb", "0"));
	close(port.fd);
}

/*
 * execve() can fail after the module has seen that this is a program for the
 * loader: when there is no space left for the arguments that it adds.
 */
TEST_F_TIMEOUT(dev, exec_without_space, 300)
{
	static const char loader[] = "/tmp/lsw-test-loader", exe[] = "/tmp/lsw-test.exe";
	static const char code[] = "#!/bin/true\n";
	struct rlimit limit = { 512 << 10, 512 << 10 };
	unsigned char pe[0x200] = "MZ";
	static char arg[131072];
	int fd, i, status, ran = 0, failed = 0;
	char old[256] = "";
	pid_t pid;

	fd = open("/sys/module/lsw/parameters/loader", O_RDONLY);
	if (fd < 0 || read(fd, old, sizeof(old) - 1) <= 0 || write_param("loader", loader))
		SKIP(return, "not root");
	close(fd);

	pe[0x3c] = 0x40;
	memcpy(pe + 0x40, "PE\0\0\x64\x86", 6);
	pe[0x40 + 20] = 0xf0;		/* size of the optional header */
	pe[0x40 + 22] = 2;		/* executable */
	pe[0x40 + 24] = 0x0b;		/* 64-bit */
	pe[0x40 + 25] = 0x02;
	pe[0x40 + 24 + 68] = 3;		/* console */
	fd = open(exe, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(sizeof(pe), write(fd, pe, sizeof(pe)));
	close(fd);
	fd = open(loader, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(sizeof(code) - 1, write(fd, code, sizeof(code) - 1));
	close(fd);

	for (i = 1; i < 400; i += 3) {
		pid = fork();
		if (!pid) {
			char *args[] = { "", arg, NULL }, *env[] = { NULL };

			memset(arg, 'x', sizeof(arg) - i);
			setrlimit(RLIMIT_STACK, &limit);
			execve(exe, args, env);
			_exit(errno == E2BIG ? 100 : 101);
		}
		ASSERT_EQ(pid, waitpid(pid, &status, 0));
		if (WEXITSTATUS(status) == 100)
			failed++;
		else if (!status)
			ran++;
	}
	EXPECT_GT(failed, 0);
	EXPECT_GT(ran, 0);

	/* nobody uses the loader now */
	fd = open(loader, O_WRONLY);
	EXPECT_GE(fd, 0) TH_LOG("%s", strerror(errno));
	close(fd);
	EXPECT_EQ(0, write_param("loader", old));
	unlink(loader);
	unlink(exe);
}

TEST_F(dev, port_shutdown)
{
	struct lsw_handle port;
	struct lsw_packet pkt;
	struct job j[2] = { };
	int i;

	ASSERT_EQ(0, lsw_port(&dev, &port));
	for (i = 0; i < 2; i++) {
		j[i].objs[0] = &port;
		j[i].n = 1;
		j[i].timeout = ~0ull;
		pthread_create(&j[i].thread, NULL, remove_fn, &j[i]);
	}
	sleep_ms(50);
	EXPECT_EQ(0, ioctl(port.fd, LSW_IOC_PORT_SHUTDOWN));
	for (i = 0; i < 2; i++) {
		pthread_join(j[i].thread, NULL);
		EXPECT_EQ(-EOWNERDEAD, j[i].ret);
	}
	EXPECT_EQ(-EOWNERDEAD, lsw_remove(&port, &pkt, 1, ~0ull, NULL));
	close(port.fd);
}

static uint8_t *seen;

static void *port_producer_fn(void *arg)
{
	long i, base = (long)arg * ROUNDS;

	for (i = 0; i < ROUNDS; i++)
		if (lsw_post(&g_port, base + i, 0, 0, 0))
			__atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
	return NULL;
}

static void *port_consumer_fn(void *arg)
{
	struct lsw_packet pkts[8];
	int i, n, max = 1 + (long)arg * 3;

	for (;;) {
		n = lsw_remove(&g_port, pkts, max, ~0ull, NULL);
		if (n == -EOWNERDEAD)
			return NULL;
		if (n <= 0)
			__atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
		for (i = 0; i < n; i++)
			__atomic_fetch_add(&seen[pkts[i].key], 1, __ATOMIC_RELAXED);
	}
}

TEST_F_TIMEOUT(dev, stress_port, 300)
{
	pthread_t prod[3], cons[3];
	uint32_t depth;
	long i, bad = 0;

	g_errors = 0;
	seen = calloc(3, ROUNDS);
	ASSERT_EQ(0, lsw_port(&dev, &g_port));
	for (i = 0; i < 3; i++) {
		pthread_create(&cons[i], NULL, port_consumer_fn, (void *)i);
		pthread_create(&prod[i], NULL, port_producer_fn, (void *)i);
	}
	for (i = 0; i < 3; i++)
		pthread_join(prod[i], NULL);
	do {
		sleep_ms(10);
		ioctl(g_port.fd, LSW_IOC_PORT_QUERY, &depth);
	} while (depth);
	ioctl(g_port.fd, LSW_IOC_PORT_SHUTDOWN);
	for (i = 0; i < 3; i++)
		pthread_join(cons[i], NULL);
	for (i = 0; i < 3 * ROUNDS; i++)
		bad += seen[i] != 1;
	EXPECT_EQ(0, bad);
	EXPECT_EQ(0, g_errors);
	free(seen);
	close(g_port.fd);
}

/* ---- wait packets ------------------------------------------------- */

TEST_F(dev, wait_packet_basic)
{
	struct lsw_handle port, autoev, manual, sem, packet, other;
	struct lsw_packet pkts[4];
	struct lsw_associate_args args = { };

	ASSERT_EQ(0, lsw_port(&dev, &port));
	ASSERT_EQ(0, lsw_event(&dev, &autoev, 0, 0));
	ASSERT_EQ(0, lsw_event(&dev, &manual, 1, 1));
	ASSERT_EQ(0, lsw_sem(&dev, &sem, 0, 5));
	ASSERT_EQ(0, lsw_wait_packet(&dev, &packet));
	ASSERT_EQ(0, lsw_wait_packet(&dev, &other));
	EXPECT_EQ(LSW_OBJ_WAIT_PACKET, packet.type);

	EXPECT_EQ(LSW_CANCEL_NOT_IN_USE, lsw_cancel(&packet, 0));
	EXPECT_EQ(LSW_CANCEL_NOT_IN_USE, lsw_cancel(&packet, 1));

	/* not signaled yet */
	args.packet = (struct lsw_packet){ .key = 1, .value = 2, .information = 1ull << 33,
					   .status = 0xc0000001 };
	args.port = port.fd;
	args.target = autoev.fd;
	args.signaled = 1;
	EXPECT_EQ(0, ioctl(packet.fd, LSW_IOC_WAIT_PACKET_ASSOCIATE, &args));
	EXPECT_EQ(0, args.signaled);
	EXPECT_EQ(1, kernel_owned(&autoev));
	EXPECT_EQ(-ETIMEDOUT, lsw_remove(&port, pkts, 4, 0, NULL));
	EXPECT_EQ(-EBUSY, lsw_associate(&packet, &port, &autoev, 5, 6));
	EXPECT_EQ(0, lsw_set_event(&autoev));
	/* the wait took the signal with it */
	EXPECT_EQ(0, kernel_owned(&autoev));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &autoev, 1, 0));
	/* it is in use for as long as it is in the port */
	EXPECT_EQ(-EBUSY, lsw_associate(&packet, &port, &autoev, 5, 6));
	EXPECT_EQ(LSW_CANCEL_PENDING, lsw_cancel(&packet, 0));
	EXPECT_EQ(1, lsw_remove(&port, pkts, 4, 0, NULL));
	EXPECT_EQ(1, pkts[0].key);
	EXPECT_EQ(2, pkts[0].value);
	EXPECT_EQ(1ull << 33, pkts[0].information);
	EXPECT_EQ(0xc0000001, pkts[0].status);
	EXPECT_EQ(LSW_CANCEL_NOT_IN_USE, lsw_cancel(&packet, 1));
	/* and waits just once */
	EXPECT_EQ(0, lsw_set_event(&autoev));
	EXPECT_EQ(-ETIMEDOUT, lsw_remove(&port, pkts, 4, 0, NULL));

	/* signaled already */
	EXPECT_EQ(1, lsw_associate(&packet, &port, &autoev, 3, 4));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &autoev, 1, 0));
	EXPECT_EQ(1, lsw_associate(&other, &port, &manual, 7, 8));
	EXPECT_EQ(0, lsw_wait_one(&dev, &manual, 1, 0));
	EXPECT_EQ(2, lsw_remove(&port, pkts, 4, 0, NULL));
	EXPECT_EQ(3, pkts[0].key);
	EXPECT_EQ(7, pkts[1].key);

	/* take a message back */
	EXPECT_EQ(1, lsw_associate(&packet, &port, &manual, 1, 0));
	EXPECT_EQ(1, lsw_associate(&other, &port, &manual, 2, 0));
	EXPECT_EQ(LSW_CANCEL_DONE, lsw_cancel(&packet, 1));
	EXPECT_EQ(1, lsw_remove(&port, pkts, 4, 0, NULL));
	EXPECT_EQ(2, pkts[0].key);

	/* cancel a wait */
	EXPECT_EQ(0, lsw_associate(&packet, &port, &sem, 1, 0));
	EXPECT_EQ(0, lsw_associate(&other, &port, &sem, 2, 0));
	EXPECT_EQ(LSW_CANCEL_DONE, lsw_cancel(&packet, 0));
	EXPECT_EQ(LSW_CANCEL_NOT_IN_USE, lsw_cancel(&packet, 0));
	EXPECT_EQ(0, lsw_release_sem(&sem, 2));
	EXPECT_EQ(1, lsw_load(sem.slot) & LSW_STATE_COUNT_MASK);
	EXPECT_EQ(1, lsw_remove(&port, pkts, 4, 0, NULL));
	EXPECT_EQ(2, pkts[0].key);

	close(port.fd);
	close(autoev.fd);
	close(manual.fd);
	close(sem.fd);
	close(packet.fd);
	close(other.fd);
}

TEST_F(dev, wait_packet_invalid)
{
	struct lsw_handle port, event, mutex, packet, bad = { .fd = -1 };
	struct lsw_associate_args args = { };
	struct lsw_packet pkt;

	ASSERT_EQ(0, lsw_port(&dev, &port));
	ASSERT_EQ(0, lsw_event(&dev, &event, 0, 1));
	ASSERT_EQ(0, lsw_mutex(&dev, &mutex, 0, 0));
	ASSERT_EQ(0, lsw_wait_packet(&dev, &packet));

	EXPECT_EQ(-EINVAL, lsw_associate(&packet, &event, &event, 0, 0));
	EXPECT_EQ(-EINVAL, lsw_associate(&packet, &bad, &event, 0, 0));
	EXPECT_EQ(-EINVAL, lsw_associate(&packet, &port, &bad, 0, 0));
	EXPECT_EQ(-EINVAL, lsw_associate(&event, &port, &event, 0, 0));
	EXPECT_EQ(-EOPNOTSUPP, lsw_associate(&packet, &port, &mutex, 0, 0));
	EXPECT_EQ(-EOPNOTSUPP, lsw_associate(&packet, &port, &packet, 0, 0));
	EXPECT_EQ(-EINVAL, lsw_cancel(&event, 0));
	EXPECT_EQ(-1, ioctl(packet.fd, LSW_IOC_WAIT_PACKET_ASSOCIATE, NULL));
	EXPECT_EQ(EFAULT, errno);
	args.port = port.fd;
	args.target = event.fd;
	args.pad = 1;
	EXPECT_EQ(-1, ioctl(packet.fd, LSW_IOC_WAIT_PACKET_ASSOCIATE, &args));
	EXPECT_EQ(EINVAL, errno);

	/* nothing of that had an effect */
	EXPECT_EQ(0, lsw_wait_one(&dev, &event, 1, 0));
	EXPECT_EQ(-ETIMEDOUT, lsw_remove(&port, &pkt, 1, 0, NULL));
	/* waiting on a wait packet is pointless, but not harmful */
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &packet, 1, in_ms(1)));

	close(port.fd);
	close(event.fd);
	close(mutex.fd);
	close(packet.fd);
}

/* Everything can be closed in any order. */
TEST_F(dev, wait_packet_close)
{
	struct lsw_handle port, event, packet, dup_event;
	struct lsw_packet pkt;

	ASSERT_EQ(0, lsw_port(&dev, &port));
	ASSERT_EQ(0, lsw_event(&dev, &event, 0, 0));

	/* the packet while it waits */
	ASSERT_EQ(0, lsw_wait_packet(&dev, &packet));
	EXPECT_EQ(0, lsw_associate(&packet, &port, &event, 1, 0));
	close(packet.fd);
	EXPECT_EQ(0, lsw_set_event(&event));
	EXPECT_EQ(0, lsw_wait_one(&dev, &event, 1, 0));
	EXPECT_EQ(-ETIMEDOUT, lsw_remove(&port, &pkt, 1, 0, NULL));

	/* the packet while it is in the port */
	ASSERT_EQ(0, lsw_wait_packet(&dev, &packet));
	EXPECT_EQ(0, lsw_associate(&packet, &port, &event, 1, 0));
	EXPECT_EQ(0, lsw_set_event(&event));
	close(packet.fd);
	EXPECT_EQ(-ETIMEDOUT, lsw_remove(&port, &pkt, 1, 0, NULL));

	/* the target */
	ASSERT_EQ(0, lsw_wait_packet(&dev, &packet));
	EXPECT_EQ(0, lsw_associate(&packet, &port, &event, 1, 0));
	dup_event = event;
	dup_event.fd = dup(event.fd);
	close(event.fd);
	EXPECT_EQ(0, lsw_set_event(&dup_event));
	EXPECT_EQ(1, lsw_remove(&port, &pkt, 1, 0, NULL));
	EXPECT_EQ(0, lsw_associate(&packet, &port, &dup_event, 1, 0));
	close(dup_event.fd);

	/* the port */
	close(port.fd);
	EXPECT_EQ(LSW_CANCEL_DONE, lsw_cancel(&packet, 1));
	close(packet.fd);

	ASSERT_EQ(0, lsw_port(&dev, &port));
	ASSERT_EQ(0, lsw_event(&dev, &event, 1, 1));
	ASSERT_EQ(0, lsw_wait_packet(&dev, &packet));
	EXPECT_EQ(1, lsw_associate(&packet, &port, &event, 1, 0));
	close(port.fd);
	EXPECT_EQ(LSW_CANCEL_DONE, lsw_cancel(&packet, 1));
	close(packet.fd);
	close(event.fd);
}

/* A packet that waits on a port, and what a thread and a packet wait for at once. */
TEST_F(dev, wait_packet_chain)
{
	struct lsw_handle port[2], packet[2], event;
	struct lsw_packet pkt;
	struct job j = { .n = 1, .owner = 1, .timeout = ~0ull };
	int i;

	for (i = 0; i < 2; i++) {
		ASSERT_EQ(0, lsw_port(&dev, &port[i]));
		ASSERT_EQ(0, lsw_wait_packet(&dev, &packet[i]));
	}
	ASSERT_EQ(0, lsw_event(&dev, &event, 0, 0));
	EXPECT_EQ(0, lsw_associate(&packet[0], &port[0], &event, 1, 0));
	EXPECT_EQ(0, lsw_associate(&packet[1], &port[1], &port[0], 2, 0));
	EXPECT_EQ(0, lsw_set_event(&event));
	EXPECT_EQ(1, lsw_remove(&port[1], &pkt, 1, 0, NULL));
	EXPECT_EQ(2, pkt.key);
	EXPECT_EQ(1, lsw_remove(&port[0], &pkt, 1, 0, NULL));
	EXPECT_EQ(1, pkt.key);

	/* first come, first served */
	EXPECT_EQ(0, lsw_associate(&packet[0], &port[0], &event, 1, 0));
	j.objs[0] = &event;
	pthread_create(&j.thread, NULL, wait_fn, &j);
	sleep_ms(50);
	EXPECT_EQ(0, lsw_associate(&packet[1], &port[1], &event, 2, 0));
	EXPECT_EQ(0, lsw_set_event(&event));
	EXPECT_EQ(1, lsw_remove(&port[0], &pkt, 1, 0, NULL));
	EXPECT_EQ(0, j.done);
	EXPECT_EQ(0, lsw_set_event(&event));
	pthread_join(j.thread, NULL);
	EXPECT_EQ(0, j.ret);
	EXPECT_EQ(-ETIMEDOUT, lsw_remove(&port[1], &pkt, 1, 0, NULL));
	EXPECT_EQ(0, lsw_set_event(&event));
	EXPECT_EQ(1, lsw_remove(&port[1], &pkt, 1, 0, NULL));

	close(event.fd);
	for (i = 0; i < 2; i++) {
		close(port[i].fd);
		close(packet[i].fd);
	}
}

/*
 * Threads release a semaphore; packets that wait for it are associated again as
 * soon as they come out of the port, and cancelled at random in between.  In the
 * end every count must be accounted for.
 */
static struct lsw_handle g_packets[4];
static pthread_mutex_t g_plock[4];
static long g_taken, g_cancelled;

static void associate_again(long n)
{
	int ret;

	ret = lsw_associate(&g_packets[n], &g_port, &g_sem, n, 0);
	if (ret < 0)
		__atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
}

static void *packet_producer_fn(void *arg)
{
	int i;

	for (i = 0; i < ROUNDS; i++)
		while (lsw_release_sem(&g_sem, 1) < 0)
			sched_yield();		/* the semaphore is at its limit */
	return NULL;
}

static void *packet_consumer_fn(void *arg)
{
	struct lsw_packet pkts[4];
	int i, n;

	while ((n = lsw_remove(&g_port, pkts, 4, ~0ull, NULL)) > 0) {
		__atomic_fetch_add(&g_taken, n, __ATOMIC_RELAXED);
		for (i = 0; i < n; i++) {
			pthread_mutex_lock(&g_plock[pkts[i].key]);
			associate_again(pkts[i].key);
			pthread_mutex_unlock(&g_plock[pkts[i].key]);
		}
	}
	return NULL;
}

static void *packet_cancel_fn(void *arg)
{
	unsigned int i = 0;

	while (!stop) {
		long n = i++ % 4;
		uint32_t before;

		pthread_mutex_lock(&g_plock[n]);
		/* a semaphore count is lost if the message was in the port already */
		before = lsw_cancel(&g_packets[n], 0);
		if (before == LSW_CANCEL_DONE) {
			associate_again(n);
		} else if (before == LSW_CANCEL_PENDING &&
			   lsw_cancel(&g_packets[n], 1) == LSW_CANCEL_DONE) {
			__atomic_fetch_add(&g_cancelled, 1, __ATOMIC_RELAXED);
			associate_again(n);
		}
		pthread_mutex_unlock(&g_plock[n]);
		if (!(i % 64))
			sched_yield();
	}
	return NULL;
}

TEST_F_TIMEOUT(dev, stress_wait_packet, 300)
{
	pthread_t prod[2], cons[2], cancel;
	struct ntsync_sem_args args;
	uint32_t depth;
	long i;

	g_errors = 0;
	g_taken = g_cancelled = 0;
	stop = 0;
	ASSERT_EQ(0, lsw_port(&dev, &g_port));
	ASSERT_EQ(0, lsw_sem(&dev, &g_sem, 0, 1000));
	for (i = 0; i < 4; i++) {
		pthread_mutex_init(&g_plock[i], NULL);
		ASSERT_EQ(0, lsw_wait_packet(&dev, &g_packets[i]));
		associate_again(i);
	}
	for (i = 0; i < 2; i++) {
		pthread_create(&cons[i], NULL, packet_consumer_fn, NULL);
		pthread_create(&prod[i], NULL, packet_producer_fn, NULL);
	}
	pthread_create(&cancel, NULL, packet_cancel_fn, NULL);
	for (i = 0; i < 2; i++)
		pthread_join(prod[i], NULL);
	stop = 1;
	pthread_join(cancel, NULL);
	do {
		sleep_ms(10);
		ioctl(g_port.fd, LSW_IOC_PORT_QUERY, &depth);
		ioctl(g_sem.fd, NTSYNC_IOC_SEM_READ, &args);
	} while (depth || args.count);
	ioctl(g_port.fd, LSW_IOC_PORT_SHUTDOWN);
	for (i = 0; i < 2; i++)
		pthread_join(cons[i], NULL);
	EXPECT_EQ(2 * ROUNDS, g_taken + g_cancelled);
	EXPECT_EQ(0, g_errors);
	for (i = 0; i < 4; i++) {
		EXPECT_EQ(LSW_CANCEL_DONE, lsw_cancel(&g_packets[i], 0));
		close(g_packets[i].fd);
	}
	close(g_sem.fd);
	close(g_port.fd);
}

/* A thread ends: all its mutexes know, also one that has no name any more. */
TEST_F(dev, abandon)
{
	struct lsw_handle m[4];
	struct job job = { .n = 1, .owner = 9, .timeout = in_ms(10000) };
	uint32_t owner = 0;
	int i;

	ASSERT_TRUE(dev.features & LSW_FEAT_ABANDON);
	for (i = 0; i < 4; i++)
		ASSERT_EQ(0, lsw_mutex(&dev, &m[i], i == 3 ? 8 : i ? 7 : 0, !!i));
	EXPECT_EQ(-1, ioctl(dev.fd, LSW_IOC_ABANDON, &owner));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, ioctl(dev.fd, LSW_IOC_ABANDON, NULL));
	EXPECT_EQ(EFAULT, errno);

	job.objs[0] = &m[2];
	pthread_create(&job.thread, NULL, wait_fn, &job);
	sleep_ms(50);
	EXPECT_EQ(0, job.done);
	close(m[2].fd);

	EXPECT_EQ(0, lsw_abandon(&dev, 6));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &m[1], 9, 0));
	EXPECT_EQ(0, lsw_wait_one(&dev, &m[0], 7, 0));
	EXPECT_EQ(0, lsw_abandon(&dev, 7));
	pthread_join(job.thread, NULL);
	EXPECT_EQ(-EOWNERDEAD, job.ret);
	EXPECT_EQ(-EOWNERDEAD, lsw_wait_one(&dev, &m[0], 9, 0));
	EXPECT_EQ(-EOWNERDEAD, lsw_wait_one(&dev, &m[1], 9, 0));
	EXPECT_EQ(0, lsw_wait_one(&dev, &m[1], 9, 0));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &m[3], 9, 0));
	close(m[0].fd);
	close(m[1].fd);
	close(m[3].fd);
}

/* ---- timers ------------------------------------------------------- */

static uint64_t realtime(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

TEST_F(dev, timer_basic)
{
	struct lsw_timer_info info;
	struct lsw_handle t, m, e;
	uint32_t val = 0;
	uint64_t start;
	int i;

	ASSERT_TRUE(dev.features & LSW_FEAT_TIMERS);
	ASSERT_EQ(0, lsw_timer(&dev, &t, 0));
	ASSERT_EQ(0, lsw_timer(&dev, &m, 1));
	ASSERT_EQ(0, lsw_event(&dev, &e, 0, 0));
	EXPECT_EQ(LSW_OBJ_EVENT, t.type);
	EXPECT_EQ(-EINVAL, lsw_set_timer(&e, 0, 0, 0));
	EXPECT_EQ(-EINVAL, lsw_cancel_timer(&e));
	EXPECT_EQ(-1, ioctl(e.fd, LSW_IOC_TIMER_QUERY, &info));
	EXPECT_EQ(-EINVAL, lsw_set_timer(&t, 0, 0, 8));

	/* never set */
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &t, 1, 0));
	EXPECT_EQ(0, lsw_cancel_timer(&t));
	EXPECT_EQ(0, ioctl(t.fd, LSW_IOC_TIMER_QUERY, &info));
	EXPECT_LT(info.remaining, 0);
	EXPECT_EQ(0, info.signaled);

	/* at once */
	EXPECT_EQ(0, lsw_set_timer(&t, 0, 0, 0));
	EXPECT_EQ(0, lsw_wait_one(&dev, &t, 1, 0));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &t, 1, 0));
	EXPECT_EQ(0, lsw_set_timer(&t, realtime() - MS, 0, LSW_TIMER_ABSOLUTE));
	EXPECT_EQ(1, lsw_set_timer(&t, 0, 0, LSW_TIMER_ABSOLUTE));
	/* setting it takes the signal back */
	EXPECT_EQ(1, lsw_set_timer(&t, 20 * MS, 0, 0));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &t, 1, 0));

	/* relative, with a wait and without, and absolute */
	for (i = 0; i < 3; i++) {
		start = lsw_now();
		EXPECT_EQ(0, lsw_set_timer(&t, i == 2 ? realtime() + 20 * MS : 20 * MS, 0,
					   i == 2 ? LSW_TIMER_ABSOLUTE : 0));
		EXPECT_EQ(0, ioctl(t.fd, LSW_IOC_TIMER_QUERY, &info));
		EXPECT_LE(info.remaining, 20 * MS);
		EXPECT_EQ(0, info.signaled);
		if (i == 1)
			sleep_ms(40);
		EXPECT_EQ(0, lsw_wait_one(&dev, &t, 1, in_ms(5000)));
		EXPECT_GE(lsw_now() - start, 20 * MS - (i == 2 ? MS : 0));
		EXPECT_LT(lsw_now() - start, 4000 * MS);
		EXPECT_EQ(0, ioctl(t.fd, LSW_IOC_TIMER_QUERY, &info));
		EXPECT_LE(info.remaining, 0);
		EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &t, 1, 0));
		EXPECT_EQ(0, kernel_owned(&t));
	}

	/* manual reset: remains signaled until it is set; no period */
	EXPECT_EQ(0, lsw_set_timer(&m, 5 * MS, 1, 0));
	EXPECT_EQ(0, lsw_wait_one(&dev, &m, 1, in_ms(5000)));
	EXPECT_EQ(0, lsw_wait_one(&dev, &m, 1, 0));
	EXPECT_EQ(1, lsw_cancel_timer(&m));
	EXPECT_EQ(0, lsw_wait_one(&dev, &m, 1, 0));
	EXPECT_EQ(1, lsw_set_timer(&m, ~0ull, 0, 0));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &m, 1, 0));
	EXPECT_EQ(0, ioctl(m.fd, LSW_IOC_TIMER_QUERY, &info));
	EXPECT_EQ(INT64_MAX, info.remaining);

	/* cancelled in time */
	EXPECT_EQ(0, lsw_set_timer(&t, 100 * MS, 0, 0));
	EXPECT_EQ(0, lsw_cancel_timer(&t));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &t, 1, in_ms(150)));

	/* closed in time */
	EXPECT_EQ(0, lsw_set_timer(&t, MS, 1, 0));
	close(t.fd);
	close(m.fd);
	close(e.fd);

	/* reserved: only for those who know what they do */
	ASSERT_EQ(0, lsw_timer(&dev, &t, 0));
	EXPECT_EQ(0, lsw_set_timer(&t, 0, 0, 0));
	EXPECT_EQ(1, lsw_set_timer(&t, 0, 1, LSW_TIMER_RESERVE));
	EXPECT_EQ(-EBUSY, lsw_set_timer(&t, 0, 0, 0));
	EXPECT_EQ(-EBUSY, lsw_set_timer(&t, 0, 0, LSW_TIMER_RESERVE));
	EXPECT_EQ(-EBUSY, lsw_cancel_timer(&t));
	EXPECT_EQ(-1, ioctl(t.fd, LSW_IOC_TIMER_QUERY, &info));
	EXPECT_EQ(EBUSY, errno);
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &t, 1, in_ms(20)));
	EXPECT_EQ(0, ioctl(t.fd, NTSYNC_IOC_EVENT_SET, &val));
	EXPECT_EQ(0, lsw_wait_one(&dev, &t, 1, 0));
	EXPECT_EQ(0, lsw_set_timer(&t, 0, 0, LSW_TIMER_OVERRIDE));
	EXPECT_EQ(1, lsw_set_timer(&t, 0, 0, 0));
	close(t.fd);
}

TEST_F(dev, timer_period)
{
	struct lsw_handle t, e, port, packet;
	struct lsw_timer_info info;
	struct lsw_packet pkt;
	struct job job = { .n = 2, .all = 1, .owner = 1, .timeout = in_ms(10000) };
	uint64_t start;
	int i;

	ASSERT_EQ(0, lsw_timer(&dev, &t, 0));
	start = lsw_now();
	EXPECT_EQ(0, lsw_set_timer(&t, 30 * MS, 20, 0));
	for (i = 0; i < 5; i++)
		EXPECT_EQ(0, lsw_wait_one(&dev, &t, 1, in_ms(5000)));
	EXPECT_GE(lsw_now() - start, 110 * MS);

	/* those that nobody has waited for count once, and the rhythm is kept */
	start = lsw_now();
	EXPECT_EQ(0, lsw_set_timer(&t, 30 * MS, 100, 0));
	sleep_ms(270);
	EXPECT_EQ(0, ioctl(t.fd, LSW_IOC_TIMER_QUERY, &info));
	EXPECT_EQ(1, info.signaled);
	EXPECT_GT(info.remaining, 0);
	EXPECT_LE(info.remaining, 100 * MS);
	EXPECT_EQ(1, kernel_owned(&t));
	EXPECT_EQ(0, lsw_wait_one(&dev, &t, 1, 0));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &t, 1, 0));
	EXPECT_EQ(0, lsw_wait_one(&dev, &t, 1, in_ms(5000)));
	EXPECT_LE((lsw_now() - start - 30 * MS) % (100 * MS), 60 * MS);

	/* the clock can be set, but matters only for the first time */
	EXPECT_EQ(0, lsw_set_timer(&t, realtime() + 10 * MS, 10, LSW_TIMER_ABSOLUTE));
	for (i = 0; i < 3; i++)
		EXPECT_EQ(0, lsw_wait_one(&dev, &t, 1, in_ms(5000)));

	/* as one of several objects */
	ASSERT_EQ(0, lsw_event(&dev, &e, 0, 0));
	job.objs[0] = &t;
	job.objs[1] = &e;
	pthread_create(&job.thread, NULL, wait_fn, &job);
	sleep_ms(50);
	EXPECT_EQ(0, job.done);
	EXPECT_EQ(0, lsw_set_event(&e));
	pthread_join(job.thread, NULL);
	EXPECT_EQ(0, job.ret);
	job.done = 0;
	EXPECT_LE(0, lsw_set_timer(&t, 50 * MS, 0, 0));
	EXPECT_EQ(0, lsw_set_event(&e));
	pthread_create(&job.thread, NULL, wait_fn, &job);
	pthread_join(job.thread, NULL);
	EXPECT_EQ(0, job.ret);
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &e, 1, 0));

	/* with a packet instead of a thread */
	ASSERT_EQ(0, lsw_port(&dev, &port));
	ASSERT_EQ(0, lsw_wait_packet(&dev, &packet));
	EXPECT_EQ(0, lsw_set_timer(&t, 10 * MS, 5, 0));
	for (i = 0; i < 4; i++) {
		EXPECT_LE(0, lsw_associate(&packet, &port, &t, i, 0));
		EXPECT_EQ(1, lsw_remove(&port, &pkt, 1, in_ms(5000), NULL));
		EXPECT_EQ(i, pkt.key);
	}
	/* the packet keeps the timer alive */
	EXPECT_LE(0, lsw_set_timer(&t, 30 * MS, 0, 0));
	EXPECT_EQ(0, lsw_associate(&packet, &port, &t, 7, 0));
	close(t.fd);
	EXPECT_EQ(1, lsw_remove(&port, &pkt, 1, in_ms(5000), NULL));
	EXPECT_EQ(7, pkt.key);
	close(packet.fd);
	close(port.fd);
	close(e.fd);
}

static struct lsw_handle g_timers[2];

static void *timer_abuse_fn(void *arg)
{
	unsigned int seed = (long)arg;

	while (!stop) {
		struct lsw_handle *t = &g_timers[rand_r(&seed) % 2];

		switch (rand_r(&seed) % 4) {
		case 0: lsw_cancel_timer(t); break;
		case 1: lsw_set_timer(t, realtime() + rand_r(&seed) % 50000, 0,
				      LSW_TIMER_ABSOLUTE); break;
		default: lsw_set_timer(t, rand_r(&seed) % 50000, rand_r(&seed) % 2, 0); break;
		}
	}
	return NULL;
}

/* Setting it over and over while it expires: the last word counts. */
TEST_F_TIMEOUT(dev, stress_timer, 300)
{
	struct lsw_handle *any[2] = { &g_timers[0], &g_timers[1] };
	pthread_t threads[3];
	uint64_t end;
	uint32_t index;
	int i, n = 0;

	ASSERT_EQ(0, lsw_timer(&dev, &g_timers[0], 0));
	ASSERT_EQ(0, lsw_timer(&dev, &g_timers[1], 0));
	stop = 0;
	for (i = 0; i < 3; i++)
		pthread_create(&threads[i], NULL, timer_abuse_fn, (void *)(long)(i + 1));
	end = in_ms(3000);
	while (lsw_now() < end) {
		if (!lsw_wait_objs(&dev, any, 2, n & 1, 1, in_ms(10), NULL, &index))
			n++;
	}
	stop = 1;
	for (i = 0; i < 3; i++)
		pthread_join(threads[i], NULL);
	EXPECT_GT(n, 0);
	for (i = 0; i < 200; i++) {
		lsw_set_timer(&g_timers[0], 100000, i & 1, 0);
		lsw_set_timer(&g_timers[0], 200000 + i * 1000, 0, 0);
		EXPECT_EQ(0, lsw_wait_one(&dev, &g_timers[0], 1, in_ms(5000)));
		lsw_set_timer(&g_timers[0], i * 500, 1, 0);
		lsw_cancel_timer(&g_timers[0]);
		lsw_set_timer(&g_timers[0], ~0ull, 0, 0);
		EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &g_timers[0], 1, 0));
	}
	close(g_timers[0].fd);
	close(g_timers[1].fd);
}

/* ---- raw system calls --------------------------------------------- */

/*
 * "Windows" code lives below 4 GiB here.  The stub loads a call number that
 * means something else on Linux and issues a bare syscall, like the stubs in
 * packed executables do.
 */
static const uint8_t stub_code[] = {
	0x49, 0x89, 0xca,		/* mov %rcx,%r10 */
	0xb8, 0x3c, 0x00, 0x00, 0x00,	/* mov $60,%eax: exit(2) on Linux */
	0x0f, 0x05,			/* syscall */
	0xc3,				/* ret */
};

static struct lsw_syscall_desc desc;
static volatile int sigsys_count;

/* Returns a mix of everything the caller passed; pops the return address. */
extern char test_dispatcher[];
asm(".text\n"
    ".globl test_dispatcher\n"
    "test_dispatcher:\n"
    "	addq %r10, %rax\n"
    "	addq %rdx, %rax\n"
    "	addq %r8, %rax\n"
    "	addq %r9, %rax\n"
    "	ret\n");

static void sigsys_handler(int sig, siginfo_t *info, void *ctx)
{
	ucontext_t *uc = ctx;

	sigsys_count++;
	uc->uc_mcontext.gregs[REG_RAX] = -1;
}

typedef uint64_t (__attribute__((ms_abi)) *stub_t)(uint64_t, uint64_t, uint64_t, uint64_t);

#ifndef PR_SET_SYSCALL_USER_DISPATCH
#define PR_SET_SYSCALL_USER_DISPATCH 59
#endif

TEST_F(dev, raw_syscall)
{
	struct sigaction sa = { .sa_sigaction = sigsys_handler, .sa_flags = SA_SIGINFO };
	const uint64_t native = 0x100000000ull;
	uint64_t rsp_before, rsp_after;
	stub_t stub;
	int i;

	if (!(dev.features & LSW_FEAT_SYSCALL))
		SKIP(return, "no ftrace support in this kernel");

	stub = mmap((void *)0x10000000, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
		    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	ASSERT_EQ((void *)0x10000000, (void *)stub);
	memcpy(stub, stub_code, sizeof(stub_code));

	sigaction(SIGSYS, &sa, NULL);
	desc.selector = 1;	/* SYSCALL_DISPATCH_FILTER_BLOCK */
	desc.magic = LSW_SYSCALL_MAGIC;
	desc.dispatcher = (uintptr_t)test_dispatcher;
	ASSERT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH, 1, native, (1ull << 47) - native,
			   &desc.selector));

	asm volatile("movq %%rsp,%0" : "=r"(rsp_before));
	for (i = 0; i < 1000; i++)
		EXPECT_EQ(60 + 1000 + 200 + 30 + i, stub(1000, 200, 30, i));
	asm volatile("movq %%rsp,%0" : "=r"(rsp_after));
	EXPECT_EQ(rsp_before, rsp_after);
	EXPECT_EQ(0, sigsys_count);

	/* native system calls are unaffected */
	EXPECT_EQ(getpid(), syscall(SYS_getpid));

	/* without our magic it is plain Syscall User Dispatch */
	desc.magic = 0;
	EXPECT_EQ((uint64_t)-1, stub(1, 2, 3, 4));
	EXPECT_EQ(1, sigsys_count);

	/* a wild dispatcher must not be jumped to with a kernel address */
	desc.magic = LSW_SYSCALL_MAGIC;
	desc.dispatcher = 0xffffffff81000000ull;
	EXPECT_EQ((uint64_t)-1, stub(1, 2, 3, 4));
	EXPECT_EQ(2, sigsys_count);

	prctl(PR_SET_SYSCALL_USER_DISPATCH, 0, 0, 0, 0);
	munmap(stub, 4096);
}

TEST_HARNESS_MAIN
