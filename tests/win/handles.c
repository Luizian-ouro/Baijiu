/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Handles of events, semaphores and mutexes that have no name: with LSW's kernel module, the server
 * doesn't know them before they are used for something that it has to do. */
#define _WIN32_WINNT 0x0a00
#include "wintest.h"
#include <aclapi.h>

#define BAD_HANDLE ((DWORD)0xc0000008)

struct basic_info {
	ULONG attributes, access, handles, pointers;
	ULONG reserved[10];
};

struct handle_entry {
	void *object;
	ULONG_PTR pid, handle;
	ULONG access;
	USHORT trace, type;
	ULONG attributes, reserved;
};

struct handle_list {
	ULONG_PTR count, reserved;
	struct handle_entry list[1];
};

NTSTATUS NTAPI NtCreateEvent(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *, int, BOOLEAN);
static NTSTATUS (NTAPI *pNtCompareObjects)(HANDLE, HANDLE);

static WCHAR exe[MAX_PATH];

static HANDLE create(int type)
{
	switch (type % 3) {
	case 0: return CreateEventW(NULL, FALSE, FALSE, NULL);
	case 1: return CreateSemaphoreW(NULL, 0, 3, NULL);
	default: return CreateMutexW(NULL, FALSE, NULL);
	}
}

static BOOL is_signaled(HANDLE h)
{
	return WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
}

static struct basic_info query(HANDLE h)
{
	struct basic_info info = { 0 };
	NTSTATUS status = NtQueryObject(h, 0, &info, sizeof(info), NULL);

	CHECK(!status, "%lx", status);
	return info;
}

static HANDLE start(const WCHAR *args, DWORD flags, BOOL inherit)
{
	STARTUPINFOW si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	WCHAR cmd[2 * MAX_PATH];

	swprintf(cmd, ARRAYSIZE(cmd), L"\"%ls\" %ls", exe, args);
	if (!CreateProcessW(exe, cmd, NULL, NULL, inherit, flags, NULL, NULL, &si, &pi)) {
		CHECK(0, "CreateProcess");
		return NULL;
	}
	CloseHandle(pi.hThread);
	return pi.hProcess;
}

static DWORD finish_process(HANDLE process)
{
	DWORD code = ~0u;

	CHECK(WaitForSingleObject(process, 60000) == WAIT_OBJECT_0);
	GetExitCodeProcess(process, &code);
	CloseHandle(process);
	return code;
}

static int compare_handles(const void *a, const void *b)
{
	ULONG_PTR x = *(const ULONG_PTR *)a, y = *(const ULONG_PTR *)b;

	return x < y ? -1 : x > y;
}

static void test_close(void)
{
	static HANDLE h[3000], sorted[3000];
	HANDLE again, tagged;
	int i, wrong = 0;

	for (i = 0; i < 3; i++) {
		h[0] = create(i);
		CHECK(h[0] != NULL);
		CHECK(CloseHandle(h[0]));
		SetLastError(0);
		CHECK(!CloseHandle(h[0]) && GetLastError() == ERROR_INVALID_HANDLE);
		CHECK(WaitForSingleObject(h[0], 0) == WAIT_FAILED && GetLastError() == ERROR_INVALID_HANDLE);
		CHECK(!DuplicateHandle(GetCurrentProcess(), h[0], GetCurrentProcess(), &again, 0, FALSE,
				       DUPLICATE_SAME_ACCESS) && GetLastError() == ERROR_INVALID_HANDLE);
	}
	CHECK(!CloseHandle((HANDLE)(ULONG_PTR)0x04000000));
	CHECK(!CloseHandle((HANDLE)(ULONG_PTR)0x07fffffc));

	/* the two lowest bits don't count */
	h[0] = create(0);
	tagged = (HANDLE)((ULONG_PTR)h[0] | 1);
	CHECK(SetEvent(tagged));
	CHECK(is_signaled(h[0]));
	CHECK(CloseHandle(tagged));
	CHECK(!SetEvent(h[0]) && GetLastError() == ERROR_INVALID_HANDLE);

	/* all are different, and remain so when others go */
	for (i = 0; i < ARRAYSIZE(h); i++)
		h[i] = create(i);
	for (i = 1; i < ARRAYSIZE(h); i += 2)
		CHECK(CloseHandle(h[i]));
	for (i = 1; i < ARRAYSIZE(h); i += 2)
		h[i] = create(i);
	memcpy(sorted, h, sizeof(h));
	qsort(sorted, ARRAYSIZE(h), sizeof(h[0]), compare_handles);
	for (i = 1; i < ARRAYSIZE(h); i++)
		wrong += sorted[i] == sorted[i - 1] || !sorted[i];
	CHECK(!wrong, "%d", wrong);
	for (i = 0; i < ARRAYSIZE(h); i += 3)
		SetEvent(h[i]);
	for (i = 0; i < ARRAYSIZE(h); i++)
		wrong += is_signaled(h[i]) != (i % 3 != 1);
	CHECK(!wrong, "%d", wrong);
	for (i = 0; i < ARRAYSIZE(h); i++)
		wrong += !CloseHandle(h[i]);
	CHECK(!wrong, "%d", wrong);
}

/* A debugger gets an exception for each handle that is closed although it isn't valid. */
static void test_debugger(void)
{
	HANDLE process = start(L"close", DEBUG_PROCESS, FALSE);
	DWORD status, code = 0, exceptions = 0;
	DEBUG_EVENT ev;

	do {
		if (!WaitForDebugEvent(&ev, 60000)) {
			CHECK(0, "no event");
			break;
		}
		status = DBG_CONTINUE;
		if (ev.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT) {
			CloseHandle(ev.u.CreateProcessInfo.hFile);
		} else if (ev.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT) {
			CloseHandle(ev.u.LoadDll.hFile);
		} else if (ev.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
			code = ev.u.ExitProcess.dwExitCode;
		} else if (ev.dwDebugEventCode == EXCEPTION_DEBUG_EVENT) {
			if (ev.u.Exception.ExceptionRecord.ExceptionCode == BAD_HANDLE)
				exceptions++;
			else if (ev.u.Exception.ExceptionRecord.ExceptionCode != EXCEPTION_BREAKPOINT &&
				 ev.u.Exception.ExceptionRecord.ExceptionCode != 0x4000001f)
				status = DBG_EXCEPTION_NOT_HANDLED;
		}
		ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, status);
	} while (ev.dwDebugEventCode != EXIT_PROCESS_DEBUG_EVENT);
	CHECK(exceptions == 3, "%lu", exceptions);
	CHECK(code == 7, "%lu", code);
	CloseHandle(process);
}

static int close_child(void)
{
	int i, ret = 7;

	for (i = 0; i < 3; i++) {
		HANDLE h = create(i);

		if (!CloseHandle(h) || CloseHandle(h))
			ret = 1;
	}
	return ret;
}

static void test_flags(void)
{
	DWORD flags;
	int i;

	for (i = 0; i < 3; i++) {
		HANDLE h = create(i);

		CHECK(GetHandleInformation(h, &flags) && !flags);
		CHECK(SetHandleInformation(h, HANDLE_FLAG_PROTECT_FROM_CLOSE, HANDLE_FLAG_PROTECT_FROM_CLOSE));
		CHECK(!CloseHandle(h) && GetLastError() == ERROR_INVALID_HANDLE);
		CHECK(GetHandleInformation(h, &flags) && flags == HANDLE_FLAG_PROTECT_FROM_CLOSE, "%lx", flags);
		CHECK(WaitForSingleObject(h, 0) == (i == 2 ? WAIT_OBJECT_0 : WAIT_TIMEOUT));
		CHECK(SetHandleInformation(h, HANDLE_FLAG_PROTECT_FROM_CLOSE | HANDLE_FLAG_INHERIT,
					   HANDLE_FLAG_INHERIT));
		CHECK(GetHandleInformation(h, &flags) && flags == HANDLE_FLAG_INHERIT, "%lx", flags);
		CHECK(CloseHandle(h));
		CHECK(!GetHandleInformation(h, &flags) && GetLastError() == ERROR_INVALID_HANDLE);
	}
}

static void test_access(void)
{
	static const struct {
		ACCESS_MASK ask, get[3];
	} rights[] = {
		{ EVENT_ALL_ACCESS, { EVENT_ALL_ACCESS, SEMAPHORE_ALL_ACCESS, 0 } },
		{ MUTEX_ALL_ACCESS, { MUTEX_ALL_ACCESS, MUTEX_ALL_ACCESS, MUTEX_ALL_ACCESS } },
		{ SYNCHRONIZE, { SYNCHRONIZE, SYNCHRONIZE, SYNCHRONIZE } },
		{ GENERIC_ALL, { EVENT_ALL_ACCESS, SEMAPHORE_ALL_ACCESS, MUTEX_ALL_ACCESS } },
		{ MAXIMUM_ALLOWED, { EVENT_ALL_ACCESS, SEMAPHORE_ALL_ACCESS, MUTEX_ALL_ACCESS } },
	};
	static const WCHAR *const names[] = { L"Event", L"Semaphore", L"Mutant" };
	struct {
		UNICODE_STRING str;
		WCHAR buffer[200];
	} name;
	struct basic_info info;
	HANDLE h, dup;
	NTSTATUS status;
	int i, type;

	for (i = 0; i < ARRAYSIZE(rights); i++) {
		for (type = 0; type < 3; type++) {
			if (!rights[i].get[type])
				continue;
			h = type == 0 ? CreateEventExW(NULL, NULL, 0, rights[i].ask) :
			    type == 1 ? CreateSemaphoreExW(NULL, 0, 1, NULL, 0, rights[i].ask) :
					CreateMutexExW(NULL, NULL, 0, rights[i].ask);
			CHECK(h != NULL, "%lx", rights[i].ask);
			info = query(h);
			CHECK(info.access == rights[i].get[type], "%lx: %lx", rights[i].ask, info.access);
			CHECK(info.handles == 1, "%lu", info.handles);
			CHECK(!info.attributes, "%lx", info.attributes);
			status = NtQueryObject(h, 1, &name, sizeof(name), NULL);
			CHECK(!status && !name.str.Length, "%lx %u", status, name.str.Length);
			status = NtQueryObject(h, 2, &name, sizeof(name), NULL);
			CHECK(!status && !wcscmp(name.str.Buffer, names[type]), "%lx", status);
			CHECK(CloseHandle(h));
		}
	}

	h = CreateEventExW(NULL, NULL, 0, SYNCHRONIZE);
	CHECK(!SetEvent(h) && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(WaitForSingleObject(h, 0) == WAIT_TIMEOUT);
	CloseHandle(h);
	h = CreateEventExW(NULL, NULL, CREATE_EVENT_INITIAL_SET, EVENT_MODIFY_STATE);
	CHECK(WaitForSingleObject(h, 0) == WAIT_FAILED && GetLastError() == ERROR_ACCESS_DENIED);
	CHECK(SetEvent(h));
	CHECK(DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup, SYNCHRONIZE, FALSE, 0));
	CHECK(is_signaled(dup));
	CHECK(!SetEvent(dup) && GetLastError() == ERROR_ACCESS_DENIED);
	CloseHandle(dup);
	CloseHandle(h);

	/* what isn't correct is refused as ever */
	CHECK(!CreateSemaphoreW(NULL, 2, 1, NULL) && GetLastError() == ERROR_INVALID_PARAMETER);
	CHECK(!CreateSemaphoreW(NULL, 0, 0, NULL) && GetLastError() == ERROR_INVALID_PARAMETER);
	status = NtCreateEvent(&h, EVENT_ALL_ACCESS, NULL, 2, FALSE);
	CHECK(status == (NTSTATUS)0xc000000d, "%lx", status);
	{
		OBJECT_ATTRIBUTES attr = { sizeof(attr) - 1 };

		status = NtCreateEvent(&h, EVENT_ALL_ACCESS, &attr, 0, FALSE);
		CHECK(status == (NTSTATUS)0xc000000d, "%lx", status);
	}
}

static void test_security(void)
{
	char buffer[1000];
	SECURITY_DESCRIPTOR sd, *ret = (SECURITY_DESCRIPTOR *)buffer;
	SECURITY_ATTRIBUTES sa = { sizeof(sa), &sd };
	HANDLE h[2], dup;
	BOOL present, defaulted;
	DWORD len;
	ACL acl, *dacl;
	int i;

	/* nobody may do anything */
	InitializeAcl(&acl, sizeof(acl), ACL_REVISION);
	InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
	SetSecurityDescriptorDacl(&sd, TRUE, &acl, FALSE);
	h[0] = CreateEventW(&sa, FALSE, FALSE, NULL);
	h[1] = CreateEventW(NULL, FALSE, FALSE, NULL);
	CHECK(SetKernelObjectSecurity(h[1], DACL_SECURITY_INFORMATION, &sd));
	for (i = 0; i < 2; i++) {
		dacl = NULL;
		CHECK(GetKernelObjectSecurity(h[i], DACL_SECURITY_INFORMATION, ret, sizeof(buffer), &len));
		CHECK(GetSecurityDescriptorDacl(ret, &present, &dacl, &defaulted) && present && dacl &&
		      !dacl->AceCount, "%d", i);
		CHECK(SetEvent(h[i]) && is_signaled(h[i]));
		CHECK(DuplicateHandle(GetCurrentProcess(), h[i], GetCurrentProcess(), &dup, SYNCHRONIZE, FALSE, 0));
		CloseHandle(h[i]);
		CHECK(!DuplicateHandle(GetCurrentProcess(), dup, GetCurrentProcess(), &h[i], EVENT_MODIFY_STATE,
				       FALSE, 0) && GetLastError() == ERROR_ACCESS_DENIED, "%d", i);
		CloseHandle(dup);
	}
}

static void test_duplicate(void)
{
	HANDLE self = GetCurrentProcess(), h, dup, other;
	DWORD flags;
	int i;

	for (i = 0; i < 3; i++) {
		h = create(i);
		CHECK(DuplicateHandle(self, h, self, &dup, 0, FALSE, DUPLICATE_SAME_ACCESS));
		CHECK(h != dup);
		CHECK(query(h).handles == 2);
		CHECK(query(dup).access == query(h).access);
		other = create(i);
		if (pNtCompareObjects) {
			CHECK(!pNtCompareObjects(h, dup));
			CHECK(pNtCompareObjects(h, other) == (NTSTATUS)0xc00001ac);
		}
		CloseHandle(other);

		/* the last one keeps the object, and its state */
		if (i == 0)
			SetEvent(h);
		else if (i == 1)
			ReleaseSemaphore(h, 1, NULL);
		else
			CHECK(is_signaled(h));
		CHECK(CloseHandle(h));
		CHECK(query(dup).handles == 1);
		CHECK(is_signaled(dup));
		CHECK(WaitForSingleObject(dup, 0) == (i == 2 ? WAIT_OBJECT_0 : WAIT_TIMEOUT));

		/* only one of them is valid then */
		CHECK(DuplicateHandle(self, dup, self, &h, SYNCHRONIZE, FALSE, DUPLICATE_CLOSE_SOURCE));
		CHECK(query(h).access == SYNCHRONIZE);
		CHECK(query(h).handles == 1);
		if (h != dup)
			CHECK(!CloseHandle(dup) && GetLastError() == ERROR_INVALID_HANDLE);
		CHECK(CloseHandle(h));

		/* the same with one that nobody has seen yet */
		h = create(i);
		CHECK(DuplicateHandle(self, h, self, &dup, 0, TRUE, DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS));
		CHECK(GetHandleInformation(dup, &flags) && flags == HANDLE_FLAG_INHERIT);
		if (h != dup)
			CHECK(!CloseHandle(h) && GetLastError() == ERROR_INVALID_HANDLE);
		CHECK(WaitForSingleObject(dup, 0) == (i == 2 ? WAIT_OBJECT_0 : WAIT_TIMEOUT));
		CHECK(CloseHandle(dup));

		/* it is closed even if there is nobody to get it */
		h = create(i);
		DuplicateHandle(self, h, NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
		CHECK(!CloseHandle(h) && GetLastError() == ERROR_INVALID_HANDLE);
	}
}

/* what a child does with handles of its parent: ids and handles are in the command line */
static int remote_child(char **argv)
{
	HANDLE parent = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, strtoul(argv[2], NULL, 16));
	HANDLE event = (HANDLE)(ULONG_PTR)strtoul(argv[3], NULL, 16);
	HANDLE sem = (HANDLE)(ULONG_PTR)strtoul(argv[4], NULL, 16);
	HANDLE mutex = (HANDLE)(ULONG_PTR)strtoul(argv[5], NULL, 16);
	HANDLE self = GetCurrentProcess(), mine, own;

	/* a copy */
	if (!DuplicateHandle(parent, event, self, &mine, 0, FALSE, DUPLICATE_SAME_ACCESS) || !SetEvent(mine))
		return 1;
	/* the parent loses this one */
	if (!DuplicateHandle(parent, sem, self, &mine, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE) ||
	    !ReleaseSemaphore(mine, 2, NULL))
		return 2;
	/* this ends with us, but we own it */
	if (!DuplicateHandle(parent, mutex, self, &mine, 0, FALSE, DUPLICATE_SAME_ACCESS) ||
	    WaitForSingleObject(mine, 1000))
		return 3;
	/* and one of ours that they get, at the end of the shared memory */
	own = CreateMutexW(NULL, TRUE, NULL);
	if (!DuplicateHandle(self, own, parent, &mine, 0, FALSE, DUPLICATE_SAME_ACCESS))
		return 4;
	return (int)(ULONG_PTR)mine;
}

static void test_processes(void)
{
	HANDLE event = create(0), sem = create(1), mutex = create(2), process, theirs, dup;
	WCHAR args[200];
	DWORD code;

	CHECK(DuplicateHandle(GetCurrentProcess(), sem, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS));
	CloseHandle(sem);
	sem = create(1);
	swprintf(args, ARRAYSIZE(args), L"remote %lx %lx %lx %lx", GetCurrentProcessId(),
		 (ULONG)(ULONG_PTR)event, (ULONG)(ULONG_PTR)sem, (ULONG)(ULONG_PTR)mutex);
	process = start(args, 0, FALSE);
	code = finish_process(process);
	CHECK(code > 4, "%lu", code);
	theirs = (HANDLE)(ULONG_PTR)code;
	CHECK(is_signaled(event));
	/* this one is gone, but what they gave us can have its number */
	if (theirs != sem)
		CHECK(!CloseHandle(sem) && GetLastError() == ERROR_INVALID_HANDLE);
	CHECK(!is_signaled(dup));
	CHECK(WaitForSingleObject(mutex, 1000) == WAIT_ABANDONED);
	CHECK(WaitForSingleObject(theirs, 1000) == WAIT_ABANDONED);
	CHECK(ReleaseMutex(theirs));
	CHECK(CloseHandle(theirs));
	CHECK(CloseHandle(event));
	CHECK(CloseHandle(mutex));
	CHECK(CloseHandle(dup));
}

/* Set the first event, which is inherited, and try the second, which isn't; then let a child do the same. */
static int inherit_child(int argc, char **argv)
{
	HANDLE yes = (HANDLE)(ULONG_PTR)strtoul(argv[2], NULL, 16);
	HANDLE no = (HANDLE)(ULONG_PTR)strtoul(argv[3], NULL, 16);
	HANDLE done = (HANDLE)(ULONG_PTR)strtoul(argv[4], NULL, 16), h[500], process;
	int i, ret = 0;

	/* no new handle is like one that we have already */
	for (i = 0; i < ARRAYSIZE(h); i++) {
		h[i] = create(i);
		if (h[i] == yes || h[i] == done || !h[i])
			ret = 1;
	}
	for (i = 0; i < ARRAYSIZE(h); i++)
		if (!CloseHandle(h[i]))
			ret = 2;
	SetEvent(no);		/* this can be anything, but not that of the parent */
	if (argc < 6) {
		WCHAR args[200];

		swprintf(args, ARRAYSIZE(args), L"inherit %hs %hs %hs last", argv[2], argv[3], argv[4]);
		process = start(args, 0, TRUE);
		ret |= finish_process(process) << 2;
		return ret;
	}
	if (!SetEvent(yes) || !ReleaseSemaphore(done, 1, NULL))
		ret |= 1;
	if (!CloseHandle(yes) || CloseHandle(yes))
		ret |= 2;
	return ret;
}

static void test_inherit(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	HANDLE yes, no, sem, process;
	STARTUPINFOEXW si = { { sizeof(si) } };
	PROCESS_INFORMATION pi;
	WCHAR args[200], cmd[2 * MAX_PATH];
	HANDLE list[2], fill[50];
	SIZE_T size;
	DWORD code;
	int i, how;

	for (i = 0; i < ARRAYSIZE(fill); i++)
		fill[i] = create(i);
	for (how = 0; how < 3; how++) {
		no = create(0);
		if (how == 0) {
			yes = CreateEventW(&sa, FALSE, FALSE, NULL);
			sem = CreateSemaphoreW(&sa, 0, 10, NULL);
		} else {
			yes = create(0);
			sem = create(1);
			CHECK(SetHandleInformation(yes, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));
			CHECK(SetHandleInformation(sem, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));
		}
		swprintf(args, ARRAYSIZE(args), L"inherit %lx %lx %lx", (ULONG)(ULONG_PTR)yes,
			 (ULONG)(ULONG_PTR)no, (ULONG)(ULONG_PTR)sem);
		if (how < 2) {
			process = start(args, 0, TRUE);
		} else {
			/* a list of them, which excludes all others */
			list[0] = sem;
			list[1] = yes;
			CHECK(SetHandleInformation(no, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));
			InitializeProcThreadAttributeList(NULL, 1, 0, &size);
			si.lpAttributeList = malloc(size);
			CHECK(InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size));
			CHECK(UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
							list, sizeof(list), NULL, NULL));
			swprintf(cmd, ARRAYSIZE(cmd), L"\"%ls\" %ls", exe, args);
			CHECK(CreateProcessW(exe, cmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT, NULL,
					     NULL, &si.StartupInfo, &pi));
			CloseHandle(pi.hThread);
			process = pi.hProcess;
			free(si.lpAttributeList);
		}
		code = finish_process(process);
		CHECK(code == 0, "%d: %lx", how, code);
		CHECK(is_signaled(yes), "%d", how);
		CHECK(is_signaled(sem) && !is_signaled(sem), "%d", how);
		CHECK(!is_signaled(no), "%d", how);
		CHECK(CloseHandle(yes));
		CHECK(CloseHandle(no));
		CHECK(CloseHandle(sem));
	}
	for (i = 0; i < ARRAYSIZE(fill); i++)
		CHECK(CloseHandle(fill[i]));
}

static DWORD WINAPI set_thread(void *arg)
{
	Sleep(50);
	return SetEvent(arg);
}

static DWORD WINAPI own_thread(void *arg)
{
	return WaitForSingleObject(arg, 1000);
}

static void test_waits(void)
{
	HANDLE event = create(0), sem = create(1), mutex = create(2), thread, all[8], dup;
	LARGE_INTEGER due = { .QuadPart = -1 };
	DWORD ret;
	int i;

	/* all kinds of objects together */
	all[0] = CreateWaitableTimerW(NULL, TRUE, NULL);
	all[1] = event;
	all[2] = CreateEventW(NULL, FALSE, TRUE, L"lsw-handles-event");
	all[3] = sem;
	all[4] = mutex;
	all[5] = CreateThread(NULL, 0, set_thread, event, 0, NULL);
	all[6] = OpenProcess(SYNCHRONIZE, FALSE, GetCurrentProcessId());
	CHECK(SetWaitableTimer(all[0], &due, 0, NULL, NULL, FALSE));
	ReleaseSemaphore(sem, 1, NULL);
	CHECK(WaitForMultipleObjects(6, all, TRUE, 10000) == WAIT_OBJECT_0);
	CHECK(!is_signaled(event) && !is_signaled(sem) && !is_signaled(all[2]));
	CHECK(ReleaseMutex(mutex));
	CHECK(WaitForMultipleObjects(3, all + 1, FALSE, 20) == WAIT_TIMEOUT);
	ReleaseSemaphore(sem, 1, NULL);
	CHECK(WaitForMultipleObjects(4, all + 1, FALSE, 1000) == WAIT_OBJECT_0 + 2);
	CHECK(WaitForMultipleObjects(2, all + 5, TRUE, 20) == WAIT_TIMEOUT);
	for (i = 5; i < 7; i++)
		CloseHandle(all[i]);
	CloseHandle(all[0]);
	CloseHandle(all[2]);

	/* the wait begins with the signal */
	thread = CreateThread(NULL, 0, set_thread, event, 0, NULL);
	CHECK(SignalObjectAndWait(sem, event, 10000, FALSE) == WAIT_OBJECT_0);
	CHECK(is_signaled(sem));
	CHECK(is_signaled(mutex));
	CHECK(SignalObjectAndWait(mutex, sem, 20, TRUE) == WAIT_TIMEOUT);
	CHECK(!ReleaseMutex(mutex) && GetLastError() == ERROR_NOT_OWNER);
	CHECK(SignalObjectAndWait(event, thread, 10000, FALSE) == WAIT_OBJECT_0);
	CHECK(is_signaled(event));
	CloseHandle(thread);

	/* the owner ends */
	thread = CreateThread(NULL, 0, own_thread, mutex, 0, NULL);
	CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
	CloseHandle(thread);
	all[0] = event;
	all[1] = mutex;
	CHECK(WaitForMultipleObjects(2, all, FALSE, 1000) == WAIT_ABANDONED_0 + 1);
	CHECK(ReleaseMutex(mutex));

	/* somebody still waits for what is closed, and its number is used for something else */
	CHECK(DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS));
	thread = CreateThread(NULL, 0, own_thread, event, 0, NULL);
	Sleep(100);
	CHECK(CloseHandle(event));
	for (i = 0; i < 5; i++) {
		all[i] = create(0);
		CHECK(SetEvent(all[i]));
		CHECK(is_signaled(all[i]) && !is_signaled(all[i]));
	}
	SetEvent(dup);
	CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
	GetExitCodeThread(thread, &ret);
	CHECK(ret == WAIT_OBJECT_0, "%lu", ret);
	CloseHandle(thread);
	CloseHandle(dup);
	for (i = 0; i < 5; i++)
		CloseHandle(all[i]);
	CloseHandle(sem);
	CloseHandle(mutex);
}

static void CALLBACK wait_callback(void *arg, BOOLEAN timeout)
{
	SetEvent(arg);
}

/* the event is used by somebody else, on our behalf */
static void test_io(void)
{
	OVERLAPPED ov = { 0 };
	HANDLE pipe, file, event = create(0), done = create(0), wait;
	char buffer[10];
	DWORD len, i;

	pipe = CreateNamedPipeW(L"\\\\.\\pipe\\lsw-handles", PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, 0, 1,
				100, 100, 0, NULL);
	file = CreateFileW(L"\\\\.\\pipe\\lsw-handles", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, 0);
	CHECK(file != INVALID_HANDLE_VALUE);
	for (i = 0; i < 3; i++) {
		memset(&ov, 0, sizeof(ov));
		ov.hEvent = CreateEventW(NULL, TRUE, TRUE, NULL);
		CHECK(!ReadFile(pipe, buffer, sizeof(buffer), NULL, &ov) && GetLastError() == ERROR_IO_PENDING);
		CHECK(!is_signaled(ov.hEvent));
		CHECK(WriteFile(file, "12345", 5, &len, NULL));
		CHECK(WaitForSingleObject(ov.hEvent, 10000) == WAIT_OBJECT_0);
		CHECK(GetOverlappedResult(pipe, &ov, &len, FALSE) && len == 5);
		CHECK(CloseHandle(ov.hEvent));
	}
	CloseHandle(pipe);
	CloseHandle(file);

	CHECK(RegisterWaitForSingleObject(&wait, event, wait_callback, done, INFINITE, WT_EXECUTEONLYONCE));
	CHECK(SetEvent(event));
	CHECK(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0);
	UnregisterWaitEx(wait, INVALID_HANDLE_VALUE);
	CloseHandle(event);
	CloseHandle(done);
}

static struct handle_list *system_handles(void)
{
	struct handle_list *list;
	ULONG size = 0x10000, len;
	NTSTATUS status;

	for (;;) {
		list = malloc(size);
		status = NtQuerySystemInformation(64, list, size, &len);
		if (status != (NTSTATUS)0xc0000004)
			break;
		free(list);
		size *= 2;
	}
	CHECK(!status, "%lx", status);
	return list;
}

static const struct handle_entry *find_handle(const struct handle_list *list, HANDLE h)
{
	ULONG_PTR i;

	for (i = 0; i < list->count; i++)
		if (list->list[i].pid == GetCurrentProcessId() && list->list[i].handle == (ULONG_PTR)h)
			return &list->list[i];
	return NULL;
}

static ULONG type_handles(HANDLE h)
{
	struct {
		UNICODE_STRING name;
		ULONG objects, handles;
		ULONG rest[200];
	} info = { { 0 } };
	NTSTATUS status = NtQueryObject(h, 2, &info, sizeof(info), NULL);

	CHECK(!status, "%lx", status);
	return info.handles;
}

static void test_enumeration(void)
{
	HANDLE h[99], first = create(0), dup;
	const struct handle_entry *entry, *other;
	struct handle_list *list;
	DWORD before, count;
	ULONG events = type_handles(first);
	int i;

	CHECK(GetProcessHandleCount(GetCurrentProcess(), &before));
	for (i = 0; i < ARRAYSIZE(h); i++)
		h[i] = create(i);
	CHECK(GetProcessHandleCount(GetCurrentProcess(), &count) && count == before + ARRAYSIZE(h),
	      "%lu %lu", before, count);
	CHECK(type_handles(first) >= events + 33, "%lu %lu", events, type_handles(first));
	CHECK(DuplicateHandle(GetCurrentProcess(), h[1], GetCurrentProcess(), &dup, SYNCHRONIZE, FALSE, 0));

	list = system_handles();
	for (i = 0; i < ARRAYSIZE(h); i++) {
		entry = find_handle(list, h[i]);
		CHECK(entry != NULL, "%d", i);
		if (entry)
			CHECK(entry->access == (i % 3 < 2 ? EVENT_ALL_ACCESS : MUTEX_ALL_ACCESS), "%lx",
			      entry->access);
	}
	entry = find_handle(list, h[1]);
	other = find_handle(list, dup);
	CHECK(entry && other && entry->object == other->object && entry->type == other->type);
	entry = find_handle(list, h[4]);
	CHECK(entry && other && entry->object != other->object && entry->type == other->type);
	free(list);
	CHECK(GetProcessHandleCount(GetCurrentProcess(), &count) && count == before + ARRAYSIZE(h) + 1,
	      "%lu %lu", before, count);
	CloseHandle(dup);

	/* that hasn't changed anything */
	for (i = 0; i < ARRAYSIZE(h); i++) {
		if (i % 3 == 0)
			CHECK(SetEvent(h[i]));
		CHECK(is_signaled(h[i]) == (i % 3 != 1));
		CHECK(CloseHandle(h[i]));
	}
	CHECK(GetProcessHandleCount(GetCurrentProcess(), &count) && count == before, "%lu %lu", before, count);
	list = system_handles();
	for (i = 0; i < ARRAYSIZE(h); i++)
		CHECK(!find_handle(list, h[i]), "%d", i);
	free(list);
	CloseHandle(first);
}

/* There can be more objects than files, and they don't prevent us from opening one. */
static void test_many(void)
{
	enum { COUNT = 40000 };
	HANDLE *h = malloc(COUNT * sizeof(*h)), file;
	WCHAR path[MAX_PATH];
	int i, bad = 0;

	for (i = 0; i < COUNT; i++)
		bad += !(h[i] = create(0));
	CHECK(!bad, "%d", bad);
	GetSystemDirectoryW(path, MAX_PATH);
	wcscat(path, L"\\ntdll.dll");
	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, 0);
	CHECK(file != INVALID_HANDLE_VALUE);
	CloseHandle(file);
	for (i = 0; i < COUNT; i += 7)
		bad += !SetEvent(h[i]);
	for (i = 0; i < COUNT; i++)
		bad += is_signaled(h[i]) != (i % 7 == 0);
	CHECK(!bad, "%d", bad);
	for (i = COUNT - 1; i >= 0; i--)
		bad += !CloseHandle(h[i]);
	CHECK(!bad, "%d", bad);
	free(h);
}

/* handles of all kinds have different values, and the usual number of them fits into 16 bits */
static void test_values(void)
{
	enum { COUNT = 12000 };		/* of each kind */
	HANDLE *h = malloc(2 * COUNT * sizeof(*h));
	HANDLE named = CreateEventW(NULL, TRUE, FALSE, L"lsw-handles-values");
	int i, bad = 0;

	h[0] = create(0);
	CHECK((ULONG_PTR)h[0] < 0x10000, "%p", h[0]);
	CloseHandle(h[0]);
	for (i = 0; i < COUNT; i++) {
		bad += !(h[i] = create(0));
		bad += !DuplicateHandle(GetCurrentProcess(), named, GetCurrentProcess(), &h[COUNT + i], 0, FALSE,
					DUPLICATE_SAME_ACCESS);
	}
	CHECK(!bad, "%d", bad);
	SetEvent(named);
	for (i = 0; i < COUNT; i++)
		bad += is_signaled(h[i]) || !is_signaled(h[COUNT + i]);
	CHECK(!bad, "%d", bad);
	qsort(h, 2 * COUNT, sizeof(*h), compare_handles);
	for (i = 0; i < 2 * COUNT; i++)
		bad += !h[i] || (ULONG_PTR)h[i] % 4 || (i && h[i] == h[i - 1]);
	CHECK(!bad, "%d", bad);
	for (i = 0; i < 2 * COUNT; i++)
		bad += !CloseHandle(h[i]);
	CHECK(!bad, "%d", bad);
	CloseHandle(named);
	free(h);
}

static DWORD WINAPI hold_mutex(void *arg)
{
	HANDLE *h = arg;

	WaitForSingleObject(h[0], INFINITE);
	SetEvent(h[1]);
	Sleep(INFINITE);
	return 0;
}

static DWORD WINAPI wait_for_mutex(void *arg)
{
	HANDLE *h = arg;

	SetEvent(h[1]);
	return WaitForSingleObject(h[0], 30000);
}

/* the last handle goes while a thread waits for the mutex, and then its owner is killed */
static void test_closed_mutex(void)
{
	HANDLE h[2] = { create(2), create(0) }, owner, waiter;
	DWORD code = ~0u;

	owner = CreateThread(NULL, 0, hold_mutex, h, 0, NULL);
	CHECK(WaitForSingleObject(h[1], 10000) == WAIT_OBJECT_0);
	waiter = CreateThread(NULL, 0, wait_for_mutex, h, 0, NULL);
	CHECK(WaitForSingleObject(h[1], 10000) == WAIT_OBJECT_0);
	CHECK(WaitForSingleObject(waiter, 200) == WAIT_TIMEOUT);
	CHECK(CloseHandle(h[0]));
	CHECK(WaitForSingleObject(waiter, 50) == WAIT_TIMEOUT);
	CHECK(TerminateThread(owner, 0));
	CHECK(WaitForSingleObject(waiter, 20000) == WAIT_OBJECT_0);
	GetExitCodeThread(waiter, &code);
	CHECK(code == WAIT_ABANDONED, "%lu", code);
	CloseHandle(owner);
	CloseHandle(waiter);
	CloseHandle(h[1]);
}

static volatile LONG stop;

static DWORD WINAPI churn_thread(void *arg)
{
	LONG *rounds = arg;
	HANDLE h[4], dup;
	int i;

	while (!stop) {
		for (i = 0; i < ARRAYSIZE(h); i++)
			h[i] = create(i % 2);
		for (i = 0; i < ARRAYSIZE(h); i++) {
			if (i % 2)
				ReleaseSemaphore(h[i], 1, NULL);
			else
				SetEvent(h[i]);
		}
		if (*rounds % 8 == 0) {
			CHECK(DuplicateHandle(GetCurrentProcess(), h[0], GetCurrentProcess(), &dup, 0, FALSE,
					      DUPLICATE_SAME_ACCESS));
			CHECK(is_signaled(dup));
			CHECK(CloseHandle(dup));
			SetEvent(h[0]);
		}
		CHECK(WaitForMultipleObjects(4, h, TRUE, 10000) == WAIT_OBJECT_0);
		for (i = 0; i < ARRAYSIZE(h); i++)
			CHECK(!is_signaled(h[i]) && CloseHandle(h[i]));
		++*rounds;
	}
	return 0;
}

static int all_have_done(const LONG *rounds, int count)
{
	int i;

	for (i = 0; i < 4; i++)
		if (rounds[i] <= count)
			return 0;
	return 1;
}

/* while they are created and closed, somebody looks at all of them */
static void test_races(void)
{
	HANDLE threads[4];
	LONG rounds[4] = { 0 };
	double start = seconds(), now;
	int i, lists = 0;

	for (i = 0; i < 4; i++)
		threads[i] = CreateThread(NULL, 0, churn_thread, &rounds[i], 0, NULL);
	/* kernels with all their checks need longer, above all in an emulator */
	while ((now = seconds() - start) < 3 || (now < 60 && !all_have_done(rounds, 10))) {
		free(system_handles());
		lists++;
	}
	stop = 1;
	CHECK(WaitForMultipleObjects(4, threads, TRUE, 60000) == WAIT_OBJECT_0);
	for (i = 0; i < 4; i++) {
		CHECK(rounds[i] > 10, "%ld", rounds[i]);
		CloseHandle(threads[i]);
	}
	CHECK(lists > 1, "%d", lists);
}

int main(int argc, char **argv)
{
	HANDLE h;

	GetModuleFileNameW(NULL, exe, MAX_PATH);
	pNtCompareObjects = (void *)GetProcAddress(GetModuleHandleA("ntdll"), "NtCompareObjects");
	if (argc > 1 && !strcmp(argv[1], "close"))
		return close_child();
	if (argc > 5 && !strcmp(argv[1], "remote"))
		return remote_child(argv);
	if (argc > 4 && !strcmp(argv[1], "inherit"))
		return inherit_child(argc, argv);

	h = create(0);
	printf("     (first event: %p)\n", h);
	CloseHandle(h);
	RUN(test_close);
	RUN(test_debugger);
	RUN(test_flags);
	RUN(test_access);
	RUN(test_security);
	RUN(test_duplicate);
	RUN(test_processes);
	RUN(test_inherit);
	RUN(test_waits);
	RUN(test_io);
	RUN(test_enumeration);
	RUN(test_many);
	RUN(test_values);
	RUN(test_closed_mutex);
	RUN(test_races);
	return finish("handles");
}
