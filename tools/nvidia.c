// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * What programs find of the driver of an NVIDIA card.  They look for its DLLs in the directory of Windows:
 *
 * - NVAPI, an interface to the driver, which games need for DLSS and Reflex, comes from dxvk-nvapi.
 * - The loader of DLSS (NGX) is part of the driver for Linux.
 *
 * With another card there must not be any of them, because programs would think that it is one of NVIDIA.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "lsw.h"

static const char *const nvapi_files[][2] = {
	{ "x86_64-windows/nvapi64.dll",		"system32/nvapi64.dll" },
	{ "x86_64-windows/nvofapi64.dll",	"system32/nvofapi64.dll" },
	{ "i386-windows/nvapi.dll",		"syswow64/nvapi.dll" },
};

static const char *const ngx_files[][2] = {
	{ "nvngx.dll",		"system32/nvngx.dll" },
	{ "_nvngx.dll",		"system32/_nvngx.dll" },
	{ "nvngx_update.exe",	"system32/nvngx_update.exe" },
};

/* dxvk-nvapi works with NVIDIA's driver and with NVK, the one of Mesa. */
static int has_nvidia_driver(void)
{
	static const char *const modules[] = { "nvidia", "nouveau", "nova_core" };
	size_t i;

	for (i = 0; i < sizeof(modules) / sizeof(*modules); i++)
		if (!access(format("/sys/module/%s", modules[i]), F_OK))
			return 1;
	return 0;
}

static char *nvapi_directory(void)
{
	char *dir = format("%s/lib/wine/nvapi", lsw_root());

	return access(format("%s/%s", dir, nvapi_files[0][0]), R_OK) ? NULL : dir;
}

/* The directory of @library has another one with NVIDIA's files for Wine. */
static char *ngx_beside(const char *library)
{
	char real[PATH_MAX], *dir;

	if (!library || !realpath(library, real))
		return NULL;
	*strrchr(real, '/') = 0;
	dir = format("%s/nvidia/wine", real);
	return access(format("%s/%s", dir, ngx_files[0][0]), R_OK) ? NULL : dir;
}

static char *ngx_directory(void)
{
	static const char *const dirs[] = {
		"/usr/lib/x86_64-linux-gnu", "/usr/lib/x86_64-linux-gnu/nvidia/current", "/usr/lib64", "/usr/lib",
		"/run/opengl-driver/lib",
	};
	static const char name[] = "libGLX_nvidia.so.0";
	struct link_map *map;
	char *dir = NULL;
	void *library;
	size_t i;

	for (i = 0; !dir && i < sizeof(dirs) / sizeof(*dirs); i++)
		dir = ngx_beside(format("%s/%s", dirs[i], name));
	/* it takes longer to load it, but this finds it wherever it is */
	if (!dir && (library = dlopen(name, RTLD_LAZY))) {
		if (!dlinfo(library, RTLD_DI_LINKMAP, &map))
			dir = ngx_beside(map->l_name);
		dlclose(library);
	}
	return dir;
}

/* Is @path a link that we have made, to a file of this kind?  Whatever else is there stays as it is. */
static int is_our_link(const char *path, const char *kind, char *target)
{
	ssize_t len = readlink(path, target, PATH_MAX - 1);

	if (len < 0)
		return 0;
	target[len] = 0;
	return strstr(target, kind) != NULL;
}

/* Make @path a link to @file, or remove the link if there is no such file. */
static void set_link(const char *path, const char *kind, const char *file)
{
	char target[PATH_MAX], *new;
	struct stat st;
	int ours = is_our_link(path, kind, target);

	if (!file || access(file, R_OK)) {
		if (ours)
			unlink(path);
		return;
	}
	if (ours ? !strcmp(target, file) : !lstat(path, &st))
		return;
	/* other programs may just be loading it */
	new = format("%s.%d", path, (int)getpid());
	if (symlink(file, new) || rename(new, path))
		unlink(new);
}

static void set_links(const char *prefix, const char *nvapi)
{
	const char *windows = format("%s/drive_c/windows", prefix), *ngx = NULL;
	char *first = format("%s/%s", windows, ngx_files[0][1]), target[PATH_MAX];
	size_t i;

	if (nvapi) {
		/* the prefix may be a new one */
		make_dirs(format("%s/system32", windows));
		make_dirs(format("%s/syswow64", windows));
		/* updates of the driver leave its files where they are */
		if (is_our_link(first, "/nvidia/wine/", target) && !access(target, R_OK)) {
			*strrchr(target, '/') = 0;
			ngx = target;
		} else {
			ngx = ngx_directory();
		}
	}
	for (i = 0; i < sizeof(nvapi_files) / sizeof(*nvapi_files); i++)
		set_link(format("%s/%s", windows, nvapi_files[i][1]), "/lib/wine/nvapi/",
			 nvapi ? format("%s/%s", nvapi, nvapi_files[i][0]) : NULL);
	for (i = 0; i < sizeof(ngx_files) / sizeof(*ngx_files); i++)
		set_link(format("%s/%s", windows, ngx_files[i][1]), "/nvidia/wine/",
			 ngx ? format("%s/%s", ngx, ngx_files[i][0]) : NULL);
}

/*
 * LSW_NVAPI=0 hides the interface from the programs that are started, LSW_NVAPI=1 is for games that want
 * it with every card.  Returns what WINEDLLOVERRIDES needs.
 */
const char *setup_nvidia(const char *prefix)
{
	const char *wish = getenv("LSW_NVAPI"), *wined3d = getenv("LSW_WINED3D");
	int present = has_nvidia_driver(), on = present;
	char *nvapi = nvapi_directory();

	if (wish && *wish)
		on = *wish != '0';
	/* it asks DXVK for everything */
	if (!nvapi || wined3d)
		on = 0;
	if (!on && present && nvapi)
		return "nvapi,nvapi64,nvofapi64=;";
	set_links(prefix, on ? nvapi : NULL);
	if (!on)
		return "";
	/* DXVK says otherwise that the card is one of AMD, because games would miss NVAPI */
	setenv("DXVK_ENABLE_NVAPI", "1", 0);
	if (!present) {
		setenv("DXVK_NVAPI_ALLOW_OTHER_DRIVERS", "1", 0);
		setenv("DXVK_NVAPI_DRIVER_VERSION", "99999", 0);
		setenv("WINE_HIDE_AMD_GPU", "1", 0);
	}
	return "";
}

/* for "lsw status" */
char *nvidia_summary(void)
{
	char *ngx;

	if (!has_nvidia_driver())
		return NULL;
	if (!nvapi_directory())
		return format("dxvk-nvapi is not installed, so games find neither DLSS nor Reflex");
	ngx = ngx_directory();
	return ngx ? format("NVAPI, DLSS from %s", ngx) : format("NVAPI, the driver has no files for DLSS");
}
