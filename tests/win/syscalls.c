// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Raw system calls from Windows code, the way copy protection and some
 * runtimes make them: read the call number from the stub in ntdll and execute a
 * "syscall" instruction of our own.
 */
#include "wintest.h"

#ifdef _WIN64
typedef NTSTATUS (NTAPI *nt_close_t)(HANDLE);
typedef NTSTATUS (NTAPI *nt_event_t)(HANDLE, LONG *);
typedef NTSTATUS (NTAPI *nt_create_event_t)(HANDLE *, ACCESS_MASK, void *, int, BOOLEAN);
typedef NTSTATUS (NTAPI *nt_alloc_t)(HANDLE, void **, ULONG_PTR, SIZE_T *, ULONG, ULONG);

static BYTE *code;
static size_t used;

static int syscall_number(const char *name)
{
	const BYTE *p = (const BYTE *)GetProcAddress(GetModuleHandleW(L"ntdll"), name);

	/* mov r10,rcx; mov eax,imm32 */
	if (!p || memcmp(p, "\x4c\x8b\xd1\xb8", 4))
		return -1;
	return *(const int *)(p + 4);
}

static void *stub(const char *name)
{
	static const BYTE tmpl[] = { 0x4c, 0x8b, 0xd1, 0xb8, 0, 0, 0, 0, 0x0f, 0x05, 0xc3 };
	int nr = syscall_number(name);
	BYTE *p = code + used;

	CHECK(nr >= 0, "%s", name);
	memcpy(p, tmpl, sizeof(tmpl));
	memcpy(p + 4, &nr, 4);
	used += 32;
	return p;
}

static nt_close_t raw_close;
static nt_event_t raw_set;

static void test_calls(void)
{
	nt_create_event_t raw_create = stub("NtCreateEvent");
	nt_alloc_t raw_alloc = stub("NtAllocateVirtualMemory");
	HANDLE e = NULL;
	SIZE_T size = 0x3000;
	void *mem = NULL;
	LONG prev = 5;

	CHECK(raw_create(&e, EVENT_ALL_ACCESS, NULL, 1, FALSE) == 0);
	CHECK(e != NULL);
	CHECK(raw_set(e, &prev) == 0 && prev == 0, "prev %ld", prev);
	CHECK(WaitForSingleObject(e, 0) == WAIT_OBJECT_0);
	CHECK(raw_close(e) == 0);
	CHECK((ULONG)raw_close(e) == 0xc0000008, "%#lx", (ULONG)raw_close(e));
	/* six arguments, two of them on the stack */
	CHECK(raw_alloc(GetCurrentProcess(), &mem, 0, &size, MEM_COMMIT | MEM_RESERVE,
			PAGE_READWRITE) == 0);
	CHECK(mem && size == 0x3000);
	if (mem) {
		memset(mem, 1, size);
		VirtualFree(mem, 0, MEM_RELEASE);
	}
}

extern ULONG64 regs_after(void *fn, ULONG64 arg, ULONG64 *out);
/* Nonvolatile registers survive; rcx holds the address after the syscall. */
asm(".text\n"
    ".globl regs_after\n"
    "regs_after:\n"
    "	pushq %rbx; pushq %rbp; pushq %rsi; pushq %rdi\n"
    "	pushq %r12; pushq %r13; pushq %r14; pushq %r15\n"
    "	subq $0x38,%rsp\n"
    "	movq %r8,0x30(%rsp)\n"
    "	movq %rcx,%rax\n"
    "	movq %rdx,%rcx\n"
    "	movl $0x1111,%ebx; movl $0x2222,%ebp; movl $0x3333,%esi; movl $0x4444,%edi\n"
    "	movl $0x5555,%r12d; movl $0x6666,%r13d; movl $0x7777,%r14d; movl $0x8888,%r15d\n"
    "	call *%rax\n"
    "	movq 0x30(%rsp),%r8\n"
    "	movq %rbx,(%r8); movq %rbp,8(%r8); movq %rsi,16(%r8); movq %rdi,24(%r8)\n"
    "	movq %r12,32(%r8); movq %r13,40(%r8); movq %r14,48(%r8); movq %r15,56(%r8)\n"
    "	movq %rcx,64(%r8)\n"
    "	addq $0x38,%rsp\n"
    "	popq %r15; popq %r14; popq %r13; popq %r12\n"
    "	popq %rdi; popq %rsi; popq %rbp; popq %rbx\n"
    "	ret\n");

static void test_registers(void)
{
	static const ULONG64 want[8] = {
		0x1111, 0x2222, 0x3333, 0x4444, 0x5555, 0x6666, 0x7777, 0x8888
	};
	ULONG64 got[9];
	int i;

	CHECK((ULONG)regs_after(raw_close, 0xdead0, got) == 0xc0000008);
	for (i = 0; i < 8; i++)
		CHECK(got[i] == want[i], "reg %d: %llx", i, got[i]);
	CHECK(got[8] == (ULONG_PTR)raw_close + 10, "rcx %llx, code at %p", got[8], raw_close);
}

static DWORD WINAPI thread(void *arg)
{
	int i, bad = 0;

	for (i = 0; i < 5000; i++)
		bad += (ULONG)raw_close((HANDLE)(ULONG_PTR)0xdead0) != 0xc0000008;
	return bad;
}

/* Interception has to be set up on every thread. */
static void test_threads(void)
{
	HANDLE t[4];
	DWORD bad;
	int i;

	for (i = 0; i < 4; i++)
		t[i] = CreateThread(NULL, 0, thread, NULL, 0, NULL);
	CHECK(WaitForMultipleObjects(4, t, TRUE, 60000) == WAIT_OBJECT_0);
	for (i = 0; i < 4; i++) {
		GetExitCodeThread(t[i], &bad);
		CHECK(!bad, "%lu", bad);
		CloseHandle(t[i]);
	}
}

static LONG single_steps;
static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP) {
		single_steps++;
		return EXCEPTION_CONTINUE_EXECUTION;	/* TF is clear in the context */
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

/* With the trap flag set, as debuggers and packers like it. */
static void test_trap_flag(void)
{
	static const BYTE tmpl[] = {
		0x4c, 0x8b, 0xd1,			/* mov r10,rcx */
		0xb8, 0, 0, 0, 0,			/* mov eax,nr */
		0x9c,					/* pushfq */
		0x81, 0x0c, 0x24, 0, 1, 0, 0,		/* or dword [rsp],0x100 */
		0x9d,					/* popfq */
		0x0f, 0x05,				/* syscall */
		0x90, 0xc3
	};
	BYTE *p = code + used;
	int nr = syscall_number("NtClose");
	void *h = AddVectoredExceptionHandler(1, veh);

	memcpy(p, tmpl, sizeof(tmpl));
	memcpy(p + 4, &nr, 4);
	used += 32;
	CHECK((ULONG)((nt_close_t)p)((HANDLE)(ULONG_PTR)0xdead0) == 0xc0000008);
	CHECK(single_steps >= 1, "%ld", single_steps);
	RemoveVectoredExceptionHandler(h);
}

static LONG av_count;
static LONG CALLBACK veh_int80(EXCEPTION_POINTERS *ep)
{
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
		av_count++;
		ep->ContextRecord->Rip += 2;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

/* int 0x80 is a system call on Linux but a fault on Windows. */
static void test_int80(void)
{
	static const BYTE tmpl[] = { 0xb8, 20, 0, 0, 0, 0xcd, 0x80, 0xc3 };	/* getpid */
	void *h = AddVectoredExceptionHandler(1, veh_int80);
	BYTE *p = code + used;

	memcpy(p, tmpl, sizeof(tmpl));
	used += 32;
	CHECK(((int (*)(void))p)() == 20);
	CHECK(av_count == 1);
	RemoveVectoredExceptionHandler(h);
}

int main(int argc, char **argv)
{
	code = VirtualAlloc(NULL, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	raw_close = stub("NtClose");
	raw_set = stub("NtSetEvent");
	RUN(test_calls);
	RUN(test_registers);
	RUN(test_threads);
	RUN(test_trap_flag);
	if (argc > 1 && !strcmp(argv[1], "int80"))
		RUN(test_int80);
	return finish("syscalls");
}
#else
int main(void)
{
	return 0;	/* 32-bit system calls go through the WoW64 layer */
}
#endif
