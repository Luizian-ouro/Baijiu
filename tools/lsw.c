// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * bju - run Windows programs, DLLs, scripts, installers and links
 *
 * lsw.ko starts this for every PE file that is executed, as
 *
 *	bju --exe path args...
 *	bju --dll path args...
 *
 * and people can call it directly as "bju program.exe args...".  It picks the
 * prefix, sets up the environment and replaces itself with the Wine loader, so
 * no process is left in between.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "../include/uapi/lsw.h"
#include "lsw-net-dns.h"
#include "lsw.h"

#ifndef LSW_VERSION
#define LSW_VERSION "unknown"
#endif
#ifndef LSW_ROOT
#define LSW_ROOT "/opt/lsw"
#endif

#define MACHINE_I386	0x014c
#define MACHINE_AMD64	0x8664
#define DLL_CHARACTERISTIC 0x2000

static const char *root;

static void set_wine_env(const char *prefix);
static void install_unix_exe(const char *prefix);
static char *try_dos_path(const char *path);

static void __attribute__((noreturn, format(printf, 1, 2))) die(const char *fmt, ...)
{
	va_list ap;

	fputs("bju: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(126);
}

char *format(const char *fmt, ...)
{
	va_list ap;
	char *s;

	va_start(ap, fmt);
	if (vasprintf(&s, fmt, ap) < 0)
		die("out of memory");
	va_end(ap);
	return s;
}

/* mkdir -p, and -1 when the last part cannot be made: a report about the
 * prefix has to work even where there is no room for it. */
static int make_dirs_try(const char *path)
{
	char *copy = format("%s", path), *p;
	int ret = 0;

	for (p = copy + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = 0;
		mkdir(copy, 0777);
		*p = '/';
	}
	if (mkdir(copy, 0700) && errno != EEXIST) {
		free(copy);
		return -1;
	}
	free(copy);
	return ret;
}

/* For the callers that cannot go on without it, which is most of them. */
void make_dirs(const char *path)
{
	if (make_dirs_try(path))
		die("cannot create %s: %s", path, strerror(errno));
}

/*
 * A prefix is a name in a directory of prefixes, so that a machine can have
 * more than one, the way WSL has more than one distribution.  An installation
 * from before that has one prefix, which becomes "default"; LSW_PREFIX and
 * WINEPREFIX still say which prefix a program runs in.
 */
static char *data_home(void)
{
	const char *p = getenv("XDG_DATA_HOME");

	if (p && *p == '/')
		return format("%s/lsw", p);
	if ((p = getenv("HOME")) && *p == '/')
		return format("%s/.local/share/lsw", p);
	die("neither XDG_DATA_HOME nor HOME is set");
}

static char *prefixes_home(void)
{
	char *data = data_home(), *ret = format("%s/prefixes", data);

	free(data);
	return ret;
}

static char *prefix_dir(const char *name)
{
	char *prefixes = prefixes_home(), *ret = format("%s/%s", prefixes, name);

	free(prefixes);
	return ret;
}

static int prefix_exists(const char *name)
{
	struct stat st;

	return !lstat(prefix_dir(name), &st);
}

static int prefix_is_legacy(const char *name)
{
	struct stat st;

	return !lstat(prefix_dir(name), &st) && S_ISLNK(st.st_mode);
}

/* The directory of prefixes, with the one of an older installation as default. */
static void ensure_layout(void)
{
	char *data = data_home(), *prefixes = format("%s/prefixes", data), *legacy = format("%s/prefix", data);
	struct stat st;

	if (make_dirs_try(data) && stat(data, &st))
		return;		/* nothing can be made here; callers cope with that */
	if (stat(prefixes, &st)) {
		make_dirs_try(prefixes);
		/* the default one exists from the start, so that both of its names work */
		make_dirs_try(format("%s/default", prefixes));
	}
	/*
	 * The name that an older installation used is the prefix that is called
	 * "default", whichever of the two came first, so that neither old scripts
	 * nor new ones have to know about the other.
	 */
	if (!lstat(legacy, &st))
		symlink(legacy, format("%s/default", prefixes));
	else
		symlink(format("%s/default", prefixes), legacy);
}

/* Letters, digits, '.' and '-' after the first letter or digit. */
static int valid_prefix_name(const char *name)
{
	size_t i;

	if (!name[0] || strlen(name) > 63)
		return 0;
	for (i = 0; name[i]; i++)
		if (!isalnum((unsigned char)name[i]) && (i == 0 || (name[i] != '.' && name[i] != '-' && name[i] != '_')))
			return 0;
	return 1;
}

/* ---- configuration ------------------------------------------------- */

/*
 * INI files, one for the user and one for each prefix:
 *
 *	~/.config/lsw/config		the user's
 *	<prefix>/lsw.conf		one prefix's
 *
 * CLI flag > environment (LSW_SECTION_KEY) > the prefix's file > the user's
 * file > what is built in.  A key that this version does not know is kept when
 * a file is written again, and the keys of a section come out alphabetically.
 */

enum { OK = 0, USAGE_ERROR = 1, NOT_FOUND = 2, ENVIRONMENT = 3 };

struct ini_line {
	char *section;	/* NULL before the first [section] */
	char *key;	/* NULL for a comment or a line that is not a key */
	char *value;
};

struct ini {
	struct ini_line *line;
	size_t count, size;
};

static const struct {
	const char *section, *key, *value;
} config_defaults[] = {
	{ "general", "default_prefix", "default" },
	{ "interop", "append_linux_path", "true" },
	{ "net", "allow_l2", "true" },
	{ "session", "idle_timeout", "600" },
};

static void ini_add(struct ini *ini, const char *section, const char *key, const char *value)
{
	if (ini->count == ini->size) {
		ini->size = ini->size ? ini->size * 2 : 16;
		ini->line = realloc(ini->line, ini->size * sizeof(*ini->line));
		if (!ini->line)
			die("out of memory");
	}
	ini->line[ini->count].section = section ? format("%s", section) : NULL;
	ini->line[ini->count].key = key ? format("%s", key) : NULL;
	ini->line[ini->count].value = value ? format("%s", value) : NULL;
	ini->count++;
}

static char *trim(char *text)
{
	char *end;

	while (*text == ' ' || *text == '\t')
		text++;
	end = text + strlen(text);
	while (end > text && strchr(" \t\r\n", end[-1]))
		*--end = 0;
	return text;
}

static void ini_read(struct ini *ini, const char *path)
{
	FILE *f;
	char *line = NULL, *section = NULL;
	size_t cap = 0;
	ssize_t len;

	if (!path || !(f = fopen(path, "re")))
		return;
	while ((len = getline(&line, &cap, f)) >= 0) {
		char *text = trim(line), *eq, *key, *value;

		if (!*text || *text == '#' || *text == ';') {
			ini_add(ini, section, NULL, text);
			continue;
		}
		if (*text == '[' && text[strlen(text) - 1] == ']') {
			free(section);
			text[strlen(text) - 1] = 0;
			section = format("%s", text + 1);
			continue;
		}
		eq = strchr(text, '=');
		if (!eq) {
			/* not a key: keep it as it is */
			ini_add(ini, section, NULL, text);
			continue;
		}
		*eq = 0;
		key = trim(text);
		value = trim(eq + 1);
		if (*value == '"' && value[strlen(value) - 1] == '"' && strlen(value) > 1) {
			value[strlen(value) - 1] = 0;
			value++;
		}
		ini_add(ini, section, key, value);
	}
	free(line);
	free(section);
	fclose(f);
}

static int same_section(const struct ini_line *line, const char *section)
{
	if (!line->section)
		return !section || !*section;
	return section && !strcmp(line->section, section);
}

static const char *ini_find(const struct ini *ini, const char *section, const char *key)
{
	const char *value = NULL;
	size_t i;

	for (i = 0; i < ini->count; i++)
		if (ini->line[i].key && same_section(&ini->line[i], section) &&
		    !strcmp(ini->line[i].key, key))
			value = ini->line[i].value;
	return value;
}

static void ini_set(struct ini *ini, const char *section, const char *key, const char *value)
{
	size_t i;

	for (i = 0; i < ini->count; i++)
		if (ini->line[i].key && same_section(&ini->line[i], section) &&
		    !strcmp(ini->line[i].key, key)) {
			ini->line[i].value = format("%s", value);
			return;
		}
	ini_add(ini, section, key, value);
}

static int compare_keys(const void *a, const void *b)
{
	const struct ini_line *const *x = a, *const *y = b;

	return strcmp((*x)->key, (*y)->key);
}

static int ini_write(const struct ini *ini, const char *path)
{
	size_t i, j, sections = 0;
	char **order = calloc(ini->count + 1, sizeof(*order));
	FILE *f;

	if (!order)
		die("out of memory");
	for (i = 0; i < ini->count; i++) {
		const char *section = ini->line[i].section ? ini->line[i].section : "";

		for (j = 0; j < sections; j++)
			if (!strcmp(order[j], section))
				break;
		if (j == sections)
			order[sections++] = format("%s", section);
	}
	f = fopen(path, "we");
	if (!f) {
		free(order);
		return -1;
	}
	for (i = 0; i < sections; i++) {
		const struct ini_line **keys;
		size_t keys_count = 0;

		if (*order[i])
			fprintf(f, "[%s]\n", order[i]);
		for (j = 0; j < ini->count; j++)
			if (!ini->line[j].key && ini->line[j].value && same_section(&ini->line[j], order[i]))
				fprintf(f, "%s\n", ini->line[j].value);
		keys = calloc(ini->count + 1, sizeof(*keys));
		if (!keys)
			die("out of memory");
		for (j = 0; j < ini->count; j++)
			if (ini->line[j].key && same_section(&ini->line[j], order[i]))
				keys[keys_count++] = &ini->line[j];
		qsort(keys, keys_count, sizeof(*keys), compare_keys);
		for (j = 0; j < keys_count; j++)
			fprintf(f, "%s = %s\n", keys[j]->key, keys[j]->value);
		free(keys);
		if (*order[i] && i + 1 < sections)
			fputc('\n', f);
	}
	free(order);
	if (fclose(f))
		return -1;
	return 0;
}

static char *user_config_path(void)
{
	const char *dir = getenv("XDG_CONFIG_HOME");

	if (dir && *dir == '/')
		return format("%s/lsw/config", dir);
	if ((dir = getenv("HOME")) && *dir == '/')
		return format("%s/.config/lsw/config", dir);
	return NULL;
}

static char *prefix_config_path(const char *prefix)
{
	return format("%s/lsw.conf", prefix);
}

/* LSW_SECTION_KEY, in capitals, with anything else turned into '_'. */
static char *config_env_name(const char *section, const char *key)
{
	char *name = format("LSW_%s_%s", section, key), *p;

	for (p = name; *p; p++)
		if (*p >= 'a' && *p <= 'z')
			*p = *p - 'a' + 'A';
		else if (!isalnum((unsigned char)*p))
			*p = '_';
	return name;
}

static const char *config_user_value(const char *section, const char *key, const char *fallback)
{
	const char *value = getenv(config_env_name(section, key)), *ret;
	struct ini ini = { 0 };

	if (value && *value)
		return value;
	ini_read(&ini, user_config_path());
	ret = ini_find(&ini, section, key);
	/* the lines stay: the value points into them */
	return ret ? ret : fallback;
}

static const char *config_prefix_value(const char *section, const char *key, const char *fallback)
{
	const char *value = getenv(config_env_name(section, key)), *ret;
	struct ini ini = { 0 };

	if (value && *value)
		return value;
	ini_read(&ini, prefix_config_path(prefix_path()));
	ret = ini_find(&ini, section, key);
	if (ret)
		return ret;
	return config_user_value(section, key, fallback);
}

static int config_bool(const char *value)
{
	return !strcasecmp(value, "1") || !strcasecmp(value, "true") ||
	       !strcasecmp(value, "yes") || !strcasecmp(value, "on");
}

/* "section.key" */
static const char *config_default(const char *section, const char *key)
{
	size_t i;

	for (i = 0; i < sizeof(config_defaults) / sizeof(*config_defaults); i++)
		if (!strcmp(config_defaults[i].section, section) && !strcmp(config_defaults[i].key, key))
			return config_defaults[i].value;
	return NULL;
}

static int split_config_key(const char *text, char **section, char **key)
{
	const char *dot = strchr(text, '.');

	if (!dot || dot == text || !dot[1])
		return 0;
	*section = format("%.*s", (int)(dot - text), text);
	*key = format("%s", dot + 1);
	return 1;
}

static void make_parent(const char *path)
{
	char *copy = format("%s", path), *slash = strrchr(copy, '/');

	if (!slash) {
		free(copy);
		return;
	}
	*slash = 0;
	make_dirs_try(copy);	/* the file that is opened next says if it did not work */
	free(copy);
}

static int config_command(int argc, char **argv)
{
	char *args[8];
	int in_prefix = 0, count = 0, i;

	for (i = 0; i < argc && count < (int)(sizeof(args) / sizeof(*args)); i++)
		if (!strcmp(argv[i], "--prefix"))
			in_prefix = 1;
		else
			args[count++] = argv[i];
	argc = count;
	argv = args;
	if (argc == 1 && !strcmp(argv[0], "list")) {
		struct ini found = { 0 }, out = { 0 };
		size_t i, j;

		ini_read(&found, user_config_path());
		ini_read(&found, prefix_config_path(prefix_path()));
		for (i = 0; i < sizeof(config_defaults) / sizeof(*config_defaults); i++)
			ini_set(&out, config_defaults[i].section, config_defaults[i].key, "");
		for (i = 0; i < found.count; i++)
			if (found.line[i].key)
				ini_set(&out, found.line[i].section, found.line[i].key, "");
		for (i = 0; i < out.count; i++) {
			const char *value;

			for (j = 0; j < i; j++)
				if (same_section(&out.line[j], out.line[i].section) &&
				    !strcmp(out.line[j].key, out.line[i].key))
					break;
			if (j != i)
				continue;
			value = config_prefix_value(out.line[i].section, out.line[i].key,
						    config_default(out.line[i].section, out.line[i].key));
			printf("%s.%s = %s\n", out.line[i].section, out.line[i].key, value ? value : "");
		}
		return OK;
	}
	if (argc == 2 && !strcmp(argv[0], "get")) {
		char *section, *key;
		const char *value;

		if (!split_config_key(argv[1], &section, &key)) {
			fprintf(stderr, "bju: %s is not a key: section.name\n", argv[1]);
			return USAGE_ERROR;
		}
		value = config_prefix_value(section, key, config_default(section, key));
		if (!value) {
			fprintf(stderr, "bju: there is no %s\n", argv[1]);
			return NOT_FOUND;
		}
		printf("%s\n", value);
		return OK;
	}
	if (argc == 3 && !strcmp(argv[0], "set")) {
		struct ini ini = { 0 };
		char *section, *key, *path;

		if (!split_config_key(argv[1], &section, &key)) {
			fprintf(stderr, "bju: %s is not a key: section.name\n", argv[1]);
			return USAGE_ERROR;
		}
		path = in_prefix ? prefix_config_path(prefix_path()) : user_config_path();
		if (!path) {
			fprintf(stderr, "bju: neither XDG_CONFIG_HOME nor HOME is set\n");
			return ENVIRONMENT;
		}
		make_parent(path);
		ini_read(&ini, path);
		ini_set(&ini, section, key, argv[2]);
		if (ini_write(&ini, path)) {
			fprintf(stderr, "bju: cannot write %s: %s\n", path, strerror(errno));
			return ENVIRONMENT;
		}
		return OK;
	}
	fprintf(stderr, "bju: usage: bju config [--prefix] get section.key\n"
			"                  bju config [--prefix] set section.key value\n"
			"                  bju config list\n");
	return USAGE_ERROR;
}

const char *lsw_root(void)
{
	return root;
}

const char *prefix_path(void)
{
	const char *p;
	const char *name;

	if ((p = getenv("LSW_PREFIX")) && *p)
		return p;
	if ((p = getenv("WINEPREFIX")) && *p)
		return p;
	name = config_user_value("general", "default_prefix", "default");
	ensure_layout();
	return prefix_dir(name);
}

/* Put @dir first in the search path @var. */
static void prepend_path(const char *var, const char *dir, const char *fallback)
{
	const char *old = getenv(var);
	char *value;

	if (!old || !*old)
		old = fallback;
	value = old ? format("%s:%s", dir, old) : format("%s", dir);
	setenv(var, value, 1);
	free(value);
}

/*
 * In the C locale, which is what services and cron jobs get, Wine would think
 * that file names can only be ASCII.
 */
static void fix_locale(void)
{
	const char *all = getenv("LC_ALL");

	if (!setlocale(LC_CTYPE, "") || strcmp(nl_langinfo(CODESET), "ANSI_X3.4-1968"))
		return;
	if (!setlocale(LC_CTYPE, "C.UTF-8"))
		return;
	if (all && *all) {
		setenv("LANG", all, 1);
		unsetenv("LC_ALL");
	}
	setenv("LC_CTYPE", "C.UTF-8", 1);
}

/* Which DLLs come from Wine (b) and which from the program (n), as in Proton. */
static void set_overrides(const char *nvidia)
{
	const char *user = getenv("WINEDLLOVERRIDES");
	int mono = !access(format("%s/share/wine/mono", root), F_OK);
	int gecko = !access(format("%s/share/wine/gecko", root), F_OK);

	/* what comes last wins */
	setenv("WINEDLLOVERRIDES",
	       format("%s%s%s%s;%s;%s;%s",
		      mono ? "" : "mscoree=;", gecko ? "" : "mshtml=;", nvidia,
		      /* its client for Linux, if there is one */
		      "beclient,beclient_x64=b,n",
		      /* the installer of .NET 3.5 cannot work */
		      "dotnetfx35.exe,dotnetfx35setup.exe=b",
		      /* crashes the process that hosts the drivers */
		      "winebth.sys=d",
		      user ? user : ""), 1);
}

/*
 * Where Windows programs look for programs: the ones of the prefix first, and
 * then, unless interop.append_linux_path is false, the directories of Linux as
 * the Z: drive, in the order that Linux has them.  WINEPATH is what Wine puts
 * in front of the Windows PATH.
 */
static void setup_winepath(void)
{
	const char *path = getenv("PATH"), *old = getenv("WINEPATH"), *p, *end;
	char **seen = NULL;
	size_t count = 0;
	char *value = format("C:\\windows\\system32;C:\\windows;"
			     "C:\\windows\\system32\\WindowsPowerShell\\v1.0");

	if (old && *old)
		value = format("%s;%s", value, old);
	if (!config_bool(config_prefix_value("interop", "append_linux_path", "true")) || !path) {
		setenv("WINEPATH", value, 1);
		return;
	}
	for (p = path; *p; p = *end ? end + 1 : end) {
		char *dos;
		size_t i;
		int known = 0;

		end = strchr(p, ':');
		if (!end)
			end = p + strlen(p);
		if (end == p)
			continue;	/* an empty part means this directory, which has its own name */
		{
			char *entry = format("%.*s", (int)(end - p), p);

			if (access(entry, F_OK)) {
				free(entry);
				continue;
			}
			dos = try_dos_path(entry);
			free(entry);
		}
		if (!dos)
			continue;
		for (i = 0; i < count; i++)
			if (!strcasecmp(seen[i], dos))
				known = 1;
		if (known) {
			free(dos);
			continue;
		}
		seen = realloc(seen, (count + 1) * sizeof(*seen));
		if (!seen)
			die("out of memory");
		seen[count++] = dos;
		value = format("%s;%s", value, dos);
	}
	free(seen);
	setenv("WINEPATH", value, 1);
}

/*
 * LSWENV names variables of Linux that Windows programs are to see: "name" as
 * it is, and "name/p" as the Z: path that it stands for.  Whatever is not set
 * in Linux is left alone.
 */
static void setup_lswenv(void)
{
	const char *list = getenv("LSWENV"), *p, *end;

	if (!list || !*list)
		return;
	for (p = list; *p; p = *end ? end + 1 : end) {
		char *name, *value, *dos;
		size_t len;
		int mapped;

		end = strchr(p, ',');
		if (!end)
			end = p + strlen(p);
		name = format("%.*s", (int)(end - p), p);
		len = strlen(name);
		mapped = len > 2 && !strcmp(name + len - 2, "/p");
		if (mapped)
			name[len - 2] = 0;
		value = getenv(name);
		if (!value || !*value) {
			free(name);
			continue;
		}
		if (!mapped) {
			setenv(name, value, 1);
			free(name);
			continue;
		}
		dos = try_dos_path(value);
		if (dos)
			setenv(name, dos, 1);
		free(name);
	}
}

static void setup_environment(const char *nvidia)
{
	const char *prefix = prefix_path();
	struct anticheat *ac;
	char *dir;

	make_dirs(prefix);
	set_wine_env(prefix);

	for (ac = anticheats; ac->name; ac++)
		if ((dir = find_anticheat(ac)))
			setenv(ac->variable, dir, 1);

	/* Quiet unless asked otherwise, and no offers to download anything. */
	setenv("WINEDEBUG", "-all", 0);
	setenv("DXVK_LOG_LEVEL", "none", 0);
	setenv("VKD3D_DEBUG", "none", 0);
	setenv("VKD3D_SHADER_DEBUG", "none", 0);
	set_overrides(nvidia);
	setup_winepath();
	setup_lswenv();
	/*
	 * A prefix that does not want its drivers to see the frames of the
	 * adapters says so once, here: wineserver and everything that it starts
	 * inherit it, and ndis.sys and fwpkclnt.sys ask (see net.allow_l2).
	 */
	if (!config_bool(config_prefix_value("net", "allow_l2", "true")))
		setenv("LSW_NET_ALLOW_L2", "0", 1);
	/*
	 * The program starts in the directory of the shell, because Wine takes
	 * the current directory of Linux and makes it the Z: path of it; a
	 * program that names its own files by a relative path finds them there.
	 * If the directory has gone, there is nothing to map and Z:\ is used.
	 */
	if (!try_dos_path("."))
		chdir("/");
	install_unix_exe(prefix);
}

/*
 * Tell the session of the prefix that a program is starting.  The session keeps
 * services and scheduled tasks alive and ends when nothing uses the prefix for a
 * while; it must not hold anything open in the program, so the socket is closed
 * right away.  Anything that goes wrong only means that there is no session.
 */
static void session_client_add(void)
{
	struct lsw_session_msg msg = { .op = LSW_SESSION_CLIENT_ADD };
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	struct timeval timeout = { .tv_sec = 2 };
	char *path;
	int fd;

	if (getenv("LSW_SESSION"))	/* LSW_SESSION=0, or anything else: not wanted */
		return;
	path = lsw_session_socket(prefix_path());
	if (!path || access(path, F_OK) || strlen(path) >= sizeof(addr.sun_path)) {
		free(path);
		return;
	}
	strcpy(addr.sun_path, path);
	free(path);
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	if (!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
	    !connect(fd, (struct sockaddr *)&addr, sizeof(addr)) &&
	    send(fd, &msg, sizeof(msg), MSG_NOSIGNAL) == sizeof(msg) &&
	    recv(fd, &msg, sizeof(msg), 0) == sizeof(msg)) {
		close(fd);
		setenv("LSW_SESSION_ADDED", "1", 1);
		return;
	}
	close(fd);
	fputs("bju: no session, running standalone\n", stderr);
}

void exec_wine(char **args)
{
	char *wine = format("%s/bin/wine", root);
	char **argv;
	int n;

	for (n = 0; args[n]; n++)
		;
	argv = calloc(n + 3, sizeof(*argv));
	if (!argv)
		die("out of memory");
	memcpy(argv + 2, args, n * sizeof(*argv));
	refresh_windows_files();
	setup_environment(setup_nvidia(prefix_path()));
	session_client_add();

	/* What bin/wine does for a program, without loading all of ntdll.so for it. */
	argv[0] = format("%s/lib/wine/x86_64-unix/wine-preloader", root);
	argv[1] = format("%s/lib/wine/x86_64-unix/wine", root);
	if (n && args[0][0] != '-' && !access(argv[1], X_OK)) {
		setenv("WINELOADERNOEXEC", "1", 1);
		execv(argv[0], argv);
		unsetenv("WINELOADERNOEXEC");
	}

	argv[1] = wine;
	execv(wine, argv + 1);
	die("cannot run %s: %s", wine, strerror(errno));
}

void exec_wineserver(const char *option)
{
	setup_environment("");
	execl(format("%s/bin/wineserver", root), "wineserver", option, (char *)NULL);
	die("cannot run wineserver: %s", strerror(errno));
}

struct pe {
	uint16_t machine;
	uint16_t characteristics;
};

/* Returns 0 if @path is not a PE file. */
static int read_pe(const char *path, struct pe *pe)
{
	unsigned char mz[64], nt[24];
	int fd = open(path, O_RDONLY | O_CLOEXEC), ok = 0;
	uint32_t off;

	if (fd < 0)
		die("cannot open %s: %s", path, strerror(errno));
	if (pread(fd, mz, sizeof(mz), 0) == sizeof(mz) && mz[0] == 'M' && mz[1] == 'Z') {
		off = mz[60] | mz[61] << 8 | mz[62] << 16 | (uint32_t)mz[63] << 24;
		if (pread(fd, nt, sizeof(nt), off) == sizeof(nt) && !memcmp(nt, "PE\0", 4)) {
			pe->machine = nt[4] | nt[5] << 8;
			pe->characteristics = nt[22] | nt[23] << 8;
			ok = 1;
		}
	}
	close(fd);
	return ok;
}

/* The Windows name of a file, by way of the Z: drive, or NULL. */
static char *try_dos_path(const char *path)
{
	char real[PATH_MAX], *dos, *p;

	if (!realpath(path, real))
		return NULL;
	dos = format("Z:%s", real);
	for (p = dos; *p; p++)
		if (*p == '/')
			*p = '\\';
	return dos;
}

/* The Windows name of a file, by way of the Z: drive. */
static char *dos_path(const char *path)
{
	char *dos = try_dos_path(path);

	if (!dos)
		die("%s: %s", path, strerror(errno));
	return dos;
}

/*
 * A DLL runs through rundll32 of the same bitness.  The entry point is the
 * first argument, a name or #ordinal.
 */
static void __attribute__((noreturn)) run_dll(const char *path, char **args)
{
	static const char *const rundll[] = {
		"C:\\windows\\system32\\rundll32.exe",
		"C:\\windows\\syswow64\\rundll32.exe",
	};
	struct pe pe;
	char **argv;
	int n;

	if (!read_pe(path, &pe))
		die("%s is not a Windows DLL", path);
	if (pe.machine != MACHINE_I386 && pe.machine != MACHINE_AMD64)
		die("%s is for an unsupported processor", path);
	if (!args[0])
		die("usage: %s entry-point [arguments]", path);

	for (n = 0; args[n]; n++)
		;
	argv = calloc(n + 2, sizeof(*argv));
	if (!argv)
		die("out of memory");
	argv[0] = (char *)rundll[pe.machine == MACHINE_I386];
	argv[1] = format("%s,%s", dos_path(path), args[0]);
	memcpy(argv + 2, args + 1, (n - 1) * sizeof(*argv));
	exec_wine(argv);
}

static int module_param(const char *name, char *buf, size_t size)
{
	int fd = open(format("/sys/module/lsw/parameters/%s", name), O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return 0;
	n = read(fd, buf, size - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = 0;
	buf[strcspn(buf, "\n")] = 0;
	return 1;
}

/* The device node of the module; LSW_DEVICE points the tests at one that is not there. */
static const char *device_path(void)
{
	const char *path = getenv("LSW_DEVICE");

	return path && *path ? path : "/dev/lsw";
}

/* Windows' network drivers need lsw-net to be allowed to make interfaces */
static int net_admin(void)
{
	const char *path = format("%s/bin/bju-net", root);

	return !access(path, X_OK) && (!geteuid() || getxattr(path, "security.capability", NULL, 0) > 0);
}

static int status(void)
{
	struct lsw_version_args args = { 0 };
	struct anticheat *ac;
	struct stat st;
	char buf[PATH_MAX], *dir;
	int fd, ok = 1;

	printf("bju %s\n", LSW_VERSION);
	printf("wine:     %s/bin/wine%s\n", root,
	       access(format("%s/bin/wine", root), X_OK) ? " (missing)" : "");
	printf("d3d:      %s\n", access(format("%s/lib/wine/dxvk", root), F_OK) ?
	       "wined3d (DXVK is not installed)" : "DXVK, vkd3d-proton");
	printf("prefix:   %s%s\n", prefix_path(),
	       stat(format("%s/drive_c", prefix_path()), &st) ? " (will be created)" : "");
	if ((dir = windows_files_summary()))
		printf("windows:  %s\n", dir);
	if ((dir = nvidia_summary()))
		printf("nvidia:   %s\n", dir);
	/* see lsw-net.c */
	printf("network:  drivers can%s add adapters%s\n", net_admin() ? "" : "not",
	       net_admin() ? "" : " (see README.md)");
	for (ac = anticheats; ac->name; ac++) {
		dir = find_anticheat(ac);
		printf("%-9s %s\n", ac == anticheats ? "games:" : "",
		       dir ? format("%s runtime in %s", ac->name, dir) :
		       format("no %s runtime (steam://install/%u)", ac->name, ac->steam_app));
	}
	dir = find_proton();
	printf("%-9s %s\n", "", dir ? format("bridge to Steam of %s", dir) :
	       "no Proton, whose bridge to Steam is needed (steam://install/1493710)");
	fd = open(device_path(), O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		printf("module:   no %s: %s\n", device_path(), strerror(errno));
		printf("          programs run anyway, with ntsync or wineserver instead\n");
		return 1;
	}
	if (ioctl(fd, LSW_IOC_VERSION, &args)) {
		printf("module:   %s does not answer: %s\n", device_path(), strerror(errno));
		return 1;
	}
	printf("module:   abi %u%s%s%s%s%s%s\n", args.abi,
	       args.features & LSW_FEAT_ARENA ? ", shared state" : "",
	       args.features & LSW_FEAT_PORTS ? ", completion ports" : "",
	       args.features & LSW_FEAT_SIGNAL_WAIT ? ", signal-and-wait" : "",
	       args.features & LSW_FEAT_SYSCALL ? ", raw syscalls" : "",
	       args.features & LSW_FEAT_CALLS ? ", server calls" : "",
	       args.features & LSW_FEAT_BIND ? ", bound processes" : "");
	if (args.abi != LSW_ABI_VERSION) {
		printf("          this program expects abi %u\n", LSW_ABI_VERSION);
		ok = 0;
	}
	if (module_param("loader", buf, sizeof(buf)))
		printf("exec:     .exe files are handed to %s%s\n", buf,
		       access(buf, X_OK) ? " (missing)" : "");
	if (module_param("hw", buf, sizeof(buf)))
		printf("hardware: hw=%s%s\n", buf, !strcmp(buf, "off") ?
		       ", drivers have no access" : access("/dev/lsw-hw", R_OK | W_OK) ?
		       ", but not for this user, see /dev/lsw-hw" : ", for drivers");
	close(fd);
	return !ok;
}

/* ---- running programs ---------------------------------------------- */

/* Run a program and return its exit status, or -1. */
static int run_tool(char *const argv[])
{
	pid_t pid;
	int status;

	/* what this program has said comes before what the program is about to say */
	fflush(stdout);
	pid = fork();
	if (pid < 0)
		return -1;
	if (!pid) {
		execvp(argv[0], argv);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* The path of a program in PATH, or NULL.  A test can put a fake usbip there. */
static char *find_in_path(const char *name)
{
	const char *path = getenv("PATH");
	char *copy, *dir, *save, *found = NULL;

	if (!path || !*path)
		path = "/usr/local/bin:/usr/bin:/bin";
	copy = format("%s", path);
	for (dir = strtok_r(copy, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
		char *candidate = format("%s/%s", *dir ? dir : ".", name);
		struct stat st;

		if (!stat(candidate, &st) && S_ISREG(st.st_mode) && !access(candidate, X_OK)) {
			found = candidate;
			break;
		}
		free(candidate);
	}
	free(copy);
	return found;
}

/* Start a program that outlives us: no terminal, no pipes, a session of its own. */
static int spawn_detached(char *const argv[])
{
	pid_t pid = fork();
	int status;

	if (pid < 0)
		return -1;
	if (!pid) {
		int null;

		/* the one in between leaves at once, so that what it starts is nobody's child */
		pid = fork();
		if (pid)
			_exit(pid < 0 ? 127 : 0);
		setsid();
		null = open("/dev/null", O_RDWR);
		if (null >= 0) {
			dup2(null, 0);
			dup2(null, 1);
			dup2(null, 2);
			if (null > 2)
				close(null);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

#define CAPTURE_TIMEOUT 10
#define CAPTURE_OUTPUT_MAX (1 << 22)

/* What the last capture_tool() ran into, and the time limit. */
static int capture_timed_out, capture_too_much, capture_timeout_used, capture_signal;

static int capture_timeout(void)
{
	const char *value = getenv("LSW_TOOL_TIMEOUT");
	char *end;
	long seconds;

	if (!value || !*value || strlen(value) >= 8)
		return CAPTURE_TIMEOUT;
	errno = 0;
	seconds = strtol(value, &end, 10);
	if (errno || *end || seconds < 1 || seconds > 3600)
		return CAPTURE_TIMEOUT;
	return (int)seconds;
}

static long long monotonic_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void capture_append(char **text, size_t *size, const char *chunk, size_t n)
{
	char *grown = realloc(*text, *size + n + 1);

	if (!grown)
		die("out of memory");
	memcpy(grown + *size, chunk, n);
	*size += n;
	grown[*size] = 0;
	*text = grown;
}

enum capture_stop {
	CAPTURE_STOP_NONE,
	CAPTURE_STOP_TIMEOUT,
	CAPTURE_STOP_OUTPUT,
};

/* Read what the pipe holds without waiting, up to @deadline and CAPTURE_OUTPUT_MAX. */
static int capture_drain(int fd, char **text, size_t *size, int *eof, long long deadline)
{
	char chunk[4096];
	ssize_t n;

	for (;;) {
		if (monotonic_ms() >= deadline)
			return CAPTURE_STOP_TIMEOUT;
		if (*eof)
			return CAPTURE_STOP_NONE;
		n = read(fd, chunk, sizeof(chunk));
		if (n > 0) {
			if ((size_t)n > CAPTURE_OUTPUT_MAX - *size)
				return CAPTURE_STOP_OUTPUT;
			capture_append(text, size, chunk, (size_t)n);
		} else if (!n) {
			*eof = 1;
		} else if (errno == EINTR) {
			continue;
		} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
			return CAPTURE_STOP_NONE;
		} else {
			*eof = 1;
		}
	}
}

/*
 * What a program prints, with @status set to its exit status.  Without
 * @merge_stderr its standard error is left alone, so that a warning reaches
 * the user where it belongs; a parsed query must never merge it in, or a
 * package manager that warns on a successful query would have its warning
 * parsed as the answer.
 *
 * A helper that does not finish in time is killed with its process group and
 * reaped, so that a wedged resolver, package manager or firmware tool cannot
 * hold a command for ever.  LSW_TOOL_TIMEOUT lowers the bound for a test.
 */
static char *capture_tool_streams(char *const argv[], int *status, int merge_stderr)
{
	char *text = NULL;
	size_t size = 0;
	int fds[2], child_status = -1, timeout = capture_timeout();
	int exited = 0, eof = 0, timed_out = 0, too_much = 0;
	long long deadline;
	pid_t pid;

	capture_timed_out = 0;
	capture_too_much = 0;
	capture_signal = 0;
	capture_timeout_used = timeout;
	if (status)
		*status = -1;
	if (pipe2(fds, O_CLOEXEC))
		return NULL;
	pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return NULL;
	}
	if (!pid) {
		setpgid(0, 0);
		dup2(fds[1], STDOUT_FILENO);
		if (merge_stderr)
			dup2(fds[1], STDERR_FILENO);
		close(fds[0]);
		if (fds[1] != STDOUT_FILENO)
			close(fds[1]);
		execvp(argv[0], argv);
		_exit(127);
	}
	setpgid(pid, pid);
	close(fds[1]);
	fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
	deadline = monotonic_ms() + (long long)timeout * 1000;
	for (;;) {
		long long now, left;
		int slice, stop;

		stop = capture_drain(fds[0], &text, &size, &eof, deadline);
		if (stop == CAPTURE_STOP_TIMEOUT) {
			timed_out = 1;
			break;
		}
		if (stop == CAPTURE_STOP_OUTPUT) {
			too_much = 1;
			break;
		}
		if (!exited) {
			pid_t done = waitpid(pid, &child_status, WNOHANG);

			if (done == pid) {
				exited = 1;
				/* reap what the pipe holds before the deadline ends the read */
				stop = capture_drain(fds[0], &text, &size, &eof, LLONG_MAX);
				if (stop == CAPTURE_STOP_OUTPUT)
					too_much = 1;
				break;
			}
			if (done == -1 && errno == EINTR)
				continue;
			if (done == -1) {
				child_status = -1;
				exited = 1;
				break;
			}
		}
		now = monotonic_ms();
		left = deadline - now;
		if (left < 0)
			left = 0;
		slice = left > 50 ? 50 : (int)left;
		if (!eof) {
			struct pollfd pfd = { .fd = fds[0], .events = POLLIN };

			poll(&pfd, 1, slice);
		} else {
			struct timespec tick = { slice / 1000, (slice % 1000) * 1000000L };

			nanosleep(&tick, NULL);
		}
	}
	if (timed_out || too_much) {
		if (timed_out)
			capture_timed_out = 1;
		else
			capture_too_much = 1;
		kill(-pid, SIGKILL);
		if (!exited) {
			kill(pid, SIGKILL);
			while (waitpid(pid, &child_status, 0) == -1 && errno == EINTR);
		}
	}
	close(fds[0]);
	if (timed_out || too_much) {
		free(text);
		text = NULL;
		size = 0;
	}
	if (too_much)
		fprintf(stderr, "bju: %s printed too much output (limit %d bytes); killed\n",
		        argv[0], CAPTURE_OUTPUT_MAX);
	if (!timed_out && !too_much && exited && child_status >= 0 &&
	    WIFSIGNALED(child_status))
		capture_signal = WTERMSIG(child_status);
	if (status)
		*status = !timed_out && !too_much && exited && WIFEXITED(child_status)
		          ? WEXITSTATUS(child_status) : -1;
	if (!text)
		text = calloc(1, 1);
	if (!text)
		die("out of memory");
	text[size] = 0;
	return text;
}

/* A parsed query reads only standard output; warnings stay on standard error. */
static char *capture_tool(char *const argv[], int *status)
{
	return capture_tool_streams(argv, status, 0);
}

/*
 * What a program prints on both its standard output and its standard error.
 * Only a report that quotes the tool's own error text as an answer uses this:
 * "net status" shows why resolvectl could not answer, and a parsed query must
 * not, or a warning would become the value.
 */
static char *capture_tool_with_stderr(char *const argv[], int *status)
{
	return capture_tool_streams(argv, status, 1);
}

static int remove_tree(const char *path)
{
	struct stat st;
	DIR *dir;
	struct dirent *entry;
	int ret = 0;

	if (lstat(path, &st))
		return errno == ENOENT ? 0 : -1;
	if (!S_ISDIR(st.st_mode))
		return unlink(path) ? -1 : 0;
	dir = opendir(path);
	if (!dir)
		return -1;
	while ((entry = readdir(dir))) {
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		if (remove_tree(format("%s/%s", path, entry->d_name)))
			ret = -1;
	}
	closedir(dir);
	if (rmdir(path))
		ret = -1;
	return ret;
}

/* WINEPREFIX and what Wine needs, without the overrides: create and import add their own. */
static void set_wine_env(const char *prefix)
{
	char *wine = format("%s/bin/wine", root);
	char *wineserver = format("%s/bin/wineserver", root);
	char *bin = format("%s/bin", root);

	setenv("WINEPREFIX", prefix, 1);
	setenv("WINELOADER", wine, 1);
	setenv("WINESERVER", wineserver, 1);
	prepend_path("PATH", bin, "/usr/local/bin:/usr/bin:/bin");
	free(wine);
	free(wineserver);
	free(bin);
	fix_locale();
}

static int run_wineboot(void)
{
	char *argv[] = { format("%s/bin/wineboot", root), "-u", NULL };

	return run_tool(argv);
}

/* HKCU\Software\Wine\Version, which is where Wine keeps the Windows version of a prefix. */
static int set_windows_version(const char *version)
{
	char *argv[] = {
		format("%s/bin/wine", root), "reg", "add", "HKCU\\Software\\Wine",
		"/v", "Version", "/d", (char *)version, "/f", NULL,
	};

	return run_tool(argv);
}

/* "win10" for 10, and so on. */
static const char *windows_version(const char *number)
{
	if (!strcmp(number, "7"))
		return "win7";
	if (!strcmp(number, "8"))
		return "win8";
	if (!strcmp(number, "10"))
		return "win10";
	if (!strcmp(number, "11"))
		return "win11";
	return NULL;
}

static int copy_file(const char *from, const char *to)
{
	char buffer[16384];
	ssize_t size;
	int in, out;

	in = open(from, O_RDONLY | O_CLOEXEC);
	if (in < 0)
		return -1;
	out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (out < 0) {
		close(in);
		return -1;
	}
	while ((size = read(in, buffer, sizeof(buffer))) > 0)
		if (write(out, buffer, size) != size) {
			close(in);
			close(out);
			return -1;
		}
	close(in);
	close(out);
	return size < 0 ? -1 : 0;
}

/*
 * Every prefix gets unix.exe, which runs a Linux program from a Windows shell:
 * the 64-bit one in system32, and the 32-bit one in syswow64 where the prefix
 * has that.  A prefix without the directory, which wineboot has not made yet,
 * gets it when it is made.
 */
static void install_unix_exe(const char *prefix)
{
	static const struct {
		const char *source, *target;
	} files[] = {
		{ "share/lsw/unix64.exe", "drive_c/windows/system32/unix.exe" },
		{ "share/lsw/unix32.exe", "drive_c/windows/syswow64/unix.exe" },
	};
	size_t i;

	for (i = 0; i < sizeof(files) / sizeof(*files); i++) {
		char *from = format("%s/%s", root, files[i].source);
		char *to = format("%s/%s", prefix, files[i].target);
		char *dir = format("%s", to), *slash = strrchr(dir, '/');
		struct stat st;

		if (slash) {
			*slash = 0;
			if (stat(dir, &st)) {	/* not there: not this kind of prefix */
				free(from);
				free(to);
				free(dir);
				continue;
			}
		}
		if (!access(from, R_OK) && access(to, F_OK))
			copy_file(from, to);
		free(from);
		free(to);
		free(dir);
	}
}

/* ---- the session of a prefix --------------------------------------- */

static int session_ping(const char *prefix, uint64_t *clients)
{
	struct lsw_session_msg msg = { .op = LSW_SESSION_PING };
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	struct timeval timeout = { .tv_sec = 1 };
	char *path = lsw_session_socket(prefix);
	int fd, ok = 0;

	if (!path || strlen(path) >= sizeof(addr.sun_path)) {
		free(path);
		return 0;
	}
	strcpy(addr.sun_path, path);
	free(path);
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return 0;
	if (!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
	    !connect(fd, (struct sockaddr *)&addr, sizeof(addr)) &&
	    send(fd, &msg, sizeof(msg), MSG_NOSIGNAL) == sizeof(msg) &&
	    recv(fd, &msg, sizeof(msg), 0) == sizeof(msg)) {
		if (clients)
			*clients = msg.value;
		ok = 1;
	}
	close(fd);
	return ok;
}

static void session_stop(const char *prefix)
{
	struct lsw_session_msg msg = { .op = LSW_SESSION_STOP };
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	struct timeval timeout = { .tv_sec = 2 };
	char *path = lsw_session_socket(prefix);
	int fd;

	if (!path || strlen(path) >= sizeof(addr.sun_path))
		return;
	strcpy(addr.sun_path, path);
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	if (!connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
		send(fd, &msg, sizeof(msg), MSG_NOSIGNAL);
		recv(fd, &msg, sizeof(msg), 0);
	}
	close(fd);
}

/* The user's manager keeps a socket of its own, and systemctl may say yes without one. */
static int have_systemd(void)
{
	static int known = -1;
	const char *runtime;

	if (known >= 0)
		return known;
	known = 0;
	runtime = getenv("XDG_RUNTIME_DIR");
	if (runtime && *runtime == '/') {
		char *path = format("%s/systemd/private", runtime);
		int status = -1;

		if (!access(path, F_OK)) {
			free(capture_tool((char *[]){ "systemctl", "--user", "show-environment", NULL },
					  &status));
			known = status == 0;
		}
		free(path);
	}
	return known;
}

static const char *default_prefix_name(void)
{
	return config_user_value("general", "default_prefix", "default");
}

/* ---- the commands --------------------------------------------------- */

/* The value of "#arch=" in the registry of a prefix, "win64" for example. */
static char *prefix_arch(const char *prefix)
{
	char *path = format("%s/system.reg", prefix), line[1024];
	char *ret = format("unknown");
	FILE *f = fopen(path, "re");

	if (!f)
		return ret;
	while (fgets(line, sizeof(line), f)) {
		char *at = strstr(line, "#arch=");

		if (at) {
			char *end = at + 6;

			while (*end && !isspace((unsigned char)*end))
				end++;
			*end = 0;
			ret = format("%s", at + 6);
			break;
		}
	}
	fclose(f);
	return ret;
}

/* "win10" from HKCU\Software\Wine\Version of a prefix, or NULL. */
static char *prefix_windows_version(const char *prefix)
{
	char *path = format("%s/user.reg", prefix), line[1024], *ret = NULL;
	int inside = 0;
	FILE *f = fopen(path, "re");

	if (!f)
		return NULL;
	while (fgets(line, sizeof(line), f)) {
		if (line[0] == '[') {
			inside = !strncmp(line, "[Software\\\\Wine]", 16);
			continue;
		}
		if (inside && !strncmp(line, "\"Version\"=\"", 11)) {
			char *end = strchr(line + 11, '"');

			if (end) {
				*end = 0;
				ret = format("%s", line + 11);
			}
			break;
		}
	}
	fclose(f);
	return ret;
}

static int list_command(void)
{
	char *dir;
	struct stat st;
	DIR *d;

	ensure_layout();
	dir = prefixes_home();
	d = opendir(dir);
	struct dirent *entry;
	const char *default_name = default_prefix_name();

	if (!d) {
		fprintf(stderr, "bju: no prefixes yet: %s\n", dir);
		return NOT_FOUND;
	}
	while ((entry = readdir(d))) {
		char *path, *name;
		const char *mark;
		uint64_t clients;

		if (entry->d_name[0] == '.')
			continue;
		path = prefix_dir(entry->d_name);
		if (lstat(path, &st))
			continue;
		name = format("%s%s", entry->d_name, prefix_is_legacy(entry->d_name) ? " (legacy)" : "");
		mark = !strcmp(entry->d_name, default_name) ? "*" : " ";
		printf("%s %-24s %-48s %-7s %s\n", mark, name, path, prefix_arch(path),
		       session_ping(path, &clients) ? "running" : "stopped");
	}
	closedir(d);
	return OK;
}

static int create_command(const char *name, const char *winver)
{
	char *dir;

	if (!valid_prefix_name(name)) {
		fprintf(stderr, "bju: %s is not a name for a prefix\n", name);
		return USAGE_ERROR;
	}
	if (prefix_exists(name)) {
		fprintf(stderr, "bju: %s exists already\n", prefix_dir(name));
		return NOT_FOUND;
	}
	if (winver && !windows_version(winver)) {
		fprintf(stderr, "bju: --winver is 7, 8, 10 or 11\n");
		return USAGE_ERROR;
	}
	ensure_layout();
	dir = prefix_dir(name);
	if (make_dirs_try(dir)) {
		fprintf(stderr, "bju: cannot create %s: %s\n", dir, strerror(errno));
		return ENVIRONMENT;
	}
	set_wine_env(dir);
	if (run_wineboot()) {
		fprintf(stderr, "bju: wineboot -u failed in %s\n", dir);
		return ENVIRONMENT;
	}
	if (winver && set_windows_version(windows_version(winver))) {
		fprintf(stderr, "bju: cannot set the Windows version of %s\n", dir);
		return ENVIRONMENT;
	}
	printf("%s\n", dir);
	return OK;
}

static int remove_command(const char *name, int force)
{
	char *dir;

	if (!valid_prefix_name(name)) {
		fprintf(stderr, "bju: %s is not a name for a prefix\n", name);
		return USAGE_ERROR;
	}
	if (!prefix_exists(name)) {
		fprintf(stderr, "bju: there is no %s\n", name);
		return NOT_FOUND;
	}
	if (!force && !strcmp(name, default_prefix_name())) {
		fprintf(stderr, "bju: %s is the default prefix; --force removes it anyway\n", name);
		return NOT_FOUND;
	}
	dir = prefix_dir(name);
	session_stop(dir);
	if (remove_tree(dir)) {
		fprintf(stderr, "bju: cannot remove %s: %s\n", dir, strerror(errno));
		return ENVIRONMENT;
	}
	return OK;
}

static int export_command(const char *name, const char *file)
{
	char *dir, *tmp = NULL;
	int stream = !strcmp(file, "-");
	char *argv[] = { "tar", "--zstd", "-cf", NULL, "-C", NULL, ".", NULL };

	if (!valid_prefix_name(name) || !prefix_exists(name)) {
		fprintf(stderr, "bju: there is no %s\n", name);
		return NOT_FOUND;
	}
	dir = prefix_dir(name);
	if (!stream)
		tmp = format("%s.tmp", file);
	argv[3] = stream ? "-" : tmp;
	argv[5] = dir;
	/* the links of dosdevices are stored as links, so what they point to is not in it */
	if (run_tool(argv)) {
		fprintf(stderr, "bju: tar failed; is the file writable and zstd there?\n");
		if (tmp) {
			unlink(tmp);
			free(tmp);
		}
		return ENVIRONMENT;
	}
	if (!stream && rename(tmp, file)) {
		fprintf(stderr, "bju: cannot rename %s: %s\n", tmp, strerror(errno));
		unlink(tmp);
		free(tmp);
		return ENVIRONMENT;
	}
	free(tmp);
	return OK;
}

static int import_command(const char *file, const char *name, const char *winver)
{
	char *dir, *devices;
	int stream = !strcmp(file, "-");
	char *argv[] = { "tar", "--zstd", "-xf", stream ? "-" : (char *)file, "-C", NULL, NULL };

	if (!valid_prefix_name(name)) {
		fprintf(stderr, "bju: %s is not a name for a prefix\n", name);
		return USAGE_ERROR;
	}
	if (winver && !windows_version(winver)) {
		fprintf(stderr, "bju: --winver is 7, 8, 10 or 11\n");
		return USAGE_ERROR;
	}
	if (!stream && access(file, R_OK)) {
		fprintf(stderr, "bju: %s: %s\n", file, strerror(errno));
		return NOT_FOUND;
	}
	if (prefix_exists(name)) {
		fprintf(stderr, "bju: %s exists already\n", prefix_dir(name));
		return NOT_FOUND;
	}
	ensure_layout();
	dir = prefix_dir(name);
	if (make_dirs_try(dir)) {
		fprintf(stderr, "bju: cannot create %s: %s\n", dir, strerror(errno));
		return ENVIRONMENT;
	}
	argv[5] = dir;
	if (run_tool(argv)) {
		fprintf(stderr, "bju: cannot unpack %s\n", file);
		remove_tree(dir);
		return ENVIRONMENT;
	}
	/* the drives of this machine, not those of the one that made the file */
	devices = format("%s/dosdevices", dir);
	remove_tree(devices);
	set_wine_env(dir);
	if (run_wineboot()) {
		fprintf(stderr, "bju: wineboot -u failed in %s\n", dir);
		return ENVIRONMENT;
	}
	if (winver && set_windows_version(windows_version(winver))) {
		fprintf(stderr, "bju: cannot set the Windows version of %s\n", dir);
		return ENVIRONMENT;
	}
	return OK;
}

/* ---- the drives of a prefix ----------------------------------------- */

/* The target of dosdevices/@letter, resolved, or NULL. */
static char *drive_target(const char *prefix, char letter)
{
	char *link = format("%s/dosdevices/%c:", prefix, tolower(letter));
	char real[PATH_MAX];

	if (!realpath(link, real)) {
		free(link);
		return NULL;
	}
	free(link);
	return format("%s", real);
}

/* Which drive a Linux path is on: the longest target that it is under, or NULL. */
static char *windows_path(const char *prefix, const char *path, char *letter)
{
	DIR *d = opendir(format("%s/dosdevices", prefix));
	struct dirent *entry;
	char real[PATH_MAX], *best = NULL;
	size_t best_len = 0;

	if (!realpath(path, real))
		return NULL;
	if (d) {
		while ((entry = readdir(d))) {
			char *target;
			size_t len;

			if (!isalpha((unsigned char)entry->d_name[0]) || entry->d_name[1] != ':' ||
			    entry->d_name[2] || tolower(entry->d_name[0]) == 'z')
				continue;
			target = drive_target(prefix, entry->d_name[0]);
			if (!target)
				continue;
			len = strlen(target);
			if (!strncmp(real, target, len) && (real[len] == '/' || !real[len]) &&
			    len > best_len) {
				free(best);
				best = target;
				best_len = len;
				*letter = entry->d_name[0];
			} else {
				free(target);
			}
		}
		closedir(d);
	}
	if (best) {
		char *ret = format("%c:", toupper((unsigned char)*letter)), *p;

		if (real[best_len])
			ret = format("%s%s", ret, real + best_len);
		free(best);
		for (p = ret; *p; p++)
			if (*p == '/')
				*p = '\\';
		return ret;
	}
	return try_dos_path(path);
}

/* The Linux path of a Windows path: a drive of dosdevices, or Z:. */
static char *linux_path(const char *prefix, const char *path)
{
	char real[PATH_MAX], *target, *ret;
	const char *rest;
	size_t i;

	if (!isalpha((unsigned char)path[0]) || path[1] != ':')
		return NULL;
	rest = path + 2;
	while (*rest == '\\')
		rest++;
	target = drive_target(prefix, path[0]);
	if (!target)
		return NULL;
	ret = format("%s%s%s", target, strcmp(target, "/") ? "/" : "", rest);
	free(target);
	for (i = 0; ret[i]; i++)
		if (ret[i] == '\\')
			ret[i] = '/';
	if (!realpath(ret, real))
		return NULL;
	return format("%s", real);
}

static int mounts_command(void)
{
	const char *prefix = prefix_path();
	char *devices = format("%s/dosdevices", prefix), *drive_c = format("%s/drive_c", prefix);
	char **names = NULL;
	size_t count = 0, i, j;
	DIR *d = opendir(devices);
	struct dirent *entry;

	if (d) {
		while ((entry = readdir(d)))
			if (isalpha((unsigned char)entry->d_name[0]) && entry->d_name[1] == ':' &&
			    !entry->d_name[2]) {
				names = realloc(names, (count + 1) * sizeof(*names));
				if (!names)
					die("out of memory");
				names[count++] = format("%s", entry->d_name);
			}
		closedir(d);
	}
	for (i = 0; i < count; i++)
		for (j = i + 1; j < count; j++)
			if (strcasecmp(names[i], names[j]) > 0) {
				char *swap = names[i];

				names[i] = names[j];
				names[j] = swap;
			}
	printf("%-6s %-7s %-9s %-48s %s\n", "drive", "kind", "windows", "linux", "writable");
	for (i = 0; i < count; i++) {
		char *target = drive_target(prefix, names[i][0]);

		if (!target)
			continue;
		printf("%-6s %-7s %-9s %-48s %s\n", names[i], "link",
		       format("%c:\\", toupper((unsigned char)names[i][0])), target,
		       !access(target, W_OK) ? "yes" : "no");
		free(target);
	}
	printf("%-6s %-7s %-9s %-48s %s\n", "c:", "prefix", "C:\\", drive_c,
	       !access(drive_c, W_OK) ? "yes" : "no");
	free(names);
	return OK;
}

static int path_command(int argc, char **argv)
{
	const char *prefix = prefix_path(), *path;
	int to_linux = -1;
	char *ret;

	if (argc == 2 && !strcmp(argv[0], "--windows"))
		to_linux = 0;
	else if (argc == 2 && !strcmp(argv[0], "--linux"))
		to_linux = 1;
	if (to_linux < 0) {
		if (argc != 1) {
			fprintf(stderr, "bju: usage: bju path [--windows|--linux] path\n");
			return USAGE_ERROR;
		}
		/* what it looks like decides */
		to_linux = isalpha((unsigned char)argv[0][0]) && argv[0][1] == ':';
		path = argv[0];
	} else {
		path = argv[1];
	}
	if (to_linux) {
		ret = linux_path(prefix, path);
		if (!ret) {
			fprintf(stderr, "bju: %s is not a Windows path on a drive of %s, or not there\n",
				path, prefix);
			return NOT_FOUND;
		}
	} else {
		char letter = 0;

		ret = windows_path(prefix, path, &letter);
		if (!ret) {
			fprintf(stderr, "bju: %s is not there\n", path);
			return NOT_FOUND;
		}
	}
	printf("%s\n", ret);
	return OK;
}

/* ---- the network of the prefix -------------------------------------- */

/* The lsw* interfaces, with what they have: "  lsw0 mtu 1500 inet 10.0.0.1/24". */
static void net_interfaces(void)
{
	DIR *d = opendir("/sys/class/net");
	struct dirent *entry;
	int found = 0;

	if (d) {
		while ((entry = readdir(d))) {
			char *mtu_path, *out, mtu[32] = "?";
			FILE *f;

			if (strncmp(entry->d_name, PREFIX, strlen(PREFIX)))
				continue;
			mtu_path = format("/sys/class/net/%s/mtu", entry->d_name);
			if ((f = fopen(mtu_path, "re"))) {
				if (fgets(mtu, sizeof(mtu), f))
					mtu[strcspn(mtu, "\n")] = 0;
				fclose(f);
			}
			free(mtu_path);
			printf("  %s mtu %s", entry->d_name, mtu);
			out = capture_tool((char *[]){ "ip", "-o", "addr", "show", "dev",
						       entry->d_name, NULL }, NULL);
			if (capture_timed_out) {
				printf(" (ip did not answer within %d s)", capture_timeout_used);
			} else {
				char *save = NULL, *token = strtok_r(out, " \t\n", &save);

				while (token) {
					if (!strcmp(token, "inet") || !strcmp(token, "inet6")) {
						const char *kind = token;

						token = strtok_r(NULL, " \t\n", &save);
						if (!token)
							break;
						printf(" %s %s", kind, token);
					}
					token = strtok_r(NULL, " \t\n", &save);
				}
			}
			free(out);
			fputc('\n', f);
			found = 1;
		}
		closedir(d);
	}
	if (!found)
		printf("  (none)\n");
}

/* The routes that belong to lsw, and those that lsw-net left. */
static void net_routes(void)
{
	char *out = capture_tool((char *[]){ "ip", "-o", "route", "show", NULL }, NULL);
	char *save = NULL, *line;
	int found = 0;

	if (capture_timed_out) {
		printf("  (ip did not answer within %d s)\n", capture_timeout_used);
		free(out);
		return;
	}
	line = strtok_r(out, "\n", &save);
	while (line) {
		if (strstr(line, "dev lsw") || strstr(line, "proto 76")) {
			/* the name of the interface is not part of what a reader of this needs */
			printf("  %s\n", line);
			found = 1;
		}
		line = strtok_r(NULL, "\n", &save);
	}
	if (!found)
		printf("  (none)\n");
	free(out);
}

/* And the name servers that the resolver uses, and who applies them. */

#define NET_DNS_TEXT	4096

static const char *const resolvconf_candidates[] = {
	"/usr/sbin/resolvconf", "/sbin/resolvconf", "/usr/bin/resolvconf", NULL
};

#define NET_RECORD_MAX	16384
#define NET_FILE_MAX	(1 << 22)

enum net_record_status {
	NET_RECORD_MISSING,
	NET_RECORD_VALID,
	NET_RECORD_INVALID,
};

struct net_record {
	char mechanism[32];
	int applied;
	char servers[NET_DNS_TEXT];
	char search[NET_DNS_TEXT];
	char reason[512];
};

struct net_adapter {
	char name[IF_NAMESIZE];
	struct net_record record;
};

enum net_state_status {
	NET_STATE_NONE,
	NET_STATE_RECORDS,
	NET_STATE_UNCERTAIN,
};

struct net_state_info {
	enum net_state_status status;
	int uncertain;
	int owned;
	int used_count;
	char used[4][32];
	int count;
	char path[PATH_MAX];
	char unsafe_path[PATH_MAX];
	struct net_adapter *adapters;
};

static int net_valid_iface_name(const char *name)
{
	size_t i, len = strlen(name);

	if (!len || len >= IF_NAMESIZE || strncmp(name, PREFIX, strlen(PREFIX)) ||
	    strstr(name, ".."))
		return 0;
	for (i = 0; i < len; i++)
		if (!isalnum((unsigned char)name[i]) && name[i] != '_' && name[i] != '-' &&
		    name[i] != '.')
			return 0;
	return 1;
}

/* The same exact record language that lsw-net writes and checks: every key once, a known
 * mechanism and applied as 0 or 1, and every line ended by a newline. */
static int net_record_parse(const char *text, size_t size, struct net_record *record)
{
	const char *p = text, *end = text + size;
	unsigned seen = 0;

	memset(record, 0, sizeof(*record));
	if (!size || text[size - 1] != '\n')
		return 0;
	while (p < end) {
		const char *nl = memchr(p, '\n', (size_t)(end - p));
		size_t len;

		if (!nl)
			return 0;
		len = (size_t)(nl - p);
		if (!len)
			return 0;
		if (len > 10 && !memcmp(p, "mechanism=", 10)) {
			const char *value = p + 10;
			size_t vlen = len - 10;

			if (seen & 1)
				return 0;
			seen |= 1;
			if (!((vlen == 4 && !memcmp(value, "none", 4)) ||
			      (vlen == 10 && !memcmp(value, "resolvectl", 10)) ||
			      (vlen == 10 && !memcmp(value, "resolvconf", 10)) ||
			      (vlen == 11 && !memcmp(value, "resolv.conf", 11))))
				return 0;
			snprintf(record->mechanism, sizeof(record->mechanism), "%.*s", (int)vlen,
			         value);
		} else if (len >= 8 && !memcmp(p, "applied=", 8)) {
			if (seen & 2)
				return 0;
			seen |= 2;
			if (len != 9 || (p[8] != '0' && p[8] != '1'))
				return 0;
			record->applied = p[8] - '0';
		} else if (len >= 8 && !memcmp(p, "servers=", 8)) {
			size_t vlen = len - 8, max = sizeof(record->servers) - 1;

			if (seen & 4)
				return 0;
			seen |= 4;
			snprintf(record->servers, sizeof(record->servers), "%.*s",
			         (int)(vlen < max ? vlen : max), p + 8);
		} else if (len >= 7 && !memcmp(p, "search=", 7)) {
			size_t vlen = len - 7, max = sizeof(record->search) - 1;

			if (seen & 8)
				return 0;
			seen |= 8;
			snprintf(record->search, sizeof(record->search), "%.*s",
			         (int)(vlen < max ? vlen : max), p + 7);
		} else if (len >= 7 && !memcmp(p, "reason=", 7)) {
			size_t vlen = len - 7, max = sizeof(record->reason) - 1;

			if (seen & 16)
				return 0;
			seen |= 16;
			snprintf(record->reason, sizeof(record->reason), "%.*s",
			         (int)(vlen < max ? vlen : max), p + 7);
		} else {
			return 0;
		}
		p = nl + 1;
	}
	return seen == 31;
}

/* Reads one record without following a symbolic link, blocking on a FIFO or reading an
 * unbounded file, and only from a regular file of @owner that others cannot write. */
static enum net_record_status net_record_read_at(int dirfd, const char *name, uid_t owner,
                                                 struct net_record *record)
{
	char *text = NULL;
	struct stat st;
	size_t done = 0;
	ssize_t got;
	int fd, ret = NET_RECORD_INVALID;

	memset(record, 0, sizeof(*record));
	fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd == -1)
		return errno == ENOENT ? NET_RECORD_MISSING : NET_RECORD_INVALID;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
	    st.st_size > NET_RECORD_MAX || st.st_uid != owner || (st.st_mode & 0022)) {
		close(fd);
		return NET_RECORD_INVALID;
	}
	if (!(text = malloc((size_t)st.st_size + 1))) {
		close(fd);
		return NET_RECORD_INVALID;
	}
	while (done < (size_t)st.st_size) {
		got = read(fd, text + done, (size_t)st.st_size - done);
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		done += (size_t)got;
	}
	close(fd);
	if (done == (size_t)st.st_size && net_record_parse(text, done, record))
		ret = NET_RECORD_VALID;
	free(text);
	return ret;
}

static int net_open_state_dir(const char *path, int *out_fd)
{
	struct stat st;
	int fd;

	if ((fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) == -1)
		return errno == ENOENT ? 0 : -1;
	if (fstat(fd, &st) || st.st_uid != geteuid() || (st.st_mode & 0022)) {
		close(fd);
		return -1;
	}
	*out_fd = fd;
	return 1;
}

/* Where lsw-net records what an adapter wants, if any helper has run, opened without following
 * a symbolic link and only when it is a safe directory of ours.  Returns 1 with an open fd, 0
 * when none exists, and -1 when the path exists but cannot be trusted. */
static int net_state_open(char *path, size_t size, int *out_fd)
{
	const char *value = getenv("LSW_NET_STATE_DIR"), *runtime;
	char candidate[PATH_MAX];
	int ret;

	*out_fd = -1;
	if (value) {
		if (value[0] != '/' || strlen(value) >= size)
			return 0;
		snprintf(path, size, "%s", value);
		return net_open_state_dir(path, out_fd);
	}
	snprintf(candidate, sizeof(candidate), "/run/lsw/%u/net-dns", (unsigned)getuid());
	snprintf(path, size, "%s", candidate);
	if ((ret = net_open_state_dir(candidate, out_fd)))
		return ret;
	runtime = getenv("XDG_RUNTIME_DIR");
	if (runtime && runtime[0] == '/') {
		snprintf(candidate, sizeof(candidate), "%s/lsw/net-dns", runtime);
		snprintf(path, size, "%s", candidate);
		if ((ret = net_open_state_dir(candidate, out_fd)))
			return ret;
	}
	snprintf(candidate, sizeof(candidate), "/tmp/lsw-net-dns-%u", (unsigned)getuid());
	snprintf(path, size, "%s", candidate);
	return net_open_state_dir(candidate, out_fd);
}

static void net_set_unsafe_path(struct net_state_info *info, const char *name)
{
	size_t used = strlen(info->path), len;

	if (used >= sizeof(info->unsafe_path))
		used = sizeof(info->unsafe_path) - 1;
	memcpy(info->unsafe_path, info->path, used);
	if (name && used < sizeof(info->unsafe_path) - 1) {
		info->unsafe_path[used++] = '/';
		len = strlen(name);
		if (len > sizeof(info->unsafe_path) - 1 - used)
			len = sizeof(info->unsafe_path) - 1 - used;
		memcpy(info->unsafe_path + used, name, len);
		used += len;
	}
	info->unsafe_path[used] = 0;
}

static void net_state_scan(struct net_state_info *info)
{
	DIR *dir;
	struct dirent *entry;
	int fd, ret;

	memset(info, 0, sizeof(*info));
	ret = net_state_open(info->path, sizeof(info->path), &fd);
	if (ret == 0) {
		info->status = NET_STATE_NONE;
		return;
	}
	if (ret < 0) {
		info->status = NET_STATE_UNCERTAIN;
		info->uncertain = 1;
		net_set_unsafe_path(info, NULL);
		return;
	}
	if (!(info->adapters = calloc(64, sizeof(*info->adapters)))) {
		close(fd);
		info->status = NET_STATE_UNCERTAIN;
		info->uncertain = 1;
		net_set_unsafe_path(info, NULL);
		return;
	}
	if (!(dir = fdopendir(fd))) {
		close(fd);
		info->status = NET_STATE_UNCERTAIN;
		info->uncertain = 1;
		net_set_unsafe_path(info, NULL);
		return;
	}
	for (;;) {
		struct net_record record;
		const char *name;
		enum net_record_status record_status;

		errno = 0;
		entry = readdir(dir);
		if (!entry) {
			if (errno) {
				info->uncertain = 1;
				net_set_unsafe_path(info, NULL);
			}
			break;
		}
		name = entry->d_name;
		if (strncmp(name, "if-", 3))
			continue;
		if (!net_valid_iface_name(name + 3)) {
			info->uncertain = 1;
			net_set_unsafe_path(info, name);
			continue;
		}
		record_status = net_record_read_at(dirfd(dir), name, geteuid(), &record);
		if (record_status == NET_RECORD_MISSING)
			continue;
		if (record_status == NET_RECORD_INVALID) {
			info->uncertain = 1;
			net_set_unsafe_path(info, name);
			continue;
		}
		info->status = NET_STATE_RECORDS;
		if (record.applied) {
			int i;

			if (!strcmp(record.mechanism, "resolv.conf"))
				info->owned = 1;
			for (i = 0; i < info->used_count; i++)
				if (!strcmp(info->used[i], record.mechanism))
					break;
			if (i == info->used_count && info->used_count < 4)
				snprintf(info->used[info->used_count++], sizeof(info->used[0]),
				         "%s", record.mechanism);
		}
		if (info->count < 64) {
			snprintf(info->adapters[info->count].name,
			         sizeof(info->adapters[info->count].name), "%s", name + 3);
			info->adapters[info->count].record = record;
			info->count++;
		}
	}
	closedir(dir);
	if (info->uncertain && info->status == NET_STATE_NONE)
		info->status = NET_STATE_UNCERTAIN;
}

/* Like lsw-net, but without creating anything. */
static int net_tool_exists(const char *variable, const char *const *candidates, char *out,
                           size_t size)
{
	const char *value = getenv(variable);

	if (value) {
		if (value[0] != '/' || strlen(value) >= size)
			return 0;
		snprintf(out, size, "%s", value);
		return !access(out, X_OK);
	}
	for (; *candidates; candidates++)
		if (!access(*candidates, X_OK)) {
			snprintf(out, size, "%s", *candidates);
			return 1;
		}
	return 0;
}

/* openresolv's program is called resolvconf.  systemd's package offers the same name as a link
 * to its resolvectl, which does not take openresolv's arguments: that is the mechanism of the
 * first line, not a second one, so it must not be named as a fallback that could apply them. */
static int net_is_openresolv(const char *path, const char *resolvectl)
{
	struct stat a, b;
	char *target, *base;
	int openresolv = 1;

	if (resolvectl && !stat(path, &a) && !stat(resolvectl, &b) &&
	    a.st_dev == b.st_dev && a.st_ino == b.st_ino)
		return 0;
	if (!(target = realpath(path, NULL)))
		return 1;
	base = strrchr(target, '/');
	base = base ? base + 1 : target;
	if (!strcmp(base, "resolvectl"))
		openresolv = 0;
	free(target);
	return openresolv;
}

/* The name that net status runs; PATH is used when no override says otherwise. */
static const char *net_resolvectl_command(char *out, size_t size)
{
	const char *value = getenv("LSW_NET_RESOLVECTL");

	if (!value)
		return "resolvectl";
	if (value[0] != '/' || strlen(value) >= size || access(value, X_OK))
		return NULL;
	snprintf(out, size, "%s", value);
	return out;
}

static void net_resolv_conf_path(char *out, size_t size)
{
	const char *value = getenv("LSW_NET_RESOLV_CONF");

	if (value && value[0] == '/' && strlen(value) < size)
		snprintf(out, size, "%s", value);
	else
		snprintf(out, size, "/etc/resolv.conf");
}

static void net_split_path(const char *path, char *dir, size_t dir_size, char *base,
                           size_t base_size)
{
	char copy[PATH_MAX], *slash;

	snprintf(copy, sizeof(copy), "%.*s", (int)sizeof(copy) - 1, path);
	if ((slash = strrchr(copy, '/'))) {
		*slash = 0;
		snprintf(dir, dir_size, "%.*s", (int)dir_size - 1, *copy ? copy : "/");
		snprintf(base, base_size, "%.*s", (int)base_size - 1, slash + 1);
	} else {
		snprintf(dir, dir_size, ".");
		snprintf(base, base_size, "%.*s", (int)base_size - 1, copy);
	}
}

static int net_dir_is_safe(const struct stat *st)
{
	if (st->st_uid != 0 && st->st_uid != geteuid())
		return 0;
	if (st->st_mode & S_IWGRP)
		return 0;
	if ((st->st_mode & S_IWOTH) && (!(st->st_mode & S_ISVTX) || st->st_uid != 0))
		return 0;
	return 1;
}

static int net_file_is_safe(const struct stat *st)
{
	if (st->st_uid != 0 && st->st_uid != geteuid())
		return 0;
	if (st->st_mode & (S_IWGRP | S_IWOTH))
		return 0;
	return 1;
}

/* Whether the resolver file has a line of the marked block of lsw-net.  status only reads it:
 * taking it out takes the privileges of the helper, and "bju net status" is a report.  A FIFO,
 * device, symbolic link, oversized file or file in an unsafe directory is not read: -1 means
 * that whether it has a block cannot be told safely. */
static int net_resolv_conf_block(char *out, size_t size)
{
	char dir[PATH_MAX], base[NAME_MAX + 1], *text = NULL;
	struct stat st, dst;
	size_t done = 0, i = 0;
	ssize_t got;
	int fd, dirfd, ret = 0;

	net_resolv_conf_path(out, size);
	net_split_path(out, dir, sizeof(dir), base, sizeof(base));
	if (!base[0])
		return -1;
	if ((dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) == -1)
		return errno == ENOENT ? 0 : -1;
	if (fstat(dirfd, &dst) || !net_dir_is_safe(&dst)) {
		close(dirfd);
		return -1;
	}
	fd = openat(dirfd, base, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	close(dirfd);
	if (fd == -1)
		return errno == ENOENT ? 0 : -1;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
	    st.st_size > NET_FILE_MAX || !net_file_is_safe(&st)) {
		close(fd);
		return -1;
	}
	if (!(text = malloc((size_t)st.st_size + 1))) {
		close(fd);
		return -1;
	}
	while (done < (size_t)st.st_size) {
		got = read(fd, text + done, (size_t)st.st_size - done);
		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0) {
			close(fd);
			free(text);
			return -1;
		}
		if (got == 0)
			break;
		done += (size_t)got;
	}
	close(fd);
	while (i < done) {
		size_t start = i;

		while (i < done && text[i] != '\n')
			i++;
		if (dns_mark(text + start, i - start) == DNS_BLOCK_BEGIN) {
			ret = 1;
			break;
		}
		if (i < done)
			i++;
	}
	free(text);
	return ret;
}

/* lsw-net can write a marked block only into a safe regular file whose safe directory it may
 * change. */
static int net_resolv_conf_writable(char *out, size_t size)
{
	char dir[PATH_MAX], base[NAME_MAX + 1];
	struct stat st, dst;
	int dirfd, ret;

	net_resolv_conf_path(out, size);
	net_split_path(out, dir, sizeof(dir), base, sizeof(base));
	if (!base[0])
		return 0;
	if ((dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) == -1)
		return 0;
	if (fstat(dirfd, &dst) || !net_dir_is_safe(&dst) ||
	    fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode) ||
	    st.st_size < 0 || st.st_size > NET_FILE_MAX || !net_file_is_safe(&st)) {
		close(dirfd);
		return 0;
	}
	close(dirfd);
	ret = !access(out, R_OK | W_OK) && !access(dir, W_OK);
	return ret;
}

static const char *net_dns_mechanism(const char *name)
{
	if (!strcmp(name, "resolvectl"))
		return "systemd-resolved (resolvectl)";
	if (!strcmp(name, "resolvconf"))
		return "openresolv (resolvconf)";
	if (!strcmp(name, "resolv.conf"))
		return "/etc/resolv.conf (a marked block)";
	return name;
}

/* The same list as one phrase, for the resolver line. */
static void net_dns_used(char *out, size_t size, char used[][32], int count)
{
	int i;

	out[0] = 0;
	for (i = 0; i < count; i++) {
		size_t len = strlen(out);

		if (len && len + 2 < size) {
			out[len++] = ',';
			out[len++] = ' ';
			out[len] = 0;
		}
		if (len < size - 1)
			snprintf(out + len, size - len, "%.*s", (int)(size - len - 1),
			         net_dns_mechanism(used[i]));
	}
}

static int net_adapter_compare(const void *a, const void *b)
{
	return strcmp(((const struct net_adapter *)a)->name,
	              ((const struct net_adapter *)b)->name);
}

/* One line per adapter that a driver has set name servers on, applied or not. */
static void net_dns_adapters(struct net_state_info *info)
{
	int i, found = 0;

	if (!info->count) {
		printf("  (no adapter has set name servers)\n");
		return;
	}
	qsort(info->adapters, info->count, sizeof(*info->adapters), net_adapter_compare);
	for (i = 0; i < info->count; i++) {
		struct net_adapter *entry = &info->adapters[i];
		struct net_record *record = &entry->record;

		printf("  %s: %s", entry->name,
		       record->servers[0] ? record->servers : "(no name servers)");
		if (record->search[0])
			printf(" (search %s)", record->search);
		if (record->applied)
			printf(" via %s%s%s\n", net_dns_mechanism(record->mechanism),
			       record->reason[0] ? "; " : "",
			       record->reason[0] ? record->reason : "");
		else
			printf(" not applied%s%s\n", record->reason[0] ? ": " : "",
			       record->reason);
		found = 1;
	}
	if (!found)
		printf("  (no adapter has set name servers)\n");
}

static void net_dns(void)
{
	char tool[PATH_MAX], command[PATH_MAX], conf[PATH_MAX], used[2 * NET_DNS_TEXT];
	/* the path of the resolvectl that is named, if an override names one, and then the path
	 * of the resolvconf that is looked for: two buffers, because net_is_openresolv() compares
	 * the two files, and one that the other overwrote would be compared with itself */
	const char *resolvectl = net_resolvectl_command(command, sizeof(command));
	struct net_state_info state;
	char *out;
	char *save = NULL, *line;
	int status = -1, found = 0, block = 0;
	int resolvectl_timed_out = 0, resolvectl_timeout = 0, resolvectl_too_much = 0;
	const char *resolver_state;

	net_state_scan(&state);
	block = net_resolv_conf_block(conf, sizeof(conf));
	if (resolvectl) {
		out = capture_tool_with_stderr((char *[]){ (char *)resolvectl, "dns", NULL },
		                               &status);
		resolvectl_timed_out = capture_timed_out;
		resolvectl_timeout = capture_timeout_used;
		resolvectl_too_much = capture_too_much;
	} else {
		out = calloc(1, 1);
	}
	line = strtok_r(out, "\n", &save);
	while (line) {
		char *text = line;

		while (*text == ' ' || *text == '\t')
			text++;
		if (*text) {
			printf("  %s\n", text);
			found = 1;
		}
		line = strtok_r(NULL, "\n", &save);
	}
	if (resolvectl_timed_out)
		printf("  (resolvectl did not answer within %d s)\n", resolvectl_timeout);
	else if (resolvectl_too_much)
		printf("  (resolvectl printed too much output)\n");
	else if (!found)
		printf("  (none)\n");
	resolver_state = resolvectl_timed_out ? "did not answer" :
	                 resolvectl_too_much ? "printed too much output" : "is not running";
	if (status == 0) {
		printf("  resolver: systemd-resolved; name servers that drivers set are applied\n");
	} else {
		net_dns_used(used, sizeof(used), state.used, state.used_count);
		if (used[0]) {
			printf("  resolver in use: %s; systemd-resolved %s\n", used, resolver_state);
		} else if (state.uncertain) {
			printf("  resolver in use: cannot be told: a resolver state record or "
			       "directory is not trusted; systemd-resolved %s\n", resolver_state);
		} else if (net_tool_exists("LSW_NET_RESOLVCONF", resolvconf_candidates, tool,
		                           sizeof(tool)) && net_is_openresolv(tool, resolvectl)) {
			printf("  resolver: openresolv (resolvconf), when it may write; "
			       "systemd-resolved %s\n", resolver_state);
		} else if (net_resolv_conf_writable(conf, sizeof(conf))) {
			printf("  resolver: %s (a marked block); systemd-resolved %s\n",
			       conf, resolver_state);
		} else {
			net_resolv_conf_path(conf, sizeof(conf));
			printf("  resolver: none: systemd-resolved %s, resolvconf is not "
			       "installed, and %s cannot be written\n", resolver_state, conf);
		}
	}
	if (state.uncertain)
		printf("  warning: %s: a resolver state record or directory is unreadable, "
		       "malformed or unsafe; it is not trusted\n",
		       state.unsafe_path[0] ? state.unsafe_path : state.path);
	if (block < 0)
		printf("  warning: %s cannot be read as a safe regular file; whether it holds a "
		       "marked block is unknown\n", conf);
	else if (block > 0 && !state.owned && state.uncertain)
		printf("  warning: %s has a marked block, but whether an adapter owns it cannot "
		       "be told while a resolver state record is not trusted\n", conf);
	else if (block > 0 && !state.owned)
		printf("  warning: %s has a marked block that no adapter owns; it is left from "
		       "an earlier run and takes the place of the name servers above\n", conf);
	net_dns_adapters(&state);
	free(state.adapters);
	free(out);
}

/* And the helpers that the drivers started. */
static void net_helpers(void)
{
	DIR *d = opendir("/proc");
	struct dirent *entry;
	int found = 0;

	if (d) {
		while ((entry = readdir(d))) {
			char *path, cmdline[4096];
			int fd;
			ssize_t size;

			if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
				continue;
			path = format("/proc/%s/cmdline", entry->d_name);
			fd = open(path, O_RDONLY | O_CLOEXEC);
			free(path);
			if (fd < 0)
				continue;
			/* a file of /proc says its size is zero, so ask for a buffer */
			size = read(fd, cmdline, sizeof(cmdline) - 1);
			close(fd);
			if (size > 0) {
				ssize_t i;
				int ours;

				cmdline[size] = 0;
				/* the arguments of the command line are separated by zero */
				for (i = 0; i < size; i++)
					if (!cmdline[i])
						cmdline[i] = ' ';
				ours = strstr(cmdline, "lsw-net") != NULL || strstr(cmdline, "bju-net") != NULL;
				if (ours)
					printf("  %s %s\n", entry->d_name, cmdline);
				found += ours;
			}
		}
		closedir(d);
	}
	if (!found)
		printf("  (none)\n");
}

static int net_command(int argc, char **argv)
{
	if (argc != 1 || strcmp(argv[0], "status")) {
		fprintf(stderr, "bju: usage: bju net status\n");
		return USAGE_ERROR;
	}
	printf("interfaces:\n");
	net_interfaces();
	printf("routes:\n");
	net_routes();
	printf("dns:\n");
	net_dns();
	printf("helpers:\n");
	net_helpers();
	return OK;
}

/* ---- USB devices of another machine --------------------------------- */

/*
 * usbip moves a device of another machine here: the kernel module vhci-hcd is
 * a virtual host controller, and a device on it is a real /dev/bus/usb device,
 * so udev and wineusb.sys see it like any other.  The other machine exports it
 * with usbipd and usbip bind.  There is no server of ours: usbip has no
 * authentication, so the export side belongs on a trusted network or a tunnel.
 */

/* The first controller of vhci-hcd.  LSW_USB_VHCI names another one, or the
 * directory that the tests make. */
static char *vhci_dir(void)
{
	const char *dir = getenv("LSW_USB_VHCI");

	return format("%s", dir && *dir ? dir : "/sys/devices/platform/vhci_hcd.0");
}

/* Say what is missing about the controller, and whether this user may use it. */
static int vhci_ready(const char *file, const char *doing, const char *command)
{
	char *dir = vhci_dir(), *path = file ? format("%s/%s", dir, file) : NULL;
	int ret = OK;

	if (access(dir, F_OK)) {
		fprintf(stderr, "bju: the kernel module vhci-hcd is not loaded; "
			"load it first: sudo modprobe vhci-hcd\n");
		ret = ENVIRONMENT;
	} else if (path && access(path, W_OK)) {
		fprintf(stderr, "bju: %s needs root: sudo %s\n", doing, command);
		ret = ENVIRONMENT;
	}
	free(path);
	free(dir);
	return ret;
}

/* Where usbip-host binds local devices.  LSW_USB_USBIP_HOST names another
 * directory, or the one that the tests make. */
static char *usbip_host_dir(void)
{
	const char *dir = getenv("LSW_USB_USBIP_HOST");

	return format("%s", dir && *dir ? dir : "/sys/bus/usb/drivers/usbip-host");
}

/* Say what is missing about the export side, and whether this user may use it. */
static int usbip_host_ready(const char *file, const char *doing, const char *command)
{
	char *dir = usbip_host_dir(), *path = format("%s/%s", dir, file);
	int ret = OK;

	if (access(dir, F_OK) || access(path, F_OK)) {
		fprintf(stderr, "bju: the kernel module usbip-host is not loaded; "
			"load it first: sudo modprobe usbip-host\n");
		ret = ENVIRONMENT;
	} else if (access(path, W_OK)) {
		fprintf(stderr, "bju: %s needs root: sudo %s\n", doing, command);
		ret = ENVIRONMENT;
	}
	free(path);
	free(dir);
	return ret;
}

static void usb_usage(void)
{
	fprintf(stderr,
		"bju: usage: bju usb list [HOST]\n"
		"           bju usb attach HOST BUSID\n"
		"           bju usb detach PORT\n"
		"           bju usb export BUSID\n"
		"           bju usb unexport BUSID\n"
		"bju: HOST: export the device with usbipd (usbipd-win on Windows):\n"
		"bju:   sudo modprobe usbip-host; sudo usbipd -D; usbip list -l;\n"
		"bju:   sudo bju usb export BUSID binds it (unexport unbinds it).  Here:\n"
		"bju:   sudo modprobe vhci-hcd, then run attach as root.  usbip has no\n"
		"bju:   authentication, so use a trusted network or a tunnel.\n");
}

static int usb_command(int argc, char **argv)
{
	char *usbip;
	int ret;

	if (argc < 1 ||
	    (!strcmp(argv[0], "list") && argc > 2) ||
	    (!strcmp(argv[0], "attach") && argc != 3) ||
	    ((!strcmp(argv[0], "detach") || !strcmp(argv[0], "export") ||
	      !strcmp(argv[0], "unexport")) && argc != 2) ||
	    (strcmp(argv[0], "list") && strcmp(argv[0], "attach") &&
	     strcmp(argv[0], "detach") && strcmp(argv[0], "export") &&
	     strcmp(argv[0], "unexport"))) {
		usb_usage();
		return USAGE_ERROR;
	}
	usbip = find_in_path("usbip");
	if (!usbip) {
		fprintf(stderr, "bju: usbip is not installed; install the usbip package "
			"of your distribution\n");
		return ENVIRONMENT;
	}

	if (!strcmp(argv[0], "list")) {
		if (argc == 2) {
			/* the devices that HOST offers, before attach */
			if (run_tool((char *[]){ usbip, "list", "-r", argv[1], NULL })) {
				fprintf(stderr, "bju: usbip could not list the devices of %s; "
					"is usbipd running there?\n", argv[1]);
				ret = ENVIRONMENT;
			} else {
				ret = OK;
			}
		} else {
			/* what is attached here now, with its ports */
			ret = vhci_ready(NULL, NULL, NULL);
			if (!ret && run_tool((char *[]){ usbip, "port", NULL })) {
				fprintf(stderr, "bju: usbip port failed; is the module "
					"vhci-hcd there?\n");
				ret = ENVIRONMENT;
			}
		}
		free(usbip);
		return ret;
	}

	if (!strcmp(argv[0], "attach")) {
		char *command = format("bju usb attach %s %s", argv[1], argv[2]);

		ret = vhci_ready("attach", "attaching a device", command);
		free(command);
		if (ret) {
			free(usbip);
			return ret;
		}
		if (run_tool((char *[]){ usbip, "attach", "-r", argv[1], "-b", argv[2], NULL })) {
			fprintf(stderr, "bju: usbip attach failed; is %s exported on %s? "
				"see: usbip list -r %s\n", argv[2], argv[1], argv[1]);
			free(usbip);
			return NOT_FOUND;
		}
		printf("attached %s from %s\n", argv[2], argv[1]);
		free(usbip);
		return OK;
	}

	if (!strcmp(argv[0], "export") || !strcmp(argv[0], "unexport")) {
		int exporting = !strcmp(argv[0], "export");
		char *action = exporting ? "bind" : "unbind";
		char *command = format("bju usb %s %s", argv[0], argv[1]);

		ret = usbip_host_ready(action,
				       exporting ? "exporting a device" : "unexporting a device",
				       command);
		free(command);
		if (ret) {
			free(usbip);
			return ret;
		}
		if (run_tool((char *[]){ usbip, action, "-b", argv[1], NULL })) {
			if (exporting)
				fprintf(stderr, "bju: usbip bind failed; is %s a device on this "
					"machine? see: usbip list -l\n", argv[1]);
			else
				fprintf(stderr, "bju: usbip unbind failed; is %s exported here? "
					"see: usbip list -l\n", argv[1]);
			free(usbip);
			return NOT_FOUND;
		}
		printf("%s %s\n", exporting ? "exported" : "unexported", argv[1]);
		free(usbip);
		return OK;
	}

	/* detach */
	{
		char *command = format("bju usb detach %s", argv[1]);

		ret = vhci_ready("detach", "detaching a device", command);
		free(command);
		if (ret) {
			free(usbip);
			return ret;
		}
		if (run_tool((char *[]){ usbip, "detach", "-p", argv[1], NULL })) {
			fprintf(stderr, "bju: usbip detach failed; is port %s attached? "
				"see: bju usb list\n", argv[1]);
			free(usbip);
			return NOT_FOUND;
		}
		printf("detached port %s\n", argv[1]);
		free(usbip);
		return OK;
	}
}

/* ---- updating ------------------------------------------------------- */

/* Where the versions are: what the commands are in is the current one. */
static char *install_prefix(void)
{
	char *prefix = format("%s", root), *slash = strrchr(prefix, '/');

	if (slash && !strcmp(slash, "/current"))
		*slash = 0;
	return prefix;
}

/* The version that $PREFIX/current says is in use, or NULL. */
static char *installed_version(void)
{
	char *prefix = install_prefix(), *link = format("%s/current", prefix);
	char target[PATH_MAX], *name;
	ssize_t size = readlink(link, target, sizeof(target) - 1);

	free(prefix);
	free(link);
	if (size <= 0)
		return NULL;
	target[size] = 0;
	name = strrchr(target, '/');
	return format("%s", name ? name + 1 : target);
}

/* Where LSW is built from: $LSW_SOURCE, or the directory of the build tree. */
static char *source_tree(void)
{
	const char *env = getenv("LSW_SOURCE");
	char *dir = getcwd(NULL, 0), *found = NULL;

	if (env && *env) {
		free(dir);
		return access(format("%s/Makefile", env), R_OK) ? NULL : format("%s", env);
	}
	if (!dir)
		return NULL;
	for (;;) {
		char *makefile = format("%s/Makefile", dir), *versions = format("%s/scripts/versions.sh", dir);
		struct stat st;

		if (!stat(makefile, &st) && !stat(versions, &st))
			found = format("%s", dir);
		free(makefile);
		free(versions);
		if (found)
			break;
		{
			char *slash = strrchr(dir, '/');

			if (!slash || slash == dir)
				break;
			*slash = 0;
		}
	}
	free(dir);
	return found;
}

/* The VERSION of a tree. */
static char *tree_version(const char *dir)
{
	char *path = format("%s/VERSION", dir), line[64];
	char *ret = NULL;
	FILE *f = fopen(path, "re");

	free(path);
	if (!f)
		return NULL;
	if (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (*line)
			ret = format("%s", line);
	}
	fclose(f);
	return ret;
}

static int symlink_to(const char *what, const char *where)
{
	char *tmp = format("%s.tmp-%u", where, (unsigned)getpid());
	int saved;

	/* through a temporary link so that the old one stays if this fails */
	if (symlink(what, tmp)) {
		saved = errno;
		free(tmp);
		errno = saved;
		return -1;
	}
	if (rename(tmp, where)) {
		saved = errno;
		unlink(tmp);
		free(tmp);
		errno = saved;
		return -1;
	}
	free(tmp);
	return 0;
}

/*
 * Everything of that version is in place: say that it is the one in use.
 * Returns 0 on success, -1 if current itself could not be pointed at version
 * (the previous link is left as it was), and 1 if current moved but a command
 * link in /usr/bin could not be updated.  errno describes the failure.
 */
static int point_current(const char *prefix, const char *version)
{
	char *current = format("%s/current", prefix), *bin = format("%s/current/bin", prefix);
	char *default_prefix = format("%s", LSW_ROOT);
	char *slash = strrchr(default_prefix, '/');
	int ret = 0, saved = 0;

	if (symlink_to(version, current)) {
		saved = errno;
		free(default_prefix);
		free(current);
		free(bin);
		errno = saved;
		return -1;
	}
	/* the commands are in /usr/bin only where the installation is the one of
	 * the running launcher; another prefix is a test or a copy */
	if (slash && !strcmp(slash, "/current"))
		*slash = 0;
	if (!strcmp(prefix, default_prefix)) {
		char *bju = format("%s/bju", bin), *bjus = format("%s/bju-session", bin);
		char *lsw = format("%s/lsw", bin), *lsws = format("%s/lsw-session", bin);
		int have_bju = !access(bju, X_OK);

		/* an older version has only lsw: point the new names at it */
		if (symlink_to(have_bju ? bju : lsw, "/usr/bin/bju") ||
		    symlink_to(have_bju ? bjus : lsws, "/usr/bin/bju-session") ||
		    symlink_to(lsw, "/usr/bin/lsw") ||
		    symlink_to(lsws, "/usr/bin/lsw-session")) {
			ret = 1;
			saved = errno;
		}
		free(bju);
		free(bjus);
		free(lsw);
		free(lsws);
	}
	free(default_prefix);
	free(current);
	free(bin);
	if (ret)
		errno = saved;
	return ret;
}

/* Collapse "." and ".." in an absolute path without touching the file system. */
static void canonical_path(const char *path, char *out, size_t size)
{
	const char *p = path;
	size_t len = 0;

	if (size == 0)
		return;
	out[0] = 0;
	while (*p) {
		const char *start;
		size_t clen;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		start = p;
		while (*p && *p != '/')
			p++;
		clen = p - start;
		if (clen == 1 && start[0] == '.')
			continue;
		if (clen == 2 && start[0] == '.' && start[1] == '.') {
			while (len > 0 && out[--len] != '/')
				;
			out[len] = 0;
			continue;
		}
		if (len + 1 + clen >= size)
			break;
		out[len++] = '/';
		memcpy(out + len, start, clen);
		len += clen;
		out[len] = 0;
	}
	if (!len) {
		out[0] = '/';
		out[1] = 0;
	}
}

/* Does @path name @tree (already canonical) or a path inside it? */
static int path_in_tree(const char *path, const char *tree, size_t tree_len)
{
	char resolved[PATH_MAX], canon[PATH_MAX];
	const char *candidate;

	if (realpath(path, resolved))
		candidate = resolved;
	else {
		if (path[0] != '/')
			return 0;
		canonical_path(path, canon, sizeof(canon));
		candidate = canon;
	}
	if (strncmp(candidate, tree, tree_len))
		return 0;
	return candidate[tree_len] == '\0' || candidate[tree_len] == '/';
}

/* Does the dosdevices directory of @prefix link into @tree? */
static int prefix_uses_tree(const char *prefix, const char *tree, size_t tree_len)
{
	char *devices = format("%s/dosdevices", prefix), real_devices[PATH_MAX];
	DIR *d;
	struct dirent *entry;
	int used = 0;

	if (path_in_tree(prefix, tree, tree_len)) {
		free(devices);
		return 1;
	}
	d = opendir(devices);
	if (!d) {
		free(devices);
		return 0;
	}
	if (!realpath(devices, real_devices))
		snprintf(real_devices, sizeof(real_devices), "%s", devices);
	while (!used && (entry = readdir(d))) {
		char *link, *candidate, target[PATH_MAX + 1];
		ssize_t size;

		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		link = format("%s/%s", devices, entry->d_name);
		size = readlink(link, target, sizeof(target) - 1);
		free(link);
		if (size <= 0)
			continue;
		target[size] = 0;
		candidate = target[0] == '/' ? format("%s", target)
		                             : format("%s/%s", real_devices, target);
		if (path_in_tree(candidate, tree, tree_len))
			used = 1;
		free(candidate);
	}
	closedir(d);
	free(devices);
	return used;
}

static int path_before_tree(char c)
{
	return !c || isspace((unsigned char)c) || c == '=' || c == ':' ||
	       c == '\'' || c == '"' || c == '(' || c == '[' || c == '{' ||
	       c == ',' || c == ';';
}

static int path_after_tree(char c)
{
	return !c || c == '/' || isspace((unsigned char)c) || c == ':' ||
	       c == '\'' || c == '"' || c == ')' || c == ']' || c == '}' ||
	       c == ',' || c == ';';
}

/* Does @text mention @tree as a path?  @text may be NUL-separated (cmdline). */
static int text_refers_to_tree(const char *text, size_t size, const char *tree, size_t tree_len)
{
	const char *p = text, *end = text + size;

	while (p < end) {
		const char *hit = memmem(p, (size_t)(end - p), tree, tree_len);
		char before, after;

		if (!hit)
			return 0;
		before = hit > text ? hit[-1] : '\0';
		after = hit + tree_len < end ? hit[tree_len] : '\0';
		if ((hit == text || path_before_tree(before)) &&
		    (hit + tree_len == end || path_after_tree(after)))
			return 1;
		p = hit + 1;
	}
	return 0;
}

/* /proc/pid/maps encodes spaces and other special characters as octal escapes. */
static void decode_proc_escapes(const char *in, char *out, size_t size)
{
	size_t len = 0;

	while (*in && len + 1 < size) {
		if (in[0] == '\\' && strnlen(in, 4) == 4 &&
		    in[1] >= '0' && in[1] <= '7' &&
		    in[2] >= '0' && in[2] <= '7' && in[3] >= '0' && in[3] <= '7') {
			int value = (in[1] - '0') * 64 + (in[2] - '0') * 8 + (in[3] - '0');

			if (value)
				out[len++] = (char)value;
			in += 4;
		} else {
			out[len++] = *in++;
		}
	}
	out[len] = 0;
}

static int process_uses_tree(pid_t pid, const char *tree, size_t tree_len)
{
	char *dir = format("/proc/%ld", (long)pid), *path;
	char exe[PATH_MAX], line[PATH_MAX + 256], decoded[PATH_MAX + 256];
	ssize_t size;
	FILE *f;
	int used = 0;

	path = format("%s/exe", dir);
	size = readlink(path, exe, sizeof(exe) - 1);
	free(path);
	if (size > 0) {
		exe[size] = 0;
		if (path_in_tree(exe, tree, tree_len)) {
			used = 1;
			goto out;
		}
	}
	path = format("%s/cmdline", dir);
	f = fopen(path, "re");
	free(path);
	if (f) {
		size = fread(line, 1, sizeof(line), f);
		fclose(f);
		if (size > 0 && text_refers_to_tree(line, (size_t)size, tree, tree_len)) {
			used = 1;
			goto out;
		}
	}
	path = format("%s/maps", dir);
	f = fopen(path, "re");
	free(path);
	if (f) {
		while (!used && fgets(line, sizeof(line), f)) {
			decode_proc_escapes(line, decoded, sizeof(decoded));
			if (strstr(decoded, tree) &&
			    text_refers_to_tree(decoded, strlen(decoded), tree, tree_len))
				used = 1;
		}
		fclose(f);
	}
out:
	free(dir);
	return used;
}

/* Does any runtime prefix link into @dir, or any process run from it? */
static int version_in_use(const char *dir)
{
	char real_dir[PATH_MAX], canon_dir[PATH_MAX], *data = data_home();
	const char *tree;
	size_t tree_len;
	char *prefixes;
	DIR *d;
	struct dirent *entry;
	int used = 0, i;

	if (realpath(dir, real_dir))
		tree = real_dir;
	else {
		canonical_path(dir, canon_dir, sizeof(canon_dir));
		tree = canon_dir;
	}
	tree_len = strlen(tree);

	prefixes = format("%s/prefixes", data);
	d = opendir(prefixes);
	if (d) {
		while (!used && (entry = readdir(d))) {
			char *prefix;

			if (entry->d_name[0] == '.')
				continue;
			prefix = format("%s/%s", prefixes, entry->d_name);
			if (prefix_uses_tree(prefix, tree, tree_len))
				used = 1;
			free(prefix);
		}
		closedir(d);
	}
	free(prefixes);
	if (!used) {
		char *legacy = format("%s/prefix", data);

		if (prefix_uses_tree(legacy, tree, tree_len))
			used = 1;
		free(legacy);
	}
	if (!used) {
		static const char *const envs[] = { "LSW_PREFIX", "WINEPREFIX", NULL };

		for (i = 0; envs[i] && !used; i++) {
			const char *p = getenv(envs[i]);

			if (p && *p && prefix_uses_tree(p, tree, tree_len))
				used = 1;
		}
	}
	free(data);
	if (!used) {
		d = opendir("/proc");
		if (d) {
			while (!used && (entry = readdir(d))) {
				char *end;
				long pid;

				if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
					continue;
				pid = strtol(entry->d_name, &end, 10);
				if (*end || pid == (long)getpid())
					continue;
				if (process_uses_tree((pid_t)pid, tree, tree_len))
					used = 1;
			}
			closedir(d);
		}
	}
	return used;
}

static void save_env_value(const char *name, char **value)
{
	const char *v = getenv(name);

	*value = v ? format("%s", v) : NULL;
}

static void restore_env_value(const char *name, char *value)
{
	if (value)
		setenv(name, value, 1);
	else
		unsetenv(name);
	free(value);
}

/* One wine-<version> line, as Wine prints for --version. */
static int wine_version_line(const char *text)
{
	const char *p = text, *start;

	if (strncmp(p, "wine-", 5))
		return 0;
	p += 5;
	start = p;
	while (*p && !isspace((unsigned char)*p))
		p++;
	if (p == start)
		return 0;
	while (*p && isspace((unsigned char)*p))
		p++;
	return !*p;
}

static char *smoke_excerpt(const char *text, size_t max)
{
	char buf[256], *p = buf, *end = buf + sizeof(buf) - 5;
	size_t i;

	for (i = 0; text[i] && (size_t)(p - buf) < max && p < end; i++) {
		unsigned char c = (unsigned char)text[i];

		if (c == '\n' || c == '\r' || c == '\t') {
			if ((size_t)(p - buf) + 2 > max)
				break;
			*p++ = '\\';
			*p++ = c == '\n' ? 'n' : c == '\r' ? 'r' : 't';
		} else if (c < 0x20 || c == 0x7f) {
			if ((size_t)(p - buf) + 4 > max || p + 4 > end)
				break;
			snprintf(p, 5, "\\x%02x", c);
			p += 4;
		} else
			*p++ = (char)c;
	}
	if (text[i]) {
		*p++ = '.';
		*p++ = '.';
		*p++ = '.';
	}
	*p = 0;
	return format("%s", buf);
}

static char *smoke_output(char *text)
{
	char *line = trim(text), *end = line, *rest;
	char *first, *said;

	while (*end && *end != '\r' && *end != '\n')
		end++;
	while (end > line && (end[-1] == ' ' || end[-1] == '\t'))
		end--;
	rest = end;
	while (*rest == '\r' || *rest == '\n' || *rest == ' ' || *rest == '\t')
		rest++;
	*end = 0;
	if (!*line)
		return format("printed nothing");
	first = smoke_excerpt(line, 120);
	if (*rest) {
		char *more = smoke_excerpt(rest, 120);

		said = format("printed '%s' and also '%s'", first, more);
		free(more);
	} else {
		said = format("printed '%s'", first);
	}
	free(first);
	return said;
}

/*
 * Check that a version tree can run its Wine before it becomes current:
 * $dir/bin/wine --version has to print one wine-<version> line and exit 0,
 * within the captured-tool deadline.  It runs with a scratch HOME, TMPDIR and
 * WINEPREFIX under @prefix, so no user prefix is touched, and removes the
 * scratch directory afterwards.  Returns NULL on success, or the reason for
 * the failure.
 */
static char *smoke_version(const char *prefix, const char *dir)
{
	static const char *const names[] = {
		"PATH", "HOME", "TMPDIR", "WINEPREFIX", "WINELOADER", "WINESERVER",
		"WINEDEBUG", "WINEDLLOVERRIDES", "WINEARCH", NULL,
	};
	char *saved[9], *wine = format("%s/bin/wine", dir);
	char *wineserver = format("%s/bin/wineserver", dir);
	char *scratch = format("%s/.smoke-%u-XXXXXX", prefix, (unsigned)getpid());
	char *path, *reason = NULL, *out = NULL;
	struct stat st;
	int status = -1, timed_out, too_much, timeout_used, i;

	if (stat(wine, &st) || !S_ISREG(st.st_mode) || access(wine, X_OK)) {
		reason = format("%s/bin/wine is missing or not executable", dir);
		goto out;
	}
	if (!mkdtemp(scratch)) {
		reason = format("cannot make a scratch prefix in %s: %s", prefix, strerror(errno));
		goto out;
	}
	for (i = 0; names[i]; i++)
		save_env_value(names[i], &saved[i]);
	path = format("%s/bin:/usr/local/bin:/usr/bin:/bin", dir);
	setenv("PATH", path, 1);
	free(path);
	setenv("HOME", scratch, 1);
	setenv("TMPDIR", scratch, 1);
	setenv("WINEPREFIX", scratch, 1);
	setenv("WINELOADER", wine, 1);
	setenv("WINESERVER", wineserver, 1);
	setenv("WINEDEBUG", "-all", 1);
	unsetenv("WINEDLLOVERRIDES");
	unsetenv("WINEARCH");
	out = capture_tool((char *[]){ wine, "--version", NULL }, &status);
	timed_out = capture_timed_out;
	too_much = capture_too_much;
	timeout_used = capture_timeout_used;
	for (i = 0; names[i]; i++)
		restore_env_value(names[i], saved[i]);
	if (timed_out)
		reason = format("%s/bin/wine --version did not answer within %d s", dir, timeout_used);
	else if (too_much)
		reason = format("%s/bin/wine --version printed too much output", dir);
	else if (status != 0)
		reason = format("%s/bin/wine --version exited with status %d", dir, status);
	else if (!wine_version_line(out)) {
		char *said = smoke_output(out);

		reason = format("%s/bin/wine --version %s instead of wine-<version>", dir, said);
		free(said);
	}
out:
	free(out);
	if (!access(scratch, F_OK))
		remove_tree(scratch);
	free(wine);
	free(wineserver);
	free(scratch);
	return reason;
}

static int smoke_failed(const char *version, const char *old, char *why)
{
	fprintf(stderr, "bju: %s failed its smoke test: %s; %s is still the one in use\n",
		version, why, old ? old : "nothing");
	free(why);
	return ENVIRONMENT;
}

/*
 * Run wineboot -u in one prefix, bounded by the captured-tool deadline and
 * killed with its process group if it does not finish.  Only its exit status
 * matters: warnings that it prints while exiting 0 are not a failure.
 */
static int refresh_one_prefix(const char *dir)
{
	char *wineboot = format("%s/bin/wineboot", root), *out;
	int status = -1, timed_out, too_much, timeout_used, signaled;

	set_wine_env(dir);
	fflush(stdout);
	out = capture_tool((char *[]){ wineboot, "-u", NULL }, &status);
	timed_out = capture_timed_out;
	too_much = capture_too_much;
	timeout_used = capture_timeout_used;
	signaled = capture_signal;
	if (out && *out) {
		fputs(out, stdout);
		fflush(stdout);
	}
	free(out);
	free(wineboot);
	if (timed_out) {
		fprintf(stderr, "bju: wineboot -u in %s did not finish within %d s\n",
			dir, timeout_used);
		return -1;
	}
	if (too_much) {
		fprintf(stderr, "bju: wineboot -u in %s printed too much output\n", dir);
		return -1;
	}
	if (status == 0)
		return 0;
	if (status >= 0)
		fprintf(stderr, "bju: wineboot -u failed in %s (status %d)\n", dir, status);
	else if (signaled)
		fprintf(stderr, "bju: wineboot -u in %s was killed by signal %d\n", dir,
			signaled);
	else
		fprintf(stderr, "bju: wineboot -u failed in %s\n", dir);
	return -1;
}

/*
 * wineboot -u in every prefix whose session is not running.  Stops at the
 * first failure: prefixes refreshed before it keep what wineboot did.
 */
static int refresh_prefixes(void)
{
	char *prefixes = prefixes_home();
	DIR *d = opendir(prefixes);
	struct dirent *entry;
	int ret = 0;

	free(prefixes);
	if (d) {
		while ((entry = readdir(d))) {
			char *dir, *drive_c;

			if (entry->d_name[0] == '.')
				continue;
			dir = prefix_dir(entry->d_name);
			if (session_ping(dir, NULL)) {
				printf("  %s: a session is running, left alone\n", entry->d_name);
				free(dir);
				continue;
			}
			drive_c = format("%s/drive_c", dir);
			if (access(drive_c, F_OK)) {
				free(drive_c);
				free(dir);
				continue;
			}
			free(drive_c);
			printf("  %s: wineboot -u\n", entry->d_name);
			if (refresh_one_prefix(dir)) {
				free(dir);
				ret = -1;
				break;
			}
			free(dir);
		}
		closedir(d);
	}
	return ret;
}

/* Put current back at old; a failure to refresh /usr/bin is only a warning
 * because the commands there go through current. */
static int restore_current(const char *prefix, const char *old)
{
	if (old) {
		int ret = point_current(prefix, old), saved;

		saved = errno;
		if (ret < 0) {
			fprintf(stderr, "bju: cannot point %s/current back at %s: %s\n",
				prefix, old, strerror(saved));
			return -1;
		}
		if (ret > 0)
			fprintf(stderr, "bju: %s/current is back at %s, but the commands in /usr/bin were not updated: %s\n",
				prefix, old, strerror(saved));
	} else {
		char *current = format("%s/current", prefix);
		int ret = 0;

		if (unlink(current) && errno != ENOENT) {
			fprintf(stderr, "bju: cannot remove %s: %s\n", current, strerror(errno));
			ret = -1;
		}
		free(current);
		return ret;
	}
	return 0;
}

/* Put the previous version tree and current link back after a failure. */
static int rollback_build(const char *prefix, const char *target, const char *old,
                          char **backup, int restore)
{
	int ret = 0;

	if (remove_tree(target)) {
		fprintf(stderr, "bju: cannot remove %s: %s\n", target, strerror(errno));
		ret = -1;
	}
	if (*backup) {
		if (rename(*backup, target)) {
			fprintf(stderr, "bju: cannot put %s back; the previous tree is at %s: %s\n",
				target, *backup, strerror(errno));
			ret = -1;
		} else {
			free(*backup);
			*backup = NULL;
		}
	}
	if (restore && restore_current(prefix, old))
		ret = -1;
	return ret;
}

static int test_unprivileged_update(void)
{
	const char *value = getenv("LSW_TEST_UNPRIVILEGED_UPDATE");

	return value && !strcmp(value, "1");
}

static int update_build(const char *source, const char *version, const char *wanted)
{
	char *prefix = install_prefix(), *staging = format("%s/.staging-%u", prefix, (unsigned)getpid());
	char *built = format("%s/%s", staging, version), *target = format("%s/%s", prefix, version);
	char *old = installed_version(), *scripts, *why, *backup = NULL;
	struct stat st;
	char jobs[16];
	int ret = ENVIRONMENT;

	/* scripts/install-module.sh writes system paths, so a real update needs
	 * root; the hook lets tests exercise fake source trees as a user */
	if (geteuid() && !test_unprivileged_update()) {
		fprintf(stderr, "bju: updating %s needs root\n", prefix);
		free(prefix);
		free(staging);
		free(built);
		free(target);
		free(old);
		return ENVIRONMENT;
	}
	printf("building %s in %s\n", version, staging);
	mkdir(staging, 0755);
	setenv("LSW_ROOT", staging, 1);
	setenv("LSW_TARGET", prefix, 1);
	setenv("LSW_STAGED", "1", 1);
	snprintf(jobs, sizeof(jobs), "-j%d", (int)sysconf(_SC_NPROCESSORS_ONLN));
	scripts = format("%s/scripts", source);
	if (run_tool((char *[]){ "make", "-C", (char *)source, jobs, "all", NULL })) {
		fprintf(stderr, "bju: the build failed; %s is still the one in use\n",
			old ? old : "nothing");
		goto out;
	}
	if (run_tool((char *[]){ format("%s/install-user.sh", scripts), NULL }) ||
	    run_tool((char *[]){ format("%s/install-module.sh", scripts), NULL })) {
		fprintf(stderr, "bju: the install failed; %s is still the one in use\n",
			old ? old : "nothing");
		goto out;
	}
	if (access(built, F_OK)) {
		fprintf(stderr, "bju: %s was not made\n", built);
		goto out;
	}
	if ((why = smoke_version(prefix, built))) {
		ret = smoke_failed(version, old, why);
		goto out;
	}
	/* from here on it is in place, and last comes what says so */
	if (!lstat(target, &st)) {
		backup = format("%s/.previous-%s-%u", prefix, version, (unsigned)getpid());
		if (rename(target, backup)) {
			fprintf(stderr, "bju: cannot move %s aside: %s\n", target,
				strerror(errno));
			free(backup);
			backup = NULL;
			goto out;
		}
	}
	if (rename(built, target)) {
		fprintf(stderr, "bju: cannot move %s into place: %s\n", built, strerror(errno));
		if (backup) {
			if (rename(backup, target))
				fprintf(stderr, "bju: cannot put %s back; the previous tree is at %s: %s\n",
					target, backup, strerror(errno));
			free(backup);
			backup = NULL;
		}
		goto out;
	}
	{
		int pointed = point_current(prefix, version), saved;

		saved = errno;
		if (pointed) {
			if (pointed < 0)
				fprintf(stderr, "bju: cannot point %s/current at %s: %s\n",
					prefix, version, strerror(saved));
			else
				fprintf(stderr, "bju: cannot update /usr/bin after pointing %s/current at %s: %s\n",
					prefix, version, strerror(saved));
			if (rollback_build(prefix, target, old, &backup, pointed > 0))
				fprintf(stderr, "bju: rollback failed\n");
			goto out;
		}
	}
	printf("wineboot in the prefixes:\n");
	if (refresh_prefixes()) {
		if (rollback_build(prefix, target, old, &backup, 1))
			fprintf(stderr, "bju: the prefix refresh failed; rollback failed\n");
		else
			fprintf(stderr, "bju: the prefix refresh failed; %s is still the one in use\n",
				old ? old : "nothing");
		goto out;
	}
	if (backup) {
		remove_tree(backup);
		free(backup);
		backup = NULL;
	}
	printf("%s is in use now\n", version);
	if (old && strcmp(old, version)) {
		char *dir = format("%s/%s", prefix, old);

		if (version_in_use(dir)) {
			printf("%s stays: something still uses it\n", dir);
		} else {
			remove_tree(dir);
			printf("%s is gone\n", dir);
		}
		free(dir);
	}
	ret = OK;
out:
	remove_tree(staging);
	unsetenv("LSW_ROOT");
	unsetenv("LSW_TARGET");
	unsetenv("LSW_STAGED");
	free(prefix);
	free(staging);
	free(built);
	free(target);
	free(scripts);
	free(old);
	free(backup);
	(void)wanted;
	return ret;
}

static int update_command(int check, const char *wanted)
{
	char *source = source_tree(), *pinned = source ? tree_version(source) : NULL;
	char *installed = installed_version(), *prefix = install_prefix();

	if (check) {
		printf("installed: %s\n", installed ? installed : "none");
		printf("pinned:    %s\n", pinned ? pinned : "unknown, there is no source tree");
		free(source);
		free(prefix);
		if (!pinned)
			return ENVIRONMENT;
		return installed && !strcmp(installed, pinned) ? OK : USAGE_ERROR;
	}
	if (wanted) {
		char *dir = format("%s/%s", prefix, wanted), *command = format("%s/bin/lsw", dir);
		int have = !access(command, X_OK);
		char *version = have ? format("%s", wanted) : (pinned ? format("%s", pinned) : NULL);

		free(command);
		if (!have && (!version || strcmp(version, wanted))) {
			fprintf(stderr, "bju: %s is not installed and the source tree is %s\n",
				wanted, version ? version : "not there");
			free(dir);
			free(version);
			free(installed);
			free(pinned);
			free(source);
			free(prefix);
			return NOT_FOUND;
		}
		if (have) {
			char *why = smoke_version(prefix, dir);

			free(dir);
			if (why) {
				int ret = smoke_failed(version, installed, why);

				free(version);
				free(installed);
				free(pinned);
				free(source);
				free(prefix);
				return ret;
			}
			/* switching to one that is there: a rollback, or back again */
			{
				int pointed = point_current(prefix, version), saved;

				saved = errno;
				if (pointed) {
					if (pointed < 0) {
						fprintf(stderr, "bju: cannot point %s/current at %s: %s\n",
							prefix, version, strerror(saved));
					} else {
						fprintf(stderr, "bju: cannot update /usr/bin after pointing %s/current at %s: %s\n",
							prefix, version, strerror(saved));
						if (restore_current(prefix, installed))
							fprintf(stderr, "bju: rolling back to %s failed\n",
								installed ? installed : "nothing");
						else
							fprintf(stderr, "bju: the switch failed; %s is still the one in use\n",
								installed ? installed : "nothing");
					}
					free(version);
					free(installed);
					free(pinned);
					free(source);
					free(prefix);
					return ENVIRONMENT;
				}
			}
			printf("wineboot in the prefixes:\n");
			if (refresh_prefixes()) {
				if (restore_current(prefix, installed))
					fprintf(stderr, "bju: the prefix refresh failed; rollback failed\n");
				else
					fprintf(stderr, "bju: the prefix refresh failed; %s is still the one in use\n",
						installed ? installed : "nothing");
				free(version);
				free(installed);
				free(pinned);
				free(source);
				free(prefix);
				return ENVIRONMENT;
			}
			printf("%s is in use now\n", version);
			free(version);
			free(installed);
			free(pinned);
			free(source);
			free(prefix);
			return OK;
		}
		free(dir);
		free(version);
	}
	if (!source || !pinned) {
		fprintf(stderr, "bju: no source tree to build from; set LSW_SOURCE\n");
		free(installed);
		free(source);
		free(prefix);
		return ENVIRONMENT;
	}
	{
		int ret = update_build(source, pinned, wanted);

		free(installed);
		free(pinned);
		free(source);
		free(prefix);
		return ret;
	}
}

/* ---- installing ----------------------------------------------------- */

/*
 * bju install puts a release on the machine it runs on: the package of the
 * distribution where there is one, through its package manager, and the
 * portable bundle, for one user and without the module, everywhere else.  The
 * artifacts come from the GitHub release of this command's version, checked
 * against its SHA256SUMS, or from a file with --from.
 *
 * The codes above say what happened in general; these say what the machine
 * looks like, so that a script can tell "it is there" from "it is there but
 * without the module", and that from a version newer than the one asked for.
 */
enum {
	INSTALL_ALREADY = 4,	/* this version is installed, and lsw.ko is loaded */
	INSTALL_DOWNGRADE = 5,	/* a newer version is installed, and this would go back */
	INSTALL_HEADERS = 6,	/* installed, but no headers, so lsw.ko was not built */
	INSTALL_SECUREBOOT = 7,	/* installed, but Secure Boot keeps lsw.ko out */
	INSTALL_MODULE = 8,	/* installed, but lsw.ko did not load */
};

enum { ART_NONE, ART_DEB, ART_DEB_NOBLE, ART_PKG, ART_BUNDLE, ART_SOURCE };

static int is_deb_kind(int kind)
{
	return kind == ART_DEB || kind == ART_DEB_NOBLE;
}

struct system {
	char *name;		/* PRETTY_NAME of os-release */
	char *id;		/* ID of os-release, as in debian or ubuntu */
	char *version;		/* VERSION_ID of os-release, as in 12 or 24.04 */
	char *codename;		/* VERSION_CODENAME of os-release, as in bookworm */
	char *id_like;		/* ID_LIKE of os-release */
	char *machine;		/* uname -m; a fake uname can stand in for it */
	char *release;		/* uname -r */
	const char *manager;	/* "pacman", "apt-get", "dnf", "rpm", or NULL */
	char *headers;		/* the build directory of the running kernel */
	char *installed;	/* the version of the baijiu package, or of current */
	int packaged;		/* that version is a package, not a tree of make install */
	int dkms;		/* the baijiu-dkms package is installed */
	int module;		/* the device of the module is there */
	int secureboot;		/* 1 on, 0 off, -1 unknown */
};

struct artifacts {
	char *user;		/* the userspace package, or the portable bundle */
	char *dkms;		/* baijiu-dkms, when there are headers to build it */
};

/*
 * A value of os-release, without the quotes that format allows and with the
 * escapes of a double-quoted value resolved.  The file is not shell code here:
 * only its simple KEY=VALUE lines are read.
 */
static char *os_value(const char *raw)
{
	size_t n = strlen(raw);
	char quote = 0, *out, *p, *q;

	if (n >= 2 && (raw[0] == '"' || raw[0] == '\'')) {
		quote = raw[0];
		if (raw[n - 1] != quote)
			quote = 0;
	}
	if (!quote)
		return format("%s", raw);
	out = calloc(n - 1, 1);
	if (!out)
		die("out of memory");
	for (p = (char *)raw + 1, q = out; p < raw + n - 1; p++) {
		if (quote == '"' && *p == '\\' && p + 1 < raw + n - 1 &&
		    strchr("\"\\$`", p[1]))
			p++;
		*q++ = *p;
	}
	*q = 0;
	return out;
}

/*
 * Which os-release to read: LSW_OS_RELEASE moves it, so a test can ask what
 * bju would do on another machine.  When it is not set, /etc/os-release is the
 * one, with /usr/lib/os-release as the fallback the format names.
 */
static char *os_release_path(void)
{
	const char *env = getenv("LSW_OS_RELEASE");

	if (env && *env)
		return format("%s", env);
	if (!access("/etc/os-release", R_OK))
		return format("%s", "/etc/os-release");
	if (!access("/usr/lib/os-release", R_OK))
		return format("%s", "/usr/lib/os-release");
	return NULL;
}

/* A field of os-release: an empty value is as good as absent. */
static void os_field(char **field, char *value)
{
	free(*field);
	if (*value)
		*field = value;
	else {
		free(value);
		*field = NULL;
	}
}

static void read_os_release(struct system *sys)
{
	char line_buf[256];
	char *path = os_release_path(), *pretty = NULL, *name = NULL;
	FILE *f;

	sys->name = format("%s", "Linux");
	if (!path)
		return;
	f = fopen(path, "re");
	free(path);
	if (!f)
		return;
	while (fgets(line_buf, sizeof(line_buf), f)) {
		char *line = line_buf, *eq, *key, *raw, *value;

		line[strcspn(line, "\r\n")] = 0;
		while (*line == ' ' || *line == '\t')
			line++;
		if (!*line || *line == '#')
			continue;
		eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = 0;
		key = line;
		raw = eq + 1;
		while (*raw == ' ' || *raw == '\t')
			raw++;
		{
			size_t len = strlen(raw);

			while (len && (raw[len - 1] == ' ' || raw[len - 1] == '\t'))
				raw[--len] = 0;
		}
		value = os_value(raw);
		if (!strcmp(key, "PRETTY_NAME")) {
			os_field(&pretty, value);
		} else if (!strcmp(key, "NAME")) {
			os_field(&name, value);
		} else if (!strcmp(key, "ID")) {
			os_field(&sys->id, value);
		} else if (!strcmp(key, "ID_LIKE")) {
			os_field(&sys->id_like, value);
		} else if (!strcmp(key, "VERSION_ID")) {
			os_field(&sys->version, value);
		} else if (!strcmp(key, "VERSION_CODENAME")) {
			os_field(&sys->codename, value);
		} else {
			free(value);
		}
	}
	fclose(f);
	if (pretty) {
		free(name);
		free(sys->name);
		sys->name = pretty;
	} else if (name) {
		free(sys->name);
		sys->name = name;
	}
}

/*
 * The release's Debian packages are built for Debian 12 (bookworm) and Ubuntu
 * 24.04 (noble) and no other distribution: ID and VERSION_ID have to say so,
 * and ID_LIKE never does.  A derivative is neither, and neither is another
 * release of either distribution.  Empty fields are absent (os_field).
 */
static int is_debian12(const struct system *sys)
{
	if (!sys->id || strcasecmp(sys->id, "debian"))
		return 0;
	if (!sys->version || strcmp(sys->version, "12"))
		return 0;
	if (sys->codename && strcasecmp(sys->codename, "bookworm"))
		return 0;
	return 1;
}

static int is_ubuntu_noble(const struct system *sys)
{
	if (!sys->id || strcasecmp(sys->id, "ubuntu"))
		return 0;
	if (sys->version && !strcmp(sys->version, "24.04") &&
	    (!sys->codename || !strcasecmp(sys->codename, "noble")))
		return 1;
	if (!sys->version && sys->codename && !strcasecmp(sys->codename, "noble"))
		return 1;
	return 0;
}

/* The .deb flavour this machine chooses on its own, or ART_NONE. */
static int automatic_deb_kind(const struct system *sys)
{
	if (is_debian12(sys))
		return ART_DEB;
	if (is_ubuntu_noble(sys))
		return ART_DEB_NOBLE;
	return ART_NONE;
}

static char *system_label(const struct system *sys)
{
	const char *name = sys->name ? sys->name : "this machine";

	if (sys->id && sys->version)
		return format("%s (%s %s)", name, sys->id, sys->version);
	if (sys->id)
		return format("%s (%s)", name, sys->id);
	return format("%s", name);
}

/*
 * apt-get is not enough to choose the release's .deb files: they are built in
 * Debian 12 and Ubuntu 24.04, and another distribution's libraries are not
 * those.  Say so before falling back to the portable bundle.
 */
static void distro_deb_refusal(const struct system *sys)
{
	char *label = system_label(sys);

	fprintf(stderr, "bju: %s is not Debian 12 (bookworm) or Ubuntu 24.04 (noble);"
			" the release's .deb files are built for those two only,"
			" so they are not installed here\n", label);
	fprintf(stderr, "  a matching .deb can be installed with bju install --from FILE\n");
	fprintf(stderr, "  falling back to the portable bundle, for this user and"
			" without the kernel module\n");
	free(label);
}

/*
 * uname is a command, not the call, so that a test can put a fake one first
 * on PATH and ask what this machine would do there; the release has to be the
 * kernel's own, so that the headers are looked for in the right place.
 */
static char *machine_name(void)
{
	char *text;
	int status;

	text = capture_tool((char *[]){ "uname", "-m", NULL }, &status);
	if (!text || status != 0) {
		free(text);
		return NULL;
	}
	text[strcspn(text, "\r\n")] = 0;
	return text;
}

static char *kernel_release(void)
{
	struct utsname u;

	if (uname(&u))
		return NULL;
	return format("%s", u.release);
}

static int have_tool(const char *name)
{
	char *path = find_in_path(name);
	int have = path != NULL;

	free(path);
	return have;
}

/* Which package manager this machine has, if any of those that have packages. */
static const char *system_manager(void)
{
	if (have_tool("pacman"))
		return "pacman";
	if (have_tool("apt-get") && have_tool("dpkg-query"))
		return "apt-get";
	if (have_tool("dnf"))
		return "dnf";
	if (have_tool("rpm"))
		return "rpm";
	return NULL;
}

static const char *modules_dir(void)
{
	const char *dir = getenv("LSW_MODULES_DIR");

	return dir && *dir ? dir : "/lib/modules";
}

/* The build directory of the running kernel, which DKMS compiles against. */
static char *headers_for(const char *release)
{
	char *dir;
	struct stat st;

	if (!release)
		return NULL;
	dir = format("%s/%s/build", modules_dir(), release);
	if (!stat(dir, &st) && S_ISDIR(st.st_mode))
		return dir;
	free(dir);
	return NULL;
}

/* The package that would give this machine headers, for the message that says so. */
static char *headers_package(struct system *sys)
{
	if (sys->manager && !strcmp(sys->manager, "pacman") && sys->release) {
		char *path = format("%s/%s/pkgbase", modules_dir(), sys->release), line[128];
		FILE *f = fopen(path, "re");
		char *name = NULL;

		free(path);
		if (f) {
			if (fgets(line, sizeof(line), f)) {
				line[strcspn(line, "\r\n")] = 0;
				if (*line)
					name = format("%s-headers", line);
			}
			fclose(f);
		}
		if (name)
			return name;
	}
	if (sys->manager && !strcmp(sys->manager, "apt-get") && sys->release)
		return format("linux-headers-%s", sys->release);
	return format("the headers of %s", sys->release ? sys->release : "the running kernel");
}

/* mokutil knows; otherwise the EFI variable does, which is four bytes and a value. */
static int secure_boot_state(void)
{
	char *tool = find_in_path("mokutil");

	if (tool) {
		char *text;
		int status, on;

		text = capture_tool((char *[]){ tool, "--sb-state", NULL }, &status);
		free(tool);
		if (text && status == 0) {
			on = strstr(text, "enabled") != NULL;
			free(text);
			return on;
		}
		free(text);
	}
	{
		static const char *const efivar =
			"/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c";
		unsigned char value[5];
		int fd = open(efivar, O_RDONLY | O_CLOEXEC);
		ssize_t n;

		if (fd < 0)
			return -1;
		n = read(fd, value, sizeof(value));
		close(fd);
		if (n != (ssize_t)sizeof(value))
			return -1;
		return value[4] ? 1 : 0;
	}
}

/*
 * The version of an installed package, without the revision that its package
 * manager adds: 0.1.0-1 and 0.1.0 are the version 0.1.0.  Only the standard
 * output is read, and only the part of it that the query promises: pacman -Q
 * prints "name version", so the answer is the first line that begins with the
 * package's name; dpkg-query -f=${Version} prints the version alone, on the
 * first line.
 */
static char *package_version(const char *manager, const char *package)
{
	char *text = NULL, *version = NULL, *dash;
	int status = -1;

	if (!strcmp(manager, "pacman")) {
		size_t n = strlen(package);

		text = capture_tool((char *[]){ "pacman", "-Q", (char *)package, NULL }, &status);
		if (capture_timed_out)
			fprintf(stderr, "bju: pacman did not answer within %d s\n",
			        capture_timeout_used);
		if (text && status == 0) {
			char *line = text;

			while (*line) {
				char *end = strchr(line, '\n'), *value, *after;

				if (!strncmp(line, package, n) &&
				    (line[n] == ' ' || line[n] == '\t')) {
					value = line + n;
					while (*value == ' ' || *value == '\t')
						value++;
					for (after = value; *after &&
					     !isspace((unsigned char)*after);)
						after++;
					if (after > value)
						version = format("%.*s", (int)(after - value),
								 value);
					break;
				}
				if (!end)
					break;
				line = end + 1;
			}
		}
	} else if (!strcmp(manager, "apt-get")) {
		text = capture_tool((char *[]){ "dpkg-query", "-W", "-f=${Version}", (char *)package, NULL },
				    &status);
		if (capture_timed_out)
			fprintf(stderr, "bju: dpkg-query did not answer within %d s\n",
			        capture_timeout_used);
		if (text && status == 0 && *text)
			version = format("%.*s", (int)strcspn(text, "\r\n"), text);
	}
	free(text);
	if (!version)
		return NULL;
	dash = strrchr(version, '-');
	if (dash)
		*dash = 0;
	if (!*version) {
		free(version);
		return NULL;
	}
	return version;
}

static const char *name_of(const char *path)
{
	const char *slash = strrchr(path, '/');

	return slash ? slash + 1 : path;
}

/* Where the portable bundle keeps its versions, and which one is in use. */
static char *bundle_version(void)
{
	const char *p = getenv("XDG_DATA_HOME");
	char *base, *link, target[PATH_MAX];
	ssize_t size;

	if (p && *p == '/')
		base = format("%s/baijiu", p);
	else if ((p = getenv("HOME")) && *p == '/')
		base = format("%s/.local/share/baijiu", p);
	else
		return NULL;
	link = format("%s/current", base);
	size = readlink(link, target, sizeof(target) - 1);
	free(link);
	free(base);
	if (size <= 0)
		return NULL;
	target[size] = 0;
	return format("%s", name_of(target));
}

static void detect_system(struct system *sys)
{
	memset(sys, 0, sizeof(*sys));
	read_os_release(sys);
	sys->machine = machine_name();
	sys->release = kernel_release();
	sys->manager = system_manager();
	sys->headers = headers_for(sys->release);
	sys->module = !access(device_path(), F_OK);
	sys->secureboot = secure_boot_state();
	if (sys->manager && !strcmp(sys->manager, "pacman")) {
		sys->installed = package_version("pacman", "baijiu");
		sys->dkms = package_version("pacman", "baijiu-dkms") != NULL;
	} else if (sys->manager && !strcmp(sys->manager, "apt-get")) {
		sys->installed = package_version("apt-get", "baijiu");
		sys->dkms = package_version("apt-get", "baijiu-dkms") != NULL;
	}
	sys->packaged = sys->installed != NULL;
	/* a tree that make install left is an installation too, but not a package */
	if (!sys->installed)
		sys->installed = installed_version();
}

/* A release is digits and dots, as in 0.1.0, and may be written with its v. */
static int release_version(const char *text)
{
	const char *p = text;
	int digits = 0;

	if (*p == 'v')
		p++;
	if (!isdigit((unsigned char)*p))
		return 0;
	for (; *p; p++) {
		if (*p == '.') {
			if (!digits)
				return 0;
			digits = 0;
		} else if (isdigit((unsigned char)*p)) {
			digits++;
		} else {
			return 0;
		}
	}
	return digits > 0;
}

/* The release this command is, unless it was built from a tree. */
static char *running_release(void)
{
	if (!release_version(LSW_VERSION))
		return NULL;
	return format("%s", LSW_VERSION[0] == 'v' ? LSW_VERSION + 1 : LSW_VERSION);
}

/* Negative when @a is older, positive when it is newer. */
static int version_compare(const char *a, const char *b)
{
	for (;;) {
		char *ea, *eb;
		long na = strtol(a, &ea, 10), nb = strtol(b, &eb, 10);

		if (na != nb)
			return na < nb ? -1 : 1;
		a = ea;
		b = eb;
		if (*a == '.' && *b == '.') {
			a++;
			b++;
			continue;
		}
		if (!*a && !*b)
			return 0;
		if (!*a)
			return -1;
		if (!*b)
			return 1;
		return strcmp(a, b) < 0 ? -1 : 1;
	}
}

/* The version in baijiu_0.1.0_amd64.deb, baijiu-0.1.0-1-x86_64.pkg.tar.zst and the like. */
static char *artifact_version(const char *path)
{
	const char *base = name_of(path), *start, *end;
	char *version;

	if (!strncmp(base, "baijiu-dkms-", 12))
		start = base + 12;
	else if (!strncmp(base, "baijiu-dkms_", 12))
		start = base + 12;
	else if (!strncmp(base, "baijiu-", 7))
		start = base + 7;
	else if (!strncmp(base, "baijiu_", 7))
		start = base + 7;
	else
		return NULL;
	end = start;
	while (isalnum((unsigned char)*end) || *end == '.')
		end++;
	version = format("%.*s", (int)(end - start), start);
	if (!*version || !release_version(version)) {
		free(version);
		return NULL;
	}
	return version;
}

static int artifact_kind(const char *path)
{
	size_t n = strlen(path);

	if (n > 10 && !strcmp(path + n - 10, ".noble.deb"))
		return ART_DEB_NOBLE;
	if (n > 4 && !strcmp(path + n - 4, ".deb"))
		return ART_DEB;
	/* before .tar.zst, which is the end of it too */
	if (n > 12 && !strcmp(path + n - 12, ".pkg.tar.zst"))
		return ART_PKG;
	if (n > 8 && !strcmp(path + n - 8, ".tar.zst"))
		return ART_BUNDLE;
	if (n > 7 && !strcmp(path + n - 7, ".tar.gz"))
		return ART_SOURCE;
	return ART_NONE;
}

static char *cache_dir(const char *version)
{
	const char *p = getenv("XDG_CACHE_HOME");

	if (p && *p == '/')
		return format("%s/lsw/install/v%s", p, version);
	if ((p = getenv("HOME")) && *p == '/')
		return format("%s/.cache/lsw/install/v%s", p, version);
	die("neither XDG_CACHE_HOME nor HOME is set");
}

static char *release_url(const char *version, const char *asset)
{
	return format("https://github.com/Luizian-ouro/Baijiu/releases/download/v%s/%s",
		      version, asset);
}

/*
 * The release names the bookworm .deb files as the package build does and
 * gives the noble ones a .noble marker before the extension, since both
 * builds make packages of the same name and version.
 */
static char *deb_asset(const char *version, int dkms, int noble)
{
	return format(dkms ? "baijiu-dkms_%s_amd64%s.deb" : "baijiu_%s_amd64%s.deb",
		      version, noble ? ".noble" : "");
}

/*
 * The first 64 hexadecimal digits of @text, which is how sha256sum prints its
 * digest; the name of the file follows them, and anything a wrapper printed
 * around them is not the digest.
 */
static int digest_in(const char *text, char out[65])
{
	const char *p = text;

	while (*p) {
		const char *start = p;

		while (isxdigit((unsigned char)*p))
			p++;
		if (p - start == 64) {
			memcpy(out, start, 64);
			out[64] = 0;
			return 0;
		}
		if (p == start)
			p++;
	}
	return -1;
}

static int compute_digest(const char *path, char out[65])
{
	char *text;
	int status;

	text = capture_tool((char *[]){ "sha256sum", "--", (char *)path, NULL }, &status);
	if (capture_timed_out) {
		fprintf(stderr, "bju: sha256sum did not answer within %d s\n",
		        capture_timeout_used);
		free(text);
		return -1;
	}
	if (!text || status != 0 || digest_in(text, out)) {
		fprintf(stderr, "bju: sha256sum cannot read %s; coreutils is needed\n", path);
		free(text);
		return -1;
	}
	free(text);
	return 0;
}

static int verified(const char *path, const char *want)
{
	char got[65];

	if (compute_digest(path, got))
		return -1;
	if (strcasecmp(got, want)) {
		fflush(stdout);
		fprintf(stderr, "bju: %s is not the one the release names:\n"
				"  expected %s\n  got      %s\n", path, want, got);
		return 1;
	}
	printf("check:    %s is the one in SHA256SUMS\n", name_of(path));
	return 0;
}

/* Whether @text begins with the 64 hexadecimal digits of a SHA-256 digest. */
static int is_digest(const char *text)
{
	int i;

	for (i = 0; i < 64; i++)
		if (!isxdigit((unsigned char)text[i]))
			return 0;
	return 1;
}

/*
 * The one file of a SHA256SUMS whose name matches @pattern, with its digest.
 * A release has one of each, so two matches are a release that cannot be
 * trusted to be the one that was asked for.  A .sha256 may hold nothing but
 * the digest of the one file beside it, without a name.
 */
static char *sums_glob(const char *sums, const char *pattern, char digest[65], int *count)
{
	size_t sums_len = strlen(sums);
	int bare = sums_len > 7 && !strcmp(sums + sums_len - 7, ".sha256");
	FILE *f = fopen(sums, "re");
	char *line = NULL, *name = NULL;
	size_t cap = 0;

	*count = 0;
	if (!f)
		return NULL;
	while (getline(&line, &cap, f) > 0) {
		char *file;
		size_t len;

		line[strcspn(line, "\r\n")] = 0;
		len = strlen(line);
		while (len && (line[len - 1] == ' ' || line[len - 1] == '\t'))
			line[--len] = 0;
		if (bare && len == 64 && is_digest(line)) {
			file = NULL;
		} else if (len >= 66 && (line[64] == ' ' || line[64] == '\t')) {
			file = line + 65;
			if (*file == ' ' || *file == '*')
				file++;
			if (fnmatch(pattern, file, FNM_PATHNAME))
				continue;
		} else {
			continue;
		}
		(*count)++;
		if (*count == 1) {
			memcpy(digest, line, 64);
			digest[64] = 0;
			name = format("%s", file ? file : pattern);
		} else {
			free(name);
			name = NULL;
		}
	}
	free(line);
	fclose(f);
	return name;
}

/* Fetch @url to @path, saying so; the file is only kept when it arrived whole. */
static int fetch(const char *url, const char *path)
{
	char *part = format("%s.part", path);
	char *tool = find_in_path("curl");
	int ret = -1;

	printf("get:      %s\n", url);
	fflush(stdout);
	if (tool) {
		ret = run_tool((char *[]){ tool, "-fL", "--retry", "2", "-o", part,
					  (char *)url, NULL });
	} else if ((tool = find_in_path("wget"))) {
		ret = run_tool((char *[]){ tool, "-q", "-O", part, (char *)url, NULL });
	}
	if (!tool) {
		fprintf(stderr, "bju: curl or wget is needed to download a release\n");
		free(part);
		return -1;
	}
	if (ret) {
		fprintf(stderr, "bju: cannot download %s (status %d)\n", url, ret);
		unlink(part);
		free(tool);
		free(part);
		return -1;
	}
	if (rename(part, path)) {
		fprintf(stderr, "bju: cannot keep %s: %s\n", path, strerror(errno));
		unlink(part);
		free(tool);
		free(part);
		return -1;
	}
	free(tool);
	free(part);
	return 0;
}

/* The SHA256SUMS or .sha256 that came with a file, if there is one. */
static char *local_sums(const char *path)
{
	char *dir = format("%s", path), *slash = strrchr(dir, '/'), *sums;
	struct stat st;

	if (slash) {
		if (slash == dir)
			dir[1] = 0;	/* the file is in / */
		else
			*slash = 0;
	} else {
		free(dir);
		dir = format(".");
	}
	sums = format("%s/SHA256SUMS", dir);
	free(dir);
	if (!stat(sums, &st))
		return sums;
	free(sums);
	sums = format("%s.sha256", path);
	if (!stat(sums, &st))
		return sums;
	free(sums);
	return NULL;
}

/* A file that the caller named: check it against what came beside it, if anything did. */
static int verify_local(const char *path)
{
	char *sums = local_sums(path), digest[65];
	char *name;
	int count, ret;

	if (!sums) {
		fprintf(stderr, "bju: unverified: there is no SHA256SUMS or .sha256 beside %s;"
				" nothing checks it\n", path);
		return OK;
	}
	name = sums_glob(sums, name_of(path), digest, &count);
	if (!name) {
		fprintf(stderr, "bju: %s is not in %s\n", name_of(path), sums);
		free(sums);
		return ENVIRONMENT;
	}
	free(name);
	ret = verified(path, digest);
	free(sums);
	return ret ? ENVIRONMENT : OK;
}

/*
 * Download one artifact of the release and hold it to the digest in its
 * SHA256SUMS.  NULL means it is not there: *missing says whether the release
 * lacks it, which is this machine's answer, or whether the download failed.
 */
static char *download_asset(const char *dir, const char *sums, const char *version,
			    const char *pattern, int *missing)
{
	char digest[65], *name, *path;
	int count;

	name = sums_glob(sums, pattern, digest, &count);
	if (!name) {
		*missing = count == 0;
		if (count == 0)
			fprintf(stderr, "bju: the release of %s has no %s\n", version, pattern);
		else
			fprintf(stderr, "bju: the release of %s has %d files that match %s;"
					" it should have one\n", version, count, pattern);
		return NULL;
	}
	path = format("%s/%s", dir, name);
	if (!access(path, F_OK)) {
		char got[65];

		if (!compute_digest(path, got) && !strcasecmp(got, digest)) {
			printf("have:     %s\n", path);
			free(name);
			return path;
		}
		printf("bju: the copy of %s is not the one the release names;"
		       " downloading it again\n", name);
		unlink(path);
	}
	if (fetch(release_url(version, name), path) || verified(path, digest)) {
		unlink(path);
		*missing = 0;
		free(path);
		free(name);
		return NULL;
	}
	free(name);
	return path;
}

static int acquire(const char *version, int kind, const char *from,
		   int need_user, int need_dkms, struct artifacts *art)
{
	char *dir, *sums;
	int missing = 0;
	int noble = kind == ART_DEB_NOBLE;

	if (from) {
		art->user = format("%s", from);
		return verify_local(from);
	}
	dir = cache_dir(version);
	if (make_dirs_try(dir)) {
		fprintf(stderr, "bju: cannot create %s: %s\n", dir, strerror(errno));
		free(dir);
		return ENVIRONMENT;
	}
	sums = format("%s/SHA256SUMS", dir);
	if (access(sums, R_OK) && fetch(release_url(version, "SHA256SUMS"), sums)) {
		free(sums);
		free(dir);
		return ENVIRONMENT;
	}
	switch (kind) {
	case ART_PKG:
		if (need_user)
			art->user = download_asset(dir, sums, version,
						   format("baijiu-%s-*-x86_64.pkg.tar.zst", version),
						   &missing);
		if (!art->user && need_user)
			break;
		if (need_dkms)
			art->dkms = download_asset(dir, sums, version,
						   format("baijiu-dkms-%s-*-x86_64.pkg.tar.zst", version),
						   &missing);
		break;
	case ART_DEB:
	case ART_DEB_NOBLE:
		if (need_user)
			art->user = download_asset(dir, sums, version,
						   deb_asset(version, 0, noble),
						   &missing);
		if (!art->user && need_user)
			break;
		if (need_dkms)
			art->dkms = download_asset(dir, sums, version,
						   deb_asset(version, 1, noble),
						   &missing);
		break;
	case ART_BUNDLE:
		art->user = download_asset(dir, sums, version,
					   format("baijiu-%s-x86_64.tar.zst", version),
					   &missing);
		break;
	}
	free(sums);
	free(dir);
	if ((need_user && !art->user) || (need_dkms && !art->dkms))
		return missing ? NOT_FOUND : ENVIRONMENT;
	return OK;
}

/* A command line as a person would type it, for the line that says what runs as root. */
static char *quote_arg(const char *arg)
{
	size_t i, n = 0;
	char *out, *p;

	for (i = 0; arg[i]; i++)
		if (!isalnum((unsigned char)arg[i]) && !strchr("_./:=+@%,-", arg[i]))
			break;
	if (!arg[0] || !arg[i])
		return format("%s", arg);
	for (i = 0; arg[i]; i++)
		n += arg[i] == '\'' ? 4 : 1;
	out = calloc(n + 3, 1);
	if (!out)
		die("out of memory");
	p = out;
	*p++ = '\'';
	for (i = 0; arg[i]; i++) {
		if (arg[i] == '\'') {
			memcpy(p, "'\\''", 4);
			p += 4;
		} else {
			*p++ = arg[i];
		}
	}
	*p = '\'';
	return out;
}

static char *command_text(char *const argv[])
{
	char *text = format("%s", "");
	int i;

	for (i = 0; argv[i]; i++) {
		char *arg = quote_arg(argv[i]), *next = format("%s%s%s", text,
							       i ? " " : "", arg);

		free(text);
		free(arg);
		text = next;
	}
	return text;
}

/*
 * Run a command that changes the system.  It is printed first, in full, and
 * sudo's own prompt is the confirmation; bju never asks sudo to run something
 * that it has not just shown.  A machine without sudo is told what to run.
 */
static int run_root(char *const argv[])
{
	char *text = command_text(argv), *sudo = NULL;
	int ret;

	if (geteuid())
		sudo = find_in_path("sudo");
	if (geteuid() && !sudo) {
		fprintf(stderr, "bju: %s needs root, and sudo is not installed; as root, run:\n  %s\n",
			argv[0], text);
		free(text);
		return -1;
	}
	printf("root:     %s%s\n", sudo ? "sudo " : "", text);
	fflush(stdout);
	if (sudo) {
		char **args;
		int n = 0;

		while (argv[n])
			n++;
		args = calloc(n + 2, sizeof(*args));
		if (!args)
			die("out of memory");
		args[0] = sudo;
		memcpy(args + 1, argv, (n + 1) * sizeof(*argv));
		ret = run_tool(args);
		free(args);
		free(sudo);
	} else {
		ret = run_tool(argv);
	}
	free(text);
	return ret;
}

static int install_packages(struct system *sys, const struct artifacts *art)
{
	char *argv[5];
	char *text;
	int i = 0, ret;

	if (!strcmp(sys->manager, "pacman")) {
		argv[i++] = "pacman";
		argv[i++] = "-U";
	} else {
		argv[i++] = "apt-get";
		argv[i++] = "install";
	}
	if (art->user)
		argv[i++] = art->user;
	if (art->dkms)
		argv[i++] = art->dkms;
	argv[i] = NULL;
	ret = run_root(argv);
	if (ret) {
		text = command_text(argv);
		fprintf(stderr, "bju: %s failed (status %d); the installation is not finished\n",
			text, ret);
		free(text);
		return ENVIRONMENT;
	}
	return OK;
}

/* The bundle installs itself, for this user, with the script that it carries. */
static int install_bundle(const char *version, const char *bundle)
{
	char *dir = cache_dir(version), *top = format("%s/baijiu-%s", dir, version);
	char *installer = format("%s/install.sh", top);
	int ret;

	if (make_dirs_try(dir)) {
		fprintf(stderr, "bju: cannot create %s: %s\n", dir, strerror(errno));
		free(dir);
		free(top);
		free(installer);
		return ENVIRONMENT;
	}
	/* not when the bundle is the one in the cache, which this would delete */
	if (strncmp(bundle, top, strlen(top)) != 0 ||
	    (bundle[strlen(top)] && bundle[strlen(top)] != '/'))
		remove_tree(top);
	printf("unpack:   %s\n", bundle);
	if (run_tool((char *[]){ "tar", "--zstd", "-xf", (char *)bundle, "-C", dir, NULL })) {
		fprintf(stderr, "bju: cannot unpack %s; tar with zstd is needed\n", bundle);
		free(dir);
		free(top);
		free(installer);
		return ENVIRONMENT;
	}
	if (access(installer, X_OK)) {
		fprintf(stderr, "bju: %s has no install.sh; is it a portable bundle?\n", bundle);
		free(dir);
		free(top);
		free(installer);
		return ENVIRONMENT;
	}
	printf("run:      %s\n", installer);
	ret = run_tool((char *[]){ installer, NULL });
	if (ret) {
		fprintf(stderr, "bju: %s failed (status %d); the bundle is in %s\n",
			installer, ret, top);
		free(dir);
		free(top);
		free(installer);
		return ENVIRONMENT;
	}
	printf("bju: baijiu %s is installed for this user;"
	       " the portable bundle has no kernel module\n", version);
	free(dir);
	free(top);
	free(installer);
	return OK;
}

static void headers_hint(struct system *sys)
{
	char *package = headers_package(sys);

	fprintf(stderr, "  install %s and run bju install again\n", package);
	free(package);
}

static void report_state(struct system *sys, const char *version, const char *installed,
			 int kind, int state)
{
	switch (state) {
	case INSTALL_ALREADY:
		if (kind == ART_BUNDLE)
			printf("bju: baijiu %s is already installed for this user\n", version);
		else
			printf("bju: baijiu %s is already installed, and lsw.ko is loaded\n",
			       version);
		break;
	case INSTALL_DOWNGRADE:
		printf("bju: baijiu %s is installed, which is newer than %s\n", installed, version);
		fprintf(stderr, "  run the command that is installed, or say"
				" bju install --from FILE with an older release\n");
		break;
	case INSTALL_HEADERS:
		printf("bju: baijiu %s is installed, but lsw.ko is not:"
		       " there are no headers for %s\n", version,
		       sys->release ? sys->release : "this kernel");
		headers_hint(sys);
		break;
	case INSTALL_SECUREBOOT:
		printf("bju: baijiu %s is installed, but lsw.ko did not load:"
		       " Secure Boot is on\n", version);
		fprintf(stderr, "  sign lsw.ko for Secure Boot, which DKMS does when MOK keys"
				" are set up, and enrol\n  the key with mokutil, or turn Secure"
				" Boot off; see the README's Requirements\n");
		break;
	case INSTALL_MODULE:
		printf("bju: baijiu %s is installed, but lsw.ko did not load\n", version);
		fprintf(stderr, "  see: bju doctor, and dmesg | tail\n");
		break;
	}
}

/* What --check says before anything is downloaded or changed. */
static void print_plan(struct system *sys, const char *version, int kind, const char *from,
		       int need_user, int need_dkms)
{
	char *dir = cache_dir(version), *user = NULL, *dkms = NULL;

	if (from) {
		user = format("%s", from);
		printf("plan:     %s is here already; nothing is downloaded\n", from);
	} else {
		printf("plan:     download v%s and check it against the release's SHA256SUMS\n",
		       version);
		if (need_user) {
			if (kind == ART_PKG)
				user = format("%s/baijiu-%s-<pkgrel>-x86_64.pkg.tar.zst",
					      dir, version);
			else if (is_deb_kind(kind)) {
				char *asset = deb_asset(version, 0, kind == ART_DEB_NOBLE);

				user = format("%s/%s", dir, asset);
				free(asset);
			} else
				user = format("%s/baijiu-%s-x86_64.tar.zst", dir, version);
		}
		if (need_dkms) {
			if (kind == ART_PKG)
				dkms = format("%s/baijiu-dkms-%s-<pkgrel>-x86_64.pkg.tar.zst",
					      dir, version);
			else {
				char *asset = deb_asset(version, 1, kind == ART_DEB_NOBLE);

				dkms = format("%s/%s", dir, asset);
				free(asset);
			}
		}
	}
	if (kind == ART_BUNDLE) {
		printf("          unpack %s\n", user);
		printf("          run %s/baijiu-%s/install.sh, for this user and without root\n",
		       dir, version);
	} else {
		printf("          %s%s", geteuid() ? "sudo " : "",
		       !strcmp(sys->manager, "pacman") ? "pacman -U" : "apt-get install");
		if (user)
			printf(" %s", user);
		if (dkms)
			printf(" %s", dkms);
		printf("\n");
	}
	free(dir);
	free(user);
	free(dkms);
}

static int install_command(int argc, char **argv)
{
	const char *given = NULL, *from = NULL;
	char resolved[PATH_MAX], *version = NULL, *file_version = NULL, *bundle;
	struct system sys;
	struct artifacts art = {0};
	int check = 0, kind, state, need_user, need_dkms, i, ret;

	for (i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--check")) {
			check = 1;
		} else if (!strcmp(argv[i], "--version") && i + 1 < argc) {
			given = argv[++i];
		} else if (!strcmp(argv[i], "--from") && i + 1 < argc) {
			from = argv[++i];
		} else {
			fprintf(stderr, "bju: usage: bju install [--check] [--version V] [--from FILE]\n");
			return USAGE_ERROR;
		}
	}
	if (given && !release_version(given)) {
		fprintf(stderr, "bju: %s is not a version, as in 0.1.0 or v0.1.0\n", given);
		return USAGE_ERROR;
	}
	if (from) {
		if (!realpath(from, resolved)) {
			fprintf(stderr, "bju: there is no %s: %s\n", from, strerror(errno));
			return NOT_FOUND;
		}
		from = resolved;
		file_version = artifact_version(from);
	}
	if (given)
		version = format("%s", given[0] == 'v' ? given + 1 : given);
	else if (file_version)
		version = format("%s", file_version);
	else if (!from)
		version = running_release();
	if (given && file_version && strcmp(version, file_version)) {
		fprintf(stderr, "bju: %s is version %s, but --version says %s\n",
			from, file_version, version);
		return USAGE_ERROR;
	}

	detect_system(&sys);
	bundle = bundle_version();

	/* The file decides what can be installed with it; without one, the manager does. */
	if (from)
		kind = artifact_kind(from);
	else if (sys.manager && !strcmp(sys.manager, "pacman"))
		kind = ART_PKG;
	else if (sys.manager && !strcmp(sys.manager, "apt-get")) {
		kind = automatic_deb_kind(&sys);
		if (kind == ART_NONE)
			kind = ART_BUNDLE;
	} else {
		kind = ART_BUNDLE;
	}

	printf("install:  %s\n", version ? format("baijiu %s", version) :
	       from ? "the file you gave" : "not a release");
	printf("system:   %s (%s), %s", sys.name,
	       sys.manager ? sys.manager : "no package manager",
	       sys.machine ? sys.machine : "unknown machine");
	if (sys.id) {
		printf(", %s", sys.id);
		if (sys.version)
			printf(" %s", sys.version);
		if (sys.codename)
			printf(" (%s)", sys.codename);
	}
	printf("\n");
	printf("kernel:   %s, %s\n", sys.release ? sys.release : "unknown",
	       sys.headers ? "headers present" : "no headers");
	printf("secure boot: %s\n", sys.secureboot == 1 ? "on" :
	       sys.secureboot == 0 ? "off" : "unknown");
	if (kind == ART_BUNDLE) {
		printf("installed: %s\n", bundle ?
		       format("%s (the portable bundle)", bundle) : "nothing");
	} else if (sys.installed) {
		printf("installed: %s (%s)\n", sys.installed,
		       sys.dkms ? "baijiu, baijiu-dkms" : "baijiu");
	} else {
		printf("installed: %s\n", bundle ?
		       format("%s (the portable bundle)", bundle) : "nothing");
	}

	if (!sys.machine || strcmp(sys.machine, "x86_64")) {
		fprintf(stderr, "bju: the releases are for x86_64, and this machine is %s\n",
			sys.machine ? sys.machine : "not saying");
		return NOT_FOUND;
	}
	if (kind == ART_NONE) {
		fprintf(stderr, "bju: %s is not a .deb, a .pkg.tar.zst or a portable .tar.zst\n",
			from);
		return NOT_FOUND;
	}
	if (kind == ART_SOURCE) {
		fprintf(stderr, "bju: %s is the source tarball; bju update builds a source tree\n",
			from);
		return NOT_FOUND;
	}
	if (is_deb_kind(kind) && (!sys.manager || strcmp(sys.manager, "apt-get"))) {
		fprintf(stderr, "bju: %s is a Debian package, and this machine installs packages"
				" with %s\n", from, sys.manager ? sys.manager : "none of ours");
		return NOT_FOUND;
	}
	if (kind == ART_PKG && (!sys.manager || strcmp(sys.manager, "pacman"))) {
		fprintf(stderr, "bju: %s is an Arch package, and this machine installs packages"
				" with %s\n", from, sys.manager ? sys.manager : "none of ours");
		return NOT_FOUND;
	}
	if (from && is_deb_kind(kind) && sys.manager && !strcmp(sys.manager, "apt-get")) {
		int automatic = automatic_deb_kind(&sys);

		if (kind != automatic) {
			char *label = system_label(&sys);

			if (automatic == ART_NONE)
				fprintf(stderr, "bju: note: %s is not Debian 12 (bookworm) or"
						" Ubuntu 24.04 (noble); %s is installed because"
						" --from named it\n", label, name_of(from));
			else
				fprintf(stderr, "bju: note: %s selects the %s .deb automatically;"
						" %s is installed because --from named it\n",
					label, automatic == ART_DEB_NOBLE ? "noble" : "bookworm",
					name_of(from));
			free(label);
		}
	} else if (!from && kind == ART_BUNDLE && sys.manager &&
		   !strcmp(sys.manager, "apt-get")) {
		distro_deb_refusal(&sys);
	}
	if (!version) {
		if (from)
			fprintf(stderr, "bju: %s does not say which version it is; add --version\n",
				from);
		else
			fprintf(stderr, "bju: this command is %s, which is not a release;"
					" say bju install --version V, or --from FILE\n", LSW_VERSION);
		return USAGE_ERROR;
	}

	/* What is on the machine, next to the version that was asked for. */
	state = OK;
	if (kind == ART_BUNDLE) {
		if (bundle && !strcmp(bundle, version))
			state = INSTALL_ALREADY;
		else if (bundle && version_compare(bundle, version) > 0 && !from)
			state = INSTALL_DOWNGRADE;
	} else if (sys.installed) {
		int cmp = version_compare(sys.installed, version);

		if (!cmp) {
			/*
			 * A tree of make install is not the package of that version,
			 * so the package goes on top of it.
			 */
			if (!sys.packaged)
				state = OK;
			else if (!sys.headers)
				state = INSTALL_HEADERS;
			else if (!sys.dkms)
				state = OK;	/* the userspace is there; the module is not */
			else if (!sys.module)
				state = sys.secureboot == 1 ? INSTALL_SECUREBOOT : INSTALL_MODULE;
			else
				state = INSTALL_ALREADY;
		} else if (cmp > 0 && !from) {
			state = INSTALL_DOWNGRADE;
		}
	}

	/* a tree of make install is no package of this version, so the package goes too */
	need_user = kind == ART_BUNDLE ||
		    !(sys.packaged && sys.installed && !strcmp(sys.installed, version));
	need_dkms = kind != ART_BUNDLE && sys.headers != NULL && !from;

	if (check) {
		if (state != OK) {
			report_state(&sys, version,
				     kind == ART_BUNDLE ? bundle : sys.installed, kind, state);
			return state;
		}
		/*
		 * A file the caller named is checked here too, read-only, so that 0
		 * keeps meaning that the install would go through: a file whose
		 * digest is not the one beside it would stop the real run.
		 */
		if (from && (ret = verify_local(from)))
			return ret;
		print_plan(&sys, version, kind, from, need_user, need_dkms);
		if (kind != ART_BUNDLE && !sys.headers) {
			char *package = headers_package(&sys);

			fprintf(stderr, "note:     no headers for %s, so lsw.ko would not be"
					" built; install %s first\n",
				sys.release ? sys.release : "this kernel", package);
			free(package);
			return INSTALL_HEADERS;
		}
		return OK;
	}
	/*
	 * Without a file, a machine that already has what this would install is
	 * left alone, and the reason it is not whole is the answer.  A file that
	 * was named is installed: the caller asked for that one.
	 */
	if (state != OK && !from) {
		report_state(&sys, version, kind == ART_BUNDLE ? bundle : sys.installed, kind, state);
		return state;
	}

	ret = acquire(version, kind, from, need_user, need_dkms, &art);
	if (ret)
		return ret;
	if (kind == ART_BUNDLE)
		return install_bundle(version, art.user);
	if (install_packages(&sys, &art))
		return ENVIRONMENT;

	/* What the package manager says it installed is not the question: is lsw.ko there? */
	if (!sys.headers)
		state = INSTALL_HEADERS;
	else if (!access(device_path(), F_OK))
		state = OK;
	else if (sys.secureboot == 1)
		state = INSTALL_SECUREBOOT;
	else
		state = INSTALL_MODULE;
	if (state == OK) {
		printf("bju: baijiu %s is installed, and lsw.ko is loaded\n", version);
	} else if (from && state == INSTALL_MODULE && !sys.dkms) {
		/* one file, and the module is a package of its own */
		printf("bju: baijiu %s is installed; baijiu-dkms is a package of its own,"
		       " and it was not installed\n", version);
	} else {
		report_state(&sys, version, sys.installed, kind, state);
	}
	return state;
}

static int session_command(int argc, char **argv)
{
	const char *what = argc ? argv[0] : NULL;
	const char *name = argc > 1 ? argv[1] : default_prefix_name();
	char *dir = prefix_dir(name), *service;
	uint64_t clients;

	if (!what) {
		fprintf(stderr, "bju: usage: bju session start|stop|status|enable|disable [name]\n");
		return USAGE_ERROR;
	}
	if (!valid_prefix_name(name)) {
		fprintf(stderr, "bju: %s is not a name for a prefix\n", name);
		return USAGE_ERROR;
	}
	service = format("lsw-session@%s", name);
	if (!strcmp(what, "status")) {
		if (session_ping(dir, &clients)) {
			printf("running %s (%llu clients)\n", name, (unsigned long long)clients);
			return OK;
		}
		printf("stopped %s\n", name);
		return NOT_FOUND;
	}
	if (!strcmp(what, "start")) {
		if (!prefix_exists(name)) {
			fprintf(stderr, "bju: there is no %s\n", name);
			return NOT_FOUND;
		}
		if (have_systemd()) {
			if (run_tool((char *[]){ "systemctl", "--user", "start", service, NULL })) {
				fprintf(stderr, "bju: systemctl could not start %s\n", service);
				return ENVIRONMENT;
			}
		} else {
			const char *idle = config_prefix_value("session", "idle_timeout", "600");
			int status = spawn_detached((char *[]){ "bju-session", "--prefix", dir,
								"--idle-timeout", (char *)idle,
								"--foreground", NULL });

			if (status) {
				fprintf(stderr, "bju: bju-session failed for %s\n", dir);
				return ENVIRONMENT;
			}
		}
		for (int i = 0; i < 100; i++) {
			if (session_ping(dir, NULL))
				return OK;
			usleep(100 * 1000);
		}
		fprintf(stderr, "bju: the session of %s did not answer\n", name);
		return ENVIRONMENT;
	}
	if (!strcmp(what, "stop")) {
		if (have_systemd()) {
			if (run_tool((char *[]){ "systemctl", "--user", "stop", service, NULL }))
				return NOT_FOUND;
		}
		session_stop(dir);
		for (int i = 0; i < 50; i++) {
			if (!session_ping(dir, NULL))
				return OK;
			usleep(100 * 1000);
		}
		return NOT_FOUND;
	}
	if (!strcmp(what, "enable") || !strcmp(what, "disable")) {
		if (!have_systemd()) {
			fprintf(stderr, "bju: there is no systemd here to %s a session in\n", what);
			return NOT_FOUND;
		}
		if (run_tool((char *[]){ "systemctl", "--user", (char *)what, service, NULL })) {
			fprintf(stderr, "bju: systemctl could not %s %s\n", what, service);
			return ENVIRONMENT;
		}
		return OK;
	}
	fprintf(stderr, "bju: usage: bju session start|stop|status|enable|disable [name]\n");
	return USAGE_ERROR;
}

/* ---- doctor --------------------------------------------------------- */

enum { CHECK_OK, CHECK_WARN, CHECK_FAIL };

static int check_kernel(char *detail, size_t size)
{
	struct utsname u;
	int major, minor;

	if (uname(&u)) {
		snprintf(detail, size, "uname failed: %s", strerror(errno));
		return CHECK_FAIL;
	}
	if (sscanf(u.release, "%d.%d", &major, &minor) != 2) {
		snprintf(detail, size, "%s", u.release);
		return CHECK_WARN;
	}
	snprintf(detail, size, "%s", u.release);
	return major > 6 || (major == 6 && minor >= 8) ? CHECK_OK : CHECK_FAIL;
}

static int check_module(char *detail, size_t size)
{
	struct lsw_version_args args = { 0 };
	int fd = open(device_path(), O_RDWR | O_CLOEXEC), ok;

	if (fd < 0) {
		snprintf(detail, size, "no %s: %s", device_path(), strerror(errno));
		return CHECK_FAIL;
	}
	if (ioctl(fd, LSW_IOC_VERSION, &args)) {
		snprintf(detail, size, "%s does not answer: %s", device_path(), strerror(errno));
		close(fd);
		return CHECK_FAIL;
	}
	close(fd);
	ok = args.abi == LSW_ABI_VERSION;
	snprintf(detail, size, "abi %u%s%s%s%s%s%s", args.abi,
		 args.features & LSW_FEAT_ARENA ? ", shared state" : "",
		 args.features & LSW_FEAT_PORTS ? ", ports" : "",
		 args.features & LSW_FEAT_SIGNAL_WAIT ? ", signal-and-wait" : "",
		 args.features & LSW_FEAT_SYSCALL ? ", raw syscalls" : "",
		 args.features & LSW_FEAT_CALLS ? ", server calls" : "",
		 args.features & LSW_FEAT_BIND ? ", bound processes" : "");
	if (!ok) {
		size_t len = strlen(detail);

		snprintf(detail + len, size - len, "; this bju wants abi %u", LSW_ABI_VERSION);
	}
	return ok ? CHECK_OK : CHECK_FAIL;
}

/*
 * Secure Boot does not test the module itself: with it on, the kernel locks
 * itself down, and a locked-down kernel refuses a module whose signature it
 * cannot verify.  DKMS signs lsw.ko while it builds it, with a key that it
 * makes on the machine: /var/lib/dkms/mok.key on Debian 12 and Arch, and
 * /var/lib/shim-signed/mok/MOK.priv on Ubuntu 24.04, where
 * update-secureboot-policy makes the key and, when it has just made it, asks
 * to enrol it.  Otherwise the public half has to be imported with mokutil and
 * approved in MokManager at the next boot.  Until then modprobe says
 * "Operation not permitted", which does not say why.
 *
 * LSW_EFI, LSW_MODULES_DIR, LSW_LOCKDOWN, LSW_SIG_ENFORCE, LSW_MOK_ROOT and
 * LSW_MOK_CERT point these reads at a tree of the tests' own, as LSW_DEVICE
 * does.
 */

/* The kernel appends this after the ELF of a signed module. */
#define MODULE_SIG_MAGIC "~Module signature appended~\n"

/* The directory of /sys/firmware/efi, or of the tests' own. */
static const char *efi_dir(void)
{
	const char *dir = getenv("LSW_EFI");

	return dir && *dir ? dir : "/sys/firmware/efi";
}

/* 1 when Secure Boot is on, 0 when it is off, -1 when this cannot tell. */
static int secure_boot(void)
{
	char *efivars = format("%s/efivars", efi_dir()), path[PATH_MAX];
	unsigned char var[5];
	struct dirent *entry;
	DIR *dir;
	ssize_t n;
	int fd, state = -1;

	/* Without EFI firmware there is nothing that could be secure.  A container
	 * or mount namespace that hides /sys/firmware/efi looks the same; LSW_EFI
	 * points at the host's tree when that matters. */
	if (access(efi_dir(), F_OK)) {
		free(efivars);
		return 0;
	}
	/* the variable is five bytes: four of attributes, then on or off */
	dir = opendir(efivars);
	if (dir) {
		while ((entry = readdir(dir)))
			if (!strncmp(entry->d_name, "SecureBoot-", 11)) {
				snprintf(path, sizeof(path), "%s/%s", efivars, entry->d_name);
				fd = open(path, O_RDONLY | O_CLOEXEC);
				if (fd >= 0) {
					n = read(fd, var, sizeof(var));
					close(fd);
					if (n == (ssize_t)sizeof(var))
						state = var[4] != 0;
				}
				break;
			}
		closedir(dir);
	}
	free(efivars);
	return state;
}

/* "none", "integrity" or "confidentiality", or NULL when the kernel says nothing. */
static char *lockdown_level(void)
{
	const char *path = getenv("LSW_LOCKDOWN");
	char line[128], *open, *end;
	FILE *f;

	if (!path || !*path)
		path = "/sys/kernel/security/lockdown";
	f = fopen(path, "re");
	if (!f)
		return NULL;
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return NULL;
	}
	fclose(f);
	/* "[none] integrity confidentiality": the one in brackets is in force */
	open = strchr(line, '[');
	end = open ? strchr(open, ']') : NULL;
	if (!open || !end || end == open + 1)
		return NULL;
	*end = 0;
	return format("%s", open + 1);
}

/* 1 when module.sig_enforce is on, from sysfs or, if that is not mounted,
 * from the kernel command line. */
static int sig_enforced(void)
{
	const char *env = getenv("LSW_SIG_ENFORCE");
	const char *path = env && *env ? env : "/sys/module/module/parameters/sig_enforce";
	char line[4096], *token, *save;
	FILE *f = fopen(path, "re");
	int explicit = env && *env;

	if (f) {
		if (!fgets(line, sizeof(line), f)) {
			fclose(f);
			return 0;
		}
		fclose(f);
		return line[0] == 'Y' || line[0] == 'y' || line[0] == '1';
	}
	if (explicit)
		return 0;
	f = fopen("/proc/cmdline", "re");
	if (!f)
		return 0;
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return 0;
	}
	fclose(f);
	for (token = strtok_r(line, " \t\n", &save); token; token = strtok_r(NULL, " \t\n", &save))
		if (!strncmp(token, "module.sig_enforce=", 19)) {
			const char *value = token + 19;

			if (!strcmp(value, "1") || !strcasecmp(value, "y") ||
			    !strcasecmp(value, "yes") || !strcasecmp(value, "true"))
				return 1;
		}
	return 0;
}

/* How many bytes a valid UTF-8 sequence at s has, or 0 when it is malformed. */
static int utf8_length(const unsigned char *s)
{
	unsigned char c = s[0];

	if (c < 0x80)
		return 1;
	if (c >= 0xc2 && c <= 0xdf)
		return s[1] >= 0x80 && s[1] <= 0xbf ? 2 : 0;
	if (c >= 0xe0 && c <= 0xef) {
		if (s[1] < 0x80 || s[1] > 0xbf || s[2] < 0x80 || s[2] > 0xbf)
			return 0;
		if ((c == 0xe0 && s[1] < 0xa0) || (c == 0xed && s[1] > 0x9f))
			return 0;
		return 3;
	}
	if (c >= 0xf0 && c <= 0xf4) {
		if (s[1] < 0x80 || s[1] > 0xbf || s[2] < 0x80 || s[2] > 0xbf ||
		    s[3] < 0x80 || s[3] > 0xbf)
			return 0;
		if ((c == 0xf0 && s[1] < 0x90) || (c == 0xf4 && s[1] > 0x8f))
			return 0;
		return 4;
	}
	return 0;
}

/* Control characters and malformed UTF-8 become '?' so a detail stays on one
 * line and in JSON. */
static void sanitize_text(char *text)
{
	unsigned char *read = (unsigned char *)text, *write = (unsigned char *)text;
	int len;

	while (*read) {
		if (*read < 0x20 || *read == 0x7f) {
			*write++ = '?';
			read++;
		} else if ((len = utf8_length(read)) > 0) {
			while (len--)
				*write++ = *read++;
		} else {
			*write++ = '?';
			read++;
		}
	}
	*write = 0;
}

/* What modprobe would find, where DKMS (updates/dkms) or make modules_install
 * (extra) put it.  1 when it is compressed, which keeps its signature inside. */
static char *module_path(int *compressed)
{
	static const char *const dirs[] = { "updates/dkms", "extra", "updates" };
	static const char *const names[] = { "lsw.ko", "lsw.ko.zst", "lsw.ko.gz", "lsw.ko.xz" };
	const char *base = getenv("LSW_MODULES_DIR");
	struct utsname u;
	char *path;
	size_t i, j;

	if (!base || !*base)
		base = "/lib/modules";
	if (uname(&u))
		return NULL;
	for (i = 0; i < sizeof(dirs) / sizeof(*dirs); i++)
		for (j = 0; j < sizeof(names) / sizeof(*names); j++) {
			path = format("%s/%s/%s/%s", base, u.release, dirs[i], names[j]);
			if (!access(path, R_OK)) {
				if (compressed)
					*compressed = j != 0;
				return path;
			}
			free(path);
		}
	return NULL;
}

/* 1 when the module carries a signature, 0 when it does not, -1 when this
 * cannot tell, -2 when modinfo did not answer; *signer is the key's name when
 * modinfo knows it. */
static int module_signature(const char *path, int compressed, char **signer, int *timeout)
{
	char magic[] = MODULE_SIG_MAGIC, tail[sizeof(magic) - 1];
	char *text, *end;
	ssize_t n;
	int fd, status;

	*signer = NULL;
	if (timeout)
		*timeout = 0;
	/* kmod reads the signature of a compressed module as well */
	text = capture_tool((char *[]){ "modinfo", "-F", "signer", (char *)path, NULL }, &status);
	if (capture_timed_out) {
		if (timeout)
			*timeout = capture_timeout_used;
		free(text);
		return -2;
	}
	if (text && status == 0) {
		for (end = text + strlen(text); end > text && end[-1] == '\n'; )
			*--end = 0;
		if (*text) {
			sanitize_text(text);
			*signer = text;
			return 1;
		}
		/* kmod read the module and found no signature in it, at any size */
		free(text);
		return 0;
	}
	free(text);
	/* without kmod, the trailer is the evidence, which compression hides */
	if (compressed)
		return -1;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	/* a file shorter than the magic is not a signed module, whatever it is */
	if (lseek(fd, -(off_t)sizeof(tail), SEEK_END) < 0) {
		close(fd);
		return 0;
	}
	n = read(fd, tail, sizeof(tail));
	close(fd);
	return n == (ssize_t)sizeof(tail) && !memcmp(tail, magic, sizeof(tail));
}

/* The signer of the key DKMS makes on Debian 12 and Arch, or the one Ubuntu's
 * update-secureboot-policy makes, whose CN starts with the machine's hostname. */
static int known_signer(const char *signer)
{
	static const char ubuntu_suffix[] = " Secure Boot Module Signature key";
	size_t len, suffix = sizeof(ubuntu_suffix) - 1;

	if (!signer)
		return 0;
	if (!strcmp(signer, "DKMS module signing key"))
		return 1;
	if (!strcmp(signer, "Secure Boot Module Signature key"))
		return 1;
	len = strlen(signer);
	return len > suffix && !strcmp(signer + len - suffix, ubuntu_suffix);
}

/* The certificate that DKMS signs with, which is what mokutil can be asked
 * about.  LSW_MOK_CERT names it instead, for the tests and for a key that
 * /etc/dkms/framework.conf moved; LSW_MOK_ROOT puts the default paths under
 * another root, so the tests can exercise them too. */
static char *mok_cert(const char *signer)
{
	const char *cert = getenv("LSW_MOK_CERT");
	const char *root = getenv("LSW_MOK_ROOT");
	static const char ubuntu_suffix[] = " Secure Boot Module Signature key";
	size_t len;

	if (!root)
		root = "";
	if (cert && *cert)
		return format("%s", cert);
	if (!signer)
		return NULL;
	if (!strcmp(signer, "DKMS module signing key"))
		return format("%s/var/lib/dkms/mok.pub", root);
	len = strlen(signer);
	if (!strcmp(signer, "Secure Boot Module Signature key") ||
	    (len > sizeof(ubuntu_suffix) - 1 &&
	     !strcmp(signer + len - (sizeof(ubuntu_suffix) - 1), ubuntu_suffix)))
		return format("%s/var/lib/shim-signed/mok/MOK.der", root);
	return NULL;
}

/* A shell word for a path: bare when it is plain, single-quoted otherwise. */
static char *shell_quote(const char *s)
{
	const char *p;
	char *out, *o;
	size_t len = 3;

	for (p = s; *p; p++)
		if (!isalnum((unsigned char)*p) && !strchr("_./+-", *p))
			break;
	if (!*s || !*p)
		return format("%s", s);
	for (p = s; *p; p++)
		len += *p == '\'' ? 4 : 1;
	out = calloc(len + 1, 1);
	if (!out)
		die("out of memory");
	o = out;
	*o++ = '\'';
	for (p = s; *p; p++) {
		if (*p == '\'') {
			memcpy(o, "'\\''", 4);
			o += 4;
		} else
			*o++ = *p;
	}
	*o++ = '\'';
	*o = 0;
	return out;
}

enum {
	KEY_UNKNOWN = -1,
	KEY_NOT_ENROLLED = 0,
	KEY_ENROLLED = 1,
	KEY_PENDING = 2,
	KEY_BLOCKED = 3,
	KEY_NO_MOKUTIL = 4,
	KEY_TIMED_OUT = 5,
};

/* What one mokutil --test-key answer says.  A blacklist result is a revocation,
 * not an enrolment. */
static int mok_output_state(const char *text, int blacklist)
{
	if (!text || !*text)
		return KEY_UNKNOWN;
	if (strstr(text, "is blocked in dbx") ||
	    strstr(text, "is blocked in MokListX") ||
	    (strstr(text, "CA of ") && strstr(text, " is blocked")) ||
	    (blacklist && strstr(text, "is already in MokListX")))
		return KEY_BLOCKED;
	if (strstr(text, "enrollment request"))
		return blacklist ? KEY_BLOCKED : KEY_PENDING;
	if (strstr(text, "is already enrolled") ||
	    strstr(text, "is already in db") ||
	    strstr(text, "built-in trusted keyring") ||
	    strstr(text, "Already in kernel trusted keyring"))
		return KEY_ENROLLED;
	if (strstr(text, "is not enrolled"))
		return KEY_NOT_ENROLLED;
	return KEY_UNKNOWN;
}

/* What mokutil says about the key, or why it cannot say.  A key of another
 * name is in the firmware's db or in a file only its owner knows, and mokutil
 * would not answer for it. */
static int key_state(const char *signer, int *timeout)
{
	char *cert = mok_cert(signer), *text, *tool;
	int status, state, xstate, ret;

	if (timeout)
		*timeout = 0;
	if (!known_signer(signer) || !cert || access(cert, R_OK)) {
		free(cert);
		return KEY_UNKNOWN;
	}
	tool = find_in_path("mokutil");
	if (!tool) {
		free(cert);
		return KEY_NO_MOKUTIL;
	}
	free(tool);
	text = capture_tool((char *[]){ "mokutil", "--test-key", cert, NULL }, &status);
	if (capture_timed_out) {
		if (timeout)
			*timeout = capture_timeout_used;
		free(text);
		free(cert);
		return KEY_TIMED_OUT;
	}
	state = mok_output_state(text, 0);
	free(text);
	/* --test-key takes an argument, so --mokx has to precede it (or follow its
	 * argument): otherwise getopt_long reads --mokx as the certificate path. */
	text = capture_tool((char *[]){ "mokutil", "--mokx", "--test-key", cert, NULL }, &status);
	if (capture_timed_out) {
		if (timeout)
			*timeout = capture_timeout_used;
		free(text);
		free(cert);
		return KEY_TIMED_OUT;
	}
	xstate = mok_output_state(text, 1);
	free(text);
	ret = xstate == KEY_BLOCKED || state == KEY_BLOCKED ? KEY_BLOCKED : state;
	free(cert);
	return ret;
}

static int check_signing(char *detail, size_t size)
{
	struct utsname u;
	const char *release = uname(&u) ? "this kernel" : u.release, *name;
	char *level = lockdown_level(), *path, *signer = NULL, *quoted = NULL, *cert;
	char why[160] = "";
	int compressed = 0, signature = 0, secure, state = KEY_UNKNOWN, loaded, fd, ret;
	int signature_timeout = 0, key_timeout = 0;
	int enforced = sig_enforced();
	int locked = level && strcmp(level, "none");

	if (locked || enforced) {
		size_t len = 0;

		if (locked)
			len = snprintf(why, sizeof(why), "lockdown=%s", level);
		if (enforced)
			snprintf(why + len, sizeof(why) - len, "%smodule.sig_enforce=1",
				 locked ? ", " : "");
	}
	secure = secure_boot();
	path = module_path(&compressed);
	fd = open(device_path(), O_RDWR | O_CLOEXEC);
	loaded = fd >= 0;
	if (loaded)
		close(fd);
	if (path)
		signature = module_signature(path, compressed, &signer, &signature_timeout);
	name = signer ? signer : "a key that modinfo does not name";
	cert = mok_cert(signer);

	if (secure < 0) {
		snprintf(detail, size, "cannot tell whether Secure Boot is on: no readable EFI variable");
		ret = CHECK_WARN;
	} else if (!path) {
		if (secure)
			snprintf(detail, size, "Secure Boot is on, and there is no lsw.ko for %s", release);
		else
			snprintf(detail, size, "Secure Boot is off, and there is no lsw.ko for %s", release);
		ret = CHECK_WARN;
	} else if (!secure && !locked && !enforced) {
		/* whether the module is signed does not matter on this machine */
		if (signature_timeout)
			snprintf(detail, size, "Secure Boot is off, so lsw.ko need not be signed "
				 "(modinfo did not answer within %d s)", signature_timeout);
		else
			snprintf(detail, size, "Secure Boot is off, so lsw.ko need not be signed");
		ret = CHECK_OK;
	} else if (signature == -2) {
		if (secure)
			snprintf(detail, size, "Secure Boot is on, and modinfo did not answer within %d s "
				 "about the signature of lsw.ko", signature_timeout);
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s), "
				 "and modinfo did not answer within %d s about lsw.ko",
				 why, signature_timeout);
		ret = CHECK_WARN;
	} else if (secure && level && !locked && !enforced && signature == 0) {
		/* the firmware started the kernel locked down unless it says otherwise */
		snprintf(detail, size,
			 "Secure Boot is on, but the kernel is not locked down, so an unsigned lsw.ko loads");
		ret = CHECK_WARN;
	} else if (signature == 0) {
		/* the one case that stops the module from loading */
		if (secure)
			snprintf(detail, size, "Secure Boot is on and lsw.ko is not signed; "
				 "modprobe lsw is refused (see README.md)");
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s) "
				 "and lsw.ko is not signed; modprobe lsw is refused (see README.md)", why);
		ret = CHECK_FAIL;
	} else if (signature < 0) {
		if (secure)
			snprintf(detail, size, "Secure Boot is on, and without modinfo bju cannot see the "
				 "signature of the compressed lsw.ko");
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s), "
				 "and without modinfo bju cannot see the signature of the compressed lsw.ko",
				 why);
		ret = CHECK_WARN;
	} else if (loaded) {
		/* a locked-down kernel took it, so whatever signed it is trusted */
		if (secure)
			snprintf(detail, size, "Secure Boot is on; lsw.ko is signed by \"%s\" and the kernel took it",
				 name);
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s); "
				 "lsw.ko is signed by \"%s\" and the kernel took it", why, name);
		ret = CHECK_OK;
	} else if ((state = key_state(signer, &key_timeout)) == KEY_ENROLLED) {
		if (secure)
			snprintf(detail, size, "Secure Boot is on; lsw.ko is signed by \"%s\", whose key is enrolled",
				 name);
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s); "
				 "lsw.ko is signed by \"%s\", whose key is enrolled", why, name);
		ret = CHECK_OK;
	} else if (state == KEY_NOT_ENROLLED) {
		quoted = shell_quote(cert);
		if (secure)
			snprintf(detail, size, "Secure Boot is on; lsw.ko is signed by \"%s\", whose key is not "
				 "enrolled: sudo mokutil --import %s, then reboot", name, quoted);
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s); "
				 "lsw.ko is signed by \"%s\", whose key is not enrolled: "
				 "sudo mokutil --import %s, then reboot", why, name, quoted);
		ret = CHECK_WARN;
	} else if (state == KEY_PENDING) {
		if (secure)
			snprintf(detail, size, "Secure Boot is on; lsw.ko is signed by \"%s\", whose key is "
				 "pending enrolment: reboot and confirm it in MokManager", name);
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s); "
				 "lsw.ko is signed by \"%s\", whose key is pending enrolment: "
				 "reboot and confirm it in MokManager", why, name);
		ret = CHECK_WARN;
	} else if (state == KEY_BLOCKED) {
		if (secure)
			snprintf(detail, size, "Secure Boot is on; lsw.ko is signed by \"%s\", whose key is "
				 "blocked (dbx or MokListX); the kernel will not take it", name);
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s); "
				 "lsw.ko is signed by \"%s\", whose key is blocked (dbx or MokListX); "
				 "the kernel will not take it", why, name);
		ret = CHECK_FAIL;
	} else if (state == KEY_NO_MOKUTIL) {
		if (secure)
			snprintf(detail, size, "Secure Boot is on; lsw.ko is signed by \"%s\"; mokutil is not "
				 "installed, so whether the kernel trusts that key cannot be checked: "
				 "install mokutil", name);
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s); "
				 "lsw.ko is signed by \"%s\"; mokutil is not installed, so whether the kernel "
				 "trusts that key cannot be checked: install mokutil", why, name);
		ret = CHECK_WARN;
	} else if (state == KEY_TIMED_OUT) {
		if (secure)
			snprintf(detail, size, "Secure Boot is on; lsw.ko is signed by \"%s\"; mokutil did not "
				 "answer within %d s", name, key_timeout);
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s); "
				 "lsw.ko is signed by \"%s\"; mokutil did not answer within %d s",
				 why, name, key_timeout);
		ret = CHECK_WARN;
	} else {
		if (secure)
			snprintf(detail, size, "Secure Boot is on; lsw.ko is signed by \"%s\"; whether the kernel "
				 "trusts that key is not visible here", name);
		else
			snprintf(detail, size, "Secure Boot is off, but module signatures are enforced (%s); "
				 "lsw.ko is signed by \"%s\"; whether the kernel trusts that key is not "
				 "visible here", why, name);
		ret = CHECK_WARN;
	}
	free(quoted);
	free(cert);
	free(level);
	free(path);
	free(signer);
	return ret;
}

static int check_ftrace(char *detail, size_t size)
{
	static const char *const paths[] = {
		"/sys/kernel/tracing/available_filter_functions",
		"/sys/kernel/debug/tracing/available_filter_functions",
	};
	char line[512];
	FILE *f = NULL;
	size_t i;

	for (i = 0; i < sizeof(paths) / sizeof(*paths) && !f; i++)
		f = fopen(paths[i], "re");
	if (!f) {
		snprintf(detail, size, "no tracing filesystem; raw system calls fall back to seccomp");
		return CHECK_WARN;
	}
	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, "force_sig_info", 14)) {
			fclose(f);
			snprintf(detail, size, "force_sig_info can be hooked");
			return CHECK_OK;
		}
	}
	fclose(f);
	snprintf(detail, size, "force_sig_info is not hookable; raw system calls are off");
	return CHECK_WARN;
}

static int check_dkms(char *detail, size_t size)
{
	char *text, *line, *save, want[64];
	int status;

	snprintf(want, sizeof(want), "lsw/%s", LSW_VERSION);
	text = capture_tool((char *[]){ "dkms", "status", NULL }, &status);
	if (capture_timed_out) {
		snprintf(detail, size, "dkms did not answer within %d s", capture_timeout_used);
		free(text);
		return CHECK_WARN;
	}
	if (capture_too_much) {
		snprintf(detail, size, "dkms printed too much output");
		free(text);
		return CHECK_WARN;
	}
	if (!text || status != 0) {
		free(text);
		snprintf(detail, size, "dkms is not installed");
		return CHECK_WARN;
	}
	for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
		if (strstr(line, want)) {
			snprintf(detail, size, "%s", line);
			free(text);
			return CHECK_OK;
		}
	snprintf(detail, size, "no %s in dkms status", want);
	free(text);
	return CHECK_WARN;
}

static int check_hw(char *detail, size_t size)
{
	char level[32];

	if (!module_param("hw", level, sizeof(level))) {
		snprintf(detail, size, "the module says nothing about hardware");
		return CHECK_WARN;
	}
	if (!strcmp(level, "off")) {
		snprintf(detail, size, "hw=off: drivers reach no hardware");
		return CHECK_OK;
	}
	if (access("/dev/lsw-hw", R_OK | W_OK)) {
		snprintf(detail, size, "hw=%s, but /dev/lsw-hw is not open to us", level);
		return CHECK_WARN;
	}
	snprintf(detail, size, "hw=%s, and /dev/lsw-hw is ours", level);
	return CHECK_OK;
}

static int check_net(char *detail, size_t size)
{
	char *path = format("%s/bin/bju-net", root), *caps;
	struct stat st;
	int status;

	if (access(path, X_OK)) {
		snprintf(detail, size, "no %s", path);
		return CHECK_WARN;
	}
	caps = capture_tool((char *[]){ "getcap", path, NULL }, &status);
	if (capture_timed_out) {
		snprintf(detail, size, "getcap did not answer within %d s", capture_timeout_used);
		free(caps);
		return CHECK_WARN;
	}
	if (caps && status == 0 && strstr(caps, "cap_net_admin")) {
		snprintf(detail, size, "bju-net has the capabilities it needs");
		free(caps);
		return CHECK_OK;
	}
	free(caps);
	if (!stat(path, &st)) {
		gid_t groups[64];
		int count = getgroups(sizeof(groups) / sizeof(*groups), groups);

		for (int i = 0; i < count; i++)
			if (groups[i] == st.st_gid) {
				snprintf(detail, size, "bju-net belongs to our group");
				return CHECK_OK;
			}
	}
	snprintf(detail, size, "bju-net lacks cap_net_admin and is not in one of our groups");
	return CHECK_WARN;
}

static int check_vulkan(char *detail, size_t size)
{
	char *text, *at;
	int status, major = 0, minor = 0;

	text = capture_tool((char *[]){ "vulkaninfo", "--summary", NULL }, &status);
	if (capture_timed_out) {
		snprintf(detail, size, "vulkaninfo did not answer within %d s", capture_timeout_used);
		free(text);
		return CHECK_WARN;
	}
	if (!text || status != 0) {
		free(text);
		snprintf(detail, size, "vulkaninfo is not there or finds no driver");
		return CHECK_WARN;
	}
	at = strstr(text, "apiVersion");
	if (at && sscanf(at, "apiVersion = %d.%d", &major, &minor) == 2) {
		snprintf(detail, size, "Vulkan %d.%d", major, minor);
		free(text);
		return major > 1 || (major == 1 && minor >= 3) ? CHECK_OK : CHECK_WARN;
	}
	free(text);
	snprintf(detail, size, "no Vulkan version in what vulkaninfo says");
	return CHECK_WARN;
}

static int check_fonts(char *detail, size_t size)
{
	char *text;
	int status;

	text = capture_tool((char *[]){ "fc-list", ":lang=zh", NULL }, &status);
	if (capture_timed_out) {
		snprintf(detail, size, "fc-list did not answer within %d s", capture_timeout_used);
		free(text);
		return CHECK_WARN;
	}
	if (!text || status != 0) {
		free(text);
		snprintf(detail, size, "no fontconfig to ask for a CJK font");
		return CHECK_WARN;
	}
	if (*text) {
		free(text);
		snprintf(detail, size, "there is a font for Chinese");
		return CHECK_OK;
	}
	free(text);
	snprintf(detail, size, "no font for Chinese, Japanese or Korean; see README.md");
	return CHECK_WARN;
}

static int check_prefix(char *detail, size_t size)
{
	const char *prefix = prefix_path();
	char *drive_c = format("%s/drive_c", prefix), *reg = format("%s/system.reg", prefix);
	char head[64] = "";
	struct stat st;
	FILE *f;

	if (!stat(drive_c, &st)) {
		f = fopen(reg, "re");
		if (f) {
			size_t got = fread(head, 1, sizeof(head) - 1, f);

			head[got] = 0;
			fclose(f);
		}
		if (!strncmp(head, "WINE REGISTRY Version", 21)) {
			snprintf(detail, size, "%s (%s, %s)", prefix, prefix_arch(prefix),
				 prefix_windows_version(prefix) ? prefix_windows_version(prefix) : "no Windows version");
			return CHECK_OK;
		}
		snprintf(detail, size, "%s has no readable system.reg", prefix);
		return CHECK_FAIL;
	}
	snprintf(detail, size, "%s is not there yet; bju create makes it", prefix);
	return CHECK_WARN;
}

static int check_session(char *detail, size_t size)
{
	uint64_t clients;

	if (session_ping(prefix_path(), &clients)) {
		snprintf(detail, size, "running, %llu clients", (unsigned long long)clients);
		return CHECK_OK;
	}
	snprintf(detail, size, "no session; bju session start keeps services and tasks up");
	return CHECK_WARN;
}

static int check_wineserver(char *detail, size_t size)
{
	static const char *const dirs[] = { "wine", NULL };
	char *runtime = getenv("XDG_RUNTIME_DIR"), *path;
	DIR *d;
	struct dirent *entry;
	size_t i;

	if (session_ping(prefix_path(), NULL)) {
		snprintf(detail, size, "the session has one");
		return CHECK_OK;
	}
	for (i = 0; i < 2; i++) {
		path = i == 0 && runtime && *runtime == '/'
			     ? format("%s/%s", runtime, dirs[0])
			     : format("/tmp/.wine-%u", (unsigned int)getuid());
		d = opendir(path);
		if (!d)
			continue;
		while ((entry = readdir(d)))
			if (!strncmp(entry->d_name, "server-", 7)) {
				closedir(d);
				snprintf(detail, size, "there is a server in %s", path);
				return CHECK_OK;
			}
		closedir(d);
	}
	snprintf(detail, size, "no wineserver is running");
	return CHECK_WARN;
}

static int check_watchdog(char *detail, size_t size);

static int check_dmesg(char *detail, size_t size)
{
	char *text, *line, *save;
	int status;

	text = capture_tool((char *[]){ "dmesg", "--level=err", NULL }, &status);
	if (capture_timed_out) {
		snprintf(detail, size, "dmesg did not answer within %d s", capture_timeout_used);
		free(text);
		return CHECK_WARN;
	}
	if (!text || status != 0) {
		free(text);
		snprintf(detail, size, "cannot read the kernel log");
		return CHECK_WARN;
	}
	for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
		if (strstr(line, "lsw")) {
			snprintf(detail, size, "%s", line);
			free(text);
			return CHECK_FAIL;
		}
	free(text);
	snprintf(detail, size, "no error of bju since boot");
	return CHECK_OK;
}

static void print_json_text(const char *text)
{
	for (; *text; text++) {
		unsigned char c = (unsigned char)*text;

		switch (c) {
		case '"': fputs("\\\"", stdout); break;
		case '\\': fputs("\\\\", stdout); break;
		case '\b': fputs("\\b", stdout); break;
		case '\f': fputs("\\f", stdout); break;
		case '\n': fputs("\\n", stdout); break;
		case '\r': fputs("\\r", stdout); break;
		case '\t': fputs("\\t", stdout); break;
		default:
			if (c < 0x20)
				printf("\\u%04x", c);
			else
				putchar(c);
		}
	}
}

static int doctor_command(int json)
{
	static const struct {
		const char *name;
		int (*check)(char *, size_t);
	} checks[] = {
		{ "kernel", check_kernel },
		{ "module", check_module },
		{ "signing", check_signing },
		{ "ftrace", check_ftrace },
		{ "dkms", check_dkms },
		{ "hw", check_hw },
		{ "net", check_net },
		{ "vulkan", check_vulkan },
		{ "fonts", check_fonts },
		{ "prefix", check_prefix },
		{ "session", check_session },
		{ "wineserver", check_wineserver },
		{ "watchdog", check_watchdog },
		{ "dmesg", check_dmesg },
	};
	static const char *const levels[] = { "ok", "warn", "fail" };
	int worst = CHECK_OK;
	size_t i;

	if (json)
		printf("{\"checks\": [");
	for (i = 0; i < sizeof(checks) / sizeof(*checks); i++) {
		char detail[512] = "";
		int level = checks[i].check(detail, sizeof(detail));

		if (level > worst)
			worst = level;
		sanitize_text(detail);
		if (json) {
			printf("%s{\"name\": \"%s\", \"level\": \"%s\", \"detail\": \"",
			       i ? ", " : "", checks[i].name, levels[level]);
			print_json_text(detail);
			fputs("\"}", stdout);
		} else {
			printf("%-4s %s: %s\n", levels[level], checks[i].name, detail);
		}
	}
	if (json)
		printf("]}\n");
	return worst == CHECK_FAIL ? NOT_FOUND : worst == CHECK_WARN ? USAGE_ERROR : OK;
}

/* ---- what is installed --------------------------------------------- */

/* WINE_REV=..., and what it says after it, from the installed scripts/versions.sh. */
static char *pin(const char *name)
{
	char *path = format("%s/share/lsw/versions.sh", root), line[1024];
	char *ret = format("unknown");
	size_t len = strlen(name);
	FILE *f = fopen(path, "re");

	if (!f)
		return ret;
	while (fgets(line, sizeof(line), f)) {
		char *end;

		if (strncmp(line, name, len) || line[len] != '=')
			continue;
		end = line + len + 1;
		if (!*end || *end == '\n')
			continue;
		{
			char *comment = strpbrk(end, " \t\n");
			char *text;

			if (comment)
				*comment = 0;
			text = end;
			if (!strncmp(text, "http", 4))
				continue;
			ret = format("%s", text);
		}
		break;
	}
	fclose(f);
	return ret;
}

static int version_command(void)
{
	struct lsw_version_args args = { 0 };
	const char *prefix = prefix_path();
	char *windows;
	int fd;

	printf("bju %s\n", LSW_VERSION);
	fd = open(device_path(), O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		printf("module:   no %s: %s\n", device_path(), strerror(errno));
	} else if (ioctl(fd, LSW_IOC_VERSION, &args)) {
		printf("module:   %s does not answer: %s\n", device_path(), strerror(errno));
		close(fd);
	} else {
		printf("module:   abi %u%s%s%s%s%s%s\n", args.abi,
		       args.features & LSW_FEAT_ARENA ? ", shared state" : "",
		       args.features & LSW_FEAT_PORTS ? ", ports" : "",
		       args.features & LSW_FEAT_SIGNAL_WAIT ? ", signal-and-wait" : "",
		       args.features & LSW_FEAT_SYSCALL ? ", raw syscalls" : "",
		       args.features & LSW_FEAT_CALLS ? ", server calls" : "",
		       args.features & LSW_FEAT_BIND ? ", bound processes" : "");
		close(fd);
	}
	printf("wine:     %s\n", pin("WINE_REV"));
	printf("dxvk:     %s\n", pin("DXVK_REV"));
	printf("vkd3d:    %s\n", pin("VKD3D_REV"));
	printf("kmdf:     %s\n", pin("KMDF_REV"));
	windows = prefix_windows_version(prefix);
	printf("prefix:   %s (%s, %s)\n", prefix, prefix_arch(prefix), windows ? windows : "unknown");
	return OK;
}

static void usage(FILE *out)
{
	fprintf(out,
		"usage: bju program.exe [arguments]\n"
		"       bju script.cmd [arguments]\n"
		"                               a script (.bat .cmd .vbs .vbe .js .jse .wsf),\n"
		"                               an installer (.msi) or a link (.lnk)\n"
		"       bju package.msix        an app package through its installer\n"
		"                               (.msix .msixbundle .appx .appxbundle\n"
		"                               .appinstaller)\n"
		"       bju name [arguments]    a program that comes with Windows, e.g. bju cmd\n"
		"       bju library.dll entry-point [arguments]\n"
		"       bju status              what is installed and in use\n"
		"       bju wine arguments...   run Wine tools in the prefix, e.g. bju wine winecfg\n"
		"       bju service list|start NAME|stop NAME|query NAME\n"
		"                               the services of the prefix, through sc\n"
		"       bju trace [--json] [--sample MS] [--channels LIST] [-- PROGRAM ...]\n"
		"                               processes, driver hosts, their log and CPU state;\n"
		"                               with --, run PROGRAM with those WINEDEBUG channels\n"
		"       bju usb list [HOST]     the devices attached from another machine, or\n"
		"                               those that HOST exports with usbipd\n"
		"       bju usb attach HOST BUSID\n"
		"       bju usb detach PORT\n"
		"       bju usb export BUSID    bind a local device to usbip-host (root)\n"
		"       bju usb unexport BUSID  unbind a local device from usbip-host (root)\n"
		"       bju kill                end everything running in the prefix\n"
		"       bju steam install       let Steam run games with LSW\n"
		"       bju windows-setup medium.iso\n"
		"                               take fonts and libraries of a Windows that you have\n"
		"\n"
		"the prefixes:\n"
		"  bju list                         the prefixes, and whether their session runs\n"
		"  bju create NAME [--winver 7|8|10|11]\n"
		"  bju remove NAME [--force]        and everything in it\n"
		"  bju default [NAME]               which prefix a program runs in\n"
		"  bju export NAME FILE|-           a compressed copy, with tar --zstd; - is stdout\n"
		"  bju import FILE|- NAME [--winver 7|8|10|11]\n"
		"                                   from a file, or from stdin with -\n"
		"  bju session start|stop|status|enable|disable [NAME]\n"
		"                                   services and scheduled tasks stay up\n"
		"  bju net status                   the interfaces, routes, name servers and helpers\n"
		"  bju mounts                       the drives of the prefix, here and in Windows\n"
		"  bju path [--windows|--linux] PATH\n"
		"                                   the same file, named for the other side\n"
		"\n"
		"the installation:\n"
		"  bju install [--check] [--version V] [--from FILE]\n"
		"                                   install a release here: its distribution's\n"
		"                                   package, or the portable bundle\n"
		"  bju config get section.name      also: set [--prefix] section.name value\n"
		"  bju doctor [--json]              what works and what does not\n"
		"  bju update [--check|--version V] build and use the pinned version, or\n"
		"                                   another one that is installed\n"
		"  bju version                      what is installed and in use\n"
		"\n"
		"environment:\n"
		"  LSW_PREFIX       directory with the Windows environment, which overrides\n"
		"                   the default prefix (default: the prefix \"default\")\n"
		"  LSW_DISABLE=1    do not use the kernel module\n"
		"  LSW_WINED3D=1    Direct3D through OpenGL (wined3d) instead of Vulkan\n"
		"  LSW_SESSION=0    do not join the session of the prefix\n"
		"  LSW_SECTION_KEY  a setting of the configuration file, e.g. LSW_NET_ALLOW_L2=0\n"
		"  LSW_NVAPI=0|1    hide NVIDIA's interface for DLSS from a program, or show it\n"
		"                   although there is no such card\n");
}

static int has_extension(const char *name, const char *const *extensions)
{
	const char *extension = strrchr(name, '.');

	for (; extension && *extensions; extensions++)
		if (!strcasecmp(extension, *extensions))
			return 1;
	return 0;
}

/* packages of applications, which are opened with their installer */
static int is_package(const char *name)
{
	static const char *const extensions[] = {".msix", ".msixbundle", ".appx", ".appxbundle", ".appinstaller", NULL};

	return has_extension(name, extensions);
}

/* scripts, installers and links, which Wine opens with the right program, and gives it the arguments */
static int is_script(const char *name)
{
	static const char *const extensions[] = {".bat", ".cmd", ".msi", ".vbs", ".vbe", ".js", ".jse", ".wsf", ".lnk", NULL};

	return has_extension(name, extensions);
}

/* The services of the prefix, through Wine's sc; their state is Windows' own. */
static int service_command(int argc, char **argv)
{
	char **args;
	int i;

	if (argc >= 1 && !strcmp(argv[0], "list")) {
		char *list[] = { "sc", "query", "type=", "service", "state=", "all", NULL };

		exec_wine(list);
	}
	if (argc < 2 || (strcmp(argv[0], "start") && strcmp(argv[0], "stop") &&
			 strcmp(argv[0], "query") && strcmp(argv[0], "config"))) {
		fprintf(stderr, "bju: usage: bju service list|start NAME|stop NAME|query NAME|config NAME ...\n");
		return USAGE_ERROR;
	}
	args = calloc(argc + 2, sizeof(*args));
	if (!args)
		die("out of memory");
	args[0] = "sc";
	for (i = 0; i < argc; i++)
		args[i + 1] = argv[i];
	exec_wine(args);
}

/* ---- tracing ------------------------------------------------------- */

#define TRACE_MAX_PROCS		64
#define TRACE_MAX_THREADS	32
#define TRACE_LOG_TAIL		(8 * 1024)
#define TRACE_LOG_LINES		20
#define TRACE_LOG_LINE		512
#define TRACE_BUSY_PERCENT	80.0
#define TRACE_DEFAULT_SAMPLE_MS	250
#define TRACE_MAX_SAMPLE_MS	60000

struct traced_thread {
	int tid;
	char state;
	unsigned long long starttime;
	unsigned long long ticks0, ticks;
	double percent;
	int busy, stuck, ended;
	char warning[128];
};

struct traced {
	int pid;
	const char *kind;
	char command[4096];
	char state;
	int have_stat;
	unsigned long long starttime;
	unsigned long long ticks0, ticks;
	double percent;
	int busy, stuck, ended;
	int sampled;
	int nr_threads;
	struct traced_thread threads[TRACE_MAX_THREADS];
	char warning[256];
};

struct trace_log {
	char *path;
	int present;
	int truncated;
	int count;
	char *lines[TRACE_LOG_LINES];
};

static const char *proc_root(void)
{
	const char *p = getenv("LSW_PROC_ROOT");

	return p && *p ? p : "/proc";
}

static ssize_t read_proc_file(int pid, const char *name, char *buf, size_t size)
{
	char *path = format("%s/%d/%s", proc_root(), pid, name);
	ssize_t got;
	int fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	free(path);
	if (fd < 0)
		return -1;
	got = read(fd, buf, size - 1);
	close(fd);
	if (got < 0)
		return -1;
	buf[got] = 0;
	return got;
}

static void json_string(FILE *out, const char *text)
{
	fputc('"', out);
	for (; *text; text++) {
		unsigned char c = *text;

		if (c == '"' || c == '\\')
			fprintf(out, "\\%c", c);
		else if (c == '\n')
			fputs("\\n", out);
		else if (c == '\t')
			fputs("\\t", out);
		else if (c < 0x20)
			fprintf(out, "\\u%04x", c);
		else
			fputc(c, out);
	}
	fputc('"', out);
}

/* a driver host is winedevice.exe; the service manager and its hosts follow */
static const char *process_kind(const char *cmdline)
{
	static char name[128];
	size_t i = 0;

	while (cmdline[i] && cmdline[i] != ' ' && i < sizeof(name) - 1) {
		name[i] = cmdline[i];
		i++;
	}
	name[i] = 0;
	{
		const char *base = strrchr(name, '\\'), *slash = strrchr(name, '/');

		if (slash && (!base || slash > base))
			base = slash;
		if (base)
			memmove(name, base + 1, strlen(base + 1) + 1);
	}
	if (!strcasecmp(name, "winedevice.exe"))
		return "driver";
	if (!strcasecmp(name, "services.exe") || !strcasecmp(name, "svchost.exe") ||
	    !strcasecmp(name, "rpcss.exe") || !strcasecmp(name, "plugplay.exe"))
		return "services";
	if (!strcasecmp(name, "explorer.exe") || !strcasecmp(name, "winlogon.exe"))
		return "shell";
	return "program";
}

static int trace_processes(const char *prefix, struct traced *out, int max)
{
	DIR *dir = opendir(proc_root());
	struct dirent *entry;
	char *want = format("WINEPREFIX=%s", prefix);
	int count = 0;

	if (!dir) {
		free(want);
		return 0;
	}
	while ((entry = readdir(dir)) && count < max) {
		char *env, *cmd;
		ssize_t env_size, cmd_size;
		int pid;

		if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
			continue;
		pid = atoi(entry->d_name);
		if (pid == getpid())
			continue;
		env = malloc(256 * 1024);
		if (!env)
			break;
		env_size = read_proc_file(pid, "environ", env, 256 * 1024);
		if (env_size > 0 && memmem(env, env_size, want, strlen(want) + 1)) {
			cmd = malloc(4096);
			if (cmd) {
				cmd_size = read_proc_file(pid, "cmdline", cmd, 4096);
				if (cmd_size > 0) {
					ssize_t i;

					for (i = 0; i < cmd_size; i++)
						if (!cmd[i])
							cmd[i] = ' ';
					cmd[cmd_size] = 0;
					sanitize_text(cmd);
					out[count].pid = pid;
					out[count].kind = process_kind(cmd);
					snprintf(out[count].command, sizeof(out[count].command), "%s", cmd);
					count++;
				}
				free(cmd);
			}
		}
		free(env);
	}
	closedir(dir);
	free(want);
	return count;
}

/* state, utime, stime and starttime of a /proc stat (or a thread's stat) */
static int read_stat_file(const char *path, char *state, unsigned long long *ticks,
			  unsigned long long *starttime)
{
	char buf[4096], *end, *copy, *tok, *save = NULL;
	unsigned long long utime = 0, stime = 0, start = 0;
	int fd, idx = 0, seen = 0;
	ssize_t got;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	got = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (got <= 0)
		return -1;
	buf[got] = 0;
	end = strrchr(buf, ')');
	if (!end)
		return -1;
	copy = strdup(end + 1);
	if (!copy)
		return -1;
	for (tok = strtok_r(copy, " \t\r\n", &save); tok;
	     tok = strtok_r(NULL, " \t\r\n", &save), idx++) {
		if (idx == 0) {
			*state = tok[0];
			seen |= 1;
		} else if (idx == 11) {
			utime = strtoull(tok, NULL, 10);
			seen |= 2;
		} else if (idx == 12) {
			stime = strtoull(tok, NULL, 10);
			seen |= 4;
		} else if (idx == 19) {
			start = strtoull(tok, NULL, 10);
			seen |= 8;
			break;
		}
	}
	free(copy);
	if (seen != 15)
		return -1;
	*ticks = utime + stime;
	*starttime = start;
	return 0;
}

static int read_proc_ticks(int pid, char *state, unsigned long long *ticks,
			   unsigned long long *starttime)
{
	char *path = format("%s/%d/stat", proc_root(), pid);
	int ret = read_stat_file(path, state, ticks, starttime);

	free(path);
	return ret;
}

static int read_thread_ticks(int pid, int tid, char *state, unsigned long long *ticks,
			     unsigned long long *starttime)
{
	char *path = format("%s/%d/task/%d/stat", proc_root(), pid, tid);
	int ret = read_stat_file(path, state, ticks, starttime);

	free(path);
	return ret;
}

static int trace_read_threads(struct traced *p)
{
	char *dirpath = format("%s/%d/task", proc_root(), p->pid);
	DIR *dir = opendir(dirpath);
	struct dirent *entry;
	int count = 0;

	free(dirpath);
	if (!dir)
		return 0;
	while ((entry = readdir(dir)) && count < TRACE_MAX_THREADS) {
		char state;
		unsigned long long ticks, starttime;
		int tid;

		if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
			continue;
		tid = atoi(entry->d_name);
		if (read_thread_ticks(p->pid, tid, &state, &ticks, &starttime))
			continue;
		p->threads[count].tid = tid;
		p->threads[count].state = state;
		p->threads[count].starttime = starttime;
		p->threads[count].ticks0 = ticks;
		p->threads[count].ticks = ticks;
		p->threads[count].ended = 0;
		count++;
	}
	closedir(dir);
	p->nr_threads = count;
	return count;
}

static void trace_snapshot_begin(struct traced *procs, int count)
{
	int i;

	for (i = 0; i < count; i++) {
		struct traced *p = &procs[i];

		p->have_stat = !read_proc_ticks(p->pid, &p->state, &p->ticks0,
						&p->starttime);
		p->ticks = p->ticks0;
		p->ended = 0;
		p->nr_threads = 0;
		if (p->have_stat)
			trace_read_threads(p);
	}
}

static void trace_snapshot_read_end(struct traced *procs, int count, int sampled)
{
	int i, t;

	if (!sampled)
		return;
	for (i = 0; i < count; i++) {
		struct traced *p = &procs[i];
		char state;
		unsigned long long ticks, starttime;

		if (!p->have_stat)
			continue;
		if (read_proc_ticks(p->pid, &state, &ticks, &starttime) ||
		    starttime != p->starttime) {
			p->ended = 1;
			continue;
		}
		p->state = state;
		p->ticks = ticks;
		for (t = 0; t < p->nr_threads; t++) {
			struct traced_thread *th = &p->threads[t];

			if (read_thread_ticks(p->pid, th->tid, &state, &ticks, &starttime) ||
			    starttime != th->starttime) {
				th->ended = 1;
				continue;
			}
			th->state = state;
			th->ticks = ticks;
		}
	}
}

static void warn_append(char *dst, size_t size, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

static void warn_append(char *dst, size_t size, const char *fmt, ...)
{
	size_t used = strlen(dst);
	va_list ap;
	int ret;

	if (used) {
		if (used + 2 >= size)
			return;
		dst[used++] = ';';
		dst[used++] = ' ';
	} else if (used + 1 >= size) {
		return;
	}
	va_start(ap, fmt);
	ret = vsnprintf(dst + used, size - used, fmt, ap);
	va_end(ap);
	(void)ret;
}

static void trace_state_warning(char *dst, size_t size, char state, int nr)
{
	if (state == 'D') {
		if (nr > 0)
			warn_append(dst, size, "thread %d stuck (state D)", nr);
		else
			warn_append(dst, size, "stuck (state D)");
	} else if (state == 'T') {
		if (nr > 0)
			warn_append(dst, size, "thread %d stopped (state T)", nr);
		else
			warn_append(dst, size, "stopped (state T)");
	}
}

static long trace_clk_tck(void)
{
	long clk = sysconf(_SC_CLK_TCK);

	return clk > 0 ? clk : 100;
}

static double cpu_percent(unsigned long long before, unsigned long long after,
			  double elapsed_ms, long clk)
{
	if (elapsed_ms <= 0 || after <= before || clk <= 0)
		return 0.0;
	return (double)(after - before) * 100000.0 / ((double)clk * elapsed_ms);
}

static void trace_snapshot_eval(struct traced *procs, int count, int sampled,
				double elapsed_ms)
{
	long clk = trace_clk_tck();
	int i, t;

	for (i = 0; i < count; i++) {
		struct traced *p = &procs[i];

		p->sampled = sampled && p->have_stat && !p->ended;
		p->warning[0] = 0;
		p->busy = p->stuck = 0;
		p->percent = 0.0;
		if (p->ended) {
			p->have_stat = 0;
			p->state = '?';
			p->ticks = p->ticks0 = 0;
			p->nr_threads = 0;
			p->sampled = 0;
			continue;
		}
		if (!p->have_stat)
			continue;
		if (sampled) {
			p->percent = cpu_percent(p->ticks0, p->ticks, elapsed_ms, clk);
			if (p->percent >= TRACE_BUSY_PERCENT) {
				p->busy = 1;
				warn_append(p->warning, sizeof(p->warning),
					    "burning CPU (%.1f%%)", p->percent);
			}
			if (p->state == 'D')
				p->stuck = 1;
			trace_state_warning(p->warning, sizeof(p->warning), p->state, 0);
		}
		for (t = 0; t < p->nr_threads; t++) {
			struct traced_thread *th = &p->threads[t];

			th->warning[0] = 0;
			th->busy = th->stuck = 0;
			th->percent = 0.0;
			if (!sampled)
				continue;
			if (th->ended) {
				th->state = '?';
				th->ticks = th->ticks0 = 0;
				continue;
			}
			th->percent = cpu_percent(th->ticks0, th->ticks, elapsed_ms, clk);
			if (th->percent >= TRACE_BUSY_PERCENT) {
				th->busy = 1;
				warn_append(th->warning, sizeof(th->warning),
					    "burning CPU (%.1f%%)", th->percent);
				warn_append(p->warning, sizeof(p->warning),
					    "thread %d burning CPU (%.1f%%)", th->tid,
					    th->percent);
			}
			if (th->state == 'D') {
				th->stuck = 1;
				warn_append(th->warning, sizeof(th->warning), "stuck (state D)");
				warn_append(p->warning, sizeof(p->warning),
					    "thread %d stuck (state D)", th->tid);
			} else if (th->state == 'T') {
				warn_append(th->warning, sizeof(th->warning), "stopped (state T)");
				warn_append(p->warning, sizeof(p->warning),
					    "thread %d stopped (state T)", th->tid);
			}
		}
	}
}

/* How long the doctor's watchdog check samples driver hosts, from
 * LSW_WATCHDOG_SAMPLE_MS (default 250 ms, 0 to 60000; 0 disables sampling).
 * -1 when the value is not a millisecond count. */
static int watchdog_sample_ms(void)
{
	const char *value = getenv("LSW_WATCHDOG_SAMPLE_MS");
	char *end;
	long parsed;

	if (!value || !*value)
		return TRACE_DEFAULT_SAMPLE_MS;
	errno = 0;
	parsed = strtol(value, &end, 10);
	if (errno || end == value || *end || parsed < 0 || parsed > TRACE_MAX_SAMPLE_MS)
		return -1;
	return (int)parsed;
}

/* The doctor check for driver hosts that spin or are stuck: the same sampling
 * and thresholds as bju trace, over a bounded window (250 ms by default). */
static int check_watchdog(char *detail, size_t size)
{
	struct traced *procs;
	struct timespec start, end, left;
	char found[512] = "";
	double elapsed_ms;
	int count, i, drivers = 0, sample_ms;

	procs = calloc(TRACE_MAX_PROCS, sizeof(*procs));
	if (!procs) {
		snprintf(detail, size, "out of memory");
		return CHECK_WARN;
	}
	count = trace_processes(prefix_path(), procs, TRACE_MAX_PROCS);
	for (i = 0; i < count; i++)
		if (!strcmp(procs[i].kind, "driver"))
			drivers++;
	if (!drivers) {
		snprintf(detail, size, "no driver host is running");
		free(procs);
		return CHECK_OK;
	}
	sample_ms = watchdog_sample_ms();
	if (sample_ms < 0) {
		snprintf(detail, size, "LSW_WATCHDOG_SAMPLE_MS is not a millisecond count from 0 to %d",
			 TRACE_MAX_SAMPLE_MS);
		free(procs);
		return CHECK_WARN;
	}
	if (!sample_ms) {
		snprintf(detail, size, "%d driver host%s, sampling is disabled (LSW_WATCHDOG_SAMPLE_MS=0)",
			 drivers, drivers == 1 ? "" : "s");
		free(procs);
		return CHECK_WARN;
	}
	clock_gettime(CLOCK_MONOTONIC, &start);
	trace_snapshot_begin(procs, count);
	left.tv_sec = sample_ms / 1000;
	left.tv_nsec = (long)(sample_ms % 1000) * 1000000;
	while (nanosleep(&left, &left) < 0 && errno == EINTR)
		;
	trace_snapshot_read_end(procs, count, 1);
	clock_gettime(CLOCK_MONOTONIC, &end);
	elapsed_ms = (end.tv_sec - start.tv_sec) * 1000.0 +
		     (end.tv_nsec - start.tv_nsec) / 1000000.0;
	trace_snapshot_eval(procs, count, 1, elapsed_ms);
	for (i = 0; i < count; i++) {
		struct traced *p = &procs[i];

		if (strcmp(p->kind, "driver") || !p->warning[0])
			continue;
		warn_append(found, sizeof(found), "driver host %d: %s", p->pid, p->warning);
	}
	if (found[0]) {
		snprintf(detail, size, "%s", found);
		free(procs);
		return CHECK_WARN;
	}
	snprintf(detail, size, "%d driver host%s, none spinning or stuck (%d ms sample)",
		 drivers, drivers == 1 ? "" : "s", sample_ms);
	free(procs);
	return CHECK_OK;
}

static void trace_log_read(const char *prefix, struct trace_log *log)
{
	char *buf, *p, *end;
	struct stat st;
	off_t start = 0;
	ssize_t got;
	size_t want;
	int fd, i, at_line_start = 0;

	memset(log, 0, sizeof(*log));
	log->path = lsw_session_log(prefix);
	if (!log->path)
		log->path = strdup("");
	if (!log->path)
		return;
	{
		int dirfd = lsw_session_dir_fd(0);
		const char *base = strrchr(log->path, '/');

		if (dirfd < 0)
			return;
		base = base ? base + 1 : log->path;
		fd = openat(dirfd, base, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
		close(dirfd);
	}
	if (fd < 0)
		return;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid()) {
		close(fd);
		return;
	}
	log->present = 1;
	if (st.st_size <= 0) {
		close(fd);
		return;
	}
	if (st.st_size > TRACE_LOG_TAIL) {
		start = st.st_size - TRACE_LOG_TAIL;
		log->truncated = 1;
		want = TRACE_LOG_TAIL;
	} else {
		want = st.st_size;
	}
	buf = malloc(want + 1);
	if (!buf) {
		close(fd);
		return;
	}
	do
		got = pread(fd, buf, want, start);
	while (got < 0 && errno == EINTR);
	if (start > 0 && got > 0) {
		char prev;
		ssize_t n;

		do
			n = pread(fd, &prev, 1, start - 1);
		while (n < 0 && errno == EINTR);
		at_line_start = n == 1 && prev == '\n';
	}
	close(fd);
	if (got <= 0) {
		free(buf);
		return;
	}
	for (ssize_t b = 0; b < got; b++)
		if (!buf[b])
			buf[b] = '?';
	buf[got] = 0;
	{
		char *lines[TRACE_LOG_LINES] = {0};
		int line_count = 0;

		p = buf;
		end = buf + got;
		if (start > 0 && !at_line_start) {
			char *nl = memchr(p, '\n', (size_t)(end - p));

			if (nl)
				p = nl + 1;
		}
		while (p < end) {
			char *nl = memchr(p, '\n', (size_t)(end - p));
			size_t len = nl ? (size_t)(nl - p) : (size_t)(end - p);

			if (len && p[len - 1] == '\r')
				len--;
			if (len) {
				char *line;

				if (len > TRACE_LOG_LINE) {
					len = TRACE_LOG_LINE;
					log->truncated = 1;
				}
				line = malloc(len + 1);
				if (line) {
					memcpy(line, p, len);
					line[len] = 0;
					sanitize_text(line);
					if (line_count == TRACE_LOG_LINES) {
						free(lines[0]);
						memmove(lines, lines + 1,
							(TRACE_LOG_LINES - 1) * sizeof(*lines));
						line_count--;
						log->truncated = 1;
					}
					lines[line_count++] = line;
				}
			}
			if (!nl)
				break;
			p = nl + 1;
		}
		for (i = 0; i < line_count; i++)
			log->lines[i] = lines[i];
		log->count = line_count;
	}
	free(buf);
}

static void trace_log_free(struct trace_log *log)
{
	int i;

	free(log->path);
	for (i = 0; i < log->count; i++)
		free(log->lines[i]);
}

static void trace_messages(const char *text, int json)
{
	char *copy = strdup(text ? text : ""), *line, *save = NULL;
	int any = 0, first = 1;

	if (json)
		fputs("[", stdout);
	for (line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		if (!strstr(line, "lsw") && !strstr(line, "LSW"))
			continue;
		any = 1;
		if (json) {
			if (!first)
				fputc(',', stdout);
			json_string(stdout, line);
			first = 0;
		} else {
			printf("  %s\n", line);
		}
	}
	if (json)
		fputs("]", stdout);
	else if (!any)
		printf("  (none)\n");
	free(copy);
}

/* What the prefix is doing, or a program with the tracing channels. */
static int trace_command(int argc, char **argv)
{
	const char *prefix = prefix_path(), *channels = NULL;
	struct traced *procs;
	struct trace_log log;
	char *dmesg;
	int json = 0, status = 0, count, i, sample_ms = -1, sampled = 0;
	double elapsed_ms = 0.0;

	for (i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--json")) {
			json = 1;
		} else if (!strcmp(argv[i], "--channels") && i + 1 < argc) {
			channels = argv[++i];
		} else if (!strcmp(argv[i], "--sample") && i + 1 < argc) {
			char *end;
			long value;

			errno = 0;
			value = strtol(argv[++i], &end, 10);
			if (errno || *end || value < 0 || value > TRACE_MAX_SAMPLE_MS)
				return USAGE_ERROR;
			sample_ms = (int)value;
		} else if (!strcmp(argv[i], "--")) {
			if (i + 1 >= argc)
				return USAGE_ERROR;
			if (channels)
				setenv("WINEDEBUG", channels, 1);
			else if (!getenv("WINEDEBUG"))
				setenv("WINEDEBUG", "+err,+warn,+fixme", 1);
			exec_wine(argv + i + 1);
		} else {
			return USAGE_ERROR;
		}
	}
	if (channels)
		return USAGE_ERROR;

	procs = calloc(TRACE_MAX_PROCS, sizeof(*procs));
	if (!procs)
		die("out of memory");
	count = trace_processes(prefix, procs, TRACE_MAX_PROCS);
	if (sample_ms < 0) {
		int has_driver = 0;

		for (i = 0; i < count; i++)
			if (!strcmp(procs[i].kind, "driver"))
				has_driver = 1;
		sample_ms = has_driver ? TRACE_DEFAULT_SAMPLE_MS : 0;
	}
	{
		struct timespec start, end;
		int do_sample = sample_ms > 0 && count > 0;

		clock_gettime(CLOCK_MONOTONIC, &start);
		trace_snapshot_begin(procs, count);
		if (do_sample) {
			struct timespec left = {
				.tv_sec = sample_ms / 1000,
				.tv_nsec = (long)(sample_ms % 1000) * 1000000,
			};

			while (nanosleep(&left, &left) < 0 && errno == EINTR)
				;
		}
		trace_snapshot_read_end(procs, count, do_sample);
		clock_gettime(CLOCK_MONOTONIC, &end);
		if (do_sample) {
			elapsed_ms = (end.tv_sec - start.tv_sec) * 1000.0 +
				     (end.tv_nsec - start.tv_nsec) / 1000000.0;
			sampled = 1;
		}
	}
	trace_snapshot_eval(procs, count, sampled, elapsed_ms);
	trace_log_read(prefix, &log);
	dmesg = capture_tool((char *[]){ "dmesg", "--level=err,warn", NULL }, &status);
	if (capture_timed_out)
		fprintf(stderr, "bju: dmesg did not answer within %d s\n", capture_timeout_used);

	if (json) {
		printf("{\"prefix\":");
		json_string(stdout, prefix);
		printf(",\"module\":%s,\"sample_ms\":%d,\"log\":{\"path\":",
		       access("/dev/lsw", F_OK) == 0 ? "true" : "false", sample_ms);
		json_string(stdout, log.path);
		printf(",\"present\":%s,\"truncated\":%s,\"tail\":[",
		       log.present ? "true" : "false", log.truncated ? "true" : "false");
		for (i = 0; i < log.count; i++) {
			if (i)
				fputc(',', stdout);
			json_string(stdout, log.lines[i]);
		}
		printf("]},\"processes\":[");
		for (i = 0; i < count; i++) {
			struct traced *p = &procs[i];

			if (i)
				fputc(',', stdout);
			printf("{\"pid\":%d,\"kind\":", p->pid);
			json_string(stdout, p->kind);
			printf(",\"state\":\"%c\",\"cpu_ms\":%llu,\"cpu_percent\":%.1f,"
			       "\"busy\":%s,\"stuck\":%s,\"sampled\":%s,\"warning\":",
			       p->have_stat ? p->state : '?',
			       p->have_stat ? p->ticks * 1000ull / (unsigned long long)trace_clk_tck() : 0,
			       p->percent, p->busy ? "true" : "false",
			       p->stuck ? "true" : "false", p->sampled ? "true" : "false");
			json_string(stdout, p->warning);
			printf(",\"threads\":[");
			for (int t = 0; t < p->nr_threads; t++) {
				struct traced_thread *th = &p->threads[t];

				if (t)
					fputc(',', stdout);
				printf("{\"tid\":%d,\"state\":\"%c\",\"cpu_ms\":%llu,"
				       "\"cpu_percent\":%.1f,\"busy\":%s,\"stuck\":%s,"
				       "\"warning\":",
				       th->tid, th->state,
				       th->ticks * 1000ull / (unsigned long long)trace_clk_tck(),
				       th->percent, th->busy ? "true" : "false",
				       th->stuck ? "true" : "false");
				json_string(stdout, th->warning);
				fputc('}', stdout);
			}
			printf("],\"command\":");
			json_string(stdout, p->command);
			fputc('}', stdout);
		}
		printf("],\"messages\":");
		trace_messages(status == 0 ? dmesg : "", 1);
		printf("}\n");
	} else {
		printf("prefix:   %s\n", prefix);
		printf("module:   %s\n", access("/dev/lsw", F_OK) == 0 ? "/dev/lsw" :
		       "no /dev/lsw; programs run with ntsync or wineserver");
		printf("driver log: %s%s\n", log.path && *log.path ? log.path : "(none)",
		       log.truncated ? " (truncated)" : "");
		if (!log.present)
			printf("  (no session log)\n");
		else if (!log.count)
			printf("  (empty)\n");
		else
			for (i = 0; i < log.count; i++)
				printf("  %s\n", log.lines[i]);
		if (sampled)
			printf("sample:   %d ms\n", sample_ms);
		printf("processes:\n");
		for (i = 0; i < count; i++) {
			struct traced *p = &procs[i];

			printf("  %d %-8s %c %s\n", p->pid, p->kind,
			       p->have_stat ? p->state : '?', p->command);
			if (p->sampled)
				printf("    cpu %.1f%%%s\n", p->percent,
				       p->nr_threads ? "" : " (process)");
			for (int t = 0; t < p->nr_threads; t++) {
				if (p->sampled)
					printf("    thread %d: state %c, cpu %.1f%%%s\n",
					       p->threads[t].tid, p->threads[t].state,
					       p->threads[t].percent,
					       p->threads[t].warning[0] ? ", warning" : "");
				else
					printf("    thread %d: state %c\n",
					       p->threads[t].tid, p->threads[t].state);
			}
			if (p->warning[0])
				printf("    warning: %s\n", p->warning);
		}
		if (!count)
			printf("  (none)\n");
		printf("kernel messages for bju:\n");
		if (status == 0)
			trace_messages(dmesg, 0);
		else
			printf("  (dmesg is not readable)\n");
	}
	trace_log_free(&log);
	free(dmesg);
	free(procs);
	return OK;
}

int main(int argc, char **argv)
{
	struct pe pe;
	const char *cmd;

	root = getenv("LSW_ROOT");
	if (!root || !*root)
		root = LSW_ROOT;

	if (argc < 2) {
		usage(stderr);
		return 2;
	}
	cmd = argv[1];

	/* from the kernel, which has looked at the headers already */
	if (!strcmp(cmd, "--exe") && argc > 2)
		exec_wine(argv + 2);
	if (!strcmp(cmd, "--dll") && argc > 2)
		run_dll(argv[2], argv + 3);

	if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help")) {
		usage(stdout);
		return 0;
	}
	if (!strcmp(cmd, "--version")) {
		puts("bju " LSW_VERSION);
		return 0;
	}
	if (!strcmp(cmd, "status"))
		return status();
	if (!strcmp(cmd, "version"))
		return version_command();
	if (!strcmp(cmd, "list"))
		return argc > 2 ? USAGE_ERROR : list_command();
	if (!strcmp(cmd, "create")) {
		const char *name = NULL, *winver = NULL;
		int i;

		for (i = 2; i < argc; i++) {
			if (!strcmp(argv[i], "--winver") && i + 1 < argc) {
				winver = argv[++i];
			} else if (!name) {
				name = argv[i];
			} else {
				break;
			}
		}
		if (!name || i != argc) {
			usage(stderr);
			return USAGE_ERROR;
		}
		return create_command(name, winver);
	}
	if (!strcmp(cmd, "remove")) {
		const char *name = NULL;
		int force = 0, i;

		for (i = 2; i < argc; i++)
			if (!strcmp(argv[i], "--force"))
				force = 1;
			else if (!name)
				name = argv[i];
			else
				break;
		if (!name || i != argc) {
			usage(stderr);
			return USAGE_ERROR;
		}
		return remove_command(name, force);
	}
	if (!strcmp(cmd, "default")) {
		if (argc == 2) {
			printf("%s\n", default_prefix_name());
			return OK;
		}
		if (argc > 3 || !valid_prefix_name(argv[2]))
			return USAGE_ERROR;
		if (!prefix_exists(argv[2])) {
			fprintf(stderr, "bju: there is no %s\n", argv[2]);
			return NOT_FOUND;
		}
		return config_command(3, (char *[]){ "set", "general.default_prefix", argv[2] });
	}
	if (!strcmp(cmd, "export")) {
		if (argc != 4)
			return USAGE_ERROR;
		return export_command(argv[2], argv[3]);
	}
	if (!strcmp(cmd, "import")) {
		const char *file = NULL, *name = NULL, *winver = NULL;
		int i;

		for (i = 2; i < argc; i++) {
			if (!strcmp(argv[i], "--winver") && i + 1 < argc) {
				winver = argv[++i];
			} else if (!file) {
				file = argv[i];
			} else if (!name) {
				name = argv[i];
			} else {
				break;
			}
		}
		if (!file || !name || i != argc) {
			usage(stderr);
			return USAGE_ERROR;
		}
		return import_command(file, name, winver);
	}
	if (!strcmp(cmd, "mounts"))
		return argc > 2 ? USAGE_ERROR : mounts_command();
	if (!strcmp(cmd, "path"))
		return path_command(argc - 2, argv + 2);
	if (!strcmp(cmd, "install"))
		return install_command(argc - 2, argv + 2);
	if (!strcmp(cmd, "update")) {
		if (argc == 3 && !strcmp(argv[2], "--check"))
			return update_command(1, NULL);
		if (argc == 4 && !strcmp(argv[2], "--version"))
			return update_command(0, argv[3]);
		if (argc != 2)
			return USAGE_ERROR;
		return update_command(0, NULL);
	}
	/* only "net status" is ours; net.exe and its stop/start are Windows' */
	if (!strcmp(cmd, "net") && argc > 2 && !strcmp(argv[2], "status"))
		return net_command(argc - 2, argv + 2);
	if (!strcmp(cmd, "usb"))
		return usb_command(argc - 2, argv + 2);
	if (!strcmp(cmd, "config"))
		return config_command(argc - 2, argv + 2);
	if (!strcmp(cmd, "session"))
		return session_command(argc - 2, argv + 2);
	if (!strcmp(cmd, "doctor")) {
		if (argc == 3 && !strcmp(argv[2], "--json"))
			return doctor_command(1);
		if (argc != 2)
			return USAGE_ERROR;
		return doctor_command(0);
	}
	if (!strcmp(cmd, "service"))
		return service_command(argc - 2, argv + 2);
	if (!strcmp(cmd, "trace"))
		return trace_command(argc - 2, argv + 2);
	if (!strcmp(cmd, "wine")) {
		if (argc < 3)
			die("what should wine run?");
		exec_wine(argv + 2);
	}
	if (!strcmp(cmd, "kill"))
		exec_wineserver("-k");
	if (!strcmp(cmd, "proton"))
		return steam_proton(argv + 2);
	if (!strcmp(cmd, "steam"))
		return steam_command(argv + 2);
	if (!strcmp(cmd, "windows-setup"))
		return windows_setup(argv + 2);
	if (cmd[0] == '-') {
		usage(stderr);
		return 2;
	}

	/* not here, but it may be one of the programs in the prefix, e.g. cmd */
	if (access(cmd, F_OK) && !strchr(cmd, '/'))
		exec_wine(argv + 1);
	if (!read_pe(cmd, &pe)) {
		if (is_package(cmd)) {
			char *start[] = {"start", "/wait", "/unix", argv[1], NULL};

			exec_wine(start);
		}
		if (is_script(cmd))
			exec_wine(argv + 1);
		die("%s is not a Windows program", cmd);
	}
	if (pe.characteristics & DLL_CHARACTERISTIC)
		run_dll(cmd, argv + 2);
	exec_wine(argv + 1);
}
