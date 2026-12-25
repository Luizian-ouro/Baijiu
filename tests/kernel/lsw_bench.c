// SPDX-License-Identifier: GPL-2.0-only
/*
 * Microbenchmarks for NT synchronization.  Run with the device to test:
 *
 *	lsw_bench /dev/ntsync		mainline driver
 *	lsw_bench /dev/lsw --ioctl	LSW without the user-space fast path
 *	lsw_bench /dev/lsw		LSW
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/socket.h>

#include "../../lib/lsw_client.h"

static struct lsw_dev dev;
static int use_fast = 1;
static double scale = 1;

static void prep(struct lsw_handle *h)
{
	if (!use_fast)
		h->slot = NULL;
}

/* ntsync has no LSW_IOC_WAIT, so go through the common ioctl everywhere. */
static int wait_any(struct lsw_handle **h, int n, uint32_t owner, uint64_t timeout, int all)
{
	struct ntsync_wait_args args = { .timeout = timeout, .count = n, .owner = owner };
	int fds[64], i, ret;

	if (!all)
		for (i = 0; i < n; i++) {
			enum lsw_fast r = lsw_fast_acquire(h[i]->slot, h[i]->type,
							   h[i]->manual, owner);
			if (r == LSW_DONE)
				return i;
			if (r != LSW_BUSY)
				break;
			if (i == n - 1 && !timeout)
				return -ETIMEDOUT;
		}
	for (i = 0; i < n; i++)
		fds[i] = h[i]->fd;
	args.objs = (uintptr_t)fds;
	do
		ret = ioctl(dev.fd, all ? NTSYNC_IOC_WAIT_ALL : NTSYNC_IOC_WAIT_ANY, &args);
	while (ret < 0 && errno == EINTR);
	return ret < 0 ? -errno : (int)args.index;
}

static void report(const char *name, uint64_t t0, long n)
{
	printf("%-34s %9.1f ns/op\n", name, (double)(lsw_now() - t0) / n);
	fflush(stdout);
}

static struct lsw_handle a, b;
static long iters;

static void *pong(void *arg)
{
	struct lsw_handle *pa = &a;
	long i;

	for (i = 0; i < iters; i++) {
		wait_any(&pa, 1, 2, ~0ull, 0);
		lsw_set_event(&b);
	}
	return NULL;
}

static void *contend(void *arg)
{
	struct lsw_handle *pa = &a;
	uint32_t owner = 10 + (uintptr_t)arg;
	long i;

	for (i = 0; i < iters; i++) {
		wait_any(&pa, 1, owner, ~0ull, 0);
		lsw_release_mutex(&a, owner);
	}
	return NULL;
}

int main(int argc, char **argv)
{
	struct lsw_handle ev[8], *pev[8], *pa = &a, *pb = &b;
	pthread_t t[4];
	uint64_t t0;
	long i, n;

	if (argc < 2 || lsw_open_dev(&dev, argv[1])) {
		fprintf(stderr, "usage: %s device [--ioctl] [scale]\n", argv[0]);
		return 1;
	}
	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--ioctl"))
			use_fast = 0;
		else
			scale = atof(argv[i]);
	}

	n = 300000 * scale;
	lsw_event(&dev, &a, 0, 0);
	prep(&a);
	t0 = lsw_now();
	for (i = 0; i < n; i++)
		lsw_set_event(&a);
	report("SetEvent, no waiter", t0, n);
	lsw_reset_event(&a);

	t0 = lsw_now();
	for (i = 0; i < n; i++) {
		lsw_set_event(&a);
		wait_any(&pa, 1, 1, ~0ull, 0);
	}
	report("SetEvent + wait, signaled", t0, n);

	t0 = lsw_now();
	for (i = 0; i < n; i++)
		wait_any(&pa, 1, 1, 1, 0);	/* expired; 0 would favour lsw */
	report("wait, timed out", t0, n);

	t0 = lsw_now();
	for (i = 0; i < n; i++)
		wait_any(&pa, 1, 1, 0, 0);
	report("poll, not signaled", t0, n);
	close(a.fd);

	lsw_mutex(&dev, &a, 0, 0);
	prep(&a);
	t0 = lsw_now();
	for (i = 0; i < n; i++) {
		wait_any(&pa, 1, 1, ~0ull, 0);
		lsw_release_mutex(&a, 1);
	}
	report("mutex acquire + release", t0, n);

	iters = n / 8;
	t0 = lsw_now();
	for (i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, contend, (void *)i);
	for (i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	report("mutex, 4 threads contending", t0, 4 * iters);
	close(a.fd);

	for (i = 0; i < 8; i++) {
		lsw_event(&dev, &ev[i], 1, i == 7);
		prep(&ev[i]);
		pev[i] = &ev[i];
	}
	t0 = lsw_now();
	for (i = 0; i < n; i++)
		wait_any(pev, 8, 1, ~0ull, 0);
	report("wait any of 8, last signaled", t0, n);
	for (i = 0; i < 8; i++)
		lsw_set_event(&ev[i]);
	t0 = lsw_now();
	for (i = 0; i < n / 2; i++)
		wait_any(pev, 8, 1, ~0ull, 1);
	report("wait all of 8, signaled", t0, n / 2);
	for (i = 0; i < 8; i++)
		close(ev[i].fd);

	lsw_event(&dev, &a, 0, 0);
	lsw_event(&dev, &b, 0, 0);
	prep(&a);
	prep(&b);
	iters = 30000 * scale;
	pthread_create(&t[0], NULL, pong, NULL);
	t0 = lsw_now();
	for (i = 0; i < iters; i++) {
		lsw_set_event(&a);
		wait_any(&pb, 1, 1, ~0ull, 0);
	}
	pthread_join(t[0], NULL);
	report("ping-pong, SetEvent + wait", t0, iters);

	if (dev.features & LSW_FEAT_SIGNAL_WAIT) {
		pthread_create(&t[0], NULL, pong, NULL);
		t0 = lsw_now();
		for (i = 0; i < iters; i++)
			lsw_signal_and_wait(&dev, &a, &b, 1, ~0ull);
		pthread_join(t[0], NULL);
		report("ping-pong, SignalObjectAndWait", t0, iters);
	}
	close(a.fd);
	close(b.fd);

	if (dev.features & LSW_FEAT_PORTS) {
		struct lsw_packet pkt[8];
		int j;

		lsw_port(&dev, &a);
		t0 = lsw_now();
		for (i = 0; i < n; i++) {
			lsw_post(&a, i, 0, 0, 0);
			lsw_remove(&a, pkt, 1, ~0ull, NULL);
		}
		report("port post + remove", t0, n);
		t0 = lsw_now();
		for (i = 0; i < n / 8; i++) {
			for (j = 0; j < 8; j++)
				lsw_post(&a, i, 0, 0, 0);
			lsw_remove(&a, pkt, 8, ~0ull, NULL);
		}
		report("port, 8 posts + 1 remove, per packet", t0, n / 8 * 8);
	}
	return 0;
}
