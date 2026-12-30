/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What is true as soon as a handle has been closed, for the same process and for others, no matter how these
 * get to know about it: with LSW's kernel module, CloseHandle doesn't wait for the server if it can help it. */
#define _WIN32_WINNT 0x0a00
#include <winsock2.h>
#include "wintest.h"
#include <winreg.h>

struct basic_info {
	ULONG attributes, access, handles, pointers;
	ULONG reserved[10];
};

/* how one process tells the other that it's its turn */
enum { BY_MEMORY, BY_EVENT, BY_PIPE, BY_SOCKET, NB_WAYS };
static const char *const way_names[] = { "memory", "event", "pipe", "socket" };

enum { OP_QUIT, OP_WAY, OP_EVENT, OP_SECTION, OP_WRITE, OP_READ, OP_TRUNCATE, OP_PREPARE_DELETE, OP_PREPARE_ON_CLOSE,
       OP_GONE, OP_LOCK, OP_RMDIR, OP_KEY };

struct shared {
	volatile LONG turn[2];		/* of the helper, and of the test */
	int op, way;			/* the way is for OP_WAY */
	DWORD error;			/* result */
	WCHAR name[MAX_PATH];
};

struct link {				/* the ends that a process has */
	struct shared *shared;
	int way;
	HANDLE event[2], pipe[2];
	SOCKET sock;
};

static WCHAR exe[MAX_PATH], dir[MAX_PATH];
static struct link helper;

static void wake(struct link *l, int who)
{
	char c = 1;

	switch (l->way) {
	case BY_MEMORY:
		InterlockedIncrement(&l->shared->turn[who]);
		break;
	case BY_EVENT:
		SetEvent(l->event[who]);
		break;
	case BY_PIPE: {
		DWORD n;
		WriteFile(l->pipe[1], &c, 1, &n, NULL);
		break;
	}
	case BY_SOCKET:
		send(l->sock, &c, 1, 0);
		break;
	}
}

static BOOL sleep_until(struct link *l, int who)
{
	DWORD n;
	char c;

	switch (l->way) {
	case BY_MEMORY:
		for (;;) {
			LONG turn = l->shared->turn[who];

			if (turn > 0 && InterlockedCompareExchange(&l->shared->turn[who], turn - 1, turn) == turn)
				return TRUE;
			YieldProcessor();
		}
	case BY_EVENT:
		return WaitForSingleObject(l->event[who], INFINITE) == WAIT_OBJECT_0;
	case BY_PIPE:
		return ReadFile(l->pipe[0], &c, 1, &n, NULL) && n == 1;
	default:
		return recv(l->sock, &c, 1, 0) == 1;
	}
}

/* what the helper does and finds */
static DWORD do_op(struct shared *s)
{
	static HANDLE file;
	FILE_DISPOSITION_INFO info = { TRUE };
	OVERLAPPED ovl = { 0 };
	HANDLE h = NULL;
	HKEY key;
	DWORD ret;

	SetLastError(0);
	switch (s->op) {
	case OP_EVENT:
		h = OpenEventW(SYNCHRONIZE, FALSE, s->name);
		break;
	case OP_SECTION:
		h = OpenFileMappingW(FILE_MAP_READ, FALSE, s->name);
		break;
	case OP_WRITE:
		h = CreateFileW(s->name, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
		break;
	case OP_READ:
		h = CreateFileW(s->name, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
		break;
	case OP_TRUNCATE:
		h = CreateFileW(s->name, GENERIC_WRITE, 0, NULL, TRUNCATE_EXISTING, 0, NULL);
		break;
	case OP_PREPARE_DELETE:
		file = CreateFileW(s->name, DELETE, 7, NULL, OPEN_EXISTING, 0, NULL);
		if (!SetFileInformationByHandle(file, FileDispositionInfo, &info, sizeof(info)))
			return GetLastError();
		return CloseHandle(file) ? 0 : GetLastError();
	case OP_PREPARE_ON_CLOSE:
		file = CreateFileW(s->name, DELETE, 7, NULL, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, NULL);
		return CloseHandle(file) ? 0 : GetLastError();
	case OP_GONE:
		return GetFileAttributesW(s->name) == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
	case OP_LOCK:
		h = CreateFileW(s->name, GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
		if (h == INVALID_HANDLE_VALUE)
			return GetLastError();
		SetLastError(0);
		ret = LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 10, 0, &ovl) ?
			0 : GetLastError();
		CloseHandle(h);
		return ret;
	case OP_RMDIR:
		if (!RemoveDirectoryW(s->name))
			return GetLastError();
		return GetFileAttributesW(s->name) == INVALID_FILE_ATTRIBUTES ? 0 : ERROR_DELETE_PENDING;
	case OP_KEY:
		ret = RegOpenKeyExW(HKEY_CURRENT_USER, s->name, 0, KEY_READ, &key);
		if (!ret)
			RegCloseKey(key);
		return ret;
	}
	ret = GetLastError();
	if (h && h != INVALID_HANDLE_VALUE) {
		CloseHandle(h);
		return 0;
	}
	return ret;
}

static SOCKET connect_to(USHORT port)
{
	struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(port),
				    .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
	BOOL on = TRUE;

	if (connect(s, (struct sockaddr *)&addr, sizeof(addr)))
		return INVALID_SOCKET;
	setsockopt(s, IPPROTO_TCP, 1 /* TCP_NODELAY */, (char *)&on, sizeof(on));
	return s;
}

static HANDLE handle_arg(const char *arg)
{
	return (HANDLE)(ULONG_PTR)strtoul(arg, NULL, 16);
}

static int helper_main(char **argv)
{
	struct link l = { .way = BY_MEMORY };
	WSADATA data;
	int way;

	WSAStartup(0x202, &data);
	l.shared = MapViewOfFile(handle_arg(argv[2]), FILE_MAP_WRITE, 0, 0, 0);
	l.event[0] = handle_arg(argv[3]);
	l.event[1] = handle_arg(argv[4]);
	l.pipe[0] = handle_arg(argv[5]);
	l.pipe[1] = handle_arg(argv[6]);
	l.sock = connect_to(strtoul(argv[7], NULL, 10));
	for (;;) {
		if (!sleep_until(&l, 0))
			return 1;
		if (l.shared->op == OP_QUIT)
			return 0;
		way = l.shared->op == OP_WAY ? l.shared->way : l.way;
		l.shared->error = do_op(l.shared);
		wake(&l, 1);
		l.way = way;
	}
}

static DWORD ask(int op, const WCHAR *name)
{
	struct shared *s = helper.shared;

	s->op = op;
	if (name)
		lstrcpynW(s->name, name, MAX_PATH);
	wake(&helper, 0);
	if (op != OP_QUIT)
		sleep_until(&helper, 1);
	return s->error;
}

/* tell each other by something else from now on */
static void use_way(int way)
{
	helper.shared->way = way;
	ask(OP_WAY, NULL);
	helper.way = way;
}

static HANDLE start_helper(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	STARTUPINFOW si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	WCHAR cmd[2 * MAX_PATH];
	HANDLE map, pipe[4];
	int len = sizeof(addr);
	BOOL on = TRUE;
	SOCKET s;

	map = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(struct shared), NULL);
	helper.shared = MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, 0);
	helper.event[0] = CreateEventW(&sa, FALSE, FALSE, NULL);
	helper.event[1] = CreateEventW(&sa, FALSE, FALSE, NULL);
	CreatePipe(&pipe[0], &pipe[1], &sa, 0);
	CreatePipe(&pipe[2], &pipe[3], &sa, 0);
	helper.pipe[0] = pipe[2];
	helper.pipe[1] = pipe[1];
	s = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(!bind(s, (struct sockaddr *)&addr, sizeof(addr)) && !listen(s, 1));
	getsockname(s, (struct sockaddr *)&addr, &len);
	swprintf(cmd, ARRAYSIZE(cmd), L"\"%ls\" helper %x %x %x %x %x %u", exe, (int)(ULONG_PTR)map,
		 (int)(ULONG_PTR)helper.event[0], (int)(ULONG_PTR)helper.event[1],
		 (int)(ULONG_PTR)pipe[0], (int)(ULONG_PTR)pipe[3], ntohs(addr.sin_port));
	if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		CHECK(0, "CreateProcess");
		return NULL;
	}
	helper.sock = accept(s, NULL, NULL);
	setsockopt(helper.sock, IPPROTO_TCP, 1, (char *)&on, sizeof(on));
	closesocket(s);
	CloseHandle(pi.hThread);
	CloseHandle(map);
	return pi.hProcess;
}

/* ---- threads that make sure that the server and the processors have something to do ---- */

static volatile LONG stop;
static LONG closed;

static BOOL has_name(HANDLE h, const WCHAR *name)
{
	struct { UNICODE_STRING str; WCHAR buf[300]; } info;
	size_t len = wcslen(name);

	if (NtQueryObject(h, 1 /* ObjectNameInformation */, &info, sizeof(info), NULL) || !info.str.Buffer)
		return FALSE;
	return info.str.Length >= len * sizeof(WCHAR) &&
	       !_wcsnicmp(info.str.Buffer + info.str.Length / sizeof(WCHAR) - len, name, len);
}

/* A handle that has been closed is used for something else soon.  Nothing may happen to that. */
static DWORD WINAPI churn_thread(void *arg)
{
	int id = (int)(ULONG_PTR)arg, i;
	WCHAR name[2][64], path[MAX_PATH];
	HANDLE h[4];
	HKEY key;

	swprintf(path, ARRAYSIZE(path), L"%ls\\churn%d", dir, id);
	CloseHandle(CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL));
	for (i = 0; !stop; i++) {
		swprintf(name[0], 64, L"closing-%lu-%d-%d", GetCurrentProcessId(), id, i);
		swprintf(name[1], 64, L"closing-%lu-%d-%d-s", GetCurrentProcessId(), id, i);
		h[0] = CreateEventW(NULL, TRUE, FALSE, name[0]);
		h[1] = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		h[2] = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, name[1]);
		CHECK(!RegOpenKeyExW(HKEY_CURRENT_USER, L"Software", 0, KEY_READ, &key));
		CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &h[3]));
		CHECK(has_name(h[0], name[0]), "%p %ls", h[0], name[0]);
		CHECK(CloseHandle(h[0]), "%p", h[0]);
		CHECK(has_name(h[2], name[1]), "%p %ls", h[2], name[1]);
		CHECK(GetFileType(h[1]) == FILE_TYPE_DISK, "%p", h[1]);
		CHECK(CloseHandle(h[2]), "%p", h[2]);
		CHECK(CloseHandle(h[3]), "%p", h[3]);
		CHECK(has_name((HANDLE)key, L"\\Software"), "%p", (void *)key);
		CHECK(CloseHandle(h[1]), "%p", h[1]);
		CHECK(!RegCloseKey(key), "%p", (void *)key);
		InterlockedExchangeAdd(&closed, 5);
	}
	DeleteFileW(path);
	return 0;
}

/* ---- the tests ----------------------------------------------------------------------- */

static void make_file(const WCHAR *path)
{
	HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	DWORD n;

	CHECK(h != INVALID_HANDLE_VALUE, "%ls", path);
	CHECK(WriteFile(h, "0123456789abcdef", 16, &n, NULL) && n == 16);
	CHECK(CloseHandle(h));
}

static int rounds = 100;

/* Close a handle, tell the other process, and see what it finds. */
static void check_others(void)
{
	WCHAR name[64], path[MAX_PATH], image[MAX_PATH], subdir[MAX_PATH];
	WIN32_FIND_DATAW find;
	HANDLE h, h2, h3;
	OVERLAPPED ovl = { 0 };
	const char *way = way_names[helper.way];
	DWORD err;
	HKEY key;
	void *p;
	int i;

	swprintf(path, ARRAYSIZE(path), L"%ls\\file", dir);
	swprintf(image, ARRAYSIZE(image), L"%ls\\image.exe", dir);
	swprintf(subdir, ARRAYSIZE(subdir), L"%ls\\subdir", dir);
	make_file(path);
	CHECK(CopyFileW(exe, image, FALSE));
	SetFileAttributesW(image, FILE_ATTRIBUTE_NORMAL);

	for (i = 0; i < rounds; i++) {
		/* a name goes away with the last handle */
		swprintf(name, ARRAYSIZE(name), L"closing-%lu-%d", GetCurrentProcessId(), i);
		h = CreateEventW(NULL, FALSE, FALSE, name);
		if (i % 4 == 0) {
			err = ask(OP_EVENT, name);
			CHECK(!err, "%s %lu", way, err);
		}
		CloseHandle(h);
		err = ask(OP_EVENT, name);
		CHECK(err == ERROR_FILE_NOT_FOUND, "%s %lu", way, err);

		h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 100, name);
		DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &h2, 0, FALSE, DUPLICATE_SAME_ACCESS);
		CloseHandle(h);
		if (i % 4 == 0) {
			err = ask(OP_SECTION, name);
			CHECK(!err, "%s %lu", way, err);
		}
		CloseHandle(h2);
		err = ask(OP_SECTION, name);
		CHECK(err == ERROR_FILE_NOT_FOUND, "%s %lu", way, err);

		/* a file isn't in use any more, not by sections either */
		h = CreateFileW(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(h != INVALID_HANDLE_VALUE, "%s", way);
		if (i % 4 == 0) {
			err = ask(OP_WRITE, path);
			CHECK(err == ERROR_SHARING_VIOLATION, "%s %lu", way, err);
		}
		CloseHandle(h);
		err = ask(i % 2 ? OP_WRITE : OP_READ, path);
		CHECK(!err, "%s %lu", way, err);

		h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(h != INVALID_HANDLE_VALUE, "%s", way);
		h2 = CreateFileMappingW(h, NULL, PAGE_READONLY, 0, 0, NULL);
		CHECK(h2 != NULL, "%s", way);
		p = MapViewOfFile(h2, FILE_MAP_READ, 0, 0, 0);
		CHECK(p && *(char *)p == '0', "%s", way);
		UnmapViewOfFile(p);
		CloseHandle(h);
		CloseHandle(h2);
		err = ask(OP_TRUNCATE, path);
		CHECK(!err, "%s %lu", way, err);
		make_file(path);

		if (i % 4 == 0) {
			h = CreateFileW(image, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
			h2 = CreateFileMappingW(h, NULL, PAGE_READONLY | SEC_IMAGE, 0, 0, NULL);
			CHECK(h2 != NULL, "%s", way);
			CloseHandle(h);
			err = ask(OP_WRITE, image);
			CHECK(err == ERROR_SHARING_VIOLATION, "%s %lu", way, err);
			CloseHandle(h2);
			err = ask(OP_WRITE, image);
			CHECK(!err, "%s %lu", way, err);
		}

		/* locks */
		h = CreateFileW(path, GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
		DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &h2, 0, FALSE, DUPLICATE_SAME_ACCESS);
		CHECK(LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ovl), "%s", way);
		CloseHandle(h);
		if (i % 4 == 0) {
			err = ask(OP_LOCK, path);
			CHECK(err == ERROR_LOCK_VIOLATION, "%s %lu", way, err);
		}
		CloseHandle(h2);
		err = ask(OP_LOCK, path);
		CHECK(!err, "%s %lu", way, err);

		/* the last handle takes the file with it */
		h = CreateFileW(path, GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
		h2 = CreateFileW(path, GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
		DuplicateHandle(GetCurrentProcess(), h2, GetCurrentProcess(), &h3, 0, FALSE, DUPLICATE_SAME_ACCESS);
		CloseHandle(h);
		err = ask(i % 2 ? OP_PREPARE_DELETE : OP_PREPARE_ON_CLOSE, path);
		CHECK(!err, "%s %lu", way, err);
		CHECK(CloseHandle(h2));
		CHECK(CloseHandle(h3));
		if (i % 4 < 2) {
			err = ask(OP_GONE, path);
		} else {
			SetLastError(0);
			GetFileAttributesW(path);
			err = GetLastError();
		}
		CHECK(err == ERROR_FILE_NOT_FOUND, "%s %lu", way, err);
		make_file(path);

		CreateDirectoryW(subdir, NULL);
		swprintf(name, ARRAYSIZE(name), L"%ls\\*", subdir);
		h = FindFirstFileW(name, &find);
		CHECK(h != INVALID_HANDLE_VALUE, "%s", way);
		CHECK(FindClose(h));
		err = ask(OP_RMDIR, subdir);
		CHECK(!err, "%s %lu", way, err);

		RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\LSW-closing", 0, NULL, REG_OPTION_VOLATILE,
				KEY_ALL_ACCESS, NULL, &key, NULL);
		CHECK(!RegDeleteKeyW(key, L""));
		CHECK(!RegCloseKey(key));
		err = ask(OP_KEY, L"Software\\LSW-closing");
		CHECK(err == ERROR_FILE_NOT_FOUND, "%s %lu", way, err);
	}
	DeleteFileW(path);
	DeleteFileW(image);
}

static void test_others(void)
{
	int way;

	for (way = 0; way < NB_WAYS; way++) {
		use_way(way);
		check_others();
	}
}

static void test_others_busy(void)
{
	HANDLE threads[3];
	int i, way;

	stop = closed = 0;
	for (i = 0; i < 3; i++)
		threads[i] = CreateThread(NULL, 0, churn_thread, (void *)(ULONG_PTR)i, 0, NULL);
	for (way = 0; way < NB_WAYS; way++) {
		use_way(way);
		check_others();
	}
	stop = 1;
	WaitForMultipleObjects(3, threads, TRUE, INFINITE);
	for (i = 0; i < 3; i++)
		CloseHandle(threads[i]);
	printf("     (%ld handles closed meanwhile)\n", closed);
}

/* what the process itself sees */
static void test_self(void)
{
	const NTSTATUS invalid = 0xc0000008, not_closable = 0xc0000235;
	struct basic_info info;
	WCHAR path[MAX_PATH];
	HANDLE h, h2, event;
	NTSTATUS status;
	HKEY key;
	int i;

	swprintf(path, ARRAYSIZE(path), L"%ls\\self", dir);
	make_file(path);
	event = CreateEventW(NULL, TRUE, FALSE, NULL);
	for (i = 0; i < rounds; i++) {
		/* only once */
		h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(GetFileSize(h, NULL) == 16);
		CHECK(!(status = NtClose(h)), "%lx", status);
		CHECK((status = NtClose(h)) == invalid, "%lx", status);
		SetLastError(0);
		CHECK(GetFileSize(h, NULL) == INVALID_FILE_SIZE && GetLastError() == ERROR_INVALID_HANDLE);

		/* protected ones not at all */
		CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &h));
		CHECK(SetHandleInformation(h, HANDLE_FLAG_PROTECT_FROM_CLOSE, HANDLE_FLAG_PROTECT_FROM_CLOSE));
		CHECK((status = NtClose(h)) == not_closable, "%lx", status);
		CHECK(SetHandleInformation(h, HANDLE_FLAG_PROTECT_FROM_CLOSE, 0));
		CHECK(!(status = NtClose(h)), "%lx", status);
		CHECK((status = NtClose(h)) == invalid, "%lx", status);

		/* the count is right */
		h = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, GetCurrentProcessId());
		CHECK(DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &h2, 0, FALSE,
				      DUPLICATE_SAME_ACCESS));
		CHECK(!NtQueryObject(h, 0, &info, sizeof(info), NULL));
		status = info.handles;
		CloseHandle(h2);
		CHECK(!NtQueryObject(h, 0, &info, sizeof(info), NULL));
		CHECK(info.handles == status - 1, "%lu %lu", info.handles, status);
		CHECK(DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &h2, 0, FALSE,
				      DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE));
		if (h2 != h)
			CHECK((status = NtClose(h)) == invalid, "%lx", status);
		CHECK(!(status = NtClose(h2)), "%lx", status);

		/* who waits for changes of a key is told */
		CHECK(!RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\LSW-closing", 0, NULL, REG_OPTION_VOLATILE,
				       KEY_ALL_ACCESS, NULL, &key, NULL));
		CHECK(!RegNotifyChangeKeyValue(key, FALSE, REG_NOTIFY_CHANGE_NAME, event, TRUE));
		CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
		CHECK(!RegCloseKey(key));
		CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
		RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\LSW-closing");
	}
	CloseHandle(event);
	DeleteFileW(path);
}

/* The hive goes away with the last handle, and only then others can use the file. */
static void test_hive(void)
{
	WCHAR path[MAX_PATH];
	HKEY key, sub;
	DWORD err;
	int i;

	swprintf(path, ARRAYSIZE(path), L"%ls\\hive.dat", dir);
	use_way(BY_EVENT);
	for (i = 0; i < 10; i++) {
		err = RegLoadAppKeyW(path, &key, KEY_ALL_ACCESS, REG_PROCESS_APPKEY, 0);
		CHECK(!err, "%lu", err);
		if (err)
			break;
		CHECK(!RegCreateKeyExW(key, L"sub", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sub, NULL));
		CHECK(!RegCloseKey(key));
		err = ask(OP_READ, path);
		CHECK(err == ERROR_SHARING_VIOLATION, "%lu", err);
		CHECK(!RegCloseKey(sub));
		err = ask(OP_READ, path);
		CHECK(!err, "%lu", err);
	}
	DeleteFileW(path);
}

struct lock_args {
	HANDLE file;
	double when;
};

static DWORD WINAPI lock_thread(void *arg)
{
	struct lock_args *l = arg;
	OVERLAPPED ovl = { 0 };

	CHECK(LockFileEx(l->file, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ovl));
	l->when = seconds();
	return 0;
}

/* A thread that waits for a lock gets it when a handle is closed. */
static void test_lock_wait(void)
{
	WCHAR path[MAX_PATH];
	struct lock_args args;
	OVERLAPPED ovl = { 0 };
	HANDLE h, h2, thread;
	double now;
	int i;

	swprintf(path, ARRAYSIZE(path), L"%ls\\lock", dir);
	make_file(path);
	for (i = 0; i < 10; i++) {
		h = CreateFileW(path, GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
		DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &h2, 0, FALSE, DUPLICATE_SAME_ACCESS);
		args.file = CreateFileW(path, GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
		CHECK(LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ovl));
		thread = CreateThread(NULL, 0, lock_thread, &args, 0, NULL);
		CHECK(WaitForSingleObject(thread, 50) == WAIT_TIMEOUT);
		CloseHandle(i % 2 ? h : h2);
		CHECK(WaitForSingleObject(thread, 50) == WAIT_TIMEOUT);
		now = seconds();
		CloseHandle(i % 2 ? h2 : h);
		CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
		CHECK(args.when - now < 5, "%f", args.when - now);
		CloseHandle(thread);
		CloseHandle(args.file);
	}
	DeleteFileW(path);
}

int main(int argc, char **argv)
{
	WSADATA data;
	HANDLE process;

	GetModuleFileNameW(NULL, exe, ARRAYSIZE(exe));
	if (argc > 7 && !strcmp(argv[1], "helper"))
		return helper_main(argv);
	if (argc > 1)
		rounds = atoi(argv[1]);

	WSAStartup(0x202, &data);
	GetTempPathW(ARRAYSIZE(dir), dir);
	swprintf(dir + wcslen(dir), 40, L"closing%lu", GetCurrentProcessId());
	CreateDirectoryW(dir, NULL);
	process = start_helper();
	if (process) {
		RUN(test_self);
		RUN(test_others);
		RUN(test_others_busy);
		RUN(test_hive);
		RUN(test_lock_wait);
		ask(OP_QUIT, NULL);
		CHECK(WaitForSingleObject(process, 30000) == WAIT_OBJECT_0);
		CloseHandle(process);
	}
	CHECK(RemoveDirectoryW(dir));
	return finish("closing");
}
