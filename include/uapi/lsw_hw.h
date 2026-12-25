/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * /dev/lsw-hw: access to hardware for Windows drivers that run in user space.
 *
 * The device only exists if the module was loaded with hw=sensors or hw=full,
 * and only root can open it until the administrator changes its permissions.
 */
#ifndef _UAPI_LSW_HW_H
#define _UAPI_LSW_HW_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define LSW_HW_ABI_VERSION	1

/* lsw_hw_info.level */
#define LSW_HW_SENSORS		1	/* read what tells clocks and temperatures */
#define LSW_HW_FULL		2	/* everything but RAM, DMA and kernel registers */

struct lsw_hw_info {
	__u32 version;
	__u32 level;
};

/* lsw_hw_access.space */
#define LSW_HW_PORT		0	/* I/O ports; size 1, 2 or 4 */
#define LSW_HW_PCI		1	/* PCI configuration space; size 1, 2 or 4 */
#define LSW_HW_MSR		2	/* model specific registers; size 8 */

/* lsw_hw_access.address for LSW_HW_PCI, as in PCI Express ECAM */
#define LSW_HW_PCI_ADDRESS(domain, bus, dev, fn, offset) \
	((__u64)(domain) << 28 | (__u64)(bus) << 20 | (__u64)(dev) << 15 | \
	 (__u64)(fn) << 12 | (offset))

struct lsw_hw_access {
	__u64 address;
	__u64 value;
	__u32 cpu;		/* for LSW_HW_MSR */
	__u16 space;
	__u8  size;		/* in bytes */
	__u8  write;
};

#define LSW_HW_IOC_INFO		_IOR('H', 0xf0, struct lsw_hw_info)
#define LSW_HW_IOC_ACCESS	_IOWR('H', 0xf1, struct lsw_hw_access)

/*
 * mmap() maps device memory (LSW_HW_FULL only); the offset is the physical
 * address.  RAM and the registers of devices that do DMA are refused.
 */

#endif /* _UAPI_LSW_HW_H */
