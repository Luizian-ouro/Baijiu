/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The marked block that bju-net keeps in the resolver file, which "bju net status" reads too. */
#ifndef LSW_NET_DNS_H
#define LSW_NET_DNS_H

#include <stddef.h>
#include <string.h>

/* The two lines that bju-net writes around its entries, and the one notion of them that both
 * programs use.  A line is a marker only when it is exactly one of these: the writer emits the
 * marker and then the end of the line, so a line that merely starts with a marker belongs to
 * somebody else, and the entries between "# BEGIN lsw-something-else" and the next "# END lsw"
 * are not a block of this program.  Taking those out would delete the name servers of another
 * one; leaving them where they are costs a file that says something this program did not. */
#define DNS_MARK_BEGIN	"# BEGIN lsw (managed by bju-net; do not edit)"
#define DNS_MARK_END	"# END lsw"

enum dns_mark {
	DNS_BLOCK_NONE,
	DNS_BLOCK_BEGIN,
	DNS_BLOCK_END,
};

/* Which marker @line is, of @size bytes and without the newline that ends it.  A file that was
 * saved elsewhere ends its lines with "\r\n", and that one "\r" is the end of the line, not part
 * of the marker, so the block of such a file is still the block of this program; anything else
 * after a marker, such as a space, makes the line somebody else's. */
static inline enum dns_mark dns_mark(const char *line, size_t size)
{
	if (size && line[size - 1] == '\r')
		size--;
	if (size == sizeof(DNS_MARK_BEGIN) - 1 && !memcmp(line, DNS_MARK_BEGIN, size))
		return DNS_BLOCK_BEGIN;
	if (size == sizeof(DNS_MARK_END) - 1 && !memcmp(line, DNS_MARK_END, size))
		return DNS_BLOCK_END;
	return DNS_BLOCK_NONE;
}

#endif
