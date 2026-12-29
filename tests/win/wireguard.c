/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * WireGuard's own driver for Windows, through its library: that brings the driver and makes a software
 * device for the adapter.  The driver does the rest, with sockets of the kernel.
 *
 * tests/net/wireguard.py starts this program, and is the other side of the tunnel:
 *     wireguard64.exe wireguard.dll own_key peer_key preshared_key endpoint:port {own address, peer address}...
 */
#include <stddef.h>
#include "network.h"

typedef struct test_adapter *ADAPTER;

/* of the library, as its documentation describes them */
struct allowed_ip {
	union {
		IN_ADDR v4;
		IN6_ADDR v6;
	} addr;
	USHORT family;
	BYTE cidr;
	DWORD pad;
};

struct peer {
	DWORD flags;
	DWORD reserved;
	BYTE public_key[32];
	BYTE preshared_key[32];
	WORD keepalive;
	SOCKADDR_INET endpoint;
	DWORD64 tx_bytes __attribute__((aligned(8)));
	DWORD64 rx_bytes __attribute__((aligned(8)));
	DWORD64 last_handshake __attribute__((aligned(8)));
	DWORD ip_count;
	DWORD pad;
};

struct config {
	DWORD flags;
	WORD port;
	BYTE private_key[32];
	BYTE public_key[32];
	DWORD peer_count;
	struct peer peer __attribute__((aligned(8)));
	struct allowed_ip ips[4];
};

#define HAS_PRIVATE_KEY 2
#define HAS_LISTEN_PORT 4
#define REPLACE_PEERS 8
#define PEER_HAS_PUBLIC_KEY 1
#define PEER_HAS_PRESHARED_KEY 2
#define PEER_HAS_KEEPALIVE 4
#define PEER_HAS_ENDPOINT 8
#define PEER_REPLACE_IPS 32

static ADAPTER (WINAPI *pWireGuardCreateAdapter)(const WCHAR *name, const WCHAR *type, const GUID *guid);
static ADAPTER (WINAPI *pWireGuardOpenAdapter)(const WCHAR *name);
static void (WINAPI *pWireGuardCloseAdapter)(ADAPTER adapter);
static BOOL (WINAPI *pWireGuardDeleteDriver)(void);
static void (WINAPI *pWireGuardGetAdapterLUID)(ADAPTER adapter, NET_LUID *luid);
static DWORD (WINAPI *pWireGuardGetRunningDriverVersion)(void);
static void (WINAPI *pWireGuardSetLogger)(void (CALLBACK *logger)(int level, DWORD64 time, const WCHAR *message));
static BOOL (WINAPI *pWireGuardSetAdapterLogging)(ADAPTER adapter, int state);
static BOOL (WINAPI *pWireGuardSetAdapterState)(ADAPTER adapter, int state);
static BOOL (WINAPI *pWireGuardGetAdapterState)(ADAPTER adapter, int *state);
static BOOL (WINAPI *pWireGuardSetConfiguration)(ADAPTER adapter, const struct config *config, DWORD size);
static BOOL (WINAPI *pWireGuardGetConfiguration)(ADAPTER adapter, struct config *config, DWORD *size);

#define NAME	L"LSW test"

static const GUID guid = { 0x4c535700, 0x1234, 0x4321, { 0x81, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07 } };
static ADAPTER adapter;
static BYTE private_key[32], public_key[32], preshared_key[32];
static SOCKADDR_INET endpoint;
static const char *own, *other, *own6, *other6;
static LONG errors;
static struct config config;

static void CALLBACK logger(int level, DWORD64 time, const WCHAR *message)
{
	/* the driver doesn't write all lines if there are many at once */
	if (level && !wcsstr(message, L"swallowed by rate limiting"))
		InterlockedIncrement(&errors);
	printf("     wireguard: %s%ls\n", level == 2 ? "error: " : level ? "warning: " : "", message);
	fflush(stdout);
}

static BOOL load_library(const char *path)
{
	HMODULE module = LoadLibraryA(path);

	if (!module)
		return FALSE;
#define X(name) if (!(p##name = (void *)GetProcAddress(module, #name))) return FALSE
	X(WireGuardCreateAdapter);
	X(WireGuardOpenAdapter);
	X(WireGuardCloseAdapter);
	X(WireGuardDeleteDriver);
	X(WireGuardGetAdapterLUID);
	X(WireGuardGetRunningDriverVersion);
	X(WireGuardSetLogger);
	X(WireGuardSetAdapterLogging);
	X(WireGuardSetAdapterState);
	X(WireGuardGetAdapterState);
	X(WireGuardSetConfiguration);
	X(WireGuardGetConfiguration);
#undef X
	return TRUE;
}

/* asks the other side directly, not through the tunnel */
static const char *command(const char *text)
{
	static char reply[200];
	SOCKADDR_IN addr = endpoint.Ipv4;
	SOCKET sock = socket(AF_INET, SOCK_DGRAM, 0);
	DWORD timeout = 30000;
	int len;

	addr.sin_port = htons(9);
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	connect(sock, (struct sockaddr *)&addr, sizeof(addr));
	send(sock, text, (int)strlen(text), 0);
	len = recv(sock, reply, sizeof(reply) - 1, 0);
	reply[max(len, 0)] = 0;
	closesocket(sock);
	return reply;
}

struct stats { int handshakes, initiated, in, out, bad; };

static struct stats get_stats(void)
{
	struct stats ret = { -1 };

	sscanf(command("stats"), "%d %d %d %d %d", &ret.handshakes, &ret.initiated, &ret.in, &ret.out, &ret.bad);
	return ret;
}

static void add_address(const char *str)
{
	MIB_UNICASTIPADDRESS_ROW row;
	DWORD err;

	InitializeUnicastIpAddressEntry(&row);
	row.InterfaceLuid = luid;
	if (strchr(str, ':')) {
		row.Address.si_family = AF_INET6;
		inet_pton(AF_INET6, str, &row.Address.Ipv6.sin6_addr);
		row.OnLinkPrefixLength = 64;
	} else {
		set_address(&row.Address, str);
		row.OnLinkPrefixLength = 24;
	}
	row.DadState = IpDadStatePreferred;
	err = CreateUnicastIpAddressEntry(&row);
	CHECK(!err || err == ERROR_OBJECT_ALREADY_EXISTS, "error %lu", err);
}

static void test_create(void)
{
	MIB_IF_ROW2 row;
	DWORD version;
	double start = seconds();

	adapter = pWireGuardCreateAdapter(NAME, L"WireGuard", &guid);
	CHECK(adapter != NULL);
	if (!adapter)
		return;
	printf("     created after %.1f s\n", seconds() - start);
	CHECK(pWireGuardSetAdapterLogging(adapter, 1));
	version = pWireGuardGetRunningDriverVersion();
	CHECK(version >= 0x10000 || version == 10, "version %lx", version);
	printf("     driver %lu.%lu\n", version >> 16, version & 0xffff);
	pWireGuardGetAdapterLUID(adapter, &luid);
	memset(&row, 0, sizeof(row));
	row.InterfaceLuid = luid;
	CHECK(!GetIfEntry2(&row));
	CHECK(!wcscmp(row.Alias, NAME), "%ls", row.Alias);
	CHECK(row.Type == IF_TYPE_PROP_VIRTUAL, "type %lu", row.Type);
	CHECK(IsEqualGUID(&row.InterfaceGuid, &guid));
}

static void test_configure(void)
{
	struct config now;
	DWORD size;
	int state = -1;

	memset(&config, 0, sizeof(config));
	config.flags = HAS_PRIVATE_KEY | HAS_LISTEN_PORT | REPLACE_PEERS;
	config.port = 0;
	memcpy(config.private_key, private_key, 32);
	config.peer_count = 1;
	config.peer.flags = PEER_HAS_PUBLIC_KEY | PEER_HAS_PRESHARED_KEY | PEER_HAS_ENDPOINT | PEER_REPLACE_IPS;
	memcpy(config.peer.public_key, public_key, 32);
	memcpy(config.peer.preshared_key, preshared_key, 32);
	config.peer.endpoint = endpoint;
	config.peer.ip_count = other6 ? 2 : 1;
	config.ips[0].family = AF_INET;
	config.ips[0].cidr = 32;
	config.ips[0].addr.v4.s_addr = inet_addr(other);
	if (other6) {
		config.ips[1].family = AF_INET6;
		config.ips[1].cidr = 128;
		inet_pton(AF_INET6, other6, &config.ips[1].addr.v6);
	}
	CHECK(pWireGuardSetConfiguration(adapter, &config, sizeof(config)));

	size = 0;
	CHECK(!pWireGuardGetConfiguration(adapter, &now, &size) && GetLastError() == ERROR_MORE_DATA);
	CHECK(size >= offsetof(struct config, ips), "size %lu", size);
	size = sizeof(now);
	memset(&now, 0, sizeof(now));
	CHECK(pWireGuardGetConfiguration(adapter, &now, &size));
	CHECK(!memcmp(now.private_key, private_key, 32));
	CHECK(now.peer_count == 1 && !memcmp(now.peer.public_key, public_key, 32));
	CHECK(now.peer.ip_count == config.peer.ip_count, "%lu", now.peer.ip_count);
	CHECK(!now.peer.last_handshake && !now.peer.tx_bytes && !now.peer.rx_bytes);

	CHECK(pWireGuardGetAdapterState(adapter, &state) && !state, "state %d", state);
	add_address(own);
	if (own6)
		add_address(own6);
	CHECK(pWireGuardSetAdapterState(adapter, 1));
	CHECK(pWireGuardGetAdapterState(adapter, &state) && state == 1, "state %d", state);
	size = sizeof(now);
	CHECK(pWireGuardGetConfiguration(adapter, &now, &size) && now.port, "port %u", now.port);
	CHECK(get_address(own, 5000) == 24);
}

static void test_datagrams(void)
{
	static const int sizes[] = { 1, 15, 16, 17, 100, 1000, 1392 };
	char from[20] = "";
	struct config now;
	struct stats stats;
	FILETIME time;
	DWORD size;
	double start = seconds();
	int i, good;

	good = echo(other, 1, 100, from);
	CHECK(good == 1);
	CHECK(!strcmp(from, own), "%s", from);
	printf("     the first answer came after %.0f ms\n", (seconds() - start) * 1000);
	for (i = 0; i < ARRAYSIZE(sizes); i++) {
		good = echo(other, 50, sizes[i], NULL);
		CHECK(good == 50, "size %d: %d answers", sizes[i], good);
	}
	/* two fragments */
	CHECK(echo(other, 20, 1900, NULL) == 20);
	start = seconds();
	good = echo(other, 500, 100, NULL);
	printf("     %.0f us for a round trip\n", (seconds() - start) * 2000);
	CHECK(good == 500, "%d answers", good);

	stats = get_stats();
	CHECK(stats.handshakes == 1 && !stats.bad, "%d handshakes, %d bad", stats.handshakes, stats.bad);
	size = sizeof(now);
	CHECK(pWireGuardGetConfiguration(adapter, &now, &size));
	CHECK(now.peer.tx_bytes > 100000 && now.peer.rx_bytes > 100000, "%llu, %llu", now.peer.tx_bytes, now.peer.rx_bytes);
	GetSystemTimeAsFileTime(&time);
	CHECK((LONGLONG)(((ULONGLONG)time.dwHighDateTime << 32 | time.dwLowDateTime) - now.peer.last_handshake) < 600000000ll);
}

/* everything goes there, and as much comes back */
static double stream(const char *address, int size)
{
	SOCKADDR_INET addr;
	static BYTE buffer[1 << 16];
	struct { ULONGLONG total; UINT check; } __attribute__((packed)) reply;
	SOCKET sock;
	DWORD timeout = 60000;
	double start = seconds();
	UINT check = 0, sum = 0;
	int i, pos, len;

	C_ASSERT(sizeof(reply) == 12);
	memset(&addr, 0, sizeof(addr));
	if (strchr(address, ':')) {
		addr.si_family = AF_INET6;
		inet_pton(AF_INET6, address, &addr.Ipv6.sin6_addr);
	} else {
		set_address(&addr, address);
	}
	addr.Ipv4.sin_port = htons(80);
	sock = socket(addr.si_family, SOCK_STREAM, 0);
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (char *)&timeout, sizeof(timeout));
	if (connect(sock, (struct sockaddr *)&addr, addr.si_family == AF_INET6 ? sizeof(addr.Ipv6) : sizeof(addr.Ipv4))) {
		CHECK(0, "error %d", WSAGetLastError());
		closesocket(sock);
		return -1;
	}
	for (i = 0; i < (int)sizeof(buffer); i++)
		sum += buffer[i] = i * 7 + (i >> 8);
	for (pos = 0; pos < size; pos += sizeof(buffer), check += sum)
		if (send(sock, (char *)buffer, sizeof(buffer), 0) != sizeof(buffer))
			break;
	CHECK(pos == size, "%d bytes, error %d", pos, WSAGetLastError());
	shutdown(sock, SD_SEND);
	for (pos = 0; pos < (int)sizeof(reply); pos += len)
		if ((len = recv(sock, (char *)&reply + pos, sizeof(reply) - pos, 0)) <= 0)
			break;
	CHECK(pos == sizeof(reply) && reply.total == size && reply.check == check, "%d bytes, %llu, %x, %x", pos, reply.total,
	      reply.check, check);
	for (pos = 0; pos < size; pos += len) {
		int bad = 0;

		if ((len = recv(sock, (char *)buffer, sizeof(buffer), 0)) <= 0)
			break;
		for (i = 0; i < len; i++)
			bad += buffer[i] != (BYTE)(((pos + i) & 0xffff) * 31);
		CHECK(!bad, "%d of %d wrong at %d", bad, len, pos);
	}
	CHECK(pos == size, "%d bytes, error %d", pos, WSAGetLastError());
	closesocket(sock);
	return size * 2 / 1e6 / (seconds() - start);
}

static void test_streams(void)
{
	printf("     %.1f MB/s\n", stream(other, 1 << 16));
	printf("     %.1f MB/s\n", stream(other, 1 << 23));
	if (other6)
		printf("     %.1f MB/s with IPv6\n", stream(other6, 1 << 20));
}

static DWORD WINAPI answer_thread(void *arg)
{
	SOCKET sock = (SOCKET)arg, conn = accept(sock, NULL, NULL);
	char buffer[100];
	int len = recv(conn, buffer, sizeof(buffer), 0);

	if (len == 17 && !memcmp(buffer, "hello from behind", 17))
		send(conn, "welcome", 7, 0);
	closesocket(conn);
	return len;
}

/* connections from the other side, and handshakes */
static void test_incoming(void)
{
	SOCKADDR_IN addr = { .sin_family = AF_INET, .sin_addr.s_addr = inet_addr(own) };
	SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
	struct stats before = get_stats(), stats;
	int len = sizeof(addr), i;
	const char *reply;
	char text[100];
	HANDLE thread;

	CHECK(!bind(sock, (struct sockaddr *)&addr, sizeof(addr)));
	CHECK(!listen(sock, 1));
	getsockname(sock, (struct sockaddr *)&addr, &len);
	thread = CreateThread(NULL, 0, answer_thread, (void *)sock, 0, NULL);
	sprintf(text, "connect %s %d", own, ntohs(addr.sin_port));
	reply = command(text);
	CHECK(!strcmp(reply, "welcome"), "%s", reply);
	closesocket(sock);
	WaitForSingleObject(thread, 10000);
	CloseHandle(thread);

	command("initiate");
	for (i = 0; i < 50; i++) {
		stats = get_stats();
		if (stats.initiated > before.initiated)
			break;
		Sleep(100);
	}
	CHECK(stats.initiated == before.initiated + 1 && !stats.bad, "%d, %d bad", stats.initiated, stats.bad);
	CHECK(echo(other, 20, 200, NULL) == 20);
}

static void test_down(void)
{
	struct stats before = get_stats(), stats;
	int state = -1;

	CHECK(pWireGuardSetAdapterState(adapter, 0));
	CHECK(pWireGuardGetAdapterState(adapter, &state) && !state, "state %d", state);
	CHECK(echo(other, 1, 100, NULL) < 1);
	CHECK(pWireGuardSetAdapterState(adapter, 1));
	CHECK(get_address(own, 5000) == 24);
	CHECK(echo(other, 20, 100, NULL) == 20);
	stats = get_stats();
	CHECK(stats.handshakes == before.handshakes + 1, "%d, %d handshakes", before.handshakes, stats.handshakes);

	/* another peer: this one gets nothing any more */
	config.flags = REPLACE_PEERS;
	config.peer.public_key[5] ^= 1;
	CHECK(pWireGuardSetConfiguration(adapter, &config, sizeof(config)));
	CHECK(echo(other, 1, 100, NULL) < 1);
	config.peer.public_key[5] ^= 1;
	CHECK(pWireGuardSetConfiguration(adapter, &config, sizeof(config)));
	CHECK(echo(other, 20, 100, NULL) == 20);
}

static void test_open(void)
{
	ADAPTER second = pWireGuardOpenAdapter(NAME);
	NET_LUID value = { 0 };

	CHECK(second != NULL);
	if (second) {
		pWireGuardGetAdapterLUID(second, &value);
		CHECK(value.Value == luid.Value);
		pWireGuardCloseAdapter(second);
	}
	CHECK(echo(other, 5, 100, NULL) == 5);
}

static void test_close(void)
{
	MIB_IF_ROW2 row;

	pWireGuardCloseAdapter(adapter);
	memset(&row, 0, sizeof(row));
	row.InterfaceLuid = luid;
	CHECK(GetIfEntry2(&row) != 0);
	CHECK(pWireGuardDeleteDriver());
	CHECK(!pWireGuardGetRunningDriverVersion());
}

static void read_key(const char *text, BYTE *key)
{
	int i, value;

	for (i = 0; i < 32 && sscanf(text + 2 * i, "%2x", &value) == 1; i++)
		key[i] = value;
}

int main(int argc, char **argv)
{
	WSADATA data;
	char *port;

	if (argc < 8) {
		printf("tests/net/wireguard.py starts this test\n");
		return 77;
	}
	WSAStartup(MAKEWORD(2, 2), &data);
	if (!load_library(argv[1])) {
		printf("no wireguard.dll, error %lu\n", GetLastError());
		return 77;
	}
	read_key(argv[2], private_key);
	read_key(argv[3], public_key);
	read_key(argv[4], preshared_key);
	if ((port = strchr(argv[5], ':')))
		*port++ = 0;
	set_address(&endpoint, argv[5]);
	endpoint.Ipv4.sin_port = htons(atoi(port));
	own = argv[6];
	other = argv[7];
	if (argc > 9) {
		own6 = argv[8];
		other6 = argv[9];
	}
	pWireGuardSetLogger(logger);
	C_ASSERT(sizeof(struct peer) == 136 && offsetof(struct config, peer) == 80 && sizeof(struct allowed_ip) == 24);

	RUN(test_create);
	if (adapter) {
		RUN(test_configure);
		RUN(test_datagrams);
		RUN(test_streams);
		RUN(test_incoming);
		RUN(test_down);
		RUN(test_open);
		RUN(test_close);
	}
	CHECK(!errors, "%ld messages", errors);
	return finish("wireguard");
}
