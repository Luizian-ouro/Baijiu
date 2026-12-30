// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Test program for the readers of DLLs, fonts and registry files
 *
 *	files dll file...              what they import and export
 *	files fuzz file seed count     read damaged copies of a DLL, a font or system.reg
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../../tools/winsetup.h"

static uint8_t *read_all(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb");
	uint8_t *data;

	if (!f || fseek(f, 0, SEEK_END))
		exit(2);
	*size = ftell(f);
	rewind(f);
	data = malloc(*size + 1);
	if (!data || fread(data, 1, *size, f) != *size)
		exit(2);
	fclose(f);
	return data;
}

static int show(const char *path)
{
	static const char *const kinds[] = { "missing", "stub", "found", "forwarded" };
	const char *forward;
	uint8_t *data;
	struct pe *pe;
	size_t size;
	unsigned int i;

	data = read_all(path, &size);
	pe = pe_read(data, size);
	if (!pe) {
		printf("%s: %s\n", path, image_error());
		return 1;
	}
	printf("machine %x%s%s%s\n", pe->machine, pe->dll ? " dll" : "", pe->hybrid ? " hybrid" : "", pe->wine ? " wine" : "");
	for (i = 0; i < pe->import_count; i++) {
		const struct pe_import *im = &pe->imports[i];

		if (im->name)
			printf("%s %s %s\n", im->delayed ? "delayed" : "import", im->dll, *im->name ? im->name : "-");
		else
			printf("%s %s #%u\n", im->delayed ? "delayed" : "import", im->dll, im->ordinal);
	}
	for (i = 1; i < 65536; i++)
		if (pe_symbol(pe, NULL, i, &forward))
			printf("export #%u %s\n", i, kinds[pe_symbol(pe, NULL, i, &forward)]);
	pe_free(pe);
	return 0;
}

static uint64_t state;
static uint64_t next(void)
{
	state ^= state << 13;
	state ^= state >> 7;
	state ^= state << 17;
	return state;
}

static void write_all(const char *path, const void *data, size_t size)
{
	FILE *f = fopen(path, "wb");

	if (!f || fwrite(data, 1, size, f) != size || fclose(f))
		exit(2);
}

/* what has changed, and undoing it */
static void fuzz_registry(const uint8_t *data, size_t size, const uint8_t *copy, size_t now)
{
	struct registry_changes changes = { 0 }, all = { 0 };
	struct registry *before, *after;
	FILE *f;

	mkdir("fuzz", 0777);
	write_all("fuzz/user.reg", "", 0);
	write_all("fuzz/system.reg", data, size);
	before = registry_read("fuzz");
	write_all("fuzz/system.reg", copy, now);
	after = registry_read("fuzz");
	if (before && after) {
		registry_compare(before, after, &changes);
		registry_add_changes(&all, &changes);
		registry_free_changes(&changes);
		registry_compare(after, before, &changes);
		registry_add_changes(&all, &changes);
		f = reg_file_open("/dev/null");
		if (!f)
			exit(2);
		reg_file_undo(f, &changes, after);
		reg_file_undo(f, &all, before);
		fclose(f);
	}
	registry_free(before);
	registry_free(after);
	registry_free_changes(&changes);
	registry_free_changes(&all);
}

static void fuzz(const char *path, long seed, long count)
{
	static const uint32_t values[] = { 0, 1, 0x7fffffff, 0x80000000, 0xffffffff, 0x1000, 0x10000, 0xfffffff0 };
	size_t size, now, i;
	uint8_t *data = read_all(path, &size), *copy;
	const char *forward;
	struct pe *pe;
	long n;

	for (n = 0; n < count; n++) {
		state = (seed + n) * 0x9e3779b97f4a7c15 | 1;
		next();
		now = next() % 8 ? size : next() % (size + 1);
		copy = malloc(now ? now : 1);
		memcpy(copy, data, now);
		for (i = next() % 6 + 1; i && now >= 4; i--) {
			/* most of what matters is at the start */
			size_t at = next() % (next() % 2 || now < 1028 ? now - 3 : 1024);
			uint32_t value = next() % 2 ? values[next() % 8] : next() % 2 ? next() : get32(copy + at) + next() % 64 - 32;

			memcpy(copy + at, &value, next() % 4 + 1);
		}
		if (!memcmp(data, "WINE REGISTRY", 13)) {
			fuzz_registry(data, size, copy, now);
			free(copy);
			continue;
		}
		if (memcmp(data, "MZ", 2)) {
			free(font_name(copy, now));
			free(copy);
			continue;
		}
		pe = pe_read(copy, now);
		for (i = 0; pe && i < pe->import_count; i++)
			pe_symbol(pe, pe->imports[i].name, pe->imports[i].ordinal, &forward);
		for (i = 1; pe && i < 300; i++)
			pe_symbol(pe, NULL, i, &forward);
		pe_free(pe);
	}
	free(data);
}

int main(int argc, char **argv)
{
	int i, failed = 0;

	if (argc > 2 && !strcmp(argv[1], "dll")) {
		for (i = 2; i < argc; i++)
			failed |= show(argv[i]);
		return failed;
	}
	if (argc == 5 && !strcmp(argv[1], "fuzz")) {
		fuzz(argv[2], atol(argv[3]), atol(argv[4]));
		return 0;
	}
	return 2;
}
