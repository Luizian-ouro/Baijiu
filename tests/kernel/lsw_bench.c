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
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>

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

enum file_way { NO_FILE, FILE_IN_SOCKET, FILE_IN_REPLY };

static void send_file(int sock, int fd)
{
	char buf[CMSG_SPACE(sizeof(int))] = { 0 }, c = 0;
	struct iovec iov = { &c, 1 };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
			      .msg_control = buf, .msg_controllen = sizeof(buf) };
	struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);

	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));
	sendmsg(sock, &msg, 0);
}

static int recv_file(int sock)
{
	char buf[CMSG_SPACE(sizeof(int))], c;
	struct iovec iov = { &c, 1 };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
			      .msg_control = buf, .msg_controllen = sizeof(buf) };
	int fd = -1;

	if (recvmsg(sock, &msg, MSG_CMSG_CLOEXEC) == 1 && CMSG_FIRSTHDR(&msg))
		memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&msg)), sizeof(fd));
	return fd;
}

/*
 * A request to a server process and its reply, 64 bytes each, as Wine does it
 * with pipes, and with a channel.  With files, one comes back and gets closed.
 */
static void bench_calls(long n, enum file_way way)
{
	static const char *const names[] = {
		"call to a server, channel", "same, with a file in a socket",
		"same, with a file in the reply",
	};
	static uint8_t buf[LSW_CALL_MAX_SIZE];
	struct lsw_call_args call = {
		.request = (uintptr_t)buf, .reply = (uintptr_t)buf,
		.flags = LSW_CALL_SIGMASK | (way == FILE_IN_REPLY ? LSW_CALL_FD : 0),
		.sigmask = 1ull << (SIGUSR1 - 1),
	};
	struct lsw_channel_args chan = { 0 };
	int req[2], rep[2], epoll = epoll_create1(0), srv = -1, fd = -1, channels, sock[2];
	int file = open("/proc/self/exe", O_RDONLY);
	struct epoll_event event = { .events = EPOLLIN };
	sigset_t set, old;
	uint64_t t0;
	pid_t pid;
	long i;

	if (pipe(req) || pipe(rep) || epoll_ctl(epoll, EPOLL_CTL_ADD, req[0], &event) ||
	    socketpair(AF_UNIX, SOCK_STREAM, 0, sock))
		return;
	channels = dev.features & LSW_FEAT_CALLS;
	if (channels) {
		srv = ioctl(dev.fd, LSW_IOC_CREATE_SERVER);
		ioctl(srv, LSW_IOC_SERVER_POLL, (unsigned long)epoll);
		fd = ioctl(srv, LSW_IOC_SERVER_CREATE_CHANNEL, &chan);
	}
	pid = fork();
	if (!pid) {
		struct lsw_serve_args args = {
			.request = (uintptr_t)buf, .request_max = sizeof(buf),
			.reply = (uintptr_t)buf, .timeout = 60000000000ull,
		};

		close(req[1]);
		for (;;) {
			if (channels) {
				ioctl(srv, LSW_IOC_SERVER_SERVE, &args);
				if (args.event == LSW_SERVE_REQUEST) {
					if (way == FILE_IN_SOCKET)
						send_file(sock[0], file);
					args.reply_fd = way == FILE_IN_REPLY ? file + 1 : 0;
				}
				if (args.event != LSW_SERVE_POLL)
					continue;
			}
			epoll_wait(epoll, &event, 1, 60000);
			if (read(req[0], buf, 64) != 64 || write(rep[1], buf, 64) != 64)
				_exit(0);
		}
	}
	close(srv);
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);

	if (!channels) {
		t0 = lsw_now();
		for (i = 0; i < n; i++) {
			sigprocmask(SIG_BLOCK, &set, &old);
			if (write(req[1], buf, 64) != 64 || read(rep[0], buf, 64) != 64)
				break;
			sigprocmask(SIG_SETMASK, &old, NULL);
		}
		report("call to a server, pipes", t0, n);
	} else {
		t0 = lsw_now();
		for (i = 0; i < n; i++) {
			if (ioctl(fd, LSW_IOC_CALL, &call))
				break;
			if (way && close(way == FILE_IN_SOCKET ? recv_file(sock[1]) : call.fd))
				break;
		}
		report(names[way], t0, n);
	}
	if (i < n)
		perror("call");
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	close(fd);
	close(epoll);
	close(file);
	for (i = 0; i < 2; i++) {
		close(req[i]);
		close(rep[i]);
		close(sock[i]);
	}
}

/* An object that only its process knows; with the server, that is two calls and the way of the file. */
static void bench_handles(long n)
{
	struct lsw_channel_args chan = { 0 };
	struct lsw_handle_args args = { .type = LSW_OBJ_EVENT };
	struct lsw_handle_close_args end;
	int srv = ioctl(dev.fd, LSW_IOC_CREATE_SERVER), fd;
	uint64_t t0;
	long i;

	chan.table = ioctl(srv, LSW_IOC_SERVER_CREATE_TABLE);
	fd = ioctl(srv, LSW_IOC_SERVER_CREATE_CHANNEL, &chan);
	t0 = lsw_now();
	for (i = 0; i < n; i++) {
		if (ioctl(fd, LSW_IOC_CREATE_HANDLE, &args))
			break;
		end.index = args.index;
		end.fd = args.fd;
		if (ioctl(fd, LSW_IOC_CLOSE_HANDLE, &end))
			break;
	}
	report("create and close an event, no server", t0, n);
	if (i < n)
		perror("handle");
	close(fd);
	close(srv);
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

	n = 20000 * scale;
	bench_calls(n, NO_FILE);
	if (dev.features & LSW_FEAT_CALL_FDS) {
		bench_calls(n, FILE_IN_SOCKET);
		bench_calls(n, FILE_IN_REPLY);
	}
	if (dev.features & LSW_FEAT_HANDLES)
		bench_handles(n);
	if (dev.features & LSW_FEAT_CALLS) {
		uint32_t features = dev.features;

		dev.features = 0;
		bench_calls(n, NO_FILE);
		dev.features = features;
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
