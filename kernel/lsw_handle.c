// SPDX-License-Identifier: GPL-2.0-only
/*
 * Handles that only exist here, until the server has to know about them.
 *
 * Most events, semaphores and mutexes have no name and are never used by
 * anybody but the process that made them.  So the client creates and closes
 * them on its own.  The table that says what its handles stand for is shared
 * with the server, which looks here when it is asked about a handle that it
 * has never heard of, and takes the object over.  From then on the handle is
 * the server's: all that remains here is that its number is in use.
 *
 * An entry is a file, of which the table has a reference, or one of the values
 * below.  All changes are made with the lock of the xarray held.
 *
 * What is in a table can't refer to it: these objects don't hold other files.
 *
 * Apart from that, a table says which handles, be they the server's or in here,
 * the client can close without waiting for the server.  lsw_call.c knows more.
 */
#include <linux/bitmap.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/xarray.h>

#include "lsw.h"

#define ENTRY_TAKEN	xa_mk_value(1)
#define ENTRY_RESERVED	xa_mk_value(2)
#define ENTRY_IS_FILE	XA_MARK_1

/*
 * These objects don't need a file descriptor to stay, and reserved entries may
 * be far apart from each other and need memory for all levels of the array.
 */
#define COST		1024
#define COST_TAKEN	16	/* the rest is up to the server */

struct lsw_handles {
	struct kref ref;
	struct lsw_inst *inst;
	struct xarray entries;
	bool dead;
	u32 count[LSW_OBJ_EVENT + 1];	/* of files, by type */
	u32 id;				/* the server's name for the table */
	DECLARE_BITMAP(late, LSW_MAX_LATE);
};

static size_t entry_cost(void *entry)
{
	return entry == ENTRY_TAKEN ? COST_TAKEN : COST;
}

static struct lsw_obj *entry_obj(struct file *file)
{
	return file->private_data;
}

/* Remove an entry; what it has referred to is the caller's then. */
static void erase_entry(struct lsw_handles *h, u32 index, void *entry)
{
	lockdep_assert_held(&h->entries.xa_lock);
	__xa_erase(&h->entries, index);
	if (!xa_is_value(entry))
		h->count[entry_obj(entry)->type]--;
	lsw_uncharge(h->inst->user, entry_cost(entry));
}

struct lsw_handles *lsw_handles_alloc(struct lsw_inst *inst)
{
	struct lsw_handles *h;

	if (!lsw_charge(inst->user, sizeof(*h), false))
		return NULL;
	h = kzalloc(sizeof(*h), GFP_KERNEL_ACCOUNT);
	if (!h) {
		lsw_uncharge(inst->user, sizeof(*h));
		return NULL;
	}
	kref_init(&h->ref);
	xa_init_flags(&h->entries, XA_FLAGS_ALLOC | XA_FLAGS_ACCOUNT);
	lsw_inst_get(inst);
	h->inst = inst;
	return h;
}

/* The process is gone, or the server doesn't want it to have such handles. */
void lsw_handles_destroy(struct lsw_handles *h)
{
	unsigned long index;
	void *entry;

	xa_lock(&h->entries);
	WRITE_ONCE(h->dead, true);
	xa_unlock(&h->entries);

	xa_for_each(&h->entries, index, entry) {
		xa_lock(&h->entries);
		entry = xa_load(&h->entries, index);
		if (entry)
			erase_entry(h, index, entry);
		xa_unlock(&h->entries);
		if (entry && !xa_is_value(entry))
			fput(entry);
		cond_resched();
	}
	lsw_handles_put(h);
}

static void handles_free(struct kref *ref)
{
	struct lsw_handles *h = container_of(ref, struct lsw_handles, ref);

	xa_destroy(&h->entries);
	lsw_uncharge(h->inst->user, sizeof(*h));
	lsw_inst_put(h->inst);
	kfree(h);
}

void lsw_handles_get(struct lsw_handles *h)
{
	kref_get(&h->ref);
}

void lsw_handles_put(struct lsw_handles *h)
{
	kref_put(&h->ref, handles_free);
}

void lsw_handles_set_id(struct lsw_handles *h, u32 id)
{
	h->id = id;
}

u32 lsw_handles_id(struct lsw_handles *h)
{
	return h->id;
}

/* ---- for the client ----------------------------------------------- */

long lsw_handle_create(struct lsw_handles *h, void __user *argp)
{
	struct lsw_handle_args args;
	struct lsw_obj *obj;
	struct file *file;
	int fd, ret;
	u32 index;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (!lsw_charge(h->inst->user, COST, false))
		return -ENOMEM;
	file = lsw_create_obj(h->inst, args.type, args.count, args.param);
	if (IS_ERR(file)) {
		ret = PTR_ERR(file);
		goto err_uncharge;
	}
	obj = entry_obj(file);
	obj->access = args.access;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		ret = fd;
		goto err_file;
	}
	/* without a file, nobody can do anything with the entry yet */
	ret = xa_alloc(&h->entries, &index, NULL, XA_LIMIT(0, LSW_MAX_HANDLES - 1),
		       GFP_KERNEL_ACCOUNT);
	if (ret)
		goto err_fd;
	args.index = index;
	args.fd = fd;
	args.slot = obj->slot;
	if (copy_to_user(argp, &args, sizeof(args))) {
		ret = -EFAULT;
		goto err_entry;
	}
	xa_lock(&h->entries);
	if (h->dead) {
		xa_unlock(&h->entries);
		ret = -ENXIO;
		goto err_entry;
	}
	/* there is space for it, so this can't fail */
	__xa_store(&h->entries, index, get_file(file), GFP_NOWAIT);
	__xa_set_mark(&h->entries, index, ENTRY_IS_FILE);
	h->count[obj->type]++;
	xa_unlock(&h->entries);
	fd_install(fd, file);
	return 0;

err_entry:
	xa_release(&h->entries, index);
err_fd:
	put_unused_fd(fd);
err_file:
	fput(file);
err_uncharge:
	lsw_uncharge(h->inst->user, COST);
	return ret;
}

long lsw_handle_close(struct lsw_handles *h, void __user *argp)
{
	struct lsw_handle_close_args args;
	void *entry;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (args.index >= LSW_MAX_HANDLES)
		return -ENOENT;
	xa_lock(&h->entries);
	entry = xa_load(&h->entries, args.index);
	if (entry && !xa_is_value(entry))
		erase_entry(h, args.index, entry);
	xa_unlock(&h->entries);
	if (!entry)
		return -ENOENT;
	if (xa_is_value(entry))
		return LSW_HANDLE_TAKEN;
	fput(entry);
	/* nothing may follow that uses the channel: it could be this one */
	if (args.fd >= 0)
		close_fd(args.fd);
	return 0;
}

/* ---- for the server ----------------------------------------------- */

long lsw_handle_take(struct lsw_handles *h, struct lsw_handle_args *args, bool next,
		     void __user *argp)
{
	unsigned long index = args->index;
	struct lsw_obj *obj;
	struct file *file;
	int fd, ret = 0;

	if (index >= LSW_MAX_HANDLES)
		return -ENOENT;
	xa_lock(&h->entries);
	file = xa_find(&h->entries, &index, next ? LSW_MAX_HANDLES - 1 : index, ENTRY_IS_FILE);
	if (file)
		get_file(file);
	xa_unlock(&h->entries);
	if (!file)
		return -ENOENT;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		ret = fd;
		goto err_file;
	}
	obj = entry_obj(file);
	args->index = index;
	args->fd = fd;
	args->access = obj->access;
	args->type = obj->type;
	args->count = 0;	/* it can change at any time */
	args->param = obj->type == LSW_OBJ_SEM ? obj->max : obj->manual;
	args->slot = obj->slot;
	if (copy_to_user(argp, args, sizeof(*args))) {
		ret = -EFAULT;
		goto err_fd;
	}

	xa_lock(&h->entries);
	if (xa_load(&h->entries, index) == file) {
		__xa_store(&h->entries, index, ENTRY_TAKEN, GFP_NOWAIT);
		__xa_clear_mark(&h->entries, index, ENTRY_IS_FILE);
		h->count[obj->type]--;
		lsw_uncharge(h->inst->user, COST - COST_TAKEN);
	} else {
		ret = -ENOENT;	/* closed in the meantime */
	}
	xa_unlock(&h->entries);
	if (ret)
		goto err_fd;
	fput(file);		/* that of the table */
	fd_install(fd, file);
	return 0;

err_fd:
	put_unused_fd(fd);
err_file:
	fput(file);
	return ret;
}

long lsw_handle_reserve(struct lsw_handles *h, u32 index)
{
	int ret;

	if (index >= LSW_MAX_HANDLES)
		return -EINVAL;
	if (!lsw_charge(h->inst->user, COST, false))
		return -ENOMEM;
	ret = xa_insert(&h->entries, index, ENTRY_RESERVED, GFP_KERNEL_ACCOUNT);
	if (ret)
		lsw_uncharge(h->inst->user, COST);
	return ret;
}

long lsw_handle_free(struct lsw_handles *h, u32 index)
{
	void *entry;

	xa_lock(&h->entries);
	entry = xa_load(&h->entries, index);
	if (!xa_is_value(entry))
		entry = NULL;
	if (entry)
		erase_entry(h, index, entry);
	xa_unlock(&h->entries);
	return entry ? 0 : -ENOENT;
}

long lsw_handle_count(struct lsw_handles *h, struct lsw_handle_count_args *args)
{
	xa_lock(&h->entries);
	args->semaphores = h->count[LSW_OBJ_SEM];
	args->mutexes = h->count[LSW_OBJ_MUTEX];
	args->events = h->count[LSW_OBJ_EVENT];
	xa_unlock(&h->entries);
	return 0;
}

/* ---- handles that can be closed late ------------------------------ */

/* Only the server sets these bits, and whoever clears one has the right to close the handle. */
void lsw_handle_set_late(struct lsw_handles *h, u32 nr)
{
	if (nr < LSW_MAX_LATE && !h->dead)
		set_bit(nr, h->late);
}

bool lsw_handle_clear_late(struct lsw_handles *h, u32 nr)
{
	return nr < LSW_MAX_LATE && !READ_ONCE(h->dead) && test_and_clear_bit(nr, h->late);
}

void lsw_handles_clear_late(struct lsw_handles *h)
{
	u32 i;

	for (i = 0; i < BITS_TO_LONGS(LSW_MAX_LATE); i++)
		if (READ_ONCE(h->late[i]))
			xchg(&h->late[i], 0);
}
