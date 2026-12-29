/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef LSW_TOOL_H
#define LSW_TOOL_H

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
char *format(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
