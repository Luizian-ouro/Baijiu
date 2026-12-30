// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * What the registration of DLLs changed in the registry, so that it can be undone
 *
 * wineserver writes the registry to system.reg and user.reg when it ends.  These
 * are only read here and compared; changes are made by regedit.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "winsetup.h"

#define MAX_REGISTRY (1u << 30)

/* a value, or a key if the name is "" */
struct entry {
	const char *key, *name, *data;
};
struct registry {
	char *text[2];		/* of the files */
	char **keys;
	struct entry *entries;
	size_t key_count, key_room, count, room;
};

/* what Wine writes itself whenever it starts, and what isn't for libraries */
static const char *const ignored[] = {
	"HKCU\\\\Control Panel",
	"HKCU\\\\Software\\\\Wine\\\\Fonts",
	"HKCU\\\\Volatile Environment",
	"HKLM\\\\Hardware",
	"HKLM\\\\Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Installer",
	"HKLM\\\\Software\\\\Microsoft\\\\Windows NT\\\\CurrentVersion\\\\Print",
	"HKLM\\\\Software\\\\Microsoft\\\\Windows NT\\\\CurrentVersion\\\\ProfileList",
	"HKLM\\\\System\\\\ControlSet001\\\\Control\\\\Class",
	"HKLM\\\\System\\\\ControlSet001\\\\Control\\\\DeviceClasses",
	"HKLM\\\\System\\\\ControlSet001\\\\Control\\\\Print",
	"HKLM\\\\System\\\\ControlSet001\\\\Control\\\\Video",
	"HKLM\\\\System\\\\ControlSet001\\\\Enum",
	"HKLM\\\\System\\\\ControlSet001\\\\Hardware Profiles",
	"HKLM\\\\System\\\\ControlSet001\\\\Services",
};

static int is_ignored(const char *key)
{
	size_t i, length;

	for (i = 0; i < sizeof(ignored) / sizeof(*ignored); i++) {
		length = strlen(ignored[i]);
		if (!strncasecmp(key, ignored[i], length) && (!key[length] || key[length] == '\\'))
			return 1;
	}
	return 0;
}

static int add_entry(struct registry *r, const char *key, const char *name, const char *data)
{
	if (r->count == r->room) {
		size_t room = r->room ? 2 * r->room : 65536;
		struct entry *grown = reallocarray(r->entries, room, sizeof(*grown));

		if (!grown)
			return image_failed("out of memory");
		r->entries = grown;
		r->room = room;
	}
	r->entries[r->count++] = (struct entry){ key, name, data };
	return 0;
}

static char *add_key(struct registry *r, const char *hive, const char *path, size_t length)
{
	char *key;

	if (r->key_count == r->key_room) {
		size_t room = r->key_room ? 2 * r->key_room : 32768;
		char **grown = reallocarray(r->keys, room, sizeof(*grown));

		if (!grown)
			return NULL;
		r->keys = grown;
		r->key_room = room;
	}
	if (asprintf(&key, "%s\\\\%.*s", hive, (int)length, path) < 0)
		return NULL;
	r->keys[r->key_count++] = key;
	return add_entry(r, key, "", "") ? NULL : key;
}

/* the end of an escaped text, NULL if there is none on this line */
static char *find_end(char *p, char end)
{
	for (; *p && *p != '\n'; p++) {
		if (*p == end)
			return p;
		if (*p == '\\' && p[1] && p[1] != '\n')
			p++;
	}
	return NULL;
}

/* takes a line, with those that continue it, out of the text */
static char *next_line(char **text)
{
	char *line = *text, *from = line, *to = line;

	if (!*from)
		return NULL;
	while (*from && *from != '\n') {
		if (*from == '\\' && from[1] == '\n') {
			from += 2;
			while (*from == ' ')
				from++;
			continue;
		}
		*to++ = *from++;
	}
	*text = *from ? from + 1 : from;
	*to = 0;
	return line;
}

static int parse(struct registry *r, const char *hive, char *text)
{
	const char *previous = "";
	char *line, *key = NULL, *end, *p;
	size_t i;

	if (strncmp(text, "WINE REGISTRY Version 2\n", 24))
		return image_failed("it is not a registry of Wine");
	while ((line = next_line(&text))) {
		if (line[0] == '[') {
			key = NULL;
			if (!(end = find_end(line + 1, ']')) || end == line + 1)
				continue;
			*end = 0;
			line++;
			/* those above it aren't in the file if they have no values */
			for (i = 0; line[i]; i++) {
				if (line[i] == '\\' && line[i + 1] == '\\') {
					if (strncmp(previous, line, i + 2) && !add_key(r, hive, line, i))
						return image_failed("out of memory");
					i++;
				} else if (line[i] == '\\' && line[i + 1]) {
					i++;
				}
			}
			if (!(key = add_key(r, hive, line, end - line)))
				return image_failed("out of memory");
			previous = line;
		} else if (key && line[0] == '@' && line[1] == '=') {
			line[1] = 0;
			if (add_entry(r, key, line, line + 2))
				return -1;
		} else if (key && line[0] == '"' && (p = find_end(line + 1, '"')) && p[1] == '=') {
			p[1] = 0;
			if (add_entry(r, key, line, p + 2))
				return -1;
		} else if (key && !strcmp(line, "#link")) {
			/* what is in the key that it leads to is there already */
			r->entries[r->count - 1].data = "link";
			key = NULL;
		}
	}
	return 0;
}

static int compare_entries(const void *a, const void *b)
{
	const struct entry *x = a, *y = b;
	int order = x->key == y->key ? 0 : strcmp(x->key, y->key);

	return order ? order : strcmp(x->name, y->name);
}

static char *read_text(const char *dir, const char *name)
{
	char *path, *text = NULL;
	struct stat st;
	size_t used = 0;
	ssize_t n;
	int fd;

	if (asprintf(&path, "%s/%s", dir, name) < 0)
		return NULL;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0 && !fstat(fd, &st) && st.st_size < MAX_REGISTRY && (text = malloc(st.st_size + 1))) {
		while (used < (size_t)st.st_size && (n = read(fd, text + used, st.st_size - used)) > 0)
			used += n;
		text[used] = 0;
		if (used != (size_t)st.st_size || strlen(text) != used) {
			free(text);
			text = NULL;
		}
	}
	if (!text)
		image_failed("cannot read %s", path);
	if (fd >= 0)
		close(fd);
	free(path);
	return text;
}

struct registry *registry_read(const char *dir)
{
	struct registry *r = calloc(1, sizeof(*r));
	size_t i, kept = 0;

	if (!r)
		return NULL;
	if (!(r->text[0] = read_text(dir, "system.reg")) || !(r->text[1] = read_text(dir, "user.reg")) ||
	    parse(r, "HKLM", r->text[0]) || parse(r, "HKCU", r->text[1])) {
		registry_free(r);
		return NULL;
	}
	if (r->count)
		qsort(r->entries, r->count, sizeof(*r->entries), compare_entries);
	for (i = 0; i < r->count; i++)
		if (!kept || compare_entries(&r->entries[i], &r->entries[kept - 1]))
			r->entries[kept++] = r->entries[i];
	r->count = kept;
	return r;
}

void registry_free(struct registry *r)
{
	size_t i;

	if (!r)
		return;
	for (i = 0; i < r->key_count; i++)
		free(r->keys[i]);
	free(r->keys);
	free(r->entries);
	free(r->text[0]);
	free(r->text[1]);
	free(r);
}

static void add_change(struct registry_changes *changes, const char *key, const char *name,
		       const char *before, const char *after)
{
	struct registry_change *list = changes->list, *c;

	if (!(changes->count & (changes->count - 1)))
		list = reallocarray(changes->list, changes->count ? 2 * changes->count : 1, sizeof(*list));
	if (!list) {
		image_failed("out of memory");
		return;
	}
	changes->list = list;
	c = &list[changes->count++];
	c->key = strdup(key);
	c->name = strdup(name);
	c->before = before ? strdup(before) : NULL;
	c->after = after ? strdup(after) : NULL;
}

void registry_compare(const struct registry *before, const struct registry *after, struct registry_changes *changes)
{
	size_t i = 0, j = 0;

	*changes = (struct registry_changes){ 0 };
	while (i < before->count || j < after->count) {
		const struct entry *x = &before->entries[i], *y = &after->entries[j];
		int order = i == before->count ? 1 : j == after->count ? -1 : compare_entries(x, y);

		if (order && !is_ignored(order < 0 ? x->key : y->key))
			add_change(changes, order < 0 ? x->key : y->key, order < 0 ? x->name : y->name,
				   order < 0 ? x->data : NULL, order < 0 ? NULL : y->data);
		else if (!order && strcmp(x->data, y->data) && !is_ignored(x->key))
			add_change(changes, x->key, x->name, x->data, y->data);
		i += order <= 0;
		j += order >= 0;
	}
}

static int compare_changes(const struct registry_change *x, const struct registry_change *y)
{
	int order = strcmp(x->key, y->key);

	return order ? order : strcmp(x->name, y->name);
}

static int same(const char *a, const char *b)
{
	return a && b ? !strcmp(a, b) : a == b;
}

void registry_add_changes(struct registry_changes *changes, const struct registry_changes *later)
{
	struct registry_changes both = { 0 };
	size_t i = 0, j = 0;

	while (i < changes->count || j < later->count) {
		const struct registry_change *x = &changes->list[i], *y = &later->list[j];
		int order = i == changes->count ? 1 : j == later->count ? -1 : compare_changes(x, y);
		const struct registry_change *c = order <= 0 ? x : y;
		const char *after = order ? c->after : y->after;

		if (!same(c->before, after))
			add_change(&both, c->key, c->name, c->before, after);
		i += order <= 0;
		j += order >= 0;
	}
	registry_free_changes(changes);
	*changes = both;
}

void registry_free_changes(struct registry_changes *changes)
{
	size_t i;

	for (i = 0; i < changes->count; i++) {
		free(changes->list[i].key);
		free(changes->list[i].name);
		free(changes->list[i].before);
		free(changes->list[i].after);
	}
	free(changes->list);
	*changes = (struct registry_changes){ 0 };
}

/* ---- files for regedit, in UTF-16 ---- */

static void put16(FILE *file, unsigned int c)
{
	fputc(c & 255, file);
	fputc(c >> 8, file);
}

FILE *reg_file_open(const char *path)
{
	FILE *file = fopen(path, "we");

	if (!file) {
		image_failed("cannot write %s: %s", path, strerror(errno));
		return NULL;
	}
	put16(file, 0xfeff);
	reg_file_print(file, "Windows Registry Editor Version 5.00\n");
	return file;
}

void reg_file_print(FILE *file, const char *text)
{
	const unsigned char *p = (const unsigned char *)text;

	while (*p) {
		unsigned int c = *p++, more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;

		if (c == '\n')
			put16(file, '\r');
		if (more)
			c &= 0x3f >> more;
		for (; more && (*p & 0xc0) == 0x80; more--)
			c = c << 6 | (*p++ & 63);
		if (c >= 0x10000) {
			put16(file, 0xd800 | (c - 0x10000) >> 10);
			c = 0xdc00 | ((c - 0x10000) & 0x3ff);
		}
		put16(file, c);
	}
}

static void put_escaped(FILE *file, unsigned int c)
{
	if (c == '\\' || c == '"')
		put16(file, '\\');
	if (c == '\n' || c == '\r' || !c) {
		put16(file, '\\');
		c = c == '\n' ? 'n' : c ? 'r' : '0';
	}
	put16(file, c);
}

void reg_file_string(FILE *file, const char *name, const char *value)
{
	const char *texts[] = { name, value };
	char one[2] = "";
	int i;

	for (i = 0; i < 2; i++) {
		reg_file_print(file, i ? "=\"" : "\"");
		for (; *texts[i]; texts[i]++) {
			size_t length = 1;
			char *part;

			if (*texts[i] == '\\' || *texts[i] == '"')
				put_escaped(file, *texts[i]);
			else if (!(*texts[i] & 0x80)) {
				one[0] = *texts[i];
				reg_file_print(file, one);
			} else {
				while (((unsigned char)texts[i][length] & 0xc0) == 0x80)
					length++;
				if ((part = strndup(texts[i], length)))
					reg_file_print(file, part);
				free(part);
				texts[i] += length - 1;
			}
		}
		reg_file_print(file, i ? "\"\n" : "\"");
	}
}

/* the next character of a text that wineserver has escaped */
static unsigned int unescape(const char **text)
{
	static const char escapes[] = "a\ab\be\033f\fn\nr\rt\tv\v";
	const char *p = *text, *found;
	unsigned int c = (unsigned char)*p++, i;

	if (c == '\\' && *p) {
		c = (unsigned char)*p++;
		if (c == 'x') {
			for (i = c = 0; i < 4 && isxdigit((unsigned char)*p); i++, p++)
				c = c * 16 + (isdigit((unsigned char)*p) ? *p - '0' : (*p | 0x20) - 'a' + 10);
		} else if (c >= '0' && c <= '7') {
			for (i = 1, c -= '0'; i < 3 && *p >= '0' && *p <= '7'; i++)
				c = c * 8 + *p++ - '0';
		} else {
			for (found = escapes; *found; found += 2)
				if ((unsigned char)*found == c)
					break;
			if (*found)
				c = found[1];
		}
	}
	*text = p;
	return c;
}

static void put_key(FILE *file, const char *key, const char *before)
{
	reg_file_print(file, before);
	reg_file_print(file, strncmp(key, "HKLM", 4) ? "HKEY_CURRENT_USER" : "HKEY_LOCAL_MACHINE");
	for (key += 4; *key; )
		put16(file, unescape(&key));
	reg_file_print(file, "]\n");
}

/* a string of wineserver as numbers, as the two programs don't agree on how to escape */
static void put_data(FILE *file, const char *data)
{
	unsigned int type = 1, c;
	char number[16];
	const char *p = data;

	if (!strncmp(p, "str(", 4)) {
		type = strtoul(p + 4, NULL, 16);
		p += strcspn(p, ":");
		p += *p == ':';
	}
	if (*p != '"') {
		reg_file_print(file, data);
	} else {
		snprintf(number, sizeof(number), "hex(%x):", type);
		reg_file_print(file, number);
		for (p++; *p && (*p != '"' || p[1]); ) {
			c = unescape(&p);
			snprintf(number, sizeof(number), "%02x,%02x,", c & 255, c >> 8 & 255);
			reg_file_print(file, number);
		}
		reg_file_print(file, "00,00");
	}
	reg_file_print(file, "\n");
}

static const struct entry *find_entry(const struct registry *r, const char *key, const char *name)
{
	const struct entry wanted = { key, name, "" };

	return r->count ? bsearch(&wanted, r->entries, r->count, sizeof(wanted), compare_entries) : NULL;
}

static const struct registry_change *find_change(const struct registry_changes *changes, const char *key, const char *name)
{
	const struct registry_change wanted = { .key = (char *)key, .name = (char *)name };
	size_t low = 0, high = changes->count;

	while (low < high) {
		size_t middle = (low + high) / 2;
		int order = compare_changes(&wanted, &changes->list[middle]);

		if (!order)
			return &changes->list[middle];
		if (order < 0)
			high = middle;
		else
			low = middle + 1;
	}
	return NULL;
}

static int is_ours(const struct registry_changes *changes, const struct entry *e)
{
	const struct registry_change *c = find_change(changes, e->key, e->name);

	/* deleting a link could delete what it leads to */
	return c && !c->before && same(c->after, e->data) && (*e->name || !*e->data);
}

/* a key that we made and that has nothing by others in it */
static int only_ours(const struct registry_changes *changes, const struct registry *now, const char *key)
{
	const struct entry *e = find_entry(now, key, "");
	size_t length = strlen(key);

	if (!e || !is_ours(changes, e))
		return 0;
	/* first its values, then, but not at once, what is below it */
	for (; e < now->entries + now->count && !strncmp(e->key, key, length); e++)
		if ((!e->key[length] || !strncmp(e->key + length, "\\\\", 2)) && !is_ours(changes, e))
			return 0;
	return 1;
}

size_t reg_file_undo(FILE *file, const struct registry_changes *changes, const struct registry *now)
{
	const char *key = NULL, *deleted = NULL;
	const struct entry *e;
	size_t i, count = 0;

	for (i = 0; i < changes->count; i++) {
		const struct registry_change *c = &changes->list[i];
		size_t length = deleted ? strlen(deleted) : 0;

		if (deleted && !strncmp(c->key, deleted, length) &&
		    (!c->key[length] || !strncmp(c->key + length, "\\\\", 2))) {
			count++;
			continue;
		}
		e = find_entry(now, c->key, c->name);
		if (!same(e ? e->data : NULL, c->after))
			continue;
		if (!*c->name && !c->before) {
			if (only_ours(changes, now, c->key)) {
				put_key(file, c->key, "\n[-");
				deleted = c->key;
				count++;
			}
			continue;
		}
		if (!key || strcmp(key, c->key))
			put_key(file, c->key, "\n[");
		key = c->key;
		count++;
		if (!*c->name)
			continue;
		if (*c->name == '@') {
			reg_file_print(file, "@=");
		} else {
			const char *p = c->name + 1;

			reg_file_print(file, "\"");
			while (*p && (*p != '"' || p[1]))
				put_escaped(file, unescape(&p));
			reg_file_print(file, "\"=");
		}
		if (c->before)
			put_data(file, c->before);
		else
			reg_file_print(file, "-\n");
	}
	return count;
}
