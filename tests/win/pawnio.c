/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * PawnIO, the driver that hardware monitoring programs use today.  It runs signed
 * modules, each for one kind of hardware, in an interpreter.  Its installer has to be
 * run before.
 *
 *	pawnio.exe directory-with-modules off|sensors|full
 */
#include "wintest.h"
#include <winioctl.h>
#include <intrin.h>

#define PIO(n)		CTL_CODE(41394, n, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define LOAD_BINARY	PIO(0x821)
#define EXECUTE_FN	PIO(0x841)
#define VERSION		PIO(0x861)

static const char *modules;
static int access, full;

static HANDLE open_driver(void)
{
	HANDLE dev = CreateFileA("\\\\?\\GLOBALROOT\\Device\\PawnIO", GENERIC_READ | GENERIC_WRITE,
				 FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);

	CHECK(dev != INVALID_HANDLE_VALUE, "%lu", GetLastError());
	return dev;
}

static BYTE *read_module(const char *name, DWORD *size)
{
	static BYTE data[1 << 20];
	char path[MAX_PATH];
	FILE *f;

	sprintf(path, "%s\\%s.bin", modules, name);
	f = fopen(path, "rb");
	CHECK(f != NULL, "%s", path);
	*size = f ? fread(data, 1, sizeof(data), f) : 0;
	if (f)
		fclose(f);
	return data;
}

/* every handle has its own module; returns the error */
static DWORD load(HANDLE dev, const char *name)
{
	DWORD size, n;
	BYTE *data = read_module(name, &size);

	return DeviceIoControl(dev, LOAD_BINARY, data, size, NULL, 0, &n, NULL) ? 0 : GetLastError();
}

/* the same, *count is the number of results */
static DWORD execute(HANDLE dev, const char *name, const ULONGLONG *in, int in_count, ULONGLONG *out, int *count)
{
	struct { char name[32]; ULONGLONG in[10]; } args = { 0 };
	int out_count = *count;
	DWORD n = 0;

	strcpy(args.name, name);
	memcpy(args.in, in, in_count * 8);
	*count = 0;
	if (!DeviceIoControl(dev, EXECUTE_FN, &args, 32 + in_count * 8, out, out_count * 8, &n, NULL))
		return GetLastError();
	*count = n / 8;
	return 0;
}

static DWORD execute1(HANDLE dev, const char *name, ULONGLONG in, ULONGLONG *out)
{
	int n = 1;
	DWORD ret;

	*out = 0;
	ret = execute(dev, name, &in, 1, out, &n);
	CHECK(ret || n == 1, "%d", n);
	return ret;
}

static void test_driver(void)
{
	HANDLE dev = open_driver();
	ULONG version = 0;
	ULONGLONG out;
	DWORD n, size, i;
	BYTE *data;

	CHECK(DeviceIoControl(dev, VERSION, NULL, 0, &version, sizeof(version), &n, NULL) && version >= 0x20000,
	      "%#lx %lu", version, GetLastError());
	CHECK(execute1(dev, "ioctl_not", 1, &out));

	/* only takes what its author has signed */
	data = read_module("Echo", &size);
	for (i = 0; i < size; i += size / 7) {
		data[i] ^= 1;
		CHECK(!DeviceIoControl(dev, LOAD_BINARY, data, size, NULL, 0, &n, NULL), "%lu", i);
		data[i] ^= 1;
	}
	CHECK(!DeviceIoControl(dev, LOAD_BINARY, data, size - 1, NULL, 0, &n, NULL));
	CloseHandle(dev);

	dev = open_driver();
	CHECK(!load(dev, "Echo"), "%lu", GetLastError());
	for (i = 0; i < 1000; i++) {
		if (execute1(dev, "ioctl_not", i * 0x123456789abull, &out) || out != ~(i * 0x123456789abull))
			break;
	}
	CHECK(i == 1000, "%lu: %#llx", i, out);
	CHECK(execute1(dev, "ioctl_none", 1, &out));
	CloseHandle(dev);
}

static DWORD WINAPI echo_thread(void *arg)
{
	HANDLE dev = open_driver();
	ULONGLONG value = (ULONG_PTR)arg, out;
	int i;

	CHECK(!load(dev, "Echo"), "%lu", GetLastError());
	for (i = 0; i < 200; i++, value *= 3)
		if (execute1(dev, "ioctl_not", value, &out) || out != ~value)
			break;
	CHECK(i == 200, "%d: %#llx %#llx", i, value, out);
	CloseHandle(dev);
	return 0;
}

static void test_threads(void)
{
	HANDLE threads[4];
	int i;

	/* read_module() isn't made for threads: the module is there already */
	for (i = 0; i < 4; i++)
		threads[i] = CreateThread(NULL, 0, echo_thread, (void *)(ULONG_PTR)(i + 1), 0, NULL);
	CHECK(WaitForMultipleObjects(4, threads, TRUE, 60000) == WAIT_OBJECT_0);
	for (i = 0; i < 4; i++)
		CloseHandle(threads[i]);
}

/* the processor */
static void test_msr(void)
{
	HANDLE dev = open_driver();
	int regs[4], intel;
	ULONGLONG value;
	DWORD ret;

	__cpuid(regs, 0);
	intel = regs[1] == 0x756e6547;
	ret = load(dev, "IntelMSR");
	CHECK((ret == 0) == intel, "%lu", ret);
	if (!ret) {
		CHECK(!execute1(dev, "ioctl_read_msr", 0x198, &value) && !!value == access, "%#llx", value);
		CHECK(!execute1(dev, "ioctl_read_msr", 0x19c, &value));
		/* the module has a list */
		CHECK((ret = execute1(dev, "ioctl_read_msr", 0x1b, &value)) == ERROR_ACCESS_DENIED, "%lu", ret);
	}
	CloseHandle(dev);
	printf("     %s processor\n", intel ? "Intel" : "no Intel");
}

/* the chip that has the sensors of the board: there is none in a virtual machine */
static void test_superio(void)
{
	static const ULONGLONG slot = 0;
	HANDLE dev = open_driver();
	ULONGLONG value;
	DWORD ret;
	int n = 0;

	CHECK(!(ret = load(dev, "LpcIO")), "%lu", ret);
	CHECK(!(ret = execute(dev, "ioctl_select_slot", &slot, 1, NULL, &n)), "%lu", ret);
	CHECK(!(ret = execute1(dev, "ioctl_superio_inb", 0x20, &value)), "%lu", ret);
	printf("     chip %#llx\n", value);
	CloseHandle(dev);
}

/* the bus with the memory modules */
static void test_smbus(void)
{
	ULONGLONG in[4] = { 0x50, 1, 0, 2 }, out[5] = { 0 };
	HANDLE dev = open_driver();
	DWORD ret = load(dev, "SmbusI801");
	int n = 3, address, found = 0;

	if (ret) {
		CHECK(ret == ERROR_NOT_SUPPORTED, "%lu", ret);
		printf("     no controller\n");
		CloseHandle(dev);
		return;
	}
	CHECK(access);
	CHECK(!(ret = execute(dev, "ioctl_identity", NULL, 0, out, &n)) && n == 3, "%lu %d", ret, n);
	CHECK((out[2] & 0xffff) == 0x8086, "%#llx", out[2]);
	printf("     controller %.8s, ports %#llx, %#llx\n", (char *)&out[0], out[1], out[2]);
	for (address = 0x50; address < 0x58; address++) {
		in[0] = address;
		n = 1;
		if (!execute(dev, "ioctl_smbus_xfer", in, 4, out, &n) && n == 1)
			found++;
	}
	printf("     %d memory modules\n", found);
	CHECK(!found || full);
	/* nobody is there */
	in[0] = 0x21;
	n = 1;
	CHECK(execute(dev, "ioctl_smbus_xfer", in, 4, out, &n));
	CloseHandle(dev);
}

int main(int argc, char **argv)
{
	if (argc < 3)
		return 2;
	modules = argv[1];
	access = strcmp(argv[2], "off") != 0;
	full = !strcmp(argv[2], "full");
	RUN(test_driver);
	RUN(test_threads);
	RUN(test_msr);
	RUN(test_superio);
	RUN(test_smbus);
	return finish("pawnio");
}
