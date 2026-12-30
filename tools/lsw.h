/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef LSW_TOOL_H
#define LSW_TOOL_H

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

#endif
