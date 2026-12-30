// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tests for calls to a server process (LSW_IOC_CALL and LSW_IOC_SERVER_*).
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "../../lib/lsw_client.h"
#include "upstream/kselftest_harness.h"

#define MS 1000000ull
#define DATA_MAX (LSW_CALL_MAX_SIZE - LSW_CALL_HEADER)

enum op { OP_ECHO, OP_SUM, OP_WAIT, OP_QUIT, OP_DESTROY, OP_CREATE, OP_FILE };

struct message {
	uint32_t op;
	uint32_t size;		/* of the data that comes with it */
	uint32_t want;		/* how much the reply shall have */
	uint32_t client;
	uint64_t value;
	uint64_t pad[5];
};

static struct lsw_dev dev;

static void sleep_ms(int ms)
{
	usleep(ms * 1000);
}

static uint8_t pattern(uint64_t seed, uint32_t i)
{
	return (seed * 31 + i * 7 + (i >> 8)) & 0xff;
}

static int call(int fd, struct message *msg, const void *data, uint32_t size,
		void *reply, uint32_t max)
{
	struct lsw_call_vec vec = { (uintptr_t)data, size };
	struct lsw_call_args args = {
		.request = (uintptr_t)msg, .vecs = (uintptr_t)&vec, .count = !!size,
		.reply = (uintptr_t)msg, .reply_data = (uintptr_t)reply, .reply_max = max,
	};
	int ret;

	msg->size = size;
	ret = ioctl(fd, LSW_IOC_CALL, &args);
	return ret < 0 ? -errno : ret;
}

/* ---- the server --------------------------------------------------- */

struct server {
	int fd;
	int epoll;
	pthread_t thread;
	volatile long requests, polls, nothing, errors;
	volatile long denied;	/* replies that the user's limit of memory refused */
	volatile int release;	/* ends OP_WAIT */
	volatile int refused;	/* why a file couldn't be sent */
};

static int channel(struct server *srv, uint64_t cookie)
{
	struct lsw_channel_args args = { .cookie = cookie };

	return ioctl(srv->fd, LSW_IOC_SERVER_CREATE_CHANNEL, &args);
}

static void *serve(void *arg)
{
	struct server *srv = arg;
	uint8_t *request = malloc(LSW_CALL_MAX_SIZE), *data = malloc(DATA_MAX);
	struct message reply;
	struct lsw_serve_args args = {
		.request = (uintptr_t)request, .request_max = LSW_CALL_MAX_SIZE,
		.reply = (uintptr_t)&reply, .reply_data = (uintptr_t)data, .timeout = ~0ull,
	};
	uint32_t i;

	for (;;) {
		struct message *msg = (struct message *)request;
		struct epoll_event event;

		if (ioctl(srv->fd, LSW_IOC_SERVER_SERVE, &args)) {
			if (errno == ENOMEM) {
				/* too big for the user's share of memory: send it without the data */
				srv->denied++;
				args.reply_size = 0;
				continue;
			}
			if (!args.reply_fd) {
				srv->errors++;
				break;
			}
			/* the reply is still to be made, now without the file */
			srv->refused = errno;
			args.reply_fd = 0;
			continue;
		}
		args.reply_fd = 0;
		if (args.event == LSW_SERVE_NOTHING) {
			srv->nothing++;
			continue;
		}
		if (args.event == LSW_SERVE_POLL) {
			uint64_t val;

			srv->polls++;
			if (epoll_wait(srv->epoll, &event, 1, 0) == 1 && event.data.fd >= 0)
				srv->errors += read(event.data.fd, &val, sizeof(val)) != sizeof(val);
			continue;
		}
		srv->requests += msg->op != OP_CREATE;
		if (args.request_size != sizeof(*msg) + msg->size || args.cookie != msg->client)
			srv->errors++;
		reply = *msg;
		args.reply_size = 0;
		switch (msg->op) {
		case OP_WAIT:
			while (!srv->release)
				sleep_ms(1);
			break;
		case OP_FILE:
			while (msg->want && !srv->release)
				sleep_ms(1);
			args.reply_fd = msg->value + 1;
			args.reply_size = 8;
			break;
		case OP_ECHO:
			memcpy(data, request + sizeof(*msg), msg->size);
			args.reply_size = msg->size;
			break;
		case OP_SUM:
			reply.value = 0;
			for (i = 0; i < msg->size; i++)
				reply.value += request[sizeof(*msg) + i];
			for (i = 0; i < msg->want; i++)
				data[i] = pattern(reply.value, i);
			args.reply_size = msg->want;
			break;
		case OP_DESTROY:
			ioctl(srv->fd, LSW_IOC_SERVER_DESTROY_CHANNEL, (unsigned long)args.id);
			break;
		case OP_CREATE:
			reply.value = channel(srv, msg->value);
			break;
		case OP_QUIT:
			free(request);
			free(data);
			return NULL;
		}
		memset(request, 0xcc, args.request_size);
	}
	free(request);
	free(data);
	return NULL;
}

FIXTURE(call) {
	struct server srv;
	int fd;		/* a channel */
	int quit;
};

FIXTURE_SETUP(call)
{
	ASSERT_EQ(0, lsw_open_dev(&dev, "/dev/lsw"));
	ASSERT_TRUE(dev.features & LSW_FEAT_CALLS);
	memset(&self->srv, 0, sizeof(self->srv));
	self->srv.fd = ioctl(dev.fd, LSW_IOC_CREATE_SERVER);
	ASSERT_LE(0, self->srv.fd);
	self->srv.epoll = epoll_create1(EPOLL_CLOEXEC);
	ASSERT_EQ(0, ioctl(self->srv.fd, LSW_IOC_SERVER_POLL, (unsigned long)self->srv.epoll));
	self->fd = channel(&self->srv, 1);
	ASSERT_LE(0, self->fd);
	self->quit = channel(&self->srv, 0);
	ASSERT_LE(0, self->quit);
	pthread_create(&self->srv.thread, NULL, serve, &self->srv);
}

/* Only the server can create channels, and it is busy waiting for requests. */
static int new_channel(int fd, uint64_t cookie)
{
	struct message msg = { .op = OP_CREATE, .client = 1, .value = cookie };

	return call(fd, &msg, NULL, 0, NULL, 0) ? -1 : (int)msg.value;
}

/* The thread leaves without a reply; closing the server is one. */
static void *quit_fn(void *arg)
{
	struct message msg = { .op = OP_QUIT };

	return (void *)(long)call(*(int *)arg, &msg, NULL, 0, NULL, 0);
}

FIXTURE_TEARDOWN(call)
{
	pthread_t thread;
	void *ret;

	pthread_create(&thread, NULL, quit_fn, &self->quit);
	pthread_join(self->srv.thread, NULL);
	EXPECT_EQ(0, self->srv.errors);
	close(self->srv.fd);
	pthread_join(thread, &ret);
	EXPECT_EQ(-EPIPE, (long)ret);
	close(self->fd);
	close(self->quit);
	close(self->srv.epoll);
	lsw_close_dev(&dev);
}

/* ---- tests -------------------------------------------------------- */

TEST_F(call, contents)
{
	static const uint32_t sizes[] = { 0, 1, 7, 64, 831, 832, 833, 896, 4000, 4096, 5000,
					  32768, DATA_MAX - 1, DATA_MAX };
	uint8_t *data = malloc(DATA_MAX + 1), *reply = malloc(DATA_MAX + 1);
	uint32_t i, j, k;

	for (i = 0; i < DATA_MAX; i++)
		data[i] = pattern(5, i);
	for (i = 0; i < sizeof(sizes) / sizeof(*sizes); i++)
		for (j = 0; j < sizeof(sizes) / sizeof(*sizes); j++) {
			struct message msg = { .op = OP_SUM, .want = sizes[j], .client = 1 };
			uint64_t sum = 0;

			for (k = 0; k < sizes[i]; k++)
				sum += data[k];
			memset(reply, 0xee, DATA_MAX + 1);
			ASSERT_EQ(0, call(self->fd, &msg, data, sizes[i], reply, sizes[j]));
			ASSERT_EQ(sum, msg.value);
			for (k = 0; k < sizes[j]; k++)
				if (reply[k] != pattern(sum, k))
					break;
			ASSERT_EQ(sizes[j], k);
			ASSERT_EQ(0xee, reply[k]);
		}
	free(data);
	free(reply);
}

TEST_F(call, arguments)
{
	uint8_t data[64], reply[64];
	struct lsw_call_vec vec[LSW_CALL_MAX_VECS + 1];
	struct message msg = { .op = OP_ECHO, .client = 1 };
	struct lsw_call_args args = {
		.request = (uintptr_t)&msg, .vecs = (uintptr_t)vec, .reply = (uintptr_t)&msg,
		.reply_data = (uintptr_t)reply, .reply_max = sizeof(reply),
	};
	struct lsw_serve_args serve_args = { .request_max = LSW_CALL_MAX_SIZE };
	struct server other;
	int i, fds[2];
	long before;

	/* the parts are joined */
	for (i = 0; i < 64; i++)
		data[i] = i;
	for (i = 0; i <= LSW_CALL_MAX_VECS; i++)
		vec[i] = (struct lsw_call_vec){ (uintptr_t)&data[i * 8], 8, i };
	vec[3].size = 0;
	args.count = LSW_CALL_MAX_VECS;
	msg.size = 56;
	EXPECT_EQ(0, ioctl(self->fd, LSW_IOC_CALL, &args));
	EXPECT_EQ(0, memcmp(reply, data, 24));
	EXPECT_EQ(0, memcmp(reply + 24, data + 32, 32));

	/* none of these reach the server, and the channel stays usable */
	before = self->srv.requests;
	args.count = LSW_CALL_MAX_VECS + 1;
	EXPECT_EQ(-1, ioctl(self->fd, LSW_IOC_CALL, &args));
	EXPECT_EQ(EINVAL, errno);
	args.count = 1;
	args.flags = 8;
	EXPECT_EQ(-1, ioctl(self->fd, LSW_IOC_CALL, &args));
	EXPECT_EQ(EINVAL, errno);
	args.flags = 0;
	vec[0].size = DATA_MAX + 1;
	EXPECT_EQ(-1, ioctl(self->fd, LSW_IOC_CALL, &args));
	EXPECT_EQ(EMSGSIZE, errno);
	vec[0].size = 0xffffffff;
	EXPECT_EQ(-1, ioctl(self->fd, LSW_IOC_CALL, &args));
	EXPECT_EQ(EMSGSIZE, errno);
	vec[0].size = 8;
	vec[0].base = 8;
	EXPECT_EQ(-1, ioctl(self->fd, LSW_IOC_CALL, &args));
	EXPECT_EQ(EFAULT, errno);
	args.vecs = 8;
	EXPECT_EQ(-1, ioctl(self->fd, LSW_IOC_CALL, &args));
	EXPECT_EQ(EFAULT, errno);
	args.vecs = (uintptr_t)vec;
	args.count = 0;
	args.request = 8;
	EXPECT_EQ(-1, ioctl(self->fd, LSW_IOC_CALL, &args));
	EXPECT_EQ(EFAULT, errno);
	EXPECT_EQ(before, self->srv.requests);

	/* the header of the reply arrives even if its data can't */
	msg.value = 77;
	EXPECT_EQ(LSW_CALL_DATA_FAULT, call(self->fd, &msg, data, 8, (void *)8, 8));
	EXPECT_EQ(77, msg.value);

	/* no more data than there is space for */
	memset(reply, 0xee, sizeof(reply));
	EXPECT_EQ(0, call(self->fd, &msg, data, 16, reply, 10));
	EXPECT_EQ(0, memcmp(reply, data, 10));
	EXPECT_EQ(0xee, reply[10]);

	/* one thread of the server at a time */
	EXPECT_EQ(-1, ioctl(self->srv.fd, LSW_IOC_SERVER_SERVE, &serve_args));
	EXPECT_EQ(EBUSY, errno);

	/* only epoll files can be waited for */
	other.fd = ioctl(dev.fd, LSW_IOC_CREATE_SERVER);
	ASSERT_LE(0, other.fd);
	EXPECT_EQ(0, ioctl(other.fd, LSW_IOC_SERVER_SERVE, &serve_args));
	EXPECT_EQ(LSW_SERVE_NOTHING, serve_args.event);
	serve_args.request_max--;
	EXPECT_EQ(-1, ioctl(other.fd, LSW_IOC_SERVER_SERVE, &serve_args));
	EXPECT_EQ(EINVAL, errno);
	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_DGRAM, 0, fds));
	EXPECT_EQ(-1, ioctl(other.fd, LSW_IOC_SERVER_POLL, (unsigned long)fds[0]));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, ioctl(other.fd, LSW_IOC_SERVER_POLL, (unsigned long)other.fd));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, ioctl(other.fd, LSW_IOC_SERVER_POLL, 12345ul));
	EXPECT_EQ(EBADF, errno);
	EXPECT_EQ(0, ioctl(other.fd, LSW_IOC_SERVER_POLL, (unsigned long)self->srv.epoll));
	EXPECT_EQ(-1, ioctl(other.fd, LSW_IOC_SERVER_POLL, (unsigned long)self->srv.epoll));
	EXPECT_EQ(EBUSY, errno);
	EXPECT_EQ(-1, ioctl(other.fd, LSW_IOC_SERVER_DESTROY_CHANNEL, 1ul));
	EXPECT_EQ(ENOENT, errno);
	close(fds[0]);
	close(fds[1]);
	close(other.fd);
}

/*
 * What a user holds in the kernel at one time is what max_user_mb limits.  A
 * buffer lives from the request that needed it until the call that used it
 * returns, because lsw_call() shrinks the channel on the way out; so the limit
 * is filled by calls that are in flight together, not by many calls one after
 * the other.  The one that does not fit is refused with -ENOMEM.
 */
struct charged {
	int fd, client, ret;
	const uint8_t *data;
	uint32_t size;
};

static void *charge_fn(void *arg)
{
	struct charged *c = arg;
	struct message msg = { .op = OP_WAIT, .client = c->client };

	c->ret = call(c->fd, &msg, (void *)c->data, c->size, NULL, 0);
	return NULL;
}

TEST_F(call, charge)
{
	static const char path[] = "/sys/module/lsw/parameters/max_user_mb";
	uint8_t *data = malloc(DATA_MAX);
	struct charged c[24];
	pthread_t threads[24];
	char old[32] = "", now[32];
	ssize_t got;
	int param, i, ok = 0, nomem = 0;

	param = open(path, O_RDWR);
	ASSERT_LE(0, param);
	ASSERT_LT(0, pread(param, old, sizeof(old) - 1, 0));
	ASSERT_LT(0, pwrite(param, "1", 1, 0));
	/* what the module reads, not what was asked for */
	got = pread(param, now, sizeof(now) - 1, 0);
	now[got > 0 ? got : 0] = 0;
	ASSERT_LT(0, got);
	ASSERT_EQ(0, strcmp(now, "1\n")) TH_LOG("the limit is %s", now);

	memset(data, 0x5a, DATA_MAX);
	for (i = 0; i < (int)(sizeof(c) / sizeof(*c)); i++) {
		c[i].fd = new_channel(self->fd, i + 2);
		ASSERT_LE(0, c[i].fd);
		c[i].client = i + 2;
		c[i].data = data;
		c[i].size = DATA_MAX;
		c[i].ret = 0;
	}

	/* the server takes the first of these and waits there, so the rest are
	 * queued with their buffers charged: that is what fills the limit */
	for (i = 0; i < (int)(sizeof(c) / sizeof(*c)); i++)
		pthread_create(&threads[i], NULL, charge_fn, &c[i]);
	sleep_ms(500);
	self->srv.release = 1;
	for (i = 0; i < (int)(sizeof(c) / sizeof(*c)); i++)
		pthread_join(threads[i], NULL);

	for (i = 0; i < (int)(sizeof(c) / sizeof(*c)); i++) {
		if (!c[i].ret)
			ok++;
		else if (c[i].ret == -ENOMEM)
			nomem++;
		else
			EXPECT_EQ(0, c[i].ret) TH_LOG("call %d returned %d", i, c[i].ret);
	}
	/* a megabyte is about fifteen of them, and the rest are refused */
	EXPECT_LE(10, ok);
	EXPECT_LT(ok, (int)(sizeof(c) / sizeof(*c)));
	EXPECT_LE(1, nomem);
	EXPECT_EQ((int)(sizeof(c) / sizeof(*c)), ok + nomem);
	/* nothing was accepted that would take the user past the limit, give or
	 * take the one charge that can slip in while another is being counted */
	EXPECT_LE((uint64_t)ok * (LSW_CALL_HEADER + DATA_MAX), (1u << 20) + LSW_CALL_HEADER + DATA_MAX);
	/* the refusals were on the way in, so no reply ever lacked room */
	EXPECT_EQ(0, self->srv.denied);

	ASSERT_LT(0, pwrite(param, old, strlen(old), 0));
	close(param);
	for (i = 0; i < (int)(sizeof(c) / sizeof(*c)); i++)
		close(c[i].fd);
	free(data);
}

TEST_F(call, timeout)
{
	struct lsw_serve_args args = { .request_max = LSW_CALL_MAX_SIZE, .timeout = 50 * MS };
	int srv = ioctl(dev.fd, LSW_IOC_CREATE_SERVER);
	uint64_t t0 = lsw_now(), t;

	ASSERT_LE(0, srv);
	EXPECT_EQ(0, ioctl(srv, LSW_IOC_SERVER_SERVE, &args));
	t = lsw_now() - t0;
	EXPECT_EQ(LSW_SERVE_NOTHING, args.event);
	EXPECT_LE(50 * MS, t);
	EXPECT_GT(2000 * MS, t);
	/* a reply to nobody is ignored */
	args.id = 1234;
	args.timeout = 0;
	EXPECT_EQ(0, ioctl(srv, LSW_IOC_SERVER_SERVE, &args));
	EXPECT_EQ(0, args.id);
	close(srv);
}

static volatile int usr1, usr2;

static void on_usr1(int sig)
{
	usr1++;
}

static void on_usr2(int sig)
{
	usr2++;
}

struct caller {
	pthread_t thread;
	int fd, ret;
	uint32_t client;
	uint64_t value;
	int sigmask;
	int blocked;		/* SIGUSR1 is blocked afterwards */
	volatile int started, done;
};

static void *call_fn(void *arg)
{
	struct caller *c = arg;
	struct message msg = { .op = OP_WAIT, .client = c->client, .value = c->value };
	struct lsw_call_args args = {
		.request = (uintptr_t)&msg, .reply = (uintptr_t)&msg,
		.flags = c->sigmask ? LSW_CALL_SIGMASK : 0,
		.sigmask = 1ull << (SIGUSR1 - 1) | 1ull << (SIGKILL - 1),
	};
	sigset_t set;

	c->started = 1;
	c->ret = ioctl(c->fd, LSW_IOC_CALL, &args) ? -errno : 0;
	c->value = msg.value;
	pthread_sigmask(SIG_BLOCK, NULL, &set);
	c->blocked = sigismember(&set, SIGUSR1) || sigismember(&set, SIGKILL);
	c->done = 1;
	return NULL;
}

TEST_F(call, signals)
{
	struct sigaction sa1 = { .sa_handler = on_usr1 };	/* no SA_RESTART */
	struct sigaction sa2 = { .sa_handler = on_usr2 };
	struct caller c = { .fd = self->fd, .client = 1, .value = 0x1234, .sigmask = 1 };
	struct message msg = { .op = OP_ECHO, .client = 1, .value = 1 };
	int i;

	sigaction(SIGUSR1, &sa1, NULL);
	sigaction(SIGUSR2, &sa2, NULL);
	usr1 = usr2 = 0;
	pthread_create(&c.thread, NULL, call_fn, &c);
	while (!self->srv.requests)
		sleep_ms(1);
	sleep_ms(20);

	/* those in the mask have to wait, others are handled at once */
	for (i = 1; i <= 5; i++) {
		pthread_kill(c.thread, SIGUSR1);
		pthread_kill(c.thread, SIGUSR2);
		sleep_ms(20);
		EXPECT_EQ(i, usr2);
	}
	EXPECT_EQ(0, usr1);
	EXPECT_FALSE(c.done);

	/* somebody else can't use the channel meanwhile */
	EXPECT_EQ(-EBUSY, call(self->fd, &msg, NULL, 0, NULL, 0));

	self->srv.release = 1;
	pthread_join(c.thread, NULL);
	EXPECT_EQ(0, c.ret);
	EXPECT_EQ(0x1234, c.value);
	EXPECT_EQ(1, usr1);
	EXPECT_EQ(5, usr2);
	EXPECT_FALSE(c.blocked);
	/* the request was made only once */
	EXPECT_EQ(1, self->srv.requests);
	EXPECT_EQ(0, call(self->fd, &msg, NULL, 0, NULL, 0));
	EXPECT_EQ(2, self->srv.requests);
}

/* ---- files that come with replies --------------------------------- */

static int count_fds(void)
{
	DIR *dir = opendir("/proc/self/fd");
	int n = 0;

	while (readdir(dir))
		n++;
	closedir(dir);
	return n;
}

/* Ask for a file of the server; what became of it is in args->fd. */
static int call_file(int ch, int fd, struct lsw_call_args *args)
{
	static __thread uint64_t data;
	struct message msg = { .op = OP_FILE, .client = 1, .value = fd };

	*args = (struct lsw_call_args){
		.request = (uintptr_t)&msg, .reply = (uintptr_t)&msg,
		.reply_data = (uintptr_t)&data, .reply_max = sizeof(data),
		.flags = LSW_CALL_FD, .fd = LSW_NO_FD,
	};
	return ioctl(ch, LSW_IOC_CALL, args) ? -errno : 0;
}

static int same_file(int fd1, int fd2)
{
	struct stat st1, st2;

	return !fstat(fd1, &st1) && !fstat(fd2, &st2) &&
	       st1.st_dev == st2.st_dev && st1.st_ino == st2.st_ino;
}

/* Whether nobody has the other end of a pipe open (any more). */
static int hung_up(int fd, int ms)
{
	struct pollfd pfd = { .fd = fd };

	return poll(&pfd, 1, ms) == 1 && pfd.revents & POLLHUP;
}

TEST_F(call, files)
{
	struct ntsync_sem_args sem = { .count = 1, .max = 2 };
	struct lsw_call_args args;
	int fds[5], refused[7], pair[2], i, n;
	uint32_t prev = 1;

	ASSERT_TRUE(dev.features & LSW_FEAT_CALL_FDS);
	fds[0] = open("/tmp", O_TMPFILE | O_RDWR, 0600);
	fds[1] = open("/", O_RDONLY | O_DIRECTORY);
	fds[2] = socket(AF_INET, SOCK_DGRAM, 0);
	ASSERT_EQ(0, pipe(pair));
	fds[3] = pair[0];
	fds[4] = ioctl(dev.fd, NTSYNC_IOC_CREATE_SEM, &sem);
	n = count_fds();
	for (i = 0; i < 5; i++) {
		ASSERT_LE(0, fds[i]);
		ASSERT_EQ(0, call_file(self->fd, fds[i], &args));
		ASSERT_LE(0, args.fd);
		EXPECT_NE(fds[i], args.fd);
		EXPECT_EQ(FD_CLOEXEC, fcntl(args.fd, F_GETFD));
		EXPECT_TRUE(same_file(fds[i], args.fd));
		EXPECT_EQ(n + 1, count_fds());
		if (!i) {	/* and it is not only the same inode */
			EXPECT_EQ(5, write(fds[0], "12345", 5));
			EXPECT_EQ(5, lseek(args.fd, 0, SEEK_CUR));
		}
		if (i == 4) {
			EXPECT_EQ(0, ioctl(args.fd, NTSYNC_IOC_SEM_RELEASE, &prev));
			EXPECT_EQ(1, prev);
		}
		close(args.fd);
	}
	EXPECT_EQ(0, self->srv.refused);

	/* a caller that knows nothing about it */
	ASSERT_EQ(0, call_file(self->fd, fds[0], &args));
	close(args.fd);
	args.flags = 0;
	args.fd = 12345;
	{
		struct message msg = { .op = OP_FILE, .client = 1, .value = fds[0] };

		args.request = args.reply = (uintptr_t)&msg;
		EXPECT_EQ(0, ioctl(self->fd, LSW_IOC_CALL, &args));
	}
	EXPECT_EQ(12345, args.fd);
	EXPECT_EQ(EOPNOTSUPP, self->srv.refused);

	/* files that can keep others open, and with them the server or channel */
	refused[0] = self->srv.fd;
	refused[1] = self->fd;
	refused[2] = self->srv.epoll;
	refused[3] = eventfd(0, 0);
	refused[4] = dev.fd;
	refused[5] = open("/dev/null", O_RDWR);
	refused[6] = socket(AF_UNIX, SOCK_DGRAM, 0);
	for (i = 0; i < 7; i++) {
		self->srv.refused = 0;
		EXPECT_EQ(0, call_file(self->fd, refused[i], &args));
		EXPECT_EQ(LSW_NO_FD, args.fd);
		EXPECT_EQ(EOPNOTSUPP, self->srv.refused);
	}
	EXPECT_EQ(0, call_file(self->fd, 12345, &args));
	EXPECT_EQ(LSW_NO_FD, args.fd);
	EXPECT_EQ(EBADF, self->srv.refused);
	EXPECT_EQ(n + 3, count_fds());
	for (i = 0; i < 5; i++)
		close(fds[i]);
	close(pair[1]);
	close(refused[3]);
	close(refused[5]);
	close(refused[6]);
}

/* If the caller doesn't get the file, nobody has it. */
TEST_F(call, lost_files)
{
	struct lsw_call_args *args = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
					  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	struct message msg = { .op = OP_FILE, .client = 1 };
	struct rlimit limit, old;
	int fds[2], n, i;

	for (i = 0; i < 4; i++) {
		ASSERT_EQ(0, pipe(fds));
		n = count_fds();
		msg = (struct message){ .op = OP_FILE, .client = 1, .value = fds[1] };
		*args = (struct lsw_call_args){
			.request = (uintptr_t)&msg, .reply = (uintptr_t)&msg,
			.flags = LSW_CALL_FD, .fd = LSW_NO_FD,
		};
		switch (i) {
		case 0:		/* no space in the table */
			ASSERT_EQ(0, getrlimit(RLIMIT_NOFILE, &old));
			limit = (struct rlimit){ 3, old.rlim_max };
			ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &limit));
			EXPECT_EQ(0, ioctl(self->fd, LSW_IOC_CALL, args));
			ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &old));
			EXPECT_EQ(LSW_FD_LOST, args->fd);
			break;
		case 1:		/* the number can't be written */
			ASSERT_EQ(0, mprotect(args, 4096, PROT_READ));
			EXPECT_EQ(-1, ioctl(self->fd, LSW_IOC_CALL, args));
			EXPECT_EQ(EFAULT, errno);
			ASSERT_EQ(0, mprotect(args, 4096, PROT_READ | PROT_WRITE));
			EXPECT_EQ(LSW_NO_FD, args->fd);
			break;
		case 2:		/* neither can the data */
			args->reply_data = 8;
			args->reply_max = 8;
			EXPECT_EQ(LSW_CALL_DATA_FAULT, ioctl(self->fd, LSW_IOC_CALL, args));
			EXPECT_EQ(LSW_NO_FD, args->fd);
			break;
		case 3:		/* nor the header */
			args->reply = 8;
			EXPECT_EQ(-1, ioctl(self->fd, LSW_IOC_CALL, args));
			EXPECT_EQ(EFAULT, errno);
			EXPECT_EQ(LSW_NO_FD, args->fd);
			break;
		}
		EXPECT_EQ(n, count_fds());
		EXPECT_FALSE(hung_up(fds[0], 0));
		close(fds[1]);
		EXPECT_TRUE(hung_up(fds[0], 1000));
		close(fds[0]);
	}
	EXPECT_EQ(0, self->srv.refused);
	munmap(args, 4096);
}

static void sleep_forever(int sig)
{
	char c = 0;

	if (write(STDOUT_FILENO, &c, 1) == 1)
		for (;;)
			pause();
}

TEST_F(call, files_of_other_processes)
{
	struct sigaction sa = { .sa_handler = sleep_forever };
	struct message msg = { .op = OP_FILE, .client = 1, .want = 1 };
	struct lsw_call_args args = {
		.request = (uintptr_t)&msg, .reply = (uintptr_t)&msg,
		.flags = LSW_CALL_FD, .fd = LSW_NO_FD,
	};
	int fds[2], ready[2], ch, n, i, status;
	pid_t pid;
	char c;

	for (i = 0; i < 3; i++) {
		ASSERT_EQ(0, pipe(fds));
		ASSERT_EQ(0, pipe(ready));
		ch = new_channel(self->fd, 1);
		ASSERT_LE(0, ch);
		msg.value = fds[1];
		self->srv.release = 0;
		self->srv.requests = 0;
		pid = fork();
		if (!pid) {
			dup2(ready[1], STDOUT_FILENO);
			sigaction(SIGUSR2, &sa, NULL);
			close(fds[1]);		/* most likely this is the one to come */
			close(ready[1]);
			_exit(ioctl(ch, LSW_IOC_CALL, &args) || args.fd < 0 ||
			      write(args.fd, "x", 1) != 1);
		}
		close(ch);
		close(ready[1]);
		while (!self->srv.requests)
			sleep_ms(1);
		sleep_ms(20);
		n = count_fds();
		switch (i) {
		case 0:		/* it gets it, and we don't */
			self->srv.release = 1;
			ASSERT_EQ(pid, waitpid(pid, &status, 0));
			EXPECT_EQ(0, status);
			EXPECT_EQ(n, count_fds());
			EXPECT_EQ(1, read(fds[0], &c, 1));
			EXPECT_EQ('x', c);
			close(fds[1]);
			break;
		case 1:		/* it is dead before there is a reply */
			kill(pid, SIGKILL);
			ASSERT_EQ(pid, waitpid(pid, &status, 0));
			self->srv.release = 1;
			sleep_ms(20);
			close(fds[1]);
			break;
		case 2:		/* the reply is there, but it is busy with a signal */
			kill(pid, SIGUSR2);
			EXPECT_EQ(1, read(ready[0], &c, 1));
			self->srv.release = 1;
			sleep_ms(50);
			close(fds[1]);
			EXPECT_FALSE(hung_up(fds[0], 50));
			kill(pid, SIGKILL);
			ASSERT_EQ(pid, waitpid(pid, &status, 0));
			break;
		}
		EXPECT_TRUE(hung_up(fds[0], 1000));
		EXPECT_EQ(0, self->srv.refused);
		close(fds[0]);
		close(ready[0]);
	}
}

/* ---- processes ---------------------------------------------------- */

TEST_F(call, stop_and_continue)
{
	int status;
	pid_t pid;

	/* job control has the same effect as a freezer or a debugger */
	pid = fork();
	if (!pid) {
		struct caller c = { .fd = self->fd, .client = 1, .value = 99 };

		call_fn(&c);
		_exit(c.ret || c.value != 99);
	}
	while (!self->srv.requests)
		sleep_ms(1);
	sleep_ms(20);
	kill(pid, SIGSTOP);
	ASSERT_EQ(pid, waitpid(pid, &status, WUNTRACED));
	EXPECT_TRUE(WIFSTOPPED(status));
	kill(pid, SIGCONT);
	sleep_ms(20);
	self->srv.release = 1;
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_EQ(0, status);
	EXPECT_EQ(1, self->srv.requests);
}

TEST_F(call, client_dies)
{
	struct message msg = { .op = OP_ECHO, .client = 1, .value = 3 };
	int status, i;

	for (i = 0; i < 10; i++) {
		int fd = new_channel(self->fd, 1);
		pid_t pid;

		ASSERT_LE(0, fd);
		pid = fork();
		if (!pid) {
			struct caller c = { .fd = fd, .client = 1 };

			call_fn(&c);
			_exit(1);
		}
		while (self->srv.requests == 2 * i)
			sleep_ms(1);
		kill(pid, SIGKILL);
		ASSERT_EQ(pid, waitpid(pid, &status, 0));
		EXPECT_TRUE(WIFSIGNALED(status));
		self->srv.release = 1;
		/* the server got rid of its reply and goes on */
		ASSERT_EQ(0, call(self->fd, &msg, NULL, 0, NULL, 0));
		self->srv.release = 0;
		/* this process can use the channel now */
		if (i & 1)
			close(fd);
	}
}

TEST_F(call, destroy)
{
	struct message msg = { .op = OP_DESTROY, .client = 2 };
	int fd = new_channel(self->fd, 2);

	ASSERT_LE(0, fd);
	EXPECT_EQ(-EPIPE, call(fd, &msg, NULL, 0, NULL, 0));
	EXPECT_EQ(-EPIPE, call(fd, &msg, NULL, 0, NULL, 0));
	EXPECT_EQ(1, self->srv.requests);
	msg.client = 1;
	msg.op = OP_ECHO;
	EXPECT_EQ(0, call(self->fd, &msg, NULL, 0, NULL, 0));
	close(fd);
}

TEST(server_dies)
{
	struct server srv = { 0 };
	struct caller c[4] = { 0 };
	int i;

	ASSERT_EQ(0, lsw_open_dev(&dev, "/dev/lsw"));
	srv.fd = ioctl(dev.fd, LSW_IOC_CREATE_SERVER);
	ASSERT_LE(0, srv.fd);
	for (i = 0; i < 4; i++) {
		c[i].fd = channel(&srv, i);
		c[i].sigmask = i & 1;
		ASSERT_LE(0, c[i].fd);
		pthread_create(&c[i].thread, NULL, call_fn, &c[i]);
	}
	sleep_ms(50);
	if (1) {	/* one of them has been taken */
		static uint8_t request[LSW_CALL_MAX_SIZE];
		struct lsw_serve_args args = {
			.request = (uintptr_t)request, .request_max = sizeof(request),
		};

		EXPECT_EQ(0, ioctl(srv.fd, LSW_IOC_SERVER_SERVE, &args));
		EXPECT_EQ(LSW_SERVE_REQUEST, args.event);
	}
	for (i = 0; i < 4; i++)
		EXPECT_FALSE(c[i].done);
	close(srv.fd);
	for (i = 0; i < 4; i++) {
		pthread_join(c[i].thread, NULL);
		EXPECT_EQ(-EPIPE, c[i].ret);
		EXPECT_FALSE(c[i].blocked);
		close(c[i].fd);
	}
	lsw_close_dev(&dev);
}

static volatile int stop;

static void *echo_fn(void *arg)
{
	struct caller *c = arg;
	uint8_t data[2000], reply[2000];
	unsigned int seed = c->client, i;

	while (!stop) {
		uint32_t size = rand_r(&seed) % 4 ? rand_r(&seed) % 100 : rand_r(&seed) % 2000;
		struct message msg = { .op = OP_ECHO, .client = c->client, .value = rand_r(&seed) };
		uint64_t value = msg.value;

		for (i = 0; i < size; i++)
			data[i] = pattern(value, i);
		if (call(c->fd, &msg, data, size, reply, sizeof(reply)) || msg.value != value ||
		    msg.client != c->client || memcmp(data, reply, size))
			c->ret++;
		c->value++;
	}
	return NULL;
}

enum bind { BOUND, MAIN_THREAD_EXITS, NOT_BOUND, DESTROYED, CLOSED, UNBOUND_THREAD, BIND_MODES };

static void *pause_fn(void *arg)
{
	char c = 0;

	if (write(*(int *)arg, &c, 1) != 1)
		_exit(3);
	for (;;)
		pause();
}

static void bound_process(int srv, int ch, int ready, enum bind mode)
{
	pthread_t thread;

	close(srv);
	if (mode != NOT_BOUND && ioctl(ch, LSW_IOC_BIND))
		_exit(1);
	if (mode == CLOSED)
		close(ch);
	if (pthread_create(&thread, NULL, pause_fn, &ready))
		_exit(2);
	if (mode == MAIN_THREAD_EXITS)
		pthread_exit(NULL);
	for (;;)
		pause();
}

/* a process ends with its server if it wants to */
TEST_F(call, bind)
{
	int mode;

	ASSERT_TRUE(dev.features & LSW_FEAT_BIND);
	for (mode = 0; mode < BIND_MODES; mode++) {
		struct lsw_channel_args args = { .cookie = 1 }, other = { .cookie = 2 };
		int srv = ioctl(dev.fd, LSW_IOC_CREATE_SERVER), ch, ch2, ready[2], status = 0, i;
		bool dies = mode == BOUND || mode == MAIN_THREAD_EXITS || mode == UNBOUND_THREAD;
		pid_t pid, ret = 0;
		char c;

		ASSERT_LE(0, srv);
		ch = ioctl(srv, LSW_IOC_SERVER_CREATE_CHANNEL, &args);
		ASSERT_LE(0, ch);
		ch2 = ioctl(srv, LSW_IOC_SERVER_CREATE_CHANNEL, &other);
		ASSERT_LE(0, ch2);
		ASSERT_EQ(0, pipe(ready));
		pid = fork();
		ASSERT_LE(0, pid);
		if (!pid)
			bound_process(srv, ch, ready[1], mode);
		close(ready[1]);
		if (mode == CLOSED)	/* the last reference has to be that of the child */
			close(ch);
		ASSERT_EQ(1, read(ready[0], &c, 1));
		if (mode == DESTROYED) {
			ASSERT_EQ(0, ioctl(srv, LSW_IOC_SERVER_DESTROY_CHANNEL, (unsigned long)args.id));
		}
		if (mode == UNBOUND_THREAD) {
			ASSERT_EQ(0, ioctl(srv, LSW_IOC_SERVER_DESTROY_CHANNEL, (unsigned long)other.id));
		}
		sleep_ms(20);
		EXPECT_EQ(0, waitpid(pid, &status, WNOHANG));

		close(srv);
		for (i = 0; i < (dies ? 5000 : 200) && !ret; i++) {
			ret = waitpid(pid, &status, WNOHANG);
			sleep_ms(1);
		}
		EXPECT_EQ(dies ? pid : 0, ret) TH_LOG("mode %d", mode);
		if (ret) {
			EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
		} else {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
		}

		/* too late */
		EXPECT_EQ(-1, ioctl(ch2, LSW_IOC_BIND));
		EXPECT_EQ(EPIPE, errno);
		if (mode != CLOSED)
			close(ch);
		close(ch2);
		close(ready[0]);
	}
}

/* A file that is always ready and threads that always call: both get their turns. */
TEST_F(call, epoll_turns)
{
	struct epoll_event event = { .events = EPOLLIN, .data.fd = -1 };
	struct caller c[3] = { 0 };
	int efd = eventfd(1, 0), i;
	long polls;

	/* what is ready before anybody waits is noticed, too */
	ASSERT_EQ(0, epoll_ctl(self->srv.epoll, EPOLL_CTL_ADD, efd, &event));
	sleep_ms(50);
	EXPECT_LT(0, self->srv.polls);

	stop = 0;
	for (i = 0; i < 3; i++) {
		c[i].fd = new_channel(self->fd, i + 1);
		ASSERT_LE(0, c[i].fd);
		c[i].client = i + 1;
		pthread_create(&c[i].thread, NULL, echo_fn, &c[i]);
	}
	polls = self->srv.polls;
	sleep_ms(500);
	EXPECT_LT(20, self->srv.polls - polls);
	for (i = 0; i < 3; i++)
		EXPECT_LT(20, c[i].value);

	ASSERT_EQ(0, epoll_ctl(self->srv.epoll, EPOLL_CTL_DEL, efd, NULL));
	stop = 1;
	for (i = 0; i < 3; i++) {
		pthread_join(c[i].thread, NULL);
		EXPECT_EQ(0, c[i].ret);
		close(c[i].fd);
	}
	/* nothing is ready any more: the server sleeps */
	sleep_ms(50);
	polls = self->srv.polls;
	sleep_ms(100);
	EXPECT_EQ(polls, self->srv.polls);
	close(efd);
}

/*
 * What the server waits on is the epoll file's own queue, not those of the
 * files that it watches: those can go away long before the server does, and
 * closing the server then must not touch freed memory.  The runner fails on
 * BUG, WARNING and Oops lines in dmesg; this makes sure there is nothing to
 * report in the first place.
 */
TEST(poll_lifetime)
{
	struct lsw_dev dev;
	struct lsw_serve_args args = {
		.request_max = LSW_CALL_MAX_SIZE, .timeout = 0,
	};
	int pipes[2][2], epoll, srv, other, i;
	char c;

	ASSERT_EQ(0, lsw_open_dev(&dev, "/dev/lsw"));
	epoll = epoll_create1(EPOLL_CLOEXEC);
	ASSERT_LE(0, epoll);
	for (i = 0; i < 2; i++) {
		struct epoll_event event = { .events = EPOLLIN, .data.u32 = i };

		ASSERT_EQ(0, pipe(pipes[i]));
		ASSERT_EQ(0, epoll_ctl(epoll, EPOLL_CTL_ADD, pipes[i][0], &event));
	}
	srv = ioctl(dev.fd, LSW_IOC_CREATE_SERVER);
	ASSERT_LE(0, srv);
	ASSERT_EQ(0, ioctl(srv, LSW_IOC_SERVER_POLL, (unsigned long)epoll));
	/* a file that is ready is noticed, so the entry is where it should be */
	ASSERT_EQ(1, write(pipes[0][1], "x", 1));
	ASSERT_EQ(0, ioctl(srv, LSW_IOC_SERVER_SERVE, &args));
	EXPECT_EQ(LSW_SERVE_POLL, args.event);
	ASSERT_EQ(1, read(pipes[0][0], &c, 1));

	/* the watched files go away first, and the server keeps its reference to the epoll only */
	for (i = 0; i < 2; i++) {
		ASSERT_EQ(0, epoll_ctl(epoll, EPOLL_CTL_DEL, pipes[i][0], NULL));
		close(pipes[i][0]);
		close(pipes[i][1]);
	}
	close(srv);
	/* and the epoll file and the device are still usable afterwards */
	other = ioctl(dev.fd, LSW_IOC_CREATE_SERVER);
	ASSERT_LE(0, other);
	ASSERT_EQ(0, ioctl(other, LSW_IOC_SERVER_POLL, (unsigned long)epoll));
	ASSERT_EQ(0, ioctl(other, LSW_IOC_SERVER_SERVE, &args));
	EXPECT_EQ(LSW_SERVE_NOTHING, args.event);
	close(other);
	close(epoll);
	lsw_close_dev(&dev);
}

TEST_F_TIMEOUT(call, stress, 300)
{
	struct sigaction sa = { .sa_handler = on_usr2 };
	struct epoll_event event = { .events = EPOLLIN };
	struct caller c[12] = { 0 };
	long total = 0;
	uint64_t one = 1, end;
	int efd = eventfd(0, 0), i;

	sigaction(SIGUSR2, &sa, NULL);
	event.data.fd = efd;
	stop = 0;
	for (i = 0; i < 12; i++) {
		c[i].fd = new_channel(self->fd, i + 1);
		ASSERT_LE(0, c[i].fd);
		c[i].client = i + 1;
	}
	ASSERT_EQ(0, epoll_ctl(self->srv.epoll, EPOLL_CTL_ADD, efd, &event));
	for (i = 0; i < 12; i++)
		pthread_create(&c[i].thread, NULL, echo_fn, &c[i]);
	for (i = 0, end = lsw_now() + 5000 * MS; lsw_now() < end; i++) {
		EXPECT_EQ(sizeof(one), write(efd, &one, sizeof(one)));
		if (!(i % 5))
			pthread_kill(self->srv.thread, SIGUSR2);
		pthread_kill(c[i % 12].thread, SIGUSR2);
		usleep(i % 7 * 300);
	}
	stop = 1;
	for (i = 0; i < 12; i++) {
		pthread_join(c[i].thread, NULL);
		EXPECT_EQ(0, c[i].ret);
		EXPECT_LT(10, c[i].value);
		total += c[i].value;
		close(c[i].fd);
	}
	EXPECT_EQ(total, self->srv.requests);
	sleep_ms(50);
	EXPECT_LT(0, self->srv.polls);
	/* no event is lost: the counter has been read until it was 0 */
	EXPECT_EQ(0, poll(&(struct pollfd){ .fd = efd, .events = POLLIN }, 1, 0));
	close(efd);
}

/* ---- handles that the server doesn't know ------------------------- */

FIXTURE(handles) {
	int srv, table;
	int ch[2];
};

static int table_channel(int srv, int table)
{
	struct lsw_channel_args args = { .table = table };

	return ioctl(srv, LSW_IOC_SERVER_CREATE_CHANNEL, &args);
}

FIXTURE_SETUP(handles)
{
	int i;

	ASSERT_EQ(0, lsw_open_dev(&dev, "/dev/lsw"));
	ASSERT_TRUE(dev.features & LSW_FEAT_HANDLES);
	self->srv = ioctl(dev.fd, LSW_IOC_CREATE_SERVER);
	ASSERT_LE(0, self->srv);
	self->table = ioctl(self->srv, LSW_IOC_SERVER_CREATE_TABLE);
	ASSERT_LT(0, self->table);
	for (i = 0; i < 2; i++) {
		self->ch[i] = table_channel(self->srv, self->table);
		ASSERT_LE(0, self->ch[i]);
	}
}

FIXTURE_TEARDOWN(handles)
{
	close(self->ch[0]);
	close(self->ch[1]);
	close(self->srv);
	lsw_close_dev(&dev);
}

/* Create an object and its handle; returns the index or -errno. */
static int create_handle(int ch, uint32_t type, uint32_t count, uint32_t param,
			 struct lsw_handle_args *args)
{
	*args = (struct lsw_handle_args){
		.type = type, .count = count, .param = param, .fd = -1, .access = 0x1f0003,
	};
	return ioctl(ch, LSW_IOC_CREATE_HANDLE, args) ? -errno : (int)args->index;
}

static int close_handle(int ch, uint32_t index, int fd)
{
	struct lsw_handle_close_args args = { .index = index, .fd = fd };
	int ret = ioctl(ch, LSW_IOC_CLOSE_HANDLE, &args);

	return ret < 0 ? -errno : ret;
}

static int take_handle(int srv, uint32_t table, uint32_t index, struct lsw_handle_args *args)
{
	*args = (struct lsw_handle_args){ .table = table, .index = index, .fd = -1 };
	return ioctl(srv, LSW_IOC_SERVER_TAKE_HANDLE, args) ? -errno : 0;
}

static int handle_id(int srv, unsigned int cmd, uint32_t table, uint32_t index)
{
	struct lsw_handle_id args = { .table = table, .index = index };

	return ioctl(srv, cmd, &args) ? -errno : 0;
}

/* semaphores, mutexes, events: a digit for each */
static int count_handles(int srv, uint32_t table)
{
	struct lsw_handle_count_args args = { .table = table };

	if (ioctl(srv, LSW_IOC_SERVER_COUNT_HANDLES, &args))
		return -errno;
	return args.semaphores * 100 + args.mutexes * 10 + args.events;
}

/* The slot that a new object gets, which is always the first free one. */
static uint32_t next_slot(void)
{
	struct ntsync_event_args args = { 0 };
	struct lsw_obj_info info = { .slot = LSW_NO_SLOT };
	int fd = ioctl(dev.fd, NTSYNC_IOC_CREATE_EVENT, &args);

	ioctl(fd, LSW_IOC_OBJ_INFO, &info);
	close(fd);
	return info.slot;
}

TEST_F(handles, create_and_close)
{
	struct lsw_handle_args sem, mutex, event, more;
	struct lsw_obj_info info;
	struct lsw_handle h;
	struct rlimit limit, old;
	uint32_t slot = next_slot();
	int n = count_fds(), other;

	EXPECT_EQ(0, count_handles(self->srv, self->table));
	ASSERT_EQ(0, create_handle(self->ch[0], LSW_OBJ_SEM, 2, 5, &sem));
	ASSERT_EQ(1, create_handle(self->ch[1], LSW_OBJ_MUTEX, 1, 77, &mutex));
	ASSERT_EQ(2, create_handle(self->ch[0], LSW_OBJ_EVENT, 1, 1, &event));
	EXPECT_EQ(111, count_handles(self->srv, self->table));
	EXPECT_EQ(n + 3, count_fds());
	EXPECT_EQ(slot, sem.slot);
	EXPECT_EQ(FD_CLOEXEC, fcntl(sem.fd, F_GETFD));

	/* they are like all other objects */
	EXPECT_EQ(0, ioctl(sem.fd, LSW_IOC_OBJ_INFO, &info));
	EXPECT_EQ(LSW_OBJ_SEM, info.type);
	EXPECT_EQ(5, info.max);
	EXPECT_EQ(sem.slot, info.slot);
	ASSERT_EQ(0, lsw_import(&dev, &h, sem.fd));
	EXPECT_EQ(2, lsw_release_sem(&h, 3));
	EXPECT_EQ(-EOVERFLOW, lsw_release_sem(&h, 1));
	ASSERT_EQ(0, lsw_import(&dev, &h, event.fd));
	EXPECT_EQ(1, h.manual);
	EXPECT_EQ(0, lsw_wait_one(&dev, &h, 5, 0));
	EXPECT_EQ(1, lsw_reset_event(&h));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &h, 5, 0));
	ASSERT_EQ(0, lsw_import(&dev, &h, mutex.fd));
	EXPECT_EQ(-ETIMEDOUT, lsw_wait_one(&dev, &h, 5, 0));
	EXPECT_EQ(0, lsw_abandon(&dev, 77));
	EXPECT_EQ(-EOWNERDEAD, lsw_wait_one(&dev, &h, 5, 0));

	/* any thread can close them; the index is used again, and so is the object */
	EXPECT_EQ(0, close_handle(self->ch[0], 1, mutex.fd));
	EXPECT_EQ(-1, fcntl(mutex.fd, F_GETFD));
	EXPECT_EQ(101, count_handles(self->srv, self->table));
	EXPECT_EQ(mutex.slot, next_slot());
	EXPECT_EQ(-ENOENT, close_handle(self->ch[0], 1, sem.fd));
	EXPECT_EQ(-ENOENT, close_handle(self->ch[0], 3, sem.fd));
	EXPECT_EQ(-ENOENT, close_handle(self->ch[0], 0xffffffff, sem.fd));
	EXPECT_LE(0, fcntl(sem.fd, F_GETFD));
	ASSERT_EQ(1, create_handle(self->ch[1], LSW_OBJ_EVENT, 0, 0, &more));
	EXPECT_EQ(0, close_handle(self->ch[1], 1, more.fd));

	/* the handle keeps the object, whatever happens to the fd */
	close(event.fd);
	EXPECT_NE(event.slot, next_slot());
	EXPECT_EQ(0, close_handle(self->ch[1], 2, -1));
	EXPECT_EQ(mutex.slot, next_slot());
	EXPECT_EQ(100, count_handles(self->srv, self->table));

	/* what fails leaves nothing behind */
	n = count_fds();
	EXPECT_EQ(-EINVAL, create_handle(self->ch[0], LSW_OBJ_SEM, 6, 5, &more));
	EXPECT_EQ(-EINVAL, create_handle(self->ch[0], LSW_OBJ_MUTEX, 0, 5, &more));
	EXPECT_EQ(-EINVAL, create_handle(self->ch[0], LSW_OBJ_MUTEX, 1, 0, &more));
	EXPECT_EQ(-EINVAL, create_handle(self->ch[0], LSW_OBJ_PORT, 0, 0, &more));
	EXPECT_EQ(-EINVAL, create_handle(self->ch[0], 0, 0, 0, &more));
	EXPECT_EQ(-EINVAL, create_handle(self->ch[0], 0xffffffff, 0, 0, &more));
	EXPECT_EQ(-1, ioctl(self->ch[0], LSW_IOC_CREATE_HANDLE, NULL));
	EXPECT_EQ(EFAULT, errno);
	EXPECT_EQ(-1, ioctl(self->ch[0], LSW_IOC_CLOSE_HANDLE, NULL));
	EXPECT_EQ(EFAULT, errno);
	{
		struct lsw_handle_args *args = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
						    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		args->type = LSW_OBJ_EVENT;
		mprotect(args, 4096, PROT_READ);
		EXPECT_EQ(-1, ioctl(self->ch[0], LSW_IOC_CREATE_HANDLE, args));
		EXPECT_EQ(EFAULT, errno);
		munmap(args, 4096);
	}
	ASSERT_EQ(0, getrlimit(RLIMIT_NOFILE, &old));
	limit = (struct rlimit){ 3, old.rlim_max };
	ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &limit));
	EXPECT_EQ(-EMFILE, create_handle(self->ch[0], LSW_OBJ_EVENT, 0, 0, &more));
	ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &old));
	EXPECT_EQ(100, count_handles(self->srv, self->table));
	EXPECT_EQ(n, count_fds());
	EXPECT_EQ(mutex.slot, next_slot());
	EXPECT_EQ(1, create_handle(self->ch[0], LSW_OBJ_EVENT, 0, 0, &more));

	/* without a table there are no handles */
	other = table_channel(self->srv, 0);
	ASSERT_LE(0, other);
	EXPECT_EQ(-ENXIO, create_handle(other, LSW_OBJ_EVENT, 0, 0, &more));
	EXPECT_EQ(-ENXIO, close_handle(other, 0, -1));
	close(other);
	EXPECT_EQ(-1, table_channel(self->srv, self->table + 1));
	EXPECT_EQ(ENOENT, errno);
}

TEST_F(handles, take)
{
	struct lsw_handle_args event, sem, taken, more;
	struct lsw_handle h;
	uint32_t i;

	ASSERT_EQ(0, create_handle(self->ch[0], LSW_OBJ_EVENT, 0, 0, &event));
	ASSERT_EQ(1, create_handle(self->ch[0], LSW_OBJ_SEM, 1, 7, &sem));

	/* the server gets the very same object */
	ASSERT_EQ(0, take_handle(self->srv, self->table, 0, &taken));
	EXPECT_NE(event.fd, taken.fd);
	EXPECT_EQ(FD_CLOEXEC, fcntl(taken.fd, F_GETFD));
	EXPECT_EQ(LSW_OBJ_EVENT, taken.type);
	EXPECT_EQ(0, taken.param);
	EXPECT_EQ(event.slot, taken.slot);
	EXPECT_EQ(0x1f0003, taken.access);
	ASSERT_EQ(0, lsw_import(&dev, &h, event.fd));
	lsw_set_event(&h);
	ASSERT_EQ(0, lsw_import(&dev, &h, taken.fd));
	EXPECT_EQ(0, lsw_wait_one(&dev, &h, 1, 0));
	EXPECT_EQ(100, count_handles(self->srv, self->table));

	/* and the handle: it has to be asked */
	EXPECT_EQ(LSW_HANDLE_TAKEN, close_handle(self->ch[0], 0, event.fd));
	EXPECT_LE(0, fcntl(event.fd, F_GETFD));
	EXPECT_EQ(-ENOENT, take_handle(self->srv, self->table, 0, &more));
	ASSERT_EQ(2, create_handle(self->ch[0], LSW_OBJ_EVENT, 0, 0, &more));
	EXPECT_EQ(-ENOENT, handle_id(self->srv, LSW_IOC_SERVER_FREE_HANDLE, self->table, 1));
	EXPECT_EQ(-ENOENT, handle_id(self->srv, LSW_IOC_SERVER_FREE_HANDLE, self->table, 3));
	EXPECT_EQ(0, handle_id(self->srv, LSW_IOC_SERVER_FREE_HANDLE, self->table, 0));
	EXPECT_EQ(-ENOENT, handle_id(self->srv, LSW_IOC_SERVER_FREE_HANDLE, self->table, 0));
	EXPECT_EQ(-ENOENT, close_handle(self->ch[0], 0, event.fd));
	EXPECT_EQ(0, lsw_set_event(&h));
	close(taken.fd);
	close(event.fd);
	ASSERT_EQ(0, create_handle(self->ch[0], LSW_OBJ_MUTEX, 0, 0, &event));

	/* all that are left, in their order */
	for (i = 0, more.index = 0; ; i++) {
		more = (struct lsw_handle_args){ .table = self->table, .index = more.index };
		if (ioctl(self->srv, LSW_IOC_SERVER_TAKE_NEXT_HANDLE, &more))
			break;
		EXPECT_EQ(i, more.index);
		EXPECT_EQ(i == 0 ? LSW_OBJ_MUTEX : i == 1 ? LSW_OBJ_SEM : LSW_OBJ_EVENT, more.type);
		EXPECT_EQ(i == 1 ? 7 : 0, more.param);
		close(more.fd);
	}
	EXPECT_EQ(ENOENT, errno);
	EXPECT_EQ(3, i);
	EXPECT_EQ(0, count_handles(self->srv, self->table));

	/* the server's own ones, which the client can't touch */
	EXPECT_EQ(0, handle_id(self->srv, LSW_IOC_SERVER_RESERVE_HANDLE, self->table, 4));
	EXPECT_EQ(-EBUSY, handle_id(self->srv, LSW_IOC_SERVER_RESERVE_HANDLE, self->table, 4));
	EXPECT_EQ(-EBUSY, handle_id(self->srv, LSW_IOC_SERVER_RESERVE_HANDLE, self->table, 2));
	EXPECT_EQ(0, handle_id(self->srv, LSW_IOC_SERVER_RESERVE_HANDLE, self->table,
			       LSW_MAX_HANDLES - 1));
	EXPECT_EQ(-EINVAL, handle_id(self->srv, LSW_IOC_SERVER_RESERVE_HANDLE, self->table,
				     LSW_MAX_HANDLES));
	EXPECT_EQ(LSW_HANDLE_TAKEN, close_handle(self->ch[0], 4, -1));
	EXPECT_EQ(-ENOENT, take_handle(self->srv, self->table, 4, &more));
	EXPECT_EQ(3, create_handle(self->ch[0], LSW_OBJ_EVENT, 0, 0, &more));
	EXPECT_EQ(5, create_handle(self->ch[0], LSW_OBJ_EVENT, 0, 0, &more));
	EXPECT_EQ(0, handle_id(self->srv, LSW_IOC_SERVER_FREE_HANDLE, self->table, 4));
	EXPECT_EQ(4, create_handle(self->ch[0], LSW_OBJ_EVENT, 0, 0, &more));

	/* what fails doesn't take anything */
	EXPECT_EQ(-ENOENT, take_handle(self->srv, self->table, 0xffffffff, &more));
	EXPECT_EQ(-ENOENT, take_handle(self->srv, self->table + 1, 3, &more));
	EXPECT_EQ(-ENOENT, handle_id(self->srv, LSW_IOC_SERVER_FREE_HANDLE, 0, 3));
	EXPECT_EQ(-ENOENT, count_handles(self->srv, self->table + 1));
	EXPECT_EQ(-1, ioctl(self->srv, LSW_IOC_SERVER_TAKE_HANDLE, NULL));
	EXPECT_EQ(EFAULT, errno);
	EXPECT_EQ(3, count_handles(self->srv, self->table));
	/* a client is not a server, and the reverse */
	EXPECT_EQ(-1, take_handle(self->ch[0], self->table, 3, &more) < 0 ? -1 : 0);
	EXPECT_GT(0, create_handle(self->srv, LSW_OBJ_EVENT, 0, 0, &more));
}

TEST_F(handles, lifetime)
{
	uint32_t slot = next_slot();
	struct lsw_handle_args args;
	int i, how;

	for (how = 0; how < 3; how++) {
		for (i = 0; i < 100; i++) {
			ASSERT_EQ(i, create_handle(self->ch[i % 2], 1 + i % 3, i % 3 == 1, 1, &args));
			close(args.fd);
		}
		ASSERT_EQ(0, take_handle(self->srv, self->table, 5, &args));
		close(args.fd);
		EXPECT_EQ(slot + 5, next_slot());
		switch (how) {
		case 0:		/* the server has noticed that the process is gone */
			ASSERT_EQ(0, ioctl(self->srv, LSW_IOC_SERVER_DESTROY_TABLE, self->table));
			EXPECT_EQ(-1, ioctl(self->srv, LSW_IOC_SERVER_DESTROY_TABLE, self->table));
			EXPECT_EQ(ENOENT, errno);
			break;
		case 1:		/* both of them are gone */
			close(self->srv);
			break;
		case 2:		/* the other way round */
			close(self->ch[0]);
			close(self->ch[1]);
			EXPECT_NE(slot, next_slot());
			close(self->srv);
			break;
		}
		EXPECT_EQ(slot, next_slot());
		if (how < 2) {
			EXPECT_EQ(-ENXIO, create_handle(self->ch[0], LSW_OBJ_EVENT, 0, 0, &args));
			EXPECT_EQ(-ENOENT, close_handle(self->ch[1], 3, -1));
			close(self->ch[0]);
			close(self->ch[1]);
		}
		if (how)
			self->srv = ioctl(dev.fd, LSW_IOC_CREATE_SERVER);
		ASSERT_LE(0, self->srv);
		self->table = ioctl(self->srv, LSW_IOC_SERVER_CREATE_TABLE);
		ASSERT_LT(0, self->table);
		for (i = 0; i < 2; i++) {
			self->ch[i] = table_channel(self->srv, self->table);
			ASSERT_LE(0, self->ch[i]);
		}
	}
}

static int write_param(const char *name, const char *value)
{
	char path[64];
	int fd, ret;

	snprintf(path, sizeof(path), "/sys/module/lsw/parameters/%s", name);
	fd = open(path, O_WRONLY);
	ret = write(fd, value, strlen(value)) != (ssize_t)strlen(value);
	close(fd);
	return ret;
}

/* An object without a file descriptor still needs memory. */
TEST_F_TIMEOUT(handles, user_limit, 300)
{
	struct lsw_handle_args args;
	int n, ret = 0, last;

	if (write_param("max_user_mb", "4"))
		SKIP(return, "not root");
	for (n = 0; n < 100000 && ret >= 0; n++) {
		ret = create_handle(self->ch[0], LSW_OBJ_EVENT, 0, 0, &args);
		if (ret >= 0)
			close(args.fd);
	}
	EXPECT_EQ(-ENOMEM, ret);
	EXPECT_LT(1000, n);
	EXPECT_GT(20000, n);
	last = n - 2;
	EXPECT_EQ(-ENOMEM, handle_id(self->srv, LSW_IOC_SERVER_RESERVE_HANDLE, self->table, last + 9));
	/* those that are closed make space for others */
	for (n = 0; n < 1000; n++)
		EXPECT_EQ(0, close_handle(self->ch[0], last - n, -1));
	for (n = 0; n < 500; n++) {
		ASSERT_LE(0, create_handle(self->ch[0], LSW_OBJ_EVENT, 0, 0, &args));
		close(args.fd);
	}
	EXPECT_EQ(0, write_param("max_user_mb", "0"));
}

struct handle_thread {
	pthread_t thread;
	int ch;
	long created, taken, errors;
};

static volatile char close_request[1024];	/* to the server, by index */

static void *handles_fn(void *arg)
{
	struct handle_thread *t = arg;
	struct lsw_handle_args args[8];
	struct lsw_handle h;
	int i, n, ret;

	while (!stop) {
		n = 1 + t->created % 8;
		for (i = 0; i < n; i++)
			if (create_handle(t->ch, LSW_OBJ_EVENT, 0, 1, &args[i]) < 0)
				t->errors++;
		for (i = 0; i < n; i++) {
			/* nobody else has got this object or its number */
			t->errors += lsw_import(&dev, &h, args[i].fd) || lsw_set_event(&h) ||
				     !lsw_reset_event(&h);
			ret = close_handle(t->ch, args[i].index, args[i].fd);
			if (ret == LSW_HANDLE_TAKEN) {
				t->taken++;
				close(args[i].fd);
				close_request[args[i].index] = 1;
			} else if (ret) {
				t->errors++;
			}
		}
		t->created += n;
	}
	return NULL;
}

/* The server takes and frees them while they are created and closed. */
TEST_F_TIMEOUT(handles, races, 300)
{
	struct handle_thread t[4] = { 0 };
	struct lsw_handle_args args = { 0 };
	uint32_t slot = next_slot();
	long taken = 0, seen = 0, requests = 0;
	uint64_t end;
	int i, n = count_fds();

	stop = 0;
	for (i = 0; i < 4; i++) {
		t[i].ch = self->ch[i % 2];
		pthread_create(&t[i].thread, NULL, handles_fn, &t[i]);
	}
	for (end = lsw_now() + 3000 * MS; lsw_now() < end; ) {
		for (i = 0; i < 64; i++) {
			if (!close_request[i])
				continue;
			close_request[i] = 0;
			requests++;
			EXPECT_EQ(0, handle_id(self->srv, LSW_IOC_SERVER_FREE_HANDLE,
					       self->table, i));
		}
		args = (struct lsw_handle_args){ .table = self->table, .index = args.index + 1 };
		if (ioctl(self->srv, LSW_IOC_SERVER_TAKE_NEXT_HANDLE, &args)) {
			ASSERT_EQ(ENOENT, errno);
			args.index = -1;
			continue;
		}
		ASSERT_GT(64, args.index);
		taken++;
		close(args.fd);
	}
	stop = 1;
	for (i = 0; i < 4; i++) {
		pthread_join(t[i].thread, NULL);
		EXPECT_LT(100, t[i].created);
		EXPECT_EQ(0, t[i].errors);
		seen += t[i].taken;
	}
	for (i = 0; i < 64; i++)
		requests += close_request[i];
	EXPECT_LT(100, taken);
	EXPECT_EQ(taken, seen);
	EXPECT_EQ(taken, requests);
	EXPECT_EQ(0, count_handles(self->srv, self->table));
	EXPECT_EQ(n, count_fds());
	EXPECT_EQ(slot, next_slot());
}

/* ---- handles that are closed without waiting ---------------------- */

struct late_call {
	pthread_t thread;
	int ch;
	uint32_t close;		/* number of a handle, or 0 */
	int ret;
	uint64_t value;
};

static int call_close(int ch, struct message *msg, uint32_t nr)
{
	struct lsw_call_args args = {
		.request = (uintptr_t)msg, .reply = (uintptr_t)msg,
		.flags = nr ? LSW_CALL_CLOSE : 0, .close = nr,
	};
	int ret = ioctl(ch, LSW_IOC_CALL, &args);

	return ret < 0 ? -errno : ret;
}

static void *late_call_fn(void *arg)
{
	struct late_call *c = arg;
	struct message msg = { .value = 1 };

	c->ret = call_close(c->ch, &msg, c->close);
	c->value = msg.value;
	return NULL;
}

struct late_server {
	int fd;
	uint8_t request[LSW_CALL_MAX_SIZE];
	struct lsw_closed closed[LSW_MAX_CLOSED];
	struct lsw_serve_args args;
	uint32_t before;	/* how many were closed before the request came */
};

/* Reply to a request, if id isn't 0, and get the next one; returns what happens. */
static int serve_late(struct late_server *s, uint32_t id, uint32_t late, uint64_t timeout)
{
	struct message reply = { .value = 2 };

	s->args = (struct lsw_serve_args){
		.request = (uintptr_t)s->request, .request_max = LSW_CALL_MAX_SIZE,
		.reply = (uintptr_t)&reply, .timeout = timeout,
		.id = id, .late = late, .closed = (uintptr_t)s->closed,
	};
	return ioctl(s->fd, LSW_IOC_SERVER_SERVE, &s->args) ? -errno : (int)s->args.event;
}

/* Make a request, and name a handle with the reply; returns whether it was really one. */
static bool request_late(struct late_server *s, int ch, uint32_t close, uint32_t late)
{
	struct late_call c = { .ch = ch, .close = close };
	int event;

	pthread_create(&c.thread, NULL, late_call_fn, &c);
	event = serve_late(s, 0, 0, 5000 * MS);
	s->before = s->args.closed_count;
	if (event == LSW_SERVE_REQUEST && serve_late(s, s->args.id, late, 0) < 0)
		event = -1;
	pthread_join(c.thread, NULL);
	return event == LSW_SERVE_REQUEST && c.ret == 0 && c.value == 2;
}

static struct late_server late;

static void *close_all_fn(void *arg)
{
	struct late_call *c = arg;
	struct message msg;
	uint32_t i;

	sleep_ms(50);
	for (i = 1; i <= LSW_MAX_CLOSED && !c->ret; i++)
		c->ret = call_close(c->ch, &msg, i) != LSW_CALL_CLOSED;
	return NULL;
}

TEST_F_TIMEOUT(handles, close_late, 60)
{
	const uint32_t table = self->table;
	struct lsw_closed closed[LSW_MAX_CLOSED];
	struct lsw_call_args bad = { .flags = LSW_CALL_CLOSE | LSW_CALL_FD, .close = 5 };
	struct late_call c;
	struct message msg = { 0 };
	int ch, other_table, other;
	uint64_t start;
	uint32_t i;

	ASSERT_TRUE(dev.features & LSW_FEAT_LATE_CLOSE);
	late.fd = self->srv;
	ch = self->ch[0];
	other_table = ioctl(self->srv, LSW_IOC_SERVER_CREATE_TABLE);
	other = table_channel(self->srv, other_table);
	ASSERT_LE(0, other);

	/* only the server decides which ones, and each can be closed once */
	EXPECT_TRUE(request_late(&late, ch, 5, 0));
	EXPECT_TRUE(request_late(&late, ch, 0, 5));
	EXPECT_EQ(LSW_CALL_CLOSED, call_close(self->ch[1], &msg, 5));
	EXPECT_EQ(LSW_SERVE_NOTHING, serve_late(&late, 0, 0, 0));
	EXPECT_EQ(1, late.args.closed_count);
	EXPECT_EQ(table, late.closed[0].table);
	EXPECT_EQ(5, late.closed[0].handle);
	EXPECT_EQ(LSW_SERVE_NOTHING, serve_late(&late, 0, 0, 0));
	EXPECT_EQ(0, late.args.closed_count);
	EXPECT_TRUE(request_late(&late, ch, 5, 0));

	/* only by the process that has it */
	EXPECT_TRUE(request_late(&late, ch, 0, 5));
	EXPECT_TRUE(request_late(&late, other, 5, 0));
	EXPECT_EQ(LSW_CALL_CLOSED, call_close(ch, &msg, 5));
	EXPECT_EQ(1, ioctl(self->srv, LSW_IOC_SERVER_GET_CLOSED, closed));
	EXPECT_EQ(table, closed[0].table);
	EXPECT_EQ(5, closed[0].handle);
	EXPECT_EQ(0, ioctl(self->srv, LSW_IOC_SERVER_GET_CLOSED, closed));

	/* there are no such numbers */
	EXPECT_TRUE(request_late(&late, ch, 0, LSW_MAX_LATE));
	EXPECT_TRUE(request_late(&late, ch, LSW_MAX_LATE, ~0u));
	EXPECT_TRUE(request_late(&late, ch, ~0u, LSW_MAX_LATE - 1));
	EXPECT_EQ(LSW_CALL_CLOSED, call_close(ch, &msg, LSW_MAX_LATE - 1));
	EXPECT_EQ(-1, ioctl(ch, LSW_IOC_CALL, &bad));
	EXPECT_EQ(EINVAL, errno);

	/* it comes along with the request of somebody else */
	EXPECT_TRUE(request_late(&late, other, 0, 0));
	EXPECT_EQ(1, late.before);
	EXPECT_EQ(LSW_MAX_LATE - 1, late.closed[0].handle);
	EXPECT_TRUE(request_late(&late, ch, 0, 6));
	EXPECT_EQ(LSW_CALL_CLOSED, call_close(ch, &msg, 6));
	c = (struct late_call){ .ch = other };
	pthread_create(&c.thread, NULL, late_call_fn, &c);
	sleep_ms(50);
	EXPECT_EQ(LSW_SERVE_REQUEST, serve_late(&late, 0, 0, 5000 * MS));
	EXPECT_EQ(1, late.args.closed_count);
	EXPECT_EQ(6, late.closed[0].handle);
	EXPECT_EQ(LSW_SERVE_NOTHING, serve_late(&late, late.args.id, 0, 0));
	pthread_join(c.thread, NULL);
	EXPECT_EQ(0, c.ret);

	/* the server changes its mind */
	EXPECT_TRUE(request_late(&late, ch, 0, 7));
	EXPECT_EQ(-ENOENT, handle_id(self->srv, LSW_IOC_SERVER_KEEP_HANDLE, table, 8));
	EXPECT_EQ(-ENOENT, handle_id(self->srv, LSW_IOC_SERVER_KEEP_HANDLE, 77, 7));
	EXPECT_EQ(-ENOENT, handle_id(self->srv, LSW_IOC_SERVER_KEEP_HANDLE, table, ~0u));
	EXPECT_EQ(0, handle_id(self->srv, LSW_IOC_SERVER_KEEP_HANDLE, table, 7));
	EXPECT_EQ(-ENOENT, handle_id(self->srv, LSW_IOC_SERVER_KEEP_HANDLE, table, 7));
	EXPECT_TRUE(request_late(&late, ch, 7, 7));
	EXPECT_TRUE(request_late(&late, other, 0, 9));
	EXPECT_EQ(0, ioctl(self->srv, LSW_IOC_SERVER_KEEP_HANDLES));
	EXPECT_TRUE(request_late(&late, ch, 7, 0));
	EXPECT_TRUE(request_late(&late, other, 9, 0));

	/* it doesn't sleep while there are many, and there is an end to it */
	for (i = 1; i <= LSW_MAX_CLOSED + 1; i++)
		ASSERT_TRUE(request_late(&late, ch, 0, i));
	c = (struct late_call){ .ch = ch };
	pthread_create(&c.thread, NULL, close_all_fn, &c);
	start = lsw_now();
	EXPECT_EQ(LSW_SERVE_NOTHING, serve_late(&late, 0, 0, 10000 * MS));
	EXPECT_GT(5000 * MS, lsw_now() - start);
	EXPECT_LE(LSW_MAX_CLOSED / 2, late.args.closed_count);
	EXPECT_EQ(1, late.closed[0].handle);
	i = late.args.closed_count;
	pthread_join(c.thread, NULL);
	EXPECT_EQ(0, c.ret);
	EXPECT_EQ(LSW_SERVE_NOTHING, serve_late(&late, 0, 0, 0));
	EXPECT_EQ(LSW_MAX_CLOSED, i + late.args.closed_count);
	for (i = 1; i <= LSW_MAX_CLOSED; i++)
		ASSERT_TRUE(request_late(&late, ch, 0, i));
	for (i = 1; i <= LSW_MAX_CLOSED; i++)
		ASSERT_EQ(LSW_CALL_CLOSED, call_close(ch, &msg, i));
	c = (struct late_call){ .ch = ch, .close = LSW_MAX_CLOSED + 1 };
	pthread_create(&c.thread, NULL, late_call_fn, &c);
	sleep_ms(50);
	EXPECT_EQ(LSW_SERVE_REQUEST, serve_late(&late, 0, 0, 5000 * MS));
	EXPECT_EQ(LSW_MAX_CLOSED, late.args.closed_count);
	EXPECT_EQ(LSW_SERVE_NOTHING, serve_late(&late, late.args.id, 0, 0));
	pthread_join(c.thread, NULL);
	EXPECT_EQ(0, c.ret);
	EXPECT_EQ(LSW_CALL_CLOSED, call_close(ch, &msg, LSW_MAX_CLOSED + 1));

	/* nor does it find those of a process that is gone */
	EXPECT_TRUE(request_late(&late, other, 0, 9));
	EXPECT_EQ(0, ioctl(self->srv, LSW_IOC_SERVER_DESTROY_TABLE, (unsigned long)other_table));
	EXPECT_TRUE(request_late(&late, other, 9, 9));
	EXPECT_TRUE(request_late(&late, other, 9, 0));
	close(other);

	/* the next process with the same number doesn't lose handles because of the last one */
	other_table = ioctl(self->srv, LSW_IOC_SERVER_CREATE_TABLE);
	other = table_channel(self->srv, other_table);
	ASSERT_LE(0, other);
	EXPECT_TRUE(request_late(&late, ch, 0, 10));
	EXPECT_TRUE(request_late(&late, other, 0, 9));
	EXPECT_EQ(LSW_CALL_CLOSED, call_close(other, &msg, 9));
	EXPECT_EQ(LSW_CALL_CLOSED, call_close(ch, &msg, 10));
	EXPECT_EQ(0, ioctl(self->srv, LSW_IOC_SERVER_DESTROY_TABLE, (unsigned long)other_table));
	EXPECT_EQ(other_table, ioctl(self->srv, LSW_IOC_SERVER_CREATE_TABLE));
	EXPECT_EQ(1, ioctl(self->srv, LSW_IOC_SERVER_GET_CLOSED, closed));
	EXPECT_EQ(table, closed[0].table);
	EXPECT_EQ(10, closed[0].handle);
	close(other);

	/* a server that has never heard of all this */
	memset(&late.args, 0x55, sizeof(late.args));
	late.args.id = late.args.reply_fd = 0;
	late.args.request = (uintptr_t)late.request;
	late.args.request_max = LSW_CALL_MAX_SIZE;
	late.args.timeout = 0;
	EXPECT_EQ(0, ioctl(self->srv, LSW_IOC_SERVER_SERVE0, &late.args));
	EXPECT_EQ(LSW_SERVE_NOTHING, late.args.event);
	EXPECT_EQ(0x55555555, late.args.closed_count);
	EXPECT_EQ(0x55555555, late.args.late);
}

/*
 * Clients open and close handles, and tell each other and the server about it.
 * What is in the message shows when it has been closed: before anybody can know.
 */
#define LATE_HANDLES	64
#define LATE_CLIENTS	4

enum { LATE_OPEN = 100, LATE_CLOSE, LATE_CHECK };

static struct late_state {
	uint32_t round[LATE_HANDLES];	/* the server's: odd while it is open */
	volatile uint32_t closed[LATE_HANDLES];	/* the last round that the client has ended */
	int pipe[2];
	long late, slow, checks, events, errors;
	volatile int running;
} state;

static void late_check(uint32_t nr, uint32_t round)
{
	/* it may be open again, but not still */
	state.errors += (int32_t)(state.round[nr] - round) <= 0;
}

static void *late_client_fn(void *arg)
{
	struct late_call *c = arg;
	uint64_t seed = c->ch;
	long late = 0, slow = 0, errors = 0;
	uint32_t event[2], nr, round;
	int ret;

	while (!stop) {
		struct message msg = { .op = LATE_OPEN };

		if (call_close(c->ch, &msg, 0))
			errors++;
		nr = msg.client;
		round = msg.value;
		msg = (struct message){ .op = LATE_CLOSE, .client = nr, .value = round };
		ret = call_close(c->ch, &msg, nr);
		if (ret == LSW_CALL_CLOSED)
			late++;
		else if (!ret && msg.value)
			slow++;
		else
			errors++;
		__atomic_store_n(&state.closed[nr], round, __ATOMIC_RELEASE);

		seed = seed * 6364136223846793005ull + 1442695040888963407ull;
		if ((seed >> 60) < 4) {		/* through something else */
			event[0] = nr;
			event[1] = round;
			errors += write(state.pipe[1], event, sizeof(event)) != sizeof(event);
		}
		if ((seed >> 56 & 15) < 8) {	/* what others have done */
			nr = 1 + (seed >> 40) % (LATE_HANDLES - 1);
			round = __atomic_load_n(&state.closed[nr], __ATOMIC_ACQUIRE);
			msg = (struct message){ .op = LATE_CHECK, .client = nr, .value = round };
			if (round)
				errors += call_close(c->ch, &msg, 0) != 0;
		}
	}
	__atomic_add_fetch(&state.late, late, __ATOMIC_RELAXED);
	__atomic_add_fetch(&state.slow, slow, __ATOMIC_RELAXED);
	__atomic_add_fetch(&state.errors, errors, __ATOMIC_RELAXED);
	__atomic_sub_fetch(&state.running, 1, __ATOMIC_RELAXED);
	return NULL;
}

static void late_closed(const struct lsw_closed *closed, int count, uint32_t table)
{
	int i;

	for (i = 0; i < count; i++) {
		state.errors += closed[i].table != table || !(state.round[closed[i].handle] & 1);
		state.round[closed[i].handle]++;
	}
}

TEST_F_TIMEOUT(handles, close_late_order, 300)
{
	struct late_call c[LATE_CLIENTS] = { 0 };
	struct epoll_event event = { .events = EPOLLIN };
	struct lsw_closed closed[LSW_MAX_CLOSED];
	struct message *msg = (struct message *)late.request, reply;
	uint32_t data[2], table = self->table, nr, late_nr = 0;
	uint64_t end = lsw_now() + 5000 * MS;
	int i, epoll = epoll_create1(EPOLL_CLOEXEC);
	unsigned long loops = 0;

	ASSERT_EQ(0, pipe2(state.pipe, O_CLOEXEC));
	ASSERT_EQ(0, epoll_ctl(epoll, EPOLL_CTL_ADD, state.pipe[0], &event));
	ASSERT_EQ(0, ioctl(self->srv, LSW_IOC_SERVER_POLL, (unsigned long)epoll));
	stop = 0;
	state.running = LATE_CLIENTS;
	for (i = 0; i < LATE_CLIENTS; i++) {
		c[i].ch = table_channel(self->srv, table);
		ASSERT_LE(0, c[i].ch);
		pthread_create(&c[i].thread, NULL, late_client_fn, &c[i]);
	}

	late.args = (struct lsw_serve_args){
		.request = (uintptr_t)late.request, .request_max = LSW_CALL_MAX_SIZE,
		.reply = (uintptr_t)&reply, .closed = (uintptr_t)late.closed,
	};
	while (state.running) {
		if (lsw_now() > end)
			stop = 1;
		late.args.timeout = 10 * MS;
		late.args.late = late_nr;
		late_nr = 0;
		ASSERT_EQ(0, ioctl(self->srv, LSW_IOC_SERVER_SERVE, &late.args));
		late_closed(late.closed, late.args.closed_count, table);
		if (late.args.event == LSW_SERVE_POLL) {
			while (epoll_wait(epoll, &event, 1, 0) == 1) {
				i = ioctl(self->srv, LSW_IOC_SERVER_GET_CLOSED, closed);
				ASSERT_LE(0, i);
				late_closed(closed, i, table);
				ASSERT_EQ(sizeof(data), read(state.pipe[0], data, sizeof(data)));
				late_check(data[0], data[1]);
				state.events++;
			}
			late.args.id = 0;
		}
		if (late.args.event != LSW_SERVE_REQUEST)
			continue;

		reply = *msg;
		switch (msg->op) {
		case LATE_OPEN:
			for (nr = 1; nr < LATE_HANDLES && state.round[nr] & 1; nr++) ;
			ASSERT_GT(LATE_HANDLES, nr);
			reply.client = nr;
			reply.value = ++state.round[nr];
			late_nr = ++loops % 8 ? nr : 0;
			break;
		case LATE_CLOSE:
			reply.value = state.round[msg->client] == msg->value;
			state.round[msg->client]++;
			/* a mark may be left if there were too many */
			handle_id(self->srv, LSW_IOC_SERVER_KEEP_HANDLE, table, msg->client);
			break;
		case LATE_CHECK:
			late_check(msg->client, msg->value);
			state.checks++;
			break;
		}
		if (loops % 64 == 0)
			ASSERT_EQ(0, ioctl(self->srv, LSW_IOC_SERVER_KEEP_HANDLES));
	}
	for (i = 0; i < LATE_CLIENTS; i++) {
		pthread_join(c[i].thread, NULL);
		close(c[i].ch);
	}
	late_closed(closed, ioctl(self->srv, LSW_IOC_SERVER_GET_CLOSED, closed), table);
	for (i = 1; i < LATE_HANDLES; i++)
		EXPECT_EQ(0, state.round[i] & 1);
	EXPECT_EQ(0, state.errors);
	EXPECT_LT(100, state.late);
	EXPECT_LT(10, state.slow);
	EXPECT_LT(100, state.checks);
	EXPECT_LT(50, state.events);
	TH_LOG("%ld late, %ld requests, %ld checks, %ld events", state.late, state.slow,
	       state.checks, state.events);
	close(epoll);
}

TEST_HARNESS_MAIN
