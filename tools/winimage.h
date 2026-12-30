/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Reading installation media of Windows
 *
 * These files come from anywhere, so they may be damaged or made to do harm.
 * The readers take no size, offset or name from them without a look at it, and
 * they never end the program: what fails returns NULL or -1 and leaves a reason
 * in image_error().
 */
#ifndef LSW_WINIMAGE_H
#define LSW_WINIMAGE_H

#include <stddef.h>
#include <stdint.h>

#define SHA1_SIZE 20

int image_failed(const char *fmt, ...) __attribute__((format(printf, 1, 2)));	/* returns -1 */
const char *image_error(void);

/* bytes that can be read at any place */
struct blob {
	int (*read)(struct blob *blob, uint64_t offset, void *buffer, size_t size);
	void (*close)(struct blob *blob);
	uint64_t size;
};
int blob_read(struct blob *blob, uint64_t offset, void *buffer, size_t size);
void blob_close(struct blob *blob);
struct blob *blob_from_fd(int fd);	/* which is closed with it */

/* iso.c: the file system of a medium, UDF or ISO 9660 */
struct iso;
struct iso *iso_open(struct blob *image);	/* which is closed with it, also if this fails */
void iso_close(struct iso *iso);
struct blob *iso_file(struct iso *iso, const char *path);	/* as long as the medium is open */

/* decompress.c */
enum compression { STORED, XPRESS, LZX, LZMS };
struct decompressor;
struct decompressor *new_decompressor(enum compression format, size_t chunk);
void free_decompressor(struct decompressor *d);
int decompress(struct decompressor *d, const void *in, size_t in_size, void *out, size_t out_size);

/* wim.c: an archive with images of Windows */
struct wim_image {
	int machine;		/* PROCESSOR_ARCHITECTURE_*, -1 if it does not say */
	unsigned int build;
	char *name, *edition, *language, *type;	/* printable, may be empty */
};
struct wim_file {
	const uint8_t *entry;
	uint64_t size;
	uint64_t place;		/* files are read faster in this order */
	const struct wim_stream *stream;	/* NULL if it is empty */
	int directory, link;
	int missing;		/* its contents are not in the image */
};
struct wim;
struct wim *wim_open(struct blob *file);	/* which is closed with it, also if this fails */
int wim_parts(const struct wim *wim);		/* how many files belong to it */
int wim_add_part(struct wim *wim, struct blob *file);	/* closed with it, also if this fails */
void wim_close(struct wim *wim);
unsigned int wim_images(const struct wim *wim, const struct wim_image **images);
int wim_select(struct wim *wim, unsigned int index);	/* from 0; for the functions below */
int wim_find(struct wim *wim, const char *path, struct wim_file *file);	/* 1: is there, 0: is not */
/* the files of a directory, until it does not return 0; names are UTF-8 without "/" */
typedef int (*wim_visitor)(const char *name, const struct wim_file *file, void *arg);
int wim_list(struct wim *wim, const struct wim_file *directory, wim_visitor visit, void *arg);
/* gives the contents in pieces and checks them at the end */
typedef int (*wim_writer)(const void *data, size_t size, void *arg);
int wim_extract(struct wim *wim, const struct wim_file *file, wim_writer write, void *arg);

struct sha1 {
	uint32_t state[5];
	uint64_t size;
	uint8_t block[64];
};
void sha1_start(struct sha1 *s);
void sha1_add(struct sha1 *s, const void *data, size_t size);
void sha1_end(struct sha1 *s, uint8_t hash[SHA1_SIZE]);

/* little-endian numbers at any place */
static inline uint16_t get16(const void *p)
{
	const uint8_t *b = p;

	return b[0] | b[1] << 8;
}

static inline uint32_t get32(const void *p)
{
	return get16(p) | (uint32_t)get16((const uint8_t *)p + 2) << 16;
}

static inline uint64_t get64(const void *p)
{
	return get32(p) | (uint64_t)get32((const uint8_t *)p + 4) << 32;
}

#endif
