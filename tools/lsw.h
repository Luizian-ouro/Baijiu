/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef LSW_TOOL_H
#define LSW_TOOL_H

#include <stdint.h>

/* the network interfaces that belong to LSW are named so */
#define PREFIX	"lsw"

struct anticheat {
	const char *name;
	const char *variable;	/* tells Wine where the runtime is */
	const char *layout;	/* a directory that the runtime contains */
	const char *steam_name;	/* part of its directory's name in Steam */
	const char *other_name;	/* its directory's name elsewhere */
	unsigned int steam_app;
};
extern struct anticheat anticheats[];

char *find_anticheat(const struct anticheat *ac);

/* call @visit for each directory of a game or tool, until it does not return 0 */
typedef int (*steam_visitor)(const char *dir, const char *name, void *arg);
int visit_steam_apps(steam_visitor visit, void *arg);

int steam_proton(char **args);
int steam_command(char **args);
char *find_proton(void);

int windows_setup(char **args);
void refresh_windows_files(void);
char *windows_files_summary(void);

const char *setup_nvidia(const char *prefix);
char *nvidia_summary(void);

const char *lsw_root(void);
const char *prefix_path(void);
char *format(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void make_dirs(const char *path);
void exec_wine(char **args) __attribute__((noreturn));
void exec_wineserver(const char *option) __attribute__((noreturn));

/* What the launcher and lsw-session say to each other; see lsw-session.c. */
enum lsw_session_op {
	LSW_SESSION_PING = 1,
	LSW_SESSION_CLIENT_ADD = 2,
	LSW_SESSION_CLIENT_DEL = 3,
	LSW_SESSION_STOP = 4,
	LSW_SESSION_EXEC = 5,
};

#define LSW_SESSION_FDS	0x1	/* three file descriptors follow, with EXEC */
#define LSW_SESSION_MAX	32	/* of one message, without the payload of EXEC */

struct lsw_session_msg {
	uint8_t op;
	uint8_t pad[3];
	uint32_t flags;		/* LSW_SESSION_FDS */
	uint64_t value;		/* reply: client count, or the wait status of EXEC */
	uint64_t arg[2];	/* EXEC: argc, and the size of the arguments that follow */
};

/* where the session of a prefix keeps its socket, pid file and log */
char *lsw_session_dir(void);
char *lsw_session_socket(const char *prefix);
char *lsw_session_pidfile(const char *prefix);
char *lsw_session_log(const char *prefix);
int lsw_session_dir_fd(int create);

#endif
