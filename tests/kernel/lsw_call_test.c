// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tests for calls to a server process (LSW_IOC_CALL and LSW_IOC_SERVER_*).
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include "../../lib/lsw_client.h"
#include "upstream/kselftest_harness.h"

#define MS 1000000ull
#define DATA_MAX (LSW_CALL_MAX_SIZE - LSW_CALL_HEADER)

enum op { OP_ECHO, OP_SUM, OP_WAIT, OP_QUIT, OP_DESTROY, OP_CREATE };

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
			srv->errors++;
			break;
		}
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
	args.flags = 2;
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

TEST_HARNESS_MAIN
