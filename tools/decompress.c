// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * The compression formats of Windows images
 *
 * XPRESS is described in Microsoft's [MS-XCA] as "LZ77+Huffman", LZX in their
 * description of the cabinet format; images use a variant of it without the
 * header of a cabinet's data.  LZMS has no official description.  It is
 * LZ77 again, with two differences:
 *
 * - The decisions what comes next are coded with a range coder, which reads
 *   units of 16 bits from the beginning of the data.  Everything else is in
 *   Huffman codes and plain bits, which are read from the end backwards.  The
 *   codes are made from how often the symbols were used up to now.
 * - Besides copies of earlier bytes there are "delta" copies, for tables whose
 *   entries grow in the same way as earlier ones.
 *
 * LZX and LZMS also change the targets of x86 instructions before compressing,
 * which has to be undone.
 *
 * Each chunk is on its own.  All input can be damaged: a chunk either gives
 * exactly the number of bytes asked for or an error.
 */
#include <stdlib.h>
#include <string.h>

#include "winimage.h"

#define MAX_SYMBOLS	799
#define MAX_LENGTH	16	/* of a code */
#define FAST_BITS	10

struct huffman {
	uint16_t fast[1 << FAST_BITS];		/* symbol << 5 | length, 0: a longer code or none */
	uint16_t symbols[MAX_SYMBOLS];		/* in the order of their codes */
	uint32_t end[MAX_LENGTH + 1];		/* after the last code of this length, in 16 bits */
	uint32_t first[MAX_LENGTH + 1];		/* first code of this length */
	uint16_t index[MAX_LENGTH + 1];		/* its place in symbols[] */
};

/* Fails if there are more codes than possible.  Fewer are only an error when one of the others is used. */
static int make_decoder(struct huffman *h, const uint8_t *lengths, unsigned int count)
{
	unsigned int counts[MAX_LENGTH + 1] = { 0 }, next[MAX_LENGTH + 1], i, length, index = 0;
	uint32_t code = 0;

	for (i = 0; i < count; i++)
		counts[lengths[i]]++;
	for (length = 1; length <= MAX_LENGTH; length++) {
		h->first[length] = code;
		h->index[length] = next[length] = index;
		code += counts[length];
		index += counts[length];
		h->end[length] = code << (MAX_LENGTH - length);
		if (h->end[length] > 1u << MAX_LENGTH)
			return -1;
		code <<= 1;
	}
	for (i = 0; i < count; i++)
		if (lengths[i])
			h->symbols[next[lengths[i]]++] = i;

	memset(h->fast, 0, sizeof(h->fast));
	for (length = 1; length <= FAST_BITS; length++) {
		unsigned int step = 1u << (FAST_BITS - length), at = h->first[length] * step, j;

		for (i = 0; i < counts[length]; i++)
			for (j = 0; j < step; j++)
				h->fast[at++] = h->symbols[h->index[length] + i] << 5 | length;
	}
	return 0;
}

/* bits from units of 16 bits, highest bit first; after the end come zeros */
struct bits {
	const uint8_t *next, *end;
	uint64_t buffer;	/* the next bit is the highest one */
	int count;
	int backwards;		/* from next down to end */
	int overrun;		/* how many units were not there */
};

static inline unsigned int le16(const uint8_t *p)
{
	return p[0] | p[1] << 8;
}

static inline uint32_t le32(const uint8_t *p)
{
	return le16(p) | (uint32_t)le16(p + 2) << 16;
}

static inline void put_le32(uint8_t *p, uint32_t value)
{
	p[0] = value;
	p[1] = value >> 8;
	p[2] = value >> 16;
	p[3] = value >> 24;
}

static inline void fill_bits(struct bits *b, int wanted)
{
	unsigned int unit;

	while (b->count < wanted) {
		unit = 0;
		if (b->backwards) {
			if (b->next - b->end >= 2)
				unit = le16(b->next -= 2);
			else
				b->overrun++;
		} else {
			if (b->end - b->next >= 2) {
				unit = le16(b->next);
				b->next += 2;
			} else {
				b->overrun++;
			}
		}
		b->buffer |= (uint64_t)unit << (48 - b->count);
		b->count += 16;
	}
}

static inline void drop_bits(struct bits *b, int count)
{
	b->buffer <<= count;
	b->count -= count;
}

/* up to 32 */
static inline uint32_t get_bits(struct bits *b, int count)
{
	uint32_t value;

	if (!count)
		return 0;
	fill_bits(b, count);
	value = b->buffer >> (64 - count);
	drop_bits(b, count);
	return value;
}

/* -1 if there is no such code */
static inline int get_symbol(struct bits *b, const struct huffman *h)
{
	unsigned int code, entry, length;

	fill_bits(b, MAX_LENGTH);
	entry = h->fast[b->buffer >> (64 - FAST_BITS)];
	if (entry) {
		drop_bits(b, entry & 31);
		return entry >> 5;
	}
	code = b->buffer >> (64 - MAX_LENGTH);
	for (length = FAST_BITS + 1; length <= MAX_LENGTH; length++) {
		if (code >= h->end[length])
			continue;
		drop_bits(b, length);
		return h->symbols[h->index[length] + (code >> (MAX_LENGTH - length)) - h->first[length]];
	}
	return -1;
}

/* The caller has checked that both are inside. */
static inline void copy_match(uint8_t *out, uint32_t offset, uint32_t length)
{
	const uint8_t *in = out - offset;

	if (offset >= length) {
		memcpy(out, in, length);
		return;
	}
	while (length--)
		*out++ = *in++;
}

/* ---- XPRESS ---- */

struct xpress {
	struct huffman codes;
	uint8_t lengths[512];
};

static int decompress_xpress(struct xpress *x, const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size)
{
	struct bits b = { .end = in + in_size };
	size_t pos = 0;
	unsigned int i;

	if (in_size < 256)
		return -1;
	for (i = 0; i < 256; i++) {
		x->lengths[2 * i] = in[i] & 15;
		x->lengths[2 * i + 1] = in[i] >> 4;
	}
	if (make_decoder(&x->codes, x->lengths, 512))
		return -1;
	b.next = in + 256;
	/*
	 * Bytes with long lengths stand between the units with the codes, after
	 * those that Microsoft's program had read by then: two at the beginning,
	 * and another one whenever fewer than 16 bits are left.
	 */
	fill_bits(&b, 32);
	while (pos < out_size) {
		int symbol, bits;
		uint32_t length, offset;

		symbol = get_symbol(&b, &x->codes);
		if (symbol < 0)
			return -1;
		fill_bits(&b, 16);
		if (symbol < 256) {
			out[pos++] = symbol;
			continue;
		}
		length = symbol & 15;
		bits = (symbol - 256) >> 4;
		if (length == 15) {
			if (b.end - b.next < 1)
				return -1;
			length = *b.next++;
			if (length == 255) {
				if (b.end - b.next < 2)
					return -1;
				length = le16(b.next);
				b.next += 2;
				if (!length) {
					if (b.end - b.next < 4)
						return -1;
					length = le32(b.next);
					b.next += 4;
				}
				if (length < 15 || length > out_size)
					return -1;
			} else {
				length += 15;
			}
		}
		length += 3;
		offset = (1u << bits) + get_bits(&b, bits);
		fill_bits(&b, 16);
		if (offset > pos || length > out_size - pos)
			return -1;
		copy_match(out + pos, offset, length);
		pos += length;
	}
	return 0;
}

/* ---- LZX ---- */

#define LZX_LENGTHS	249
#define LZX_MAX_SLOTS	50
#define LZX_FILE_SIZE	12000000	/* for the targets of calls, always the same in images */

struct lzx {
	struct huffman main, length, aligned, pre;
	uint8_t main_lengths[256 + 8 * LZX_MAX_SLOTS];
	uint8_t length_lengths[LZX_LENGTHS];
};

static int lzx_slots(size_t window)
{
	static const uint8_t slots[] = { 30, 32, 34, 36, 38, 42, 50 };
	unsigned int order = 15;

	while ((size_t)1 << order < window)
		order++;
	return order - 15 < sizeof(slots) ? slots[order - 15] : -1;
}

static int lzx_extra_bits(int slot)
{
	return slot < 4 ? 0 : slot < 36 ? slot / 2 - 1 : 17;
}

/* The lengths of codes are given as differences to those of the last block. */
static int lzx_read_lengths(struct lzx *l, struct bits *b, uint8_t *lengths, unsigned int count)
{
	uint8_t pre[20];
	unsigned int i, run;
	int symbol, value;

	for (i = 0; i < sizeof(pre); i++)
		pre[i] = get_bits(b, 4);
	if (make_decoder(&l->pre, pre, sizeof(pre)))
		return -1;
	for (i = 0; i < count; i += run) {
		run = 1;
		symbol = get_symbol(b, &l->pre);
		if (symbol < 0 || b->overrun > 4)
			return -1;
		if (symbol == 17 || symbol == 18) {
			run = symbol == 17 ? 4 + get_bits(b, 4) : 20 + get_bits(b, 5);
			value = 0;
		} else {
			if (symbol == 19) {
				run = 4 + get_bits(b, 1);
				symbol = get_symbol(b, &l->pre);
				if (symbol < 0 || symbol > 16)
					return -1;
			}
			value = (lengths[i] + 17 - symbol) % 17;
		}
		if (run > count - i)
			return -1;
		memset(lengths + i, value, run);
	}
	return 0;
}

static void lzx_undo_calls(uint8_t *data, size_t size)
{
	int32_t target;
	size_t i;

	for (i = 0; i + 10 < size; i++) {
		if (data[i] != 0xe8)
			continue;
		target = le32(data + i + 1);
		if (target >= -(int32_t)i && target < LZX_FILE_SIZE)
			put_le32(data + i + 1, target >= 0 ? target - (int32_t)i : target + LZX_FILE_SIZE);
		i += 4;
	}
}

static int decompress_lzx(struct lzx *l, size_t window, const uint8_t *in, size_t in_size,
			  uint8_t *out, size_t out_size)
{
	struct bits b = { .next = in, .end = in + in_size };
	uint32_t recent[3] = { 1, 1, 1 }, base[LZX_MAX_SLOTS];
	int slots = lzx_slots(window), calls = 0, i;
	size_t pos = 0;

	if (slots < 0)
		return -1;
	base[0] = 0;
	for (i = 1; i < slots; i++)
		base[i] = base[i - 1] + (1u << lzx_extra_bits(i - 1));
	memset(l->main_lengths, 0, sizeof(l->main_lengths));
	memset(l->length_lengths, 0, sizeof(l->length_lengths));

	while (pos < out_size) {
		unsigned int type = get_bits(&b, 3);
		size_t size = 32768, end;

		if (!get_bits(&b, 1)) {
			size = get_bits(&b, 16);
			if (window >= 65536)
				size = size << 8 | get_bits(&b, 8);
		}
		if (!size || size > out_size - pos || b.overrun)
			return -1;
		end = pos + size;

		if (type == 3) {
			/* up to the next unit, but at least one bit */
			if (!(b.count & 15))
				get_bits(&b, 16);
			b.next -= b.count / 16 * 2;
			b.count = 0;
			b.buffer = 0;
			if (b.overrun || b.end - b.next < 12 || size > (size_t)(b.end - b.next) - 12)
				return -1;
			for (i = 0; i < 3; i++) {
				recent[i] = le32(b.next);
				b.next += 4;
			}
			memcpy(out + pos, b.next, size);
			if (memchr(out + pos, 0xe8, size))
				calls = 1;
			b.next += size;
			if (size & 1 && b.next < b.end)
				b.next++;
			pos = end;
			continue;
		}
		if (type != 1 && type != 2)
			return -1;
		if (type == 2) {
			uint8_t lengths[8];

			for (i = 0; i < 8; i++)
				lengths[i] = get_bits(&b, 3);
			if (make_decoder(&l->aligned, lengths, 8))
				return -1;
		}
		if (lzx_read_lengths(l, &b, l->main_lengths, 256) ||
		    lzx_read_lengths(l, &b, l->main_lengths + 256, 8 * slots) ||
		    make_decoder(&l->main, l->main_lengths, 256 + 8 * slots) ||
		    lzx_read_lengths(l, &b, l->length_lengths, LZX_LENGTHS) ||
		    make_decoder(&l->length, l->length_lengths, LZX_LENGTHS))
			return -1;
		if (l->main_lengths[0xe8])
			calls = 1;

		while (pos < end) {
			int symbol = get_symbol(&b, &l->main), slot, extra;
			uint32_t length, offset;

			if (symbol < 0 || b.overrun > 4)
				return -1;
			if (symbol < 256) {
				out[pos++] = symbol;
				continue;
			}
			length = symbol & 7;
			slot = (symbol - 256) >> 3;
			if (length == 7) {
				symbol = get_symbol(&b, &l->length);
				if (symbol < 0)
					return -1;
				length += symbol;
			}
			length += 2;
			if (slot < 3) {
				offset = recent[slot];
				recent[slot] = recent[0];
			} else {
				extra = lzx_extra_bits(slot);
				offset = base[slot] - 2;
				if (type == 2 && extra >= 3) {
					offset += get_bits(&b, extra - 3) << 3;
					symbol = get_symbol(&b, &l->aligned);
					if (symbol < 0)
						return -1;
					offset += symbol;
				} else {
					offset += get_bits(&b, extra);
				}
				recent[2] = recent[1];
				recent[1] = recent[0];
			}
			recent[0] = offset;
			if (!offset || offset > pos || length > end - pos)
				return -1;
			copy_match(out + pos, offset, length);
			pos += length;
		}
	}
	if (calls)
		lzx_undo_calls(out, out_size);
	return 0;
}

/* ---- LZMS ---- */

#define LZMS_OFFSETS	799
#define LZMS_LENGTHS	54
#define LZMS_POWERS	8
#define LZMS_CODE_BITS	15
#define LZMS_REPEATS	3

/* a code that follows how often its symbols are used */
struct adaptive {
	struct huffman codes;
	uint32_t used[LZMS_OFFSETS];
	unsigned int symbols;
	unsigned int interval, left;	/* symbols until it is made anew */
};

/* a decision and the last ones of its kind, which select one of the entries */
struct decision {
	struct {
		uint64_t history;	/* the last 64 results */
		uint32_t zeros;		/* in the history */
	} entries[64];
	unsigned int state, mask;
};

struct lzms {
	struct adaptive literal, offset, length, delta_offset, power;
	struct decision main, match, lz, lz_repeat[LZMS_REPEATS - 1], delta, delta_repeat[LZMS_REPEATS - 1];
	uint32_t offset_base[LZMS_OFFSETS + 1], length_base[LZMS_LENGTHS + 1];
	uint8_t offset_bits[LZMS_OFFSETS], length_bits[LZMS_LENGTHS];
	int32_t last_use[65536];
};

struct range {
	const uint8_t *next, *end;
	uint32_t range, code;
	int overrun;
};

/* The first of the slots of a value are 1 apart, the next ones 2, then 4 and so on. */
static void lzms_make_slots(uint32_t *base, uint8_t *bits, const uint8_t *runs, unsigned int count, uint32_t last)
{
	unsigned int slot = 0, i, j;
	uint32_t value = 0;

	for (i = 0; i < count; i++)
		for (j = 0; j < runs[i]; j++) {
			value += 1u << i;
			base[slot++] = value;
		}
	base[slot] = last;
	for (i = 0; i < slot; i++)
		for (bits[i] = 0; base[i + 1] - base[i] >= 2u << bits[i]; bits[i]++)
			;
}

static struct lzms *new_lzms(void)
{
	static const uint8_t offset_runs[] = {
		9, 0, 9, 7, 10, 15, 15, 20, 20, 30, 33, 40, 42, 45, 60, 73, 80, 85, 95, 105, 6
	};
	static const uint8_t length_runs[] = { 27, 4, 6, 4, 5, 2, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 1 };
	struct lzms *l = calloc(1, sizeof(*l));

	if (!l)
		return NULL;
	lzms_make_slots(l->offset_base, l->offset_bits, offset_runs, sizeof(offset_runs), 0x7fffffff);
	lzms_make_slots(l->length_base, l->length_bits, length_runs, sizeof(length_runs), 0x400108ab);
	return l;
}

/*
 * The lengths of a Huffman code.  Of two nodes that are used equally often, a
 * symbol goes before a pair, and a symbol with a lower number before a higher.
 */
static void lzms_make_code(struct adaptive *a)
{
	uint16_t order[LZMS_OFFSETS], other[LZMS_OFFSETS], parent[2 * LZMS_OFFSETS];
	uint32_t weight[2 * LZMS_OFFSETS];
	unsigned int counts[LZMS_CODE_BITS + 1] = { 0 }, starts[65], n = a->symbols;
	unsigned int leaf = 0, pair = n, next, i, length;
	uint8_t lengths[LZMS_OFFSETS], depth[2 * LZMS_OFFSETS];

	if (n < 2) {
		lengths[0] = 1;
		make_decoder(&a->codes, lengths, n);
		return;
	}
	/* sort by use, which is below 4096 */
	memset(starts, 0, sizeof(starts));
	for (i = 0; i < n; i++)
		starts[(a->used[i] & 63) + 1]++;
	for (i = 0; i < 64; i++)
		starts[i + 1] += starts[i];
	for (i = 0; i < n; i++)
		other[starts[a->used[i] & 63]++] = i;
	memset(starts, 0, sizeof(starts));
	for (i = 0; i < n; i++)
		starts[(a->used[i] >> 6 & 63) + 1]++;
	for (i = 0; i < 64; i++)
		starts[i + 1] += starts[i];
	for (i = 0; i < n; i++)
		order[starts[a->used[other[i]] >> 6 & 63]++] = other[i];

	/* nodes 0 to n - 1 are the symbols, the others are pairs in the order they are made */
	for (i = 0; i < n; i++)
		weight[i] = a->used[order[i]];
	for (next = n; next < 2 * n - 1; next++) {
		weight[next] = 0;
		for (i = 0; i < 2; i++) {
			unsigned int node = leaf < n && (pair == next || weight[leaf] <= weight[pair]) ?
					    leaf++ : pair++;

			weight[next] += weight[node];
			parent[node] = next;
		}
	}

	/* A pair that would be too deep takes the place of one of the longest codes that can be split. */
	counts[1] = 2;
	depth[2 * n - 2] = 0;
	for (i = 2 * n - 3; i >= n; i--) {
		depth[i] = depth[parent[i]] + 1;
		length = depth[i];
		if (length >= LZMS_CODE_BITS) {
			length = LZMS_CODE_BITS - 1;
			while (!counts[length])
				length--;
		}
		counts[length]--;
		counts[length + 1] += 2;
	}
	for (i = 0, length = LZMS_CODE_BITS; length; length--)
		while (counts[length]) {
			counts[length]--;
			lengths[order[i++]] = length;
		}
	make_decoder(&a->codes, lengths, n);
}

static void lzms_start_code(struct adaptive *a, unsigned int symbols, unsigned int interval)
{
	unsigned int i;

	a->symbols = symbols;
	a->interval = a->left = interval;
	for (i = 0; i < symbols; i++)
		a->used[i] = 1;
	lzms_make_code(a);
}

static inline int lzms_symbol(struct adaptive *a, struct bits *b)
{
	unsigned int i;
	int symbol = get_symbol(b, &a->codes);

	if (symbol < 0)
		return -1;
	a->used[symbol]++;
	if (!--a->left) {
		lzms_make_code(a);
		for (i = 0; i < a->symbols; i++)
			a->used[i] = a->used[i] / 2 + 1;
		a->left = a->interval;
	}
	return symbol;
}

static void lzms_start_decision(struct decision *d, unsigned int count)
{
	unsigned int i;

	d->state = 0;
	d->mask = count - 1;
	for (i = 0; i < count; i++) {
		d->entries[i].history = 0x55555555;
		d->entries[i].zeros = 48;
	}
}

static inline int lzms_decide(struct decision *d, struct range *r)
{
	uint32_t zeros = d->entries[d->state].zeros, bound;
	uint64_t history = d->entries[d->state].history;
	int bit;

	if (r->range < 0x10000) {
		r->range <<= 16;
		r->code <<= 16;
		if (r->end - r->next >= 2) {
			r->code |= le16(r->next);
			r->next += 2;
		} else {
			r->overrun++;
		}
	}
	bound = (r->range >> 6) * (zeros < 1 ? 1 : zeros > 63 ? 63 : zeros);
	bit = r->code >= bound;
	if (bit) {
		r->range -= bound;
		r->code -= bound;
	} else {
		r->range = bound;
	}
	d->entries[d->state].zeros = zeros + (history >> 63) - bit;
	d->entries[d->state].history = history << 1 | bit;
	d->state = (d->state << 1 | bit) & d->mask;
	return bit;
}

/*
 * Which of the last places is used again.  Of the kind of copy that came
 * directly before, the last place is out of question: it would have been one
 * longer copy.  @queue has room for one more because of that.
 */
static inline uint64_t lzms_repeat(struct decision *d, struct range *r, uint64_t *queue, int skip)
{
	int index = skip;
	uint64_t value;

	if (lzms_decide(&d[0], r))
		index += 1 + lzms_decide(&d[1], r);
	value = queue[index];
	for (; index; index--)
		queue[index] = queue[index - 1];
	return queue[0] = value;
}

static inline uint64_t lzms_remember(uint64_t *queue, uint64_t value)
{
	int i;

	for (i = LZMS_REPEATS; i; i--)
		queue[i] = queue[i - 1];
	return queue[0] = value;
}

/*
 * Relative addresses in x86 code were replaced by absolute ones, which repeat
 * more often.  That was done to all data where it looks like code: when the
 * same target (its lower 16 bits) came up twice within 64 KB, what follows
 * counts as code for the next 1023 bytes.
 */
static void lzms_undo_code(int32_t *last_use, uint8_t *data, int32_t size)
{
	int32_t i, code = -1024, limit, at, end;
	uint16_t target;

	if (size <= 17)
		return;
	for (i = 0; i < 65536; i++)
		last_use[i] = -65536;
	for (i = 1; i < size - 16; i++) {
		const uint8_t *p = data + i;

		limit = 1023;
		switch (p[0]) {
		case 0x48:	/* mov or lea with an address relative to rip */
			if ((p[1] == 0x8b && (p[2] == 0x05 || p[2] == 0x0d)) ||
			    (p[1] == 0x8d && (p[2] & 7) == 5)) {
				at = i + 3;
				break;
			}
			continue;
		case 0x4c:
			if (p[1] == 0x8d && (p[2] & 7) == 5) {
				at = i + 3;
				break;
			}
			continue;
		case 0xe8:	/* call */
			limit = 511;
			at = i + 1;
			break;
		case 0xe9:	/* jmp, which stays as it is */
			i += 4;
			continue;
		case 0xf0:	/* lock add */
			if (p[1] == 0x83 && p[2] == 0x05) {
				at = i + 3;
				break;
			}
			continue;
		case 0xff:	/* call through a pointer */
			if (p[1] == 0x15) {
				at = i + 2;
				break;
			}
			continue;
		default:
			continue;
		}
		if (i - code <= limit)
			put_le32(data + at, le32(data + at) - i);
		target = i + le16(data + at);
		end = at + 3;
		if (end - last_use[target] <= 65535)
			code = end;
		last_use[target] = end;
		i = end;
	}
}

static int decompress_lzms(struct lzms *l, const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size)
{
	struct bits b = { .next = in + in_size, .end = in, .backwards = 1 };
	struct range r = { .next = in + 4, .end = in + in_size, .range = 0xffffffff };
	uint64_t offsets[LZMS_REPEATS + 1], deltas[LZMS_REPEATS + 1];
	enum { LITERAL, COPY, DELTA } last = LITERAL;
	unsigned int slots = 0, i;
	size_t pos = 0;

	if (in_size < 4 || in_size & 1 || out_size > 0x40000000)
		return -1;
	r.code = le16(in) << 16 | le16(in + 2);

	/* only as many slots as the size needs */
	while (slots < LZMS_OFFSETS && l->offset_base[slots] <= out_size - 1)
		slots++;
	lzms_start_code(&l->literal, 256, 1024);
	lzms_start_code(&l->offset, slots, 1024);
	lzms_start_code(&l->length, LZMS_LENGTHS, 512);
	lzms_start_code(&l->delta_offset, slots, 1024);
	lzms_start_code(&l->power, LZMS_POWERS, 512);
	lzms_start_decision(&l->main, 16);
	lzms_start_decision(&l->match, 32);
	lzms_start_decision(&l->lz, 64);
	lzms_start_decision(&l->delta, 64);
	for (i = 0; i < LZMS_REPEATS - 1; i++) {
		lzms_start_decision(&l->lz_repeat[i], 64);
		lzms_start_decision(&l->delta_repeat[i], 64);
	}
	for (i = 0; i <= LZMS_REPEATS; i++)
		offsets[i] = deltas[i] = i + 1;

	while (pos < out_size) {
		uint64_t place;
		uint32_t offset, length, span;
		int symbol, power;

		if (b.overrun > 4 || r.overrun > 2)
			return -1;
		if (!lzms_decide(&l->main, &r)) {
			symbol = lzms_symbol(&l->literal, &b);
			if (symbol < 0)
				return -1;
			out[pos++] = symbol;
			last = LITERAL;
			continue;
		}
		if (!lzms_decide(&l->match, &r)) {
			if (lzms_decide(&l->lz, &r)) {
				offset = lzms_repeat(l->lz_repeat, &r, offsets, last == COPY);
			} else {
				symbol = lzms_symbol(&l->offset, &b);
				if (symbol < 0)
					return -1;
				offset = l->offset_base[symbol] + get_bits(&b, l->offset_bits[symbol]);
				lzms_remember(offsets, offset);
			}
			power = -1;
			last = COPY;
		} else {
			if (lzms_decide(&l->delta, &r)) {
				place = lzms_repeat(l->delta_repeat, &r, deltas, last == DELTA);
			} else {
				power = lzms_symbol(&l->power, &b);
				symbol = lzms_symbol(&l->delta_offset, &b);
				if (power < 0 || symbol < 0)
					return -1;
				place = l->offset_base[symbol] + get_bits(&b, l->offset_bits[symbol]);
				place = lzms_remember(deltas, (uint64_t)power << 32 | place);
			}
			offset = place;
			power = place >> 32;
			last = DELTA;
		}
		symbol = lzms_symbol(&l->length, &b);
		if (symbol < 0)
			return -1;
		length = l->length_base[symbol] + get_bits(&b, l->length_bits[symbol]);
		if (length > out_size - pos)
			return -1;
		if (power < 0) {
			if (offset > pos)
				return -1;
			copy_match(out + pos, offset, length);
			pos += length;
			continue;
		}
		span = 1u << power;
		if (((uint64_t)offset << power) + span > pos)
			return -1;
		offset <<= power;
		for (; length; length--, pos++)
			out[pos] = out[pos - offset] + out[pos - span] - out[pos - offset - span];
	}
	lzms_undo_code(l->last_use, out, out_size);
	return 0;
}

/* ---- */

struct decompressor {
	enum compression format;
	size_t chunk;
	union {
		struct xpress *xpress;
		struct lzx *lzx;
		struct lzms *lzms;
		void *any;
	};
};

struct decompressor *new_decompressor(enum compression format, size_t chunk)
{
	struct decompressor *d = calloc(1, sizeof(*d));

	if (!d)
		return NULL;
	d->format = format;
	d->chunk = chunk;
	if (format == XPRESS && chunk <= 65536)
		d->xpress = malloc(sizeof(*d->xpress));
	else if (format == LZX && lzx_slots(chunk) > 0)
		d->lzx = malloc(sizeof(*d->lzx));
	else if (format == LZMS && chunk <= 0x40000000)
		d->lzms = new_lzms();
	if (!d->any) {
		free(d);
		return NULL;
	}
	return d;
}

void free_decompressor(struct decompressor *d)
{
	if (d)
		free(d->any);
	free(d);
}

int decompress(struct decompressor *d, const void *in, size_t in_size, void *out, size_t out_size)
{
	if (!out_size || out_size > d->chunk)
		return -1;
	switch (d->format) {
	case XPRESS:
		return decompress_xpress(d->xpress, in, in_size, out, out_size);
	case LZX:
		return decompress_lzx(d->lzx, d->chunk, in, in_size, out, out_size);
	case LZMS:
		return decompress_lzms(d->lzms, in, in_size, out, out_size);
	default:
		return -1;
	}
}
