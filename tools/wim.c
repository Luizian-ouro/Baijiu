// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Images of Windows: .wim, .swm and .esd
 *
 * The format is described in Microsoft's "Windows Imaging File Format (WIM)".
 * An image is a tree of names with the SHA-1 of each file's contents, and a table
 * says where the contents with this hash are.  They are compressed in chunks.
 *
 * Newer files (.esd) have "solid" resources, which that text doesn't mention: the
 * contents of many files one after the other, compressed in much larger chunks.
 * An entry of the table with a size of 4 GB stands for such a resource, and the
 * entries after it say where in it the files are.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "winimage.h"

#define HEADER_SIZE	208
#define ENTRY_SIZE	50		/* of the table */
#define NAME_SIZE	102		/* of a file's entry without its name */
#define STREAM_SIZE	38
#define MAX_CHUNK	(128u << 20)
#define MAX_TABLE	(128u << 20)
#define MAX_METADATA	(256u << 20)
#define MAX_XML		(16u << 20)
#define MAX_IMAGES	1024
#define MAX_SOLID	65536
#define PIECE		(1u << 20)

/* a resource */
#define FLAG_METADATA	0x02
#define FLAG_COMPRESSED	0x04
#define FLAG_SPANNED	0x08
#define FLAG_SOLID	0x10
#define SOLID_SIZE	0x100000000ull

struct resource {
	struct blob *file;
	uint64_t offset, size;		/* in the file */
	uint64_t original;		/* size without compression */
	uint64_t start;			/* solid: where it begins in its group */
	uint32_t chunk;
	enum compression format;
	uint8_t flags;
};

struct wim_stream {
	uint8_t hash[SHA1_SIZE];
	struct resource where;		/* solid: only the offset in the group and the size */
	unsigned int first, count;	/* solid: the resources of the group */
};

struct wim {
	struct blob **parts;
	unsigned int part_count, parts_added;
	uint8_t id[16];
	enum compression format;
	uint32_t chunk;

	struct wim_stream *streams;	/* in the order of their hashes */
	size_t stream_count;
	struct resource *solid;
	unsigned int solid_count;

	struct wim_image *images;
	struct wim_stream *metadata;	/* of the images */
	unsigned int image_count, metadata_count;

	uint8_t *names;			/* the metadata of the selected image */
	size_t names_size;

	/* the last chunk that was unpacked */
	struct resource cached;
	uint64_t cached_index;
	size_t cached_size;
	uint8_t *packed, *unpacked;
	uint64_t *table;
	struct decompressor *decompressor;
	enum compression decompressor_format;
	uint32_t decompressor_chunk;
};

static int out_of_memory(void)
{
	return image_failed("out of memory");
}

/* the description of a resource in a header or table */
static struct resource read_resource(const struct wim *wim, struct blob *file, const uint8_t *p)
{
	struct resource r = {
		.file = file,
		.size = get64(p) & 0xffffffffffffff,
		.flags = p[7],
		.offset = get64(p + 8),
		.original = get64(p + 16),
		.chunk = wim->chunk,
		.format = p[7] & FLAG_COMPRESSED ? wim->format : STORED,
	};

	return r;
}

static int same_resource(const struct resource *a, const struct resource *b)
{
	return a->file == b->file && a->offset == b->offset && a->size == b->size &&
	       a->original == b->original && a->flags == b->flags;
}

/*
 * Where the chunks of @r begin, and at the end where the last one ends.  These
 * are places in the resource.
 */
static uint64_t *read_chunk_table(const struct resource *r, uint64_t *count)
{
	int solid = r->flags & FLAG_SOLID;
	/* the first of the places is known; those of solid resources are sizes */
	unsigned int width = !solid && r->original > 0xffffffff ? 8 : 4;
	uint64_t entries, i, value, end, *table;
	uint8_t *data;

	*count = r->original / r->chunk + !!(r->original % r->chunk);
	entries = solid ? *count : *count - 1;
	end = (solid ? 16 : 0) + entries * width;
	if (r->original > 1ull << 48 || end > r->size || *count > SIZE_MAX / 16) {
		image_failed("the image is damaged (table of chunks)");
		return NULL;
	}
	data = malloc(entries * width + 1);
	table = malloc((*count + 1) * sizeof(*table));
	if (!data || !table) {
		out_of_memory();
		goto failed;
	}
	if (blob_read(r->file, r->offset + (solid ? 16 : 0), data, entries * width))
		goto failed;
	table[0] = end;
	for (i = 0; i < entries; i++) {
		value = width == 8 ? get64(data + i * 8) : get32(data + i * 4);
		if (value > r->size - end || (!solid && end + value < table[i]) ||
		    (solid && value > r->size - table[i])) {
			image_failed("the image is damaged (table of chunks)");
			goto failed;
		}
		table[i + 1] = solid ? table[i] + value : end + value;
	}
	if (!solid)
		table[*count] = r->size;
	free(data);
	return table;
failed:
	free(data);
	free(table);
	return NULL;
}

/* Unpacks a chunk of a compressed resource to wim->unpacked, if it's not there yet. */
static int read_chunk(struct wim *wim, const struct resource *r, uint64_t index)
{
	uint64_t count, place, packed;
	uint8_t *data;
	size_t size;

	if (!same_resource(&wim->cached, r)) {
		free(wim->table);
		memset(&wim->cached, 0, sizeof(wim->cached));
		wim->cached_size = 0;
		wim->table = read_chunk_table(r, &count);
		if (!wim->table)
			return -1;
		wim->cached = *r;
	} else if (wim->cached_index == index && wim->cached_size) {
		return 0;
	}
	wim->cached_size = 0;

	if (!wim->decompressor || wim->decompressor_format != r->format || wim->decompressor_chunk != r->chunk) {
		free_decompressor(wim->decompressor);
		free(wim->packed);
		free(wim->unpacked);
		wim->decompressor = new_decompressor(r->format, r->chunk);
		wim->decompressor_format = r->format;
		wim->decompressor_chunk = r->chunk;
		wim->packed = malloc(r->chunk);
		wim->unpacked = malloc(r->chunk);
		if (!wim->decompressor)
			return image_failed("the image is compressed in a way that is not known");
		if (!wim->packed || !wim->unpacked) {
			free_decompressor(wim->decompressor);
			wim->decompressor = NULL;
			return out_of_memory();
		}
	}

	size = r->original - index * r->chunk < r->chunk ? r->original - index * r->chunk : r->chunk;
	place = wim->table[index];
	packed = wim->table[index + 1] - place;
	if (packed > size)
		return image_failed("the image is damaged (size of a chunk)");
	/* what did not get smaller is stored as it was */
	data = packed == size ? wim->unpacked : wim->packed;
	if (blob_read(r->file, r->offset + place, data, packed))
		return -1;
	if (packed < size && decompress(wim->decompressor, data, packed, wim->unpacked, size))
		return image_failed("the image is damaged (compressed data)");
	wim->cached_index = index;
	wim->cached_size = size;
	return 0;
}

static int read_from_resource(struct wim *wim, const struct resource *r, uint64_t offset, uint64_t size,
			      wim_writer write, void *arg)
{
	size_t skip, n;

	if (offset > r->original || size > r->original - offset)
		return image_failed("the image is damaged (place of a file)");
	if (r->format == STORED) {
		uint8_t *data;
		int ret = 0;

		if (r->original != r->size)
			return image_failed("the image is damaged (size of a file)");
		if (!(data = malloc(PIECE)))
			return out_of_memory();
		for (; size && !ret; size -= n, offset += n) {
			n = size < PIECE ? size : PIECE;
			ret = blob_read(r->file, r->offset + offset, data, n);
			if (!ret)
				ret = write(data, n, arg);
		}
		free(data);
		return ret;
	}
	for (; size; size -= n, offset += n) {
		if (read_chunk(wim, r, offset / r->chunk))
			return -1;
		skip = offset % r->chunk;
		n = wim->cached_size - skip;
		if (n > size)
			n = size;
		if (write(wim->unpacked + skip, n, arg))
			return -1;
	}
	return 0;
}

struct memory {
	uint8_t *data;
	size_t used;
};

static int write_memory(const void *data, size_t size, void *arg)
{
	struct memory *m = arg;

	memcpy(m->data + m->used, data, size);
	m->used += size;
	return 0;
}

/* Returns all of a resource, for tables and the like. */
static uint8_t *load_resource(struct wim *wim, const struct resource *r, size_t limit)
{
	struct memory m = { 0 };

	if (r->original > limit || r->flags & (FLAG_SOLID | FLAG_SPANNED)) {
		image_failed("the image is damaged (size of a table)");
		return NULL;
	}
	m.data = malloc(r->original + 1);
	if (!m.data) {
		out_of_memory();
		return NULL;
	}
	if (read_from_resource(wim, r, 0, r->original, write_memory, &m)) {
		free(m.data);
		return NULL;
	}
	return m.data;
}

/* ---- descriptions of the images ---- */

/* Printable characters of the text between <tag> and </tag>, or "". */
static char *xml_value(const char *text, const char *end, const char *tag)
{
	static const struct { const char *name; char c; } entities[] = {
		{ "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' },
	};
	size_t length = strlen(tag), i;
	const char *p = text, *stop;
	char *value, *out;

	while ((p = memchr(p, '<', end - p))) {
		p++;
		if ((size_t)(end - p) > length && !memcmp(p, tag, length) && p[length] == '>')
			break;
	}
	p = p ? p + length + 1 : end;
	stop = memchr(p, '<', end - p);
	if (!stop)
		stop = p;
	if (stop - p > 200)
		stop = p + 200;
	if (!(value = out = malloc(stop - p + 1)))
		return NULL;
	while (p < stop) {
		for (i = 0; i < sizeof(entities) / sizeof(entities[0]); i++) {
			length = strlen(entities[i].name);
			if ((size_t)(stop - p) >= length && !memcmp(p, entities[i].name, length))
				break;
		}
		if (i < sizeof(entities) / sizeof(entities[0])) {
			*out++ = entities[i].c;
			p += length;
		} else {
			*out++ = *p++;
		}
	}
	*out = 0;
	return value;
}

static int read_images(struct wim *wim, const struct resource *r)
{
	uint8_t *data = load_resource(wim, r, MAX_XML);
	char *text, *p, *end, *next, *value;
	size_t i, size = r->original / 2;
	struct wim_image *image;
	int failed = 0;

	if (!data)
		return -1;
	/* only the names of the images may have characters other than ASCII */
	if (!(text = malloc(size + 1))) {
		free(data);
		return out_of_memory();
	}
	for (i = 0; i < size; i++) {
		unsigned int c = get16(data + 2 * i);

		text[i] = c >= 0x20 && c < 0x7f ? c : c < 0x20 ? ' ' : '?';
	}
	text[size] = 0;
	free(data);

	p = strstr(text, "<ESD");
	if (p && (strstr(p, "<ENCRYPTED") || strstr(p, "<KEY"))) {
		free(text);
		return image_failed("it is encrypted, as Windows Update stores it. "
				    "The Media Creation Tool makes media that are not");
	}
	for (p = text; !failed && (p = strstr(p, "<IMAGE ")); p = end) {
		unsigned int index = 0;

		end = strstr(p, "</IMAGE>");
		if (!end)
			break;
		next = strstr(p, "INDEX=\"");
		if (next && next < end)
			index = strtoul(next + 7, NULL, 10);
		if (!index || index > wim->image_count)
			continue;
		image = &wim->images[index - 1];
		if (image->name)
			continue;
		image->name = xml_value(p, end, "DISPLAYNAME");
		if (image->name && !*image->name) {
			free(image->name);
			image->name = xml_value(p, end, "NAME");
		}
		image->edition = xml_value(p, end, "EDITIONID");
		image->type = xml_value(p, end, "INSTALLATIONTYPE");
		image->language = xml_value(p, end, "DEFAULT");
		if ((value = xml_value(p, end, "ARCH")) && *value)
			image->machine = strtoul(value, NULL, 10) & 0xffff;
		free(value);
		if ((value = xml_value(p, end, "BUILD")))
			image->build = strtoul(value, NULL, 10);
		free(value);
	}
	free(text);
	for (i = 0; i < wim->image_count; i++) {
		image = &wim->images[i];
		if ((!image->name && !(image->name = strdup(""))) ||
		    (!image->edition && !(image->edition = strdup(""))) ||
		    (!image->type && !(image->type = strdup(""))) ||
		    (!image->language && !(image->language = strdup(""))))
			return out_of_memory();
	}
	return 0;
}

/* ---- the table ---- */

static int compare_streams(const void *a, const void *b)
{
	return memcmp(((const struct wim_stream *)a)->hash, ((const struct wim_stream *)b)->hash, SHA1_SIZE);
}

static int read_solid_header(struct resource *r)
{
	uint8_t header[16];

	if (r->size < sizeof(header) || blob_read(r->file, r->offset, header, sizeof(header)))
		return image_failed("the image is damaged (solid resource)");
	r->original = get64(header);
	r->chunk = get32(header + 8);
	r->format = get32(header + 12) <= LZMS ? (enum compression)get32(header + 12) : STORED;
	if (r->format == STORED || r->chunk < 4096 || r->chunk > MAX_CHUNK || r->chunk & (r->chunk - 1))
		return image_failed("the image is compressed in a way that is not known");
	return 0;
}

static int read_table(struct wim *wim, struct blob *file, const struct resource *r)
{
	uint8_t *data = load_resource(wim, r, MAX_TABLE);
	size_t count = r->original / ENTRY_SIZE, i;
	unsigned int first = 0, group = 0;
	struct wim_stream *streams;
	struct resource *solid;
	int was_solid = 0;

	if (!data)
		return -1;
	streams = realloc(wim->streams, (wim->stream_count + count + 1) * sizeof(*streams));
	if (!streams)
		goto no_memory;
	wim->streams = streams;
	for (i = 0; i < count; i++) {
		const uint8_t *entry = data + i * ENTRY_SIZE;
		struct wim_stream *s = &streams[wim->stream_count];
		struct resource where = read_resource(wim, file, entry);

		if (where.flags & FLAG_SOLID && where.original == SOLID_SIZE) {
			if (read_solid_header(&where))
				goto failed;
			solid = wim->solid_count < MAX_SOLID ?
				realloc(wim->solid, (wim->solid_count + 1) * sizeof(*solid)) : NULL;
			if (!solid)
				goto no_memory;
			wim->solid = solid;
			if (!was_solid) {
				first = wim->solid_count;
				group = 0;
			} else {
				where.start = solid[wim->solid_count - 1].start + solid[wim->solid_count - 1].original;
				if (where.start < solid[wim->solid_count - 1].start) {
					image_failed("the image is damaged (solid resource)");
					goto failed;
				}
			}
			solid[wim->solid_count++] = where;
			group++;
			was_solid = 1;
			continue;
		}
		was_solid = 0;
		memcpy(s->hash, entry + 30, SHA1_SIZE);
		s->where = where;
		s->first = first;
		s->count = group;
		if (where.flags & FLAG_SOLID)
			s->where.original = where.size;
		if (where.flags & FLAG_METADATA) {
			if (wim->metadata_count < wim->image_count)
				wim->metadata[wim->metadata_count++] = *s;
			continue;
		}
		wim->stream_count++;
	}
	free(data);
	qsort(wim->streams, wim->stream_count, sizeof(*wim->streams), compare_streams);
	return 0;
no_memory:
	out_of_memory();
failed:
	free(data);
	return -1;
}

static int read_header(struct wim *wim, struct blob *file, uint8_t *header)
{
	uint32_t flags;

	if (file->size < HEADER_SIZE || blob_read(file, 0, header, HEADER_SIZE) || memcmp(header, "MSWIM\0\0", 8)) {
		if (file->size >= HEADER_SIZE && !memcmp(header, "WLPWM\0\0", 8))
			return image_failed("images for pipes are not supported");
		return image_failed("it is not an image of Windows");
	}
	if (get32(header + 8) < HEADER_SIZE || (get32(header + 12) != 0x10d00 && get32(header + 12) != 0xe00))
		return image_failed("version %x of the format is not known", get32(header + 12));
	flags = get32(header + 16);
	wim->chunk = get32(header + 20);
	wim->format = !(flags & 2) ? STORED : flags & 0x20000 ? XPRESS : flags & 0x40000 ? LZX :
		      flags & 0x80000 ? LZMS : STORED;
	if (wim->format == STORED)
		wim->chunk = 32768;
	if (wim->chunk < 4096 || wim->chunk > MAX_CHUNK || wim->chunk & (wim->chunk - 1) ||
	    (flags & 2 && wim->format == STORED))
		return image_failed("the image is compressed in a way that is not known");
	return 0;
}

struct wim *wim_open(struct blob *file)
{
	struct wim *wim = calloc(1, sizeof(*wim));
	uint8_t header[HEADER_SIZE];
	struct resource r;
	unsigned int i;

	if (!wim) {
		out_of_memory();
		blob_close(file);
		return NULL;
	}
	if (read_header(wim, file, header)) {
		blob_close(file);
		goto failed;
	}
	memcpy(wim->id, header + 24, sizeof(wim->id));
	wim->part_count = get16(header + 42);
	wim->image_count = get32(header + 44);
	if (get16(header + 40) != 1 || !wim->part_count) {
		blob_close(file);
		image_failed("this is part %u of %u, the first one is needed", get16(header + 40), wim->part_count);
		goto failed;
	}
	wim->parts = calloc(wim->part_count, sizeof(*wim->parts));
	if (!wim->parts) {
		blob_close(file);
		out_of_memory();
		goto failed;
	}
	wim->parts[0] = file;
	wim->parts_added = 1;
	if (!wim->image_count || wim->image_count > MAX_IMAGES) {
		image_failed("there are no images in it");
		goto failed;
	}
	wim->images = calloc(wim->image_count, sizeof(*wim->images));
	wim->metadata = calloc(wim->image_count, sizeof(*wim->metadata));
	if (!wim->images || !wim->metadata) {
		out_of_memory();
		goto failed;
	}
	for (i = 0; i < wim->image_count; i++)
		wim->images[i].machine = -1;
	r = read_resource(wim, file, header + 72);
	if (read_images(wim, &r))
		goto failed;
	r = read_resource(wim, file, header + 48);
	if (read_table(wim, file, &r))
		goto failed;
	return wim;
failed:
	wim_close(wim);
	return NULL;
}

int wim_parts(const struct wim *wim)
{
	return wim->part_count;
}

int wim_add_part(struct wim *wim, struct blob *file)
{
	uint8_t header[HEADER_SIZE];
	struct wim part = { 0 };
	struct resource r;

	if (read_header(&part, file, header))
		goto failed;
	if (memcmp(header + 24, wim->id, sizeof(wim->id)) || get16(header + 40) != wim->parts_added + 1 ||
	    wim->parts_added >= wim->part_count || part.format != wim->format || part.chunk != wim->chunk) {
		image_failed("this part does not belong to the first one");
		goto failed;
	}
	wim->parts[wim->parts_added++] = file;
	r = read_resource(wim, file, header + 48);
	return read_table(wim, file, &r);
failed:
	blob_close(file);
	return -1;
}

void wim_close(struct wim *wim)
{
	unsigned int i;

	if (!wim)
		return;
	for (i = 0; i < wim->parts_added; i++)
		blob_close(wim->parts[i]);
	for (i = 0; wim->images && i < wim->image_count; i++) {
		free(wim->images[i].name);
		free(wim->images[i].edition);
		free(wim->images[i].type);
		free(wim->images[i].language);
	}
	free(wim->parts);
	free(wim->images);
	free(wim->metadata);
	free(wim->streams);
	free(wim->solid);
	free(wim->names);
	free(wim->table);
	free(wim->packed);
	free(wim->unpacked);
	free_decompressor(wim->decompressor);
	free(wim);
}

unsigned int wim_images(const struct wim *wim, const struct wim_image **images)
{
	*images = wim->images;
	return wim->image_count;
}

/* ---- files of an image ---- */

static const struct wim_stream *find_stream(const struct wim *wim, const uint8_t *hash)
{
	return bsearch(hash, wim->streams, wim->stream_count, sizeof(*wim->streams), compare_streams);
}

static int is_zero(const uint8_t *hash)
{
	static const uint8_t zero[SHA1_SIZE];

	return !memcmp(hash, zero, sizeof(zero));
}

struct sha1_check {
	struct sha1 sha1;
	wim_writer write;
	void *arg;
};

static int write_checked(const void *data, size_t size, void *arg)
{
	struct sha1_check *check = arg;

	sha1_add(&check->sha1, data, size);
	return check->write(data, size, check->arg);
}

static int extract_stream(struct wim *wim, const struct wim_stream *s, wim_writer write, void *arg)
{
	struct sha1_check check = { .write = write, .arg = arg };
	uint8_t hash[SHA1_SIZE];

	sha1_start(&check.sha1);
	if (s->where.flags & FLAG_SPANNED)
		return image_failed("the image has a file that is divided between its parts, which is not supported");
	if (!(s->where.flags & FLAG_SOLID)) {
		if (read_from_resource(wim, &s->where, 0, s->where.original, write_checked, &check))
			return -1;
	} else {
		uint64_t offset = s->where.offset, size = s->where.original, n;
		unsigned int i;

		for (i = s->first; size && i < s->first + s->count; i++) {
			const struct resource *r = &wim->solid[i];

			if (offset < r->start || offset - r->start >= r->original)
				continue;
			n = r->original - (offset - r->start);
			if (n > size)
				n = size;
			if (read_from_resource(wim, r, offset - r->start, n, write_checked, &check))
				return -1;
			offset += n;
			size -= n;
		}
		if (size)
			return image_failed("the image is damaged (place of a file)");
	}
	sha1_end(&check.sha1, hash);
	return memcmp(hash, s->hash, SHA1_SIZE) ? image_failed("the image is damaged (wrong checksum)") : 0;
}

int wim_select(struct wim *wim, unsigned int index)
{
	struct memory m = { 0 };

	free(wim->names);
	wim->names = NULL;
	wim->names_size = 0;
	if (index >= wim->metadata_count || wim->metadata[index].where.original > MAX_METADATA)
		return image_failed("the image is damaged (no list of files)");
	m.data = malloc(wim->metadata[index].where.original + 1);
	if (!m.data)
		return out_of_memory();
	if (extract_stream(wim, &wim->metadata[index], write_memory, &m)) {
		free(m.data);
		return -1;
	}
	wim->names = m.data;
	wim->names_size = m.used;
	return 0;
}

struct name_entry {
	uint64_t children, next;
	uint32_t attributes;
	const uint8_t *data, *hash, *name;	/* UTF-16 */
	size_t length;				/* of the name, in bytes */
};

/* Reads the entry at @at; 1 if there is one, 0 at the end of the directory. */
static int read_entry(const struct wim *wim, uint64_t at, struct name_entry *entry)
{
	const uint8_t *p;
	uint64_t length, left;
	unsigned int streams;

	if (at & 7 || at > wim->names_size || wim->names_size - at < 8)
		goto damaged;
	p = wim->names + at;
	left = wim->names_size - at;
	length = get64(p);
	if (length <= 8)
		return 0;
	if (length < NAME_SIZE || length > left)
		goto damaged;
	entry->data = p;
	entry->attributes = get32(p + 8);
	entry->children = get64(p + 16);
	entry->hash = p + 64;
	entry->length = get16(p + 100);
	entry->name = p + NAME_SIZE;
	if (entry->length > length - NAME_SIZE || entry->length & 1)
		goto damaged;
	/* a file with several streams has the hash of the one without a name there */
	for (streams = get16(p + 96); ; streams--) {
		length = (length + 7) & ~7ull;
		if (length > left)
			goto damaged;
		p += length;
		left -= length;
		if (!streams)
			break;
		if (left < STREAM_SIZE)
			goto damaged;
		length = get64(p);
		if (length < STREAM_SIZE || length > left)
			goto damaged;
		if (!get16(p + 36) && is_zero(entry->hash))
			entry->hash = p + 16;
	}
	entry->next = p - wim->names;
	return 1;
damaged:
	return image_failed("the image is damaged (list of files)");
}

static void describe_file(const struct wim *wim, const struct name_entry *entry, struct wim_file *file)
{
	const struct wim_stream *s = is_zero(entry->hash) ? NULL : find_stream(wim, entry->hash);

	memset(file, 0, sizeof(*file));
	file->entry = entry->data;
	file->directory = !!(entry->attributes & 0x10);
	file->link = !!(entry->attributes & 0x400);
	file->missing = !s && !is_zero(entry->hash);
	file->stream = s;
	if (!s)
		return;
	file->size = s->where.original;
	file->place = (s->where.offset & 0xfffffffffff) |
		      (uint64_t)(s->where.flags & FLAG_SOLID ? s->first + 1 : 0) << 44;
}

/* the place of the first entry of a directory, 0 if it has none */
static uint64_t first_child(const struct wim *wim, const struct wim_file *directory)
{
	uint64_t at;

	if (directory)
		return get64(directory->entry + 16);
	/* the root comes after the security descriptors */
	at = wim->names_size >= 8 ? get32(wim->names) : 0;
	return at < 8 ? 8 : (at + 7) & ~7ull;
}

static int next_entry(const struct wim *wim, const struct wim_file *directory, uint64_t *at, struct name_entry *entry)
{
	int found;

	if (!*at && !(*at = first_child(wim, directory)))
		return 0;
	found = read_entry(wim, *at, entry);
	if (found > 0)
		*at = entry->next;
	return found;
}

/* wide characters up to 0xffff as UTF-8; 0 if the name can't be one on Linux or for a terminal */
static int convert_name(const struct name_entry *entry, char *name, size_t size)
{
	size_t i, n = 0;

	for (i = 0; i < entry->length; i += 2) {
		unsigned int c = get16(entry->name + i);

		if (c < 0x20 || (c >= 0x7f && c < 0xa0) || c == '/' || c == '\\' ||
		    (c >= 0xd800 && c < 0xe000) || (c >= 0x2028 && c < 0x202f) || n + 4 > size)
			return 0;
		if (c < 0x80) {
			name[n++] = c;
		} else if (c < 0x800) {
			name[n++] = 0xc0 | c >> 6;
			name[n++] = 0x80 | (c & 0x3f);
		} else {
			name[n++] = 0xe0 | c >> 12;
			name[n++] = 0x80 | (c >> 6 & 0x3f);
			name[n++] = 0x80 | (c & 0x3f);
		}
	}
	name[n] = 0;
	return n && strcmp(name, ".") && strcmp(name, "..");
}

int wim_list(struct wim *wim, const struct wim_file *directory, wim_visitor visit, void *arg)
{
	struct name_entry entry;
	struct wim_file file;
	uint64_t at = 0;
	char name[800];
	int ret;

	while ((ret = next_entry(wim, directory, &at, &entry)) > 0) {
		if (!convert_name(&entry, name, sizeof(name)))
			continue;
		describe_file(wim, &entry, &file);
		if ((ret = visit(name, &file, arg)))
			break;
	}
	return ret;
}

int wim_find(struct wim *wim, const char *path, struct wim_file *file)
{
	struct name_entry entry;
	struct wim_file directory;
	uint64_t at = 0;
	char name[800];
	size_t length;
	int ret;

	/* the root is a directory with one entry, itself */
	if ((ret = next_entry(wim, NULL, &at, &entry)) <= 0)
		return ret ? ret : image_failed("the image is empty");
	describe_file(wim, &entry, file);
	while (*path) {
		length = strcspn(path, "/");
		if (!file->directory || file->link)
			return 0;
		directory = *file;
		at = 0;
		while ((ret = next_entry(wim, &directory, &at, &entry)) > 0)
			if (convert_name(&entry, name, sizeof(name)) && strlen(name) == length &&
			    !strncasecmp(name, path, length))
				break;
		if (ret <= 0)
			return ret;
		describe_file(wim, &entry, file);
		path += length;
		path += strspn(path, "/");
	}
	return 1;
}

int wim_extract(struct wim *wim, const struct wim_file *file, wim_writer write, void *arg)
{
	if (file->missing)
		return image_failed("the contents of a file are missing in the image");
	return file->stream ? extract_stream(wim, file->stream, write, arg) : 0;
}
