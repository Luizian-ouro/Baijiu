/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * What is behind the adapters of test drivers: a network in which every address answers ARP requests, pings and what
 * is sent to UDP port 7, in upper case.
 */
static const UCHAR peer_mac[6] = { 2, 0, 0, 0x4c, 0x53, 0x57 };

static BOOLEAN is_same(const void *a, const void *b, ULONG size)
{
	return RtlCompareMemory(a, b, size) == size;
}

static void swap(UCHAR *a, UCHAR *b, ULONG size)
{
	UCHAR byte;

	while (size--) {
		byte = *a;
		*a++ = *b;
		*b++ = byte;
	}
}

static BOOLEAN make_ip_answer(UCHAR *data, ULONG size)
{
	ULONG i;

	if (size < 28 || data[0] != 0x45)
		return FALSE;
	if (data[9] == 17 && !data[22] && data[23] == 7) {
		swap(data + 20, data + 22, 2);
		data[26] = data[27] = 0;	/* no checksum */
		for (i = 28; i < size; i++)
			if (data[i] >= 'a' && data[i] <= 'z')
				data[i] -= 'a' - 'A';
	} else if (data[9] == 1 && data[20] == 8) {
		i = data[22] + 8;
		data[20] = 0;
		data[22] = (UCHAR)i;
		if (i > 0xff && !++data[23])
			data[22]++;
	} else {
		return FALSE;
	}
	swap(data + 12, data + 16, 4);
	return TRUE;
}

/* with the header of Ethernet */
static BOOLEAN make_answer(UCHAR *data, ULONG size)
{
	ULONG type = data[12] << 8 | data[13];

	if (type == 0x806 && size >= 42 && data[21] == 1) {
		if (is_same(data + 28, data + 38, 4) || is_same(data + 28, "\0\0\0", 4))
			return FALSE;	/* somebody says or asks who has their own address */
		RtlCopyMemory(data, data + 6, 6);
		RtlCopyMemory(data + 6, peer_mac, 6);
		data[21] = 2;
		swap(data + 22, data + 32, 10);
		RtlCopyMemory(data + 22, peer_mac, 6);
		return TRUE;
	}
	if (type != 0x800 || !is_same(data, peer_mac, 6) || !make_ip_answer(data + 14, size - 14))
		return FALSE;
	swap(data, data + 6, 6);
	return TRUE;
}
