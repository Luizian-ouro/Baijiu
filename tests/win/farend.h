/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The other end of the network, which tests/net/protocol.py is, for the tests of network drivers */
#ifndef FAREND_H
#define FAREND_H

static const char *test_name;
static const char *near_address, *far_address;
static SOCKET control = INVALID_SOCKET;
static UCHAR near_mac[6], far_mac[6];

static char answer[600000];

static char *tell(const char *format, ...)
{
	char line[200];
	int size = 0, ret;
	va_list args;

	va_start(args, format);
	vsprintf(line, format, args);
	va_end(args);
	strcat(line, "\n");
	if (send(control, line, strlen(line), 0) != (int)strlen(line)) {
		CHECK(0, "no connection to protocol.py");
		exit(finish(test_name));
	}
	do {
		ret = recv(control, answer + size, sizeof(answer) - 1 - size, 0);
		if (ret <= 0) {
			CHECK(0, "no answer from protocol.py");
			exit(finish(test_name));
		}
		size += ret;
	} while (answer[size - 1] != '\n');
	answer[size - 1] = 0;
	CHECK(strncmp(answer, "error", 5), "%s", line);
	return answer;
}

static void parse_bytes(const char *hex, UCHAR *data, int count)
{
	unsigned int value;

	while (count--) {
		sscanf(hex, "%2x", &value);
		*data++ = value;
		hex += 2;
	}
}

static inline const char *format_mac(const UCHAR *mac)
{
	static char buffer[4][20];
	static int next;
	char *ret = buffer[next++ & 3];

	sprintf(ret, "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	return ret;
}

static void connect_control(void)
{
	struct sockaddr_in addr = { AF_INET, htons(99) };

	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	control = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(!connect(control, (struct sockaddr *)&addr, sizeof(addr)), "protocol.py isn't there: %d", WSAGetLastError());
	tell("addresses");
	parse_bytes(answer, near_mac, 6);
	parse_bytes(answer + 13, far_mac, 6);
}

/* what protocol.py sends */
static inline BOOL check_pattern(const UCHAR *data, ULONG size)
{
	ULONG i;

	for (i = 1; i < size; i++)
		if (data[i] != (UCHAR)(i * 3 + data[0]))
			return FALSE;
	return TRUE;
}

static inline USHORT checksum(const UCHAR *data, ULONG size, ULONG sum)
{
	ULONG i;

	for (i = 0; i + 1 < size; i += 2)
		sum += data[i] << 8 | data[i + 1];
	if (size & 1)
		sum += data[size - 1] << 8;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return ~sum;
}

#endif
