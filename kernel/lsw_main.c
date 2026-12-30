// SPDX-License-Identifier: GPL-2.0-only
/*
 * lsw_main.c - device node, instances and the shared state arena
 */
#include <linux/compat.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "lsw.h"

static bool ntsync_node;
module_param(ntsync_node, bool, 0444);
MODULE_PARM_DESC(ntsync_node,
		 "also provide /dev/ntsync, for kernels without the ntsync driver");

static unsigned int max_user_mb;
module_param(max_user_mb, uint, 0644);
MODULE_PARM_DESC(max_user_mb,
		 "memory for queues and shared pages per user in MB (default: 1/8 of all)");

/* ---- accounting --------------------------------------------------- */

/*
 * A file descriptor is enough to queue any number of packets, and the OOM
 * killer wouldn't know whose they are.  So there is a limit for each user, as
 * there is for what epoll watches.
 */
static LIST_HEAD(users);
static DEFINE_MUTEX(users_lock);

#define CHARGE_BATCH	(256 << 10)

struct lsw_user *lsw_user_get(void)
{
	struct lsw_user *user;

	mutex_lock(&users_lock);
	list_for_each_entry(user, &users, node)
		if (uid_eq(user->uid, current_uid())) {
			refcount_inc(&user->ref);
			goto out;
		}
	user = kzalloc(sizeof(*user), GFP_KERNEL_ACCOUNT);
	if (!user)
		goto out;
	if (percpu_counter_init(&user->bytes, 0, GFP_KERNEL_ACCOUNT)) {
		kfree(user);
		user = NULL;
		goto out;
	}
	refcount_set(&user->ref, 1);
	user->uid = current_uid();
	list_add(&user->node, &users);
out:
	mutex_unlock(&users_lock);
	return user;
}

void lsw_user_put(struct lsw_user *user)
{
	if (!refcount_dec_and_mutex_lock(&user->ref, &users_lock))
		return;
	list_del(&user->node);
	mutex_unlock(&users_lock);
	WARN_ON_ONCE(percpu_counter_sum(&user->bytes));
	percpu_counter_destroy(&user->bytes);
	kfree(user);
}

/*
 * With @force, this only counts.  Otherwise the limit is what the user may hold
 * at once, so the charge is refused when it would take them past it.
 *
 * Reading the counter is a plain load of the part that has been added up, which
 * lags behind by up to a batch for each processor; the sum over all of them is
 * taken only when the limit is that close, because that is what every wait
 * packet would pay for otherwise.
 */
bool lsw_charge(struct lsw_user *user, size_t size, bool force)
{
	unsigned int mb = READ_ONCE(max_user_mb);
	s64 limit = mb ? (s64)mb << 20 : (s64)(totalram_pages() / 8) << PAGE_SHIFT;
	s64 amount = size;

	if (!force) {
		s64 slack = (s64)CHARGE_BATCH * num_online_cpus();

		if (percpu_counter_read(&user->bytes) + amount + slack > limit &&
		    percpu_counter_sum(&user->bytes) + amount > limit)
			return false;
	}
	percpu_counter_add_batch(&user->bytes, amount, CHARGE_BATCH);
	return true;
}

void lsw_uncharge(struct lsw_user *user, size_t size)
{
	percpu_counter_add_batch(&user->bytes, -(s64)size, CHARGE_BATCH);
}

/* ---- arena -------------------------------------------------------- */

static struct page *arena_page(struct lsw_inst *inst, unsigned int index)
{
	/* these pair with the releases in arena_add_page() */
	struct page **chunk = smp_load_acquire(&inst->arena[index / LSW_CHUNK_PAGES]);

	return chunk ? smp_load_acquire(&chunk[index % LSW_CHUNK_PAGES]) : NULL;
}

static struct page *arena_add_page(struct lsw_inst *inst, unsigned int index)
{
	struct page **chunk, *page;

	mutex_lock(&inst->arena_lock);
	page = arena_page(inst, index);
	if (page)
		goto out;
	chunk = inst->arena[index / LSW_CHUNK_PAGES];
	if (!chunk) {
		if (!lsw_charge(inst->user, PAGE_SIZE, false))
			goto out;
		chunk = (struct page **)get_zeroed_page(GFP_KERNEL_ACCOUNT);
		if (!chunk) {
			lsw_uncharge(inst->user, PAGE_SIZE);
			goto out;
		}
		smp_store_release(&inst->arena[index / LSW_CHUNK_PAGES], chunk);
	}
	if (!lsw_charge(inst->user, PAGE_SIZE, false))
		goto out;
	page = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
	if (page)
		smp_store_release(&chunk[index % LSW_CHUNK_PAGES], page);
	else
		lsw_uncharge(inst->user, PAGE_SIZE);
out:
	mutex_unlock(&inst->arena_lock);
	return page;
}

static void arena_free(struct lsw_inst *inst)
{
	unsigned int i, j;

	for (i = 0; i < LSW_ARENA_CHUNKS; i++) {
		struct page **chunk = inst->arena[i];

		if (!chunk)
			continue;
		for (j = 0; j < LSW_CHUNK_PAGES; j++) {
			if (!chunk[j])
				continue;
			put_page(chunk[j]);
			lsw_uncharge(inst->user, PAGE_SIZE);
		}
		free_page((unsigned long)chunk);
		lsw_uncharge(inst->user, PAGE_SIZE);
	}
}

/* Give @obj a word in the shared arena.  Failure is not fatal for callers. */
int lsw_slot_alloc(struct lsw_inst *inst, struct lsw_obj *obj)
{
	struct lsw_slot *slot;
	struct page *page;
	int id;

	id = ida_alloc_max(&inst->slots, LSW_MAX_SLOTS - 1, GFP_KERNEL);
	if (id < 0)
		return id;

	page = arena_page(inst, id / LSW_SLOTS_PER_PAGE);
	if (!page)
		page = arena_add_page(inst, id / LSW_SLOTS_PER_PAGE);
	if (!page) {
		ida_free(&inst->slots, id);
		return -ENOMEM;
	}

	slot = (struct lsw_slot *)page_address(page) + id % LSW_SLOTS_PER_PAGE;
	WRITE_ONCE(slot->id, atomic64_inc_return(&inst->last_id));
	obj->slot = id;
	obj->state = (atomic64_t *)&slot->state;
	return 0;
}

void lsw_slot_free(struct lsw_inst *inst, struct lsw_obj *obj)
{
	if (obj->slot == LSW_NO_SLOT)
		return;
	atomic64_set(obj->state, (s64)LSW_STATE_KERNEL);
	ida_free(&inst->slots, obj->slot);
}

static vm_fault_t lsw_arena_fault(struct vm_fault *vmf)
{
	struct lsw_inst *inst = vmf->vma->vm_private_data;
	struct page *page;

	if (vmf->pgoff >= LSW_ARENA_PAGES)
		return VM_FAULT_SIGBUS;
	page = arena_page(inst, vmf->pgoff);
	if (!page)
		return VM_FAULT_SIGBUS;
	get_page(page);
	vmf->page = page;
	return 0;
}

static const struct vm_operations_struct lsw_arena_vm_ops = {
	.fault = lsw_arena_fault,
};

static int lsw_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (!(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC))
		return -EINVAL;
	if (vma->vm_pgoff + vma_pages(vma) > LSW_ARENA_PAGES)
		return -EINVAL;

	/* The vma pins the file and the file pins the instance. */
	vma->vm_private_data = file->private_data;
	vma->vm_ops = &lsw_arena_vm_ops;
	vm_flags_mod(vma, VM_DONTEXPAND | VM_DONTDUMP, VM_MAYEXEC);
	return 0;
}

/* ---- instances ---------------------------------------------------- */

static void lsw_inst_free(struct kref *ref)
{
	struct lsw_inst *inst = container_of(ref, struct lsw_inst, ref);

	arena_free(inst);
	ida_destroy(&inst->slots);
	lsw_user_put(inst->user);
	kfree(inst);
}

void lsw_inst_get(struct lsw_inst *inst)
{
	kref_get(&inst->ref);
}

void lsw_inst_put(struct lsw_inst *inst)
{
	kref_put(&inst->ref, lsw_inst_free);
}

static int lsw_open(struct inode *inode, struct file *file)
{
	struct lsw_inst *inst;

	inst = kzalloc(sizeof(*inst), GFP_KERNEL_ACCOUNT);
	if (!inst)
		return -ENOMEM;
	inst->user = lsw_user_get();
	if (!inst->user) {
		kfree(inst);
		return -ENOMEM;
	}
	kref_init(&inst->ref);
	spin_lock_init(&inst->all_lock);
	mutex_init(&inst->mutants_lock);
	INIT_LIST_HEAD(&inst->mutants);
	mutex_init(&inst->arena_lock);
	ida_init(&inst->slots);

	file->private_data = inst;
	return nonseekable_open(inode, file);
}

static int lsw_release(struct inode *inode, struct file *file)
{
	lsw_inst_put(file->private_data);
	return 0;
}

static long lsw_get_version(void __user *argp)
{
	struct lsw_version_args args = {
		.abi = LSW_ABI_VERSION,
		.features = LSW_FEAT_ARENA | LSW_FEAT_PORTS | LSW_FEAT_SIGNAL_WAIT |
			    LSW_FEAT_WAIT_PACKETS | LSW_FEAT_CALLS |
			    LSW_FEAT_TIMERS | LSW_FEAT_ABANDON |
			    LSW_FEAT_BIND | LSW_FEAT_CALL_FDS | LSW_FEAT_HANDLES |
			    LSW_FEAT_LATE_CLOSE,
		.arena_size = (u64)LSW_ARENA_PAGES * PAGE_SIZE,
	};

	if (lsw_syscall_available())
		args.features |= LSW_FEAT_SYSCALL;
	return copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0;
}

static long lsw_ioctl(struct file *file, unsigned int cmd, unsigned long parm)
{
	struct lsw_inst *inst = file->private_data;
	void __user *argp = (void __user *)parm;

	switch (cmd) {
	case NTSYNC_IOC_CREATE_SEM:
		return lsw_create_sem(inst, argp);
	case NTSYNC_IOC_CREATE_MUTEX:
		return lsw_create_mutex(inst, argp);
	case NTSYNC_IOC_CREATE_EVENT:
		return lsw_create_event(inst, argp);
	case NTSYNC_IOC_WAIT_ANY:
		return lsw_ntsync_wait(inst, argp, false);
	case NTSYNC_IOC_WAIT_ALL:
		return lsw_ntsync_wait(inst, argp, true);
	case LSW_IOC_VERSION:
		return lsw_get_version(argp);
	case LSW_IOC_WAIT:
		return lsw_wait(inst, argp);
	case LSW_IOC_CREATE_PORT:
		return lsw_create_port(inst);
	case LSW_IOC_CREATE_WAIT_PACKET:
		return lsw_create_wait_packet(inst);
	case LSW_IOC_CREATE_TIMER:
		return lsw_create_timer(inst, argp);
	case LSW_IOC_ABANDON:
		return lsw_abandon(inst, argp);
	case LSW_IOC_CREATE_SERVER:
		return lsw_create_server(inst);
	default:
		return -ENOIOCTLCMD;
	}
}

static const struct file_operations lsw_fops = {
	.owner		= THIS_MODULE,
	.open		= lsw_open,
	.release	= lsw_release,
	.unlocked_ioctl	= lsw_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.mmap		= lsw_mmap,
};

static struct miscdevice lsw_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "lsw",
	.fops	= &lsw_fops,
	.mode	= 0666,
};

static struct miscdevice lsw_ntsync_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "ntsync",
	.fops	= &lsw_fops,
	.mode	= 0666,
};

static int __init lsw_init(void)
{
	int ret;

	BUILD_BUG_ON(sizeof(struct lsw_slot) != 64);
	BUILD_BUG_ON(sizeof(struct lsw_wait_args) != 40);
	BUILD_BUG_ON(sizeof(struct lsw_packet) != 32);
	BUILD_BUG_ON(sizeof(struct lsw_port_remove_args) != 40);
	BUILD_BUG_ON(sizeof(struct lsw_associate_args) != 48);
	BUILD_BUG_ON(sizeof(struct lsw_call_args) != 56);
	BUILD_BUG_ON(offsetof(struct lsw_serve_args, closed) != LSW_SERVE_ARGS_SIZE0);
	BUILD_BUG_ON(sizeof(struct lsw_serve_args) != 80);
	BUILD_BUG_ON(sizeof(struct lsw_closed) != 8);
	BUILD_BUG_ON(sizeof(struct lsw_channel_args) != 16);
	BUILD_BUG_ON(sizeof(struct lsw_handle_args) != 32);

	ret = lsw_hw_parse();
	if (ret)
		return ret;
	ret = lsw_sync_init();
	if (ret)
		return ret;

	/* Optional: without ftrace we simply do not advertise the feature. */
	ret = lsw_syscall_init();
	if (ret)
		pr_info("raw NT syscall redirection unavailable (%d)\n", ret);

	/*
	 * Nothing may fail from here on: the module would go away, whoever has
	 * opened the device in the meantime.
	 */
	ret = misc_register(&lsw_misc);
	if (ret) {
		lsw_syscall_exit();
		lsw_sync_exit();
		return ret;
	}
	if (ntsync_node) {
		ret = misc_register(&lsw_ntsync_misc);
		if (ret) {
			pr_err("cannot register /dev/ntsync (%d); is the ntsync driver loaded?\n",
			       ret);
			ntsync_node = false;
		}
	}
	lsw_hw_init();
	lsw_binfmt_init();

	pr_info("Linux Subsystem for Windows, ABI %d\n", LSW_ABI_VERSION);
	return 0;
}

static void __exit lsw_exit(void)
{
	lsw_binfmt_exit();
	lsw_hw_exit();
	if (ntsync_node)
		misc_deregister(&lsw_ntsync_misc);
	misc_deregister(&lsw_misc);
	lsw_syscall_exit();
	lsw_sync_exit();
}

module_init(lsw_init);
module_exit(lsw_exit);

MODULE_DESCRIPTION("Linux Subsystem for Windows");
MODULE_LICENSE("GPL");
MODULE_ALIAS("devname:lsw");
