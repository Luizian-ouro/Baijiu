// SPDX-License-Identifier: GPL-2.0-only
/*
 * lsw_fuzz - throw nonsense at /dev/lsw
 *
 *	lsw_fuzz [seconds [processes [threads]]]
 *
 * Processes that share an instance create, use and close objects at random,
 * with invalid arguments mixed in, while others write garbage to the shared
 * arena and threads get killed in the middle of waits.  There is nothing to
 * check here except that the kernel survives, preferably one with KASAN and
 * lockdep, and that nothing hangs.
 */
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../lib/lsw_client.h"

#define NFDS 48
#define NSLOTS (NFDS * 4)

static struct lsw_dev dev;
static int fds[NFDS];		/* races between threads are intended */
static int sock[2];		/* passes objects between processes */
static time_t end;

struct rng { uint64_t s; };

static uint32_t rnd(struct rng *r)
{
	r->s ^= r->s << 13;
	r->s ^= r->s >> 7;
	r->s ^= r->s << 17;
	return r->s >> 16;
}

/* Mostly small numbers, sometimes extreme ones. */
static uint32_t val(struct rng *r)
{
	static const uint32_t odd[] = { 0, 1, 0x7fffffff, 0x80000000, 0xffffffff,
					0x3fffffff, 0x40000000, 0xfffffffe };

	return rnd(r) % 8 ? rnd(r) % 4 : odd[rnd(r) % 8];
}

static uint64_t deadline(struct rng *r)
{
	struct timespec ts;

	switch (rnd(r) % 8) {
	case 0: return 0;
	case 1: return ((uint64_t)rnd(r) << 32) | rnd(r);
	}
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ull + ts.tv_nsec + rnd(r) % 2000000;
}

static int pick(struct rng *r)
{
	return rnd(r) % 64 ? fds[rnd(r) % NFDS] : (int)val(r);
}

static void send_fd(int fd)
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
	sendmsg(sock[0], &msg, MSG_DONTWAIT);
}

static int recv_fd(void)
{
	char buf[CMSG_SPACE(sizeof(int))], c;
	struct iovec iov = { &c, 1 };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
			      .msg_control = buf, .msg_controllen = sizeof(buf) };
	struct cmsghdr *cmsg;
	int fd = -1;

	if (recvmsg(sock[1], &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC) > 0 &&
	    (cmsg = CMSG_FIRSTHDR(&msg)) && cmsg->cmsg_type == SCM_RIGHTS)
		memcpy(&fd, CMSG_DATA(cmsg), sizeof(fd));
	return fd;
}

static void replace(struct rng *r, int fd)
{
	int old;

	if (fd < 0)
		return;
	old = __atomic_exchange_n(&fds[rnd(r) % NFDS], fd, __ATOMIC_RELAXED);
	if (old >= 0)
		close(old);
}

static void create(struct rng *r)
{
	struct ntsync_sem_args sem = { val(r), val(r) };
	struct ntsync_mutex_args mutex = { val(r), val(r) };
	struct ntsync_event_args event = { val(r), val(r) };

	struct lsw_channel_args channel = { rnd(r), .table = val(r) };

	switch (rnd(r) % 11) {
	case 10: replace(r, ioctl(dev.fd, LSW_IOC_CREATE_TIMER, &event.manual)); break;
	case 6: replace(r, ioctl(dev.fd, LSW_IOC_CREATE_SERVER)); break;
	case 7: case 8:
		replace(r, ioctl(pick(r), LSW_IOC_SERVER_CREATE_CHANNEL,
				 rnd(r) % 64 ? (void *)&channel : (void *)(uintptr_t)rnd(r)));
		break;
	case 9: replace(r, epoll_create1(EPOLL_CLOEXEC)); break;
	case 5: replace(r, ioctl(dev.fd, LSW_IOC_CREATE_WAIT_PACKET)); break;
	case 0: replace(r, ioctl(dev.fd, NTSYNC_IOC_CREATE_SEM, &sem)); break;
	case 1: replace(r, ioctl(dev.fd, NTSYNC_IOC_CREATE_MUTEX, &mutex)); break;
	case 2: replace(r, ioctl(dev.fd, NTSYNC_IOC_CREATE_EVENT, &event)); break;
	case 3: replace(r, ioctl(dev.fd, LSW_IOC_CREATE_PORT)); break;
	case 4: replace(r, recv_fd()); break;
	}
}

static void do_wait(struct rng *r)
{
	int list[70];
	uint32_t i, n = rnd(r) % 4 ? rnd(r) % 5 : rnd(r) % 70;
	struct lsw_wait_args a = {
		.timeout = deadline(r), .objs = (uintptr_t)list, .count = n,
		.flags = rnd(r) % (rnd(r) % 16 ? 8 : 32), .owner = val(r),
		.alert = rnd(r) % 3 ? 0 : pick(r), .signal_fd = pick(r),
	};
	struct ntsync_wait_args b = {
		.timeout = a.timeout, .objs = a.objs, .count = n, .owner = a.owner,
		.flags = a.flags & 1, .alert = a.alert,
	};

	/* An infinite wait would have to be interrupted: the timer does that. */
	for (i = 0; i < 70; i++)
		list[i] = pick(r);
	if (rnd(r) % 64 == 0)
		a.objs = b.objs = rnd(r);
	switch (rnd(r) % 4) {
	case 0: ioctl(dev.fd, NTSYNC_IOC_WAIT_ANY, &b); break;
	case 1: ioctl(dev.fd, NTSYNC_IOC_WAIT_ALL, &b); break;
	default: ioctl(dev.fd, LSW_IOC_WAIT, &a); break;
	}
}

static void do_port(struct rng *r)
{
	struct lsw_packet p[8] = { { rnd(r), rnd(r), rnd(r), rnd(r), 0 } };
	struct lsw_port_remove_args a = {
		.timeout = deadline(r), .packets = (uintptr_t)p, .max = rnd(r) % 9,
		.flags = rnd(r) % 16 ? 0 : val(r), .alert = rnd(r) % 3 ? 0 : pick(r),
	};
	uint32_t depth;

	if (rnd(r) % 64 == 0)
		a.packets = rnd(r);
	switch (rnd(r) % 16) {
	case 0: ioctl(pick(r), LSW_IOC_PORT_SHUTDOWN); break;
	case 1: ioctl(pick(r), LSW_IOC_PORT_QUERY, &depth); break;
	case 2 ... 8: ioctl(pick(r), LSW_IOC_PORT_REMOVE, &a); break;
	default: ioctl(pick(r), LSW_IOC_PORT_POST, p); break;
	}
}

static void do_wait_packet(struct rng *r)
{
	struct lsw_associate_args a = {
		.packet = { rnd(r), rnd(r), rnd(r), rnd(r), 0 },
		.port = pick(r), .target = pick(r), .pad = rnd(r) % 64 ? 0 : val(r),
	};
	uint32_t i, remove = val(r);

	/* most of the objects are of the wrong type */
	for (i = 0; i < 16; i++, a.port = pick(r), a.target = pick(r))
		if (rnd(r) % 4)
			ioctl(pick(r), LSW_IOC_WAIT_PACKET_ASSOCIATE,
			      rnd(r) % 64 ? (void *)&a : (void *)(uintptr_t)rnd(r));
		else
			ioctl(pick(r), LSW_IOC_WAIT_PACKET_CANCEL,
			      rnd(r) % 64 ? (void *)&remove : (void *)(uintptr_t)rnd(r));
}

static void do_timer(struct rng *r)
{
	struct lsw_timer_args a = {
		.due = rnd(r) % 16 ? rnd(r) % 100000 : (uint64_t)val(r) << 32 | val(r),
		.period = rnd(r) % 16 ? rnd(r) % 2 : val(r),
		.flags = rnd(r) % 8 ? 0 : rnd(r) % 9,
	};
	struct lsw_timer_info info;
	struct timespec ts;
	uint32_t i, prev;

	if (a.flags & LSW_TIMER_ABSOLUTE) {
		clock_gettime(CLOCK_REALTIME, &ts);
		a.due += ts.tv_sec * 1000000000ull + ts.tv_nsec;
	}
	for (i = 0; i < 16; i++) {
		int fd = pick(r);

		switch (rnd(r) % 8) {
		case 0: ioctl(fd, LSW_IOC_TIMER_CANCEL, &prev); break;
		case 1: ioctl(fd, LSW_IOC_TIMER_QUERY, &info); break;
		default:
			ioctl(fd, LSW_IOC_TIMER_SET,
			      rnd(r) % 64 ? (void *)&a : (void *)(uintptr_t)rnd(r));
			break;
		}
	}
}

static uint64_t bad(struct rng *r, void *ptr)
{
	return rnd(r) % 64 ? (uintptr_t)ptr : rnd(r);
}

static void do_handle(struct rng *r)
{
	struct lsw_handle_close_args close_args = { rnd(r) % 8, -1 };
	struct lsw_handle_count_args count = { val(r) };
	struct lsw_closed closed[LSW_MAX_CLOSED];
	struct lsw_handle_id id;
	struct lsw_handle_args h;
	int i;

	for (i = 0; i < 16; i++) {
		int fd = pick(r);

		h = (struct lsw_handle_args){
			.table = val(r), .index = rnd(r) % 16 ? rnd(r) % 8 : val(r), .fd = -1,
			.type = rnd(r) % 64 ? 1 + rnd(r) % 3 : val(r), .count = val(r), .param = val(r),
		};
		id = (struct lsw_handle_id){ h.table, h.index };
		switch (rnd(r) % 16) {
		case 0: ioctl(fd, LSW_IOC_SERVER_CREATE_TABLE); break;
		case 1:
			if (rnd(r) % 8 == 0)
				ioctl(fd, LSW_IOC_SERVER_DESTROY_TABLE, (unsigned long)val(r));
			break;
		case 2: ioctl(fd, LSW_IOC_SERVER_TAKE_HANDLE, bad(r, &h)); break;
		case 3: ioctl(fd, LSW_IOC_SERVER_TAKE_NEXT_HANDLE, bad(r, &h)); break;
		case 4: ioctl(fd, LSW_IOC_SERVER_RESERVE_HANDLE, bad(r, &id)); break;
		case 5: ioctl(fd, LSW_IOC_SERVER_FREE_HANDLE, bad(r, &id)); break;
		case 6: ioctl(fd, LSW_IOC_SERVER_COUNT_HANDLES, bad(r, &count)); break;
		case 7: case 8: case 9: ioctl(fd, LSW_IOC_CREATE_HANDLE, bad(r, &h)); break;
		case 10: ioctl(fd, LSW_IOC_SERVER_KEEP_HANDLE, bad(r, &id)); break;
		case 11: ioctl(fd, LSW_IOC_SERVER_KEEP_HANDLES); break;
		case 12: case 13: ioctl(fd, LSW_IOC_SERVER_GET_CLOSED, bad(r, closed)); break;
		default:
			if (rnd(r) % 4 == 0)	/* the one whose number we take is gone */
				close_args.fd = __atomic_exchange_n(&fds[rnd(r) % NFDS], -1,
								    __ATOMIC_RELAXED);
			if (ioctl(fd, LSW_IOC_CLOSE_HANDLE, bad(r, &close_args)) && close_args.fd >= 0)
				close(close_args.fd);
			close_args.fd = -1;
			break;
		}
		replace(r, h.fd);
	}
}

static void do_call(struct rng *r)
{
	static __thread uint8_t buf[LSW_CALL_MAX_SIZE], out[LSW_CALL_MAX_SIZE];
	struct lsw_call_vec vec[LSW_CALL_MAX_VECS];
	struct lsw_call_args call = {
		.request = bad(r, buf), .vecs = bad(r, vec), .reply = bad(r, out),
		.reply_data = bad(r, out + 64), .reply_max = rnd(r) % 4 ? rnd(r) % 64 : val(r),
		.count = rnd(r) % 16 ? rnd(r) % 4 : val(r), .flags = rnd(r) % 16 ? rnd(r) % 8 : val(r),
		.fd = -1,
		.sigmask = rnd(r) % 4 ? 0 : rnd(r) & ~(1ull << (SIGALRM - 1)),
	};
	struct lsw_closed closed[LSW_MAX_CLOSED];
	struct lsw_serve_args serve = {
		.closed = bad(r, closed), .late = rnd(r) % 8,
		.reply = bad(r, buf), .reply_data = bad(r, buf), .request = bad(r, out),
		.timeout = rnd(r) % 2000000,
		.reply_size = rnd(r) % 16 ? rnd(r) % 2000 : val(r),
		.request_max = rnd(r) % 64 ? sizeof(out) : val(r),
		.reply_fd = rnd(r) % 2 ? 0 : pick(r) + 1,
	};
	struct epoll_event event = { .events = EPOLLIN | EPOLLOUT };
	int fd = pick(r), i;

	switch (rnd(r) % 8) {
	case 0:
		ioctl(fd, LSW_IOC_SERVER_DESTROY_CHANNEL, (unsigned long)rnd(r) % 8);
		break;
	case 1:
		ioctl(fd, LSW_IOC_SERVER_POLL, (unsigned long)pick(r));
		break;
	case 2:
		epoll_ctl(fd, rnd(r) % 4 ? EPOLL_CTL_ADD : EPOLL_CTL_DEL,
			  rnd(r) % 2 ? sock[rnd(r) % 2] : pick(r), &event);
		break;
	case 3: case 4:
		for (i = 0; i < LSW_CALL_MAX_VECS; i++) {
			vec[i].base = bad(r, buf);
			vec[i].size = rnd(r) % 16 ? rnd(r) % 300 : val(r);
		}
		if (call.flags & LSW_CALL_CLOSE) {
			call.close = rnd(r) % 16 ? rnd(r) % 8 : val(r);
			if (rnd(r) % 16)
				call.flags &= ~LSW_CALL_FD;
		}
		ioctl(fd, LSW_IOC_CALL, bad(r, &call));
		if (!(call.flags & LSW_CALL_CLOSE))
			replace(r, call.fd);
		break;
	default:
		for (i = 0; i < 64; i++) {
			if (ioctl(fd, rnd(r) % 16 ? LSW_IOC_SERVER_SERVE : LSW_IOC_SERVER_SERVE0, &serve) &&
			    errno != EFAULT && errno != EOPNOTSUPP)
				break;
			serve.late = rnd(r) % 4 ? rnd(r) % 8 : val(r);
			serve.reply_fd = rnd(r) % 2 ? 0 : pick(r) + 1;
			if (rnd(r) % 16 == 0)
				serve.id = rnd(r) % 8;
		}
		break;
	}
}

static void do_object(struct rng *r)
{
	static const unsigned long cmds[] = {
		NTSYNC_IOC_SEM_RELEASE, NTSYNC_IOC_MUTEX_UNLOCK, NTSYNC_IOC_MUTEX_KILL,
		NTSYNC_IOC_EVENT_SET, NTSYNC_IOC_EVENT_SET, NTSYNC_IOC_EVENT_RESET,
		NTSYNC_IOC_EVENT_PULSE, NTSYNC_IOC_SEM_READ, NTSYNC_IOC_MUTEX_READ,
		NTSYNC_IOC_EVENT_READ, LSW_IOC_OBJ_INFO,
	};
	uint32_t arg[8] = { val(r), val(r) };

	ioctl(pick(r), cmds[rnd(r) % (sizeof(cmds) / sizeof(*cmds))],
	      rnd(r) % 64 ? (void *)arg : (void *)(uintptr_t)rnd(r));
}

/* What a hostile or crashing process of the same instance could do. */
static void scribble(struct rng *r)
{
	size_t slot = rnd(r) % NSLOTS;
	int i;

	for (i = 0; i < 16; i++)
		__atomic_store_n(&dev.arena[slot].state,
				 ((uint64_t)val(r) << 32) | val(r), __ATOMIC_RELAXED);
}

static void sig(int n)
{
}

static void *thread(void *arg)
{
	struct rng r = { (uintptr_t)arg * 0x9e3779b97f4a7c15ull | 1 };
	unsigned int i;

	for (i = 0; ; i++) {
		if (!(i & 63) && time(NULL) >= end)
			return NULL;
		switch (rnd(&r) % 28) {
		case 22: case 23: do_timer(&r); break;
		case 24: { uint32_t owner = rnd(&r) % 8; ioctl(dev.fd, LSW_IOC_ABANDON, &owner); break; }
		case 16 ... 21: do_call(&r); break;
		case 25 ... 27: do_handle(&r); break;
		case 0: case 1: create(&r); break;
		case 2: send_fd(pick(&r)); break;
		case 3 ... 6: do_wait(&r); break;
		case 7 ... 9: do_port(&r); break;
		case 10: scribble(&r); break;
		case 11: do_wait_packet(&r); break;
		default: do_object(&r); break;
		}
	}
}

int main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 10;
	int procs = argc > 2 ? atoi(argv[2]) : 4;
	int threads = argc > 3 ? atoi(argv[3]) : 8;
	struct sigaction sa = { .sa_handler = sig };	/* no SA_RESTART */
	int i, seed = 1, tmp[NSLOTS];

	if (lsw_open_dev(&dev, "/dev/lsw") || !dev.arena) {
		perror("/dev/lsw");
		return 1;
	}
	/* pages of the arena exist once an object has been in them */
	for (i = 0; i < NSLOTS; i++) {
		struct ntsync_event_args e = { 0, 0 };

		tmp[i] = ioctl(dev.fd, NTSYNC_IOC_CREATE_EVENT, &e);
	}
	for (i = 0; i < NSLOTS; i++) {
		if (i < NFDS)
			fds[i] = tmp[i];
		else
			close(tmp[i]);
	}
	socketpair(AF_UNIX, SOCK_DGRAM, 0, sock);
	sigaction(SIGALRM, &sa, NULL);
	end = time(NULL) + seconds;

	/* One round per second; every other process dies wherever it is. */
	while (time(NULL) < end) {
		pid_t pids[64];

		for (i = 0; i < procs && i < 64; i++) {
			seed++;
			pids[i] = fork();
			if (!pids[i]) {
				struct itimerval it = { { 0, 5000 }, { 0, 5000 } };
				pthread_t t;
				int j;

				setitimer(ITIMER_REAL, &it, NULL);
				for (j = 1; j < threads; j++)
					pthread_create(&t, NULL, thread,
						       (void *)(uintptr_t)(seed * 1000 + j));
				thread((void *)(uintptr_t)(seed * 1000));
				_exit(0);
			}
		}
		sleep(1);
		for (i = 0; i < procs && i < 64; i++)
			kill(pids[i], SIGKILL);
		for (i = 0; i < procs && i < 64; i++)
			waitpid(pids[i], NULL, 0);
	}
	printf("lsw_fuzz: %d rounds, still alive\n", seed / procs);
	return 0;
}
