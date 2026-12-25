// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * A program of the Windows 7 era: built for subsystem version 6.1, without a
 * manifest, and using a cross-section of the API of that time.
 */
#define _WIN32_WINNT 0x0601
#define COBJMACROS
#include <winsock2.h>
#include "wintest.h"
#include <winsock2.h>
#include <shlobj.h>
#include <process.h>

static void test_version(void)
{
	OSVERSIONINFOEXW info = { sizeof(info) };
	DWORDLONG mask = VerSetConditionMask(VerSetConditionMask(0, VER_MAJORVERSION, VER_GREATER_EQUAL),
					     VER_MINORVERSION, VER_GREATER_EQUAL);
	OSVERSIONINFOEXW want = { sizeof(want), 6, 1 };

	CHECK(GetVersionExW((OSVERSIONINFOW *)&info));
	printf("     Windows %lu.%lu.%lu\n", info.dwMajorVersion, info.dwMinorVersion, info.dwBuildNumber);
	CHECK(VerifyVersionInfoW(&want, VER_MAJORVERSION | VER_MINORVERSION, mask));
}

static LONG tls_destructors;
static void WINAPI fls_free(void *p)
{
	InterlockedIncrement(&tls_destructors);
}

static unsigned __stdcall crt_thread(void *arg)
{
	FlsSetValue(*(DWORD *)arg, arg);
	return 7;
}

static void test_threads(void)
{
	SRWLOCK lock = SRWLOCK_INIT;
	CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
	DWORD fls = FlsAlloc(fls_free), code = 0;
	HANDLE t = (HANDLE)_beginthreadex(NULL, 0, crt_thread, &fls, 0, NULL);

	CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
	GetExitCodeThread(t, &code);
	CHECK(code == 7);
	CHECK(tls_destructors == 1);
	CloseHandle(t);
	AcquireSRWLockExclusive(&lock);
	CHECK(!TryAcquireSRWLockShared(&lock));
	CHECK(!SleepConditionVariableSRW(&cv, &lock, 10, 0) && GetLastError() == ERROR_TIMEOUT);
	ReleaseSRWLockExclusive(&lock);
}

static void test_files(void)
{
	WCHAR dir[MAX_PATH], path[MAX_PATH], docs[MAX_PATH];
	const char *text = "mapped";
	HANDLE f, map;
	char *view;
	DWORD n;

	GetTempPathW(MAX_PATH, dir);
	GetTempFileNameW(dir, L"w7", 0, path);
	f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	CHECK(f != INVALID_HANDLE_VALUE);
	CHECK(WriteFile(f, text, 7, &n, NULL) && n == 7);
	map = CreateFileMappingW(f, NULL, PAGE_READWRITE, 0, 0, NULL);
	view = MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, 0);
	CHECK(view && !strcmp(view, text));
	UnmapViewOfFile(view);
	CloseHandle(map);
	CloseHandle(f);
	CHECK(DeleteFileW(path));
	CHECK(SHGetFolderPathW(NULL, CSIDL_PERSONAL, NULL, 0, docs) == S_OK);
}

static void test_registry(void)
{
	WCHAR value[32];
	DWORD size = sizeof(value), type;
	HKEY key;

	CHECK(!RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\LswTest", 0, NULL, 0, KEY_ALL_ACCESS,
			       NULL, &key, NULL));
	CHECK(!RegSetValueExW(key, L"v", 0, REG_SZ, (const BYTE *)L"abc", 8));
	CHECK(!RegQueryValueExW(key, L"v", NULL, &type, (BYTE *)value, &size));
	CHECK(type == REG_SZ && !wcscmp(value, L"abc"));
	RegCloseKey(key);
	CHECK(!RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\LswTest"));
}

static void test_faults(void)
{
	CHECK(IsBadReadPtr((void *)(ULONG_PTR)0x10, 4));	/* catches an access violation */
	CHECK(!IsBadReadPtr(&failures, 4));
}

static void test_com(void)
{
	IShellLinkW *link = NULL;
	HRESULT hr = CoInitialize(NULL);

	CHECK(SUCCEEDED(hr));
	hr = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&link);
	CHECK(hr == S_OK, "%#lx", hr);
	if (link) {
		WCHAR path[MAX_PATH] = L"";

		CHECK(IShellLinkW_SetPath(link, L"C:\\windows\\notepad.exe") == S_OK);
		CHECK(IShellLinkW_GetPath(link, path, MAX_PATH, NULL, 0) == S_OK && path[0]);
		IShellLinkW_Release(link);
	}
	CoUninitialize();
}

static DWORD WINAPI echo_thread(void *arg)
{
	SOCKET s = accept((SOCKET)arg, NULL, NULL);
	char buf[16];
	int n = recv(s, buf, sizeof(buf), 0);

	send(s, buf, n, 0);
	closesocket(s);
	return 0;
}

static void test_sockets(void)
{
	struct sockaddr_in addr = { .sin_family = AF_INET };
	int len = sizeof(addr);
	char buf[16];
	WSADATA data;
	SOCKET l, c;
	HANDLE t;

	CHECK(!WSAStartup(MAKEWORD(2, 2), &data));
	l = socket(AF_INET, SOCK_STREAM, 0);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	CHECK(!bind(l, (struct sockaddr *)&addr, sizeof(addr)));
	CHECK(!getsockname(l, (struct sockaddr *)&addr, &len));
	CHECK(!listen(l, 1));
	t = CreateThread(NULL, 0, echo_thread, (void *)l, 0, NULL);
	c = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(!connect(c, (struct sockaddr *)&addr, sizeof(addr)));
	CHECK(send(c, "echo", 4, 0) == 4);
	CHECK(recv(c, buf, sizeof(buf), 0) == 4 && !memcmp(buf, "echo", 4));
	closesocket(c);
	WaitForSingleObject(t, 5000);
	CloseHandle(t);
	closesocket(l);
	WSACleanup();
}

int main(void)
{
	RUN(test_version);
	RUN(test_threads);
	RUN(test_files);
	RUN(test_registry);
	RUN(test_faults);
	RUN(test_com);
	RUN(test_sockets);
	return finish("win7");
}
