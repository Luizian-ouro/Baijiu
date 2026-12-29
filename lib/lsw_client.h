/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * lsw_client.h - minimal client for /dev/lsw
 *
 * A thin layer that tries the user-space fast path and falls back to ioctls.
 * This is what the tests and benchmarks use, and a compact reference for how a
 * real client (see patches/wine) is meant to talk to the module.
 *
 * Functions return 0 or a positive value on success and -errno on failure.
 */
#ifndef LSW_CLIENT_H
#define LSW_CLIENT_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../include/uapi/lsw.h"
#include "lsw_fast.h"

struct lsw_dev {
	int fd;
	uint32_t features;
	struct lsw_slot *arena;
	size_t arena_size;
};

struct lsw_handle {
	int fd;
	uint32_t type;
	uint32_t manual;
	uint32_t max;
	struct lsw_slot *slot;	/* NULL: always use ioctls */
};

static inline int lsw_open_dev(struct lsw_dev *dev, const char *path)
{
	struct lsw_version_args args;

	memset(dev, 0, sizeof(*dev));
	dev->fd = open(path, O_RDWR | O_CLOEXEC);
	if (dev->fd < 0)
		return -errno;
	if (ioctl(dev->fd, LSW_IOC_VERSION, &args) < 0)
		return 0;		/* plain ntsync */
	dev->features = args.features;
	if (args.features & LSW_FEAT_ARENA) {
		void *p = mmap(NULL, args.arena_size, PROT_READ | PROT_WRITE,
			       MAP_SHARED, dev->fd, 0);
		if (p != MAP_FAILED) {
			dev->arena = p;
			dev->arena_size = args.arena_size;
		}
	}
	return 0;
}

static inline void lsw_close_dev(struct lsw_dev *dev)
{
	if (dev->arena)
		munmap(dev->arena, dev->arena_size);
	close(dev->fd);
}

/* Fill in @h for an object fd, which may have come from another process. */
static inline int lsw_import(struct lsw_dev *dev, struct lsw_handle *h, int fd)
{
	struct lsw_obj_info info;

	memset(h, 0, sizeof(*h));
	h->fd = fd;
	if (fd < 0)
		return -errno;
	if (dev->arena && !ioctl(fd, LSW_IOC_OBJ_INFO, &info)) {
		h->type = info.type;
		h->manual = info.manual;
		h->max = info.max;
		if (info.slot != LSW_NO_SLOT)
			h->slot = &dev->arena[info.slot];
	}
	return 0;
}

static inline int lsw_event(struct lsw_dev *dev, struct lsw_handle *h, int manual, int signaled)
{
	struct ntsync_event_args args = { .manual = manual, .signaled = signaled };

	return lsw_import(dev, h, ioctl(dev->fd, NTSYNC_IOC_CREATE_EVENT, &args));
}

static inline int lsw_sem(struct lsw_dev *dev, struct lsw_handle *h, uint32_t count, uint32_t max)
{
	struct ntsync_sem_args args = { .count = count, .max = max };

	return lsw_import(dev, h, ioctl(dev->fd, NTSYNC_IOC_CREATE_SEM, &args));
}

static inline int lsw_mutex(struct lsw_dev *dev, struct lsw_handle *h, uint32_t owner, uint32_t count)
{
	struct ntsync_mutex_args args = { .owner = owner, .count = count };

	return lsw_import(dev, h, ioctl(dev->fd, NTSYNC_IOC_CREATE_MUTEX, &args));
}

static inline int lsw_port(struct lsw_dev *dev, struct lsw_handle *h)
{
	return lsw_import(dev, h, ioctl(dev->fd, LSW_IOC_CREATE_PORT));
}

static inline int lsw_wait_packet(struct lsw_dev *dev, struct lsw_handle *h)
{
	return lsw_import(dev, h, ioctl(dev->fd, LSW_IOC_CREATE_WAIT_PACKET));
}

/* The thread @owner has ended. */
static inline int lsw_abandon(struct lsw_dev *dev, uint32_t owner)
{
	return ioctl(dev->fd, LSW_IOC_ABANDON, &owner) < 0 ? -errno : 0;
}

static inline int lsw_timer(struct lsw_dev *dev, struct lsw_handle *h, uint32_t manual)
{
	return lsw_import(dev, h, ioctl(dev->fd, LSW_IOC_CREATE_TIMER, &manual));
}

/* Returns whether it was signaled, or a negative error. */
static inline int lsw_set_timer(struct lsw_handle *h, uint64_t due, uint32_t period, uint32_t flags)
{
	struct lsw_timer_args args = { .due = due, .period = period, .flags = flags };

	return ioctl(h->fd, LSW_IOC_TIMER_SET, &args) < 0 ? -errno : (int)args.signaled;
}

static inline int lsw_cancel_timer(struct lsw_handle *h)
{
	uint32_t signaled;

	return ioctl(h->fd, LSW_IOC_TIMER_CANCEL, &signaled) < 0 ? -errno : (int)signaled;
}

/* Returns whether the target was signaled already, or a negative error. */
static inline int lsw_associate(struct lsw_handle *packet, struct lsw_handle *port,
				struct lsw_handle *target, uint64_t key, uint64_t value)
{
	struct lsw_associate_args args = {
		.packet = { .key = key, .value = value },
		.port = port->fd, .target = target->fd,
	};

	if (ioctl(packet->fd, LSW_IOC_WAIT_PACKET_ASSOCIATE, &args) < 0)
		return -errno;
	return args.signaled;
}

/* Returns LSW_CANCEL_* or a negative error. */
static inline int lsw_cancel(struct lsw_handle *packet, int remove)
{
	uint32_t arg = remove;

	return ioctl(packet->fd, LSW_IOC_WAIT_PACKET_CANCEL, &arg) < 0 ? -errno : (int)arg;
}

static inline int lsw_set_event(struct lsw_handle *h)
{
	uint32_t prev;

	if (lsw_fast_event(h->slot, 1, &prev) == LSW_DONE)
		return prev;
	return ioctl(h->fd, NTSYNC_IOC_EVENT_SET, &prev) < 0 ? -errno : (int)prev;
}

static inline int lsw_reset_event(struct lsw_handle *h)
{
	uint32_t prev;

	if (lsw_fast_event(h->slot, 0, &prev) == LSW_DONE)
		return prev;
	return ioctl(h->fd, NTSYNC_IOC_EVENT_RESET, &prev) < 0 ? -errno : (int)prev;
}

static inline int lsw_release_sem(struct lsw_handle *h, uint32_t count)
{
	uint32_t prev;

	switch (lsw_fast_sem_release(h->slot, h->max, count, &prev)) {
	case LSW_DONE:	return prev;
	case LSW_LIMIT:	return -EOVERFLOW;
	default:	break;
	}
	return ioctl(h->fd, NTSYNC_IOC_SEM_RELEASE, &count) < 0 ? -errno : (int)count;
}

static inline int lsw_release_mutex(struct lsw_handle *h, uint32_t owner)
{
	struct ntsync_mutex_args args = { .owner = owner };
	uint32_t prev;

	switch (lsw_fast_mutex_release(h->slot, owner, &prev)) {
	case LSW_DONE:		return prev;
	case LSW_NOT_OWNER:	return -EPERM;
	default:		break;
	}
	return ioctl(h->fd, NTSYNC_IOC_MUTEX_UNLOCK, &args) < 0 ? -errno : (int)args.count;
}

static inline uint64_t lsw_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

/* Restart after signals; the kernel clears LSW_WAIT_SIGNAL once it is done. */
static inline int lsw_wait_ioctl(struct lsw_dev *dev, struct lsw_wait_args *args)
{
	int ret;

	do {
		ret = ioctl(dev->fd, LSW_IOC_WAIT, args);
	} while (ret < 0 && errno == EINTR);
	return ret < 0 ? -errno : 0;
}

/*
 * Wait for any (or all, with @all) of @n objects.  @timeout is absolute
 * CLOCK_MONOTONIC ns, ~0 for infinite, 0 to poll.  @alert may be NULL.
 * Returns the index (@n for the alert), -ETIMEDOUT, or -EOWNERDEAD with the
 * index in *@dead_index.
 */
static inline int lsw_wait_objs(struct lsw_dev *dev, struct lsw_handle *const *h, uint32_t n,
				int all, uint32_t owner, uint64_t timeout,
				struct lsw_handle *alert, uint32_t *dead_index)
{
	struct lsw_wait_args args = { .timeout = timeout, .count = n, .owner = owner };
	int fds[NTSYNC_MAX_WAIT_COUNT];
	uint32_t i;
	int ret;

	if (!all || n == 1) {
		for (i = 0; i < n; i++) {
			enum lsw_fast r = lsw_fast_acquire(h[i]->slot, h[i]->type,
							   h[i]->manual, owner);
			if (r == LSW_DONE)
				return i;
			if (r != LSW_BUSY)
				break;
		}
		if (i == n && !timeout && !alert)
			return -ETIMEDOUT;
	}

	for (i = 0; i < n; i++)
		fds[i] = h[i]->fd;
	args.objs = (uintptr_t)fds;
	args.alert = alert ? alert->fd : 0;
	args.flags = all ? LSW_WAIT_ALL : 0;
	ret = lsw_wait_ioctl(dev, &args);
	if (ret == -EOWNERDEAD && dead_index)
		*dead_index = args.index;
	return ret ? ret : (int)args.index;
}

static inline int lsw_wait_one(struct lsw_dev *dev, struct lsw_handle *h, uint32_t owner,
			       uint64_t timeout)
{
	return lsw_wait_objs(dev, &h, 1, 0, owner, timeout, NULL, NULL);
}

/* SignalObjectAndWait without an alert. */
static inline int lsw_signal_and_wait(struct lsw_dev *dev, struct lsw_handle *sig,
				      struct lsw_handle *obj, uint32_t owner, uint64_t timeout)
{
	struct lsw_wait_args args = {
		.timeout = timeout, .count = 1, .owner = owner, .objs = (uintptr_t)&obj->fd,
		.flags = LSW_WAIT_SIGNAL, .signal_fd = sig->fd,
	};
	int ret = lsw_wait_ioctl(dev, &args);

	return ret ? ret : (int)args.index;
}

static inline int lsw_post(struct lsw_handle *port, uint64_t key, uint64_t value,
			   uint32_t status, uint64_t information)
{
	struct lsw_packet pkt = {
		.key = key, .value = value, .status = status, .information = information,
	};

	return ioctl(port->fd, LSW_IOC_PORT_POST, &pkt) < 0 ? -errno : 0;
}

/* Returns the number of packets, 0 if alerted, or a negative error. */
static inline int lsw_remove(struct lsw_handle *port, struct lsw_packet *pkts, uint32_t max,
			     uint64_t timeout, struct lsw_handle *alert)
{
	struct lsw_port_remove_args args = {
		.timeout = timeout, .packets = (uintptr_t)pkts, .max = max,
		.alert = alert ? alert->fd : 0,
	};
	int ret;

	do {
		ret = ioctl(port->fd, LSW_IOC_PORT_REMOVE, &args);
	} while (ret < 0 && errno == EINTR);
	return ret < 0 ? -errno : (int)args.count;
}

#endif /* LSW_CLIENT_H */
