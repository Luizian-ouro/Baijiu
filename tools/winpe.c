// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * What a DLL imports and exports, where the functions of API sets are, and the
 * names of fonts
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "winsetup.h"

#define MAX_SECTIONS	96
#define MAX_DLLS	4096
#define MAX_SYMBOLS	65536
#define MAX_NAME	512	/* those of C++ are long, but not that long */
#define MAX_SCHEMA	(16 << 20)

struct pe_export {
	const char *name;	/* NULL if it has only an ordinal */
	uint16_t ordinal;
	uint32_t address;
	const char *forward;
};

/* @size bytes at @address of the loaded image, NULL if they aren't in the file */
static const uint8_t *at(const struct pe *pe, uint32_t address, size_t size)
{
	unsigned int i;

	if (address < pe->header_size && size <= pe->header_size - address)
		return pe->data + address;
	for (i = 0; i < pe->section_count; i++) {
		const struct pe_section *s = &pe->sections[i];

		if (address >= s->address && address - s->address <= s->size &&
		    size <= s->size - (address - s->address))
			return pe->data + s->place + (address - s->address);
	}
	return NULL;
}

static const char *string_at(const struct pe *pe, uint32_t address)
{
	const char *start = (const char *)at(pe, address, 1), *end = (const char *)pe->data + pe->size;
	size_t i;

	for (i = 0; start && i < MAX_NAME && start + i < end; i++) {
		if (!start[i])
			return i ? start : NULL;
		if (start[i] < ' ' || start[i] > '~')
			return NULL;
	}
	return NULL;
}

/* the name of a DLL, which must not lead anywhere else */
static const char *dll_name_at(const struct pe *pe, uint32_t address)
{
	const char *name = string_at(pe, address);

	return name && strlen(name) < 128 && !strpbrk(name, "\\/:*?\"<>|") && name[0] != '.' ? name : NULL;
}

static int read_functions(struct pe *pe, const char *dll, uint32_t names, int delayed, unsigned int *room)
{
	unsigned int size = pe->wide ? 8 : 4, i;

	for (i = 0; ; i++) {
		const uint8_t *entry = at(pe, names + i * size, size);
		struct pe_import *import;
		uint64_t value;

		if (!entry || names + (uint64_t)i * size > UINT32_MAX)
			return image_failed("the list of what it imports from %s is damaged", dll);
		value = pe->wide ? get64(entry) : get32(entry);
		if (!value)
			break;
		if (pe->import_count >= MAX_SYMBOLS)
			return image_failed("it imports too much");
		if (pe->import_count == *room) {
			*room = *room ? 2 * *room : 256;
			import = reallocarray(pe->imports, *room, sizeof(*import));
			if (!import)
				return image_failed("out of memory");
			pe->imports = import;
		}
		import = &pe->imports[pe->import_count];
		memset(import, 0, sizeof(*import));
		import->dll = dll;
		import->delayed = delayed;
		if (value >> (size * 8 - 1)) {
			import->ordinal = value;
		} else if (value > UINT32_MAX - 2 || !(import->name = string_at(pe, value + 2))) {
			return image_failed("the list of what it imports from %s is damaged", dll);
		}
		pe->import_count++;
	}
	/* a DLL that is only loaded is needed too */
	if (!i && !delayed) {
		if (pe->import_count == *room) {
			struct pe_import *grown = reallocarray(pe->imports, *room + 256, sizeof(*grown));

			if (!grown)
				return image_failed("out of memory");
			pe->imports = grown;
			*room += 256;
		}
		pe->imports[pe->import_count++] = (struct pe_import){ .dll = dll, .name = "" };
	}
	return 0;
}

static int read_imports(struct pe *pe, uint32_t normal, uint32_t delayed)
{
	unsigned int room = 0, i;

	for (i = 0; normal; i++) {
		const uint8_t *entry = at(pe, normal + 20 * i, 20);
		const char *dll;

		if (!entry || i == MAX_DLLS)
			return image_failed("the list of its imports is damaged");
		if (!get32(entry + 12) || !get32(entry + 16))
			break;
		if (!(dll = dll_name_at(pe, get32(entry + 12))))
			return image_failed("the list of its imports is damaged");
		if (read_functions(pe, dll, get32(entry) ? get32(entry) : get32(entry + 16), 0, &room))
			return -1;
	}
	for (i = 0; delayed; i++) {
		const uint8_t *entry = at(pe, delayed + 32 * i, 32);
		uint32_t name, names, base;
		const char *dll;

		if (!entry || i == MAX_DLLS)
			return image_failed("the list of its delayed imports is damaged");
		if (!(name = get32(entry + 4)))
			break;
		/* old compilers wrote addresses instead of offsets */
		base = get32(entry) & 1 ? 0 : pe->base;
		names = get32(entry + 16) - base;
		if (!(dll = dll_name_at(pe, name - base)))
			return image_failed("the list of its delayed imports is damaged");
		if (read_functions(pe, dll, names, 1, &room))
			return -1;
	}
	return 0;
}

static int compare_exports(const void *a, const void *b)
{
	const struct pe_export *x = a, *y = b;

	if (!x->name || !y->name)
		return x->name ? -1 : y->name ? 1 : (int)x->ordinal - y->ordinal;
	return strcmp(x->name, y->name);
}

static int read_exports(struct pe *pe, uint32_t address, uint32_t size)
{
	const uint8_t *dir = at(pe, address, 40), *functions, *names, *ordinals;
	uint32_t base, count, name_count, i;

	if (!address)
		return 0;
	if (!dir)
		return image_failed("the list of its exports is damaged");
	pe->own_name = dll_name_at(pe, get32(dir + 12));
	base = get32(dir + 16);
	count = get32(dir + 20);
	name_count = get32(dir + 24);
	if (!count)
		return 0;
	if (count > MAX_SYMBOLS || name_count > MAX_SYMBOLS || base > MAX_SYMBOLS)
		return image_failed("it exports too much");
	functions = at(pe, get32(dir + 28), 4 * (size_t)count);
	names = at(pe, get32(dir + 32), 4 * (size_t)name_count);
	ordinals = at(pe, get32(dir + 36), 2 * (size_t)name_count);
	if (!functions || (name_count && (!names || !ordinals)))
		return image_failed("the list of its exports is damaged");
	pe->exports = calloc(count + name_count, sizeof(*pe->exports));
	if (!pe->exports)
		return image_failed("out of memory");
	/* each one with its ordinal and again with each of its names */
	for (i = 0; i < count + name_count; i++) {
		struct pe_export *e = &pe->exports[pe->export_count];
		uint32_t index = i < count ? i : get16(ordinals + 2 * (i - count));

		if (index >= count || !(e->address = get32(functions + 4 * index)))
			continue;
		if (i >= count && !(e->name = string_at(pe, get32(names + 4 * (i - count)))))
			return image_failed("the list of its exports is damaged");
		e->ordinal = base + index;
		if (e->address >= address && e->address - address < size &&
		    (!(e->forward = string_at(pe, e->address)) || !strchr(e->forward, '.')))
			return image_failed("the list of its exports is damaged");
		pe->export_count++;
	}
	qsort(pe->exports, pe->export_count, sizeof(*pe->exports), compare_exports);
	return 0;
}

static int read_headers(struct pe *pe)
{
	uint32_t nt, optional_size, directories, count, i, config;
	const uint8_t *file, *optional, *table, *p;
	uint32_t dir[16][2] = { 0 };

	if (pe->size < 64 || memcmp(pe->data, "MZ", 2))
		return image_failed("it is not a DLL");
	nt = get32(pe->data + 60);
	if (nt > pe->size || pe->size - nt < 24 || memcmp(pe->data + nt, "PE\0", 4))
		return image_failed("it is not a DLL");
	pe->wine = pe->size >= 96 && !memcmp(pe->data + 64, "Wine ", 5);
	file = pe->data + nt + 4;
	pe->machine = get16(file);
	pe->dll = !!(get16(file + 18) & 0x2000);
	pe->section_count = get16(file + 2);
	optional_size = get16(file + 16);
	optional = file + 20;
	if (pe->size - nt - 24 < optional_size || optional_size < 96)
		return image_failed("its headers are damaged");
	pe->wide = get16(optional) == 0x20b;
	if (!pe->wide && get16(optional) != 0x10b)
		return image_failed("its headers are damaged");
	/* of another processor, about which there is nothing more to know */
	if (pe->machine != PE_I386 && pe->machine != PE_AMD64)
		return 0;
	if (pe->wide != (pe->machine == PE_AMD64) || (pe->wide && optional_size < 112))
		return image_failed("its headers are damaged");
	pe->base = pe->wide ? get64(optional + 24) : get32(optional + 28);
	pe->header_size = get32(optional + 60);
	if (pe->header_size > pe->size)
		pe->header_size = pe->size;
	directories = pe->wide ? 112 : 96;
	count = get32(optional + directories - 4);
	for (i = 0; i < count && i < 16 && directories + 8 * (i + 1) <= optional_size; i++) {
		dir[i][0] = get32(optional + directories + 8 * i);
		dir[i][1] = get32(optional + directories + 8 * i + 4);
	}

	table = optional + optional_size;
	if (pe->section_count > MAX_SECTIONS ||
	    (size_t)(pe->data + pe->size - table) < 40 * (size_t)pe->section_count)
		return image_failed("its headers are damaged");
	pe->sections = calloc(pe->section_count + 1, sizeof(*pe->sections));
	if (!pe->sections)
		return image_failed("out of memory");
	for (i = 0; i < pe->section_count; i++) {
		struct pe_section *s = &pe->sections[i];
		uint32_t virtual = get32(table + 40 * i + 8), raw = get32(table + 40 * i + 16);

		s->address = get32(table + 40 * i + 12);
		s->place = get32(table + 40 * i + 20) & ~511u;
		s->size = virtual && virtual < raw ? virtual : raw;
		if (!raw)
			continue;
		if (s->place > pe->size || s->size > pe->size - s->place || s->size > UINT32_MAX - s->address)
			return image_failed("a part of it is missing");
	}

	/* ARM64X and ARM64EC files say that they are for x86-64 */
	config = pe->wide ? 200 : 124;
	p = dir[10][0] ? at(pe, dir[10][0], 4) : NULL;
	if (p && get32(p) >= config + (pe->wide ? 8 : 4) &&
	    (p = at(pe, dir[10][0], config + (pe->wide ? 8 : 4))))
		pe->hybrid = !!(pe->wide ? get64(p + config) : get32(p + config));

	if (read_exports(pe, dir[0][0], dir[0][1]))
		return -1;
	return read_imports(pe, dir[1][0], dir[13][0]);
}

struct pe *pe_read(void *data, size_t size)
{
	struct pe *pe = calloc(1, sizeof(*pe));

	if (!pe) {
		free(data);
		image_failed("out of memory");
		return NULL;
	}
	pe->data = data;
	pe->size = size;
	if (read_headers(pe)) {
		pe_free(pe);
		return NULL;
	}
	return pe;
}

void pe_free(struct pe *pe)
{
	if (!pe)
		return;
	free(pe->sections);
	free(pe->imports);
	free(pe->exports);
	free(pe->data);
	free(pe);
}

/*
 * What winebuild makes for a function that Wine doesn't have: it loads the name
 * of the DLL and that of the function and calls a function that ends the program.
 */
static int is_stub(const struct pe *pe, uint32_t address)
{
	const uint8_t *code = at(pe, address, 24);
	const char *name;
	int i;

	/* 32-bit functions have room for a patch before them */
	for (i = 0; i < 16 && code && *code == 0x90; i++)
		code = at(pe, ++address, 24);
	if (!code || !pe->own_name)
		return 0;
	if (pe->wide) {
		if (memcmp(code, "\x48\x83\xec\x28\x48\x8d\x0d", 7) || code[18] != 0xe8)
			return 0;
		name = string_at(pe, address + 11 + get32(code + 7));
	} else {
		if (memcmp(code, "\x83\xec\x0c\xc7\x44\x24\x04", 7) || memcmp(code + 11, "\xc7\x04\x24", 3) ||
		    code[18] != 0xe8)
			return 0;
		name = string_at(pe, get32(code + 14) - (uint32_t)pe->base);
	}
	return name && !strcasecmp(name, pe->own_name);
}

enum pe_symbol pe_symbol(const struct pe *pe, const char *name, uint16_t ordinal, const char **forward)
{
	const struct pe_export key = { .name = name, .ordinal = ordinal };
	const struct pe_export *e;

	*forward = NULL;
	e = pe->exports ? bsearch(&key, pe->exports, pe->export_count, sizeof(key), compare_exports) : NULL;
	if (!e)
		return SYMBOL_MISSING;
	if ((*forward = e->forward))
		return SYMBOL_FORWARDED;
	return is_stub(pe, e->address) ? SYMBOL_STUB : SYMBOL_FOUND;
}

/* ---- API sets, version 6 of the schema ---- */

struct api_sets {
	uint8_t *data;
	size_t size;
	uint32_t count, entries;
	char host[128];
};

int is_api_set(const char *name)
{
	return !strncasecmp(name, "api-", 4) || !strncasecmp(name, "ext-", 4);
}

struct api_sets *api_sets_read(const char *path)
{
	struct api_sets *sets = calloc(1, sizeof(*sets));
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	uint8_t *file = NULL, *table;
	uint32_t nt, sections, i;
	struct stat st;

	if (!sets || fd < 0 || fstat(fd, &st) || st.st_size < 1024 || st.st_size > MAX_SCHEMA ||
	    !(file = malloc(st.st_size)) || read(fd, file, st.st_size) != st.st_size)
		goto failed;
	nt = get32(file + 60);
	if (nt > st.st_size - 1024u || memcmp(file + nt, "PE\0", 4))
		goto failed;
	sections = get16(file + nt + 6);
	table = file + nt + 24 + get16(file + nt + 20);
	for (i = 0; i < sections && table + 40 * (i + 1) <= file + st.st_size; i++) {
		uint32_t size = get32(table + 40 * i + 16), place = get32(table + 40 * i + 20);

		if (memcmp(table + 40 * i, ".apiset", 8) || place > st.st_size || size > st.st_size - place || size < 28)
			continue;
		sets->data = file;
		memmove(file, file + place, size);
		sets->size = size;
		sets->count = get32(file + 12);
		sets->entries = get32(file + 16);
		if (get32(file) != 6 || sets->entries > size || sets->count > (size - sets->entries) / 24)
			goto failed;
		close(fd);
		return sets;
	}
failed:
	image_failed("there is no list of API sets in %s", path);
	if (fd >= 0)
		close(fd);
	free(file);
	free(sets);
	return NULL;
}

static const uint8_t *in_sets(const struct api_sets *sets, uint32_t offset, uint32_t size)
{
	return offset <= sets->size && size <= sets->size - offset ? sets->data + offset : NULL;
}

/* the last number of a name doesn't matter, as in the loader */
const char *api_set_host(const struct api_sets *sets, const char *name)
{
	size_t length = strcspn(name, "."), j;
	uint32_t i;

	while (length && name[length] != '-')
		length--;
	for (i = 0; length && i < sets->count; i++) {
		const uint8_t *entry = sets->data + sets->entries + 24 * i, *text, *value;
		uint32_t size;

		if (get32(entry + 12) != 2 * length || !(text = in_sets(sets, get32(entry + 4), 2 * length)))
			continue;
		for (j = 0; j < length; j++)
			if ((get16(text + 2 * j) | 0x20) != (name[j] | 0x20))
				break;
		if (j < length)
			continue;
		value = get32(entry + 20) ? in_sets(sets, get32(entry + 16), 20) : NULL;
		size = value ? get32(value + 16) / 2 : 0;
		if (!size || size >= sizeof(sets->host) || !(text = in_sets(sets, get32(value + 12), 2 * size)))
			return NULL;
		for (j = 0; j < size; j++)
			((struct api_sets *)sets)->host[j] = get16(text + 2 * j);
		((struct api_sets *)sets)->host[size] = 0;
		return sets->host;
	}
	return NULL;
}

/* ---- fonts ---- */

/* the full name in English, or in any other language, as UTF-8 */
static char *face_name(const uint8_t *data, size_t size, uint32_t offset)
{
	const uint8_t *table, *names = NULL, *best = NULL;
	uint32_t count, i, length = 0, start, size_of_names, room = 0;
	char *out, *p;

	if (offset > size || size - offset < 12)
		return NULL;
	table = data + offset;
	if (memcmp(table, "\0\1\0\0", 4) && memcmp(table, "OTTO", 4) && memcmp(table, "true", 4))
		return NULL;
	count = table[4] << 8 | table[5];
	for (i = 0; i < count && size - offset - 12 >= 16 * (size_t)(i + 1); i++) {
		const uint8_t *entry = table + 12 + 16 * i;

		if (memcmp(entry, "name", 4))
			continue;
		start = (uint32_t)entry[8] << 24 | entry[9] << 16 | entry[10] << 8 | entry[11];
		size_of_names = (uint32_t)entry[12] << 24 | entry[13] << 16 | entry[14] << 8 | entry[15];
		if (start <= size && size_of_names <= size - start && size_of_names >= 6) {
			names = data + start;
			room = size_of_names;
		}
	}
	if (!names)
		return NULL;
	count = names[2] << 8 | names[3];
	start = names[4] << 8 | names[5];
	for (i = 0; i < count && room - 6 >= 12 * (i + 1); i++) {
		const uint8_t *n = names + 6 + 12 * i;
		uint32_t at = start + (n[10] << 8 | n[11]), bytes = n[8] << 8 | n[9];

		/* platform Windows, full name */
		if (n[0] || n[1] != 3 || n[6] || n[7] != 4 || at > room || bytes > room - at || bytes < 2 || bytes > 256)
			continue;
		if (best && (n[4] != 4 || n[5] != 9))
			continue;
		best = names + at;
		length = bytes / 2;
	}
	if (!best || !(out = p = malloc(3 * length + 1)))
		return NULL;
	for (i = 0; i < length; i++) {
		unsigned int c = best[2 * i] << 8 | best[2 * i + 1];

		/* what isn't printable or would need two units isn't in names of fonts */
		if (c < ' ' || (c >= 0x7f && c < 0xa0) || (c >= 0xd800 && c < 0xe000) || c >= 0xfffe) {
			free(out);
			return NULL;
		}
		if (c < 0x80) {
			*p++ = c;
		} else if (c < 0x800) {
			*p++ = 0xc0 | c >> 6;
			*p++ = 0x80 | (c & 63);
		} else {
			*p++ = 0xe0 | c >> 12;
			*p++ = 0x80 | (c >> 6 & 63);
			*p++ = 0x80 | (c & 63);
		}
	}
	*p = 0;
	return out;
}

char *font_name(const uint8_t *data, size_t size)
{
	uint32_t count, i;
	char *all = NULL;

	if (size < 16 || memcmp(data, "ttcf", 4)) {
		all = face_name(data, size, 0);
	} else {
		count = (uint32_t)data[8] << 24 | data[9] << 16 | data[10] << 8 | data[11];
		for (i = 0; i < count && i < 32 && 12 + 4 * (size_t)(i + 1) <= size; i++) {
			const uint8_t *p = data + 12 + 4 * i;
			char *name = face_name(data, size, (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]), *both;

			if (!name || !all) {
				all = all ? all : name;
				continue;
			}
			if (asprintf(&both, "%s & %s", all, name) < 0)
				both = NULL;
			free(name);
			if (!both)
				break;
			free(all);
			all = both;
		}
	}
	if (!all)
		image_failed("it is not a font with a name");
	return all;
}
