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

/* @library is a directory that contains "steamapps" */
static char *search_library(const struct anticheat *ac, const char *library)
{
	char *common = format("%s/steamapps/common", library), *found = NULL;
	DIR *dir = opendir(common);
	struct dirent *e;

	while (dir && !found && (e = readdir(dir)))
		if (strcasestr(e->d_name, ac->steam_name) && strcasestr(e->d_name, "runtime"))
			found = check(ac, format("%s/%s", common, e->d_name));
	if (dir)
		closedir(dir);
	free(common);
	return found;
}

/*
 * Steam lists its libraries in libraryfolders.vdf, one line each:
 *	"path"		"/mnt/games/SteamLibrary"
 */
static char *search_steam(const struct anticheat *ac, const char *steam)
{
	char *name = format("%s/steamapps/libraryfolders.vdf", steam);
	char *found = search_library(ac, steam), *line = NULL, *p, *to;
	FILE *f = found ? NULL : fopen(name, "re");
	size_t size = 0;

	free(name);
	while (f && !found && getline(&line, &size, f) > 0) {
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
		found = search_library(ac, name);
	}
	free(line);
	if (f)
		fclose(f);
	return found;
}

/* Returns the directory of a runtime, or NULL if it is not installed. */
char *find_anticheat(const struct anticheat *ac)
{
	static const char *const steam[] = {
		".steam/steam", ".steam/root", ".local/share/Steam",
		".var/app/com.valvesoftware.Steam/.local/share/Steam",
		".var/app/com.valvesoftware.Steam/data/Steam",
		"snap/steam/common/.local/share/Steam",
	};
	/* these launchers keep copies of their own */
	static const char *const other[] = {
		".local/share/lutris/runtime",
		".config/heroic/tools/runtimes",
		".var/app/com.heroicgameslauncher.hgl/config/heroic/tools/runtimes",
	};
	const char *home = getenv(ac->variable);
	char *found = NULL, *dir;
	size_t i;

	if (home)
		return *home ? check(ac, format("%s", home)) : NULL;
	home = getenv("HOME");
	if (!home || *home != '/')
		return NULL;
	for (i = 0; !found && i < sizeof(steam) / sizeof(*steam); i++) {
		dir = format("%s/%s", home, steam[i]);
		found = search_steam(ac, dir);
		free(dir);
	}
	for (i = 0; !found && i < sizeof(other) / sizeof(*other); i++)
		found = check(ac, format("%s/%s/%s", home, other[i], ac->other_name));
	return found;
}
