/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Serial ports that a driver makes: com0com's pairs, whose ports are connected like with a null modem cable.
 * Install it with a pair of ports of the class "Ports" first:
 *     set CNC_INSTALL_COMX_COMX_PORTS=YES
 *     Setup_com0com_v3.0.0.0_W7_x64_signed.exe /S
 *
 * exit code 77: there is no such pair
 */
#include <initguid.h>
#include <winsock2.h>
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <stdlib.h>
#include "wintest.h"

DEFINE_GUID(PORTS_INTERFACE, 0x86e0d1e0, 0x8089, 0x11d0, 0x9c, 0xe4, 0x08, 0x00, 0x3e, 0x30, 0x1f, 0x73);
DEFINE_GUID(PORTS_CLASS, 0x4d36e978, 0xe325, 0x11ce, 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18);

static WCHAR names[2][32];	/* COM2 */
static HANDLE ports[2];

static HANDLE open_port(int i)
{
	WCHAR path[64];

	swprintf(path, 64, L"\\\\.\\%ls", names[i]);
	return CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
}

/* both ports of the pair have the same number in their device's name, \Device\com0com11 and \Device\com0com21 */
static BOOL find_ports(void)
{
	WCHAR name[128], port[64];
	DWORD i, len, size, type;
	HKEY key;

	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &key))
		return FALSE;
	for (i = 0;; i++) {
		len = 128;
		size = sizeof(port);
		if (RegEnumValueW(key, i, name, &len, NULL, &type, (BYTE *)port, &size))
			break;
		if (wcsncmp(name, L"\\Device\\com0com", 15) || wcsncmp(port, L"COM", 3))
			continue;
		wcscpy(names[name[15] == '2'], port);
	}
	RegCloseKey(key);
	return names[0][0] && names[1][0];
}

static BOOL finish_io(HANDLE port, BOOL ret, OVERLAPPED *ovl, DWORD *count, DWORD timeout)
{
	if (!ret && GetLastError() != ERROR_IO_PENDING)
		return FALSE;
	if (WaitForSingleObject(ovl->hEvent, timeout)) {
		CancelIoEx(port, ovl);
		GetOverlappedResult(port, ovl, count, TRUE);
		SetLastError(ERROR_TIMEOUT);
		return FALSE;
	}
	return GetOverlappedResult(port, ovl, count, FALSE);
}

static DWORD write_port(int i, const void *data, DWORD size)
{
	OVERLAPPED ovl = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
	DWORD count = 0;

	if (!finish_io(ports[i], WriteFile(ports[i], data, size, NULL, &ovl), &ovl, &count, 10000))
		printf("    write failed, error %lu\n", GetLastError());
	CloseHandle(ovl.hEvent);
	return count;
}

static DWORD read_port(int i, void *data, DWORD size)
{
	OVERLAPPED ovl = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
	DWORD count = 0;

	if (!finish_io(ports[i], ReadFile(ports[i], data, size, NULL, &ovl), &ovl, &count, 10000))
		printf("    read failed, error %lu\n", GetLastError());
	CloseHandle(ovl.hEvent);
	return count;
}

static void set_timeouts(int i, DWORD interval, DWORD total)
{
	COMMTIMEOUTS timeouts = { .ReadIntervalTimeout = interval, .ReadTotalTimeoutConstant = total,
				  .WriteTotalTimeoutConstant = 5000 };

	CHECK(SetCommTimeouts(ports[i], &timeouts), "SetCommTimeouts");
}

static void test_names(void)
{
	WCHAR target[256], expect[64], name[256];
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	SP_DEVINFO_DATA device = { sizeof(device) };
	char buffer[1024];
	SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail = (void *)buffer;
	int i, n, found = 0, listed = 0;
	HDEVINFO set;
	HANDLE port;
	HKEY key;
	DWORD size;

	for (i = 0; i < 2; i++) {
		CHECK(QueryDosDeviceW(names[i], target, 256), "%ls", names[i]);
		CHECK(!wcsncmp(target, L"\\Device\\com0com", 15), "%ls is %ls", names[i], target);
	}

	/* what programs show in their lists of ports */
	set = SetupDiGetClassDevsW(&PORTS_CLASS, NULL, NULL, DIGCF_PRESENT);
	for (i = 0; SetupDiEnumDeviceInfo(set, i, &device); i++) {
		key = SetupDiOpenDevRegKey(set, &device, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
		if (key == INVALID_HANDLE_VALUE)
			continue;
		size = sizeof(target);
		target[0] = 0;
		RegQueryValueExW(key, L"PortName", NULL, NULL, (BYTE *)target, &size);
		RegCloseKey(key);
		for (n = 0; n < 2; n++) {
			if (wcscmp(target, names[n]))
				continue;
			found++;
			swprintf(expect, 64, L"com0com - serial port emulator");
			name[0] = 0;
			CHECK(SetupDiGetDeviceRegistryPropertyW(set, &device, SPDRP_FRIENDLYNAME, NULL, (BYTE *)name,
								sizeof(name), NULL), "%ls", names[n]);
			CHECK(!wcsncmp(name, expect, wcslen(expect)), "friendly name %ls", name);
			swprintf(expect, 64, L"(%ls)", names[n]);
			CHECK(wcsstr(name, expect) != NULL, "friendly name %ls", name);
			name[0] = 0;
			CHECK(SetupDiGetDeviceRegistryPropertyW(set, &device, SPDRP_PHYSICAL_DEVICE_OBJECT_NAME, NULL,
								(BYTE *)name, sizeof(name), &size), "%ls", names[n]);
			CHECK(!wcsncmp(name, L"\\Device\\com0com", 15), "device object %ls", name);
			CHECK(size == (wcslen(name) + 1) * sizeof(WCHAR), "%lu bytes for %ls", size, name);
		}
	}
	SetupDiDestroyDeviceInfoList(set);
	CHECK(found == 2, "%d ports", found);

	set = SetupDiGetClassDevsW(&PORTS_INTERFACE, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	for (i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &PORTS_INTERFACE, i, &iface); i++) {
		detail->cbSize = sizeof(*detail);
		if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, sizeof(buffer), NULL, &device))
			continue;
		if (!wcsstr(detail->DevicePath, L"com0com"))
			continue;
		listed++;
		port = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(port != INVALID_HANDLE_VALUE, "%ls", detail->DevicePath);
		if (port != INVALID_HANDLE_VALUE)
			CloseHandle(port);
	}
	SetupDiDestroyDeviceInfoList(set);
	CHECK(listed >= 2, "%d interfaces", listed);
}

static void test_open(void)
{
	HANDLE port;
	int i;

	for (i = 0; i < 2; i++) {
		ports[i] = open_port(i);
		CHECK(ports[i] != INVALID_HANDLE_VALUE, "%ls", names[i]);
		CHECK(GetFileType(ports[i]) == FILE_TYPE_CHAR, "type %lu", GetFileType(ports[i]));
	}
	/* there can only be one */
	port = open_port(0);
	CHECK(port == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED, "opened %ls twice", names[0]);
	if (port != INVALID_HANDLE_VALUE)
		CloseHandle(port);
}

static void test_settings(void)
{
	COMMTIMEOUTS timeouts = { 1, 2, 3, 4, 5 }, timeouts2;
	DCB dcb = { sizeof(dcb) }, dcb2 = { sizeof(dcb2) };
	COMMPROP prop = { 0 };
	int i;

	for (i = 0; i < 2; i++) {
		CHECK(GetCommState(ports[i], &dcb), "GetCommState");
		CHECK(BuildCommDCBW(L"baud=115200 parity=E data=7 stop=2", &dcb), "BuildCommDCBW");
		dcb.fOutxCtsFlow = FALSE;
		dcb.fRtsControl = RTS_CONTROL_ENABLE;
		dcb.fDtrControl = DTR_CONTROL_ENABLE;
		dcb.XonChar = 17;
		dcb.XoffChar = 19;
		dcb.EvtChar = '!';
		CHECK(SetCommState(ports[i], &dcb), "SetCommState");
		CHECK(GetCommState(ports[i], &dcb2), "GetCommState");
		CHECK(dcb2.BaudRate == 115200 && dcb2.ByteSize == 7 && dcb2.Parity == EVENPARITY &&
		      dcb2.StopBits == TWOSTOPBITS, "%lu %u %u %u", dcb2.BaudRate, dcb2.ByteSize, dcb2.Parity,
		      dcb2.StopBits);
		CHECK(dcb2.XonChar == 17 && dcb2.XoffChar == 19 && dcb2.EvtChar == '!', "special characters");
		dcb.BaudRate = 9600;
		dcb.ByteSize = 8;
		dcb.Parity = NOPARITY;
		dcb.StopBits = ONESTOPBIT;
		CHECK(SetCommState(ports[i], &dcb), "SetCommState");
		CHECK(SetCommTimeouts(ports[i], &timeouts), "SetCommTimeouts");
		CHECK(GetCommTimeouts(ports[i], &timeouts2), "GetCommTimeouts");
		CHECK(!memcmp(&timeouts, &timeouts2, sizeof(timeouts)), "other timeouts");
		CHECK(GetCommProperties(ports[i], &prop), "GetCommProperties");
		CHECK(prop.dwServiceMask == SP_SERIALCOMM && (prop.dwSettableParams & SP_BAUD), "service %lx, parameters %lx",
		      prop.dwServiceMask, prop.dwSettableParams);
		CHECK(SetupComm(ports[i], 16384, 16384), "SetupComm");
	}
}

static void test_data(void)
{
	static BYTE data[16384], buffer[16384];
	DWORD count, errors, i, n;
	COMSTAT stat;
	double start;

	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 7 + i / 256;
	for (i = 0; i < 2; i++) {
		set_timeouts(i, 0, 2000);
		CHECK(write_port(!i, "hello", 5) == 5, "write");
		memset(buffer, 0, 10);
		CHECK(read_port(i, buffer, 5) == 5 && !memcmp(buffer, "hello", 5), "read %.5s", buffer);
	}

	/* what waits in the port */
	CHECK(write_port(0, data, 300) == 300, "write");
	CHECK(ClearCommError(ports[1], &errors, &stat), "ClearCommError");
	CHECK(stat.cbInQue == 300 && !errors, "%lu bytes, errors %lx", stat.cbInQue, errors);
	CHECK(read_port(1, buffer, 100) == 100 && !memcmp(buffer, data, 100), "read");
	CHECK(PurgeComm(ports[1], PURGE_RXCLEAR), "PurgeComm");
	CHECK(ClearCommError(ports[1], &errors, &stat) && !stat.cbInQue, "%lu bytes", stat.cbInQue);

	/* a read ends when its time is up, or at once */
	set_timeouts(1, 0, 200);
	start = seconds();
	CHECK(!read_port(1, buffer, 10), "read something");
	CHECK(seconds() - start > 0.15 && seconds() - start < 2, "%.3f s", seconds() - start);
	set_timeouts(1, MAXDWORD, 0);
	start = seconds();
	CHECK(!read_port(1, buffer, 10), "read something");
	CHECK(seconds() - start < 0.15, "%.3f s", seconds() - start);
	CHECK(write_port(0, data, 20) == 20, "write");
	CHECK(read_port(1, buffer, 100) == 20 && !memcmp(buffer, data, 20), "read");

	/* or when no more comes */
	set_timeouts(1, 100, 0);
	CHECK(write_port(0, data, 3) == 3, "write");
	start = seconds();
	CHECK(read_port(1, buffer, 100) == 3, "read");
	CHECK(seconds() - start > 0.05 && seconds() - start < 2, "%.3f s", seconds() - start);

	set_timeouts(1, 0, 2000);
	start = seconds();
	for (i = 0; i < 64; i++) {
		count = write_port(0, data, 4096);
		CHECK(count == 4096, "wrote %lu", count);
		for (n = 0; n < 4096; n += count) {
			count = read_port(1, buffer + n, 4096 - n);
			if (!count)
				break;
		}
		CHECK(n == 4096 && !memcmp(buffer, data, 4096), "read %lu", n);
	}
	printf("    %.1f MB/s in blocks of 4 KB\n", 64 * 4096 / 1e6 / (seconds() - start));
	start = seconds();
	for (i = 0; i < 1000; i++) {
		write_port(0, "a", 1);
		read_port(1, buffer, 1);
		write_port(1, "b", 1);
		read_port(0, buffer + 1, 1);
	}
	CHECK(buffer[0] == 'a' && buffer[1] == 'b', "%c %c", buffer[0], buffer[1]);
	printf("    %.0f us for a byte there and back\n", (seconds() - start) * 1e3);
}

static void test_lines(void)
{
	DWORD status;

	CHECK(EscapeCommFunction(ports[0], SETRTS) && EscapeCommFunction(ports[0], SETDTR), "EscapeCommFunction");
	CHECK(GetCommModemStatus(ports[1], &status), "GetCommModemStatus");
	CHECK((status & (MS_CTS_ON | MS_DSR_ON)) == (MS_CTS_ON | MS_DSR_ON), "%lx", status);
	CHECK(EscapeCommFunction(ports[0], CLRRTS), "EscapeCommFunction");
	CHECK(GetCommModemStatus(ports[1], &status), "GetCommModemStatus");
	CHECK((status & (MS_CTS_ON | MS_DSR_ON)) == MS_DSR_ON, "%lx", status);
	CHECK(EscapeCommFunction(ports[0], CLRDTR), "EscapeCommFunction");
	CHECK(GetCommModemStatus(ports[1], &status), "GetCommModemStatus");
	CHECK(!(status & (MS_CTS_ON | MS_DSR_ON)), "%lx", status);
}

static DWORD wait_for_event(DWORD mask, int action)
{
	OVERLAPPED ovl = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
	DWORD events = 0, count;
	BOOL ret;

	CHECK(SetCommMask(ports[1], mask), "SetCommMask");
	ret = WaitCommEvent(ports[1], &events, &ovl);
	CHECK(!ret && GetLastError() == ERROR_IO_PENDING, "action %d, returned %d, events %lx", action, ret, events);
	CHECK(WaitForSingleObject(ovl.hEvent, 50) == WAIT_TIMEOUT, "action %d", action);
	switch (action) {
	case 0: write_port(0, "x", 1); break;
	case 1: write_port(0, "!", 1); break;
	case 2: EscapeCommFunction(ports[0], SETRTS); break;
	case 3: EscapeCommFunction(ports[0], SETDTR); break;
	case 4: SetCommBreak(ports[0]); ClearCommBreak(ports[0]); break;
	case 5: SetCommMask(ports[1], 0); break;
	}
	CHECK(finish_io(ports[1], TRUE, &ovl, &count, 5000), "action %d", action);
	CloseHandle(ovl.hEvent);
	return events;
}

static void test_events(void)
{
	OVERLAPPED ovl = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
	DWORD events, errors, mask, count;
	char c;

	events = wait_for_event(EV_RXCHAR, 0);
	CHECK(events == EV_RXCHAR, "%lx", events);
	events = wait_for_event(EV_RXFLAG, 1);
	CHECK(events == EV_RXFLAG, "%lx", events);
	events = wait_for_event(EV_CTS | EV_DSR, 2);
	CHECK(events == EV_CTS, "%lx", events);
	events = wait_for_event(EV_CTS | EV_DSR, 3);
	CHECK(events == EV_DSR, "%lx", events);
	events = wait_for_event(EV_BREAK, 4);
	CHECK(events == EV_BREAK, "%lx", events);
	CHECK(ClearCommError(ports[1], &errors, NULL) && (errors & CE_BREAK), "%lx", errors);
	/* another mask ends the wait without an event */
	events = wait_for_event(EV_RXCHAR, 5);
	CHECK(!events, "%lx", events);
	CHECK(GetCommMask(ports[1], &mask) && !mask, "%lx", mask);
	PurgeComm(ports[1], PURGE_RXCLEAR);

	/* so does PurgeComm with reads */
	set_timeouts(1, 0, 0);
	CHECK(!ReadFile(ports[1], &c, 1, NULL, &ovl) && GetLastError() == ERROR_IO_PENDING, "ReadFile");
	CHECK(PurgeComm(ports[1], PURGE_RXABORT), "PurgeComm");
	CHECK(!WaitForSingleObject(ovl.hEvent, 5000), "still reading");
	CHECK(!GetOverlappedResult(ports[1], &ovl, &count, FALSE) && GetLastError() == ERROR_OPERATION_ABORTED, "read");
	CHECK(!ReadFile(ports[1], &c, 1, NULL, &ovl) && GetLastError() == ERROR_IO_PENDING, "ReadFile");
	CHECK(CancelIo(ports[1]), "CancelIo");
	CHECK(!GetOverlappedResult(ports[1], &ovl, &count, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED, "read");
	CloseHandle(ovl.hEvent);
}

/* the port database, which gives new devices their names */
typedef LONG (WINAPI *open_func)(HANDLE *);
typedef LONG (WINAPI *close_func)(HANDLE);
typedef LONG (WINAPI *usage_func)(HANDLE, BYTE *, DWORD, ULONG, DWORD *);
typedef LONG (WINAPI *next_func)(HANDLE, DWORD *);
typedef LONG (WINAPI *claim_func)(HANDLE, DWORD, BOOL, BOOL *);
typedef LONG (WINAPI *release_func)(HANDLE, DWORD);

#define F(type, name) type p##name = (type)(void *)GetProcAddress(dll, "ComDB" #name)

static void test_database(void)
{
	HMODULE dll = LoadLibraryW(L"msports.dll");
	F(open_func, Open);
	F(close_func, Close);
	F(usage_func, GetCurrentPortUsage);
	F(next_func, ClaimNextFreePort);
	F(claim_func, ClaimPort);
	F(release_func, ReleasePort);
	F(release_func, ResizeDatabase);
	DWORD count = 0, number = 0, i, n;
	BYTE bytes[4096], bits[32];
	HANDLE db = NULL;
	LONG ret;

	CHECK(pOpen && pClose && pGetCurrentPortUsage && pClaimNextFreePort && pClaimPort && pReleasePort &&
	      pResizeDatabase, "msports.dll");
	CHECK(!pOpen(&db), "open");
	CHECK(!pGetCurrentPortUsage(db, NULL, 0, 0, &count), "size");
	CHECK(count >= 256 && !(count % 8), "%lu ports", count);
	memset(bytes, 0xcc, sizeof(bytes));
	CHECK(!pGetCurrentPortUsage(db, bytes, 256, 1, NULL), "bytes");
	CHECK(bytes[256] == 0xcc, "too much");
	CHECK(!pGetCurrentPortUsage(db, bits, sizeof(bits), 0, &count) && count == 256, "%lu", count);
	for (i = 0, n = 0; i < 256; i++)
		if (bytes[i] != (bits[i / 8] >> (i % 8) & 1)) n++;
	CHECK(!n, "%lu differences", n);
	for (i = 0; i < 2; i++) {
		n = wcstoul(names[i] + 3, NULL, 10);
		CHECK(bytes[n - 1] == 1, "%ls isn't in use", names[i]);
		ret = pClaimPort(db, n, FALSE, NULL);
		CHECK(ret == ERROR_SHARING_VIOLATION, "%ls: %ld", names[i], ret);
	}
	for (n = 0; n < 256 && bytes[n]; n++) {}
	CHECK(!pClaimNextFreePort(db, &number) && number == n + 1, "%lu, %lu expected", number, n + 1);
	CHECK(pClaimPort(db, number, FALSE, NULL) == ERROR_SHARING_VIOLATION, "claimed it twice");
	CHECK(!pReleasePort(db, number), "release");
	CHECK(!pClaimPort(db, number, FALSE, NULL) && !pReleasePort(db, number), "claim");
	CHECK(pClaimPort(db, 0, FALSE, NULL) == ERROR_INVALID_PARAMETER, "port 0");
	CHECK(pClaimPort(db, 4097, FALSE, NULL) == ERROR_INVALID_PARAMETER, "port 4097");
	CHECK(pResizeDatabase(db, 1000) == ERROR_INVALID_PARAMETER, "1000 ports");
	CHECK(pResizeDatabase(db, 8192) == ERROR_BAD_LENGTH, "8192 ports");
	CHECK(pGetCurrentPortUsage(db, NULL, 0, 0, NULL) == ERROR_INVALID_PARAMETER, "nothing");
	CHECK(!pClose(db), "close");
	CHECK(pClose(INVALID_HANDLE_VALUE) == ERROR_INVALID_PARAMETER, "close");
}

int main(void)
{
	int i;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (!find_ports()) {
		printf("no ports of com0com\n");
		return 77;
	}
	printf("%ls and %ls\n", names[0], names[1]);
	RUN(test_names);
	RUN(test_open);
	if (ports[0] == INVALID_HANDLE_VALUE || ports[1] == INVALID_HANDLE_VALUE)
		return finish("serial");
	RUN(test_settings);
	RUN(test_data);
	RUN(test_lines);
	RUN(test_events);
	RUN(test_database);
	for (i = 0; i < 2; i++)
		CHECK(CloseHandle(ports[i]), "close");
	return finish("serial");
}
