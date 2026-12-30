// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Tests of the readers of installation media in tools/
 *
 *	winimage check image            unpack everything, print how much it was
 *	winimage cat image index path   contents of a file
 *	winimage file medium path       contents of a file of the medium's file system
 *	winimage self                   what the images of the tests don't have
 *	winimage fuzz image seed count  the same as check with damaged copies in memory
 *
 * An image is a .wim, .esd or .swm, or a medium with one of them in "sources".
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../tools/winimage.h"

struct memory_blob {
	struct blob blob;
	const uint8_t *data;
};

static int memory_read(struct blob *blob, uint64_t offset, void *buffer, size_t size)
{
	memcpy(buffer, ((struct memory_blob *)blob)->data + offset, size);
	return 0;
}

static void memory_close(struct blob *blob)
{
	free(blob);
}

static struct blob *memory_blob(const uint8_t *data, size_t size)
{
	struct memory_blob *m = calloc(1, sizeof(*m));

	m->blob.read = memory_read;
	m->blob.close = memory_close;
	m->blob.size = size;
	m->data = data;
	return &m->blob;
}

static struct blob *open_blob(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0) {
		perror(path);
		exit(2);
	}
	return blob_from_fd(fd);
}

/* The parts of a.swm are a2.swm, a3.swm ... */
static struct wim *open_wim(const char *path)
{
	struct wim *wim = wim_open(open_blob(path));
	char name[4096];
	int i;

	for (i = 2; wim && i <= wim_parts(wim); i++) {
		snprintf(name, sizeof(name), "%.*s%d.swm", (int)strlen(path) - 4, path, i);
		if (wim_add_part(wim, open_blob(name))) {
			wim_close(wim);
			return NULL;
		}
	}
	return wim;
}

struct total {
	struct wim *wim;
	const struct wim_file *directory;
	unsigned long files;
	unsigned long long bytes, limit;
	int depth, keep_going;
};

static int count_bytes(const void *data, size_t size, void *arg)
{
	struct total *t = arg;

	(void)data;
	t->bytes += size;
	return t->bytes > t->limit ? image_failed("too much") : 0;
}

static int visit(const char *name, const struct wim_file *file, void *arg)
{
	struct total *t = arg;
	int ret = 0;

	(void)name;
	t->files++;
	if (file->directory) {
		if (++t->depth < 20)
			ret = wim_list(t->wim, file, visit, t);
		t->depth--;
	} else if (!file->link) {
		ret = wim_extract(t->wim, file, count_bytes, t);
	}
	if (t->keep_going)
		return t->files > 100000 || t->bytes > t->limit ? -1 : 0;
	return ret;
}

static int check_wim(struct wim *wim, struct total *t)
{
	const struct wim_image *images;
	unsigned int count = wim_images(wim, &images), i;
	struct wim_file root;

	t->wim = wim;
	for (i = 0; i < count && i < 20; i++) {
		if (!t->keep_going)
			printf("image %u: \"%s\" \"%s\" \"%s\" \"%s\" build %u machine %d\n", i, images[i].name,
			       images[i].edition, images[i].type, images[i].language, images[i].build, images[i].machine);
		if (wim_select(wim, i) || wim_find(wim, "", &root) != 1 || wim_list(wim, &root, visit, t)) {
			if (!t->keep_going)
				return -1;
		}
		wim_find(wim, "windows/system32/kernel32.dll", &root);
	}
	return 0;
}

static struct blob *find_image(struct iso *iso)
{
	static const char *const names[] = { "sources/install.wim", "sources/install.esd", "sources/install.swm" };
	struct blob *blob = NULL;
	unsigned int i;

	for (i = 0; !blob && i < 3; i++)
		blob = iso_file(iso, names[i]);
	return blob;
}

static int is_medium(const char *path)
{
	const char *extension = strrchr(path, '.');

	return extension && !strcmp(extension, ".iso");
}

static int check(const char *path)
{
	struct total t = { .limit = ~0ull };
	struct iso *iso = NULL;
	struct wim *wim = NULL;
	struct blob *blob;
	int ret = -1;

	if (is_medium(path)) {
		iso = iso_open(open_blob(path));
		if (iso && (blob = find_image(iso)))
			wim = wim_open(blob);
	} else {
		wim = open_wim(path);
	}
	if (wim)
		ret = check_wim(wim, &t);
	if (ret)
		printf("failed: %s\n", image_error());
	else
		printf("%lu files, %llu bytes\n", t.files, t.bytes);
	wim_close(wim);
	iso_close(iso);
	return ret != 0;
}

static int print_bytes(const void *data, size_t size, void *arg)
{
	(void)arg;
	return fwrite(data, 1, size, stdout) == size ? 0 : -1;
}

static int cat(const char *path, unsigned int index, const char *name)
{
	struct wim *wim = open_wim(path);
	struct wim_file file;

	if (wim && !wim_select(wim, index) && wim_find(wim, name, &file) == 1 &&
	    !wim_extract(wim, &file, print_bytes, NULL)) {
		wim_close(wim);
		return 0;
	}
	fprintf(stderr, "failed: %s\n", image_error());
	wim_close(wim);
	return 1;
}

static int cat_file(const char *path, const char *name)
{
	struct iso *iso = iso_open(open_blob(path));
	struct blob *blob = iso ? iso_file(iso, name) : NULL;
	char buffer[65536];
	uint64_t at;
	size_t n;

	if (!blob) {
		fprintf(stderr, "failed: %s\n", image_error());
		iso_close(iso);
		return 1;
	}
	for (at = 0; at < blob->size; at += n) {
		n = blob->size - at < sizeof(buffer) ? blob->size - at : sizeof(buffer);
		if (blob_read(blob, at, buffer, n) || fwrite(buffer, 1, n, stdout) != n)
			break;
	}
	blob_close(blob);
	iso_close(iso);
	return 0;
}

static int self(void)
{
	/* two blocks of LZX without compression, of which the first one has an odd size */
	static const uint8_t blocks[] = {
		0x00, 0x60, 0x00, 0x50,		/* type 3, 5 bytes, bits up to the next unit */
		1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 'h', 'e', 'l', 'l', 'o', 0,
		0x00, 0x60, 0x00, 0x60,		/* 6 bytes */
		1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, ' ', 'w', 'o', 'r', 'l', 'd',
	};
	static const uint8_t abc[] = {	/* from FIPS 180 */
		0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
		0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d,
	};
	struct decompressor *d = new_decompressor(LZX, 32768);
	uint8_t out[11], hash[SHA1_SIZE];
	struct sha1 sha1;
	size_t i;

	if (!d || decompress(d, blocks, sizeof(blocks), out, sizeof(out)) || memcmp(out, "hello world", 11)) {
		printf("failed: blocks without compression\n");
		return 1;
	}
	for (i = 0; i < sizeof(blocks); i++) {
		uint8_t *part = malloc(i + 1);

		memcpy(part, blocks, i);
		if (!decompress(d, part, i, out, sizeof(out))) {
			printf("failed: only %zu bytes of the blocks\n", i);
			return 1;
		}
		free(part);
	}
	free_decompressor(d);
	sha1_start(&sha1);
	sha1_add(&sha1, "abc", 3);
	sha1_end(&sha1, hash);
	if (memcmp(hash, abc, sizeof(hash))) {
		printf("failed: SHA-1\n");
		return 1;
	}
	return 0;
}

static uint64_t state;

static uint32_t next_random(void)
{
	state = state * 6364136223846793005ull + 1442695040888963407ull;
	return state >> 33;
}

/* Damages some places, more of them where the tables are, with numbers that are often a problem. */
static void damage(uint8_t *data, size_t size, const size_t *places, unsigned int place_count)
{
	static const uint64_t numbers[] = {
		0, 1, 7, 8, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x10000, 0x7fffffff, 0x80000000,
		0xffffffff, 0x100000000, 0x7fffffffffffffff, 0x8000000000000000, 0xffffffffffffffff
	};
	unsigned int count = 1 + next_random() % 8, width;
	uint64_t value;
	size_t at;

	while (count--) {
		if (next_random() % 4)
			at = places[next_random() % place_count] + next_random() % 512;
		else
			at = ((size_t)next_random() << 31 | next_random());
		at %= size;
		switch (next_random() % 4) {
		case 0:
			data[at] ^= 1 << next_random() % 8;
			break;
		case 1:
			data[at] = next_random();
			break;
		default:
			value = numbers[next_random() % (sizeof(numbers) / sizeof(numbers[0]))];
			for (width = 1 << next_random() % 4; width && at < size; width--, value >>= 8)
				data[at++] = value;
		}
	}
}

/* The list of files is only looked at if its checksum is right. */
static void repair(uint8_t *data, size_t size)
{
	uint64_t table = get64(data + 56), end = table + get64(data + 64), offset, length;
	struct sha1 sha1;

	if (table > size || end > size || end < table)
		return;
	for (; end - table >= 50; table += 50) {
		length = get64(data + table) & 0xffffffffffffff;
		offset = get64(data + table + 8);
		if (data[table + 7] != 2 || offset > size || length > size - offset)
			continue;
		sha1_start(&sha1);
		sha1_add(&sha1, data + offset, length);
		sha1_end(&sha1, data + table + 30);
	}
}

static int fuzz(const char *path, unsigned int seed, unsigned int count)
{
	struct blob *file = open_blob(path);
	size_t size = file->size, length, places[16];
	uint8_t *data = malloc(size), *copy = malloc(size);
	unsigned int i, j, place_count = 0, opened = 0, whole = 0;
	unsigned long files = 0;
	int medium = is_medium(path);
	time_t start, slowest = 0;

	if (!data || !copy || blob_read(file, 0, data, size))
		return 2;
	blob_close(file);
	/* the beginnings of the tables */
	places[place_count++] = 0;
	if (!medium) {
		for (i = 48; i <= 72; i += 24)
			places[place_count++] = get64(data + i + 8);
		/* the list of files */
		for (i = 0; i < get64(data + 48 + 16) / 50 && place_count < 16; i++)
			if (data[places[1] + i * 50 + 7] & 2)
				places[place_count++] = get64(data + places[1] + i * 50 + 8);
	} else {
		for (i = 16; i < 300 && place_count < 16; i++)
			if ((size_t)i * 2048 < size && (get16(data + i * 2048) - 1u < 10 || i == 16 || i > 257))
				places[place_count++] = i * 2048;
	}
	for (i = 0; i < count; i++) {
		struct total t = { .limit = 64 << 20, .keep_going = 1 };
		struct iso *iso = NULL;
		struct wim *wim = NULL;
		struct blob *blob;

		state = ((uint64_t)seed << 32) + i;
		memcpy(copy, data, size);
		length = next_random() % 16 ? size : ((uint64_t)next_random() << 31 | next_random()) % size;
		damage(copy, size, places, place_count);
		if (!medium && next_random() % 8)
			repair(copy, size);
		start = time(NULL);
		if (medium) {
			iso = iso_open(memory_blob(copy, length));
			if (iso && (blob = find_image(iso)))
				wim = wim_open(blob);
		} else {
			wim = wim_open(memory_blob(copy, length));
			for (j = 2; wim && j <= 3 && (int)j <= wim_parts(wim); j++)
				if (wim_add_part(wim, memory_blob(copy, length)))
					break;
		}
		if (wim) {
			opened++;
			check_wim(wim, &t);
			files += t.files;
			whole += t.files > 0;
		}
		wim_close(wim);
		iso_close(iso);
		if (time(NULL) - start > slowest) {
			slowest = time(NULL) - start;
			fprintf(stderr, "seed %u number %u took %ld s\n", seed, i, (long)slowest);
		}
	}
	printf("%u damaged copies: %u could be opened, %u had files, %lu in all\n", count, opened, whole, files);
	free(data);
	free(copy);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "check"))
		return check(argv[2]);
	if (argc == 2 && !strcmp(argv[1], "self"))
		return self();
	if (argc == 5 && !strcmp(argv[1], "cat"))
		return cat(argv[2], atoi(argv[3]), argv[4]);
	if (argc == 4 && !strcmp(argv[1], "file"))
		return cat_file(argv[2], argv[3]);
	if (argc == 5 && !strcmp(argv[1], "fuzz"))
		return fuzz(argv[2], strtoul(argv[3], NULL, 0), strtoul(argv[4], NULL, 0));
	fprintf(stderr, "usage: see winimage.c\n");
	return 2;
}
