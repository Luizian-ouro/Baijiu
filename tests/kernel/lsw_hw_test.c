// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tests for /dev/lsw-hw.  Only for a virtual machine started with "-device edu";
 * run.sh loads the module with each of the levels.
 *
 *   lsw_hw_test off|sensors|full
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../include/uapi/lsw_hw.h"

static int failures, checks, fd;

#define CHECK(cond) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s (errno %d)\n", __FILE__, __LINE__, #cond, errno); \
	} \
} while (0)

/* 0 or the error */
static int hw_read(int space, __u64 address, int size, __u64 *value)
{
	struct lsw_hw_access a = { .space = space, .address = address, .size = size };
	int ret = ioctl(fd, LSW_HW_IOC_ACCESS, &a) ? errno : 0;

	if (value)
		*value = a.value;
	return ret;
}

static int hw_write(int space, __u64 address, int size, __u64 value)
{
	struct lsw_hw_access a = {
		.space = space, .address = address, .size = size, .value = value, .write = 1,
	};

	return ioctl(fd, LSW_HW_IOC_ACCESS, &a) ? errno : 0;
}

static int map_error(__u64 address, size_t size, int prot, int flags)
{
	void *p = mmap(NULL, size, prot, flags, fd, address);

	if (p == MAP_FAILED)
		return errno;
	munmap(p, size);
	return 0;
}

static __u64 read_file(const char *path)
{
	unsigned long long value = 0;
	FILE *f = fopen(path, "r");

	if (f) {
		if (fscanf(f, "%lli", (long long *)&value) != 1)
			value = 0;
		fclose(f);
	}
	return value;
}

/* where QEMU's test device is */
static int find_edu(unsigned int *slot, __u64 *bar)
{
	char path[256];
	glob_t g;
	size_t i;
	int found = 0;

	if (glob("/sys/bus/pci/devices/0000:00:*", 0, NULL, &g))
		return 0;
	for (i = 0; i < g.gl_pathc && !found; i++) {
		snprintf(path, sizeof(path), "%s/device", g.gl_pathv[i]);
		if (read_file(path) != 0x11e8)
			continue;
		sscanf(strrchr(g.gl_pathv[i], '/'), "/0000:00:%x", slot);
		snprintf(path, sizeof(path), "%s/enable", g.gl_pathv[i]);
		FILE *f = fopen(path, "w");
		if (f) {
			fputs("1", f);
			fclose(f);
		}
		snprintf(path, sizeof(path), "%s/resource", g.gl_pathv[i]);
		*bar = read_file(path);
		found = 1;
	}
	globfree(&g);
	return found;
}

/* Another one that is in use and does DMA: this machine's disk is one. */
static int find_dma_device(unsigned int *slot, __u64 *bar)
{
	char path[256];
	glob_t g;
	size_t i, j;
	int found = 0;

	if (glob("/sys/bus/pci/drivers/virtio-pci/0000:00:*", 0, NULL, &g))
		return 0;
	for (i = 0; i < g.gl_pathc && !found; i++) {
		unsigned long long start, end, flags;
		FILE *f;

		sscanf(strrchr(g.gl_pathv[i], '/'), "/0000:00:%x", slot);
		snprintf(path, sizeof(path), "%s/resource", g.gl_pathv[i]);
		f = fopen(path, "r");
		for (j = 0; f && j < 6 && !found; j++)
			if (fscanf(f, "%llx %llx %llx", &start, &end, &flags) == 3 &&
			    flags & 0x200 && start) {
				*bar = start;
				found = 1;
			}
		if (f)
			fclose(f);
	}
	globfree(&g);
	return found;
}

static __u64 find_ram(void)
{
	unsigned long long start, end, ram = 0;
	char line[256];
	FILE *f = fopen("/proc/iomem", "r");

	while (f && fgets(line, sizeof(line), f))
		if (strstr(line, "System RAM") && sscanf(line, "%llx-%llx", &start, &end) == 2 &&
		    end - start > 0x1000000)
			ram = start + 0x800000;
	if (f)
		fclose(f);
	return ram;
}

static void test_pci(int full)
{
	const __u64 bridge = LSW_HW_PCI_ADDRESS(0, 0, 0, 0, 0);
	__u64 vendor = read_file("/sys/bus/pci/devices/0000:00:00.0/vendor");
	__u64 v;

	CHECK(vendor);
	CHECK(!hw_read(LSW_HW_PCI, bridge, 2, &v) && v == vendor);
	CHECK(!hw_read(LSW_HW_PCI, bridge, 1, &v) && v == (vendor & 0xff));
	CHECK(!hw_read(LSW_HW_PCI, bridge, 4, &v) && (v & 0xffff) == vendor);
	CHECK(hw_read(LSW_HW_PCI, bridge + 1, 2, NULL) == EINVAL);
	CHECK(hw_read(LSW_HW_PCI, bridge, 8, NULL) == EINVAL);
	CHECK(hw_read(LSW_HW_PCI, bridge, 0, NULL) == EINVAL);
	CHECK(hw_read(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 200, 31, 7, 0), 4, NULL) == ENODEV);
	CHECK(hw_read(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(77, 0, 0, 0, 0), 4, NULL) == ENODEV);
	CHECK(hw_read(LSW_HW_PCI, ~0ull << 28, 4, NULL) == EINVAL);
	CHECK(hw_read(LSW_HW_PCI, bridge + 0x40, 4, NULL) == (full ? 0 : EPERM));

	/* the old way */
	CHECK(!hw_write(LSW_HW_PORT, 0xcf8, 4, 0x80000000));
	CHECK(!hw_read(LSW_HW_PORT, 0xcf8, 4, &v) && v == 0x80000000);
	CHECK(!hw_read(LSW_HW_PORT, 0xcfc, 2, &v) && v == vendor);
	CHECK(!hw_read(LSW_HW_PORT, 0xcfd, 1, &v) && v == vendor >> 8);
	CHECK(!hw_write(LSW_HW_PORT, 0xcf8, 4, 0x80c80000));	/* no such device */
	CHECK(!hw_read(LSW_HW_PORT, 0xcfc, 4, &v) && v == 0xffffffff);
	CHECK(!hw_write(LSW_HW_PORT, 0xcf8, 4, 0));		/* not enabled */
	CHECK(!hw_read(LSW_HW_PORT, 0xcfc, 1, &v) && v == 0xff);
	CHECK(hw_write(LSW_HW_PORT, 0xcf9, 1, 6) == EPERM);	/* reset */
	CHECK(hw_write(LSW_HW_PORT, 0xcf6, 4, 0) == EPERM);
	CHECK(hw_read(LSW_HW_PORT, 0xcfe, 4, NULL) == EPERM);
}

static unsigned int microcode_revision(void)
{
	unsigned int revision = 0;
	char line[4096];
	FILE *f = fopen("/proc/cpuinfo", "r");

	while (f && !revision && fgets(line, sizeof(line), f))
		sscanf(line, "microcode : %x", &revision);
	if (f)
		fclose(f);
	return revision;
}

static void test_msr(int full)
{
	/* wall clock of KVM, FRED, LBR, PEBS, hardware feedback, hypervisors */
	static const unsigned int kernel_msrs[] = {
		0x11, 0x12, 0x40, 0x1cc, 0x1d4, 0x3f4, 0x1600, 0x17d0, 0x17d1,
		0x40000000, 0x4b564d00, 0xc000010e, 0xc0010300, 0xc001013f,
	};
	unsigned int revision, i;
	__u64 v;
	int ret;

	/* the emulated processor has few of them; the kernel shows this one, too */
	revision = microcode_revision();
	CHECK(revision);
	CHECK(!hw_read(LSW_HW_MSR, 0x8b, 8, &v) &&
	      (v >> 32 == revision || (__u32)v == revision));	/* Intel, AMD */
	CHECK(!hw_read(LSW_HW_MSR, 0x198, 8, &v) && v);		/* PERF_STATUS */
	CHECK(!hw_read(LSW_HW_MSR, 0x10, 8, NULL));
	CHECK(hw_read(LSW_HW_MSR, 0x10, 4, NULL) == EINVAL);
	CHECK(hw_read(LSW_HW_MSR, 1ull << 32 | 0x10, 8, NULL) == EINVAL);
	CHECK(hw_read(LSW_HW_MSR, 0xc0000082, 8, NULL) == EPERM);	/* LSTAR */
	CHECK(hw_write(LSW_HW_MSR, 0xc0000082, 8, 0) == EPERM);
	CHECK(hw_write(LSW_HW_MSR, 0xc0000080, 8, 0) == EPERM);		/* EFER */
	CHECK(hw_write(LSW_HW_MSR, 0x176, 8, 0) == EPERM);		/* SYSENTER_EIP */
	for (i = 0; i < sizeof(kernel_msrs) / sizeof(kernel_msrs[0]); i++) {
		CHECK(hw_read(LSW_HW_MSR, kernel_msrs[i], 8, NULL) == EPERM);
		CHECK(hw_write(LSW_HW_MSR, kernel_msrs[i], 8, 0) == EPERM);
	}
	/* there is no such register, which QEMU does not mind */
	ret = hw_read(LSW_HW_MSR, 0x12345, 8, NULL);
	CHECK(full ? !ret || ret == EIO : ret == EPERM);

	struct lsw_hw_access cpu = { .space = LSW_HW_MSR, .address = 0x10, .size = 8, .cpu = 100000 };
	CHECK(ioctl(fd, LSW_HW_IOC_ACCESS, &cpu) && errno == ENXIO);
	cpu.cpu = sysconf(_SC_NPROCESSORS_ONLN) - 1;
	CHECK(!ioctl(fd, LSW_HW_IOC_ACCESS, &cpu));
}

static void test_ports(int full)
{
	__u64 v, w;
	int i;

	CHECK(hw_read(LSW_HW_PORT, 0x80, 3, NULL) == EINVAL);
	CHECK(hw_read(LSW_HW_PORT, 0xffff, 2, NULL) == EINVAL);
	CHECK(hw_read(LSW_HW_PORT, 0x10000, 1, NULL) == EINVAL);
	CHECK(hw_read(LSW_HW_PORT, ~0ull, 1, NULL) == EINVAL);
	if (!full) {
		CHECK(hw_read(LSW_HW_PORT, 0x71, 1, NULL) == EPERM);
		CHECK(hw_write(LSW_HW_PORT, 0x80, 1, 0) == EPERM);
		return;
	}
	CHECK(!hw_write(LSW_HW_PORT, 0x80, 1, 0));
	/* the clock: seconds, in BCD, go on */
	CHECK(!hw_write(LSW_HW_PORT, 0x70, 1, 0));
	CHECK(!hw_read(LSW_HW_PORT, 0x71, 1, &v) && v < 0x60 && (v & 0xf) < 10);
	for (i = 0; i < 30; i++) {
		usleep(100000);
		if (!hw_read(LSW_HW_PORT, 0x71, 1, &w) && w != v)
			break;
	}
	CHECK(i < 30);
	/* a byte that nobody uses */
	CHECK(!hw_write(LSW_HW_PORT, 0x70, 1, 0x7e));
	CHECK(!hw_read(LSW_HW_PORT, 0x71, 1, &v));
	CHECK(!hw_write(LSW_HW_PORT, 0x71, 1, 0x5a));
	CHECK(!hw_read(LSW_HW_PORT, 0x71, 1, &w) && w == 0x5a);
	CHECK(!hw_write(LSW_HW_PORT, 0x71, 1, v));
	/* what the kernel cannot do without */
	CHECK(hw_write(LSW_HW_PORT, 0x21, 1, 0xff) == EPERM);
	CHECK(hw_write(LSW_HW_PORT, 0xa1, 1, 0xff) == EPERM);
	CHECK(hw_write(LSW_HW_PORT, 0x43, 1, 0) == EPERM);
	CHECK(hw_write(LSW_HW_PORT, 0x1f, 2, 0) == EPERM);
	CHECK(hw_write(LSW_HW_PORT, 0x2c, 4, 0) == EPERM);	/* 0x2e is allowed */
	CHECK(hw_write(LSW_HW_PORT, 0x2d, 2, 0) == EPERM);
	CHECK(hw_write(LSW_HW_PORT, 0x2f, 2, 0) == EPERM);
	CHECK(!hw_write(LSW_HW_PORT, 0x2e, 1, 0xff));
	CHECK(hw_write(LSW_HW_PORT, 0x0b, 1, 0) == EPERM);
	CHECK(hw_write(LSW_HW_PORT, 0xd4, 1, 0) == EPERM);
}

/* The address at @offset of an ACPI table: where the first one of these devices is. */
static __u64 acpi_address(const char *table, unsigned int offset)
{
	char path[64];
	__u64 address = 0;
	int fd;

	snprintf(path, sizeof(path), "/sys/firmware/acpi/tables/%s", table);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	if (pread(fd, &address, 8, offset) != 8)
		address = 0;
	close(fd);
	return address;
}

/* Tables that the kernel interprets.  QEMU's firmware reports none by itself. */
static void test_firmware_tables(void)
{
	unsigned long long start, end;
	char line[256];
	FILE *f = fopen("/proc/iomem", "r");
	void *p;

	while (f && fgets(line, sizeof(line), f)) {
		if (!strstr(line, " : ACPI ") || sscanf(line, "%llx-%llx", &start, &end) != 2)
			continue;
		printf("     %s", line);
		CHECK(map_error(start, 4096, PROT_READ | PROT_WRITE, MAP_SHARED) == EPERM);
		p = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, start);
		CHECK(p != MAP_FAILED);
		if (p == MAP_FAILED)
			continue;
		(void)*(volatile char *)p;
		CHECK(mprotect(p, 4096, PROT_READ | PROT_WRITE) && errno == EACCES);
		munmap(p, 4096);
	}
	if (f)
		fclose(f);
}

static void test_dangerous_memory(void)
{
	static const struct {
		const char *table;
		unsigned int offset;
	} tables[] = { { "HPET", 44 }, { "MCFG", 44 }, { "DMAR", 56 }, { "IVRS", 56 } };
	unsigned int i;

	for (i = 0; i < sizeof(tables) / sizeof(tables[0]); i++) {
		__u64 address = acpi_address(tables[i].table, tables[i].offset);

		if (!address)
			continue;
		printf("     %s: %#llx\n", tables[i].table, (unsigned long long)address);
		CHECK(!(address & 4095));
		CHECK(map_error(address, 4096, PROT_READ, MAP_SHARED) == EPERM);
		CHECK(map_error(address - 4096, 8192, PROT_READ, MAP_SHARED) == EPERM);
		if (i == 1)	/* the last page of the first bus */
			CHECK(map_error(address + 0xff000, 4096, PROT_READ, MAP_SHARED) == EPERM);
	}
}

static void test_memory(int full)
{
	unsigned int slot = 0, other = 0;
	volatile __u32 *regs;
	__u64 bar = 0, ram = find_ram(), v;

	CHECK(ram);
	CHECK(map_error(ram, 4096, PROT_READ, MAP_SHARED) == EPERM);
	CHECK(map_error(0xfee00000, 4096, PROT_READ, MAP_SHARED) == EPERM);
	CHECK(map_error(0xfec00000, 4096, PROT_READ, MAP_SHARED) == EPERM);
	if (!full) {
		CHECK(map_error(0xf0000, 4096, PROT_READ, MAP_SHARED) == EPERM);
		return;
	}
	test_dangerous_memory();
	test_firmware_tables();
	CHECK(!map_error(0xf0000, 0x10000, PROT_READ, MAP_SHARED));
	CHECK(map_error(0xf0000, 0x10000, PROT_READ, MAP_PRIVATE) == EINVAL);
	CHECK(map_error(0xf0000, 0x10000, PROT_READ | PROT_EXEC, MAP_SHARED) == 0 ||
	      errno == EPERM);
	CHECK(map_error(1ull << 60, 4096, PROT_READ, MAP_SHARED) == EINVAL);
	CHECK(map_error(0xf0000, ram, PROT_READ, MAP_SHARED) == EPERM);

	CHECK(find_edu(&slot, &bar) && bar);
	if (!bar)
		return;
	regs = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, bar);
	CHECK(regs != MAP_FAILED);
	if (regs == MAP_FAILED)
		return;
	CHECK((regs[0] & 0xff) == 0xed);
	regs[1] = 0x12345678;		/* gives back the inverse */
	CHECK(regs[1] == ~0x12345678u);
	munmap((void *)regs, 4096);

	/* this device could write to RAM if it was allowed to */
	CHECK(!hw_read(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, slot, 0, 4), 2, &v) && !(v & 4));
	CHECK(hw_write(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, slot, 0, 4), 2, v | 4) == EPERM);
	CHECK(hw_write(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, slot, 0, 4), 1, v | 4) == EPERM);
	CHECK(hw_write(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, slot, 0, 4), 4, v | 4) == EPERM);
	CHECK(!hw_write(LSW_HW_PORT, 0xcf8, 4, 0x80000004 | slot << 11));
	CHECK(hw_write(LSW_HW_PORT, 0xcfc, 1, v | 4) == EPERM);
	CHECK(!hw_write(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, slot, 0, 4), 2, v));
	/* and this one is */
	CHECK(find_dma_device(&other, &bar));
	CHECK(!hw_read(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, other, 0, 4), 2, &v) && v & 4);
	CHECK(hw_write(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, other, 0, 0x3c), 1, 0) == EPERM);
	CHECK(map_error(bar, 4096, PROT_READ, MAP_SHARED) == EPERM);

	/* interrupt line: only a note for the operating system */
	CHECK(!hw_read(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, slot, 0, 0x3c), 1, &v));
	CHECK(!hw_write(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, slot, 0, 0x3c), 1, 0x77));
	CHECK(!hw_read(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, slot, 0, 0x3c), 1, &ram) && ram == 0x77);
	CHECK(!hw_write(LSW_HW_PCI, LSW_HW_PCI_ADDRESS(0, 0, slot, 0, 0x3c), 1, v));
}

/* With hw=sensors nothing can be changed, whatever one tries. */
static void fuzz(void)
{
	int i, written = 0;

	srand(1);
	for (i = 0; i < 200000; i++) {
		struct lsw_hw_access a = {
			.address = rand() >> rand() % 31, .value = rand(), .cpu = rand() % 6,
			.space = rand() % 4, .size = 1 << rand() % 5, .write = rand() % 3,
		};
		if (rand() % 8 == 0)
			a.address |= (__u64)rand() << 32;
		if (rand() % 4 == 0)
			a.address |= 0xc0000000;
		/* 0xcf8 only is a variable */
		if (!ioctl(fd, LSW_HW_IOC_ACCESS, &a) && a.write &&
		    !(a.space == LSW_HW_PORT && a.address == 0xcf8))
			written++;
	}
	CHECK(!written);
}

int main(int argc, char **argv)
{
	const char *level = argc > 1 ? argv[1] : "";
	int full = !strcmp(level, "full"), other;
	struct lsw_hw_info info = { 0 };
	struct stat st;

	if (!strcmp(level, "off")) {
		CHECK(access("/dev/lsw-hw", F_OK) && errno == ENOENT);
		goto done;
	}
	if (!full && strcmp(level, "sensors")) {
		fprintf(stderr, "usage: lsw_hw_test off|sensors|full\n");
		return 2;
	}
	fd = open("/dev/lsw-hw", O_RDWR | O_CLOEXEC);
	CHECK(fd >= 0);
	CHECK(!fstat(fd, &st) && (st.st_mode & 0777) == 0600 && !st.st_uid);
	CHECK(!ioctl(fd, LSW_HW_IOC_INFO, &info) && info.version == LSW_HW_ABI_VERSION &&
	      info.level == (full ? LSW_HW_FULL : LSW_HW_SENSORS));
	CHECK(ioctl(fd, _IO('H', 0xff), 0) && errno == ENOTTY);
	CHECK(ioctl(fd, LSW_HW_IOC_ACCESS, NULL) && errno == EFAULT);
	CHECK(hw_read(9, 0, 4, NULL) == EINVAL);

	test_pci(full);
	test_msr(full);
	test_ports(full);
	test_memory(full);
	if (!full)
		fuzz();

	/* reading is all that one gets through a descriptor for reading */
	other = fd;
	fd = open("/dev/lsw-hw", O_RDONLY | O_CLOEXEC);
	CHECK(fd >= 0);
	CHECK(!hw_read(LSW_HW_MSR, 0x10, 8, NULL));
	CHECK(hw_write(LSW_HW_PORT, 0xcf8, 4, 0) == EBADF);
	CHECK(map_error(0xf0000, 4096, PROT_READ | PROT_WRITE, MAP_SHARED) == EACCES);
	close(fd);
	close(other);
done:
	printf("%s hw=%s: %d checks, %d failures\n", failures ? "FAIL" : "PASS", level, checks, failures);
	return !!failures;
}
