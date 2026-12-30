// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Where the files of a Windows come from: a medium (.iso or a drive), an image
 * (.wim, .esd, .swm), a directory with the files of a medium, or one with an
 * installed Windows, such as a mounted drive
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "winsetup.h"

#define MAX_FILES 200000	/* in one directory */

struct source {
	struct iso *iso;
	struct wim *wim;
	int root;		/* of an installed Windows, -1 for an image */
	int is_windows;		/* the directory is C:\Windows and not C:\ */
	int dir;		/* the one that was used last */
	char *dir_name;
};

static int bad_name(const char *name)
{
	const unsigned char *p;

	for (p = (const unsigned char *)name; *p; p++)
		if (*p < ' ' || *p == 0x7f || *p == '/' || *p == '\\' || (*p == 0xc2 && p[1] < 0xa0))
			return 1;
	return !strcmp(name, ".") || !strcmp(name, "..");
}

/*
 * Open an entry of a directory, whose case may be another one.  Links aren't
 * followed: they could lead out of the tree, and Windows has none that matter.
 */
static int open_entry(int dir, const char *name, int flags)
{
	int fd, copy;
	struct dirent *entry;
	DIR *stream;

	flags |= O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
	fd = openat(dir, name, flags);
	if (fd >= 0 || errno != ENOENT)
		return fd;
	copy = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (copy < 0 || !(stream = fdopendir(copy))) {
		if (copy >= 0)
			close(copy);
		return -1;
	}
	errno = 0;
	while (fd < 0 && (entry = readdir(stream)))
		if (!strcasecmp(entry->d_name, name))
			fd = openat(dir, entry->d_name, flags);
	if (fd < 0 && !errno)
		errno = ENOENT;
	copy = errno;
	closedir(stream);
	errno = copy;
	return fd;
}

/* 1: *result is open, 0: isn't there, -1: failed */
static int walk(int root, const char *path, int *result)
{
	char *copy = strdup(path), *part, *rest = NULL;
	int fd = fcntl(root, F_DUPFD_CLOEXEC, 0), next;

	if (!copy || fd < 0) {
		free(copy);
		return image_failed("%s: %s", path, strerror(errno));
	}
	for (part = strtok_r(copy, "/", &rest); part; part = strtok_r(NULL, "/", &rest)) {
		next = open_entry(fd, part, O_DIRECTORY);
		if (next < 0) {
			int error = errno;

			close(fd);
			free(copy);
			if (error == ENOENT)
				return 0;
			if (error == ELOOP || error == ENOTDIR)
				return image_failed("%s has a link or a file where a directory should be", path);
			return image_failed("%s: %s", path, strerror(error));
		}
		close(fd);
		fd = next;
	}
	free(copy);
	*result = fd;
	return 1;
}

/* an installed Windows leaves out the first part if its directory was given */
static int enter(struct source *source, const char *dir)
{
	int found, fd;

	if (source->dir_name && !strcmp(source->dir_name, dir))
		return 1;
	if (source->is_windows && strncasecmp(dir, "Windows/", 8))
		return 0;
	found = walk(source->root, dir + (source->is_windows ? 8 : 0), &fd);
	if (found <= 0)
		return found;
	if (source->dir >= 0)
		close(source->dir);
	free(source->dir_name);
	source->dir = fd;
	source->dir_name = strdup(dir);
	return 1;
}

/* the other files of an image in parts: install.swm, install2.swm, ... */
static int add_parts(struct source *source, int dir, const char *name)
{
	size_t length = strlen(name);
	int parts = wim_parts(source->wim), i, fd;
	struct blob *blob;
	char *next;

	if (parts > 1 && (length < 4 || strcasecmp(name + length - 4, ".swm")))
		return image_failed("it has %d parts, and this one is not called .swm", parts);
	for (i = 2; i <= parts; i++) {
		if (asprintf(&next, "%.*s%d.swm", (int)length - 4, name, i) < 0)
			return image_failed("out of memory");
		if (source->iso) {
			blob = iso_file(source->iso, next);
		} else {
			fd = open_entry(dir, next, 0);
			if (fd < 0)
				image_failed("%s: %s", next, strerror(errno));
			blob = fd < 0 ? NULL : blob_from_fd(fd);
		}
		free(next);
		if (!blob || wim_add_part(source->wim, blob))
			return -1;
	}
	return 0;
}

static int open_image(struct source *source, struct blob *blob, int dir, const char *name)
{
	source->wim = wim_open(blob);
	if (!source->wim)
		return -1;
	return add_parts(source, dir, name);
}

static const char *const media_files[] = {
	"sources/install.wim", "sources/install.esd", "sources/install.swm",
	"x64/sources/install.wim", "x64/sources/install.esd", "x64/sources/install.swm",
	"x86/sources/install.wim", "x86/sources/install.esd", "x86/sources/install.swm",
};
#define MEDIA_FILES (sizeof(media_files) / sizeof(*media_files))

static int open_directory(struct source *source, int root)
{
	size_t i;
	int fd, file, found;

	for (i = 0; i < 2; i++) {
		found = walk(root, i ? "System32" : "Windows/System32", &fd);
		if (found < 0)
			return -1;
		if (found) {
			close(fd);
			source->is_windows = i;
			source->root = fcntl(root, F_DUPFD_CLOEXEC, 0);
			return source->root < 0 ? image_failed("%s", strerror(errno)) : 0;
		}
	}
	for (i = 0; i < MEDIA_FILES; i++) {
		char *dir = strdup(media_files[i]), *name = dir ? strrchr(dir, '/') : NULL;

		if (!name)
			return image_failed("out of memory");
		*name++ = 0;
		found = walk(root, dir, &fd);
		if (found > 0) {
			file = open_entry(fd, name, 0);
			if (file >= 0) {
				struct blob *blob = blob_from_fd(file);

				found = blob ? open_image(source, blob, fd, name) : -1;
				close(fd);
				free(dir);
				return found;
			}
			close(fd);
		}
		free(dir);
		if (found < 0)
			return -1;
	}
	return image_failed("it has neither Windows/System32 nor sources/install.wim");
}

static int open_medium(struct source *source, struct blob *blob)
{
	struct blob *file = NULL;
	size_t i;

	source->iso = iso_open(blob);
	if (!source->iso)
		return -1;
	for (i = 0; i < MEDIA_FILES; i++)
		if ((file = iso_file(source->iso, media_files[i])))
			return open_image(source, file, -1, media_files[i]);
	return image_failed("it has no sources/install.wim, .esd or .swm, so it is not an installation medium of Windows");
}

struct source *source_open(const char *path)
{
	struct source *source = calloc(1, sizeof(*source));
	int fd = open(path, O_RDONLY | O_CLOEXEC), dir = AT_FDCWD, failed;
	const char *name = strrchr(path, '/');
	struct blob *blob;
	struct stat st;
	uint8_t magic[8] = "";
	char *parent;

	if (!source || fd < 0 || fstat(fd, &st)) {
		image_failed("%s", strerror(errno));
		if (fd >= 0)
			close(fd);
		free(source);
		return NULL;
	}
	source->root = source->dir = -1;
	if (S_ISDIR(st.st_mode)) {
		failed = open_directory(source, fd);
		close(fd);
	} else if (!(blob = blob_from_fd(fd))) {
		failed = -1;
	} else if (blob->size < sizeof(magic) || blob_read(blob, 0, magic, sizeof(magic)) ||
		   (memcmp(magic, "MSWIM\0\0", 8) && memcmp(magic, "WLPWM\0\0", 8))) {
		failed = open_medium(source, blob);
	} else {
		parent = strndup(path, name ? (size_t)(name - path) + 1 : 0);
		if (parent && *parent)
			dir = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		failed = open_image(source, blob, dir, name ? name + 1 : path);
		if (dir >= 0)
			close(dir);
		free(parent);
	}
	if (failed) {
		source_close(source);
		return NULL;
	}
	return source;
}

void source_close(struct source *source)
{
	if (!source)
		return;
	if (source->wim)
		wim_close(source->wim);
	if (source->iso)
		iso_close(source->iso);
	if (source->root >= 0)
		close(source->root);
	if (source->dir >= 0)
		close(source->dir);
	free(source->dir_name);
	free(source);
}

unsigned int source_images(const struct source *source, const struct wim_image **images)
{
	return source->wim ? wim_images(source->wim, images) : 0;
}

int source_select(struct source *source, unsigned int index)
{
	return source->wim ? wim_select(source->wim, index) : 0;
}

struct file_list {
	struct source_file *files;
	size_t count, room;
};

static int add_file(struct file_list *list, const char *name, enum source_kind kind, uint64_t size, uint64_t place)
{
	struct source_file *file;

	if (bad_name(name))
		return 0;
	if (list->count == list->room) {
		list->room = list->room ? 2 * list->room : 256;
		file = list->room > 2 * MAX_FILES ? NULL : reallocarray(list->files, list->room, sizeof(*file));
		if (!file)
			return image_failed("a directory has too many files");
		list->files = file;
	}
	file = &list->files[list->count];
	file->name = strdup(name);
	if (!file->name)
		return image_failed("out of memory");
	file->kind = kind;
	file->size = size;
	file->place = place;
	list->count++;
	return 0;
}

static int add_image_file(const char *name, const struct wim_file *file, void *arg)
{
	return add_file(arg, name, file->link ? SOURCE_LINK : file->directory ? SOURCE_DIRECTORY :
			file->missing ? SOURCE_MISSING : SOURCE_FILE, file->size, file->place);
}

static int list_directory(struct source *source, struct file_list *list)
{
	int copy = openat(source->dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC), failed = 0;
	DIR *stream = copy >= 0 ? fdopendir(copy) : NULL;
	struct dirent *entry;
	struct stat st;

	if (!stream) {
		if (copy >= 0)
			close(copy);
		return image_failed("%s: %s", source->dir_name, strerror(errno));
	}
	while (!failed && (entry = readdir(stream))) {
		if (fstatat(source->dir, entry->d_name, &st, AT_SYMLINK_NOFOLLOW))
			continue;
		failed = add_file(list, entry->d_name, S_ISREG(st.st_mode) ? SOURCE_FILE :
				  S_ISDIR(st.st_mode) ? SOURCE_DIRECTORY : SOURCE_LINK, st.st_size, 0);
	}
	closedir(stream);
	return failed;
}

int source_list(struct source *source, const char *dir, struct source_file **files, size_t *count)
{
	struct file_list list = { 0 };
	struct wim_file found;
	int there;

	*files = NULL;
	*count = 0;
	if (source->wim) {
		there = wim_find(source->wim, dir, &found);
		if (there > 0 && (!found.directory || found.link))
			there = 0;
	} else {
		there = enter(source, dir);
	}
	if (there <= 0)
		return there;
	if (source->wim ? wim_list(source->wim, &found, add_image_file, &list) : list_directory(source, &list)) {
		source_free_list(list.files, list.count);
		return -1;
	}
	*files = list.files;
	*count = list.count;
	return 1;
}

void source_free_list(struct source_file *files, size_t count)
{
	while (count)
		free(files[--count].name);
	free(files);
}

int source_read(struct source *source, const char *dir, const char *name, wim_writer write, void *arg)
{
	struct wim_file found;
	uint8_t *buffer;
	struct stat st;
	uint64_t size = 0;
	ssize_t n;
	char *path;
	int there, fd;

	if (source->wim) {
		if (asprintf(&path, "%s/%s", dir, name) < 0)
			return image_failed("out of memory");
		there = wim_find(source->wim, path, &found);
		free(path);
		if (there < 0)
			return -1;
		if (!there || found.directory || found.link || found.missing)
			return image_failed("it is not in the image");
		return wim_extract(source->wim, &found, write, arg);
	}

	there = enter(source, dir);
	if (there <= 0)
		return there ? -1 : image_failed("there is no directory %s", dir);
	fd = openat(source->dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return image_failed("%s", errno == ELOOP ? "it is a link" : strerror(errno));
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		close(fd);
		return image_failed("it is not a file");
	}
	buffer = malloc(1 << 16);
	while (buffer && (n = read(fd, buffer, 1 << 16)) > 0) {
		size += n;
		if (write(buffer, n, arg)) {
			free(buffer);
			close(fd);
			return -1;
		}
	}
	if (!buffer || n < 0 || size != (uint64_t)st.st_size) {
		image_failed("%s", !buffer ? "out of memory" : n < 0 ? strerror(errno) : "it has changed meanwhile");
		size = UINT64_MAX;
	}
	free(buffer);
	close(fd);
	return size == UINT64_MAX ? -1 : 0;
}
