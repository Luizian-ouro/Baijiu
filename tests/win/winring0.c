/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Drive WinRing0, the driver that many hardware monitoring programs bring along,
 * the way they do.
 *
 *	winring0.exe driver.sys off|sensors|full
 */
#include "wintest.h"
#include <winioctl.h>

#define OLS(n, access)	CTL_CODE(40000, n, METHOD_BUFFERED, access)
#define GET_VERSION	OLS(0x800, FILE_ANY_ACCESS)
#define GET_REFCOUNT	OLS(0x801, FILE_ANY_ACCESS)
#define READ_MSR	OLS(0x821, FILE_ANY_ACCESS)
#define READ_PORT_BYTE	OLS(0x833, FILE_READ_ACCESS)
#define READ_PORT_DWORD	OLS(0x835, FILE_READ_ACCESS)
#define WRITE_PORT_BYTE	OLS(0x836, FILE_WRITE_ACCESS)
#define WRITE_PORT_DWORD OLS(0x838, FILE_WRITE_ACCESS)
#define READ_MEMORY	OLS(0x841, FILE_READ_ACCESS)
#define READ_PCI	OLS(0x851, FILE_READ_ACCESS)

static HANDLE dev;

/* returns whether it worked */
static int request(DWORD code, const void *in, DWORD in_size, void *out, DWORD out_size, DWORD *size)
{
	DWORD n = 0;
	BOOL ret = DeviceIoControl(dev, code, (void *)in, in_size, out, out_size, &n, NULL);

	if (size)
		*size = n;
	return ret;
}

static int read_msr(DWORD reg, ULONGLONG *value)
{
	*value = 0;
	return request(READ_MSR, &reg, 4, value, 8, NULL);
}

static DWORD read_port(DWORD code, DWORD port, DWORD size)
{
	DWORD value = 0;

	CHECK(request(code, &port, 4, &value, size, NULL));
	return value;
}

static void write_port(DWORD code, DWORD port, DWORD value)
{
	DWORD in[2] = { port, value };

	CHECK(request(code, in, sizeof(in), NULL, 0, NULL));
}

static int read_pci(DWORD bus, DWORD slot, DWORD function, DWORD offset, DWORD *value)
{
	DWORD in[2] = { bus << 8 | slot << 3 | function, offset };

	*value = 0;
	return request(READ_PCI, in, sizeof(in), value, 4, NULL);
}

int main(int argc, char **argv)
{
	SC_HANDLE manager, service;
	SERVICE_STATUS status;
	char path[MAX_PATH];
	int access, full;
	ULONGLONG msr;
	DWORD v, n;

	if (argc < 3)
		return 2;
	access = strcmp(argv[2], "off") != 0;
	full = !strcmp(argv[2], "full");
	GetFullPathNameA(argv[1], sizeof(path), path, NULL);
	CHECK((manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS)) != NULL);
	if ((service = OpenServiceA(manager, "WinRing0_1_2_0", SERVICE_ALL_ACCESS))) {
		ControlService(service, SERVICE_CONTROL_STOP, &status);
		DeleteService(service);
		CloseServiceHandle(service);
	}
	service = CreateServiceA(manager, "WinRing0_1_2_0", "WinRing0_1_2_0", SERVICE_ALL_ACCESS,
				 SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
				 path, NULL, NULL, NULL, NULL, NULL);
	CHECK(service && StartServiceA(service, 0, NULL), "%s", path);
	dev = CreateFileA("\\\\.\\WinRing0_1_2_0", GENERIC_READ | GENERIC_WRITE, 0, NULL,
			  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	CHECK(dev != INVALID_HANDLE_VALUE);
	if (dev == INVALID_HANDLE_VALUE)
		return finish("winring0");

	CHECK(request(GET_VERSION, NULL, 0, &v, 4, &n) && n == 4 && v == 0x01020005, "%#lx", v);
	CHECK(request(GET_REFCOUNT, NULL, 0, &v, 4, NULL) && v == 1, "%lu", v);

	/* clock and temperature */
	CHECK(read_msr(0x198, &msr) && !!msr == access, "%#llx", msr);
	CHECK(read_msr(0x19c, &msr));

	/* what is in the machine */
	CHECK(read_pci(0, 0, 0, 0, &v) == access && (v & 0xffff) == (access ? 0x8086 : 0), "%#lx", v);
	CHECK(!read_pci(0, 30, 7, 0, &v));
	/* the old way */
	write_port(WRITE_PORT_DWORD, 0xcf8, 0x80000000);
	v = read_port(READ_PORT_DWORD, 0xcfc, 4);
	CHECK((v & 0xffff) == (access ? 0x8086 : 0xffff), "%#lx", v);

	/* a sensor chip is looked for like this */
	write_port(WRITE_PORT_BYTE, 0x2e, 0x87);
	write_port(WRITE_PORT_BYTE, 0x2e, 0x20);
	v = read_port(READ_PORT_BYTE, 0x2f, 1);
	CHECK(v == 0xff, "%#lx", v);
	/* the month */
	write_port(WRITE_PORT_BYTE, 0x70, 8);
	v = read_port(READ_PORT_BYTE, 0x71, 1);
	CHECK(full ? v >= 1 && v <= 0x12 : v == 0xff, "%#lx", v);

	/* the firmware's memory, where programs look for the names of parts */
	{
#pragma pack(push, 4)
		struct { ULONGLONG address; DWORD unit, count; } in = { 0xf0000, 1, 0x10000 };
#pragma pack(pop)
		static BYTE bios[0x10000];
		int i, found = 0, ok = request(READ_MEMORY, &in, sizeof(in), bios, sizeof(bios), &n);

		for (i = 0; i < (int)sizeof(bios) - 16 && !found; i += 16)
			found = !memcmp(bios + i, "_SM", 3) || !memcmp(bios + i, "RSD PTR ", 8);
		CHECK(ok && n == sizeof(bios) && found == full);
	}

	CloseHandle(dev);
	CHECK(ControlService(service, SERVICE_CONTROL_STOP, &status) && status.dwCurrentState == SERVICE_STOPPED);
	CHECK(DeleteService(service));
	return finish("winring0");
}
