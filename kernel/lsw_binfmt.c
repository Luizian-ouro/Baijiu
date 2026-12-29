// SPDX-License-Identifier: GPL-2.0-only
/*
 * lsw_binfmt.c - make PE images executable
 *
 * execve() of a Windows executable or DLL starts the LSW loader on it.  Unlike
 * a binfmt_misc rule for "MZ", this looks at the PE headers, so DOS programs,
 * EFI applications (including kernel images!), drivers and foreign
 * architectures are left to whoever else wants them.
 */
#include <linux/binfmts.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/module.h>
#include <linux/namei.h>
#include <linux/path.h>
#include <linux/string.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

#include "lsw.h"

static char loader[256] = "/usr/bin/lsw";
module_param_string(loader, loader, sizeof(loader), 0644);
MODULE_PARM_DESC(loader, "program that runs PE images");

#define PE_OFFSET_FIELD		0x3c

#define PE_SIGNATURE		0x00004550	/* "PE\0\0" */
#define PE_MACHINE_I386		0x014c
#define PE_MACHINE_AMD64	0x8664
#define PE_FILE_EXECUTABLE	0x0002
#define PE_FILE_DLL		0x2000
#define PE_MAGIC_32		0x010b
#define PE_MAGIC_64		0x020b
#define PE_SUBSYSTEM_GUI	2
#define PE_SUBSYSTEM_CUI	3

/* The leading part of IMAGE_NT_HEADERS, common to both flavours. */
struct pe_header {
	__le32 signature;
	__le16 machine;
	__le16 sections;
	__le32 timestamp;
	__le32 symtab;
	__le32 symcount;
	__le16 opt_size;
	__le16 characteristics;
	__le16 magic;			/* optional header starts here */
	u8 opt[66];
	__le16 subsystem;		/* optional header + 68 */
} __packed;

enum pe_kind { PE_NONE, PE_EXE, PE_DLL };

static enum pe_kind pe_identify(struct linux_binprm *bprm)
{
	struct pe_header hdr;
	u16 machine, flags, subsystem;
	loff_t pos;

	if (bprm->buf[0] != 'M' || bprm->buf[1] != 'Z')
		return PE_NONE;

	pos = get_unaligned_le32(bprm->buf + PE_OFFSET_FIELD);
	if (kernel_read(bprm->file, &hdr, sizeof(hdr), &pos) != sizeof(hdr) ||
	    le32_to_cpu(hdr.signature) != PE_SIGNATURE)
		return PE_NONE;

	flags = le16_to_cpu(hdr.characteristics);
	if (!(flags & PE_FILE_EXECUTABLE))
		return PE_NONE;

	machine = le16_to_cpu(hdr.machine);
	switch (le16_to_cpu(hdr.magic)) {
	case PE_MAGIC_32:
		/* IL-only .NET images say i386 whatever they run on. */
		if (machine != PE_MACHINE_I386)
			return PE_NONE;
		break;
	case PE_MAGIC_64:
		if (machine != PE_MACHINE_AMD64)
			return PE_NONE;
		break;
	default:
		return PE_NONE;
	}

	if (flags & PE_FILE_DLL)
		return PE_DLL;
	subsystem = le16_to_cpu(hdr.subsystem);
	if (subsystem != PE_SUBSYSTEM_GUI && subsystem != PE_SUBSYSTEM_CUI)
		return PE_NONE;
	return PE_EXE;
}

static int push_arg(struct linux_binprm *bprm, const char *arg)
{
	int ret = copy_string_kernel(arg, bprm);

	if (!ret)
		bprm->argc++;
	return ret;
}

/*
 * Turn "prog.exe args..." into "loader --exe prog.exe args..." and restart
 * with the loader, the way binfmt_script does.
 */
static int lsw_load_binary(struct linux_binprm *bprm)
{
	enum pe_kind kind = pe_identify(bprm);
	char path[sizeof(loader)];
	struct path where;
	struct file *file;
	int ret;

	if (kind == PE_NONE)
		return -ENOEXEC;

	/* The loader could not open it any more by the time it runs. */
	if (bprm->interp_flags & BINPRM_FLAGS_PATH_INACCESSIBLE)
		return -ENOENT;

	kernel_param_lock(THIS_MODULE);
	strscpy(path, loader, sizeof(path));
	kernel_param_unlock(THIS_MODULE);
	path[strcspn(path, "\n")] = 0;		/* echo path > .../loader */

	/*
	 * Look for the loader before touching bprm: if it does not exist in
	 * this mount namespace, another handler may still know what to do.  To
	 * open it is the last step, because that can't be undone in the same way
	 * on all versions of Linux: some deny writing to it from then on.
	 */
	ret = kern_path(path, LOOKUP_FOLLOW, &where);
	if (ret)
		return ret == -ENOENT ? -ENOEXEC : ret;
	path_put(&where);

	ret = remove_arg_zero(bprm);
	if (!ret)
		ret = push_arg(bprm, bprm->interp);
	if (!ret)
		ret = push_arg(bprm, kind == PE_DLL ? "--dll" : "--exe");
	if (!ret)
		ret = push_arg(bprm, path);
	if (!ret)
		ret = bprm_change_interp(path, bprm);
	if (ret)
		return ret;
	file = open_exec(path);
	if (IS_ERR(file))
		return PTR_ERR(file);
	bprm->interpreter = file;
	return 0;
}

static struct linux_binfmt lsw_format = {
	.module		= THIS_MODULE,
	.load_binary	= lsw_load_binary,
};

void __init lsw_binfmt_init(void)
{
	/* In front of binfmt_misc, where a generic "MZ" rule may live. */
	insert_binfmt(&lsw_format);
}

void lsw_binfmt_exit(void)
{
	unregister_binfmt(&lsw_format);
}
