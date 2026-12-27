/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Standard input and output that are pipes of Linux, as in "ls | lsw program.exe | less".  They have to
 * do what anonymous pipes do.  stdio.py is the other end; lines on standard error that start with '@'
 * tell it what to do.
 */
#include "wintest.h"
#include <io.h>
#include <string.h>

NTSTATUS NTAPI NtQueryInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, FILE_INFORMATION_CLASS);

static HANDLE in, out;
static BOOL sockets;

static void order(const char *command)
{
	printf("@%s\n", command);
	fflush(stdout);
}

static char pattern(unsigned int i)
{
	return i * 7 + i / 251;
}

/* the other end sends the pattern */
static void ask_for(unsigned int count)
{
	char command[32];

	sprintf(command, "send %u", count);
	order(command);
}

static BOOL wait_for_data(DWORD count)
{
	double end = seconds() + 30;
	DWORD avail;

	while (seconds() < end) {
		if (!PeekNamedPipe(in, NULL, 0, NULL, &avail, NULL))
			return FALSE;
		if (avail >= count)
			return avail == count;
		Sleep(5);
	}
	return FALSE;
}

static BOOL matches(const char *buffer, unsigned int count, unsigned int start)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		if (buffer[i] != pattern(start + i))
			return FALSE;
	return TRUE;
}

static BOOL get_info(HANDLE pipe, ULONG info[10])
{
	IO_STATUS_BLOCK io;

	memset(info, 0xcc, 40);
	return !NtQueryInformationFile(pipe, &io, info, 40, 24 /* FilePipeLocalInformation */) &&
	       io.Information == 40;
}

static void test_types(void)
{
	DWORD flags, out_size, in_size, instances, state;
	ULONG info[10];

	CHECK(GetFileType(in) == FILE_TYPE_PIPE, "type %lu", GetFileType(in));
	CHECK(GetFileType(out) == FILE_TYPE_PIPE, "type %lu", GetFileType(out));
	CHECK(!_isatty(0));
	CHECK(!GetConsoleMode(in, &state));

	flags = out_size = in_size = instances = 0xdeadbeef;
	CHECK(GetNamedPipeInfo(in, &flags, &out_size, &in_size, &instances));
	CHECK(flags == PIPE_SERVER_END, "flags %#lx", flags);
	CHECK(in_size >= 4096 && out_size >= 4096, "sizes %lu, %lu", in_size, out_size);
	CHECK(instances == 1, "%lu instances", instances);
	flags = 0xdeadbeef;
	CHECK(GetNamedPipeInfo(out, &flags, NULL, NULL, NULL));
	CHECK(flags == (sockets ? PIPE_SERVER_END : PIPE_CLIENT_END), "flags %#lx", flags);

	state = instances = 0xdeadbeef;
	CHECK(GetNamedPipeHandleStateA(in, &state, &instances, NULL, NULL, NULL, 0));
	CHECK(state == 0 && instances == 1, "state %#lx, %lu instances", state, instances);

	CHECK(get_info(in, info));
	CHECK(info[8] == 3, "state %lu", info[8]);
	CHECK(info[5] == 0, "%lu bytes", info[5]);
	CHECK(get_info(out, info));
	CHECK(info[7] >= 4096, "room for %lu bytes", info[7]);
}

static void test_peek(void)
{
	static char buffer[50000];
	DWORD count, avail, left;
	ULONG info[10];
	BOOL ret;

	count = avail = 0xdeadbeef;
	CHECK(PeekNamedPipe(in, buffer, sizeof(buffer), &count, &avail, NULL));
	CHECK(!count && !avail, "count %lu, avail %lu", count, avail);

	ask_for(5);
	CHECK(wait_for_data(5));
	CHECK(get_info(in, info) && info[5] == 5, "%lu bytes", info[5]);
	count = avail = left = 0xdeadbeef;
	CHECK(PeekNamedPipe(in, buffer, 3, &count, &avail, &left));
	CHECK(count == 3 && avail == 5, "count %lu, avail %lu", count, avail);
	CHECK(left == (DWORD)-3, "left %lu", left);  /* not 0 as documented */
	CHECK(matches(buffer, 3, 0));
	count = 0;
	CHECK(ReadFile(in, buffer, 2, &count, NULL) && count == 2, "count %lu", count);
	CHECK(matches(buffer, 2, 0));
	CHECK(PeekNamedPipe(in, buffer, sizeof(buffer), &count, &avail, NULL));
	CHECK(count == 3 && avail == 3, "count %lu, avail %lu", count, avail);
	CHECK(matches(buffer, 3, 2));
	/* a read returns what is there */
	CHECK(ReadFile(in, buffer, sizeof(buffer), &count, NULL) && count == 3, "count %lu", count);
	CHECK(matches(buffer, 3, 2));

	ask_for(sizeof(buffer));
	CHECK(wait_for_data(sizeof(buffer)));
	CHECK(PeekNamedPipe(in, buffer, sizeof(buffer), &count, &avail, NULL));
	CHECK(count == sizeof(buffer) && avail == sizeof(buffer), "count %lu, avail %lu", count, avail);
	CHECK(matches(buffer, sizeof(buffer), 0));
	memset(buffer, 0, sizeof(buffer));
	ret = ReadFile(in, buffer, sizeof(buffer), &count, NULL);
	CHECK(ret && count == sizeof(buffer), "count %lu", count);
	CHECK(matches(buffer, sizeof(buffer), 0));

	SetLastError(0);
	CHECK(sockets || !PeekNamedPipe(out, NULL, 0, NULL, &avail, NULL));
	CHECK(sockets || GetLastError() == ERROR_ACCESS_DENIED);
}

struct read {
	DWORD size, count, error;
	BOOL ret;
	char buffer[16];
};

static DWORD CALLBACK read_thread(void *arg)
{
	struct read *read = arg;

	SetLastError(0);
	read->ret = ReadFile(in, read->buffer, read->size, &read->count, NULL);
	read->error = GetLastError();
	return 0;
}

/* reading nothing waits for data, which is what libuv needs */
static void test_empty_read(void)
{
	struct read read = { 0, 0xdeadbeef };
	HANDLE thread = CreateThread(NULL, 0, read_thread, &read, 0, NULL);
	char buffer[4];
	DWORD count;

	CHECK(WaitForSingleObject(thread, 300) == WAIT_TIMEOUT);
	ask_for(1);
	CHECK(!WaitForSingleObject(thread, 30000));
	CHECK(read.ret && !read.count, "%d, %lu bytes, error %lu", read.ret, read.count, read.error);
	CHECK(wait_for_data(1));
	CHECK(ReadFile(in, buffer, sizeof(buffer), &count, NULL) && count == 1, "count %lu", count);
	CloseHandle(thread);
}

static void test_wait(void)
{
	struct read read = { 10 };
	HANDLE thread = CreateThread(NULL, 0, read_thread, &read, 0, NULL);

	CHECK(WaitForSingleObject(thread, 300) == WAIT_TIMEOUT);
	ask_for(4);
	CHECK(!WaitForSingleObject(thread, 30000));
	CHECK(read.ret && read.count == 4, "%d, %lu bytes, error %lu", read.ret, read.count, read.error);
	CHECK(matches(read.buffer, 4, 0));
	CloseHandle(thread);
}

static void test_cancel(void)
{
	struct read read = { 10 };
	HANDLE thread = CreateThread(NULL, 0, read_thread, &read, 0, NULL);
	double end = seconds() + 30;
	char buffer[8];
	DWORD count;
	BOOL ret;

	CHECK(WaitForSingleObject(thread, 300) == WAIT_TIMEOUT);
	while (!(ret = CancelSynchronousIo(thread)) && GetLastError() == ERROR_NOT_FOUND && seconds() < end)
		Sleep(1);
	CHECK(ret);
	CHECK(!WaitForSingleObject(thread, 30000));
	CHECK(!read.ret && read.error == ERROR_OPERATION_ABORTED, "%d, error %lu", read.ret, read.error);
	CloseHandle(thread);

	/* the thread doesn't take anything any more */
	ask_for(3);
	CHECK(wait_for_data(3));
	CHECK(ReadFile(in, buffer, sizeof(buffer), &count, NULL) && count == 3, "count %lu", count);
}

static void test_nowait_read(void)
{
	DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT, state, count;
	char buffer[8];

	CHECK(SetNamedPipeHandleState(in, &mode, NULL, NULL));
	CHECK(GetNamedPipeHandleStateA(in, &state, NULL, NULL, NULL, NULL, 0) && state == PIPE_NOWAIT,
	      "state %#lx", state);
	SetLastError(0);
	CHECK(!ReadFile(in, buffer, sizeof(buffer), &count, NULL) && GetLastError() == ERROR_NO_DATA);
	ask_for(6);
	CHECK(wait_for_data(6));
	CHECK(ReadFile(in, buffer, sizeof(buffer), &count, NULL) && count == 6, "count %lu", count);
	mode = PIPE_READMODE_BYTE | PIPE_WAIT;
	CHECK(SetNamedPipeHandleState(in, &mode, NULL, NULL));
	CHECK(GetNamedPipeHandleStateA(in, &state, NULL, NULL, NULL, NULL, 0) && !state, "state %#lx", state);
	mode = PIPE_READMODE_MESSAGE;
	SetLastError(0);
	CHECK(!SetNamedPipeHandleState(in, &mode, NULL, NULL) && GetLastError() == ERROR_INVALID_PARAMETER);
	test_wait();
}

static void test_write(void)
{
	static char buffer[1000000];
	char command[32];
	unsigned int i;
	DWORD count;

	for (i = 0; i < sizeof(buffer); i++)
		buffer[i] = pattern(i);
	sprintf(command, "read %u", (unsigned int)sizeof(buffer));
	order(command);
	CHECK(WriteFile(out, buffer, sizeof(buffer), &count, NULL) && count == sizeof(buffer), "count %lu", count);
	CHECK(WriteFile(out, buffer, 0, &count, NULL) && !count, "count %lu", count);
	CHECK(FlushFileBuffers(out));

	/* wait until the other end is done */
	ask_for(1);
	CHECK(ReadFile(in, buffer, sizeof(buffer), &count, NULL) && count == 1, "count %lu", count);
}

static void test_nowait_write(void)
{
	DWORD mode = PIPE_NOWAIT, count, total = 0;
	static char buffer[10000];
	char command[32];
	double end = seconds() + 30;
	ULONG info[10];
	unsigned int i;

	CHECK(SetNamedPipeHandleState(out, &mode, NULL, NULL));
	do {
		for (i = 0; i < sizeof(buffer); i++)
			buffer[i] = pattern(total + i);
		count = 0xdeadbeef;
		if (!WriteFile(out, buffer, sizeof(buffer), &count, NULL)) {
			CHECK(0, "total %lu", total);
			break;
		}
		total += count;
	} while (count && total < 10000000);
	CHECK(!count && total >= 4096, "total %lu", total);
	CHECK(get_info(out, info) && !info[7], "room for %lu bytes", info[7]);

	sprintf(command, "read %lu", total);
	order(command);
	while (get_info(out, info) && info[7] < 4096 && seconds() < end)
		Sleep(5);
	CHECK(info[7] >= 4096, "room for %lu bytes", info[7]);
	mode = PIPE_WAIT;
	CHECK(SetNamedPipeHandleState(out, &mode, NULL, NULL));
}

/* another program gets the same pipes */
static void test_child(void)
{
	PROCESS_INFORMATION process;
	STARTUPINFOA startup = { sizeof(startup) };
	char path[MAX_PATH], command[MAX_PATH + 16];
	DWORD code = 0xdeadbeef;

	GetModuleFileNameA(NULL, path, sizeof(path));
	sprintf(command, "\"%s\" child", path);
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdInput = in;
	startup.hStdOutput = out;
	startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
	SetHandleInformation(in, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	SetHandleInformation(out, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	SetHandleInformation(startup.hStdError, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	CHECK(CreateProcessA(path, command, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &process));
	ask_for(100);
	order("read 100");
	CHECK(!WaitForSingleObject(process.hProcess, 60000));
	CHECK(GetExitCodeProcess(process.hProcess, &code) && !code, "code %lu", code);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
}

static int child(void)
{
	char buffer[100];
	DWORD count, total;

	if (GetFileType(in) != FILE_TYPE_PIPE || GetFileType(out) != FILE_TYPE_PIPE)
		return 1;
	for (total = 0; total < sizeof(buffer); total += count)
		if (!ReadFile(in, buffer + total, sizeof(buffer) - total, &count, NULL))
			return 2;
	return WriteFile(out, buffer, sizeof(buffer), &count, NULL) && count == sizeof(buffer) ? 0 : 3;
}

static void test_end(void)
{
	double end = seconds() + 30;
	DWORD count, avail;
	char buffer[8];
	BOOL ret;

	ask_for(3);
	order("close-input");
	CHECK(wait_for_data(3));
	CHECK(ReadFile(in, buffer, sizeof(buffer), &count, NULL) && count == 3, "count %lu", count);
	/* waits if it isn't closed yet */
	SetLastError(0);
	CHECK(!ReadFile(in, buffer, sizeof(buffer), &count, NULL) && GetLastError() == ERROR_BROKEN_PIPE);
	SetLastError(0);
	CHECK(!ReadFile(in, buffer, 0, &count, NULL) && GetLastError() == ERROR_BROKEN_PIPE);
	SetLastError(0);
	CHECK(!PeekNamedPipe(in, NULL, 0, NULL, &avail, NULL) && GetLastError() == ERROR_BROKEN_PIPE);

	order("close-output");
	while ((ret = WriteFile(out, "x", 1, &count, NULL)) && seconds() < end)
		Sleep(5);
	CHECK(!ret && GetLastError() == ERROR_NO_DATA);
}

int main(int argc, char *argv[])
{
	in = GetStdHandle(STD_INPUT_HANDLE);
	/* the messages of this program go to standard error */
	DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_OUTPUT_HANDLE), GetCurrentProcess(), &out,
			0, FALSE, DUPLICATE_SAME_ACCESS);
	_dup2(2, 1);
	if (argc > 1 && !strcmp(argv[1], "child"))
		return child();
	if (argc < 2) {
		printf("run it with stdio.py\n");
		return 77;
	}
	sockets = !strcmp(argv[1], "sockets");

	RUN(test_types);
	RUN(test_peek);
	RUN(test_empty_read);
	RUN(test_wait);
	RUN(test_cancel);
	RUN(test_nowait_read);
	RUN(test_write);
	RUN(test_nowait_write);
	RUN(test_child);
	RUN(test_end);
	return finish("stdio");
}
