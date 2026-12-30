// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * EasyAntiCheat and BattlEye have clients for Linux, which their makers
 * distribute through Steam as "Proton EasyAntiCheat Runtime" and "Proton
 * BattlEye Runtime".  Wine loads them in place of the Windows clients if two
 * environment variables say where they are.  Whether a game accepts them is up
 * to its developer.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lsw.h"

struct anticheat anticheats[] = {
	{ "EasyAntiCheat", "PROTON_EAC_RUNTIME", "v2/lib64", "easyanticheat", "eac_runtime", 1826330 },
	{ "BattlEye", "PROTON_BATTLEYE_RUNTIME", "v1/lib64/wine", "battleye", "battleye_runtime", 1161040 },
	{ 0 }
};

static char *check(const struct anticheat *ac, char *dir)
{
	char *inside = format("%s/%s", dir, ac->layout);
	int ok = !access(inside, F_OK);

	free(inside);
	if (ok)
		return dir;
	free(dir);
	return NULL;
}

static int visit_directory(char *path, steam_visitor visit, void *arg)
{
	DIR *dir = opendir(path);
	struct dirent *e;
	char *name;
	int ret = 0;

	while (dir && !ret && (e = readdir(dir))) {
		if (e->d_name[0] == '.')
			continue;
		name = format("%s/%s", path, e->d_name);
		ret = visit(name, e->d_name, arg);
		free(name);
	}
	if (dir)
		closedir(dir);
	free(path);
	return ret;
}

/*
 * Steam lists its libraries in libraryfolders.vdf, one line each:
 *	"path"		"/mnt/games/SteamLibrary"
 */
static int visit_steam(const char *steam, steam_visitor visit, void *arg)
{
	char *name = format("%s/steamapps/libraryfolders.vdf", steam), *line = NULL, *p, *to;
	int ret = visit_directory(format("%s/steamapps/common", steam), visit, arg);
	FILE *f = ret ? NULL : fopen(name, "re");
	size_t size = 0;

	free(name);
	while (f && !ret && getline(&line, &size, f) > 0) {
		p = line + strspn(line, " \t");
		if (strncmp(p, "\"path\"", 6))
			continue;
		p += 6;
		p += strspn(p, " \t");
		if (*p++ != '"')
			continue;
		for (name = to = p; *p && *p != '"'; p++) {
			if (*p == '\\' && p[1])
				p++;
			*to++ = *p;
		}
		*to = 0;
		ret = visit_directory(format("%s/steamapps/common", name), visit, arg);
	}
	free(line);
	if (f)
		fclose(f);
	return ret ? ret : visit_directory(format("%s/compatibilitytools.d", steam), visit, arg);
}

int visit_steam_apps(steam_visitor visit, void *arg)
{
	static const char *const steam[] = {
		".steam/steam", ".steam/root", ".local/share/Steam",
		".var/app/com.valvesoftware.Steam/.local/share/Steam",
		".var/app/com.valvesoftware.Steam/data/Steam",
		"snap/steam/common/.local/share/Steam",
	};
	const char *home = getenv("HOME");
	size_t i;
	char *dir;
	int ret = 0;

	for (i = 0; home && *home == '/' && !ret && i < sizeof(steam) / sizeof(*steam); i++) {
		dir = format("%s/%s", home, steam[i]);
		ret = visit_steam(dir, visit, arg);
		free(dir);
	}
	return ret ? ret : visit_directory(format("/usr/share/steam/compatibilitytools.d"), visit, arg);
}

struct search {
	const struct anticheat *ac;
	char *found;
};

static int look_at_runtime(const char *dir, const char *name, void *arg)
{
	struct search *search = arg;

	if (strcasestr(name, search->ac->steam_name) && strcasestr(name, "runtime"))
		search->found = check(search->ac, format("%s", dir));
	return search->found != NULL;
}

/* Returns the directory of a runtime, or NULL if it is not installed. */
char *find_anticheat(const struct anticheat *ac)
{
	/* these launchers keep copies of their own */
	static const char *const other[] = {
		".local/share/lutris/runtime",
		".config/heroic/tools/runtimes",
		".var/app/com.heroicgameslauncher.hgl/config/heroic/tools/runtimes",
	};
	const char *home = getenv(ac->variable);
	struct search search = { ac, NULL };
	size_t i;

	if (home)
		return *home ? check(ac, format("%s", home)) : NULL;
	home = getenv("HOME");
	if (!home || *home != '/')
		return NULL;
	visit_steam_apps(look_at_runtime, &search);
	for (i = 0; !search.found && i < sizeof(other) / sizeof(*other); i++)
		search.found = check(ac, format("%s/%s/%s", home, other[i], ac->other_name));
	return search.found;
}
