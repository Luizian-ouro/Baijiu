// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * What the readers of installation media have in common
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "winimage.h"

static char error[256];

int image_failed(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(error, sizeof(error), fmt, ap);
	va_end(ap);
	return -1;
}

const char *image_error(void)
{
	return error;
}

int blob_read(struct blob *blob, uint64_t offset, void *buffer, size_t size)
{
	if (offset > blob->size || size > blob->size - offset)
		return image_failed("the file ends too early");
	return size ? blob->read(blob, offset, buffer, size) : 0;
}

void blob_close(struct blob *blob)
{
	if (blob)
		blob->close(blob);
}

struct fd_blob {
	struct blob blob;
	int fd;
};

static int fd_read(struct blob *blob, uint64_t offset, void *buffer, size_t size)
{
	struct fd_blob *f = (struct fd_blob *)blob;
	char *p = buffer;
	ssize_t n;

	while (size) {
		n = pread(f->fd, p, size, offset);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return image_failed("cannot read: %s", strerror(errno));
		if (!n)
			return image_failed("the file ends too early");
		p += n;
		offset += n;
		size -= n;
	}
	return 0;
}

static void fd_close(struct blob *blob)
{
	close(((struct fd_blob *)blob)->fd);
	free(blob);
}

struct blob *blob_from_fd(int fd)
{
	struct fd_blob *f = calloc(1, sizeof(*f));
	off_t size = lseek(fd, 0, SEEK_END);	/* also of a drive */

	if (!f || size < 0) {
		image_failed("%s", f ? strerror(errno) : "out of memory");
		free(f);
		close(fd);
		return NULL;
	}
	f->fd = fd;
	f->blob.read = fd_read;
	f->blob.close = fd_close;
	f->blob.size = size;
	return &f->blob;
}

/* SHA-1, see FIPS 180 */

static uint32_t rotate(uint32_t value, int count)
{
	return value << count | value >> (32 - count);
}

static void sha1_block(uint32_t state[5], const uint8_t *p)
{
	uint32_t w[80], a = state[0], b = state[1], c = state[2], d = state[3], e = state[4], f, t;
	int i;

	for (i = 0; i < 16; i++, p += 4)
		w[i] = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
	for (; i < 80; i++)
		w[i] = rotate(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	for (i = 0; i < 80; i++) {
		if (i < 20)
			f = ((b & c) | (~b & d)) + 0x5a827999;
		else if (i < 40)
			f = (b ^ c ^ d) + 0x6ed9eba1;
		else if (i < 60)
			f = ((b & c) | (b & d) | (c & d)) + 0x8f1bbcdc;
		else
			f = (b ^ c ^ d) + 0xca62c1d6;
		t = rotate(a, 5) + f + e + w[i];
		e = d;
		d = c;
		c = rotate(b, 30);
		b = a;
		a = t;
	}
	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
	state[4] += e;
}

void sha1_start(struct sha1 *s)
{
	static const uint32_t start[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 };

	memcpy(s->state, start, sizeof(start));
	s->size = 0;
}

void sha1_add(struct sha1 *s, const void *data, size_t size)
{
	const uint8_t *p = data;
	size_t used = s->size % 64, n;

	s->size += size;
	if (used) {
		n = size < 64 - used ? size : 64 - used;
		memcpy(s->block + used, p, n);
		p += n;
		size -= n;
		if (used + n < 64)
			return;
		sha1_block(s->state, s->block);
	}
	for (; size >= 64; p += 64, size -= 64)
		sha1_block(s->state, p);
	if (size)
		memcpy(s->block, p, size);
}

void sha1_end(struct sha1 *s, uint8_t hash[SHA1_SIZE])
{
	static const uint8_t padding[64] = { 0x80 };
	uint64_t bits = s->size * 8;
	uint8_t length[8];
	int i;

	for (i = 0; i < 8; i++)
		length[i] = bits >> (56 - 8 * i);
	sha1_add(s, padding, 1 + (119 - s->size % 64) % 64);
	sha1_add(s, length, sizeof(length));
	for (i = 0; i < SHA1_SIZE; i++)
		hash[i] = s->state[i / 4] >> (24 - i % 4 * 8);
}
