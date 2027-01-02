// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Where the launcher and lsw-session find each other.
 *
 * A prefix has one session, and its socket and pid file are named after the
 * prefix in a directory of the user's runtime directory.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "lsw.h"

/* $XDG_RUNTIME_DIR/lsw, or a directory of our own under /tmp */
char *lsw_session_dir(void)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	char *dir;

	if (runtime && *runtime == '/') {
		if (asprintf(&dir, "%s/lsw", runtime) < 0)
			return NULL;
		return dir;
	}
	if (asprintf(&dir, "/tmp/lsw-%u/lsw", (unsigned)getuid()) < 0)
		return NULL;
	return dir;
}

static char *session_file(const char *prefix, const char *extension)
{
	const char *name = strrchr(prefix, '/');
	char *dir = lsw_session_dir(), *path;

	name = name ? name + 1 : prefix;
	if (!dir)
		return NULL;
	if (asprintf(&path, "%s/%s.%s", dir, name, extension) < 0)
		path = NULL;
	free(dir);
	return path;
}

char *lsw_session_socket(const char *prefix)
{
	return session_file(prefix, "sock");
}

char *lsw_session_pidfile(const char *prefix)
{
	return session_file(prefix, "pid");
}

/* the log of the services and driver hosts that the session keeps up */
char *lsw_session_log(const char *prefix)
{
	return session_file(prefix, "log");
}

/* Open a subdirectory of @parent, making it with mode 0700 when @create is
 * set, and refuse one that is not a directory of ours with that exact mode. */
static int open_private_child(int parent, const char *name, int create)
{
	struct stat st;
	int fd;

	if (create && mkdirat(parent, name, 0700) && errno != EEXIST)
		return -1;
	fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
	    (st.st_mode & 07777) != 0700) {
		close(fd);
		errno = EACCES;
		return -1;
	}
	return fd;
}

/*
 * Open the runtime directory of the sessions, the one lsw_session_dir() names,
 * optionally creating it.  The directory must belong to the user and be
 * private (0700); with no XDG_RUNTIME_DIR the fallback in /tmp is checked one
 * component at a time so a pre-created directory or symlink is refused.
 */
int lsw_session_dir_fd(int create)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	struct stat st;
	int parent, fd;

	if (runtime && *runtime == '/') {
		parent = open(runtime, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		if (parent < 0)
			return -1;
		if (fstat(parent, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
		    (st.st_mode & 0022)) {
			close(parent);
			errno = EACCES;
			return -1;
		}
		fd = open_private_child(parent, "lsw", create);
		close(parent);
		return fd;
	}
	parent = open("/tmp", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (parent < 0)
		return -1;
	if (fstat(parent, &st) || !S_ISDIR(st.st_mode) || st.st_uid != 0 ||
	    !(st.st_mode & S_ISVTX)) {
		close(parent);
		errno = EACCES;
		return -1;
	}
	char name[64];
	if (snprintf(name, sizeof(name), "lsw-%u", (unsigned)getuid()) >= (int)sizeof(name)) {
		close(parent);
		errno = EOVERFLOW;
		return -1;
	}
	fd = open_private_child(parent, name, create);
	close(parent);
	if (fd < 0)
		return -1;
	parent = fd;
	fd = open_private_child(parent, "lsw", create);
	close(parent);
	return fd;
}
