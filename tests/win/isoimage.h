/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* A small ISO 9660 image with one file, for tests of disks and image files */
#ifndef ISOIMAGE_H
#define ISOIMAGE_H

#define ISO_SECTORS 400
#define ISO_LABEL   "LSW_ISO"
#define ISO_FILE    "README.TXT"
#define ISO_TEXT    "A file on a CD.\r\n"

static inline void iso_both32(BYTE *p, DWORD value)
{
	int i;

	for (i = 0; i < 4; i++) {
		p[i] = value >> (8 * i);
		p[7 - i] = value >> (8 * i);
	}
}

static inline void iso_both16(BYTE *p, WORD value)
{
	p[0] = p[3] = value;
	p[1] = p[2] = value >> 8;
}

static inline BYTE *iso_entry(BYTE *p, const void *name, BYTE name_length, DWORD sector, DWORD size, BYTE flags)
{
	static const BYTE date[7] = { 126, 12, 29, 12, 0, 0, 0 };

	p[0] = (33 + name_length + 1) & ~1;
	iso_both32(p + 2, sector);
	iso_both32(p + 10, size);
	memcpy(p + 18, date, sizeof(date));
	p[25] = flags;
	iso_both16(p + 28, 1);
	p[32] = name_length;
	memcpy(p + 33, name, name_length);
	return p + p[0];
}

/* ISO_SECTORS * 2048 bytes */
static inline BYTE *create_iso(void)
{
	BYTE *image = (BYTE *)calloc(ISO_SECTORS, 2048), *volume = image + 16 * 2048, *p;
	int i;

	volume[0] = 1;
	memcpy(volume + 1, "CD001\1", 6);
	memset(volume + 8, ' ', 64);
	memcpy(volume + 40, ISO_LABEL, strlen(ISO_LABEL));
	iso_both32(volume + 80, ISO_SECTORS);
	iso_both16(volume + 120, 1);
	iso_both16(volume + 124, 1);
	iso_both16(volume + 128, 2048);
	iso_both32(volume + 132, 10);
	volume[140] = 18;		/* path tables, for both kinds of processors */
	volume[151] = 19;
	iso_entry(volume + 156, "\0", 1, 20, 2048, 2);
	memset(volume + 190, ' ', 813 - 190);
	for (i = 0; i < 4; i++) {
		memcpy(volume + 813 + 17 * i, i & 2 ? "0000000000000000" : "2026122912000000", 16);
		volume[813 + 17 * i + 16] = 0;
	}
	volume[881] = 1;
	volume[2048] = 0xff;
	memcpy(volume + 2048 + 1, "CD001\1", 6);
	image[18 * 2048] = image[19 * 2048] = 1;
	image[18 * 2048 + 2] = image[19 * 2048 + 5] = 20;
	image[18 * 2048 + 6] = image[19 * 2048 + 7] = 1;
	p = image + 20 * 2048;
	p = iso_entry(p, "\0", 1, 20, 2048, 2);
	p = iso_entry(p, "\1", 1, 20, 2048, 2);
	iso_entry(p, ISO_FILE ";1", strlen(ISO_FILE) + 2, 21, strlen(ISO_TEXT), 0);
	memcpy(image + 21 * 2048, ISO_TEXT, strlen(ISO_TEXT));
	/* something at the end, which must come from the right sectors */
	for (i = 22; i < ISO_SECTORS; i++)
		memset(image + i * 2048, i, 2048);
	return image;
}

#endif
