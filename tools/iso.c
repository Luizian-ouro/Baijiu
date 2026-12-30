// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * The file systems of installation media
 *
 * Microsoft's media have UDF 1.02 (ECMA-167 and the restrictions of OSTA), and
 * besides it an ISO 9660 file system with nothing but a text that asks for a
 * reader of UDF.  Media that people have put together themselves may have only
 * ISO 9660, with the names of Joliet.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "winimage.h"

#define SECTOR 2048
#define MAX_DIRECTORY	(16u << 20)
#define MAX_EXTENTS	(1u << 20)
#define MAX_PARTITIONS	8
#define MAX_DESCRIPTORS	256
#define MAX_DEPTH	16

/* where a part of a file is, in bytes; offset is HOLE if it's nowhere and reads as zeros */
struct extent {
	uint64_t start, offset, length;
};
#define HOLE (~0ull)

struct iso_file {
	struct blob blob;
	struct blob *image;
	struct extent *extents;
	unsigned int count, allocated;
	uint64_t mapped;
	int directory;
};

/* an address in UDF, or a directory of ISO 9660 */
struct place {
	uint32_t block;
	uint32_t length;
	unsigned int partition;
};

struct iso {
	struct blob *image;
	int udf, joliet;
	struct place root;
	struct {
		uint32_t start, length;	/* in sectors */
	} partitions[MAX_PARTITIONS];
	unsigned int partition_count;
};

static int extents_read(struct blob *blob, uint64_t offset, void *buffer, size_t size)
{
	struct iso_file *f = (struct iso_file *)blob;
	unsigned int low = 0, high = f->count, middle;
	char *p = buffer;

	while (high - low > 1) {
		middle = low + (high - low) / 2;
		if (f->extents[middle].start <= offset)
			low = middle;
		else
			high = middle;
	}
	for (; size && low < f->count; low++) {
		const struct extent *e = &f->extents[low];
		uint64_t skip = offset - e->start, n = e->length - skip;

		if (n > size)
			n = size;
		if (e->offset == HOLE)
			memset(p, 0, n);
		else if (blob_read(f->image, e->offset + skip, p, n))
			return -1;
		p += n;
		offset += n;
		size -= n;
	}
	return size ? image_failed("the file ends too early") : 0;
}

static void extents_close(struct blob *blob)
{
	free(((struct iso_file *)blob)->extents);
	free(blob);
}

static struct iso_file *new_file(struct iso *iso)
{
	struct iso_file *f = calloc(1, sizeof(*f));

	if (!f) {
		image_failed("out of memory");
		return NULL;
	}
	f->blob.read = extents_read;
	f->blob.close = extents_close;
	f->image = iso->image;
	return f;
}

static int add_extent(struct iso_file *f, uint64_t offset, uint64_t length)
{
	struct extent *new;

	if (!length)
		return 0;
	if (offset != HOLE && (offset > f->image->size || length > f->image->size - offset))
		return image_failed("a file on the medium is outside of the image, which may be incomplete");
	if (f->count == f->allocated) {
		if (f->count >= MAX_EXTENTS)
			return image_failed("a file on the medium has too many parts");
		new = realloc(f->extents, (f->count * 2 + 16) * sizeof(*new));
		if (!new)
			return image_failed("out of memory");
		f->extents = new;
		f->allocated = f->count * 2 + 16;
	}
	f->extents[f->count].start = f->mapped;
	f->extents[f->count].offset = offset;
	f->extents[f->count++].length = length;
	f->mapped += length;
	return 0;
}

/* Returns the contents of a directory. */
static uint8_t *read_directory(struct iso_file *f, size_t *size)
{
	uint8_t *data;

	if (!f->directory || f->blob.size > MAX_DIRECTORY) {
		image_failed("a directory of the medium is damaged");
		return NULL;
	}
	*size = f->blob.size;
	data = malloc(*size + 1);
	if (data && !blob_read(&f->blob, 0, data, *size))
		return data;
	if (!data)
		image_failed("out of memory");
	free(data);
	return NULL;
}

/* Compares with a part of a path, in any case.  @step is 2 for UTF-16. */
static int same_name(const uint8_t *name, size_t size, int step, const char *part, size_t length)
{
	size_t i;

	if (size != length * step)
		return 0;
	for (i = 0; i < length; i++)
		if ((step == 2 && name[2 * i]) || !name[i * step + step - 1] ||
		    strncasecmp((const char *)name + i * step + step - 1, part + i, 1))
			return 0;
	return 1;
}

/* ---- UDF ---- */

enum { TAG_ANCHOR = 2, TAG_POINTER = 3, TAG_PARTITION = 5, TAG_VOLUME = 6, TAG_END = 8,
	TAG_FILE_SET = 256, TAG_NAME = 257, TAG_MORE = 258, TAG_FILE = 261, TAG_FILE2 = 266 };

static int udf_tag(const uint8_t *data)
{
	uint8_t sum = 0;
	int i;

	for (i = 0; i < 16; i++)
		if (i != 4)
			sum += data[i];
	return sum == data[4] ? get16(data) : 0;
}

static uint64_t udf_offset(const struct iso *iso, unsigned int partition, uint32_t block, uint32_t length)
{
	if (partition >= iso->partition_count ||
	    ((uint64_t)block * SECTOR + length + SECTOR - 1) / SECTOR > iso->partitions[partition].length) {
		image_failed("the medium has an address outside of its file system");
		return HOLE;
	}
	return ((uint64_t)iso->partitions[partition].start + block) * SECTOR;
}

static int udf_sector(const struct iso *iso, unsigned int partition, uint32_t block, uint8_t *data)
{
	uint64_t offset = udf_offset(iso, partition, block, SECTOR);

	return offset == HOLE ? -1 : blob_read(iso->image, offset, data, SECTOR);
}

static struct place udf_long_address(const uint8_t *p)
{
	struct place place = { get32(p + 4), get32(p) & 0x3fffffff, get16(p + 8) };

	return place;
}

static struct iso_file *udf_open(struct iso *iso, struct place place)
{
	struct iso_file *f = new_file(iso);
	uint8_t sector[SECTOR];
	unsigned int at, size, end, type, partition = place.partition, more = 0, format;
	uint32_t length, block;
	uint64_t offset;
	int tag;

	if (!f)
		return NULL;
	if (udf_sector(iso, partition, place.block, sector))
		goto failed;
	tag = udf_tag(sector);
	if ((tag != TAG_FILE && tag != TAG_FILE2) || get16(sector + 20) != 4 ||
	    (sector[27] != 4 && sector[27] != 5))
		goto damaged;
	f->directory = sector[27] == 4;
	f->blob.size = get64(sector + 56);
	at = tag == TAG_FILE ? 168 : 208;
	if (get32(sector + at) > SECTOR || get32(sector + at + 4) > SECTOR)
		goto damaged;
	end = at + 8 + get32(sector + at) + get32(sector + at + 4);
	at += 8 + get32(sector + at);
	if (end > SECTOR)
		goto damaged;

	format = get16(sector + 34) & 7;
	if (format == 3) {	/* in the descriptor itself */
		offset = udf_offset(iso, partition, place.block, SECTOR);
		if (add_extent(f, offset + at, end - at))
			goto failed;
	} else if (format > 1) {
		goto damaged;
	}
	size = format ? 16 : 8;
	while (format < 2 && end - at >= size && f->mapped < f->blob.size) {
		length = get32(sector + at) & 0x3fffffff;
		type = get32(sector + at) >> 30;
		block = get32(sector + at + 4);
		if (format)
			partition = get16(sector + at + 8);
		at += size;
		if (!length)
			break;
		if (type == 3) {	/* more of them are there */
			if (++more > MAX_EXTENTS / 64 || udf_sector(iso, partition, block, sector))
				goto failed;
			if (udf_tag(sector) != TAG_MORE || get32(sector + 20) > SECTOR - 24)
				goto damaged;
			at = 24;
			end = at + get32(sector + 20);
			continue;
		}
		offset = type ? HOLE : udf_offset(iso, partition, block, length);
		if ((!type && offset == HOLE) || add_extent(f, offset, length))
			goto failed;
	}
	if (f->mapped < f->blob.size)
		goto damaged;
	return f;
damaged:
	image_failed("a file on the medium is damaged or stored in a way that is not known");
failed:
	extents_close(&f->blob);
	return NULL;
}

/* 1 if it's there */
static int udf_lookup(struct iso_file *directory, const char *part, size_t length, struct place *place)
{
	size_t size, at, n;
	uint8_t *data = read_directory(directory, &size);
	int found = 0;

	if (!data)
		return -1;
	for (at = 0; !found && size - at >= 38; at += n) {
		const uint8_t *entry = data + at, *name;

		if (udf_tag(entry) != TAG_NAME)
			break;
		n = (38 + entry[19] + get16(entry + 36) + 3) & ~3u;
		if (n > size - at)
			break;
		name = entry + 38 + get16(entry + 36);
		/* neither deleted nor the parent */
		if (entry[18] & 12 || entry[19] < 2 || (name[0] != 8 && name[0] != 16))
			continue;
		if (!same_name(name + 1, entry[19] - 1, name[0] / 8, part, length))
			continue;
		*place = udf_long_address(entry + 20);
		found = 1;
	}
	free(data);
	return found;
}

/* The descriptors of the volume; 0 if they are complete. */
static int udf_volume(struct iso *iso, uint32_t block, uint32_t length)
{
	struct {
		unsigned int number;
		uint32_t start, length;
	} found[MAX_PARTITIONS];
	uint8_t sector[SECTOR], volume[SECTOR];
	unsigned int count = 0, seen, i, j, at, end, number;
	int have_volume = 0, tag;
	struct place set;

	for (seen = 0; length >= SECTOR && seen < MAX_DESCRIPTORS; seen++, block++, length -= SECTOR) {
		if (blob_read(iso->image, (uint64_t)block * SECTOR, sector, SECTOR))
			return -1;
		tag = udf_tag(sector);
		if (tag == TAG_END || !tag)
			break;
		if (tag == TAG_POINTER) {
			length = get32(sector + 20);
			block = get32(sector + 24);
			if (length < SECTOR || !block)
				break;
			block--;	/* the loop goes on to the next one */
			length += length <= UINT32_MAX - SECTOR ? SECTOR : 0;
		} else if (tag == TAG_PARTITION && count < MAX_PARTITIONS) {
			found[count].number = get16(sector + 22);
			found[count].start = get32(sector + 188);
			found[count++].length = get32(sector + 192);
		} else if (tag == TAG_VOLUME) {
			memcpy(volume, sector, SECTOR);
			have_volume = 1;
		}
	}
	if (!have_volume || get32(volume + 212) != SECTOR || get32(volume + 264) > SECTOR - 440)
		return image_failed("the UDF file system of the medium is damaged or of an unknown kind");

	/* "partition references" are indexes in this table */
	iso->partition_count = 0;
	end = 440 + get32(volume + 264);
	for (i = 0, at = 440; i < get32(volume + 268) && i < MAX_PARTITIONS && end - at >= 6; i++) {
		if (volume[at] != 1 || volume[at + 1] != 6)
			return image_failed("the medium has a UDF file system of a later version than 2.01");
		number = get16(volume + at + 4);
		for (j = 0; j < count && found[j].number != number; j++)
			;
		if (j == count)
			return image_failed("the UDF file system of the medium is damaged");
		iso->partitions[i].start = found[j].start;
		iso->partitions[i].length = found[j].length;
		iso->partition_count = i + 1;
		at += 6;
	}

	set = udf_long_address(volume + 248);
	if (udf_sector(iso, set.partition, set.block, sector))
		return -1;
	if (udf_tag(sector) != TAG_FILE_SET)
		return image_failed("the UDF file system of the medium is damaged");
	iso->root = udf_long_address(sector + 400);
	return 0;
}

/* 1 if there is none */
static int udf_mount(struct iso *iso)
{
	uint64_t last = iso->image->size / SECTOR;
	const uint64_t places[] = { 256, last - 1, last - 257, 512 };
	uint8_t sector[SECTOR];
	int result = 1;
	unsigned int i;

	for (i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
		if (places[i] >= last || blob_read(iso->image, places[i] * SECTOR, sector, SECTOR))
			continue;
		if (udf_tag(sector) != TAG_ANCHOR)
			continue;
		if (!udf_volume(iso, get32(sector + 20), get32(sector + 16)) ||
		    !udf_volume(iso, get32(sector + 28), get32(sector + 24)))
			return 0;
		result = -1;
	}
	return result;
}

/* ---- ISO 9660 ---- */

static struct iso_file *iso9660_open(struct iso *iso, struct place place, int directory)
{
	struct iso_file *f = new_file(iso);

	if (!f)
		return NULL;
	f->directory = directory;
	f->blob.size = place.length;
	if (!add_extent(f, (uint64_t)place.block * SECTOR, place.length))
		return f;
	extents_close(&f->blob);
	return NULL;
}

/* Large files have several entries, one after the other. */
static struct iso_file *iso9660_lookup(struct iso *iso, struct iso_file *directory, const char *part, size_t length)
{
	size_t size, at, n, name_size;
	uint8_t *data = read_directory(directory, &size);
	struct iso_file *f = NULL;
	int step = iso->joliet ? 2 : 1, more = 0;

	if (!data)
		return NULL;
	image_failed("%.*s is not on the medium", (int)length, part);
	for (at = 0; size - at >= 34; at += n) {
		const uint8_t *entry = data + at, *name = entry + 33;
		struct place place = { get32(entry + 2), get32(entry + 10), 0 };

		n = entry[0];
		if (!n) {	/* the rest of the sector is empty */
			n = SECTOR - at % SECTOR;
			if (n > size - at)
				break;
			continue;
		}
		name_size = entry[32];
		if (n > size - at || 33 + name_size > n)
			break;
		if (more) {	/* the next part of the same file */
			if (add_extent(f, (uint64_t)place.block * SECTOR, place.length)) {
				extents_close(&f->blob);
				f = NULL;
				break;
			}
			f->blob.size = f->mapped;
			more = entry[25] & 0x80;
			if (!more)
				break;
			continue;
		}
		/* without the version, as in "NAME.EXT;1", and without the dot of "NAME.;1" */
		if (name_size > 2u * step && name[name_size - 1 - step] == ';')
			name_size -= 2 * step;
		if (name_size > (size_t)step && name[name_size - 1] == '.')
			name_size -= step;
		if (!same_name(name, name_size, step, part, length))
			continue;
		f = iso9660_open(iso, place, entry[25] & 2);
		more = f && entry[25] & 0x80;
		if (!more)
			break;
	}
	free(data);
	return f;
}

static int iso9660_mount(struct iso *iso)
{
	uint8_t sector[SECTOR];
	unsigned int i;
	int found = 0;

	for (i = 16; i < 16 + 32; i++) {
		if (blob_read(iso->image, (uint64_t)i * SECTOR, sector, SECTOR) ||
		    memcmp(sector + 1, "CD001", 5) || sector[0] == 255)
			break;
		if (sector[0] != 1 && (sector[0] != 2 || sector[88] != '%' || sector[89] != '/'))
			continue;
		if (get16(sector + 128) != SECTOR)
			continue;
		iso->joliet = sector[0] == 2;
		iso->root.block = get32(sector + 156 + 2);
		iso->root.length = get32(sector + 156 + 10);
		found = 1;
		if (iso->joliet)
			break;
	}
	return found ? 0 : -1;
}

/* ---- */

struct iso *iso_open(struct blob *image)
{
	struct iso *iso = calloc(1, sizeof(*iso));
	int udf;

	if (!iso) {
		image_failed("out of memory");
		blob_close(image);
		return NULL;
	}
	iso->image = image;
	image_failed("it has neither a UDF nor an ISO 9660 file system");
	udf = image->size >= 17 * SECTOR ? udf_mount(iso) : -1;
	iso->udf = !udf;
	/* not if only the UDF part is damaged, because that has what matters */
	if (!udf || (udf > 0 && !iso9660_mount(iso)))
		return iso;
	iso_close(iso);
	return NULL;
}

void iso_close(struct iso *iso)
{
	if (!iso)
		return;
	blob_close(iso->image);
	free(iso);
}

struct blob *iso_file(struct iso *iso, const char *path)
{
	struct iso_file *f = iso->udf ? udf_open(iso, iso->root) : iso9660_open(iso, iso->root, 1), *next;
	struct place place;
	unsigned int depth;
	size_t length;
	int found;

	for (depth = 0; f && *path; depth++) {
		length = strcspn(path, "/");
		if (!iso->udf) {
			next = iso9660_lookup(iso, f, path, length);
		} else {
			next = NULL;
			found = udf_lookup(f, path, length, &place);
			if (found > 0)
				next = udf_open(iso, place);
			else if (!found)
				image_failed("%.*s is not on the medium", (int)length, path);
		}
		extents_close(&f->blob);
		f = depth < MAX_DEPTH ? next : NULL;
		if (next && !f)
			extents_close(&next->blob);
		path += length;
		path += strspn(path, "/");
	}
	if (f && f->directory) {
		image_failed("this is a directory");
		extents_close(&f->blob);
		return NULL;
	}
	return f ? &f->blob : NULL;
}
