/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Wintun, the network driver of WireGuard, Tailscale, OpenVPN and others, through its library: that brings
 * the driver, makes a software device for the adapter, and shares memory with the driver, in which the
 * packets are.  This program is what is at the other end of the adapter, and a normal program that uses the
 * network, too.
 *
 * wintun.dll has to be next to this program, or in the current directory, or its path is an argument.
 */
#include "network.h"
#include <tlhelp32.h>

typedef struct test_adapter *ADAPTER;
typedef struct test_session *SESSION;

static ADAPTER (WINAPI *pWintunCreateAdapter)(const WCHAR *name, const WCHAR *type, const GUID *guid);
static ADAPTER (WINAPI *pWintunOpenAdapter)(const WCHAR *name);
static void (WINAPI *pWintunCloseAdapter)(ADAPTER adapter);
static BOOL (WINAPI *pWintunDeleteDriver)(void);
static void (WINAPI *pWintunGetAdapterLUID)(ADAPTER adapter, NET_LUID *luid);
static DWORD (WINAPI *pWintunGetRunningDriverVersion)(void);
static void (WINAPI *pWintunSetLogger)(void (CALLBACK *logger)(int level, DWORD64 time, const WCHAR *message));
static SESSION (WINAPI *pWintunStartSession)(ADAPTER adapter, DWORD capacity);
static void (WINAPI *pWintunEndSession)(SESSION session);
static HANDLE (WINAPI *pWintunGetReadWaitEvent)(SESSION session);
static BYTE *(WINAPI *pWintunReceivePacket)(SESSION session, DWORD *size);
static void (WINAPI *pWintunReleaseReceivePacket)(SESSION session, const BYTE *packet);
static BYTE *(WINAPI *pWintunAllocateSendPacket)(SESSION session, DWORD size);
static void (WINAPI *pWintunSendPacket)(SESSION session, const BYTE *packet);

#define OWN	"10.213.11.2"
#define PEER	"10.213.11.1"
#define NAME	L"LSW test"

static const GUID guid = { 0x4c535700, 0x1234, 0x4321, { 0x80, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07 } };
static ADAPTER adapter;
static SESSION session;
static HANDLE stop_event;
static LONG answers, sink, sink_bytes, errors, expected;

static void CALLBACK logger(int level, DWORD64 time, const WCHAR *message)
{
	if (level && InterlockedDecrement(&expected) < 0)
		InterlockedIncrement(&errors);
	printf("     wintun: %s%ls\n", level == 2 ? "error: " : level ? "warning: " : "", message);
	fflush(stdout);
}

static BOOL load_library(const char *path)
{
	HMODULE module = LoadLibraryA(path);

	if (!module)
		return FALSE;
#define X(name) if (!(p##name = (void *)GetProcAddress(module, #name))) return FALSE
	X(WintunCreateAdapter);
	X(WintunOpenAdapter);
	X(WintunCloseAdapter);
	X(WintunDeleteDriver);
	X(WintunGetAdapterLUID);
	X(WintunGetRunningDriverVersion);
	X(WintunSetLogger);
	X(WintunStartSession);
	X(WintunEndSession);
	X(WintunGetReadWaitEvent);
	X(WintunReceivePacket);
	X(WintunReleaseReceivePacket);
	X(WintunAllocateSendPacket);
	X(WintunSendPacket);
#undef X
	return TRUE;
}

/* the network: every address is there, and sends back what it gets */
static void answer_packet(const BYTE *packet, DWORD size)
{
	UINT sum;
	BYTE *data;

	if (size < 28 || packet[0] != 0x45)
		return;
	if (packet[9] == 17 && !packet[22] && packet[23] == 9) {	/* the discard service */
		InterlockedIncrement(&sink);
		InterlockedExchangeAdd(&sink_bytes, size);
		return;
	}
	if (!(packet[9] == 17 && !packet[22] && packet[23] == 7) && !(packet[9] == 1 && packet[20] == 8))
		return;
	if (!(data = pWintunAllocateSendPacket(session, size)))
		return;
	memcpy(data, packet, size);
	swap_bytes(data + 12, data + 16, 4);
	if (data[9] == 17) {
		swap_bytes(data + 20, data + 22, 2);
	} else {	/* echo request, and the checksum changes by as much */
		sum = data[22] + 8;
		data[20] = 0;
		data[22] = sum;
		if (sum > 0xff && !++data[23])
			data[22]++;
	}
	pWintunSendPacket(session, data);
	InterlockedIncrement(&answers);
}

static DWORD WINAPI network_thread(void *arg)
{
	HANDLE events[2] = { stop_event, pWintunGetReadWaitEvent(session) };
	BYTE *packet;
	DWORD size;

	for (;;) {
		packet = pWintunReceivePacket(session, &size);
		if (packet) {
			answer_packet(packet, size);
			pWintunReleaseReceivePacket(session, packet);
		} else if (GetLastError() == ERROR_NO_MORE_ITEMS) {
			if (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0)
				return 0;
		} else {
			CHECK(GetLastError() == ERROR_HANDLE_EOF);
			return 1;
		}
	}
}

static BOOL add_address(void)
{
	MIB_UNICASTIPADDRESS_ROW row;
	DWORD err;

	InitializeUnicastIpAddressEntry(&row);
	row.InterfaceLuid = luid;
	set_address(&row.Address, OWN);
	row.OnLinkPrefixLength = 24;
	row.DadState = IpDadStatePreferred;
	err = CreateUnicastIpAddressEntry(&row);
	CHECK(!err || err == ERROR_OBJECT_ALREADY_EXISTS, "error %lu", err);
	return !err;
}

static void test_create(void)
{
	double start = seconds();
	MIB_IF_ROW2 row = { 0 };
	WCHAR name[256];
	GUID found;
	DWORD version;

	adapter = pWintunCreateAdapter(NAME, L"LswTest", &guid);
	CHECK(adapter != NULL, "no adapter");
	if (!adapter)
		return;
	printf("     %.1f s until the adapter is there\n", seconds() - start);
	pWintunGetAdapterLUID(adapter, &luid);
	CHECK(luid.Info.IfType == IF_TYPE_PROP_VIRTUAL, "type %d", (int)luid.Info.IfType);
	CHECK(!ConvertInterfaceLuidToGuid(&luid, &found) && IsEqualGUID(&guid, &found), "wrong GUID");
	CHECK(!ConvertInterfaceLuidToAlias(&luid, name, 256) && !wcscmp(name, NAME), "%ls", name);
	version = pWintunGetRunningDriverVersion();
	CHECK(HIWORD(version) == 0 && LOWORD(version) >= 14, "version %#lx", version);
	row.InterfaceLuid = luid;
	CHECK(!GetIfEntry2(&row), "no entry");
	CHECK(!wcsncmp(row.Description, L"LswTest", 7), "%ls", row.Description);
	CHECK(row.MediaType == NdisMediumIP, "medium %d", row.MediaType);
}

static void test_session(DWORD capacity)
{
	SOCKADDR_IN addr = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = inet_addr(PEER) };
	HANDLE thread, icmp = IcmpCreateFile();
	char own[32] = "", reply[256], data[1400] = "";
	double start;
	SOCKET sock;
	int count, i;

	session = pWintunStartSession(adapter, capacity);
	CHECK(session != NULL, "no session");
	if (!session)
		return;
	thread = CreateThread(NULL, 0, network_thread, NULL, 0, NULL);
	add_address();
	CHECK(get_address(OWN, 5000) == 24, "no address");

	answers = 0;
	count = echo(PEER, 1, 100, own);
	CHECK(count == 1, "%d", count);
	CHECK(!strcmp(own, OWN), "%s", own);
	CHECK(answers > 0, "%ld", answers);
	count = IcmpSendEcho(icmp, inet_addr(PEER), "hello", 5, NULL, reply, sizeof(reply), 3000);
	CHECK(count == 1, "%d", count);
	CHECK(count != 1 || ((ICMP_ECHO_REPLY *)reply)->Status == IP_SUCCESS, "wrong status");
	start = seconds();
	count = echo(PEER, 1000, 1372, NULL);
	CHECK(count == 1000, "%d", count);
	printf("     %.0f us for a datagram there and back\n", (seconds() - start) * 1000);

	/* to one direction, with more than fits into the memory */
	sock = socket(AF_INET, SOCK_DGRAM, 0);
	connect(sock, (struct sockaddr *)&addr, sizeof(addr));
	sink = sink_bytes = 0;
	start = seconds();
	for (i = 0; i < 20000; i++) {
		memcpy(data, &i, sizeof(i));
		send(sock, data, 1372, 0);
	}
	while (seconds() < start + 60) {
		count = sink;
		Sleep(100);
		if (sink == count)
			break;
	}
	closesocket(sock);
	CHECK(sink > 2000, "%ld", sink);
	printf("     %ld of %d datagrams arrive, %.0f MB/s\n", sink, i, sink_bytes / (seconds() - start - 0.1) / 1e6);

	SetEvent(stop_event);
	CHECK(!WaitForSingleObject(thread, 5000), "the thread is still there");
	CloseHandle(thread);
	pWintunEndSession(session);
	IcmpCloseHandle(icmp);
}

static void test_sessions(void)
{
	int i;

	test_session(0x400000);
	/* the memory of the last one is free again */
	test_session(0x20000);
	for (i = 0; i < 20; i++) {
		SESSION other;

		session = pWintunStartSession(adapter, 0x100000);
		CHECK(session != NULL, "%d", i);
		if (!session)
			break;
		if (!i) {	/* only one can have the adapter */
			expected = 1;
			other = pWintunStartSession(adapter, 0x20000);
			expected = 0;
			CHECK(!other, "two sessions");
			CHECK(GetLastError() == ERROR_ALREADY_INITIALIZED);
		}
		pWintunEndSession(session);
	}
}

static DWORD run_child(const char *path, const char *arg)
{
	char cmd[2 * MAX_PATH + 40];
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	DWORD code = ~0u;

	cmd[0] = '"';
	GetModuleFileNameA(NULL, cmd + 1, MAX_PATH);
	sprintf(cmd + strlen(cmd), "\" \"%s\" %s", path, arg);
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
		return code;
	WaitForSingleObject(pi.hProcess, 60000);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return code;
}

/* another process can use the adapter, too */
static int open_child(void)
{
	adapter = pWintunOpenAdapter(NAME);
	CHECK(adapter != NULL, "not found");
	if (adapter) {
		pWintunGetAdapterLUID(adapter, &luid);
		CHECK(luid.Info.IfType == IF_TYPE_PROP_VIRTUAL, "type %d", (int)luid.Info.IfType);
		session = pWintunStartSession(adapter, 0x20000);
		CHECK(session != NULL, "no session");
		if (session)
			pWintunEndSession(session);
		pWintunCloseAdapter(adapter);
	}
	return failures;
}

/* what is left when a program crashes */
static int crash_child(void)
{
	adapter = pWintunCreateAdapter(L"LSW crash", L"LswTest", NULL);
	if (!adapter)
		return 1;
	if (!(session = pWintunStartSession(adapter, 0x400000)))
		return 2;
	TerminateProcess(GetCurrentProcess(), 33);
	return 3;
}

static BOOL has_interface(const WCHAR *name)
{
	NET_LUID ret;

	return !ConvertInterfaceAliasToLuid(name, &ret);
}

static const char *library;

static void test_open(void)
{
	DWORD ret = run_child(library, "open");

	CHECK(!ret, "%lu", ret);
	CHECK(has_interface(NAME), "it closed the adapter of this process");
}

static void test_close(void)
{
	double end;

	pWintunCloseAdapter(adapter);
	for (end = seconds() + 5; has_interface(NAME) && seconds() < end;)
		Sleep(50);
	CHECK(!has_interface(NAME), "the adapter is still there");
	expected = 1;
	adapter = pWintunOpenAdapter(NAME);
	expected = 0;
	CHECK(!adapter, "can still be opened");
}

static void test_crash(void)
{
	DWORD ret = run_child(library, "crash");
	double start = seconds();

	CHECK(ret == 33, "%lu", ret);
	while (has_interface(L"LSW crash") && seconds() < start + 60)
		Sleep(50);
	CHECK(!has_interface(L"LSW crash"), "the adapter is still there");
	printf("     %.1f s until the adapter of the program that crashed is gone\n", seconds() - start);
}

static void test_delete(void)
{
	double end = seconds() + 30;

	CHECK(pWintunDeleteDriver(), "failed");
	expected = 1;
	while (pWintunGetRunningDriverVersion() && seconds() < end)	/* it can take a while on a slow machine */
		Sleep(50);
	SetLastError(0);
	CHECK(!pWintunGetRunningDriverVersion() && GetLastError() == ERROR_FILE_NOT_FOUND, "still there");
}

int main(int argc, char **argv)
{
	WSADATA data;

	WSAStartup(0x202, &data);
	library = argc > 1 ? argv[1] : "wintun.dll";
	if (!load_library(library)) {
		printf("no wintun.dll\n");
		return 77;
	}
	pWintunSetLogger(logger);
	if (argc > 2 && !strcmp(argv[2], "open"))
		return open_child();
	if (argc > 2 && !strcmp(argv[2], "crash"))
		return crash_child();
	stop_event = CreateEventA(NULL, FALSE, FALSE, NULL);
	RUN(test_create);
	if (!adapter)
		return finish("wintun");
	RUN(test_sessions);
	RUN(test_open);
	RUN(test_close);
	/* everything is there for the next one */
	RUN(test_create);
	if (adapter) {
		test_session(0x4000000);
		RUN(test_close);
	}
	RUN(test_crash);
	RUN(test_delete);
	CHECK(!errors, "%ld errors and warnings", errors);
	return finish("wintun");
}
