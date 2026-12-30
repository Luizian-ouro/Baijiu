/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * The parts of "lsw windows-setup".  What they read is as little to be trusted
 * as the images themselves, see winimage.h, whose way to report errors they use.
 */
#ifndef LSW_WINSETUP_H
#define LSW_WINSETUP_H

#include <stdio.h>

#include "winimage.h"

#define PE_I386		0x014c
#define PE_AMD64	0x8664

/* winpe.c: what a DLL needs and has; all names are printable ASCII */
struct pe_import {
	const char *dll;
	const char *name;	/* NULL for an ordinal */
	uint16_t ordinal;
	int delayed;		/* only loaded when it is called */
};
struct pe_section {
	uint32_t address, size, place;
};
struct pe {
	uint8_t *data;
	size_t size;
	uint16_t machine;
	int dll;
	int hybrid;		/* has code for ARM64 too */
	int wine;		/* a part of Wine */
	int wide;		/* PE32+ */
	uint64_t base;
	uint32_t header_size;
	const char *own_name;	/* in its exports, may be NULL */
	unsigned int section_count, import_count, export_count;
	struct pe_section *sections;
	struct pe_import *imports;
	struct pe_export *exports;
};
struct pe *pe_read(void *data, size_t size);	/* which is freed with it, also if this fails */
void pe_free(struct pe *pe);
enum pe_symbol {
	SYMBOL_MISSING,
	SYMBOL_STUB,		/* one of Wine that only ends the program */
	SYMBOL_FOUND,
	SYMBOL_FORWARDED,	/* to *forward, "dll.name" or "dll.#ordinal" */
};
enum pe_symbol pe_symbol(const struct pe *pe, const char *name, uint16_t ordinal, const char **forward);

/* the DLL behind "api-ms-..." or "ext-ms-...", which is NULL if there is none */
struct api_sets;
struct api_sets *api_sets_read(const char *path);	/* of apisetschema.dll */
const char *api_set_host(const struct api_sets *sets, const char *name);
int is_api_set(const char *name);

/* "Arial Bold", or "MS Gothic & MS PGothic" for several in one file; NULL if it isn't a font */
char *font_name(const uint8_t *data, size_t size);

/* winsource.c: the Windows on a medium, in an image or in a directory */
enum source_kind { SOURCE_FILE, SOURCE_DIRECTORY, SOURCE_LINK, SOURCE_MISSING };
struct source_file {
	char *name;
	enum source_kind kind;
	uint64_t size;
	uint64_t place;		/* files are read faster in this order */
};
struct source;
struct source *source_open(const char *path);
void source_close(struct source *source);
/* the images; none for a directory */
unsigned int source_images(const struct source *source, const struct wim_image **images);
int source_select(struct source *source, unsigned int index);
/* directories are relative to the drive; 1: is there, 0: is not, -1: failed */
int source_list(struct source *source, const char *dir, struct source_file **files, size_t *count);
void source_free_list(struct source_file *files, size_t count);
int source_read(struct source *source, const char *dir, const char *name, wim_writer write, void *arg);

/* winregistry.c: the files in which Wine keeps the registry */
struct registry;
struct registry *registry_read(const char *dir);	/* with system.reg and user.reg */
void registry_free(struct registry *registry);
struct registry_change {
	char *key;		/* "HKLM\\\\Software\\\\...", escaped as in the files */
	char *name;		/* with quotes or "@", "" for the key itself */
	char *before, *after;	/* as in the files, NULL if it wasn't or isn't there */
};
struct registry_changes {
	struct registry_change *list;	/* sorted */
	size_t count;
};
void registry_compare(const struct registry *before, const struct registry *after, struct registry_changes *changes);
/* for changes that were made after those in @changes */
void registry_add_changes(struct registry_changes *changes, const struct registry_changes *later);
void registry_free_changes(struct registry_changes *changes);
/* files for regedit */
FILE *reg_file_open(const char *path);
void reg_file_print(FILE *file, const char *text);	/* UTF-8 */
void reg_file_string(FILE *file, const char *name, const char *value);
/* undoes those changes that nobody has changed again; returns how many that are */
size_t reg_file_undo(FILE *file, const struct registry_changes *changes, const struct registry *now);

#endif
