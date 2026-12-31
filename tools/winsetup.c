// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * bju windows-setup - take files of a Windows that the user has into the prefix
 *
 * The core of Windows can't run here, because it talks to its kernel through
 * interfaces that change with each version.  Libraries above it can, and fonts are
 * only data.  winfiles.h says which are of use.
 *
 * A DLL is only taken if everything that it imports is here or comes with it, and
 * it's put back if it can't be loaded.  All files are unpacked and checked before
 * the first one in the prefix is changed.  From then on, windows-files/run in the
 * prefix has what is needed to undo everything, which also happens after the run
 * was interrupted.  Once it's complete, windows-files/state and the files in
 * windows-files/backup are what --remove needs.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <ftw.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "lsw.h"
#include "winfiles.h"
#include "winsetup.h"

#define COUNT(a) (sizeof(a) / sizeof(*(a)))

#define MAX_LIBRARY	(128u << 20)
#define MAX_FONT	(128u << 20)
#define NEW_PREFIX	1200	/* MB */
#define SPARE		32

#define ARCH_I386	0	/* of the description of an image */
#define ARCH_AMD64	9
#define ARCH_ARM64	12

enum kind { LIBRARY, FONT, DATA, TEXTS };	/* texts are those of a library in a language */

struct item {
	enum kind kind;
	const struct windows_files *entry;	/* NULL if the table doesn't have it */
	unsigned int set;	/* those of a set only go in together */
	unsigned int owner;	/* the library with these texts, or the one that needs this one, plus 1 */
	const char *dir;	/* in the source */
	char *name;
	char *to;		/* below drive_c */
	uint64_t size, place;
	uint16_t machine;
	int named;		/* the user wants this very file */
	struct pe *pe;
	uint8_t hash[SHA1_SIZE];
	char *problem;		/* why it's left out */
	char *note;
	char *font;
	int replaces;		/* a file that is there */
	int again;		/* its registration is tried once more */
};

struct listing {
	char *dir;
	int there;
	struct source_file *files;
	size_t count;
};

struct library {
	char *name;
	uint16_t machine;
	struct pe *pe;		/* NULL if there is none */
};

struct names {
	char **list;
	size_t count;
};

/* what an earlier run has set up */
struct installed {
	char *to;
	char *hash;
	char *group;
	int backup;		/* number of the file that was there before, 0 if there was none */
};
struct state {
	char *source, *windows, *date, *run;
	long long stamp;	/* of the LSW for which the libraries are registered */
	int updated;		/* that was a newer one than at first */
	struct installed *files;
	size_t count;
	struct registry_changes changes;
	struct names dirs;	/* that weren't there, the outer one first */
};

static struct source *source;
static struct item *items;
static unsigned int item_count, set_count;
static struct listing *listings;
static size_t listing_count;
static struct library *libraries;
static size_t library_count;
static struct api_sets *api_sets;
static struct state state;
static const char *prefix;
static char *files_dir;		/* windows-files in the prefix */
static uint16_t system32_machine;	/* 0 if it is not known */
static struct names not_there, new_dirs;
static int on_terminal;
static int may_fetch = 1;	/* until everything is unpacked */
static int at_work;		/* the programs that run are ours */
static volatile sig_atomic_t interrupted;

static void on_signal(int number)
{
	(void)number;
	interrupted = 1;
}

/* what is put back has to be complete */
static void ignore_signals(void)
{
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	interrupted = 0;
}

static int __attribute__((format(printf, 1, 2))) complain(const char *fmt, ...)
{
	va_list ap;

	fflush(stdout);
	fputs("bju: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	return -1;
}

static void *grown(void *list, size_t count, size_t size)
{
	/* room for 2^n */
	if (count & (count - 1))
		return list;
	list = reallocarray(list, count ? 2 * count : 1, size);
	if (!list) {
		complain("out of memory");
		exit(1);
	}
	return list;
}

static void add_name(struct names *names, const char *name, size_t length)
{
	names->list = grown(names->list, names->count, sizeof(*names->list));
	names->list[names->count++] = format("%.*s", (int)length, name);
}

/* one line that is written again and again */
static void progress(const char *fmt, ...)
{
	static int shown;
	va_list ap;

	if (!on_terminal || (!fmt && !shown))
		return;
	fputs("\r\033[K", stdout);
	shown = !!fmt;
	if (fmt) {
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
	fflush(stdout);
}

static const char *size_text(uint64_t size)
{
	static char texts[4][24];
	static int next;
	char *text = texts[next++ % 4];

	if (size >= 1000000)
		snprintf(text, 24, "%.1f MB", size / 1e6);
	else
		snprintf(text, 24, "%.0f kB", size / 1e3 + 0.5);
	return text;
}

static char *hash_text(const uint8_t hash[SHA1_SIZE])
{
	char *text = format("%*s", 2 * SHA1_SIZE, "");
	int i;

	for (i = 0; i < SHA1_SIZE; i++)
		snprintf(text + 2 * i, 3, "%02x", hash[i]);
	return text;
}

static int hash_file(const char *path, uint8_t hash[SHA1_SIZE])
{
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	char buffer[1 << 16];
	struct sha1 sha1;
	ssize_t n;

	if (fd < 0)
		return -1;
	sha1_start(&sha1);
	while ((n = read(fd, buffer, sizeof(buffer))) > 0)
		sha1_add(&sha1, buffer, n);
	sha1_end(&sha1, hash);
	close(fd);
	return n ? -1 : 0;
}

/* ---- the table ---- */

/* "name" stands for "name.dll" */
static int fits(const char *pattern, size_t length, const char *name)
{
	char copy[128], plain[256];
	size_t n = strlen(name);

	if (length >= sizeof(copy) || n >= sizeof(plain))
		return 0;
	memcpy(copy, pattern, length);
	copy[length] = 0;
	if (!fnmatch(copy, name, FNM_CASEFOLD) && strchr(copy, '.'))
		return 1;
	if (n < 4 || strcasecmp(name + n - 4, ".dll"))
		return 0;
	memcpy(plain, name, n - 4);
	plain[n - 4] = 0;
	return !fnmatch(copy, plain, FNM_CASEFOLD);
}

/* the entry for a library, and those that it goes with */
static const struct windows_files *find_entry(const char *name, const char **set, size_t *length)
{
	const char *p, *part;
	size_t i, size, n;

	for (i = 0; i < COUNT(windows_files); i++) {
		if (windows_files[i].dir)
			continue;
		for (p = windows_files[i].files; *p; p += size + strspn(p + size, " ")) {
			size = strcspn(p, " ");
			for (part = p; part < p + size; part += n + (part[n] == '+')) {
				n = strcspn(part, " +");
				if (!fits(part, n, name))
					continue;
				if (set) {
					*set = p;
					*length = size;
				}
				return &windows_files[i];
			}
		}
	}
	return NULL;
}

/* its other half is a library of Linux, which that of Windows doesn't know */
static int has_unix_part(const char *name)
{
	char *path = format("%s/lib/wine/x86_64-unix/%.*s.so", lsw_root(), (int)strcspn(name, "."), name), *p;
	int found;

	for (p = strrchr(path, '/'); *p; p++)
		*p = tolower((unsigned char)*p);
	found = !access(path, F_OK);
	free(path);
	return found;
}

/* why a library must not come from Windows, or NULL */
static const char *forbidden(const char *name)
{
	const struct windows_files *entry = find_entry(name, NULL, NULL);

	if (entry && entry->use == NEVER)
		return entry->reason;
	return has_unix_part(name) ? "is one of those of Wine that work with a library of Linux" : NULL;
}

static void list_table(void)
{
	static const char *const titles[] = { "set up by default:", "on request:", "never:" };
	const char *p;
	size_t i, column, n;
	enum use use;

	for (use = DEFAULT; use <= NEVER; use++) {
		printf("%s%s\n", use ? "\n" : "", titles[use]);
		for (i = 0; i < COUNT(windows_files); i++) {
			if (windows_files[i].use != use)
				continue;
			if (use != NEVER)
				printf("  %-15s %s\n", windows_files[i].group, windows_files[i].reason);
			for (p = windows_files[i].files, column = 0; *p; p += n, p += *p != 0) {
				n = strcspn(p, " +");
				if (!column || column + n > 76) {
					printf("%s%*s", column ? "\n" : "", use == NEVER ? 2 : 17, "");
					column = use == NEVER ? 2 : 17;
				}
				printf(" %.*s", (int)n, p);
				column += n + 1;
			}
			if (use == NEVER)
				printf("\n      %s", windows_files[i].reason);
			putchar('\n');
		}
	}
	printf("   and those of ours that have a part for Linux\n");
}

/* ---- choosing ---- */

static struct listing *list(const char *dir)
{
	struct listing *l;
	size_t i;

	for (i = 0; i < listing_count; i++)
		if (!strcasecmp(listings[i].dir, dir))
			return &listings[i];
	listings = grown(listings, listing_count, sizeof(*listings));
	l = &listings[listing_count++];
	l->dir = format("%s", dir);
	l->there = source_list(source, dir, &l->files, &l->count);
	if (l->there < 0)
		complain("%s: %s", dir, image_error());
	return l;
}

static const struct source_file *find_file(const char *dir, const char *name)
{
	const struct listing *l = list(dir);
	size_t i;

	for (i = 0; i < l->count; i++)
		if (!strcasecmp(l->files[i].name, name))
			return &l->files[i];
	return NULL;
}

static unsigned int find_item(uint16_t machine, const char *name)
{
	unsigned int i;

	for (i = 0; i < item_count; i++)
		if (items[i].kind == LIBRARY && items[i].machine == machine && !strcasecmp(items[i].name, name))
			return i + 1;
	return 0;
}

static struct item *add_item(enum kind kind, const struct windows_files *entry, const char *dir,
			     const struct source_file *file, const char *to)
{
	struct item *item;
	char *p;

	items = grown(items, item_count, sizeof(*items));
	item = &items[item_count++];
	memset(item, 0, sizeof(*item));
	item->kind = kind;
	item->entry = entry;
	item->dir = list(dir)->dir;
	item->name = format("%s", file->name);
	item->to = format("%s/%s", to, file->name);
	/* the names in the prefix are like that, and Linux tells them apart */
	if (kind == LIBRARY || kind == TEXTS)
		for (p = strrchr(item->to, '/'); *p; p++)
			*p = tolower((unsigned char)*p);
	item->size = file->size;
	item->place = file->place;
	item->set = ++set_count;
	if (file->kind == SOURCE_LINK)
		item->problem = format("it is a link, and those are not followed");
	else if (file->kind != SOURCE_FILE)
		item->problem = format("its contents are not there");
	else if (kind == LIBRARY && file->size > MAX_LIBRARY)
		item->problem = format("it is too large");
	return item;
}

/* the 64-bit and 32-bit libraries; a 32-bit Windows has its own in System32 */
static const struct {
	const char *dir, *to;
	uint16_t machine;
} library_dirs[] = {
	{ "Windows/System32", "windows/system32", PE_AMD64 },
	{ "Windows/SysWOW64", "windows/syswow64", PE_I386 },
	{ "Windows/System32", "windows/syswow64", PE_I386 },
};

static int is_library_dir(size_t i)
{
	return (i == 2) == (system32_machine == PE_I386);
}

/* the libraries of a set, for each kind of processor for which all of them are there */
static void add_libraries(const struct windows_files *entry, const char *set, size_t length, int named, unsigned int owner)
{
	const struct source_file *files[16];
	size_t i, j, n, count, found = 0;
	const char *p, *missing = NULL;
	unsigned int number;
	char *name;

	for (i = 0; i < COUNT(library_dirs); i++) {
		if (!is_library_dir(i) || (owner && items[owner - 1].machine != library_dirs[i].machine))
			continue;
		for (p = set, count = 0, missing = NULL; p < set + length && count < COUNT(files); p += n + 1) {
			n = strcspn(p, " +");
			name = format("%.*s%s", (int)n, p, memchr(p, '.', n) ? "" : ".dll");
			files[count] = find_file(library_dirs[i].dir, name);
			if (!files[count] || files[count]->kind == SOURCE_DIRECTORY)
				missing = missing ? missing : name;
			count++;
		}
		if (missing)
			continue;
		found = 1;
		for (j = 0, number = 0; j < count; j++) {
			unsigned int old = find_item(library_dirs[i].machine, files[j]->name);
			struct item *item;

			if (!old) {
				item = add_item(LIBRARY, entry, library_dirs[i].dir, files[j], library_dirs[i].to);
				item->machine = library_dirs[i].machine;
				item->owner = owner;
				old = item_count;
			}
			items[old - 1].named |= named;
			if (named)
				items[old - 1].owner = 0;
			number = number ? number : items[old - 1].set;
			items[old - 1].set = number;
		}
	}
	if (!found && !owner) {
		add_name(&not_there, set, length);
	}
}

static void add_group(const struct windows_files *entry)
{
	const struct listing *l;
	size_t i, n, j, first = item_count;
	char *dir, *to;
	const char *p;

	for (i = 0; i < item_count; i++)
		if (entry->dir && items[i].entry == entry)
			return;		/* it was named twice */
	if (!entry->dir) {
		for (p = entry->files; *p; p += n + strspn(p + n, " ")) {
			n = strcspn(p, " ");
			add_libraries(entry, p, n, 0, 0);
		}
		return;
	}
	dir = format("Windows/%s", entry->dir);
	to = format("windows/%s", entry->dir);
	l = list(dir);
	for (i = 0; i < l->count; i++) {
		for (p = entry->files; *p; p += n + strspn(p + n, " ")) {
			n = strcspn(p, " ");
			if (l->files[i].kind == SOURCE_DIRECTORY || !fits(p, n, l->files[i].name))
				continue;
			/* the prefix has no room for names that differ only in case */
			for (j = first; j < item_count && strcasecmp(items[j].name, l->files[i].name); j++)
				;
			if (j == item_count)
				add_item(strcmp(entry->group, "fonts") ? DATA : FONT, entry, dir, &l->files[i], to);
			break;
		}
	}
	if (first == item_count) {
		add_name(&not_there, entry->group, strlen(entry->group));
	}
	free(dir);
	free(to);
}

/* the names on the command line: groups, "default", or files */
static int choose(char **names)
{
	size_t i, length;
	int failed = 0;

	for (i = 0; !*names && i < COUNT(windows_files); i++)
		if (windows_files[i].use == DEFAULT)
			add_group(&windows_files[i]);
	for (; *names; names++) {
		const struct windows_files *entry;
		const char *set, *why;
		char *name;
		int found = 0;

		for (i = 0; i < COUNT(windows_files); i++) {
			if (windows_files[i].use == NEVER ||
			    strcasecmp(*names, strcasecmp(*names, "default") || windows_files[i].use != DEFAULT ?
				       windows_files[i].group : "default"))
				continue;
			add_group(&windows_files[i]);
			found = 1;
		}
		if (found)
			continue;
		name = format("%s%s", *names, strchr(*names, '.') ? "" : ".dll");
		if (strpbrk(name, "/\\*?[ +") || !*names[0]) {
			failed = complain("%s is neither a group nor the name of a file, see bju windows-setup --list", *names);
		} else if ((why = forbidden(name))) {
			failed = complain("%s always stays that of LSW: it %s", name, why);
		} else {
			entry = find_entry(name, &set, &length);
			if (entry)
				add_libraries(entry, set, length, 1, 0);
			else
				add_libraries(NULL, name, strlen(name), 1, 0);
		}
	}
	return failed;
}

/* ---- reading and checking ---- */

struct buffer {
	uint8_t *data;
	size_t size, room;
};

static int add_to_buffer(const void *data, size_t size, void *arg)
{
	struct buffer *b = arg;

	if (interrupted)
		return image_failed("interrupted");
	if (size > b->room - b->size)
		return image_failed("it is larger than its size says");
	memcpy(b->data + b->size, data, size);
	b->size += size;
	return 0;
}

static struct pe *read_library(const struct item *item)
{
	struct buffer b = { .room = item->size, .data = malloc(item->size + 1) };

	if (!b.data) {
		image_failed("out of memory");
		return NULL;
	}
	if (source_read(source, item->dir, item->name, add_to_buffer, &b)) {
		free(b.data);
		return NULL;
	}
	return pe_read(b.data, b.size);
}

static const char *machine_name(uint16_t machine)
{
	switch (machine) {
	case PE_I386: return "32-bit x86";
	case PE_AMD64: return "x86-64";
	case 0xaa64: return "ARM64";
	case 0x01c0: case 0x01c4: return "ARM";
	}
	return "another processor";
}

static void check_file(struct item *item)
{
	struct pe *pe = read_library(item);
	struct sha1 sha1;

	if (!pe) {
		item->problem = format("%s", image_error());
		return;
	}
	if (pe->machine != item->machine)
		item->problem = format("it is for %s and not for %s", machine_name(pe->machine), machine_name(item->machine));
	else if (pe->hybrid)
		item->problem = format("it is for ARM64 with parts for x86");
	else if (!pe->dll)
		item->problem = format("it is a program and not a library");
	else if (pe->wine)
		item->problem = format("it is a part of Wine and not of Windows");
	if (item->problem) {
		pe_free(pe);
		return;
	}
	sha1_start(&sha1);
	sha1_add(&sha1, pe->data, pe->size);
	sha1_end(&sha1, item->hash);
	item->pe = pe;
}

static struct pe *read_own(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct pe *pe = NULL;
	struct stat st;
	uint8_t *data;

	if (fd < 0)
		return NULL;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size && st.st_size < 4 * (off_t)MAX_LIBRARY &&
	    (data = malloc(st.st_size))) {
		if (read(fd, data, st.st_size) == st.st_size)
			pe = pe_read(data, st.st_size);
		else
			free(data);
	}
	close(fd);
	return pe;
}

static const struct installed *find_installed(const char *to)
{
	size_t i;

	for (i = 0; i < state.count; i++)
		if (!strcasecmp(state.files[i].to, to))
			return &state.files[i];
	return NULL;
}

/* the one that programs get without this run; NULL if there is none */
static struct pe *our_library(uint16_t machine, const char *name)
{
	const char *system = machine == PE_I386 ? "syswow64" : "system32";
	struct library *l;
	char *path, *to, *lower = format("%s", name), *p;
	size_t i;

	for (i = 0; i < library_count; i++)
		if (libraries[i].machine == machine && !strcasecmp(libraries[i].name, name)) {
			free(lower);
			return libraries[i].pe;
		}
	for (p = lower; *p; p++)
		*p = tolower((unsigned char)*p);
	libraries = grown(libraries, library_count, sizeof(*libraries));
	l = &libraries[library_count++];
	*l = (struct library){ .name = lower, .machine = machine };
	to = format("windows/%s/%s", system, lower);
	path = format("%s/lib/wine/%s-windows/%s", lsw_root(), machine == PE_I386 ? "i386" : "x86_64", lower);
	if (!find_installed(to))
		l->pe = read_own(path);
	free(path);
	path = format("%s/drive_c/%s", prefix, to);
	if (!l->pe)
		l->pe = read_own(path);
	free(path);
	free(to);
	return l->pe;
}

enum found { FOUND, FOUND_STUB, NO_SYMBOL, NO_LIBRARY, NOT_READ };
static char lacking[256];	/* the library that wasn't there */

static enum found find_symbol(uint16_t machine, const char *library, const char *name, uint16_t ordinal, int depth)
{
	const char *forward, *dot, *host;
	unsigned int number;
	const struct pe *pe;
	enum found found;
	char *full;

	snprintf(lacking, sizeof(lacking), "%s", library);
	if (is_api_set(library)) {
		host = api_sets ? api_set_host(api_sets, library) : NULL;
		if (!host)
			return NO_LIBRARY;
		full = format("%s", host);
	} else {
		full = format("%s%s", library, strchr(library, '.') ? "" : ".dll");
	}
	number = find_item(machine, full);
	pe = number && !items[number - 1].problem ? items[number - 1].pe : our_library(machine, full);
	free(full);
	if (!pe)
		return number && !items[number - 1].problem ? NOT_READ : NO_LIBRARY;
	if (name && !*name)
		return FOUND;
	switch (pe_symbol(pe, name, ordinal, &forward)) {
	case SYMBOL_MISSING:
		return NO_SYMBOL;
	case SYMBOL_STUB:
		return FOUND_STUB;
	case SYMBOL_FOUND:
		return FOUND;
	case SYMBOL_FORWARDED:
		break;
	}
	dot = strrchr(forward, '.');
	if (depth > 8 || !dot || dot == forward || !dot[1])
		return NO_SYMBOL;
	full = format("%.*s.dll", (int)(dot - forward), forward);
	found = find_symbol(machine, full, dot[1] == '#' ? NULL : dot + 1,
			    dot[1] == '#' ? strtoul(dot + 2, NULL, 10) : 0, depth + 1);
	free(full);
	return found;
}

/* "a.dll (Function, #3 and 5 more), b.dll" */
struct lack {
	char *text;
	const char *library;
	unsigned int named, more;
};

static void end_lack(struct lack *lack)
{
	char *old = lack->text;

	if (lack->library && (lack->named || lack->more)) {
		lack->text = lack->more ? format("%s and %u more)", old, lack->more) : format("%s)", old);
		free(old);
	}
	lack->library = NULL;
	lack->named = lack->more = 0;
}

static void add_lack(struct lack *lack, const struct pe_import *import, int whole)
{
	char *old = lack->text;

	if (lack->library && !strcasecmp(lack->library, import->dll)) {
		if (whole)
			return;
		if (lack->named == 3) {
			lack->more++;
			return;
		}
	} else {
		end_lack(lack);
		old = lack->text;
		lack->text = format("%s%s%s", old ? old : "", old ? ", " : "", import->dll);
		lack->library = import->dll;
		free(old);
		old = lack->text;
	}
	if (whole)
		return;
	if (import->name)
		lack->text = format("%s%s%.60s", old, lack->named ? ", " : " (", import->name);
	else
		lack->text = format("%s%s#%u", old, lack->named ? ", " : " (", import->ordinal);
	lack->named++;
	free(old);
}

/* @what is wrong with @name: another library of the same Windows can help, if it may be taken */
static int fetch(unsigned int number, const char *library, enum found what)
{
	const struct windows_files *entry;
	const char *set = NULL, *host = library;
	unsigned int before = item_count;
	size_t length = 0;
	char *name;

	if (!may_fetch || (is_api_set(library) && !(host = api_sets ? api_set_host(api_sets, library) : NULL)))
		return 0;
	name = format("%s%s", host, strchr(host, '.') ? "" : ".dll");
	entry = find_entry(name, &set, &length);
	/* one that isn't in the table must not take the place of ours */
	if (!forbidden(name) && (entry || what == NO_LIBRARY) && !find_item(items[number].machine, name))
		add_libraries(entry, entry ? set : name, entry ? length : strlen(name), 0, number + 1);
	free(name);
	return item_count != before;
}

/* are all functions there that it needs? returns 1 if the list of items has changed */
static int check_imports(unsigned int number)
{
	struct lack missing = { 0 }, delayed = { 0 }, stubs = { 0 };
	const struct pe *pe = items[number].pe;
	unsigned int i;
	int changed = 0;

	for (i = 0; i < pe->import_count; i++) {
		const struct pe_import *import = &pe->imports[i];
		enum found found = find_symbol(items[number].machine, import->dll, import->name, import->ordinal, 0);

		if (found == FOUND)
			continue;
		if (found == FOUND_STUB) {
			add_lack(&stubs, import, 0);
			continue;
		}
		/* Windows itself doesn't always have these, so callers look first */
		if (import->delayed && found == NO_LIBRARY && !strncasecmp(lacking, "ext-", 4))
			continue;
		/* maybe another library has just asked for it */
		if (found == NOT_READ || fetch(number, lacking, found)) {
			changed = 1;
			break;
		}
		add_lack(import->delayed ? &delayed : &missing, import,
			 found == NO_LIBRARY && !strcmp(lacking, import->dll));
	}
	end_lack(&missing);
	end_lack(&delayed);
	end_lack(&stubs);
	free(items[number].note);
	items[number].note = NULL;
	if (changed) {
		/* once more with those */
	} else if (missing.text) {
		items[number].problem = format("it needs what is missing here: %s", missing.text);
		changed = 1;
	} else if (delayed.text && !items[number].named) {
		items[number].problem = format("it may need what is missing here: %s; it is taken if you name the file itself", delayed.text);
		changed = 1;
	} else if (delayed.text) {
		items[number].note = format("programs end if they come to what is missing here: %s", delayed.text);
	} else if (stubs.text) {
		items[number].note = format("programs end if they come to what is only a stub here: %s", stubs.text);
	}
	free(missing.text);
	free(delayed.text);
	free(stubs.text);
	return changed;
}

/* leaves out what goes only with something that is left out */
static int check_sets(void)
{
	unsigned int i, j;
	int changed = 0;

	for (i = 0; i < item_count; i++) {
		if (items[i].problem)
			continue;
		for (j = 0; j < item_count && !items[i].problem; j++)
			if (items[j].problem && items[j].set == items[i].set)
				items[i].problem = format("it is only of use with %s", items[j].name);
		if (!items[i].problem && items[i].owner && items[items[i].owner - 1].problem)
			items[i].problem = format("only %s needs it", items[items[i].owner - 1].name);
		changed |= !!items[i].problem;
	}
	return changed;
}

/* returns -1 if it was interrupted */
static int check_libraries(void)
{
	unsigned int i;
	int changed;

	do {
		changed = 0;
		for (i = 0; i < item_count && !interrupted; i++) {
			if (items[i].kind != LIBRARY || items[i].problem || items[i].pe)
				continue;
			progress("checking %s", items[i].name);
			check_file(&items[i]);
			changed = 1;
		}
		for (i = 0; i < item_count && !interrupted; i++)
			if (items[i].kind == LIBRARY && !items[i].problem && items[i].pe)
				changed |= check_imports(i);
		changed |= check_sets();
	} while (changed && !interrupted);
	progress(NULL);
	return interrupted ? -1 : 0;
}

/* the texts of a library, for each language that this Windows has */
static void add_texts(void)
{
	unsigned int i, count = item_count;
	size_t j, k;

	for (i = 0; i < count; i++) {
		char *name;

		if (items[i].kind != LIBRARY || items[i].problem)
			continue;
		name = format("%s.mui", items[i].name);
		for (j = 0; j < list(items[i].dir)->count; j++) {
			struct source_file *dir = &list(items[i].dir)->files[j];
			const struct source_file *file;
			const char *p = dir->name;
			char *from, *to;

			/* en-US, sr-Latn-RS */
			for (k = 0; p[k] && (isalpha((unsigned char)p[k]) || p[k] == '-'); k++)
				;
			if (dir->kind != SOURCE_DIRECTORY || p[k] || k < 5 || k > 12 || (p[2] != '-' && p[3] != '-'))
				continue;
			from = format("%s/%s", items[i].dir, p);
			file = find_file(from, name);
			if (file && file->kind == SOURCE_FILE && file->size <= MAX_LIBRARY) {
				to = format("windows/%s/%s", items[i].machine == PE_I386 ? "syswow64" : "system32", p);
				add_item(TEXTS, items[i].entry, from, file, to)->owner = i + 1;
				free(to);
			}
			free(from);
		}
		free(name);
	}
}

/* ---- what an earlier run has done ---- */

/* the parts of a line between tabs */
static int split(char *line, char **parts, int most)
{
	int count = 0;

	line[strcspn(line, "\n")] = 0;
	while (count < most && (parts[count] = strsep(&line, "\t")))
		count++;
	return count;
}

/* a path below drive_c that can't lead elsewhere */
static int is_safe(const char *to)
{
	size_t length = strlen(to);

	return !strncmp(to, "windows/", 8) && length > 8 && !strstr(to, "//") && to[length - 1] != '/' &&
	       !strstr(to, "/../") && strcmp(to + length - 3, "/..");
}

static char *optional(const char *text)
{
	return text[0] == '=' ? format("%s", text + 1) : NULL;
}

static void add_installed(const char *to, const char *hash, const char *group, int backup)
{
	state.files = grown(state.files, state.count, sizeof(*state.files));
	state.files[state.count++] = (struct installed){
		format("%s", to), format("%s", hash), format("%s", group), backup
	};
}

/* 1: something is set up, 0: nothing, -1: the file is damaged */
static int read_state(void)
{
	char *path = format("%s/state", files_dir), *line = NULL, *parts[6];
	FILE *f = fopen(path, "re");
	size_t room = 0;
	int complete = 0, n;

	free(path);
	state = (struct state){ .source = "", .windows = "", .date = "", .run = "" };
	if (!f)
		return errno == ENOENT || errno == ENOTDIR ? 0 : complain("%s/state: %s", files_dir, strerror(errno));
	while (getline(&line, &room, f) > 0) {
		n = split(line, parts, COUNT(parts));
		if (n == 3 && !strcmp(parts[0], "stamp")) {
			state.stamp = atoll(parts[1]);
			state.updated = atoi(parts[2]);
		} else if (n == 2 && !strcmp(parts[0], "source")) {
			state.source = format("%s", parts[1]);
		} else if (n == 2 && !strcmp(parts[0], "windows")) {
			state.windows = format("%s", parts[1]);
		} else if (n == 2 && !strcmp(parts[0], "date")) {
			state.date = format("%s", parts[1]);
		} else if (n == 2 && !strcmp(parts[0], "run")) {
			state.run = format("%s", parts[1]);
		} else if (n == 2 && !strcmp(parts[0], "directory") && is_safe(parts[1])) {
			add_name(&state.dirs, parts[1], strlen(parts[1]));
		} else if (n == 5 && !strcmp(parts[0], "file") && is_safe(parts[4])) {
			add_installed(parts[4], parts[1], parts[2], atoi(parts[3]));
		} else if (n == 5 && !strcmp(parts[0], "registry")) {
			struct registry_changes *c = &state.changes;

			c->list = grown(c->list, c->count, sizeof(*c->list));
			c->list[c->count++] = (struct registry_change){
				format("%s", parts[1]), format("%s", parts[2]), optional(parts[3]), optional(parts[4])
			};
		} else if (n == 1 && !strcmp(parts[0], "end")) {
			complete = 1;
		}
	}
	free(line);
	fclose(f);
	return complete ? 1 : complain("%s/state is damaged", files_dir);
}

static int sync_file(FILE *f)
{
	int failed = fflush(f) || ferror(f) || fsync(fileno(f));

	return fclose(f) || failed ? -1 : 0;
}

/* a text of a user or an image as a part of a line */
static char *one_line(const char *text)
{
	char *copy = format("%s", text), *p;

	for (p = copy; *p; p++)
		if ((unsigned char)*p < ' ')
			*p = '?';
	return copy;
}

/* what tells Wine that a prefix is of another version */
static long long current_stamp(void)
{
	char *path = format("%s/share/wine/wine.inf", lsw_root());
	struct stat st;
	int failed = stat(path, &st);

	free(path);
	return failed ? 0 : st.st_mtime;
}

/* the old state or the new one is there all the time */
static int write_state(void)
{
	char *path = format("%s/state", files_dir), *new = format("%s.new", path);
	FILE *f = fopen(new, "we");
	int failed;
	size_t i;

	if (!f)
		return complain("cannot write %s: %s", path, strerror(errno));
	fprintf(f, "stamp\t%lld\t%d\nsource\t%s\nwindows\t%s\ndate\t%s\nrun\t%s\n", state.stamp, state.updated,
		state.source, state.windows, state.date, state.run);
	for (i = 0; i < state.dirs.count; i++)
		fprintf(f, "directory\t%s\n", state.dirs.list[i]);
	for (i = 0; i < state.count; i++)
		fprintf(f, "file\t%s\t%s\t%d\t%s\n", state.files[i].hash, state.files[i].group,
			state.files[i].backup, state.files[i].to);
	for (i = 0; i < state.changes.count; i++) {
		const struct registry_change *c = &state.changes.list[i];

		fprintf(f, "registry\t%s\t%s\t%s%s\t%s%s\n", c->key, c->name, c->before ? "=" : "-",
			c->before ? c->before : "", c->after ? "=" : "-", c->after ? c->after : "");
	}
	fputs("end\n", f);
	failed = sync_file(f) || rename(new, path) ? complain("cannot write %s: %s", path, strerror(errno)) : 0;
	free(path);
	free(new);
	return failed;
}

/* ---- the prefix ---- */

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	(void)st, (void)type, (void)ftw;
	return remove(path) && errno != ENOENT ? -1 : 0;
}

static void remove_tree(const char *path)
{
	if (!access(path, F_OK) && nftw(path, remove_entry, 16, FTW_DEPTH | FTW_PHYS))
		complain("cannot remove all of %s: %s", path, strerror(errno));
}

/* the name that a file or directory has in a directory that knows no case */
static char *existing_name(const char *dir, const char *name)
{
	char *path = format("%s/%s", dir, name);
	struct dirent *entry;
	struct stat st;
	DIR *stream;

	if (!lstat(path, &st) || !(stream = opendir(dir)))
		return path;
	while ((entry = readdir(stream)))
		if (!strcasecmp(entry->d_name, name)) {
			free(path);
			path = format("%s/%s", dir, entry->d_name);
			break;
		}
	closedir(stream);
	return path;
}

static char *target(const char *to)
{
	char *path = format("%s/drive_c", prefix), *copy = format("%s", to), *rest = copy, *part, *next;

	while ((part = strsep(&rest, "/"))) {
		next = existing_name(path, part);
		free(path);
		path = next;
	}
	free(copy);
	return path;
}

static int copy_file(const char *from, const char *to)
{
	char buffer[1 << 16];
	int in, out, failed;
	ssize_t n = 0;

	in = open(from, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	out = in < 0 ? -1 : open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	while (out >= 0 && (n = read(in, buffer, sizeof(buffer))) > 0)
		if (write(out, buffer, n) != n)
			break;
	failed = in < 0 || out < 0 || n;
	if (in >= 0)
		close(in);
	if (out >= 0)
		failed |= close(out);
	return failed ? -1 : 0;
}

enum { RUN_FAILED = 256, RUN_TOO_LONG, RUN_INTERRUPTED };

static int whole;		/* what runs must not be cut off */

/* runs Wine, or its server with an option; returns the exit code or one of those above */
static int run(char **args, const char *server_option, int seconds)
{
	const struct timespec nap = { .tv_nsec = 10000000 };
	int status, i, null;
	pid_t pid, done;

	fflush(stdout);
	pid = fork();
	if (pid < 0)
		return RUN_FAILED;
	if (!pid) {
		/* Ctrl+C is for this program, which then ends that one */
		setpgid(0, 0);
		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		signal(SIGHUP, SIG_DFL);
		null = open("/dev/null", O_RDWR);
		for (i = 0; i < 3 && null >= 0; i++)
			dup2(null, i);
		if (server_option)
			exec_wineserver(server_option);
		exec_wine(args);
	}
	for (i = 0; ; i++) {
		done = waitpid(pid, &status, WNOHANG);
		if (done == pid)
			break;
		if ((done < 0 && errno != EINTR) || (interrupted && !whole) || i > seconds * 100) {
			kill(-pid, SIGKILL);
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			return interrupted && !whole ? RUN_INTERRUPTED : RUN_TOO_LONG;
		}
		nanosleep(&nap, NULL);
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : RUN_FAILED;
}

static int is_created(void)
{
	char *path = format("%s/system.reg", prefix);
	int there = !access(path, F_OK);

	free(path);
	return there;
}

/* the registry is only in its files when nothing runs */
static int wait_until_idle(int seconds)
{
	int code;

	if (run(NULL, "-k0", 10) && !interrupted)
		return 0;
	code = run(NULL, "-w", seconds);
	if (code == RUN_INTERRUPTED)
		return complain("interrupted");
	return code || !run(NULL, "-k0", 10) ? complain("programs are running in the prefix; \"bju kill\" ends them") : 0;
}

/* creates the prefix, or lets a new version of LSW update it */
static int settle_prefix(void)
{
	char *idle[] = { "cmd", "/c", "exit", "0", NULL };
	int code;

	if (is_created()) {
		progress("waiting for programs to end");
		code = wait_until_idle(15);
		progress(NULL);
		if (code)
			return -1;
	}
	/* half a prefix would look like a whole one to the next program */
	progress(is_created() ? "starting" : "creating the prefix");
	whole = 1;
	code = run(idle, NULL, 600);
	whole = 0;
	progress(NULL);
	if (interrupted)
		return complain("interrupted");
	if (code || !is_created())
		return complain("no program runs in the prefix %s", prefix);
	return wait_until_idle(60);
}

/* lets the next program update the prefix, unless the user doesn't want that at all */
static int demand_update(void)
{
	char *path = format("%s/.update-timestamp", prefix), text[8] = "";
	int fd = open(path, O_RDWR | O_CLOEXEC), failed = 0;

	if (fd < 0)
		failed = errno != ENOENT;
	else if (read(fd, text, sizeof(text) - 1) < 0 || (strcmp(text, "disable") && ftruncate(fd, 0)))
		failed = 1;
	if (failed)
		complain("cannot write %s: %s", path, strerror(errno));
	if (fd >= 0)
		close(fd);
	free(path);
	return failed;
}

/* a file for regedit is there where every prefix can find it */
static char *reg_file_path(void)
{
	return target("windows/lsw-setup.reg");
}

static int import(FILE *f)
{
	char *args[] = { "regedit", "/S", "C:\\windows\\lsw-setup.reg", NULL }, *path = reg_file_path();
	int failed = sync_file(f);

	if (failed)
		complain("cannot write %s: %s", path, strerror(errno));
	else if (run(args, NULL, 120))
		failed = complain("regedit failed");
	unlink(path);
	free(path);
	return failed;
}

/* the changes that are still as they were made are undone */
static int undo_registry(const struct registry_changes *changes)
{
	struct registry *now = registry_read(prefix);
	char *path = reg_file_path();
	FILE *f = now ? reg_file_open(path) : NULL;

	free(path);
	if (!f) {
		registry_free(now);
		return complain("%s", image_error());
	}
	reg_file_undo(f, changes, now);
	registry_free(now);
	return import(f) || wait_until_idle(60) ? -1 : 0;
}

/* what has been registered since @before is undone */
static int undo_since(const struct registry *before)
{
	struct registry_changes changes = { 0 };
	struct registry *now = wait_until_idle(60) ? NULL : registry_read(prefix);
	int failed = !now;

	if (now) {
		registry_compare(before, now, &changes);
		failed = changes.count && undo_registry(&changes);
	}
	registry_free(now);
	registry_free_changes(&changes);
	return failed ? -1 : 0;
}

/* ---- a run, and undoing one that didn't end ---- */

static char *run_path(const char *name, int number)
{
	return number ? format("%s/run/%s%d", files_dir, name, number) : format("%s/run/%s", files_dir, name);
}

static int is_ours(const char *path, const char *hash)
{
	uint8_t now[SHA1_SIZE];
	char *text;
	int same;

	if (hash_file(path, now))
		return 0;
	text = hash_text(now);
	same = !strcmp(text, hash);
	free(text);
	return same;
}

/* those in which there is something now stay */
static void remove_dirs(const struct names *dirs)
{
	size_t i;
	char *path;

	for (i = dirs->count; i--; free(path)) {
		path = target(dirs->list[i]);
		rmdir(path);
	}
}

/* the journal has what is going to be changed; after "registry" that may have changed too */
static int roll_back(void)
{
	char *journal = run_path("journal", 0), *dir = run_path("", 0), *line = NULL, *parts[5], *path, *old;
	struct names dirs = { 0 };
	struct registry *before;
	int failed = 0, registry = 0, n;
	FILE *f = fopen(journal, "re");
	size_t room = 0;
	struct stat st;

	while (f && getline(&line, &room, f) > 0) {
		n = split(line, parts, COUNT(parts));
		if (n == 2 && !strcmp(parts[0], "run") && !strcmp(parts[1], state.run))
			break;		/* it was complete */
		registry |= n == 1 && !strcmp(parts[0], "registry");
		if (n == 2 && !strcmp(parts[0], "directory") && is_safe(parts[1]))
			add_name(&dirs, parts[1], strlen(parts[1]));
		if (n != 5 || strcmp(parts[0], "file") || !is_safe(parts[4]))
			continue;
		path = target(parts[4]);
		old = run_path("old", atoi(parts[1]));
		if (atoi(parts[2])) {
			if (!lstat(old, &st) && rename(old, path))
				failed = complain("cannot put back %s: %s", path, strerror(errno));
		} else if (is_ours(path, parts[3])) {
			if (unlink(path))
				failed = complain("cannot remove %s: %s", path, strerror(errno));
		}
		free(old);
		free(path);
	}
	free(line);
	if (f)
		fclose(f);
	remove_dirs(&dirs);
	if (registry && !failed) {
		before = registry_read(dir);
		if (!before || undo_since(before))
			failed = complain("the registry of the prefix isn't as it was before");
		registry_free(before);
	}
	if (!failed)
		remove_tree(dir);
	free(journal);
	free(dir);
	return failed;
}

/* no two of these at the same time; ends with the program */
static int lock(void)
{
	char *path = format("%s/lock", files_dir);
	int fd;

	make_dirs(files_dir);
	fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0)
		return complain("cannot write %s: %s", path, strerror(errno));
	free(path);
	return flock(fd, LOCK_EX | LOCK_NB);
}

static void unlock(void)
{
	char *run_dir = run_path("", 0);

	/* nothing stays if nothing is set up and nothing has to be put back */
	if (!state.count && access(run_dir, F_OK))
		remove_tree(files_dir);
	free(run_dir);
}

static int recover(void)
{
	char *path = run_path("", 0), *journal = run_path("journal", 0);
	int failed = 0;

	if (!access(path, F_OK)) {
		if (!access(journal, F_OK))
			complain("the last windows-setup was interrupted; what it changed is put back");
		failed = roll_back();
	}
	free(path);
	free(journal);
	return failed;
}

struct output {
	int fd;
	struct sha1 sha1;
	uint64_t done, all;
	unsigned int number, count;
	time_t shown;
};

static int write_out(const void *data, size_t size, void *arg)
{
	struct output *out = arg;
	const char *p = data;
	size_t left = size;
	time_t now = time(NULL);
	ssize_t n;

	if (interrupted)
		return image_failed("interrupted");
	for (; left; left -= n, p += n) {
		n = write(out->fd, p, left);
		if (n <= 0)
			return image_failed("cannot write: %s", strerror(errno));
	}
	sha1_add(&out->sha1, data, size);
	out->done += size;
	if (now != out->shown) {
		out->shown = now;
		progress("unpacking file %u of %u, %s of %s", out->number, out->count, size_text(out->done), size_text(out->all));
	}
	return 0;
}

static int by_place(const void *a, const void *b)
{
	const struct item *x = &items[*(const unsigned int *)a], *y = &items[*(const unsigned int *)b];

	return x->place < y->place ? -1 : x->place > y->place;
}

static void read_font_name(struct item *item, const char *path)
{
	struct buffer b = { 0 };
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	b.data = item->size <= MAX_FONT ? malloc(item->size + 1) : NULL;
	if (fd >= 0 && b.data && read(fd, b.data, item->size) == (ssize_t)item->size)
		item->font = font_name(b.data, item->size);
	else
		image_failed("it cannot be read");
	if (!item->font)
		item->problem = format("%s", image_error());
	free(b.data);
	if (fd >= 0)
		close(fd);
}

/* all files go to windows-files/run first, where nobody uses them */
static int unpack(void)
{
	unsigned int *order = calloc(item_count + 1, sizeof(*order)), i, count = 0;
	struct output out = { 0 };
	int failed = 0;

	if (!order)
		return complain("out of memory");
	for (i = 0; i < item_count; i++)
		if (!items[i].problem) {
			order[count++] = i;
			out.all += items[i].size;
		}
	qsort(order, count, sizeof(*order), by_place);
	out.count = count;
	for (i = 0; i < count && !failed; i++) {
		struct item *item = &items[order[i]];
		char *path = run_path("new", order[i] + 1);

		out.number = i + 1;
		out.fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
		if (out.fd < 0) {
			failed = complain("cannot write %s: %s", path, strerror(errno));
			free(path);
			break;
		}
		sha1_start(&out.sha1);
		if (item->pe ? write_out(item->pe->data, item->pe->size, &out) :
			       source_read(source, item->dir, item->name, write_out, &out)) {
			if (interrupted || !strncmp(image_error(), "cannot write", 12))
				failed = -1;
			else
				item->problem = format("%s", image_error());
		}
		sha1_end(&out.sha1, item->hash);
		if (close(out.fd) && !failed) {
			image_failed("cannot write: %s", strerror(errno));
			failed = -1;
		}
		if (!failed && !item->problem && item->kind == FONT)
			read_font_name(item, path);
		if (item->problem)
			unlink(path);
		free(path);
	}
	progress(NULL);
	if (failed)
		complain("%s", interrupted ? "interrupted, nothing has been changed" : image_error());
	free(order);
	return failed;
}

static void find_new_dirs(const char *to)
{
	const char *slash;
	char *dir, *path;
	size_t i;

	for (slash = strchr(to, '/'); slash; slash = strchr(slash + 1, '/')) {
		dir = format("%.*s", (int)(slash - to), to);
		path = target(dir);
		for (i = 0; i < new_dirs.count && strcasecmp(new_dirs.list[i], dir); i++)
			;
		if (i == new_dirs.count && access(path, F_OK))
			add_name(&new_dirs, dir, strlen(dir));
		free(path);
		free(dir);
	}
}

static int make_new_dirs(void)
{
	size_t i;
	char *path;

	for (i = 0; i < new_dirs.count; i++, free(path)) {
		path = target(new_dirs.list[i]);
		if (mkdir(path, 0777))
			return complain("cannot create %s: %s", path, strerror(errno));
	}
	return 0;
}

static int write_journal(void)
{
	char *path = run_path("journal", 0), *hash, *now;
	FILE *f = fopen(path, "we");
	struct stat st;
	unsigned int i;
	size_t j;

	if (!f)
		return complain("cannot write %s: %s", path, strerror(errno));
	fprintf(f, "run\t%s-%d\n", state.date, (int)getpid());
	for (i = 0; i < item_count; i++)
		if (!items[i].problem)
			find_new_dirs(items[i].to);
	for (j = 0; j < new_dirs.count; j++)
		fprintf(f, "directory\t%s\n", new_dirs.list[j]);
	for (i = 0; i < item_count; i++) {
		if (items[i].problem)
			continue;
		now = target(items[i].to);
		hash = hash_text(items[i].hash);
		items[i].replaces = !lstat(now, &st);
		fprintf(f, "file\t%u\t%d\t%s\t%s\n", i + 1, items[i].replaces, hash, items[i].to);
		free(hash);
		free(now);
	}
	return sync_file(f) ? complain("cannot write %s: %s", path, strerror(errno)) : 0;
}

/* there is a complete file of this name all the time */
static int replace(unsigned int i)
{
	char *new = run_path("new", i + 1), *old = run_path("old", i + 1), *path = target(items[i].to);
	int failed = 0;

	if ((items[i].replaces && link(path, old) && rename(path, old)) || rename(new, path))
		failed = complain("cannot write %s: %s", path, strerror(errno));
	free(new);
	free(old);
	free(path);
	return failed;
}

static void put_back(unsigned int i)
{
	char *old = run_path("old", i + 1), *path = target(items[i].to);

	if (items[i].replaces ? rename(old, path) : unlink(path))
		complain("cannot put back %s: %s", path, strerror(errno));
	free(old);
	free(path);
}

/* for WINEDLLOVERRIDES and the registry; Wine leaves out .dll, but no other extension */
static char *override_name(const struct item *item)
{
	size_t length = strlen(item->name);
	char *name = format("%.*s", (int)(strcasecmp(item->name + length - 4, ".dll") ? length : length - 4), item->name), *p;

	for (p = name; *p; p++)
		*p = tolower((unsigned char)*p);
	return name;
}

static int is_wines(const char *name)
{
	static const char *const dirs[] = { "x86_64", "i386" };
	size_t i;
	int there = 0;

	for (i = 0; i < COUNT(dirs); i++) {
		char *path = format("%s/lib/wine/%s-windows/%s", lsw_root(), dirs[i], name), *p;

		for (p = strrchr(path, '/'); *p; p++)
			*p = tolower((unsigned char)*p);
		there |= !access(path, F_OK);
		free(path);
	}
	return there;
}

/* what the registry will say about them if they work */
static void set_overrides(const char *user)
{
	char *all = format("%s", user ? user : ""), *name, *old;
	unsigned int i;

	for (i = 0; i < item_count; i++) {
		if (items[i].kind != LIBRARY || items[i].problem)
			continue;
		name = override_name(&items[i]);
		old = all;
		all = format("%s=n,b;%s", name, old);
		free(old);
		free(name);
	}
	setenv("WINEDLLOVERRIDES", all, 1);
	free(all);
}

/*
 * regsvr32 loads the library and calls DllRegisterServer.  Its exit codes tell
 * apart whether the first (3), the second (5) or neither has failed, or whether
 * there is no such function (4).
 */
static int register_library(unsigned int i)
{
	const char *system = items[i].machine == PE_I386 ? "syswow64" : "system32", *why = NULL;
	char *args[] = {
		format("C:\\windows\\%s\\regsvr32.exe", system), "/s",
		format("C:\\windows\\%s\\%s", system, strrchr(items[i].to, '/') + 1), NULL
	};
	int code = run(args, NULL, 60);

	switch (code) {
	case 0: case 4: break;
	case 3: why = "it cannot be loaded"; break;
	case 5: why = "its registration failed"; break;
	case RUN_TOO_LONG: why = "it did not end its registration"; break;
	case RUN_INTERRUPTED: return complain("interrupted");
	default: why = "it ended its registration in an unusual way"; break;
	}
	if (why)
		items[i].problem = format("%s", why);
	free(args[0]);
	free(args[2]);
	return 0;
}

/* registers all libraries; one may need the classes of another that comes later */
static int register_libraries(void)
{
	const char *old = getenv("WINEDLLOVERRIDES");
	unsigned int i, round, done = 0, count = 0;
	char *user = old ? format("%s", old) : NULL;
	int failed = 0;

	for (i = 0; i < item_count; i++)
		count += items[i].kind == LIBRARY && !items[i].problem;
	set_overrides(user);
	for (round = 0; round < 2; round++) {
		for (i = 0; i < item_count && !failed; i++) {
			if (items[i].kind != LIBRARY || (round ? !items[i].again : !!items[i].problem))
				continue;
			done += !round;
			progress("registering library %u of %u", done, count);
			free(items[i].problem);
			items[i].problem = NULL;
			failed = register_library(i);
			items[i].again = !round && items[i].problem;
		}
	}
	progress(NULL);
	if (user)
		setenv("WINEDLLOVERRIDES", user, 1);
	else
		unsetenv("WINEDLLOVERRIDES");
	free(user);
	return failed;
}

/* those that don't work are put back, with what needs them and with all that they have registered */
static int try_libraries(const struct registry *before)
{
	char *used = calloc(item_count + 1, 1);
	int changed, failed;
	unsigned int i;

	if (!used)
		return complain("out of memory");
	may_fetch = 0;
	for (i = 0; i < item_count; i++)
		used[i] = !items[i].problem;
	do {
		failed = register_libraries();
		for (i = 0; i < item_count && !failed; i++)
			if (items[i].kind == LIBRARY && !items[i].problem)
				check_imports(i);
		while (!failed && check_sets())
			;
		changed = 0;
		for (i = 0; i < item_count && !failed; i++) {
			if (!used[i] || !items[i].problem)
				continue;
			used[i] = 0;
			changed = 1;
			put_back(i);
		}
		if (changed)
			failed = undo_since(before);
	} while (changed && !failed);
	free(used);
	return failed;
}

static int write_registry(void)
{
	static const char *const fonts[] = {
		"\n[HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows NT\\CurrentVersion\\Fonts]\n",
		"\n[HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows\\CurrentVersion\\Fonts]\n",
	};
	char *path = reg_file_path(), *name;
	FILE *f = reg_file_open(path);
	unsigned int i;
	size_t j;

	free(path);
	if (!f)
		return complain("%s", image_error());
	reg_file_print(f, "\n[HKEY_CURRENT_USER\\Software\\Wine\\DllOverrides]\n");
	for (i = 0; i < item_count; i++) {
		if (items[i].kind != LIBRARY || items[i].problem || !is_wines(items[i].name))
			continue;
		name = override_name(&items[i]);
		reg_file_string(f, name, "native,builtin");
		free(name);
	}
	for (j = 0; j < COUNT(fonts); j++) {
		reg_file_print(f, fonts[j]);
		for (i = 0; i < item_count; i++) {
			if (items[i].kind != FONT || items[i].problem)
				continue;
			name = format("%s (TrueType)", items[i].font);
			reg_file_string(f, name, strrchr(items[i].to, '/') + 1);
			free(name);
		}
	}
	return import(f);
}

/* keeps the files that were there before, and says that all is done */
static int commit(const struct registry_changes *changes)
{
	char *path, *old, *hash;
	unsigned int i;
	size_t j;
	int first = !state.count, last = 0, failed = 0;

	for (j = 0; j < state.count; j++)
		last = state.files[j].backup > last ? state.files[j].backup : last;
	path = format("%s/backup", files_dir);
	mkdir(path, 0777);
	free(path);
	for (i = 0; i < item_count && !failed; i++) {
		if (items[i].problem)
			continue;
		hash = hash_text(items[i].hash);
		for (j = 0; j < state.count; j++)
			if (!strcasecmp(state.files[j].to, items[i].to))
				break;
		if (j < state.count) {
			/* what was there before the first run is kept already */
			state.files[j].hash = hash;
			continue;
		}
		if (items[i].replaces) {
			old = run_path("old", i + 1);
			path = format("%s/backup/%d", files_dir, ++last);
			unlink(path);
			if (link(old, path) && copy_file(old, path))
				failed = complain("cannot write %s: %s", path, strerror(errno));
			free(old);
			free(path);
		}
		add_installed(items[i].to, hash, items[i].entry ? items[i].entry->group : "other", items[i].replaces ? last : 0);
		free(hash);
	}
	registry_add_changes(&state.changes, changes);
	/* what they were made for may not be there in the end */
	remove_dirs(&new_dirs);
	for (j = 0; j < new_dirs.count; j++) {
		path = target(new_dirs.list[j]);
		if (!access(path, F_OK))
			add_name(&state.dirs, new_dirs.list[j], strlen(new_dirs.list[j]));
		free(path);
	}
	state.run = format("%s-%d", state.date, (int)getpid());
	/* if there has been an update since the first run, the next program registers all again */
	if (first)
		state.stamp = current_stamp();
	return failed || write_state() ? -1 : 0;
}

static int set_up(void)
{
	char *dir = run_path("", 0), *names[] = { "system.reg", "user.reg" }, *from, *to, *journal;
	struct registry *before = NULL, *after = NULL;
	struct registry_changes changes = { 0 };
	unsigned int i;
	int failed = 0;
	FILE *f;

	for (i = 0; i < COUNT(names) && !failed; i++) {
		from = format("%s/%s", prefix, names[i]);
		to = run_path(names[i], 0);
		if (copy_file(from, to))
			failed = complain("cannot write %s: %s", to, strerror(errno));
		free(from);
		free(to);
	}
	if (failed || !(before = registry_read(dir)) || write_journal())
		return -1;

	failed = make_new_dirs();
	for (i = 0; i < item_count && !failed; i++)
		if (!items[i].problem)
			failed = interrupted ? complain("interrupted") : replace(i);
	if (!failed) {
		journal = run_path("journal", 0);
		f = fopen(journal, "ae");
		failed = !f || fputs("registry\n", f) < 0 || sync_file(f) ? complain("cannot write %s", journal) : 0;
		free(journal);
	}
	if (!failed)
		failed = try_libraries(before) || write_registry() || wait_until_idle(60) ? -1 : 0;
	if (!failed && !(after = registry_read(prefix)))
		failed = complain("%s", image_error());
	if (!failed) {
		registry_compare(before, after, &changes);
		failed = interrupted ? complain("interrupted") : commit(&changes);
	}
	registry_free(before);
	registry_free(after);
	registry_free_changes(&changes);
	free(dir);
	return failed;
}

/* ---- the command ---- */

static const char *bits(uint16_t machine)
{
	return machine == PE_I386 ? "32-bit" : "64-bit";
}

static void show_group(const struct windows_files *entry, int all)
{
	unsigned int i, j, count = 0, column = 0;
	uint64_t size = 0;

	for (i = 0; i < item_count; i++) {
		if (items[i].entry != entry || items[i].problem)
			continue;
		size += items[i].size;
		count += items[i].kind != TEXTS;
	}
	if (!count)
		return;
	printf("  %-15s %u file%s, %s", entry ? entry->group : "other files", count, count == 1 ? "" : "s", size_text(size));
	for (i = 0; i < item_count; i++) {
		const struct item *other = NULL;
		int width;

		if (items[i].entry != entry || items[i].problem || items[i].kind == TEXTS || (!all && items[i].kind == FONT))
			continue;
		for (j = 0; items[i].kind == LIBRARY && j < item_count; j++)
			if (j != i && items[j].kind == LIBRARY && !items[j].problem && !strcasecmp(items[j].name, items[i].name))
				other = &items[j];
		if (other && other < &items[i])
			continue;
		width = strlen(items[i].name) + (items[i].kind == LIBRARY && !other ? 10 : 1);
		if (!column || column + width > 78) {
			printf("\n%17s", "");
			column = 17;
		}
		printf(" %s", items[i].name);
		if (items[i].kind == LIBRARY && !other)
			printf(" (%s)", bits(items[i].machine));
		column += width;
	}
	putchar('\n');
}

static void show_problems(const char *title, unsigned int from)
{
	unsigned int i, shown = 0;

	for (i = from; i < item_count; i++) {
		if (!items[i].problem || items[i].kind == TEXTS)
			continue;
		if (!shown++)
			printf("\n%s\n", title);
		printf("  %s%s%s: %s\n", items[i].name, items[i].kind == LIBRARY ? ", " : "",
		       items[i].kind == LIBRARY ? bits(items[i].machine) : "", items[i].problem);
	}
}

static uint64_t show_plan(int all)
{
	unsigned int i, shown = 0;
	uint64_t size = 0;
	size_t j;

	for (i = 0; i < item_count && items[i].problem; i++)
		;
	if (i < item_count)
		printf("\nThese files go into the prefix %s%s:\n", prefix, is_created() ? "" : ", which will be created");
	for (j = 0; j < COUNT(windows_files); j++)
		if (windows_files[j].use != NEVER)
			show_group(&windows_files[j], all);
	show_group(NULL, all);
	for (i = 0; i < item_count; i++) {
		size += items[i].problem ? 0 : items[i].size;
		if (!items[i].note || items[i].problem)
			continue;
		if (!shown++)
			printf("\nNotes:\n");
		printf("  %s, %s: %s\n", items[i].name, bits(items[i].machine), items[i].note);
	}
	show_problems("Left out:", 0);
	for (j = 0; j < not_there.count; j++)
		printf("%s %s%s", j ? "," : "\nNot in this Windows:", not_there.list[j], j + 1 == not_there.count ? "\n" : "");
	return size;
}

static const char *architecture(const struct wim_image *image)
{
	switch (image->machine) {
	case ARCH_I386: return "32-bit";
	case ARCH_AMD64: return "64-bit";
	case ARCH_ARM64: return "ARM64";
	}
	return "unknown processor";
}

static int is_usable(const struct wim_image *image)
{
	return (image->machine == ARCH_I386 || image->machine == ARCH_AMD64 || image->machine < 0) &&
	       strcasecmp(image->type, "WindowsPE");
}

static char *describe(const struct wim_image *image)
{
	return format("%s (%s%s%s, build %u)", *image->name ? image->name : "Windows", architecture(image),
		      *image->language ? ", " : "", image->language, image->build);
}

/* returns the number from 0, or -1 */
static int find_edition(const struct wim_image *images, unsigned int count, const char *wanted)
{
	unsigned int i;
	int found = -1;
	char *end;
	unsigned long number = strtoul(wanted, &end, 10);

	if (*wanted && !*end)
		return number >= 1 && number <= count ? (int)number - 1 : complain("there is no edition %s", wanted);
	for (i = 0; i < count; i++)
		if (!strcasecmp(images[i].name, wanted) || !strcasecmp(images[i].edition, wanted))
			return i;
	for (i = 0; i < count; i++) {
		if (!strcasestr(images[i].name, wanted))
			continue;
		if (found >= 0)
			return complain("\"%s\" fits more than one edition, use the number", wanted);
		found = i;
	}
	return found >= 0 ? found : complain("there is no edition \"%s\"", wanted);
}

/* the image whose files are used; returns its description or NULL */
static char *choose_edition(const char *wanted, int ask)
{
	const struct wim_image *images;
	unsigned int count = source_images(source, &images), i;
	int chosen = -1;
	char line[256], *text;

	if (!count)
		return format("an installed Windows");
	if (count > 1)
		printf("Editions:\n");
	for (i = 0; i < count; i++) {
		text = describe(&images[i]);
		if (count > 1)
			printf("  %2u  %s\n", i + 1, text);
		free(text);
		if (is_usable(&images[i]) && (chosen < 0 || (!strcasecmp(images[i].edition, "Professional") &&
							     strcasecmp(images[chosen].edition, "Professional"))))
			chosen = i;
	}
	if (wanted) {
		chosen = find_edition(images, count, wanted);
		if (chosen < 0)
			return NULL;
	} else if (chosen < 0) {
		complain("none of its editions is for x86 processors");
		return NULL;
	} else if (count > 1) {
		printf("The files that are used are nearly the same in all of them, only those called N have none for\n"
		       "videos.  Without another choice it is number %d.\n", chosen + 1);
		if (ask) {
			printf("Edition [%d]: ", chosen + 1);
			fflush(stdout);
			if (!fgets(line, sizeof(line), stdin)) {
				putchar('\n');
				return NULL;
			}
			line[strcspn(line, "\n")] = 0;
			if (*line && (chosen = find_edition(images, count, line)) < 0)
				return NULL;
		}
	}
	if (!is_usable(&images[chosen])) {
		complain("%s is %s", images[chosen].name, images[chosen].machine == ARCH_ARM64 ?
			 "for ARM64 processors" : "not a Windows that can be used");
		return NULL;
	}
	if (images[chosen].machine >= 0)
		system32_machine = images[chosen].machine == ARCH_I386 ? PE_I386 : PE_AMD64;
	if (source_select(source, chosen)) {
		complain("%s", image_error());
		return NULL;
	}
	return describe(&images[chosen]);
}

/* for a directory, or an image that doesn't say it */
static int find_machine(void)
{
	const struct source_file *file = find_file("Windows/System32", "ntdll.dll");
	struct item item = { .dir = "Windows/System32", .name = "ntdll.dll" };
	struct pe *pe;

	if (system32_machine)
		return 0;
	system32_machine = list("Windows/SysWOW64")->there > 0 ? PE_AMD64 : PE_I386;
	if (!file || file->kind != SOURCE_FILE || file->size > MAX_LIBRARY)
		return 0;
	item.name = file->name;
	item.size = file->size;
	pe = read_library(&item);
	if (!pe)
		return complain("ntdll.dll: %s", image_error());
	system32_machine = pe->machine;
	if (pe->machine != PE_I386 && pe->machine != PE_AMD64)
		return complain("this Windows is for %s, whose libraries can't be used here", machine_name(pe->machine));
	pe_free(pe);
	return 0;
}

static int check_space(uint64_t size)
{
	char *path = format("%s", prefix), *slash;
	uint64_t needed = size + ((uint64_t)SPARE << 20), free_space;
	struct statvfs fs;

	if (!is_created())
		needed += (uint64_t)NEW_PREFIX << 20;
	while (statvfs(path, &fs)) {
		slash = strrchr(path, '/');
		if (!slash || slash == path) {
			free(path);
			return 0;	/* writing will tell */
		}
		*slash = 0;
	}
	free(path);
	free_space = (uint64_t)fs.f_bavail * fs.f_frsize;
	if (free_space >= needed)
		return 0;
	return complain("not enough space: %s are needed for the prefix, %s are free", size_text(needed), size_text(free_space));
}

static int status(void)
{
	size_t i, j, k, count;

	if (!state.count) {
		printf("The prefix %s has no files of a Windows.\n", prefix);
		return 1;
	}
	printf("The prefix %s has files of\n%s, from %s, since %s:\n", prefix, state.windows, state.source, state.date);
	for (i = 0; i < state.count; i++) {
		for (j = 0; j < i; j++)
			if (!strcmp(state.files[j].group, state.files[i].group))
				break;
		if (j < i)
			continue;
		for (k = i, count = 0; k < state.count; k++)
			count += !strcmp(state.files[k].group, state.files[i].group);
		printf("  %-15s", state.files[i].group);
		if (count > 60) {
			printf(" %zu files\n", count);
			continue;
		}
		for (k = i; k < state.count; k++)
			if (!strcmp(state.files[k].group, state.files[i].group))
				printf("%s%s", k == i ? " " : strcmp(state.files[i].group, "fonts") ? "\n                  " : " ",
				       state.files[k].to + strlen("windows/"));
		putchar('\n');
	}
	for (i = 0, count = 0; i < state.count; i++) {
		char *path = target(state.files[i].to);

		if (!is_ours(path, state.files[i].hash))
			printf("%s  %s\n", count++ ? "" : "Changed or missing since then:\n", state.files[i].to);
		free(path);
	}
	return 0;
}

/* the libraries that are set up */
static void list_installed(void)
{
	size_t i;

	item_count = 0;
	for (i = 0; i < state.count; i++) {
		const char *to = state.files[i].to, *name = strrchr(to, '/') + 1;
		int is_32 = !strncasecmp(to, "windows/syswow64/", 17);

		/* not those for a language, nor drivers */
		if ((!is_32 && strncasecmp(to, "windows/system32/", 17)) || name != to + 17)
			continue;
		items = grown(items, item_count, sizeof(*items));
		memset(&items[item_count], 0, sizeof(*items));
		items[item_count].kind = LIBRARY;
		items[item_count].machine = is_32 ? PE_I386 : PE_AMD64;
		items[item_count].name = format("%s", name);
		items[item_count++].to = format("%s", to);
	}
}

static int take_out(void)
{
	size_t i, left = 0;
	int failed = 0;
	char *path, *backup;

	if (!state.count) {
		printf("The prefix %s has no files of a Windows.\n", prefix);
		return 0;
	}
	if (settle_prefix())
		return interrupted ? 130 : 1;
	ignore_signals();
	for (i = 0; i < state.count; i++) {
		path = target(state.files[i].to);
		backup = format("%s/backup/%d", files_dir, state.files[i].backup);
		if (!access(path, F_OK) && !is_ours(path, state.files[i].hash)) {
			/* or it's back already, after an interrupted --remove */
			if (!state.files[i].backup || !access(backup, F_OK))
				printf("%s%s", left++ ? " " : "Changed by others since then, so these stay as they are: ",
				       state.files[i].to);
		} else if (state.files[i].backup) {
			if (rename(backup, path) && errno != ENOENT)
				failed = complain("cannot put back %s: %s", path, strerror(errno));
		} else if (unlink(path) && errno != ENOENT) {
			failed = complain("cannot remove %s: %s", path, strerror(errno));
		}
		free(backup);
		free(path);
	}
	if (left)
		putchar('\n');
	remove_dirs(&state.dirs);
	if (failed || (state.changes.count && undo_registry(&state.changes)))
		return 1;
	/* what has come back is from an older LSW, and an update has left out its classes */
	if ((state.updated || state.stamp != current_stamp()) && (demand_update() || settle_prefix()))
		return 1;
	path = format("%s/state", files_dir);
	unlink(path);
	free(path);
	path = format("%s/backup", files_dir);
	remove_tree(path);
	free(path);
	printf("Put back what was there before %zu file%s of %s.\n", state.count, state.count == 1 ? "" : "s", state.windows);
	state.count = 0;
	return 0;
}

/*
 * Called before a program is run.  A new version of LSW updates the prefix,
 * which leaves the files as they are, but registers its own classes: those of
 * the libraries from Windows are registered again after that.  And what an
 * interrupted run has left is put back.
 */
void refresh_windows_files(void)
{
	struct registry_changes changes = { 0 };
	struct registry *before, *after;
	unsigned int i;
	char *path;
	int unfinished;

	if (at_work)
		return;
	at_work = 1;
	prefix = prefix_path();
	files_dir = format("%s/windows-files", prefix);
	path = run_path("", 0);
	unfinished = !access(path, F_OK);
	free(path);
	if (access(files_dir, F_OK) || read_state() < 0 || (!unfinished && state.count && state.stamp == current_stamp()) ||
	    !run(NULL, "-k0", 10) || lock())
		goto out;
	if (recover() || !state.count || state.stamp == current_stamp())
		goto out_unlock;
	complain("the prefix is updated, and the files of Windows in it are registered again");
	if (settle_prefix() || !(before = registry_read(prefix)))
		goto out_unlock;
	list_installed();
	register_libraries();
	for (i = 0; i < item_count; i++)
		if (items[i].problem)
			complain("%s, %s: %s", items[i].name, bits(items[i].machine), items[i].problem);
	after = wait_until_idle(60) ? NULL : registry_read(prefix);
	if (after) {
		registry_compare(before, after, &changes);
		registry_add_changes(&state.changes, &changes);
		state.stamp = current_stamp();
		state.updated = 1;
		write_state();
	}
	registry_free(before);
	registry_free(after);
	registry_free_changes(&changes);
out_unlock:
	unlock();
out:
	at_work = 0;
}

/* a few words for "bju status", or NULL */
char *windows_files_summary(void)
{
	char *text = NULL;

	prefix = prefix_path();
	files_dir = format("%s/windows-files", prefix);
	if (read_state() < 0)
		return format("their list in the prefix is damaged");
	if (state.count)
		text = format("%zu files of %s, see bju windows-setup --status", state.count, state.windows);
	return text;
}

static int answer(const char *question)
{
	char line[64];

	printf("%s [Y/n] ", question);
	fflush(stdout);
	return fgets(line, sizeof(line), stdin) && (*line == '\n' || *line == 'y' || *line == 'Y');
}

static int install(const char *path, const char *edition, char **names, int dry_run, int yes)
{
	int ask = on_terminal && isatty(STDIN_FILENO) && !yes && !dry_run, failed;
	unsigned int i, count, before = 0;
	time_t now = time(NULL);
	char *dir, *windows, date[32];
	uint64_t size;

	source = source_open(path);
	if (!source) {
		complain("%s: %s", path, image_error());
		return 1;
	}
	windows = choose_edition(edition, ask);
	if (!windows || find_machine())
		return 1;
	printf("Files of %s from %s\n", windows, path);
	dir = format("%s/lib/wine/x86_64-windows/apisetschema.dll", lsw_root());
	if (!(api_sets = api_sets_read(dir)))
		complain("%s", image_error());
	free(dir);
	if (choose(names))
		return 1;
	if (check_libraries()) {
		complain("interrupted, nothing has been changed");
		return 130;
	}
	add_texts();
	size = show_plan(dry_run);
	for (i = count = 0; i < item_count; i++)
		count += !items[i].problem;
	if (!count) {
		complain("there is nothing to set up");
		return 1;
	}
	printf("\nThey belong to Microsoft: you need a license of Windows that covers their use here.\n");
	if (dry_run) {
		printf("Nothing has been changed.\n");
		return 0;
	}
	if (check_space(size))
		return 1;
	if (ask && !answer("Set them up?"))
		return 1;

	if (settle_prefix())
		return interrupted ? 130 : 1;
	dir = run_path("", 0);
	if (mkdir(dir, 0700)) {
		complain("cannot create %s: %s", dir, strerror(errno));
		return 1;
	}
	strftime(date, sizeof(date), "%Y-%m-%d %H:%M", localtime(&now));
	state.date = format("%s", date);
	state.windows = one_line(windows);
	state.source = one_line(path);
	for (i = 0; i < item_count; i++)
		before += items[i].problem && items[i].kind != TEXTS;
	failed = unpack();
	if (failed) {
		remove_tree(dir);
		return interrupted ? 130 : 1;
	}
	while (check_sets())
		;
	failed = set_up();
	if (failed) {
		failed = interrupted ? 130 : 1;
		ignore_signals();
		printf("Putting back what was changed.\n");
		if (read_state() < 0 || roll_back())
			complain("this can be tried again with bju windows-setup --remove");
		return failed;
	}
	remove_tree(dir);
	for (i = count = 0; i < item_count; i++)
		count += !items[i].problem && items[i].kind != TEXTS;
	printf("%u files are set up; \"bju windows-setup --remove\" puts back what was there before.\n", count);
	for (i = 0; i < item_count; i++)
		before -= items[i].problem && items[i].kind != TEXTS;
	if (before)
		show_problems("Left out in the end:", 0);
	return 0;
}

static int usage(void)
{
	fputs("usage: bju windows-setup [options] medium [group or file...]\n"
	      "\n"
	      "Sets up fonts and libraries of a Windows that you have in the prefix.  The medium is an .iso, a\n"
	      "drive with it, a file install.wim, .esd or .swm, or a directory with an installed Windows.\n"
	      "\n"
	      "  --edition X    the number or name of the edition, if there are several\n"
	      "  --dry-run      only show what would be done\n"
	      "  --yes          don't ask\n"
	      "  --list         the groups and files, and why they are of use or not\n"
	      "  --status       what is set up\n"
	      "  --remove       put back what was there before\n", stderr);
	return 2;
}

int windows_setup(char **args)
{
	enum { INSTALL, STATUS, REMOVE } action = INSTALL;
	const char *edition = NULL, *medium = NULL;
	struct sigaction catch = { .sa_handler = on_signal };
	int dry_run = 0, yes = 0, result, there;
	char **names = args, **to = args;

	for (; *args; args++) {
		if (!strcmp(*args, "--edition") && args[1])
			edition = *++args;
		else if (!strncmp(*args, "--edition=", 10))
			edition = *args + 10;
		else if (!strcmp(*args, "--dry-run"))
			dry_run = 1;
		else if (!strcmp(*args, "--yes"))
			yes = 1;
		else if (!strcmp(*args, "--status"))
			action = STATUS;
		else if (!strcmp(*args, "--remove"))
			action = REMOVE;
		else if (!strcmp(*args, "--list")) {
			list_table();
			return 0;
		} else if (**args == '-')
			return usage();
		else if (!medium)
			medium = *args;
		else
			*to++ = *args;
	}
	*to = NULL;
	if ((action == INSTALL) != !!medium || (*names && action != INSTALL))
		return usage();

	at_work = 1;
	on_terminal = isatty(STDOUT_FILENO);
	prefix = prefix_path();
	if (*prefix != '/')
		prefix = format("%s/%s", get_current_dir_name(), prefix);
	files_dir = format("%s/windows-files", prefix);
	there = read_state();
	if (there < 0)
		return 1;
	if (action == STATUS)
		return status();

	sigemptyset(&catch.sa_mask);
	sigaction(SIGINT, &catch, NULL);
	sigaction(SIGTERM, &catch, NULL);
	sigaction(SIGHUP, &catch, NULL);
	/* nothing may be written for these */
	if (dry_run || (action == REMOVE && access(files_dir, F_OK)))
		return action == REMOVE ? take_out() : install(medium, edition, names, 1, yes);
	if (lock()) {
		complain("another windows-setup is at work in this prefix");
		return 1;
	}
	result = recover() ? 1 : action == REMOVE ? take_out() : install(medium, edition, names, 0, yes);
	unlock();
	return result;
}
