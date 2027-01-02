// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * lsw-session - keep a prefix up
 *
 * Without it a prefix lives only as long as a program of it: wineserver goes
 * away with the last one, and with it services, tray icons, COM servers and the
 * tasks that the task scheduler would otherwise run.  This program stays, keeps
 * wineserver and services.exe alive, and talks to the launcher over a socket:
 * it hears that a program is starting (CLIENT_ADD), that one has ended
 * (CLIENT_DEL) and can run one (EXEC).
 *
 *	lsw-session --prefix DIR [--idle-timeout SECONDS] [--foreground]
 *
 * The socket is $XDG_RUNTIME_DIR/lsw/<name>.sock, where <name> is the name of
 * the directory; struct lsw_session_msg is what travels over it.  Without
 * --foreground the program goes into the background once it listens.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "lsw.h"

_Static_assert(sizeof(struct lsw_session_msg) == LSW_SESSION_MAX, "a message is 32 bytes");

#ifndef LSW_ROOT
#define LSW_ROOT "/opt/lsw"
#endif

#define MAX_CLIENTS	64
#define MAX_FRAME	(LSW_SESSION_MAX + 65536)
#define MAX_ARGS	4096
#define RESTART_MAX	3
#define RESTART_MS	1000
#define KILL_MS		5000
#define LOG_MAX		(256 * 1024)
#define LOG_KEEP	(64 * 1024)
#define MAX_HOSTS	64

static const char *root;
static const char *prefix;
static char *socket_path;
static char *pid_path;
static char *log_path;
static int log_fd = -1;
static int session_dir_fd = -1;
static int lock_fd = -1;
static int idle_timeout = 600;
static int listen_fd = -1;
static volatile sig_atomic_t stop_signal;
static pid_t host_pids[MAX_HOSTS];
static int nr_host_pids;
static uint64_t last_host_scan;

struct client {
	int fd;
	int added;
};

static struct client clients[MAX_CLIENTS];
static int nr_clients;
static unsigned int nr_added;	/* clients that said LSW_SESSION_CLIENT_ADD */
static uint64_t last_add;	/* ms, of the last one, or of the last program seen */
static pid_t services_pid;
static int services_restarts;
static uint64_t restart_at;	/* ms, when services.exe is started again */
static char *env_prefix;	/* "WINEPREFIX=<prefix>", to find programs in /proc */

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000ull + ts.tv_nsec / 1000000;
}

static char *aprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static char *aprintf(const char *fmt, ...)
{
	va_list ap;
	char *s;

	va_start(ap, fmt);
	if (vasprintf(&s, fmt, ap) < 0) {
		fputs("bju-session: out of memory\n", stderr);
		exit(3);
	}
	va_end(ap);
	return s;
}

static void __attribute__((noreturn, format(printf, 2, 3))) fail(int status, const char *fmt, ...)
{
	va_list ap;

	fputs("bju-session: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(status);
}

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static const char *proc_root(void)
{
	const char *p = getenv("LSW_PROC_ROOT");

	return p && *p ? p : "/proc";
}

static void sanitize_log_text(char *text)
{
	unsigned char *p = (unsigned char *)text;

	for (; *p; p++)
		if (*p < 0x20 || *p == 0x7f)
			*p = '?';
}

static int write_all(int fd, const char *buf, size_t len)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = write(fd, buf + done, len - done);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!n)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static int pread_all(int fd, char *buf, size_t len, off_t off)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = pread(fd, buf + done, len - done, off + (off_t)done);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!n)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static int pwrite_all(int fd, const char *buf, size_t len, off_t off)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = pwrite(fd, buf + done, len - done, off + (off_t)done);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!n)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static size_t log_timestamp(char *buf, size_t size)
{
	struct timespec ts;
	struct tm tm;
	char head[64];

	clock_gettime(CLOCK_REALTIME, &ts);
	gmtime_r(&ts.tv_sec, &tm);
	strftime(head, sizeof(head), "%Y-%m-%dT%H:%M:%S", &tm);
	return (size_t)snprintf(buf, size, "%s.%03ldZ [lsw-session] ",
				head, ts.tv_nsec / 1000000);
}

static void log_line(const char *text)
{
	char head[96], *safe, *line = NULL;
	int len;

	if (log_fd < 0)
		return;
	log_timestamp(head, sizeof(head));
	safe = strdup(text);
	if (!safe)
		return;
	sanitize_log_text(safe);
	len = asprintf(&line, "%s%s\n", head, safe);
	free(safe);
	if (len < 0) {
		free(line);
		return;
	}
	write_all(log_fd, line, (size_t)len);
	free(line);
}

static void note(const char *fmt, ...)
{
	va_list ap;
	char *text;

	fputs("bju-session: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	if (log_fd < 0)
		return;
	va_start(ap, fmt);
	if (vasprintf(&text, fmt, ap) >= 0) {
		log_line(text);
		free(text);
	}
	va_end(ap);
}

/* Keep one log of the session: when it passes LOG_MAX, keep the latest
 * complete lines in the last LOG_KEEP bytes behind a marker.  A partial last
 * line is kept as it is.  If the window has no complete line to start with
 * (no newline, or the first newline is its last byte), keep the window as a
 * fragment instead of reducing the log to the marker alone.  The tail is read
 * before the old file is touched, and only if its size is stable across the
 * read.  The rewrite stays on the same inode, so the descriptors that children
 * inherited keep writing to the log that the path names.  The bytes that will
 * be overwritten are saved first; the new marker and tail are written over the
 * start through a non-append descriptor, and the file is truncated only after
 * that write succeeded.  If either the write or the truncation fails, the old
 * prefix is written back, so a failed attempt leaves the previous log contents
 * in place (unless that rollback fails too, which is reported).  A writer that
 * appends between the final size check and the truncation can lose those
 * bytes, and readers can see a mixed prefix while the rewrite runs: the cap is
 * best-effort. */
static void bound_log(void)
{
	struct stat st, again;
	char *tail = NULL, *out = NULL, *old_prefix = NULL;
	size_t keep = 0, size, off, marker_len, raw_keep, drop = 0;
	char ts[96];
	int stable = 0;

	if (log_fd < 0)
		return;
	for (int attempt = 0; attempt < 3; attempt++) {
		if (fstat(log_fd, &st) || st.st_size <= LOG_MAX) {
			free(tail);
			return;
		}
		size = (size_t)st.st_size;
		off = size > LOG_KEEP ? size - LOG_KEEP : 0;
		raw_keep = size - off;
		free(tail);
		tail = malloc(raw_keep + 1);
		if (!tail)
			return;
		if (pread_all(log_fd, tail, raw_keep, (off_t)off)) {
			free(tail);
			return;
		}
		keep = raw_keep;
		if (off > 0) {
			char prev;
			ssize_t n;

			do
				n = pread(log_fd, &prev, 1, (off_t)off - 1);
			while (n < 0 && errno == EINTR);
			if (n != 1) {
				free(tail);
				return;
			}
			if (prev != '\n') {
				char *nl = memchr(tail, '\n', raw_keep);

				if (nl) {
					drop = (size_t)(nl - tail) + 1;
					if (drop < raw_keep) {
						memmove(tail, tail + drop, raw_keep - drop);
						keep = raw_keep - drop;
					}
				}
			}
		}
		tail[keep] = 0;
		if (fstat(log_fd, &again)) {
			free(tail);
			return;
		}
		if ((uint64_t)again.st_size == (uint64_t)size) {
			stable = 1;
			break;
		}
	}
	if (!stable) {
		free(tail);
		return;
	}
	log_timestamp(ts, sizeof(ts));
	marker_len = (size_t)snprintf(NULL, 0, "%slog truncated, kept its last %zu bytes\n",
				      ts, keep);
	out = malloc(marker_len + keep + 1);
	if (!out) {
		free(tail);
		return;
	}
	snprintf(out, marker_len + 1, "%slog truncated, kept its last %zu bytes\n",
		 ts, keep);
	if (keep)
		memcpy(out + marker_len, tail, keep);
	free(tail);
	{
		const char *base = strrchr(log_path, '/');
		size_t new_len = marker_len + keep;
		int rw = openat(session_dir_fd, base ? base + 1 : log_path,
				O_WRONLY | O_NOFOLLOW | O_CLOEXEC);

		if (rw < 0 || fstat(rw, &again) || again.st_dev != st.st_dev ||
		    again.st_ino != st.st_ino || !S_ISREG(again.st_mode) ||
		    (uint64_t)size < new_len) {
			if (rw >= 0)
				close(rw);
			free(out);
			fputs("bju-session: cannot reopen the session log to truncate it\n", stderr);
			return;
		}
		old_prefix = malloc(new_len);
		if (!old_prefix || pread_all(log_fd, old_prefix, new_len, 0)) {
			close(rw);
			free(old_prefix);
			free(out);
			fputs("bju-session: cannot read the session log to save its old prefix\n",
			      stderr);
			return;
		}
		if (pwrite_all(rw, out, new_len, 0)) {
			int restored = pwrite_all(rw, old_prefix, new_len, 0);

			close(rw);
			free(old_prefix);
			free(out);
			fputs(restored ? "bju-session: cannot rewrite the truncated session log; "
					 "restoring its old contents also failed\n"
				       : "bju-session: cannot rewrite the truncated session log; "
					 "restored its old contents\n", stderr);
			return;
		}
		if (ftruncate(rw, (off_t)new_len)) {
			int restored = pwrite_all(rw, old_prefix, new_len, 0);

			close(rw);
			free(old_prefix);
			free(out);
			fputs(restored ? "bju-session: cannot truncate the session log; "
					 "restoring its old contents also failed\n"
				       : "bju-session: cannot truncate the session log; "
					 "restored its old contents\n", stderr);
			return;
		}
		close(rw);
		free(old_prefix);
	}
	free(out);
}

static void open_log(void)
{
	struct stat st;
	const char *base;
	char *oldname, *oldpath;

	log_path = lsw_session_log(prefix);
	if (!log_path)
		fail(3, "out of memory");
	base = strrchr(log_path, '/');
	base = base ? base + 1 : log_path;
	oldname = aprintf("%s.1", base);
	oldpath = aprintf("%s.1", log_path);
	if (unlinkat(session_dir_fd, oldname, 0) && errno != ENOENT)
		fail(3, "cannot remove %s: %s", oldpath, strerror(errno));
	if (!fstatat(session_dir_fd, base, &st, AT_SYMLINK_NOFOLLOW)) {
		if (!S_ISREG(st.st_mode)) {
			if (unlinkat(session_dir_fd, base, 0))
				fail(3, "cannot remove %s: %s", log_path, strerror(errno));
		} else if (renameat(session_dir_fd, base, session_dir_fd, oldname)) {
			fail(3, "cannot rotate %s: %s", log_path, strerror(errno));
		}
	} else if (errno != ENOENT) {
		fail(3, "cannot inspect %s: %s", log_path, strerror(errno));
	}
	log_fd = openat(session_dir_fd, base,
			O_RDWR | O_CREAT | O_EXCL | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (log_fd < 0)
		fail(3, "cannot open %s: %s", log_path, strerror(errno));
	if (fstat(log_fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid()) {
		close(log_fd);
		log_fd = -1;
		fail(3, "refusing %s: not a private regular file", log_path);
	}
	if (fchmod(log_fd, 0600))
		fail(3, "cannot restrict %s: %s", log_path, strerror(errno));
	free(oldname);
	free(oldpath);
}

/* ---- the environment of the prefix --------------------------------- */

/* The value of @key in the [@section] of an INI file, or NULL. */
static const char *config_file_value(const char *path, const char *section, const char *key)
{
	static char value[1024];
	char line[256], *text, *eq, *val;
	int inside = 0;
	FILE *f;

	if (!path || !(f = fopen(path, "re")))
		return NULL;
	while (fgets(line, sizeof(line), f)) {
		text = line;
		while (*text == ' ' || *text == '\t')
			text++;
		text[strcspn(text, "\r\n")] = 0;
		if (*text == '[') {
			size_t len = strlen(text);

			if (text[len - 1] == ']') {
				text[len - 1] = 0;
				inside = !strcmp(text + 1, section);
			}
			continue;
		}
		if (!inside || !(eq = strchr(text, '=')))
			continue;
		*eq = 0;
		val = eq + 1;
		while (eq > text && (eq[-1] == ' ' || eq[-1] == '\t'))
			*--eq = 0;
		if (strcmp(text, key))
			continue;
		snprintf(value, sizeof(value), "%s", val);
		fclose(f);
		text = value;
		while (*text == ' ' || *text == '\t')
			text++;
		memmove(value, text, strlen(text) + 1);
		for (text = value + strlen(value); text > value; text--)
			if (text[-1] == ' ' || text[-1] == '\t')
				text[-1] = 0;
			else
				break;
		return value;
	}
	fclose(f);
	return NULL;
}

static int setting_true(const char *value)
{
	return strcasecmp(value, "0") && strcasecmp(value, "false") &&
	       strcasecmp(value, "no") && strcasecmp(value, "off");
}

/*
 * net.allow_l2 of the prefix: the launcher exports LSW_NET_ALLOW_L2=0 when it
 * is false, and a session that was started on its own reads the files itself,
 * because wineserver and the hosts of the drivers inherit it from here.
 */
static void setup_layer2(void)
{
	const char *value = getenv("LSW_NET_ALLOW_L2");
	char *own = aprintf("%s/lsw.conf", prefix), *user = NULL;
	const char *config = getenv("XDG_CONFIG_HOME");

	if (value) {
		if (!setting_true(value))
			setenv("LSW_NET_ALLOW_L2", "0", 1);
		free(own);
		return;
	}
	value = config_file_value(own, "net", "allow_l2");
	if (!value) {
		if (config && *config == '/')
			user = aprintf("%s/lsw/config", config);
		else if (getenv("HOME"))
			user = aprintf("%s/.config/lsw/config", getenv("HOME"));
		value = config_file_value(user, "net", "allow_l2");
	}
	if (value && !setting_true(value))
		setenv("LSW_NET_ALLOW_L2", "0", 1);
	free(own);
	free(user);
}


static void setup_environment(void)
{
	const char *path = getenv("PATH");

	setenv("WINEPREFIX", prefix, 1);
	setenv("WINELOADER", aprintf("%s/bin/wine", root), 1);
	setenv("WINESERVER", aprintf("%s/bin/wineserver", root), 1);
	setenv("PATH", aprintf("%s/bin:%s", root,
			       path && *path ? path : "/usr/local/bin:/usr/bin:/bin"), 1);
	/* quiet unless asked otherwise, as the launcher does */
	setenv("WINEDEBUG", "-all", 0);
	env_prefix = aprintf("WINEPREFIX=%s", prefix);
	setup_layer2();
}

static void make_paths(void)
{
	const char *name = strrchr(prefix, '/');
	char *dir;
	unsigned int i;

	name = name ? name + 1 : prefix;
	if (!*name || strlen(name) > 63)
		fail(1, "%s: the name of a prefix is 1 to 63 characters", prefix);
	for (i = 0; name[i]; i++)
		if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= 'A' && name[i] <= 'Z') ||
		      (name[i] >= '0' && name[i] <= '9') || (i && strchr("._-", name[i]))))
			fail(1, "%s: a prefix name has letters, digits, '.' and '-'", prefix);
	dir = lsw_session_dir();
	if (!dir)
		fail(3, "out of memory");
	session_dir_fd = lsw_session_dir_fd(1);
	if (session_dir_fd < 0)
		fail(3, "cannot use %s: %s", dir, strerror(errno));
	free(dir);
	socket_path = lsw_session_socket(prefix);
	pid_path = lsw_session_pidfile(prefix);
	if (!socket_path || !pid_path)
		fail(3, "out of memory");
}

/* ---- children ------------------------------------------------------ */

/* The standard output and error of the children go to the session log; the
 * launcher's protocol descriptors are not touched. */
static void child_stdio(int quiet_stdin)
{
	int out;

	if (quiet_stdin) {
		int in = open("/dev/null", O_RDONLY);

		if (in >= 0) {
			dup2(in, 0);
			if (in > 2)
				close(in);
		}
	}
	if (log_fd >= 0) {
		if (log_fd != 1)
			dup2(log_fd, 1);
		if (log_fd != 2)
			dup2(log_fd, 2);
		return;
	}
	out = open("/dev/null", O_WRONLY);
	if (out >= 0) {
		dup2(out, 1);
		dup2(out, 2);
		if (out > 2)
			close(out);
	}
}

static pid_t spawn(char *const argv[])
{
	pid_t pid = fork();

	if (pid < 0)
		return -1;
	if (!pid) {
		child_stdio(0);
		execvp(argv[0], argv);
		_exit(127);
	}
	return pid;
}

/* The Windows command of session.boot_command, run when the session starts. */
static void run_boot_command(void)
{
	char *own = aprintf("%s/lsw.conf", prefix), *user = NULL;
	const char *config = getenv("XDG_CONFIG_HOME"), *value;

	value = config_file_value(own, "session", "boot_command");
	if (!value) {
		if (config && *config == '/')
			user = aprintf("%s/lsw/config", config);
		else if (getenv("HOME"))
			user = aprintf("%s/.config/lsw/config", getenv("HOME"));
		value = config_file_value(user, "session", "boot_command");
	}
	if (value && *value) {
		char *argv[] = { aprintf("%s/bin/wine", root), "cmd", "/c", (char *)value, NULL };
		char *wine = argv[0];

		if (spawn(argv) < 0)
			note("cannot run the boot command: %s", strerror(errno));
		else
			note("boot command: %s", value);
		free(wine);
	}
	free(own);
	free(user);
}

/* Wait for @pid, and kill it if it takes longer than @timeout_ms. */
static int wait_for(pid_t pid, int timeout_ms, const char *what)
{
	uint64_t end = now_ms() + timeout_ms;
	int status = 0;

	for (;;) {
		pid_t ret = waitpid(pid, &status, WNOHANG);

		if (ret == pid)
			return status;
		if (ret < 0 && errno != EINTR)
			return -1;
		bound_log();
		if (now_ms() >= end) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			fail(3, "%s did not finish in %d ms", what, timeout_ms);
		}
		usleep(10 * 1000);
	}
}

/* like spawn, with stdin on /dev/null; its output still goes to the log */
static pid_t spawn_quiet(char *const argv[])
{
	pid_t pid = fork();

	if (pid < 0)
		return -1;
	if (!pid) {
		child_stdio(1);
		execvp(argv[0], argv);
		_exit(127);
	}
	return pid;
}

/* like wait_for, but 1 if it ended well and 0 if not, without failing us */
static int wait_quiet(pid_t pid, int timeout_ms)
{
	uint64_t end = now_ms() + timeout_ms;
	int status = 0;

	for (;;) {
		pid_t ret = waitpid(pid, &status, WNOHANG);

		if (ret == pid)
			return WIFEXITED(status) && !WEXITSTATUS(status);
		if (ret < 0 && errno != EINTR)
			return 0;
		bound_log();
		if (now_ms() >= end) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			return 0;
		}
		usleep(10 * 1000);
	}
}

/* A program that comes with the prefix, such as wineboot; 3 if it fails. */
static void run(int timeout_ms, const char *what, char *const argv[])
{
	pid_t pid = spawn(argv);
	int status;

	if (pid < 0)
		fail(3, "cannot run %s: %s", argv[0], strerror(errno));
	status = wait_for(pid, timeout_ms, what);
	if (status == -1)
		fail(3, "cannot wait for %s: %s", what, strerror(errno));
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		fail(3, "%s failed: %s", what,
		     WIFSIGNALED(status) ? strsignal(WTERMSIG(status)) : "exit status");
}

static void prepare_prefix(void)
{
	char *drive_c = aprintf("%s/drive_c", prefix);

	if (!access(drive_c, F_OK))
		return;
	note("%s is new, creating it", prefix);
	{
		char *argv[] = { aprintf("%s/bin/wineboot", root), "-u", NULL };

		run(600 * 1000, "wineboot -u", argv);
	}
	if (access(drive_c, F_OK))
		fail(3, "wineboot -u did not create %s", drive_c);
}

/* A file of /proc, which says that its size is zero: read up to a limit. */
static char *read_proc_file(pid_t pid, const char *name, size_t *size)
{
	char *path = aprintf("%s/%u/%s", proc_root(), (unsigned)pid, name), *buf;
	ssize_t got;
	int fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	free(path);
	if (fd < 0)
		return NULL;
	buf = malloc(256 * 1024);
	if (!buf) {
		close(fd);
		return NULL;
	}
	got = read(fd, buf, 256 * 1024 - 1);
	close(fd);
	if (got < 0) {
		free(buf);
		return NULL;
	}
	buf[got] = 0;
	if (size)
		*size = got;
	return buf;
}

/* whether the arguments of a process (NUL separated) contain one */
static int argv_has(const char *args, size_t size, const char *wanted)
{
	size_t i = 0;

	while (i < size) {
		size_t len = strlen(args + i);

		if (!strcmp(args + i, wanted))
			return 1;
		i += len + 1;
	}
	return 0;
}

/* whether the prefix has a wineserver that stays, made with -p */
static int server_is_persistent(void)
{
	DIR *dir = opendir(proc_root());
	struct dirent *entry;
	int found = 0;

	if (!dir)
		return 0;
	while (!found && (entry = readdir(dir))) {
		char *args, *env;
		size_t args_size, env_size;
		pid_t pid;

		if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
			continue;
		pid = atoi(entry->d_name);
		if (pid == getpid())
			continue;
		args = read_proc_file(pid, "cmdline", &args_size);
		if (!args)
			continue;
		env = read_proc_file(pid, "environ", &env_size);
		if (env && env_size &&
		    memmem(env, env_size, env_prefix, strlen(env_prefix) + 1) &&
		    strstr(args, "wineserver") && argv_has(args, args_size, "-p"))
			found = 1;
		free(env);
		free(args);
	}
	closedir(dir);
	return found;
}

static void start_wineserver(void)
{
	int attempt;

	for (attempt = 0; attempt < 100; attempt++) {
		char *argv[3] = { aprintf("%s/bin/wineserver", root), "-p", NULL };
		pid_t pid;
		int status;

		/* one of ours already, or one of an earlier session that stays */
		if (server_is_persistent())
			break;
		pid = spawn(argv);
		free(argv[0]);
		if (pid < 0)
			fail(3, "cannot run wineserver: %s", strerror(errno));
		/* it goes into the background itself when it has made its socket */
		status = wait_for(pid, 60 * 1000, "wineserver -p");
		if (status != -1 && WIFEXITED(status) && !WEXITSTATUS(status))
			break;	/* a server that stays, without a client */
		/* another one is there.  The one that wineboot leaves goes away with
		 * it, within a few seconds; a persistent one is caught above. */
		bound_log();
		usleep(100 * 1000);
	}
	if (attempt == 100)
		note("wineserver -p did not stay; services.exe may not survive");
}

/* whether argv[0] of a process (NUL separated) is @name */
static int argv0_is(const char *args, size_t size, const char *name)
{
	size_t len = 0, name_len = strlen(name);
	const char *base, *end;

	while (len < size && args[len])
		len++;
	end = args + len;
	base = args;
	for (const char *p = args; p < end; p++)
		if (*p == '/' || *p == '\\')
			base = p + 1;
	return (size_t)(end - base) == name_len && !strcasecmp(base, name);
}

/* the pid of a services.exe of this prefix, or 0; wineboot starts it detached */
static pid_t find_services(void)
{
	DIR *dir = opendir(proc_root());
	struct dirent *entry;
	pid_t found = 0;

	if (!dir)
		return 0;
	while (!found && (entry = readdir(dir))) {
		char *args, *env;
		size_t args_size, env_size;
		pid_t pid;

		if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
			continue;
		pid = atoi(entry->d_name);
		if (pid == getpid())
			continue;
		args = read_proc_file(pid, "cmdline", &args_size);
		if (!args)
			continue;
		env = read_proc_file(pid, "environ", &env_size);
		if (argv0_is(args, args_size, "services.exe") && env && env_size &&
		    memmem(env, env_size, env_prefix, strlen(env_prefix) + 1))
			found = pid;
		free(env);
		free(args);
	}
	closedir(dir);
	return found;
}

/* Note the winedevice.exe processes of our prefix as they come and go.  They
 * inherit services.exe's standard ends, which are the session log. */
static void scan_driver_hosts(void)
{
	DIR *dir;
	struct dirent *entry;
	char alive[MAX_HOSTS] = {0};
	int i;

	if (now_ms() - last_host_scan < 500)
		return;
	last_host_scan = now_ms();
	dir = opendir(proc_root());
	if (!dir)
		return;
	while ((entry = readdir(dir))) {
		char *args, *env, cmd[512];
		size_t args_size, env_size, len = 0;
		pid_t pid;

		if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
			continue;
		pid = atoi(entry->d_name);
		if (pid == getpid())
			continue;
		for (i = 0; i < nr_host_pids; i++)
			if (host_pids[i] == pid)
				break;
		if (i < nr_host_pids) {
			alive[i] = 1;
			continue;
		}
		args = read_proc_file(pid, "cmdline", &args_size);
		if (!args)
			continue;
		if (!argv0_is(args, args_size, "winedevice.exe")) {
			free(args);
			continue;
		}
		env = read_proc_file(pid, "environ", &env_size);
		if (env && env_size &&
		    memmem(env, env_size, env_prefix, strlen(env_prefix) + 1)) {
			size_t pos;

			for (pos = 0; pos < args_size && len + 1 < sizeof(cmd); pos++) {
				if (args[pos])
					cmd[len++] = args[pos];
				else if (len && cmd[len - 1] != ' ')
					cmd[len++] = ' ';
			}
			while (len && cmd[len - 1] == ' ')
				len--;
			cmd[len] = 0;
			if (nr_host_pids < MAX_HOSTS) {
				host_pids[nr_host_pids] = pid;
				alive[nr_host_pids] = 1;
				nr_host_pids++;
				note("driver host started (pid %d): %s", pid, cmd);
			}
		}
		free(env);
		free(args);
	}
	closedir(dir);
	for (i = 0; i < nr_host_pids; ) {
		if (alive[i]) {
			i++;
			continue;
		}
		note("driver host ended (pid %d)", host_pids[i]);
		memmove(host_pids + i, host_pids + i + 1,
			(nr_host_pids - i - 1) * sizeof(*host_pids));
		memmove(alive + i, alive + i + 1, nr_host_pids - i - 1);
		nr_host_pids--;
	}
}

/* A client that asks for the Task Scheduler before the service manager serves
 * gets SCHED_E_SERVICE_NOT_RUNNING, as a launcher did.  Wait until a client can
 * ask, which also starts the scheduler; clients of the socket wait meanwhile. */
static void wait_for_scheduler(void)
{
	int attempt;

	for (attempt = 0; attempt < 60; attempt++) {
		char *argv[] = { aprintf("%s/bin/wine", root), "schtasks", "/query", NULL };
		pid_t pid = spawn_quiet(argv);

		free(argv[0]);
		if (pid < 0)
			break;
		if (wait_quiet(pid, 30 * 1000))
			return;
		bound_log();
		usleep(500 * 1000);
	}
	note("the Task Scheduler did not answer; scheduled tasks wait for a program");
}

static pid_t start_services(void)
{
	char *argv[] = { aprintf("%s/bin/wine", root), "cmd", "/c", "exit", NULL };
	pid_t pid, found;

	/* On a server that has not run wineboot, this first client starts it, and
	 * wineboot starts services.exe and waits until they are ready.  Where that
	 * has happened already, this does nothing and services starts directly. */
	pid = spawn_quiet(argv);
	free(argv[0]);
	if (pid > 0)
		wait_quiet(pid, 120 * 1000);

	if ((found = find_services())) {
		note("services.exe running (pid %d)", found);
		return found;
	}

	argv[0] = aprintf("%s/bin/wine", root);
	argv[1] = "C:\\windows\\system32\\services.exe";
	argv[2] = NULL;
	pid = spawn(argv);
	free(argv[0]);
	if (pid < 0)
		note("cannot run services.exe: %s", strerror(errno));
	else
		note("services.exe started (pid %d)", pid);
	return pid;
}

static void stop_services(void)
{
	uint64_t end;

	if (!services_pid)
		return;
	kill(services_pid, SIGTERM);
	for (end = now_ms() + KILL_MS; now_ms() < end; ) {
		waitpid(services_pid, NULL, WNOHANG);
		if (kill(services_pid, 0) < 0 && errno == ESRCH) {
			services_pid = 0;
			return;
		}
		usleep(10 * 1000);
	}
	kill(services_pid, SIGKILL);
	waitpid(services_pid, NULL, WNOHANG);
	services_pid = 0;
}

static void stop_wineserver(void)
{
	char *argv[] = { aprintf("%s/bin/wineserver", root), "-k", NULL };
	pid_t pid = spawn(argv);

	if (pid < 0)
		return;
	wait_for(pid, KILL_MS, "wineserver -k");
}

static void services_gone(void)
{
	services_pid = 0;
	if (services_restarts >= RESTART_MAX) {
		note("services.exe has stopped %d times, not starting it again",
		     services_restarts);
		return;
	}
	services_restarts++;
	restart_at = now_ms() + RESTART_MS;
	note("services.exe stopped, starting it again in %d ms (restart %d)",
	     RESTART_MS, services_restarts);
}

static void reap(void)
{
	int status;
	pid_t pid;

	while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
		if (pid != services_pid)
			continue;
		services_gone();
	}
	/* the one that wineboot started is not our child, so waitpid cannot see it */
	if (services_pid && kill(services_pid, 0) < 0 && errno == ESRCH)
		services_gone();
}

/* ---- clients ------------------------------------------------------- */

static void drop_client(struct client *c)
{
	int i;

	if (c->added && nr_added)
		nr_added--;
	if (c->fd >= 0)
		close(c->fd);
	for (i = 0; i < nr_clients; i++)
		if (&clients[i] == c) {
			memmove(clients + i, clients + i + 1, (nr_clients - i - 1) * sizeof(*clients));
			nr_clients--;
			memset(clients + nr_clients, 0, sizeof(*clients));
			break;
		}
}

static void reply(struct client *c, const struct lsw_session_msg *msg, uint64_t value)
{
	struct lsw_session_msg out = *msg;

	out.value = value;
	send(c->fd, &out, sizeof(out), MSG_NOSIGNAL);
}

static void finish(int status) __attribute__((noreturn));

static void finish(int status)
{
	int i;

	/* in the reverse order of the start: services, then the server */
	note("session stop");
	stop_services();
	stop_wineserver();
	if (log_fd >= 0) {
		close(log_fd);
		log_fd = -1;
	}
	for (i = 0; i < nr_clients; i++)
		close(clients[i].fd);
	if (listen_fd >= 0)
		close(listen_fd);
	if (socket_path)
		unlink(socket_path);
	if (pid_path)
		unlink(pid_path);
	exit(status);
}

static void on_signal(int sig)
{
	stop_signal = sig;
}

/* ---- EXEC ---------------------------------------------------------- */

static void exec_client(struct client *c, const struct lsw_session_msg *msg, char *payload,
			size_t size, int *fds, int nfds, int *nfds_out)
{
	uint64_t argc64 = msg->arg[0], len64 = msg->arg[1];
	unsigned int argc, i;
	size_t pos = 0;
	char **argv;
	pid_t pid;
	int status = 0;

	if (!(msg->flags & LSW_SESSION_FDS) || nfds != 3 || !argc64 || argc64 > MAX_ARGS ||
	    len64 > size)
		goto malformed;
	argc = argc64;
	*nfds_out = nfds;
	argv = calloc(argc + 1, sizeof(*argv));
	if (!argv)
		fail(3, "out of memory");
	for (i = 0; i < argc; i++) {
		size_t left = size - pos;

		if (!left || !memchr(payload + pos, 0, left)) {
			free(argv);
			goto malformed;
		}
		argv[i] = payload + pos;
		pos += strlen(payload + pos) + 1;
	}
	if (pos != size) {
		free(argv);
		goto malformed;
	}
	pid = fork();
	if (pid < 0) {
		free(argv);
		reply(c, msg, (uint64_t)-1);
		return;
	}
	if (!pid) {
		dup2(fds[0], 0);
		dup2(fds[1], 1);
		dup2(fds[2], 2);
		execvp(argv[0], argv);
		_exit(127);
	}
	/* the same ends in this process would keep the program from seeing the end of them */
	for (i = 0; i < (unsigned int)nfds; i++) {
		close(fds[i]);
		fds[i] = -1;
	}
	*nfds_out = 0;
	for (;;) {
		pid_t ret = waitpid(pid, &status, WNOHANG);

		if (ret == pid)
			break;
		if (ret < 0 && errno != EINTR)
			break;
		bound_log();
		usleep(10 * 1000);
	}
	reply(c, msg, status);
	free(argv);
	return;

malformed:
	drop_client(c);
}

/* ---- the loop ------------------------------------------------------ */

/*
 * Whether any program of the prefix is running.  A client that says CLIENT_ADD
 * connects, says so and is gone at once -- the launcher leaves nothing open in
 * the program -- so the count of clients says nothing about that; the time of
 * the last one is all that is left.  So look for a process that has WINEPREFIX
 * set to ours and is not one of ours, which services.exe and its children are.
 */
static int is_ours(pid_t pid)
{
	char buf[4096];

	for (int depth = 0; depth < 16; depth++) {
		pid_t ppid = 0;
		char *path, *end;
		ssize_t size;
		int fd;

		path = aprintf("%s/%u/stat", proc_root(), (unsigned)pid);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		free(path);
		if (fd < 0)
			return 0;
		size = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (size <= 0)
			return 0;
		buf[size] = 0;
		/* the format is "pid (name) state ppid ...", and a name can have ')' */
		end = strrchr(buf, ')');
		if (!end || sscanf(end + 1, " %*c %d", &ppid) != 1)
			return 0;
		if (ppid == getpid())
			return 1;
		if (ppid <= 1)
			return 0;
		pid = ppid;
	}
	return 0;
}

static int prefix_in_use(void)
{
	DIR *dir;
	struct dirent *entry;
	int busy = 0;

	dir = opendir(proc_root());
	if (!dir)
		return 0;
	while (!busy && (entry = readdir(dir))) {
		char *buf;
		size_t size;
		pid_t pid;

		if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
			continue;
		pid = atoi(entry->d_name);
		if (pid == getpid() || is_ours(pid))
			continue;
		buf = read_proc_file(pid, "environ", &size);
		if (buf && size && memmem(buf, size, env_prefix, strlen(env_prefix) + 1))
			busy = 1;
		free(buf);
	}
	closedir(dir);
	return busy;
}

/* whether a directory holds a regular file, at any depth (task folders nest) */
static int has_file(const char *dir, int depth)
{
	DIR *d;
	struct dirent *entry;
	int found = 0;

	if (depth > 8 || !(d = opendir(dir)))
		return 0;
	while (!found && (entry = readdir(d))) {
		char *path;
		struct stat st;

		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		path = aprintf("%s/%s", dir, entry->d_name);
		if (!lstat(path, &st)) {
			if (S_ISREG(st.st_mode))
				found = 1;
			else if (S_ISDIR(st.st_mode))
				found = has_file(path, depth + 1);
		}
		free(path);
	}
	closedir(d);
	return found;
}

/* The prefix has tasks for its Task Scheduler, as XML under
 * C:\windows\system32\tasks.  It is not idle then: this session is what keeps
 * the scheduler alive to run them. */
static int prefix_has_tasks(void)
{
	char *dir = aprintf("%s/drive_c/windows/system32/tasks", prefix);
	int found = has_file(dir, 0);

	free(dir);
	return found;
}

static int idle_expired(void)
{
	if (!idle_timeout || nr_clients || nr_added)
		return 0;
	if (now_ms() - last_add < (uint64_t)idle_timeout * 1000)
		return 0;
	if (prefix_in_use()) {
		last_add = now_ms();
		return 0;
	}
	if (prefix_has_tasks())
		return 0;
	return 1;
}

static void accept_client(void)
{
	struct client *c;
	int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);

	if (fd < 0)
		return;
	if (nr_clients == MAX_CLIENTS) {
		close(fd);
		return;
	}
	c = &clients[nr_clients++];
	c->fd = fd;
	c->added = 0;
}

static ssize_t read_frame(int fd, void *frame, size_t size, int *fds, int *nfds)
{
	struct iovec iov = { frame, size };
	char control[CMSG_SPACE(3 * sizeof(int))];
	struct msghdr hdr = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = control, .msg_controllen = sizeof(control),
	};
	struct cmsghdr *cm;
	ssize_t ret;

	*nfds = 0;
	ret = recvmsg(fd, &hdr, MSG_CMSG_CLOEXEC);
	if (ret < 0)
		return errno == EINTR ? 0 : -1;
	if (!ret)
		return -1;
	for (cm = CMSG_FIRSTHDR(&hdr); cm; cm = CMSG_NXTHDR(&hdr, cm)) {
		int *rights, n, i;

		if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS)
			continue;
		n = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		rights = (int *)CMSG_DATA(cm);
		for (i = 0; i < n; i++)
			if (*nfds < 3)
				fds[(*nfds)++] = rights[i];
			else
				close(rights[i]);
	}
	if (hdr.msg_flags & MSG_TRUNC)
		return -1;
	return ret;
}

static void handle_client(struct client *c)
{
	static uint8_t frame[MAX_FRAME];
	struct lsw_session_msg *msg = (struct lsw_session_msg *)frame;
	int fds[3], nfds = 0, i;
	ssize_t size;

	size = read_frame(c->fd, frame, sizeof(frame), fds, &nfds);
	if (size < 0) {
		for (i = 0; i < nfds; i++)
			close(fds[i]);
		drop_client(c);
		return;
	}
	if (size == 0)
		return;		/* EINTR */
	if (size < (ssize_t)sizeof(*msg)) {
		for (i = 0; i < nfds; i++)
			close(fds[i]);
		drop_client(c);
		return;
	}

	switch (msg->op) {
	case LSW_SESSION_PING:
		reply(c, msg, nr_added);
		break;
	case LSW_SESSION_CLIENT_ADD:
		if (!c->added) {
			c->added = 1;
			nr_added++;
			last_add = now_ms();
		}
		reply(c, msg, nr_added);
		break;
	case LSW_SESSION_CLIENT_DEL:
		if (c->added) {
			c->added = 0;
			nr_added--;
		}
		reply(c, msg, nr_added);
		break;
	case LSW_SESSION_STOP:
		for (i = 0; i < nfds; i++)
			close(fds[i]);
		reply(c, msg, 0);
		finish(0);
	case LSW_SESSION_EXEC:
		exec_client(c, msg, (char *)frame + sizeof(*msg), size - sizeof(*msg), fds, nfds,
			    &nfds);
		break;
	default:
		/* what this version does not know, it answers without doing anything */
		reply(c, msg, 0);
		break;
	}
	for (i = 0; i < nfds; i++)
		close(fds[i]);
}

/* One session per prefix: hold an exclusive lock from before the log is
 * rotated until this process ends, so a second start never touches it. */
static void acquire_session_lock(void)
{
	const char *name = strrchr(prefix, '/');
	char *lockname;
	struct stat st;

	name = name ? name + 1 : prefix;
	lockname = aprintf("%s.lock", name);
	lock_fd = openat(session_dir_fd, lockname,
			 O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (lock_fd < 0)
		fail(3, "cannot lock %s: %s", prefix, strerror(errno));
	if (fstat(lock_fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid())
		fail(3, "refusing lock of %s: not a private regular file", prefix);
	if (fchmod(lock_fd, 0600))
		fail(3, "cannot restrict lock of %s: %s", prefix, strerror(errno));
	if (flock(lock_fd, LOCK_EX | LOCK_NB)) {
		if (errno == EWOULDBLOCK || errno == EAGAIN)
			fail(2, "there is a session for %s already", prefix);
		fail(3, "cannot lock %s: %s", prefix, strerror(errno));
	}
	free(lockname);
}

/* Refuse a second session before its log moves the running one away. */
static void check_no_session(void)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int old;

	if (strlen(socket_path) >= sizeof(addr.sun_path))
		fail(1, "%s is too long for a socket", socket_path);
	if (access(socket_path, F_OK))
		return;
	strcpy(addr.sun_path, socket_path);
	old = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (old >= 0 && !connect(old, (struct sockaddr *)&addr, sizeof(addr))) {
		close(old);
		fail(2, "there is a session for %s already", prefix);
	}
	if (old >= 0)
		close(old);
	/* a session that died without cleaning up leaves its file */
	unlink(socket_path);
}

static void open_socket(void)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int fd;

	if (strlen(socket_path) >= sizeof(addr.sun_path))
		fail(1, "%s is too long for a socket", socket_path);
	strcpy(addr.sun_path, socket_path);
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0)
		fail(3, "cannot make a socket: %s", strerror(errno));
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)))
		fail(3, "cannot bind %s: %s", socket_path, strerror(errno));
	if (listen(fd, 16))
		fail(3, "cannot listen on %s: %s", socket_path, strerror(errno));
	if (chmod(socket_path, 0600))
		fail(3, "cannot restrict %s: %s", socket_path, strerror(errno));
	listen_fd = fd;
}

static void write_pid_file(void)
{
	struct stat st;
	const char *base = strrchr(pid_path, '/');
	char buf[32];
	int fd, size;

	base = base ? base + 1 : pid_path;
	fd = openat(session_dir_fd, base,
		    O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		fail(3, "cannot write %s: %s", pid_path, strerror(errno));
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid()) {
		close(fd);
		fail(3, "refusing %s: not a private regular file", pid_path);
	}
	if (fchmod(fd, 0600))
		fail(3, "cannot restrict %s: %s", pid_path, strerror(errno));
	size = snprintf(buf, sizeof(buf), "%u\n", getpid());
	if (write(fd, buf, size) != size)
		fail(3, "cannot write %s: %s", pid_path, strerror(errno));
	close(fd);
}

/* Leave @ready_w open in the child, so that the parent knows when it listens. */
static void daemonize(int ready_r, int ready_w)
{
	pid_t pid = fork();

	if (pid < 0)
		fail(3, "cannot fork: %s", strerror(errno));
	if (!pid) {
		int null;

		close(ready_r);
		setsid();
		null = open("/dev/null", O_RDWR | O_CLOEXEC);
		if (null >= 0) {
			dup2(null, 0);
			dup2(null, 1);
			if (null > 2)
				close(null);
		}
		return;
	}
	close(ready_w);
	/* the parent waits for the child to listen, and leaves with its status */
	close(listen_fd);
	{
		char status;
		ssize_t n;

		do
			n = read(ready_r, &status, 1);
		while (n < 0 && errno == EINTR);
		close(ready_r);
		if (n == 1)
			exit(0);
		waitpid(pid, NULL, 0);
		exit(3);
	}
}

static int handle_ready(int fd)
{
	char status = 'k';

	return write(fd, &status, 1) == 1 ? 0 : -1;
}

static void usage(FILE *out)
{
	fprintf(out,
		"usage: bju-session --prefix DIR [--idle-timeout SECONDS] [--foreground]\n"
		"\n"
		"  --prefix DIR         the prefix to keep up\n"
		"  --idle-timeout N     end after N seconds in which nothing used it,\n"
		"                       0 never (default 600)\n"
		"  --foreground         do not go into the background\n");
}

int main(int argc, char **argv)
{
	const char *given = NULL;
	int foreground = 0, i, ready[2] = { -1, -1 }, timeout, polled;
	struct pollfd fds[1 + MAX_CLIENTS];

	root = getenv("LSW_ROOT");
	if (!root || !*root)
		root = LSW_ROOT;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--prefix") && i + 1 < argc) {
			given = argv[++i];
		} else if (!strcmp(argv[i], "--idle-timeout") && i + 1 < argc) {
			char *end;

			idle_timeout = strtol(argv[++i], &end, 10);
			if (*end || idle_timeout < 0)
				fail(1, "%s is not a number of seconds", argv[i]);
		} else if (!strcmp(argv[i], "--foreground")) {
			foreground = 1;
		} else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage(stdout);
			return 0;
		} else {
			usage(stderr);
			return 1;
		}
	}
	if (!given) {
		usage(stderr);
		return 1;
	}
	prefix = realpath(given, NULL);
	if (!prefix)
		fail(2, "%s: %s", given, strerror(errno));
	if (access(prefix, W_OK))
		fail(2, "%s: %s", prefix, strerror(errno));

	umask(077);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	setup_environment();
	make_paths();
	acquire_session_lock();
	check_no_session();
	open_log();
	if (!foreground) {
		if (pipe2(ready, O_CLOEXEC))
			fail(3, "cannot make a pipe: %s", strerror(errno));
		daemonize(ready[0], ready[1]);
	}
	note("session start for %s (pid %d)", prefix, getpid());
	prepare_prefix();
	open_socket();
	write_pid_file();
	if (ready[1] >= 0) {
		handle_ready(ready[1]);
		close(ready[1]);
	}

	note("keeping %s up; socket %s", prefix, socket_path);
	start_wineserver();
	services_pid = start_services();
	if (services_pid > 0)
		wait_for_scheduler();
	run_boot_command();
	last_add = now_ms();

	for (;;) {
		uint64_t now;
		int nr;

		if (stop_signal)
			finish(0);
		bound_log();
		reap();
		scan_driver_hosts();
		if (!services_pid && restart_at && now_ms() >= restart_at) {
			restart_at = 0;
			services_pid = start_services();
		}
		if (idle_expired())
			finish(0);

		/* what is needed soonest: a client, the restart, or the idle end */
		now = now_ms();
		timeout = 1000;
		if (restart_at && restart_at > now && restart_at - now < (uint64_t)timeout)
			timeout = restart_at - now;
		if (idle_timeout && !nr_clients && !nr_added) {
			uint64_t end = last_add + (uint64_t)idle_timeout * 1000;

			if (end <= now)
				timeout = 0;
			else if (end - now < (uint64_t)timeout)
				timeout = end - now;
		}

		fds[0].fd = listen_fd;
		fds[0].events = POLLIN;
		fds[0].revents = 0;
		for (nr = 0; nr < nr_clients; nr++) {
			fds[nr + 1].fd = clients[nr].fd;
			fds[nr + 1].events = POLLIN;
			fds[nr + 1].revents = 0;
		}
		if (poll(fds, nr_clients + 1, timeout) < 0) {
			if (errno == EINTR)
				continue;
			fail(3, "cannot poll: %s", strerror(errno));
		}
		bound_log();
		polled = nr_clients;
		if (fds[0].revents & POLLIN)
			accept_client();
		/* from the end, since a client that leaves moves the others */
		for (nr = polled - 1; nr >= 0; nr--) {
			if (!fds[nr + 1].revents)
				continue;
			if (fds[nr + 1].revents & (POLLIN | POLLHUP | POLLERR))
				handle_client(&clients[nr]);
		}
	}
}
