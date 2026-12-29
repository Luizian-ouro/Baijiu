// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hardware access for Windows drivers.
 *
 * Windows drivers run in user space.  Those of tuning and monitoring tools want
 * ports, PCI configuration space, model specific registers and device memory.
 * This is what they get, if the administrator wants them to:
 *
 *   hw=off      nothing, there is no device (default)
 *   hw=sensors  read clocks and temperatures from the processor, and what sysfs
 *               shows everybody about PCI devices
 *   hw=full     read and write anything but RAM
 *
 * Whoever can open the device with hw=full can wreck the machine, and take it
 * over with some effort, for example through the firmware.  The checks here only
 * take away the direct ways, and keep accidents from happening where the kernel
 * uses the same registers.
 *
 * Devices that can write to RAM are out of bounds.  Windows drivers do not know
 * the physical addresses of their memory here, and would have the device write
 * to that of somebody else.
 */
#include <linux/acpi.h>
#include <linux/efi.h>
#include <linux/fs.h>
#include <linux/ioport.h>
#include <linux/mc146818rtc.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>

#include <asm/e820/api.h>
#include <asm/msr.h>
#include <asm/processor.h>

#include "../include/uapi/lsw_hw.h"
#include "lsw.h"

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 16, 0)
#define rdmsrq_safe_on_cpu	rdmsrl_safe_on_cpu
#define wrmsrq_safe_on_cpu	wrmsrl_safe_on_cpu
#endif

static char *hw = "off";
module_param(hw, charp, 0444);
MODULE_PARM_DESC(hw, "hardware access for Windows drivers: off, sensors or full");

static unsigned int hw_level;

/*
 * Some registers are reached through an index register.  The kernel uses the
 * same ones under a lock of its own, so remember the index instead of setting it.
 */
struct lsw_hw_file {
	u32 pci_index;		/* port 0xcf8 */
	u8 cmos_index;		/* port 0x70 */
};

/* ---- model specific registers ------------------------------------- */

struct msr_range {
	u32 first, last;
};

static bool msr_in(u32 msr, const struct msr_range *ranges, unsigned int count)
{
	while (count--)
		if (msr >= ranges[count].first && msr <= ranges[count].last)
			return true;
	return false;
}

/*
 * Clocks, temperatures and limits.  Not the energy counters: they give away what
 * other programs compute, which is why only root can read them from Linux.
 */
static const struct msr_range sensor_msrs[] = {
	{ 0x00000010, 0x00000010 },	/* TSC */
	{ 0x00000017, 0x00000017 },	/* PLATFORM_ID */
	{ 0x0000002a, 0x0000002a },	/* EBL_CR_POWERON: bus ratio */
	{ 0x0000008b, 0x0000008b },	/* microcode revision */
	{ 0x000000cd, 0x000000ce },	/* FSB_FREQ, PLATFORM_INFO */
	{ 0x000000e7, 0x000000e8 },	/* MPERF, APERF */
	{ 0x00000198, 0x0000019a },	/* PERF_STATUS, PERF_CTL, CLOCK_MODULATION */
	{ 0x0000019c, 0x0000019c },	/* THERM_STATUS */
	{ 0x000001a0, 0x000001a0 },	/* MISC_ENABLE */
	{ 0x000001a2, 0x000001a2 },	/* TEMPERATURE_TARGET */
	{ 0x000001ad, 0x000001af },	/* TURBO_RATIO_LIMIT */
	{ 0x000001b0, 0x000001b1 },	/* ENERGY_PERF_BIAS, PACKAGE_THERM_STATUS */
	{ 0x00000606, 0x00000606 },	/* RAPL_POWER_UNIT */
	{ 0x00000610, 0x00000610 },	/* PKG_POWER_LIMIT */
	{ 0x00000614, 0x00000614 },	/* PKG_POWER_INFO */
	{ 0x00000620, 0x00000621 },	/* UNCORE_RATIO_LIMIT, UNCORE_PERF_STATUS */
	{ 0x0000064f, 0x00000650 },	/* PERF_LIMIT_REASONS, SECONDARY_TURBO_RATIO_LIMIT */
	{ 0x00000690, 0x00000690 },	/* PERF_LIMIT_REASONS of older processors */
	{ 0x000006b0, 0x000006b1 },	/* the same for graphics and ring */
	{ 0x00000770, 0x00000777 },	/* HWP */
	{ 0xc0010015, 0xc0010015 },	/* HWCR */
	{ 0xc0010061, 0xc0010071 },	/* P-states, COFVID_STATUS */
	{ 0xc0010293, 0xc0010293 },	/* HW_PSTATE_STATUS */
	{ 0xc0010299, 0xc0010299 },	/* RAPL_PWR_UNIT */
};

/*
 * Never: with these one can run code in the kernel or in the hypervisor, or
 * learn where the kernel is.
 */
static const struct msr_range kernel_msrs[] = {
	{ 0x00000011, 0x00000012 },	/* KVM: writes to any address of a guest */
	{ 0x0000001b, 0x0000001b },	/* APIC_BASE */
	{ 0x0000003a, 0x0000003b },	/* FEATURE_CONTROL, TSC_ADJUST */
	{ 0x00000040, 0x00000049 },	/* last branches, SPEC_CTRL, PRED_CMD */
	{ 0x00000060, 0x0000006f },	/* last branches */
	{ 0x00000079, 0x00000079 },	/* microcode update */
	{ 0x0000009b, 0x0000009e },	/* SMM */
	{ 0x0000010b, 0x0000010b },	/* FLUSH_CMD */
	{ 0x00000122, 0x00000123 },	/* TSX_CTRL, MCU_OPT_CTRL */
	{ 0x00000174, 0x00000176 },	/* SYSENTER */
	{ 0x000001cc, 0x000001d4 },	/* FRED: where the kernel handles events */
	{ 0x000001d9, 0x000001de },	/* DEBUGCTL, last branches */
	{ 0x000001f2, 0x000001f3 },	/* SMRR */
	{ 0x00000200, 0x0000027f },	/* MTRRs, PAT */
	{ 0x000002ff, 0x000002ff },	/* MTRR_DEF_TYPE */
	{ 0x000003f1, 0x000003f5 },	/* PEBS: writes to RAM */
	{ 0x00000400, 0x0000047f },	/* machine check */
	{ 0x00000480, 0x00000493 },	/* VMX */
	{ 0x00000560, 0x0000058b },	/* processor trace: writes to RAM */
	{ 0x00000600, 0x00000600 },	/* DS_AREA: likewise */
	{ 0x00000680, 0x0000068f },	/* last branches */
	{ 0x00000691, 0x000006af },	/* CET */
	{ 0x000006b2, 0x000006ff },	/* last branches */
	{ 0x00000800, 0x000008ff },	/* x2APIC */
	{ 0x00000985, 0x0000098a },	/* user interrupts: likewise */
	{ 0x00000d90, 0x00000dff },	/* BNDCFGS, XSS, last branches */
	{ 0x00001200, 0x000016ff },	/* last branches */
	{ 0x000017d0, 0x000017d4 },	/* hardware feedback: writes to RAM */
	{ 0x40000000, 0x4fffffff },	/* hypervisors: some take addresses in RAM */
	{ 0xc0000080, 0xc0000084 },	/* EFER, STAR, LSTAR, CSTAR, FMASK */
	{ 0xc0000100, 0xc0000103 },	/* FS_BASE, GS_BASE, KERNEL_GS_BASE, TSC_AUX */
	{ 0xc000010e, 0xc000010f },	/* last branches */
	{ 0xc0000400, 0xc000040f },	/* machine check */
	{ 0xc0002000, 0xc0002fff },	/* machine check */
	{ 0xc0010010, 0xc0010010 },	/* SYSCFG */
	{ 0xc0010016, 0xc001001d },	/* IORRs, TOP_MEM */
	{ 0xc0010020, 0xc0010020 },	/* microcode update */
	{ 0xc0010058, 0xc0010058 },	/* MMIO_CONF_BASE */
	{ 0xc0010111, 0xc001011b },	/* SMM, SVM */
	{ 0xc0010130, 0xc001013f },	/* SEV */
	{ 0xc0010300, 0xc001031f },	/* last branches */
	{ 0xc0011030, 0xc001103d },	/* IBS: gives kernel addresses */
};

static long access_msr(struct lsw_hw_access *a)
{
	u64 value = 0;
	int ret;

	if (a->size != 8 || a->address > U32_MAX)
		return -EINVAL;
	if (msr_in(a->address, kernel_msrs, ARRAY_SIZE(kernel_msrs)))
		return -EPERM;
	if (hw_level < LSW_HW_FULL &&
	    (a->write || !msr_in(a->address, sensor_msrs, ARRAY_SIZE(sensor_msrs))))
		return -EPERM;
	if (a->cpu >= nr_cpu_ids || !cpu_online(a->cpu))
		return -ENXIO;

	if (a->write) {
		ret = security_locked_down(LOCKDOWN_MSR);
		if (ret)
			return ret;
		/* like the kernel's own msr driver */
		add_taint(TAINT_CPU_OUT_OF_SPEC, LOCKDEP_STILL_OK);
		return wrmsrq_safe_on_cpu(a->cpu, a->address, a->value);
	}
	ret = rdmsrq_safe_on_cpu(a->cpu, a->address, &value);
	a->value = value;
	return ret;
}

/* ---- PCI configuration space --------------------------------------- */

static bool pci_does_dma(struct pci_dev *dev)
{
	u16 command;

	/* the processor's side of the bus; monitoring tools need its registers */
	if (dev->class >> 8 == PCI_CLASS_BRIDGE_HOST)
		return false;
	/* a device that sleeps may have forgotten it */
	return dev->is_busmaster || pci_read_config_word(dev, PCI_COMMAND, &command) ||
	       command & PCI_COMMAND_MASTER;
}

/* Do the registers from @start to @end belong to a device that does DMA? */
static bool dma_registers(u64 start, u64 end, unsigned long type)
{
	struct pci_dev *dev = NULL;
	struct resource *res;
	int i;

	for_each_pci_dev(dev) {
		for (i = 0; i <= PCI_ROM_RESOURCE; i++) {
			res = &dev->resource[i];
			if (resource_type(res) != type || !resource_size(res) ||
			    res->start >= end || res->end < start)
				continue;
			if (pci_does_dma(dev)) {
				pci_dev_put(dev);
				return true;
			}
			break;
		}
	}
	return false;
}

static long access_pci(struct lsw_hw_access *a)
{
	unsigned int offset = a->address & 0xfff, bus = a->address >> 20 & 0xff;
	unsigned int devfn = a->address >> 12 & 0xff;
	u64 domain = a->address >> 28;
	struct pci_dev *dev;
	int ret;
	u32 v32;
	u16 v16;
	u8 v8;

	if ((a->size != 1 && a->size != 2 && a->size != 4) ||
	    offset & (a->size - 1) || domain > INT_MAX)
		return -EINVAL;
	if (a->write) {
		if (hw_level < LSW_HW_FULL)
			return -EPERM;
		ret = security_locked_down(LOCKDOWN_PCI_ACCESS);
		if (ret)
			return ret;
	}

	dev = pci_get_domain_bus_and_slot(domain, bus, devfn);
	if (!dev)
		return -ENODEV;
	if (offset + a->size > dev->cfg_size) {
		ret = -EINVAL;
	} else if (hw_level < LSW_HW_FULL && offset + a->size > 64) {
		/* some devices do not survive being read beyond the header */
		ret = -EPERM;
	} else if (a->write && (pci_does_dma(dev) ||
				(offset == PCI_COMMAND && a->value & PCI_COMMAND_MASTER))) {
		ret = -EPERM;
	} else if (a->write) {
		if (a->size == 1)
			ret = pci_user_write_config_byte(dev, offset, a->value);
		else if (a->size == 2)
			ret = pci_user_write_config_word(dev, offset, a->value);
		else
			ret = pci_user_write_config_dword(dev, offset, a->value);
	} else if (a->size == 1) {
		ret = pci_user_read_config_byte(dev, offset, &v8);
		a->value = v8;
	} else if (a->size == 2) {
		ret = pci_user_read_config_word(dev, offset, &v16);
		a->value = v16;
	} else {
		ret = pci_user_read_config_dword(dev, offset, &v32);
		a->value = v32;
	}
	pci_dev_put(dev);
	return ret;
}

/* ---- ports --------------------------------------------------------- */

/* PCI configuration space the old way: index in 0xcf8, data in 0xcfc-0xcff */
static long access_pci_port(struct lsw_hw_file *file, struct lsw_hw_access *a)
{
	struct lsw_hw_access pci = {
		.address = file->pci_index & 0xfffffc,
		.value = a->value, .size = a->size, .write = a->write,
	};
	long ret;

	if (a->address < 0xcfc) {
		if (a->address != 0xcf8 || a->size != 4)
			return -EPERM;	/* 0xcf9 resets the machine */
		if (a->write)
			file->pci_index = a->value;
		else
			a->value = file->pci_index;
		return 0;
	}
	/* bits 8-23 are bus, device and function, 24-27 more of the offset (AMD) */
	pci.address = (u64)(file->pci_index & 0xffff00) << 4 |
		      (file->pci_index >> 16 & 0xf00) |
		      (file->pci_index & 0xfc) | (a->address & 3);
	ret = -ENODEV;
	if (file->pci_index >> 31)
		ret = access_pci(&pci);
	if (ret == -ENODEV && !a->write) {
		a->value = 0xffffffffu >> (32 - 8 * a->size);
		return 0;
	}
	a->value = pci.value;
	return ret;
}

static long access_cmos_port(struct lsw_hw_file *file, struct lsw_hw_access *a)
{
	unsigned long flags;

	if (a->size != 1)
		return -EPERM;
	if (a->address == 0x70) {
		if (a->write)
			file->cmos_index = a->value & 0x7f;
		else
			a->value = file->cmos_index;
		return 0;
	}
	spin_lock_irqsave(&rtc_lock, flags);
	if (a->write)
		CMOS_WRITE(a->value, file->cmos_index);
	else
		a->value = CMOS_READ(file->cmos_index);
	spin_unlock_irqrestore(&rtc_lock, flags);
	return 0;
}

static bool overlaps(const struct lsw_hw_access *a, unsigned int first, unsigned int last)
{
	return a->address <= last && a->address + a->size > first;
}

static long access_port(struct lsw_hw_file *file, struct lsw_hw_access *a)
{
	int ret;

	if ((a->size != 1 && a->size != 2 && a->size != 4) ||
	    a->address + a->size > 0x10000 || a->address > 0xffff)
		return -EINVAL;
	if (overlaps(a, 0xcf8, 0xcff)) {
		if (a->address + a->size > 0xd00 || a->address < 0xcf8)
			return -EPERM;
		return access_pci_port(file, a);
	}
	if (hw_level < LSW_HW_FULL)
		return -EPERM;
	ret = security_locked_down(LOCKDOWN_IOPORT);
	if (ret)
		return ret;
	if (overlaps(a, 0x70, 0x71))
		return access_cmos_port(file, a);

	if (a->write) {
		/* interrupt controllers, timer, and DMA, which writes to RAM */
		if (overlaps(a, 0x00, 0x43) &&
		    (a->address < 0x2e || a->address + a->size > 0x30))
			return -EPERM;
		if (overlaps(a, 0x81, 0x8f) || overlaps(a, 0xa0, 0xa1) ||
		    overlaps(a, 0xc0, 0xdf) || overlaps(a, 0x4d0, 0x4d1))
			return -EPERM;
		if (dma_registers(a->address, a->address + a->size, IORESOURCE_IO))
			return -EPERM;
	}

	switch (a->size | a->write << 4) {
	case 0x01: a->value = inb(a->address); break;
	case 0x02: a->value = inw(a->address); break;
	case 0x04: a->value = inl(a->address); break;
	case 0x11: outb(a->value, a->address); break;
	case 0x12: outw(a->value, a->address); break;
	case 0x14: outl(a->value, a->address); break;
	}
	return 0;
}

/* ---- device -------------------------------------------------------- */

static long lsw_hw_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct lsw_hw_info info = { LSW_HW_ABI_VERSION, hw_level };
	void __user *user = (void __user *)arg;
	struct lsw_hw_access a;
	long ret;

	switch (cmd) {
	case LSW_HW_IOC_INFO:
		return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
	case LSW_HW_IOC_ACCESS:
		if (copy_from_user(&a, user, sizeof(a)))
			return -EFAULT;
		if (a.write > 1)
			return -EINVAL;
		if (a.write && !(filp->f_mode & FMODE_WRITE))
			return -EBADF;
		switch (a.space) {
		case LSW_HW_PORT:
			ret = access_port(filp->private_data, &a);
			break;
		case LSW_HW_PCI:
			ret = access_pci(&a);
			break;
		case LSW_HW_MSR:
			ret = access_msr(&a);
			break;
		default:
			return -EINVAL;
		}
		if (!ret && !a.write && copy_to_user(user, &a, sizeof(a)))
			return -EFAULT;
		return ret;
	default:
		return -ENOTTY;
	}
}

#define ACPI_ENTRIES(table)	((void *)(table) + sizeof(*(table)))
#define ACPI_HAS(table, entry)	((void *)((entry) + 1) <= (void *)(table) + (table)->header.length)

/*
 * Configuration space in memory: with it, one can turn on DMA.  Machines that
 * do not have the table do not have it, either.
 */
static bool overlaps_pci_config(u64 start, u64 end)
{
	struct acpi_mcfg_allocation *entry;
	struct acpi_table_mcfg *table;
	bool ret = false;

	if (ACPI_FAILURE(acpi_get_table(ACPI_SIG_MCFG, 0, (struct acpi_table_header **)&table)))
		return false;
	for (entry = ACPI_ENTRIES(table); ACPI_HAS(table, entry) && !ret; entry++)
		ret = start < entry->address + ((entry->end_bus_number + 1ULL) << 20) &&
		      end > entry->address + ((u64)entry->start_bus_number << 20);
	acpi_put_table(&table->header);
	return ret;
}

/* IOMMUs decide what devices can write to. */
static bool overlaps_iommu(u64 start, u64 end)
{
	struct acpi_table_dmar *dmar;
	struct acpi_table_ivrs *ivrs;
	bool ret = false;

	if (ACPI_SUCCESS(acpi_get_table(ACPI_SIG_DMAR, 0, (struct acpi_table_header **)&dmar))) {
		struct acpi_dmar_header *entry = ACPI_ENTRIES(dmar);

		for (; ACPI_HAS(dmar, entry) && entry->length && !ret;
		     entry = (void *)entry + entry->length) {
			struct acpi_dmar_hardware_unit *unit = (void *)entry;

			if (entry->type == ACPI_DMAR_TYPE_HARDWARE_UNIT && ACPI_HAS(dmar, unit))
				ret = start < unit->address + SZ_64K && end > unit->address;
		}
		acpi_put_table(&dmar->header);
	}
	if (!ret &&
	    ACPI_SUCCESS(acpi_get_table(ACPI_SIG_IVRS, 0, (struct acpi_table_header **)&ivrs))) {
		struct acpi_ivrs_header *entry = ACPI_ENTRIES(ivrs);

		for (; ACPI_HAS(ivrs, entry) && entry->length && !ret;
		     entry = (void *)entry + entry->length) {
			struct acpi_ivrs_hardware_10 *unit = (void *)entry;

			/* 0x10, 0x11 and 0x40 start in the same way */
			if ((entry->type & 0xfe) == ACPI_IVRS_TYPE_HARDWARE1 ||
			    entry->type == ACPI_IVRS_TYPE_HARDWARE3)
				ret = ACPI_HAS(ivrs, unit) &&
				      start < unit->base_address + SZ_512K &&
				      end > unit->base_address;
		}
		acpi_put_table(&ivrs->header);
	}
	return ret;
}

/* Is there something between @start and @end that is not for drivers? */
static bool mmio_forbidden(u64 start, u64 end)
{
	/* interrupt controllers: they can make other processors run anything */
	if (start < 0xfec01000 && end > 0xfec00000)
		return true;
	if (start < 0xfef00000 && end > 0xfee00000)
		return true;
	/* HPET: its interrupts are writes to any address */
	if (start < 0xfed04000 && end > 0xfed00000)
		return true;
	if (overlaps_pci_config(start, end) || overlaps_iommu(start, end))
		return true;
	return region_intersects(start, end - start, IORESOURCE_SYSTEM_RAM,
				 IORES_DESC_NONE) != REGION_DISJOINT ||
	       region_intersects(start, end - start, IORESOURCE_MEM,
				 IORES_DESC_PERSISTENT_MEMORY) != REGION_DISJOINT ||
	       dma_registers(start, end, IORESOURCE_MEM);
}

/*
 * Tables and code of the firmware, which the kernel interprets or calls.  It
 * isn't RAM for Linux, and drivers look for tables there, so only writing is out
 * of the question.
 */
static bool mmio_read_only(u64 start, u64 end)
{
	efi_memory_desc_t *md;

	if (e820__mapped_any(start, end, E820_TYPE_ACPI) ||
	    e820__mapped_any(start, end, E820_TYPE_NVS))
		return true;
	if (!efi_enabled(EFI_MEMMAP))
		return false;
	for_each_efi_memory_desc(md)
		if ((md->type == EFI_RUNTIME_SERVICES_CODE ||
		     md->type == EFI_RUNTIME_SERVICES_DATA) &&
		    start < md->phys_addr + (md->num_pages << EFI_PAGE_SHIFT) &&
		    end > md->phys_addr)
			return true;
	return false;
}

static int lsw_hw_mmap(struct file *filp, struct vm_area_struct *vma)
{
	u64 start = (u64)vma->vm_pgoff << PAGE_SHIFT;
	u64 end = start + (vma->vm_end - vma->vm_start);
	int ret;

	if (hw_level < LSW_HW_FULL)
		return -EPERM;
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	if (end < start || end > 1ULL << boot_cpu_data.x86_phys_bits ||
	    vma->vm_pgoff > PHYS_PFN(U64_MAX))
		return -EINVAL;
	ret = security_locked_down(LOCKDOWN_DEV_MEM);
	if (ret)
		return ret;
	if (mmio_forbidden(start, end))
		return -EPERM;
	if (mmio_read_only(start, end)) {
		if (vma->vm_flags & VM_WRITE)
			return -EPERM;
		vm_flags_clear(vma, VM_MAYWRITE);
	}

	vm_flags_mod(vma, VM_DONTCOPY, VM_MAYEXEC);
	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	return io_remap_pfn_range(vma, vma->vm_start, vma->vm_pgoff,
				  vma->vm_end - vma->vm_start, vma->vm_page_prot);
}

/*
 * Whoever has the permission to open the file may use it: driver hosts don't
 * run as root.  Until the administrator changes that, only root can.
 */
static int lsw_hw_open(struct inode *inode, struct file *filp)
{
	struct lsw_hw_file *file = kzalloc(sizeof(*file), GFP_KERNEL_ACCOUNT);

	if (!file)
		return -ENOMEM;
	filp->private_data = file;
	if (hw_level == LSW_HW_FULL)
		pr_notice_ratelimited("%s (pid %d, uid %u) has full hardware access\n",
				      current->comm, task_tgid_vnr(current),
				      from_kuid(&init_user_ns, current_uid()));
	return 0;
}

static int lsw_hw_release(struct inode *inode, struct file *filp)
{
	kfree(filp->private_data);
	return 0;
}

static const struct file_operations lsw_hw_fops = {
	.owner		= THIS_MODULE,
	.open		= lsw_hw_open,
	.release	= lsw_hw_release,
	.unlocked_ioctl	= lsw_hw_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.mmap		= lsw_hw_mmap,
};

static struct miscdevice lsw_hw_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "lsw-hw",
	.fops	= &lsw_hw_fops,
	.mode	= 0600,
};

int __init lsw_hw_parse(void)
{
	if (!strcmp(hw, "sensors"))
		hw_level = LSW_HW_SENSORS;
	else if (!strcmp(hw, "full"))
		hw_level = LSW_HW_FULL;
	else if (strcmp(hw, "off")) {
		pr_err("hw=%s: must be off, sensors or full\n", hw);
		return -EINVAL;
	}
	return 0;
}

void __init lsw_hw_init(void)
{
	int ret;

	if (!hw_level)
		return;

	BUILD_BUG_ON(sizeof(struct lsw_hw_access) != 24);
	ret = misc_register(&lsw_hw_misc);
	if (ret) {
		pr_err("cannot register /dev/lsw-hw (%d)\n", ret);
		hw_level = 0;
		return;
	}
	pr_info("hardware access for Windows drivers: %s\n", hw);
}

void lsw_hw_exit(void)
{
	if (hw_level)
		misc_deregister(&lsw_hw_misc);
}
