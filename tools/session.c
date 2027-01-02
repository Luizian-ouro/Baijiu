// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Where the launcher and lsw-session find each other.
 *
 * A prefix has one session, and its socket and pid file are named after the
 * prefix in a directory of the user's runtime directory.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
