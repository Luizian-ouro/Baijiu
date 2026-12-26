// SPDX-License-Identifier: LGPL-2.1-or-later
/* Functions that programs import and that Wine did not have. */
#pragma GCC diagnostic ignored "-Warray-bounds"	/* mingw's NtCurrentTeb() */
#define _WIN32_WINNT 0x0a00
#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <icm.h>
#include <sddl.h>
#include <usp10.h>
#include <stdio.h>
#include <stdint.h>

static int failures, checks;
#define ok(cond, ...) do { checks++; if (!(cond)) { failures++; \
	printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void *get(const char *dll, const char *name)
{
	void *f = (void *)GetProcAddress(LoadLibraryA(dll), name);

	ok(!!f, "%s has no %s", dll, name);
	return f;
}

/* what a program sees of a C++ exception */
struct thrown {
	void (__cdecl *func)(int);
	int arg;
	DWORD code;
	char type[64], what[256];
	int value;
};
static struct thrown *current;

#ifdef __i386__
typedef const char *(__attribute__((thiscall)) *what_func)(void *);
#else
typedef const char *(*what_func)(void *);
#endif

static LONG CALLBACK handler(EXCEPTION_POINTERS *ptrs)
{
	EXCEPTION_RECORD *rec = ptrs->ExceptionRecord;
	const int *info, *types, *type;
	char *base = NULL;

	if (rec->ExceptionCode != 0xe06d7363 || !current)
		return EXCEPTION_CONTINUE_SEARCH;
	current->code = rec->ExceptionCode;
#ifndef __i386__
	base = (char *)rec->ExceptionInformation[3];
#endif
	info = (const int *)rec->ExceptionInformation[2];	/* ThrowInfo */
	types = (const int *)(base + info[3]);			/* CatchableTypeArray */
	type = (const int *)(base + types[1]);			/* CatchableType */
	lstrcpynA(current->type, base + type[1] + 2 * sizeof(void *), sizeof(current->type));
	lstrcpynA(current->what, (*(what_func **)rec->ExceptionInformation[1])[1]((void *)rec->ExceptionInformation[1]),
		  sizeof(current->what));
	/* the member behind std::exception, which is a pointer to the functions, a string and a flag */
	current->value = *(int *)(rec->ExceptionInformation[1] + 3 * sizeof(void *));
	ExitThread(1);
}

static DWORD WINAPI thrower(void *arg)
{
	current = arg;
	current->func(current->arg);
	return 0;
}

static struct thrown throws(void *func, int arg)
{
	struct thrown t = { func, arg };
	HANDLE thread;

	if (!func)
		return t;
	thread = CreateThread(NULL, 0, thrower, &t, 0, NULL);
	WaitForSingleObject(thread, INFINITE);
	CloseHandle(thread);
	current = NULL;
	return t;
}

static void test_cpp(void)
{
	static const char *const dlls[] = { "msvcp110", "msvcp120", "msvcp140" };
	static const int errors[] = { 16, 22, 3, 12, 1, 36, 11 };
	void *veh = AddVectoredExceptionHandler(1, handler);
	struct thrown t;
	unsigned int i, j;

	for (i = 0; i < ARRAYSIZE(dlls); i++) {
		static const char *const facets[] = { "money_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@",
			"money_put@_WV?$ostreambuf_iterator@_WU?$char_traits@_W@std@@@std@@", "moneypunct@D$00", "moneypunct@_W$0A@" };
		void *func = get(dlls[i], "?_Throw_Cpp_error@std@@YAXH@Z");

		for (j = 0; j < ARRAYSIZE(errors); j++) {
			t = throws(func, j);
			ok(t.code == 0xe06d7363 && !strcmp(t.type, ".?AVsystem_error@std@@") && t.value == errors[j],
			   "%s: error %u: %#lx %s %d", dlls[i], j, t.code, t.type, t.value);
		}
		func = get(dlls[i], "?_Xregex_error@std@@YAXW4error_type@regex_constants@1@@Z");
		t = throws(func, 5);
		ok(!strcmp(t.type, ".?AVregex_error@std@@") && t.value == 5 && strstr(t.what, "error_paren"),
		   "%s: %s %d %s", dlls[i], t.type, t.value, t.what);
		t = throws(func, 77);
		ok(t.value == 77 && !strcmp(t.what, "regex_error"), "%s: %d %s", dlls[i], t.value, t.what);

		for (j = 0; j < ARRAYSIZE(facets); j++) {
			char name[200];
			size_t *id;

			sprintf(name, "?id@?$%s@std@@2V0locale@2@A", facets[j]);
			if ((id = get(dlls[i], name)))
				ok(!*id, "%s: %s is %d", dlls[i], name, (int)*id);
		}
	}
	RemoveVectoredExceptionHandler(veh);
}

static void test_threadpool(void)
{
	BOOL (WINAPI *timer_ex)(PTP_TIMER, FILETIME *, DWORD, DWORD) = get("kernel32", "SetThreadpoolTimerEx");
	BOOL (WINAPI *wait_ex)(PTP_WAIT, HANDLE, FILETIME *, void *) = get("kernel32", "SetThreadpoolWaitEx");
	extern void CALLBACK timer_callback(PTP_CALLBACK_INSTANCE, void *, PTP_TIMER);
	extern void CALLBACK wait_callback(PTP_CALLBACK_INSTANCE, void *, PTP_WAIT, TP_WAIT_RESULT);
	HANDLE done = CreateEventA(NULL, FALSE, FALSE, NULL), event = CreateEventA(NULL, FALSE, FALSE, NULL);
	LARGE_INTEGER hour = { .QuadPart = -36000000000ll }, soon = { .QuadPart = -10000 };
	PTP_TIMER timer = CreateThreadpoolTimer(timer_callback, done, NULL);
	PTP_WAIT wait = CreateThreadpoolWait(wait_callback, done, NULL);

	if (!timer_ex || !wait_ex)
		return;
	ok(!timer_ex(timer, (FILETIME *)&hour, 0, 0), "timer was set");
	ok(timer_ex(timer, (FILETIME *)&soon, 0, 0), "timer was not set");
	ok(!WaitForSingleObject(done, 10000), "timer did not run");
	ok(!timer_ex(timer, NULL, 0, 0), "timer was set after it ran");
	CloseThreadpoolTimer(timer);

	ok(!wait_ex(wait, event, NULL, NULL), "wait was set");
	ok(wait_ex(wait, event, NULL, NULL), "wait was not set");
	SetEvent(event);
	ok(!WaitForSingleObject(done, 10000), "wait did not run");
	ok(!wait_ex(wait, NULL, NULL, NULL), "wait was set after it ran");
	CloseThreadpoolWait(wait);
}
void CALLBACK timer_callback(PTP_CALLBACK_INSTANCE instance, void *event, PTP_TIMER timer) { SetEvent(event); }
void CALLBACK wait_callback(PTP_CALLBACK_INSTANCE instance, void *event, PTP_WAIT wait, TP_WAIT_RESULT r) { SetEvent(event); }

static void test_container(void)
{
	HRESULT (WINAPI *derive)(const WCHAR *, PSID *) = get("userenv", "DeriveAppContainerSidFromAppContainerName");
	PSID sid = NULL;
	char *str = NULL;
	HRESULT hr;

	if (!derive)
		return;
	/* the browser that came with Windows 10 */
	hr = derive(L"Microsoft.MicrosoftEdge_8wekyb3d8bbwe", &sid);
	ok(hr == S_OK, "%#lx", hr);
	if (hr != S_OK)
		return;
	ConvertSidToStringSidA(sid, &str);
	ok(str && !strcmp(str, "S-1-15-2-3624051433-2125758914-1423191267-1740899205-1073925389-3782572162-737981194"),
	   "got %s", str);
	LocalFree(str);
	FreeSid(sid);
	ok(derive(L"", &sid) == E_INVALIDARG, "empty name");
}

static void test_icu(void)
{
	/* aliases of the library that has a version in its name */
	void *(__cdecl *open)(const char *, int *) = get("icuuc", "ucnv_open");
	void (__cdecl *close)(void *) = get("icuuc", "ucnv_close");
	int (__cdecl *to)(void *, WCHAR *, int, const char *, int, int *) = get("icuuc", "ucnv_toUChars");
	void *conv;
	WCHAR buf[8];
	int err = 0, len;

	get("icuin", "ucal_open");
	if (!open || !close || !to)
		return;
	conv = open("Shift_JIS", &err);
	ok(conv && err <= 0, "error %d", err);
	len = to(conv, buf, 8, "\x93\xfa\x96\x7b", 4, &err);
	ok(len == 2 && buf[0] == 0x65e5 && buf[1] == 0x672c, "%d: %04x %04x", len, buf[0], buf[1]);
	close(conv);
}

static void test_misc(void)
{
	HPROFILE (WINAPI *create_icc)(HPROFILE, DWORD) = get("mscms", "WcsCreateIccProfile");
	BOOL (WINAPI *get_dir)(const char *, char *, DWORD *) = get("mscms", "GetColorDirectoryA");
	int (WINAPI *compare)(const VARIANT *, const VARIANT *) = get("propsys", "VariantCompare");
	LONG (WINAPI *get_prio)(HANDLE, int *) = get("gdi32", "D3DKMTGetProcessSchedulingPriorityClass");
	LONG (WINAPI *set_prio)(HANDLE, int) = get("gdi32", "D3DKMTSetProcessSchedulingPriorityClass");
	DWORD (WINAPI *get_table)(ULONG **) = get("iphlpapi", "GetIfStackTable");
	void (WINAPI *free_table)(void *) = get("iphlpapi", "FreeMibTable");
	VARIANT v1 = { .vt = VT_I4, .lVal = 3 }, v2 = { .vt = VT_I4, .lVal = 5 };
	ULONG *table = NULL;
	int prio = 77;

	if (create_icc && get_dir) {
		char path[MAX_PATH];
		DWORD size = sizeof(path);
		HPROFILE (WINAPI *open)(PROFILE *, DWORD, DWORD, DWORD) = get("mscms", "OpenColorProfileA");
		BOOL (WINAPI *close)(HPROFILE) = get("mscms", "CloseColorProfile");
		PROFILE profile = { PROFILE_FILENAME, path };
		HPROFILE handle;

		get_dir(NULL, path, &size);
		strcat(path, "\\srgb color space profile.icm");
		profile.cbDataSize = strlen(path) + 1;
		handle = open(&profile, PROFILE_READ, FILE_SHARE_READ, OPEN_EXISTING);
		if (handle) {
			/* it is one already */
			ok(!create_icc(handle, 0x10000), "converted an ICC profile");
			close(handle);
		}
		ok(!create_icc((HPROFILE)0xdeadbeef, 0), "converted a wrong handle");
	}
	if (compare) {
		ok(compare(&v1, &v2) < 0, "3 and 5: %d", compare(&v1, &v2));
		ok(!compare(&v1, &v1), "3 and 3: %d", compare(&v1, &v1));
		ok(compare(&v2, &v1) > 0, "5 and 3: %d", compare(&v2, &v1));
	}
	if (get_prio && set_prio) {
		ok(!get_prio(GetCurrentProcess(), &prio) && prio == 2, "class %d", prio);
		ok(!set_prio(GetCurrentProcess(), prio), "cannot set the same class");
	}
	if (get_table && free_table) {
		ok(!get_table(&table) && table, "no table");
		free_table(table);
	}
	get("kernel32", "GetAppContainerNamedObjectPath");
	get("user32", "GetPointerFrameTouchInfoHistory");
	get("user32", "GetPointerPenInfoHistory");
	get("uxtheme", "UpdatePanningFeedback");
	get("powrprof", "PowerReadACValueIndex");
	get("qwave", "QOSSetFlow");
	get("ntdll", "NtQueryQuotaInformationFile");
#ifdef _WIN64
	get("oleaut32", "BSTR_UserMarshal64");
#endif
}

/* ends with the exit code of the runtime */
static void test_watson(char *self)
{
	static const char *const dlls[] = { "msvcr100", "msvcr120", "ucrtbase" };
	unsigned int i;

	for (i = 0; i < ARRAYSIZE(dlls); i++) {
		STARTUPINFOA si = { sizeof(si) };
		PROCESS_INFORMATION pi;
		char cmd[MAX_PATH + 40];
		DWORD code = 0;

		sprintf(cmd, "\"%s\" watson %s", self, dlls[i]);
		if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
			ok(0, "CreateProcess %lu", GetLastError());
			continue;
		}
		WaitForSingleObject(pi.hProcess, 60000);
		GetExitCodeProcess(pi.hProcess, &code);
		ok(code == 0xc0000417 || code == 0xc0000409, "%s: exit code %#lx", dlls[i], code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	}
}

/* A process that creates another one can patch LdrLoadDll in it before it runs, and is then
 * called for every library beginning with kernel32.  The launcher of Firefox does that. */
static void test_first_dll(char *self)
{
	static const BYTE wait[2] = { 0xeb, 0xfe };	/* a jump to itself */
	void *load = GetProcAddress(GetModuleHandleA("ntdll"), "LdrLoadDll");
	STARTUPINFOA si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	CONTEXT ctx = { .ContextFlags = CONTEXT_CONTROL };
	BYTE saved[2];
	char cmd[MAX_PATH + 40];
	DWORD code = 0;
	SIZE_T n;
	void *ip = NULL;
	int i;

	sprintf(cmd, "\"%s\" exit", self);
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
		ok(0, "CreateProcess %lu", GetLastError());
		return;
	}
	ok(ReadProcessMemory(pi.hProcess, load, saved, 2, &n), "read: %lu", GetLastError());
	ok(!memcmp(saved, load, 2), "the library is at another address");
	ok(WriteProcessMemory(pi.hProcess, load, wait, 2, &n), "write: %lu", GetLastError());
	ResumeThread(pi.hThread);
	for (i = 0; i < 200 && ip != load && WaitForSingleObject(pi.hProcess, 50); i++) {
		SuspendThread(pi.hThread);
		if (GetThreadContext(pi.hThread, &ctx))
#ifdef __i386__
			ip = (void *)ctx.Eip;
#else
			ip = (void *)ctx.Rip;
#endif
		if (ip == load) {
			char name[MAX_PATH];
			void *base = GetModuleHandleA("kernel32");

			/* nothing is there yet */
			ok(!ReadProcessMemory(pi.hProcess, base, name, 2, &n), "kernel32 is already loaded");
			WriteProcessMemory(pi.hProcess, load, saved, 2, &n);
			FlushInstructionCache(pi.hProcess, load, 2);
		}
		ResumeThread(pi.hThread);
	}
	ok(ip == load, "was not called");
	ok(!WaitForSingleObject(pi.hProcess, 60000), "still runs");
	GetExitCodeProcess(pi.hProcess, &code);
	ok(code == 42, "exit code %#lx", code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
}

/* Cygwin's fork() gives a process a stack of its own, in memory that it reserved without access */
#ifdef __i386__
#define DEALLOCATION_STACK 0xe0c
asm(".globl _run_on_stack\n_run_on_stack:\n\t"
    "pushl %ebp\n\tmovl %esp,%ebp\n\tmovl 8(%ebp),%eax\n\tmovl 12(%ebp),%esp\n\t"
    "call *%eax\n\tmovl %ebp,%esp\n\tpopl %ebp\n\tret");
#else
#define DEALLOCATION_STACK 0x1478
asm(".globl run_on_stack\nrun_on_stack:\n\t"
    "pushq %rbp\n\tmovq %rsp,%rbp\n\tmovq %rdx,%rsp\n\tsubq $0x20,%rsp\n\t"
    "call *%rcx\n\tmovq %rbp,%rsp\n\tpopq %rbp\n\tret");
#endif
extern void __cdecl run_on_stack(void (__cdecl *func)(void), void *top);

static MEMORY_BASIC_INFORMATION stack_used, stack_guard;
static char *stack_limit;

static void __cdecl use_stack(void)
{
	volatile char buffer[0xf000];

	buffer[0] = buffer[sizeof(buffer) - 1] = 1;
	VirtualQuery((void *)&buffer[0], &stack_used, sizeof(stack_used));
	stack_limit = ((NT_TIB *)NtCurrentTeb())->StackLimit;
	VirtualQuery(stack_limit - 1, &stack_guard, sizeof(stack_guard));
}

static void test_stack(void)
{
	NT_TIB *tib = (NT_TIB *)NtCurrentTeb(), old = *tib;
	void **dealloc = (void **)((char *)tib + DEALLOCATION_STACK), *old_dealloc = *dealloc;
	char *mem = VirtualAlloc(NULL, 0x200000, MEM_RESERVE, PAGE_NOACCESS), *top = mem + 0x200000;

	VirtualAlloc(top - 0x4000, 0x4000, MEM_COMMIT, PAGE_READWRITE);
	VirtualAlloc(top - 0x7000, 0x3000, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD);
	*dealloc = mem;
	tib->StackBase = top;
	tib->StackLimit = top - 0x4000;
	run_on_stack(use_stack, top);
	*dealloc = old_dealloc;
	tib->StackBase = old.StackBase;
	tib->StackLimit = old.StackLimit;

	ok(stack_used.State == MEM_COMMIT && stack_used.Protect == PAGE_READWRITE,
	   "used stack state %lx protection %lx", stack_used.State, stack_used.Protect);
	ok(stack_limit > mem && stack_limit < top - 0xf000, "limit is top - %x", (int)(top - stack_limit));
	ok(stack_guard.State == MEM_COMMIT && stack_guard.Protect == (PAGE_READWRITE | PAGE_GUARD),
	   "guard page state %lx protection %lx", stack_guard.State, stack_guard.Protect);
	VirtualFree(mem, 0, MEM_RELEASE);
}

/* Cygwin finds the block that holds the current directory in the code of RtlGetCurrentDirectory_U
 * and puts its own in place, which is how a directory that is in use can be deleted */
struct curdir_block {
	LONG refs;
	HANDLE handle;
	ULONG dismounts;
	struct { USHORT len, max; WCHAR *buf; } path;
	LONG characteristics;
	WCHAR __attribute__((aligned(8))) buffer[MAX_PATH];
};

static void test_curdir(void)
{
	const BYTE *get_dir = (const BYTE *)GetProcAddress(GetModuleHandleA("ntdll"), "RtlGetCurrentDirectory_U");
	const BYTE *enter = (const BYTE *)GetProcAddress(GetModuleHandleA("ntdll"), "RtlEnterCriticalSection");
	const BYTE *call = memchr(get_dir, 0xe8, 64), *code, *lock, *next;
	WCHAR old[MAX_PATH], temp[MAX_PATH], full[MAX_PATH], *file;
	struct curdir_block **ptr, *block, *mine;
	CRITICAL_SECTION *section;
	DWORD len;

	GetCurrentDirectoryW(MAX_PATH, old);
	ok(!!call, "no call in RtlGetCurrentDirectory_U");
	if (!call)
		return;
	code = call + 5 + *(const int *)(call + 1);
#ifdef __i386__
	section = *(CRITICAL_SECTION **)((char *)NtCurrentTeb() + 0x30);	/* PEB */
	section = *(CRITICAL_SECTION **)((char *)section + 0x1c);
	lock = memchr(code, 0x57, 32);
	ok(lock && lock[1] == 0x68 && *(CRITICAL_SECTION **)(lock + 2) == section, "wrong lock");
	next = lock + 6;
	ok(next[0] == 0xe8 && next + 5 + *(const int *)(next + 1) == enter, "lock not entered");
	next += 5;
	ok(next[0] == 0x8b, "pointer not loaded");
	ptr = *(struct curdir_block ***)(next + 2);
#else
	section = *(CRITICAL_SECTION **)((char *)NtCurrentTeb() + 0x60);
	section = *(CRITICAL_SECTION **)((char *)section + 0x38);
	for (lock = code; lock < code + 80 && memcmp(lock, "\x48\x8d\x0d", 3); lock++)
		;
	ok(lock + 7 + *(const int *)(lock + 3) == (const BYTE *)section, "wrong lock");
	next = lock + 7;
	ok(next[0] == 0xe8 && next + 5 + *(const int *)(next + 1) == enter, "lock not entered");
	next += 5;
	ok(!memcmp(next, "\x48\x8b\x1d", 3) && !memcmp(next + 7, "\x48\x85\xdb", 3), "pointer not tested");
	ptr = (struct curdir_block **)(next + 7 + *(const int *)(next + 3));
#endif
	if (failures)
		return;

	GetTempPathW(MAX_PATH, temp);
	ok(SetCurrentDirectoryW(temp), "SetCurrentDirectory failed");
	block = *ptr;
	ok(block->refs == 1 && block->handle, "refs %ld handle %p", block->refs, block->handle);
	ok(block->path.buf == block->buffer && block->path.max == MAX_PATH * sizeof(WCHAR), "wrong path");
	ok(!wcscmp(block->buffer, temp), "path is %ls, not %ls", block->buffer, temp);

	/* one that has no directory behind it */
	mine = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*mine));
	mine->refs = 1;
	mine->path.buf = mine->buffer;
	mine->path.max = sizeof(mine->buffer);
	wcscpy(mine->buffer, L"C:\\somewhere\\else\\");
	mine->path.len = wcslen(mine->buffer) * sizeof(WCHAR);
	EnterCriticalSection(section);
	*ptr = mine;
	LeaveCriticalSection(section);
	CloseHandle(block->handle);
	HeapFree(GetProcessHeap(), 0, block);
	len = GetCurrentDirectoryW(MAX_PATH, full);
	ok(len == wcslen(full) && !wcscmp(full, L"C:\\somewhere\\else"), "current directory %ls", full);

	ok(SetCurrentDirectoryW(old), "SetCurrentDirectory failed");
	ok(*ptr != mine, "block not replaced");
	ok(GetFullPathNameW(L"x", MAX_PATH, full, &file) && !wcsncmp(full, old, wcslen(old)), "full path %ls", full);
}

/* touch input: two fingers, and what the messages and functions say about them */
struct touch_msg {
	UINT msg;
	POINTER_INFO info;
	UINT frame_count;
	POINTER_TOUCH_INFO frame[4];
	DWORD pen_error;
	POINTER_INPUT_TYPE type;
	BOOL ok;
} touches[32];
static int touch_count;
static BOOL (WINAPI *pGetPointerInfo)(UINT32, POINTER_INFO *);
static BOOL (WINAPI *pGetPointerType)(UINT32, POINTER_INPUT_TYPE *);
static BOOL (WINAPI *pGetPointerPenInfo)(UINT32, POINTER_PEN_INFO *);
static BOOL (WINAPI *pGetPointerFrameTouchInfo)(UINT32, UINT32 *, POINTER_TOUCH_INFO *);
static BOOL (WINAPI *pInitializeTouchInjection)(UINT32, DWORD);
static BOOL (WINAPI *pInjectTouchInput)(UINT32, const POINTER_TOUCH_INFO *);

static LRESULT CALLBACK touch_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	if (((msg >= WM_POINTERUPDATE && msg <= WM_POINTERUP) || msg == WM_POINTERENTER || msg == WM_POINTERLEAVE) &&
	    touch_count < 32) {
		UINT id = GET_POINTERID_WPARAM(wparam);
		struct touch_msg *t = &touches[touch_count];
		POINTER_PEN_INFO pen;

		int i;

		/* the system repeats the last state now and then */
		for (i = touch_count - 1; i >= 0 && touches[i].info.pointerId != id; i--)
			;
		if (msg == WM_POINTERUPDATE && i >= 0 && pGetPointerInfo(id, &t->info) &&
		    touches[i].info.ptPixelLocation.x == t->info.ptPixelLocation.x)
			return 0;
		t->msg = msg;
		t->ok = pGetPointerInfo(id, &t->info) && pGetPointerType(id, &t->type);
		t->ok = t->ok && pGetPointerFrameTouchInfo(id, &t->frame_count, NULL);
		if (t->frame_count > 4)
			t->frame_count = 4;
		t->ok = t->ok && pGetPointerFrameTouchInfo(id, &t->frame_count, t->frame);
		SetLastError(0);
		if (!pGetPointerPenInfo(id, &pen))
			t->pen_error = GetLastError();
		touch_count++;
		return 0;
	}
	return DefWindowProcA(hwnd, msg, wparam, lparam);
}

static void pump(DWORD time)
{
	DWORD end = GetTickCount() + time;
	MSG msg;

	while ((int)(end - GetTickCount()) > 0) {
		MsgWaitForMultipleObjects(0, NULL, FALSE, 10, QS_ALLINPUT);
		while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
			DispatchMessageA(&msg);
	}
}

static struct touch_msg *find_touch(UINT msg, int x)
{
	int i;

	for (i = 0; i < touch_count; i++)
		if (touches[i].msg == msg && touches[i].info.ptPixelLocation.x == x)
			return &touches[i];
	ok(0, "no message %#x at %d", msg, x);
	return NULL;
}

static void test_touch(void)
{
	WNDCLASSA cls = {.lpfnWndProc = touch_proc, .hInstance = GetModuleHandleA(NULL), .lpszClassName = "touch"};
	POINTER_TOUCH_INFO in[2] = {0};
	struct touch_msg *t, *down;
	POINTER_INFO info;
	UINT id = 0;
	HWND hwnd;
	BOOL ret;

	pGetPointerInfo = get("user32", "GetPointerInfo");
	pGetPointerType = get("user32", "GetPointerType");
	pGetPointerPenInfo = get("user32", "GetPointerPenInfo");
	pGetPointerFrameTouchInfo = get("user32", "GetPointerFrameTouchInfo");
	pInitializeTouchInjection = get("user32", "InitializeTouchInjection");
	pInjectTouchInput = get("user32", "InjectTouchInput");
	if (!pInjectTouchInput || !pGetPointerFrameTouchInfo)
		return;

	RegisterClassA(&cls);
	hwnd = CreateWindowExA(WS_EX_TOPMOST, "touch", "touch", WS_POPUP | WS_VISIBLE, 100, 100, 300, 300, NULL, NULL, NULL, NULL);
	SetForegroundWindow(hwnd);
	pump(300);
	ok(!pGetPointerInfo(0x4321, &info) && GetLastError() == ERROR_INVALID_PARAMETER, "error %lu", GetLastError());

	ret = pInitializeTouchInjection(2, TOUCH_FEEDBACK_NONE);
	ok(ret, "InitializeTouchInjection error %lu", GetLastError());
	in[0].pointerInfo.pointerType = in[1].pointerInfo.pointerType = PT_TOUCH;
	in[1].pointerInfo.pointerId = 1;
	in[0].pointerInfo.ptPixelLocation.x = 150;
	in[1].pointerInfo.ptPixelLocation.x = 250;
	in[0].pointerInfo.ptPixelLocation.y = in[1].pointerInfo.ptPixelLocation.y = 200;
	in[0].pointerInfo.pointerFlags = in[1].pointerInfo.pointerFlags =
		POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
	ret = pInjectTouchInput(2, in);
	ok(ret, "InjectTouchInput error %lu", GetLastError());
	pump(200);
	in[0].pointerInfo.pointerFlags = in[1].pointerInfo.pointerFlags =
		POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
	in[0].pointerInfo.ptPixelLocation.x = 160;
	ret = pInjectTouchInput(2, in);
	ok(ret, "InjectTouchInput error %lu", GetLastError());
	pump(200);
	in[0].pointerInfo.pointerFlags = in[1].pointerInfo.pointerFlags = POINTER_FLAG_UP;
	ret = pInjectTouchInput(2, in);
	ok(ret, "InjectTouchInput error %lu", GetLastError());
	pump(200);

	if ((down = find_touch(WM_POINTERDOWN, 150))) {
		id = down->info.pointerId;
		ok(down->ok, "functions failed");
		ok(id > 1 && down->type == PT_TOUCH && down->info.pointerType == PT_TOUCH, "id %u type %d", id, (int)down->type);
		ok(down->info.hwndTarget == hwnd, "window %p, not %p", down->info.hwndTarget, hwnd);
		ok(down->info.ptPixelLocation.y == 200, "y %ld", down->info.ptPixelLocation.y);
		ok((down->info.pointerFlags & (POINTER_FLAG_DOWN | POINTER_FLAG_INCONTACT | POINTER_FLAG_FIRSTBUTTON)) ==
		   (POINTER_FLAG_DOWN | POINTER_FLAG_INCONTACT | POINTER_FLAG_FIRSTBUTTON), "flags %#x", down->info.pointerFlags);
		ok(down->info.ButtonChangeType == POINTER_CHANGE_FIRSTBUTTON_DOWN, "change %d", down->info.ButtonChangeType);
		ok(down->pen_error == ERROR_DATATYPE_MISMATCH, "pen error %lu", down->pen_error);
		ok(down->frame_count == 1 && down->frame[0].rcContact.left == 150, "%u in frame", down->frame_count);
	}
	if ((t = find_touch(WM_POINTERENTER, 150)) && down)
		ok(t < down && t->info.frameId == down->info.frameId, "frame %u and %u", t->info.frameId, down->info.frameId);
	if ((t = find_touch(WM_POINTERDOWN, 250))) {
		ok(t->ok && t->info.pointerId != id, "second pointer has id %u", t->info.pointerId);
		ok(t->frame_count == 2, "%u in frame", t->frame_count);
		ok(t->frame[0].pointerInfo.pointerId == id && t->frame[0].pointerInfo.frameId == t->info.frameId &&
		   t->frame[1].pointerInfo.pointerId == t->info.pointerId, "wrong pointers in frame");
	}
	if ((t = find_touch(WM_POINTERUPDATE, 160)))
		ok(t->ok && t->info.pointerId == id && (t->info.pointerFlags & (POINTER_FLAG_UPDATE | POINTER_FLAG_DOWN)) ==
		   POINTER_FLAG_UPDATE, "flags %#x", t->info.pointerFlags);
	if ((t = find_touch(WM_POINTERUP, 160)))
		ok(t->ok && (t->info.pointerFlags & (POINTER_FLAG_UP | POINTER_FLAG_INCONTACT)) == POINTER_FLAG_UP,
		   "flags %#x", t->info.pointerFlags);
	if ((t = find_touch(WM_POINTERLEAVE, 160)))
		ok(t->ok && t->info.pointerId == id, "id %u", t->info.pointerId);
	ok(!pGetPointerInfo(id, &info), "pointer still known");
	DestroyWindow(hwnd);
}

/* the widths that a program wants for its characters, which mintty relies on for bold text */
static void test_uniscribe(void)
{
	static const WCHAR text[] = L"Width of e\x0301 text";
	SCRIPT_STRING_ANALYSIS ssa = NULL;
	int dx[ARRAYSIZE(text) - 1], out[ARRAYSIZE(text) - 1], i, x, total = 0;
	HDC dc = CreateCompatibleDC(NULL);
	const SIZE *size;
	HRESULT hr;

	for (i = 0; i < ARRAYSIZE(dx); i++)
		total += dx[i] = 20 + i % 3;
	total -= dx[10];
	dx[10] = 0;	/* the accent */
	hr = ScriptStringAnalyse(dc, text, ARRAYSIZE(dx), 2 * ARRAYSIZE(dx) + 16, -1, SSA_GLYPHS, 0, NULL, NULL, dx, NULL, NULL, &ssa);
	ok(hr == S_OK, "ScriptStringAnalyse returned %lx", hr);
	if (hr != S_OK)
		return;
	size = ScriptString_pSize(ssa);
	ok(size->cx == total, "width %ld, not %d", size->cx, total);
	hr = ScriptStringGetLogicalWidths(ssa, out);
	ok(hr == S_OK && out[0] == dx[0] && out[4] == dx[4] && out[15] == dx[15], "widths %d %d %d", out[0], out[4], out[15]);
	hr = ScriptStringCPtoX(ssa, 5, FALSE, &x);
	ok(hr == S_OK && x == dx[0] + dx[1] + dx[2] + dx[3] + dx[4], "character 5 at %d", x);
	ScriptStringFree(&ssa);
	DeleteDC(dc);
}

/* what is created without a security descriptor gets one, Cygwin looks for the owner of its terminals */
static void test_owner(void)
{
	HANDLE handles[4];
	unsigned int i;

	handles[0] = CreateEventA(NULL, TRUE, FALSE, "lsw_test_owner");
	handles[1] = CreateNamedPipeA("\\\\.\\pipe\\lsw_test_owner", PIPE_ACCESS_DUPLEX, 0, 1, 0, 0, 0, NULL);
	handles[2] = GetCurrentProcess();
	handles[3] = GetCurrentThread();
	for (i = 0; i < ARRAYSIZE(handles); i++) {
		char buffer[1024];
		SECURITY_DESCRIPTOR *sd = (SECURITY_DESCRIPTOR *)buffer;
		BOOL ret, present = FALSE, defaulted;
		PSID owner = NULL, group = NULL;
		ACL *dacl = NULL;
		DWORD size;

		ret = GetKernelObjectSecurity(handles[i], OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
					      DACL_SECURITY_INFORMATION, sd, sizeof(buffer), &size);
		ok(ret, "%u: error %lu", i, GetLastError());
		if (!ret)
			continue;
		GetSecurityDescriptorOwner(sd, &owner, &defaulted);
		GetSecurityDescriptorGroup(sd, &group, &defaulted);
		GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted);
		ok(owner && IsValidSid(owner), "%u: no owner", i);
		ok(group && IsValidSid(group), "%u: no group", i);
		ok(present && dacl && dacl->AceCount, "%u: no access list", i);
	}
	CloseHandle(handles[0]);
	CloseHandle(handles[1]);
}

/* memory at the top of the address space must not end at 4 GB, Delphi's memory manager would find 0 */
static void test_top_down(void)
{
	SYSTEM_INFO info;
	char *ptr[8];
	int i;

	GetSystemInfo(&info);
	for (i = 0; i < ARRAYSIZE(ptr); i++) {
		ptr[i] = VirtualAlloc(NULL, 0x60000, MEM_COMMIT | MEM_TOP_DOWN, PAGE_READWRITE);
		ok(ptr[i] != NULL, "error %lu", GetLastError());
		ok((ULONG_PTR)ptr[i] < (ULONG_PTR)info.lpMaximumApplicationAddress &&
		   (ULONG_PTR)info.lpMaximumApplicationAddress - (ULONG_PTR)ptr[i] >= 0x5ffff,
		   "%p is beyond %p", ptr[i], info.lpMaximumApplicationAddress);
	}
	for (i = 0; i < ARRAYSIZE(ptr); i++)
		VirtualFree(ptr[i], 0, MEM_RELEASE);
}

int main(int argc, char **argv)
{
	if (argc == 2)
		return 42;
	if (argc == 3) {
		void (__cdecl *watson)(const WCHAR *, const WCHAR *, const WCHAR *, unsigned int, uintptr_t) =
			(void *)GetProcAddress(LoadLibraryA(argv[2]), "_invoke_watson");

		watson(L"expression", L"function", L"file.c", 1, 0);
		return 1;
	}
	test_cpp();
	test_threadpool();
	test_container();
	test_icu();
	test_misc();
	test_watson(argv[0]);
	test_first_dll(argv[0]);
	test_stack();
	test_curdir();
	test_owner();
	test_top_down();
	test_uniscribe();
	test_touch();
	printf("%d-bit: %d checks, %d failures\n", (int)sizeof(void *) * 8, checks, failures);
	return !!failures;
}
