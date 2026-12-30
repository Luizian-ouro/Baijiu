// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * LSW as a compatibility tool of Steam
 *
 * Steam starts Windows games with a "compatibility tool", which is a directory
 * with two descriptions and a program that is run as
 *
 *	proton <verb> <program> <arguments>
 *
 * "lsw steam install" makes such a directory, whose program calls "lsw proton".
 * Lutris and Heroic start games in the same way.
 *
 * Games talk to Steam through steamclient.dll. The bridge between that and
 * the Linux client is a part of Proton, and its licence is that of the Steamworks
 * SDK, so LSW comes without it and uses the one of an installed Proton.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "lsw.h"
#include "steam-games.h"

/* the version that our Wine is based on; the bridge should be from the same */
#define PROTON_VERSION 11

#define MAX_ARGUMENTS 1024	/* of those that Steam adds */
#define BRIDGE "files/lib/wine/x86_64-unix/lsteamclient.so"

/* parts of Proton that are used, if they are there */
static const char *const bridge_files[] = {
	"x86_64-unix/lsteamclient.so",
	"x86_64-windows/lsteamclient.dll",
	"i386-windows/lsteamclient.dll",
	"x86_64-windows/steam.exe",
	"x86_64-unix/vrclient.so",
	"x86_64-unix/vrclient_x64.so",
	"x86_64-windows/vrclient_x64.dll",
	"i386-windows/vrclient.dll",
	"x86_64-unix/wineopenxr.so",
	"x86_64-windows/wineopenxr.dll",
};

struct proton {
	char *dir;
	int version;
	long long time;
};

/* 0 if it is not the name of a version, as in "1782266460 proton-11.0-1" */
static int read_version(const char *dir, long long *time)
{
	char *name = format("%s/version", dir), line[256] = "", *p;
	FILE *f = fopen(name, "re");
	int version = 0;

	free(name);
	if (!f)
		return 0;
	if (fgets(line, sizeof(line), f)) {
		*time = strtoll(line, &p, 10);
		while (*p && !isdigit((unsigned char)*p))
			p++;
		version = atoi(p);
	}
	fclose(f);
	return version;
}

/* the same version is best, then a later one */
static int rank(int version)
{
	if (version == PROTON_VERSION)
		return 1000;
	return version > PROTON_VERSION ? 500 - version : version;
}

static int look_at_proton(const char *dir, const char *name, void *arg)
{
	struct proton *best = arg;
	long long time = 0;
	int version;
	char *file;

	(void)name;
	file = format("%s/" BRIDGE, dir);
	if (!access(file, R_OK) && (version = read_version(dir, &time)) &&
	    (!best->dir || rank(version) > rank(best->version) ||
	     (version == best->version && time > best->time))) {
		free(best->dir);
		best->dir = format("%s", dir);
		best->version = version;
		best->time = time;
	}
	free(file);
	return 0;
}

/* Returns the directory of the Proton whose bridge to Steam is used, or NULL. */
char *find_proton(void)
{
	const char *chosen = getenv("LSW_PROTON");
	struct proton best = { 0 };

	if (chosen && *chosen)
		look_at_proton(chosen, chosen, &best);
	else
		visit_steam_apps(look_at_proton, &best);
	return best.dir;
}

/* Several games may do this at the same time. */
static void make_link(const char *target, const char *name)
{
	char old[PATH_MAX], *new;
	ssize_t n = readlink(name, old, sizeof(old) - 1);

	if (n > 0) {
		old[n] = 0;
		if (!strcmp(old, target))
			return;
	}
	new = format("%s.%d", name, (int)getpid());
	unlink(new);
	if (symlink(target, new) || rename(new, name)) {
		fprintf(stderr, "lsw: cannot create %s: %s\n", name, strerror(errno));
		unlink(new);
	}
	free(new);
}

/* Wine gets a directory with only the parts that it lacks. */
static int set_bridge(const char *data)
{
	static const char *const dirs[] = { "x86_64-unix", "x86_64-windows", "i386-windows" };
	const char *old = getenv("WINEDLLPATH");
	char *proton = find_proton(), *from, *to, *own;
	size_t i;

	if (!proton)
		return 0;
	own = format("%s/lsw", data);
	for (i = 0; i < sizeof(dirs) / sizeof(*dirs); i++)
		make_dirs(format("%s/%s", own, dirs[i]));
	for (i = 0; i < sizeof(bridge_files) / sizeof(*bridge_files); i++) {
		from = format("%s/files/lib/wine/%s", proton, bridge_files[i]);
		to = format("%s/%s", own, bridge_files[i]);
		if (!access(from, R_OK))
			make_link(from, to);
		else
			unlink(to);
	}
	setenv("WINEDLLPATH", old && *old ? format("%s:%s", own, old) : own, 1);
	return 1;
}

/* Copy a file unless it is there already. */
static void copy_file(const char *from, const char *to)
{
	struct stat st, old;
	struct timespec times[2];
	char buf[65536], *new;
	int in = open(from, O_RDONLY | O_CLOEXEC), out;
	ssize_t n = 0;

	if (in < 0)
		return;
	if (fstat(in, &st) || (!stat(to, &old) && old.st_size == st.st_size && old.st_mtime == st.st_mtime)) {
		close(in);
		return;
	}
	new = format("%s.%d", to, (int)getpid());
	out = open(new, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
	while (out >= 0 && (n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n) {
			n = -1;
			break;
		}
	times[0] = st.st_atim;
	times[1] = st.st_mtim;
	if (out < 0 || n < 0 || futimens(out, times) || rename(new, to)) {
		fprintf(stderr, "lsw: cannot copy %s: %s\n", from, strerror(errno));
		unlink(new);
	}
	if (out >= 0)
		close(out);
	close(in);
	free(new);
}

/* The Windows client, or what games look at of it; Steam for Linux brings it along. */
static void copy_client(const char *prefix)
{
	static const char *const files[][2] = {
		{ "steamclient.dll", "steamclient.dll" },
		{ "steamclient64.dll", "steamclient64.dll" },
		{ "GameOverlayRenderer64.dll", "GameOverlayRenderer64.dll" },
		{ "SteamService.exe", "steam.exe" },
		{ "Steam.dll", "Steam.dll" },
	};
	const char *steam = getenv("STEAM_COMPAT_CLIENT_INSTALL_PATH");
	char *dir = format("%s/drive_c/Program Files (x86)/Steam", prefix);
	size_t i;

	if (!steam || !*steam)
		return;
	make_dirs(dir);
	for (i = 0; i < sizeof(files) / sizeof(*files); i++)
		copy_file(format("%s/legacycompat/%s", steam, files[i][0]), format("%s/%s", dir, files[i][1]));
}

/*
 * The library that the game is in gets the drive S:, as in Proton: some games
 * don't get along with long paths, or look at the size and free space of the drive.
 */
static void set_game_drive(const char *prefix)
{
	const char *game = getenv("STEAM_COMPAT_INSTALL_PATH"), *p = getenv("STEAM_COMPAT_LIBRARY_PATHS");
	char *devices = format("%s/dosdevices", prefix), *drive = format("%s/s:", devices);
	char library[PATH_MAX], real[PATH_MAX], *name;
	size_t len = 0, n;

	/* Wine does this for a new prefix, but not if there is a directory already */
	if (!mkdir(devices, 0777)) {
		mkdir(format("%s/drive_c", prefix), 0777);
		make_link("../drive_c", format("%s/c:", devices));
		make_link("/", format("%s/z:", devices));
	}
	for (; game && p && *p; p += n + strspn(p + n, ":")) {
		n = strcspn(p, ":");
		if (n <= len || n >= sizeof(library) || strncmp(p, game, n) || (game[n] && game[n] != '/' && p[n - 1] != '/'))
			continue;
		memcpy(library, p, n);
		library[len = n] = 0;
	}
	if (!len || !realpath(library, real)) {
		unlink(drive);
		return;
	}
	/* where games may put files next to those of Steam */
	name = strrchr(real, '/');
	if (name && name != real && !strcmp(name, "/steamapps")) {
		*name = 0;
		if (access(real, W_OK))
			*name = '/';
	}
	make_link(real, drive);
}

/* what the options of Proton mean here */
static const struct option {
	const char *name;
	const char *variable;		/* that people set for Proton */
	const char *wine_variable;	/* and what it becomes */
	const char *value;
	const char *override;
} options[] = {
	{ "wined3d",		"PROTON_USE_WINED3D",		"LSW_WINED3D", "1", NULL },
	{ "wined3d",		"PROTON_USE_WINED3D11",		"LSW_WINED3D", "1", NULL },
	{ "nod3d11",		"PROTON_NO_D3D11",		NULL, NULL, "d3d11=" },
	{ "nod3d10",		"PROTON_NO_D3D10",		NULL, NULL, "d3d10_1,d3d10,dxgi=" },
	{ "noforcelgadd",	NULL,				"WINE_LARGE_ADDRESS_AWARE", "0", NULL },
	{ "forcelgadd",		"PROTON_FORCE_LARGE_ADDRESS_AWARE", "WINE_LARGE_ADDRESS_AWARE", "1", NULL },
	{ "oldglstr",		"PROTON_OLD_GL_STRING",		"MESA_EXTENSION_MAX_YEAR", "2003", NULL },
	{ "oldglstr",		"PROTON_OLD_GL_STRING",		"__GL_ExtensionStringVersion", "17700", NULL },
	{ "hidenvgpu",		"PROTON_HIDE_NVIDIA_GPU",	"WINE_HIDE_NVIDIA_GPU", "1", NULL },
	{ "hidevggpu",		"PROTON_HIDE_VANGOGH_GPU",	"WINE_HIDE_VANGOGH_GPU", "1", NULL },
	{ "hideintelgpu",	"PROTON_HIDE_INTEL_GPU",	"WINE_HIDE_INTEL_GPU", "1", NULL },
	{ "hideapu",		"PROTON_HIDE_APU",		"WINE_HIDE_APU", "1", NULL },
	{ "forcenvapi",		"PROTON_FORCE_NVAPI",		"LSW_NVAPI", "1", NULL },
	{ "disablenvapi",	"PROTON_DISABLE_NVAPI",		"LSW_NVAPI", "0", NULL },
	{ "heapdelayfree",	"PROTON_HEAP_DELAY_FREE",	"WINE_HEAP_DELAY_FREE", "1", NULL },
	{ "heapzeromemory",	"PROTON_HEAP_ZERO_MEMORY",	"WINE_HEAP_ZERO_MEMORY", "1", NULL },
	{ "heaptopdown",	NULL,				"WINE_HEAP_TOP_DOWN", "1", NULL },
	{ "nomfdxgiman",	NULL,				"WINE_DO_NOT_CREATE_DXGI_DEVICE_MANAGER", "1", NULL },
	{ "noopwr",		NULL,				"WINE_DISABLE_VULKAN_OPWR", "1", NULL },
	{ "nohardwarescheduling", NULL,				"WINE_DISABLE_HARDWARE_SCHEDULING", "1", NULL },
	{ "fnad3d11",		NULL,				"FNA3D_FORCE_DRIVER", "D3D11", NULL },
	{ "vkd3dfl12",		NULL,				"VKD3D_FEATURE_LEVEL", "12_0", NULL },
	{ "vkd3dbindlesstb",	NULL,				"VKD3D_CONFIG", "force_bindless_texel_buffer", NULL },
	{ "usenativexinput13",	NULL,				NULL, NULL, "xinput1_3=n" },
	{ "disablelibglesv2",	NULL,				NULL, NULL, "libglesv2=d" },
	{ "nativevulkanloader",	NULL,				NULL, NULL, "vulkan-1=n" },
};

/* is @word in the list @words, which commas or spaces separate? */
static int contains(const char *words, const char *word)
{
	size_t len = strlen(word), n;

	for (; words && *words; words += n + strspn(words + n, ", ")) {
		n = strcspn(words, ", ");
		if (n == len && !strncmp(words, word, n))
			return 1;
	}
	return 0;
}

static void add_override(const char *override)
{
	const char *old = getenv("WINEDLLOVERRIDES");

	/* what comes last wins, and the user's come last */
	setenv("WINEDLLOVERRIDES", old && *old ? format("%s;%s", override, old) : override, 1);
}

/* some games need special treatment, which Steam, the user or the list of Proton say */
static void set_options(const char *game)
{
	const char *config = getenv("STEAM_COMPAT_CONFIG"), *user;
	size_t i;
	int on;

	if (getenv("PROTON_CPU_TOPOLOGY"))
		setenv("WINE_CPU_TOPOLOGY", getenv("PROTON_CPU_TOPOLOGY"), 1);
	for (i = 0; game && i < sizeof(steam_games) / sizeof(*steam_games); i++) {
		const struct steam_games *g = &steam_games[i];

		if (!contains(g->games, game))
			continue;
		if (g->override)
			add_override(g->override);
		else if (g->variable)
			setenv(g->variable, g->value, 0);
	}
	for (i = 0; i < sizeof(options) / sizeof(*options); i++) {
		const struct option *o = &options[i];

		on = contains(config, o->name);
		for (size_t j = 0; !on && game && j < sizeof(steam_games) / sizeof(*steam_games); j++)
			on = steam_games[j].option && !strcmp(steam_games[j].option, o->name) &&
			     contains(steam_games[j].games, game);
		if (o->variable && (user = getenv(o->variable)) && *user)
			on = *user != '0';
		if (!on)
			continue;
		if (o->wine_variable)
			setenv(o->wine_variable, o->value, 0);
		if (o->override)
			add_override(o->override);
	}
}

/* Steam's own libraries, which are older than those of the system, are not for Wine. */
static void leave_runtime(void)
{
	const char *path = getenv("LD_LIBRARY_PATH"), *system = getenv("SYSTEM_LD_LIBRARY_PATH");
	const char *locale = getenv("HOST_LC_ALL");

	/* what Wine sets for the Linux programs it runs */
	setenv("ORIG_LD_LIBRARY_PATH", path ? path : "", 0);
	if (system) {
		if (*system)
			setenv("LD_LIBRARY_PATH", system, 1);
		else
			unsetenv("LD_LIBRARY_PATH");
	}
	/* Steam sets LC_ALL to C for the games */
	if (locale && *locale)
		setenv("LC_ALL", locale, 1);
	else
		unsetenv("LC_ALL");
	if (getenv("SteamVirtualGamepadInfo_Proton"))
		setenv("SteamVirtualGamepadInfo", getenv("SteamVirtualGamepadInfo_Proton"), 0);
}

/* "cmdlineappend:<argument>" in the configuration, where a backslash escapes a comma */
static int add_arguments(char **argv, int n)
{
	static const char append[] = "cmdlineappend:";
	const char *p = getenv("STEAM_COMPAT_CONFIG");
	char *arg, *to;

	for (; p && *p; p += *p == ',') {
		arg = to = format("%s", p);
		for (; *p && *p != ','; p++) {
			if (*p == '\\' && p[1])
				p++;
			*to++ = *p;
		}
		*to = 0;
		if (!strncmp(arg, append, strlen(append)) && n < MAX_ARGUMENTS)
			argv[n++] = arg + strlen(append);
		else
			free(arg);
	}
	return n;
}

static void set_log(const char *game)
{
	const char *log = getenv("PROTON_LOG"), *dir = getenv("PROTON_LOG_DIR");
	char *name;
	int fd;

	if (!log || !*log || !strcmp(log, "0"))
		return;
	if (!dir || !*dir)
		dir = getenv("HOME");
	name = format("%s/steam-%s.log", dir ? dir : "/tmp", game ? game : "proton");
	fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	dup2(fd, 1);
	dup2(fd, 2);
	close(fd);
	setenv("WINEDEBUG", strcmp(log, "1") ? log : "+timestamp,+pid,+tid,+seh,+unwind,+threadname,+debugstr,+loaddll", 0);
	setenv("DXVK_LOG_LEVEL", "info", 0);
	setenv("VKD3D_DEBUG", "warn", 0);
}

static void wait_for_others(void)
{
	pid_t pid = fork();

	if (!pid)
		exec_wineserver("-w");
	if (pid > 0)
		waitpid(pid, NULL, 0);
}

/* lsw proton <verb> program arguments... */
int steam_proton(char **args)
{
	const char *data = getenv("STEAM_COMPAT_DATA_PATH"), *game = getenv("SteamGameId");
	const char *verb = args[0];
	char *prefix, **argv;
	int n;

	if (!data || !*data) {
		fprintf(stderr, "lsw: STEAM_COMPAT_DATA_PATH is not set\n");
		return 1;
	}
	if (!verb || (strcmp(verb, "destroyprefix") && !args[1])) {
		fprintf(stderr, "usage: lsw proton run|waitforexitandrun|runinprefix|getcompatpath|getnativepath <program or path>\n");
		return 1;
	}
	if (!strcmp(verb, "destroyprefix"))
		return 0;	/* Steam deletes it */

	prefix = format("%s/pfx", data);
	make_dirs(prefix);
	setenv("LSW_PREFIX", prefix, 1);
	leave_runtime();

	for (n = 0; args[n]; n++)
		;
	argv = calloc(n + MAX_ARGUMENTS + 3, sizeof(*argv));
	if (!argv)
		return 1;

	if (!strcmp(verb, "getcompatpath") || !strcmp(verb, "getnativepath")) {
		argv[0] = "winepath";
		argv[1] = !strcmp(verb, "getcompatpath") ? "-w" : "-u";
		argv[2] = args[1];
		exec_wine(argv);
	}

	set_options(game);
	if (!strcmp(verb, "runinprefix")) {
		set_bridge(data);
		exec_wine(args + 1);
	}
	argv[0] = "C:\\windows\\system32\\steam.exe";
	memcpy(argv + 1, args + 1, (n - 1) * sizeof(*argv));
	add_arguments(argv, n);
	if (strcmp(verb, "run") && strcmp(verb, "waitforexitandrun")) {
		fprintf(stderr, "lsw: unknown verb %s\n", verb);
		return 1;
	}

	if (!strcmp(verb, "waitforexitandrun"))
		wait_for_others();
	set_log(game);
	set_game_drive(prefix);
	copy_client(prefix);
	if (!set_bridge(data)) {
		/* many games run without Steam, but its features are missing */
		fprintf(stderr, "lsw: no Proton is installed, whose bridge to Steam games need; see steam://install/1493710\n");
		exec_wine(argv + 1);
	}
	/* this registers Steam in the prefix, and waits for the game */
	add_override("steam.exe=b");
	if (game && contains("311210 1549250 1985810", game))	/* these look at where it is */
		argv[0] = "C:\\Program Files (x86)\\Steam\\steam.exe";
	exec_wine(argv);
}

static int write_file(const char *dir, const char *name, mode_t mode, const char *text)
{
	char *path = format("%s/%s", dir, name);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode), ok;

	ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && !fchmod(fd, mode);
	if (!ok)
		fprintf(stderr, "lsw: cannot write %s: %s\n", path, strerror(errno));
	if (fd >= 0)
		close(fd);
	free(path);
	return ok;
}

/* @dir is where Steam looks for tools, @command is this program. */
static int install_tool(const char *dir, const char *command)
{
	static const char manifest[] =
		"\"manifest\"\n{\n"
		"  \"version\" \"2\"\n"
		"  \"commandline\" \"/proton %verb%\"\n"
		"  \"use_sessions\" \"1\"\n"
		"  \"compatmanager_layer_name\" \"proton\"\n"
		"}\n";
	static const char tool[] =
		"\"compatibilitytools\"\n{\n"
		"  \"compat_tools\"\n  {\n"
		"    \"lsw\"\n    {\n"
		"      \"install_path\" \".\"\n"
		"      \"display_name\" \"LSW\"\n"
		"      \"from_oslist\"  \"windows\"\n"
		"      \"to_oslist\"    \"linux\"\n"
		"    }\n  }\n}\n";
	char self[PATH_MAX], *own = format("%s/lsw", dir), *root = "";
	ssize_t n;

	if (!command) {
		n = readlink("/proc/self/exe", self, sizeof(self) - 1);
		if (n <= 0)
			return 1;
		self[n] = 0;
		command = self;
	}
	if (getenv("LSW_ROOT"))
		root = format("LSW_ROOT='%s' ", getenv("LSW_ROOT"));
	make_dirs(own);
	if (!write_file(own, "compatibilitytool.vdf", 0644, tool) ||
	    !write_file(own, "toolmanifest.vdf", 0644, manifest) ||
	    !write_file(own, "proton", 0755,
			format("#!/bin/sh\n%sexec '%s' proton \"$@\"\n", root, command)))
		return 1;
	printf("Steam has LSW as a compatibility tool once it has been restarted: choose it in\n"
	       "the properties of a game, under Compatibility.\n");
	return 0;
}

/* lsw steam install [directory [command]] */
int steam_command(char **args)
{
	const char *home = getenv("HOME"), *dir = args[0] ? args[1] : NULL;
	static const char *const steam[] = { ".steam/root", ".steam/steam", ".local/share/Steam" };
	char *proton, *path;
	size_t i;

	if (args[0] && !strcmp(args[0], "install")) {
		if (dir)
			return install_tool(dir, args[2]);
		for (i = 0; home && i < sizeof(steam) / sizeof(*steam); i++) {
			path = format("%s/%s", home, steam[i]);
			if (!access(path, W_OK))
				return install_tool(format("%s/compatibilitytools.d", path), NULL);
			free(path);
		}
		fprintf(stderr, "lsw: there is no Steam in the home directory\n");
		return 1;
	}
	if (args[0]) {
		fprintf(stderr, "usage: lsw steam [install [directory]]\n");
		return 2;
	}
	proton = find_proton();
	printf("bridge:   %s\n", proton ? format("of %s", proton) :
	       "none, as no Proton 10 or later is installed (steam://install/1493710)");
	return !proton;
}
