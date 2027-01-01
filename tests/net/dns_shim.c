// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * What lsw-net tells the resolver, with no systemd-resolved and no root.
 *
 * lsw-net runs /usr/bin/resolvectl by that absolute path, so a fake in PATH is
 * no use to it, and an interface for it to name takes CAP_NET_ADMIN.  This
 * shim, loaded in front of it, answers TUNGETIFF with an interface of its own
 * and writes down the arguments of every start of the resolver instead of
 * making it; the status that lsw-net sees is LSW_TEST_EXEC_STATUS.
 *
 * The log has a line for each call, the path and then the arguments, separated
 * by '|'; an empty argument is an empty field:
 *
 *	/usr/bin/resolvectl|resolvectl|dns|lsw0|10.213.0.53|2001:db8::53
 *
 * LSW_TEST_EXEC_LOG names the file, and LSW_TEST_EXEC_STATUS the exit status
 * of the resolver (0 by default).  It is built and used by tests/net/guard.sh.
 *
 * A resolver that fails makes lsw-net apply the name servers through
 * openresolv's resolvconf and then through a marked block of /etc/resolv.conf.
 * The caller keeps both in its sandbox with LSW_NET_RESOLVCONF,
 * LSW_NET_RESOLV_CONF and LSW_NET_STATE_DIR; as a last guard, this shim
 * refuses to start a resolvconf of the machine, which would rewrite the
 * machine's /etc/resolv.conf, and logs the attempt.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define FAKE_INDEX	1
#define FAKE_NAME	"lsw0"
#define RESOLVER	"/usr/bin/resolvectl"

static int machine_resolvconf(const char *path)
{
	static const char *const candidates[] = {
		"/usr/sbin/resolvconf", "/sbin/resolvconf", "/usr/bin/resolvconf"
	};
	unsigned int i;

	for (i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++)
		if (!strcmp(path, candidates[i]))
			return 1;
	return 0;
}

static void log_call(const char *path, char *const argv[])
{
	const char *file = getenv("LSW_TEST_EXEC_LOG");
	size_t used;
	char line[4096];
	int i, fd;

	if (!file)
		return;
	used = (size_t)snprintf(line, sizeof(line), "%s", path);
	for (i = 0; argv[i] && used < sizeof(line) - 1; i++)
		used += (size_t)snprintf(line + used, sizeof(line) - used, "|%s", argv[i]);
	if (used >= sizeof(line) - 1)
		return;
	line[used++] = '\n';
	fd = open(file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	if (fd < 0)
		return;
	write(fd, line, used);
	close(fd);
}

int execve(const char *path, char *const argv[], char *const envp[])
{
	static int (*real)(const char *, char *const[], char *const[]);
	const char *status;

	if (!strcmp(path, RESOLVER)) {
		log_call(path, argv);
		status = getenv("LSW_TEST_EXEC_STATUS");
		_exit(status ? atoi(status) : 0);
	}
	if (machine_resolvconf(path)) {
		/* the caller should have pointed LSW_NET_RESOLVCONF elsewhere */
		log_call(path, argv);
		_exit(1);
	}
	if (!real)
		real = (int (*)(const char *, char *const[], char *const[]))dlsym(RTLD_NEXT, "execve");
	return real(path, argv, envp);
}

int ioctl(int fd, unsigned long request, ...)
{
	static int (*real)(int, unsigned long, ...);
	struct ifreq *ifr;
	va_list args;
	void *arg;

	va_start(args, request);
	arg = va_arg(args, void *);
	va_end(args);
	if (fd == 3 && request == TUNGETIFF) {
		ifr = arg;
		memset(ifr->ifr_name, 0, IFNAMSIZ);
		memcpy(ifr->ifr_name, FAKE_NAME, sizeof(FAKE_NAME));
		return 0;
	}
	if (!real)
		real = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
	return real(fd, request, arg);
}

unsigned int if_nametoindex(const char *name)
{
	static unsigned int (*real)(const char *);

	if (!strcmp(name, FAKE_NAME))
		return FAKE_INDEX;
	if (!real)
		real = (unsigned int (*)(const char *))dlsym(RTLD_NEXT, "if_nametoindex");
	return real(name);
}

char *if_indextoname(unsigned int index, char name[IF_NAMESIZE])
{
	static char *(*real)(unsigned int, char *);

	if (index == FAKE_INDEX) {
		strncpy(name, FAKE_NAME, IF_NAMESIZE);
		return name;
	}
	if (!real)
		real = (char *(*)(unsigned int, char *))dlsym(RTLD_NEXT, "if_indextoname");
	return real(index, name);
}
