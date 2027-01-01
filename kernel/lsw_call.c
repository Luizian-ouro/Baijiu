// SPDX-License-Identifier: GPL-2.0-only
/*
 * lsw_call.c - calls to a server process
 *
 * What Wine does not do in the process of a program itself, it asks wineserver
 * for.  With pipes that takes a write, a read and two changes of the signal
 * mask in the program, and an epoll_wait, a read and a write in the server.
 * Here, the program makes one system call, which returns when it has the reply,
 * and the server makes one, which passes on a reply and waits for the next
 * request, or for anything that its epoll instance waits for.
 *
 * The server creates a file for itself and a channel, another file, for each
 * thread that is to call it.  A channel carries one call at a time:
 *
 *   IDLE -> COPYING -> QUEUED -> SERVED -> REPLIED -> IDLE
 *
 * All changes are made with srv->lock held, except those to REPLIED: only the
 * server can end the state SERVED, and serve_lock admits one thread of it.
 *
 * A file that comes with a reply is open in the channel until the caller takes
 * it.  If it never does, the channel being closed ends that, so nobody can hide
 * more files here than there are open channels.
 *
 * There are handles whose end nobody can notice but by calling the server.  A
 * call to close one of these just adds it to srv->closed.  The server gets that
 * list together with the next request, and both have been put there with
 * srv->lock held, so it has everything that was closed before the request was
 * made, no matter by whom, and how the caller got to know about it.
 */
#include <linux/anon_inodes.h>
#include <linux/file.h>		/* get_unused_fd_flags(), fd_install() */
#include <linux/freezer.h>
#include <linux/hrtimer.h>
#include <linux/magic.h>
#include <linux/net.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/wait.h>
#include <linux/xarray.h>

#include "lsw.h"

#define CALL_INLINE		896	/* enough for nearly all requests */
#define CALL_MAX_CHANNELS	(1u << 17)
#define CLOSED_WAKE		(LSW_MAX_CLOSED / 2)	/* the server shouldn't sleep any more */

enum channel_state {
	CH_IDLE,
	CH_COPYING,
	CH_QUEUED,
	CH_SERVED,
	CH_REPLIED,
};

struct lsw_server {
	struct kref ref;
	struct lsw_inst *inst;
	struct lsw_user *user;
	spinlock_t lock;
	struct list_head pending;	/* channels with a request */
	struct wait_queue_head wq;	/* the server, when it has nothing to do */
	struct task_struct *sleeper;	/* the same, until a request wakes it */
	bool dead;
	u32 closed_count;
	struct lsw_closed closed[LSW_MAX_CLOSED];

	struct mutex serve_lock;	/* the following belong to the server */
	struct xarray channels;		/* these references are the server's */
	u32 next_id;
	u32 nr_channels;
	struct xarray tables;		/* struct lsw_handles */
	bool poll_turn;			/* the file comes before requests */
	u32 taken_count;		/* closed handles on their way to the server */
	struct lsw_closed taken[LSW_MAX_CLOSED];

	struct file *poll_file;
	struct wait_queue_head *poll_head;
	struct wait_queue_entry poll_entry;
	poll_table poll_table;
	bool poll_event;		/* the file may be ready */
	bool poll_failed;
};

struct lsw_channel {
	struct kref ref;
	struct lsw_server *srv;
	struct list_head node;		/* on srv->pending */
	enum channel_state state;
	bool dead;			/* the server doesn't want it any more */
	bool closed;			/* and here it is the client */
	bool masked;			/* sigmask has to be restored */
	bool wants_file;		/* the caller has a place for one */
	u32 id;
	u64 cookie;
	struct task_struct *task;	/* whose call it is, unless IDLE */
	struct pid *process;		/* that ends with the server, or NULL */
	struct lsw_handles *handles;	/* of the process, or NULL */
	struct file *file;		/* comes with the reply, or NULL */
	sigset_t sigmask;
	u32 size;			/* of the request or reply */
	u32 max_size;			/* that buffer has space for */
	void *buffer;			/* data, or something larger */
	u8 data[CALL_INLINE] __aligned(8);
};

static void server_free(struct kref *ref)
{
	struct lsw_server *srv = container_of(ref, struct lsw_server, ref);

	xa_destroy(&srv->channels);
	xa_destroy(&srv->tables);
	lsw_user_put(srv->user);
	lsw_inst_put(srv->inst);
	kfree(srv);
}

/* ---- channels ----------------------------------------------------- */

static void shrink_buffer(struct lsw_channel *ch)
{
	if (ch->buffer != ch->data) {
		kvfree(ch->buffer);
		lsw_uncharge(ch->srv->user, ch->max_size);
	}
	ch->buffer = ch->data;
	ch->max_size = sizeof(ch->data);
}

static int reserve_buffer(struct lsw_channel *ch, u32 size, bool force)
{
	void *buffer;

	if (size <= ch->max_size)
		return 0;
	if (!lsw_charge(ch->srv->user, size, force))
		return -ENOMEM;
	buffer = kvmalloc(size, GFP_KERNEL_ACCOUNT);
	if (!buffer) {
		lsw_uncharge(ch->srv->user, size);
		return -ENOMEM;
	}
	shrink_buffer(ch);
	ch->buffer = buffer;
	ch->max_size = size;
	return 0;
}

static void channel_free(struct kref *ref)
{
	struct lsw_channel *ch = container_of(ref, struct lsw_channel, ref);

	shrink_buffer(ch);
	if (ch->task)
		put_task_struct(ch->task);
	put_pid(ch->process);
	if (ch->handles)
		lsw_handles_put(ch->handles);
	lsw_uncharge(ch->srv->user, sizeof(*ch));
	kref_put(&ch->srv->ref, server_free);
	kfree(ch);
}

/* The server is done with @ch: whoever still waits for it gets an error. */
static void channel_detach(struct lsw_channel *ch)
{
	struct lsw_server *srv = ch->srv;
	struct task_struct *task = NULL;

	spin_lock(&srv->lock);
	ch->dead = true;
	if (ch->state == CH_QUEUED)
		list_del_init(&ch->node);
	if (ch->state != CH_IDLE)
		task = get_task_struct(ch->task);
	spin_unlock(&srv->lock);

	if (task)
		lsw_wake_task(task, false);
	kref_put(&ch->ref, channel_free);
}

static int copy_request(struct lsw_channel *ch, const struct lsw_call_args *args)
{
	struct lsw_call_vec vec[LSW_CALL_MAX_VECS];
	u32 i, size = LSW_CALL_HEADER;
	u8 *p;
	int ret;

	if (args->count &&
	    copy_from_user(vec, u64_to_user_ptr(args->vecs), args->count * sizeof(*vec)))
		return -EFAULT;
	for (i = 0; i < args->count; i++) {
		if (vec[i].size > LSW_CALL_MAX_SIZE - size)
			return -EMSGSIZE;
		size += vec[i].size;
	}
	ret = reserve_buffer(ch, size, false);
	if (ret)
		return ret;

	p = ch->buffer;
	if (copy_from_user(p, u64_to_user_ptr(args->request), LSW_CALL_HEADER))
		return -EFAULT;
	p += LSW_CALL_HEADER;
	for (i = 0; i < args->count; i++) {
		if (copy_from_user(p, u64_to_user_ptr(vec[i].base), vec[i].size))
			return -EFAULT;
		p += vec[i].size;
	}
	ch->size = size;
	return 0;
}

/* The last step, because it can't be undone. */
static int open_file(struct lsw_channel *ch, s32 __user *ufd)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
	/* it takes the number from the caller, and gives the file to it */
	int fd = receive_fd(ch->file, ufd, O_CLOEXEC);
#else
	/* Before 6.8 receive_fd() chose a number and installed the file there,
	 * so the caller was told the number afterwards and a fault closed it.
	 * That is the wrong order: another thread of the caller can find the
	 * descriptor between the two, and the close then takes the file away
	 * from under it.  So the steps are here in 6.8's order: a free number,
	 * the number to the caller, and the file installed only once that write
	 * has worked.  That is 6.8's order minus security_file_receive() and
	 * __receive_sock(), which are not exported; on a kernel before 6.8 that
	 * means the LSM file_receive hook (SELinux, AppArmor, Smack) does not
	 * run, nor the netprio and net_cls update for a passed socket.
	 * lsw_handle.c installs this way already.
	 */
	int fd = get_unused_fd_flags(O_CLOEXEC);

	if (fd >= 0 && put_user(fd, ufd)) {
		put_unused_fd(fd);
		fd = -EFAULT;
	}
	if (fd >= 0)
		fd_install(fd, get_file(ch->file));
#endif

	if (fd >= 0)
		return 0;
	return put_user(LSW_FD_LOST, ufd);
}

static int copy_reply(struct lsw_channel *ch, const struct lsw_call_args *args,
		      struct lsw_call_args __user *uargs)
{
	u32 size = min(ch->size - LSW_CALL_HEADER, args->reply_max);

	if (copy_to_user(u64_to_user_ptr(args->reply), ch->buffer, LSW_CALL_HEADER))
		return -EFAULT;
	if (size && copy_to_user(u64_to_user_ptr(args->reply_data),
				 ch->buffer + LSW_CALL_HEADER, size))
		return LSW_CALL_DATA_FAULT;
	/* these may be other arguments than those the call was made with */
	if (ch->file && args->flags & LSW_CALL_FD)
		return open_file(ch, &uargs->fd);
	return 0;
}

static void channel_idle(struct lsw_channel *ch)
{
	struct task_struct *task = ch->task;
	struct file *file;

	if (ch->masked) {
		ch->masked = false;
		sigprocmask(SIG_SETMASK, &ch->sigmask, NULL);
	}
	shrink_buffer(ch);

	spin_lock(&ch->srv->lock);
	if (ch->state == CH_QUEUED && !ch->dead)
		list_del_init(&ch->node);
	ch->task = NULL;
	ch->state = CH_IDLE;
	file = ch->file;
	ch->file = NULL;
	spin_unlock(&ch->srv->lock);
	put_task_struct(task);
	if (file)
		fput(file);
}

/* Leave a handle to the server without waiting for it; returns false if that is not possible. */
static bool close_late(struct lsw_channel *ch, u32 nr)
{
	struct lsw_server *srv = ch->srv;
	struct task_struct *server = NULL;
	bool done = false;

	if (!ch->handles)
		return false;
	spin_lock(&srv->lock);
	if (!ch->dead && srv->closed_count < LSW_MAX_CLOSED &&
	    lsw_handle_clear_late(ch->handles, nr)) {
		srv->closed[srv->closed_count].table = lsw_handles_id(ch->handles);
		srv->closed[srv->closed_count].handle = nr;
		srv->closed_count++;
		if (srv->closed_count >= CLOSED_WAKE && srv->sleeper) {
			server = get_task_struct(srv->sleeper);
			srv->sleeper = NULL;
		}
		done = true;
	}
	spin_unlock(&srv->lock);
	if (server)
		lsw_wake_task(server, false);
	return done;
}

static int wait_for_reply(struct lsw_channel *ch)
{
	int ret;

	for (;;) {
		set_current_state(TASK_INTERRUPTIBLE | TASK_FREEZABLE);
		if (smp_load_acquire(&ch->state) == CH_REPLIED) {	/* pairs with server_reply() */
			ret = 0;
			break;
		}
		if (READ_ONCE(ch->dead)) {
			ret = -EPIPE;
			break;
		}
		if (signal_pending(current)) {
			/*
			 * Always restarted, and lsw_call() then finds that this
			 * call is in progress.  The signals that are blocked
			 * for its duration stay so in between.
			 */
			ret = -ERESTARTNOINTR;
			break;
		}
		schedule();
	}
	__set_current_state(TASK_RUNNING);
	return ret;
}

static long lsw_call(struct lsw_channel *ch, void __user *argp)
{
	struct lsw_server *srv = ch->srv;
	struct task_struct *server = NULL;
	struct lsw_call_args args;
	bool resume = false;
	int ret = 0;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (args.count > LSW_CALL_MAX_VECS ||
	    args.flags & ~(LSW_CALL_SIGMASK | LSW_CALL_FD | LSW_CALL_CLOSE) ||
	    (args.flags & LSW_CALL_FD && args.flags & LSW_CALL_CLOSE))
		return -EINVAL;
	if (args.flags & LSW_CALL_CLOSE && close_late(ch, args.close))
		return LSW_CALL_CLOSED;

	spin_lock(&srv->lock);
	if (ch->state != CH_IDLE) {
		/* one thread can't be in here twice, but it can come back */
		resume = ch->task == current;
		if (!resume)
			ret = -EBUSY;
	} else if (ch->dead) {
		ret = -EPIPE;
	} else {
		ch->state = CH_COPYING;
		ch->task = get_task_struct(current);
		ch->wants_file = args.flags & LSW_CALL_FD;
	}
	spin_unlock(&srv->lock);
	if (ret)
		return ret;

	if (!resume) {
		ret = copy_request(ch, &args);
		if (ret)
			goto done;
		if (args.flags & LSW_CALL_SIGMASK) {
			sigset_t set;

			BUILD_BUG_ON(sizeof(set) != sizeof(args.sigmask));
			memcpy(&set, &args.sigmask, sizeof(set));
			sigdelsetmask(&set, sigmask(SIGKILL) | sigmask(SIGSTOP));
			sigprocmask(SIG_BLOCK, &set, &ch->sigmask);
			ch->masked = true;
		}

		spin_lock(&srv->lock);
		if (!ch->dead) {
			ch->state = CH_QUEUED;
			list_add_tail(&ch->node, &srv->pending);
			if (srv->sleeper)
				server = get_task_struct(srv->sleeper);
			srv->sleeper = NULL;
		}
		spin_unlock(&srv->lock);
		if (server)
			lsw_wake_task(server, true);
	}

	ret = wait_for_reply(ch);
	if (ret == -ERESTARTNOINTR)
		return ret;
	if (!ret)
		ret = copy_reply(ch, &args, argp);
done:
	channel_idle(ch);
	return ret;
}

static long channel_bind(struct lsw_channel *ch)
{
	struct pid *old, *process = get_pid(task_tgid(current));
	bool dead;

	spin_lock(&ch->srv->lock);
	dead = ch->dead;
	old = ch->process;
	if (!dead)
		ch->process = process;
	spin_unlock(&ch->srv->lock);

	put_pid(dead ? process : old);
	return dead ? -EPIPE : 0;
}

static long channel_ioctl(struct file *file, unsigned int cmd, unsigned long parm)
{
	struct lsw_channel *ch = file->private_data;
	void __user *argp = (void __user *)parm;

	switch (cmd) {
	case LSW_IOC_CALL:
		return lsw_call(ch, argp);
	case LSW_IOC_BIND:
		return channel_bind(ch);
	case LSW_IOC_CREATE_HANDLE:
		return ch->handles ? lsw_handle_create(ch->handles, argp) : -ENXIO;
	case LSW_IOC_CLOSE_HANDLE:
		return ch->handles ? lsw_handle_close(ch->handles, argp) : -ENXIO;
	default:
		return -ENOIOCTLCMD;
	}
}

static int channel_release(struct inode *inode, struct file *file)
{
	struct lsw_channel *ch = file->private_data;
	struct file *unused;

	/* A request that was made is served, as if it were in a pipe. */
	spin_lock(&ch->srv->lock);
	WRITE_ONCE(ch->closed, true);
	unused = ch->file;
	ch->file = NULL;
	spin_unlock(&ch->srv->lock);
	if (unused)
		fput(unused);
	kref_put(&ch->ref, channel_free);
	return 0;
}

static const struct file_operations channel_fops = {
	.owner		= THIS_MODULE,
	.release	= channel_release,
	.unlocked_ioctl	= channel_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static long create_channel(struct lsw_server *srv, void __user *argp)
{
	struct lsw_handles *handles = NULL;
	struct lsw_channel_args args;
	struct lsw_channel *ch;
	struct file *file;
	int fd, ret;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (srv->nr_channels >= CALL_MAX_CHANNELS)
		return -ENOSPC;
	if (args.table) {
		handles = xa_load(&srv->tables, args.table);
		if (!handles)
			return -ENOENT;
	}

	if (!lsw_charge(srv->user, sizeof(*ch), false))
		return -ENOMEM;
	ch = kzalloc(sizeof(*ch), GFP_KERNEL_ACCOUNT);
	if (!ch) {
		lsw_uncharge(srv->user, sizeof(*ch));
		return -ENOMEM;
	}
	kref_init(&ch->ref);
	kref_get(&srv->ref);
	ch->srv = srv;
	INIT_LIST_HEAD(&ch->node);
	ch->cookie = args.cookie;
	if (handles)
		lsw_handles_get(handles);
	ch->handles = handles;
	ch->buffer = ch->data;
	ch->max_size = sizeof(ch->data);

	ret = xa_alloc_cyclic(&srv->channels, &ch->id, ch, XA_LIMIT(1, INT_MAX),
			      &srv->next_id, GFP_KERNEL_ACCOUNT);
	if (ret < 0)
		goto err_free;
	args.id = ch->id;
	if (copy_to_user(argp, &args, sizeof(args))) {
		ret = -EFAULT;
		goto err_erase;
	}

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		ret = fd;
		goto err_erase;
	}
	file = anon_inode_getfile("lsw-channel", &channel_fops, ch, O_RDWR);
	if (IS_ERR(file)) {
		put_unused_fd(fd);
		ret = PTR_ERR(file);
		goto err_erase;
	}
	kref_get(&ch->ref);
	srv->nr_channels++;
	fd_install(fd, file);
	return fd;

err_erase:
	xa_erase(&srv->channels, ch->id);
err_free:
	kref_put(&ch->ref, channel_free);
	return ret;
}

static long destroy_channel(struct lsw_server *srv, unsigned long id)
{
	struct lsw_channel *ch = xa_erase(&srv->channels, id);

	if (!ch)
		return -ENOENT;
	srv->nr_channels--;
	channel_detach(ch);
	return 0;
}

/* ---- tables of handles -------------------------------------------- */

static long create_table(struct lsw_server *srv)
{
	struct lsw_handles *h = lsw_handles_alloc(srv->inst);
	u32 id;
	int ret;

	if (!h)
		return -ENOMEM;
	ret = xa_alloc(&srv->tables, &id, h, XA_LIMIT(1, INT_MAX), GFP_KERNEL_ACCOUNT);
	if (ret) {
		lsw_handles_put(h);
		return ret;
	}
	lsw_handles_set_id(h, id);
	return id;
}

static long destroy_table(struct lsw_server *srv, unsigned long id)
{
	struct lsw_handles *h = xa_erase(&srv->tables, id);
	struct lsw_closed *closed = srv->closed;
	u32 i, count = 0;

	if (!h)
		return -ENOENT;
	lsw_handles_destroy(h);

	/*
	 * The next table may get the same id, so forget what the client has closed.
	 * From now on, close_late() sees that the table is dead.
	 */
	spin_lock(&srv->lock);
	for (i = 0; i < srv->closed_count; i++)
		if (closed[i].table != id)
			closed[count++] = closed[i];
	srv->closed_count = count;
	spin_unlock(&srv->lock);
	return 0;
}

static long table_ioctl(struct lsw_server *srv, unsigned int cmd, void __user *argp)
{
	/* they all start with the id of the table */
	union {
		u32 table;
		struct lsw_handle_args handle;
		struct lsw_handle_id id;
		struct lsw_handle_count_args count;
	} args;
	struct lsw_handles *h;
	long ret;

	if (copy_from_user(&args, argp, _IOC_SIZE(cmd)))
		return -EFAULT;
	h = xa_load(&srv->tables, args.table);
	if (!h)
		return -ENOENT;

	switch (cmd) {
	case LSW_IOC_SERVER_TAKE_HANDLE:
	case LSW_IOC_SERVER_TAKE_NEXT_HANDLE:
		return lsw_handle_take(h, &args.handle, cmd == LSW_IOC_SERVER_TAKE_NEXT_HANDLE, argp);
	case LSW_IOC_SERVER_RESERVE_HANDLE:
		return lsw_handle_reserve(h, args.id.index);
	case LSW_IOC_SERVER_FREE_HANDLE:
		return lsw_handle_free(h, args.id.index);
	case LSW_IOC_SERVER_KEEP_HANDLE:
		return lsw_handle_clear_late(h, args.id.index) ? 0 : -ENOENT;
	default:
		ret = lsw_handle_count(h, &args.count);
		if (!ret && copy_to_user(argp, &args.count, sizeof(args.count)))
			ret = -EFAULT;
		return ret;
	}
}

static long keep_handles(struct lsw_server *srv)
{
	struct lsw_handles *h;
	unsigned long id;

	xa_for_each(&srv->tables, id, h) {
		lsw_handles_clear_late(h);
		cond_resched();
	}
	return 0;
}

/* ---- the server --------------------------------------------------- */

static void take_closed(struct lsw_server *srv)
{
	lockdep_assert_held(&srv->lock);
	srv->taken_count = srv->closed_count;
	memcpy(srv->taken, srv->closed, srv->closed_count * sizeof(*srv->closed));
	srv->closed_count = 0;
}

static long get_closed(struct lsw_server *srv, void __user *argp)
{
	/*
	 * What the server is going to do now has made it here through at least
	 * one lock, so if something was closed before that, this sees it.
	 */
	if (!READ_ONCE(srv->closed_count))
		return 0;
	spin_lock(&srv->lock);
	take_closed(srv);
	spin_unlock(&srv->lock);
	if (copy_to_user(argp, srv->taken, srv->taken_count * sizeof(*srv->taken)))
		return -EFAULT;
	return srv->taken_count;
}

static bool is_anon_inode(struct file *file)
{
	return file_inode(file)->i_sb->s_magic == ANON_INODE_FS_MAGIC;
}

/*
 * A caller may be stuck or gone, and its channel keeps the file open meanwhile.
 * So this must not be a file that can hold others, which may include the very
 * channel, or its server: they would keep each other open forever.  Local
 * sockets can, and have a garbage collector that doesn't know about us.
 */
static bool can_pass_file(struct file *file)
{
	struct socket *sock;
	int family;

	if (is_anon_inode(file))
		return lsw_is_obj(file);
	switch (file_inode(file)->i_mode & S_IFMT) {
	case S_IFREG:
	case S_IFDIR:
	case S_IFIFO:
		return true;
	case S_IFSOCK:
		sock = sock_from_file(file);
		if (!sock)
			return false;
		family = READ_ONCE(sock->ops)->family;
		return family == PF_INET || family == PF_INET6;
	default:
		return false;
	}
}

static int get_reply_file(struct lsw_channel *ch, u32 reply_fd, struct file **ret)
{
	struct file *file = fget_raw(reply_fd - 1);

	if (!file)
		return -EBADF;
	if (!ch->wants_file || !can_pass_file(file)) {
		fput(file);
		return -EOPNOTSUPP;
	}
	*ret = file;
	return 0;
}

static int server_reply(struct lsw_server *srv, const struct lsw_serve_args *args)
{
	struct lsw_channel *ch = xa_load(&srv->channels, args->id);
	struct file *file = NULL;
	struct task_struct *task;
	int ret;

	/* the server may have got rid of the thread in the meantime */
	if (!ch || READ_ONCE(ch->state) != CH_SERVED || READ_ONCE(ch->closed))
		return 0;
	if (args->reply_size > LSW_CALL_MAX_SIZE - LSW_CALL_HEADER)
		return -EMSGSIZE;
	if (args->reply_fd) {
		ret = get_reply_file(ch, args->reply_fd, &file);
		if (ret)
			return ret;
	}
	/* the reply is the user's memory too, so max_user_mb covers it */
	ret = reserve_buffer(ch, LSW_CALL_HEADER + args->reply_size, false);
	if (ret)
		goto err_file;
	ret = -EFAULT;
	if (copy_from_user(ch->buffer, u64_to_user_ptr(args->reply), LSW_CALL_HEADER) ||
	    (args->reply_size &&
	     copy_from_user(ch->buffer + LSW_CALL_HEADER,
			    u64_to_user_ptr(args->reply_data), args->reply_size)))
		goto err_file;
	ch->size = LSW_CALL_HEADER + args->reply_size;

	if (file) {
		spin_lock(&srv->lock);
		if (!ch->closed)
			swap(ch->file, file);
		spin_unlock(&srv->lock);
		if (file)
			fput(file);
	}
	if (args->late && ch->handles)
		lsw_handle_set_late(ch->handles, args->late);
	task = get_task_struct(ch->task);
	smp_store_release(&ch->state, CH_REPLIED);	/* pairs with wait_for_reply() */
	/*
	 * If this was done on the CPU of the thread, it can have it back, unless
	 * there is more to do.
	 */
	lsw_wake_task(task, task_cpu(task) == raw_smp_processor_id() &&
			    list_empty_careful(&srv->pending));
	return 0;

err_file:
	if (file)
		fput(file);
	return ret;
}

/* Pass the next request to the server; returns 0 if there is none. */
static int server_request(struct lsw_server *srv, struct lsw_serve_args *args)
{
	struct lsw_channel *ch;

	spin_lock(&srv->lock);
	ch = list_first_entry_or_null(&srv->pending, struct lsw_channel, node);
	if (ch) {
		list_del_init(&ch->node);
		ch->state = CH_SERVED;
		take_closed(srv);
	}
	spin_unlock(&srv->lock);
	if (!ch)
		return 0;

	if (copy_to_user(u64_to_user_ptr(args->request), ch->buffer, ch->size)) {
		spin_lock(&srv->lock);
		ch->state = CH_QUEUED;
		list_add(&ch->node, &srv->pending);
		spin_unlock(&srv->lock);
		return -EFAULT;
	}
	args->event = LSW_SERVE_REQUEST;
	args->id = ch->id;
	args->cookie = ch->cookie;
	args->request_size = ch->size;
	return 1;
}

static bool server_poll(struct lsw_server *srv)
{
	if (!READ_ONCE(srv->poll_event))
		return false;
	WRITE_ONCE(srv->poll_event, false);
	smp_mb();	/* poll_wake() may set it again, after this looked */
	if (!(vfs_poll(srv->poll_file, NULL) & (EPOLLIN | EPOLLERR | EPOLLHUP)))
		return false;
	/* there is not necessarily another wake-up for what stays ready */
	WRITE_ONCE(srv->poll_event, true);
	return true;
}

static int server_wait(struct lsw_server *srv, struct lsw_serve_args *args)
{
	ktime_t expires, *ptr = NULL;
	bool timeout = !args->timeout;
	int ret;

	if (args->timeout != U64_MAX) {
		expires = ktime_add_safe(ktime_get(), ns_to_ktime(min_t(u64, args->timeout, KTIME_MAX)));
		ptr = &expires;
	}
	args->event = LSW_SERVE_NOTHING;
	args->id = 0;

	for (;;) {
		DEFINE_WAIT(wait);
		bool ready = server_poll(srv);

		/* requests and the file take turns, so neither can starve the other */
		if (!ready || !srv->poll_turn) {
			ret = server_request(srv, args);
			if (ret) {
				srv->poll_turn = true;
				return min(ret, 0);
			}
		}
		if (ready) {
			srv->poll_turn = false;
			args->event = LSW_SERVE_POLL;
			return 0;
		}
		if (timeout || signal_pending(current) ||
		    READ_ONCE(srv->closed_count) >= CLOSED_WAKE)
			return 0;

		prepare_to_wait(&srv->wq, &wait, TASK_INTERRUPTIBLE | TASK_FREEZABLE);
		spin_lock(&srv->lock);
		if (list_empty(&srv->pending) && srv->closed_count < CLOSED_WAKE)
			srv->sleeper = current;
		spin_unlock(&srv->lock);
		if (READ_ONCE(srv->sleeper) && !READ_ONCE(srv->poll_event) && !signal_pending(current))
			timeout = !schedule_hrtimeout_range_clock(ptr, 50 * NSEC_PER_USEC,
								  HRTIMER_MODE_ABS, CLOCK_MONOTONIC);
		finish_wait(&srv->wq, &wait);
		spin_lock(&srv->lock);
		srv->sleeper = NULL;
		spin_unlock(&srv->lock);
	}
}

static long server_serve(struct lsw_server *srv, void __user *argp, size_t size)
{
	struct lsw_serve_args args = {};
	int ret;

	if (copy_from_user(&args, argp, size))
		return -EFAULT;
	if (args.request_max < LSW_CALL_MAX_SIZE)
		return -EINVAL;
	if (args.id) {
		ret = server_reply(srv, &args);
		if (ret)
			return ret;
	}
	ret = server_wait(srv, &args);
	if (ret)
		return ret;
	if (args.event != LSW_SERVE_REQUEST) {	/* else server_request() has done it */
		spin_lock(&srv->lock);
		take_closed(srv);
		spin_unlock(&srv->lock);
	}
	args.closed_count = srv->taken_count;
	if (srv->taken_count &&
	    copy_to_user(u64_to_user_ptr(args.closed), srv->taken,
			 srv->taken_count * sizeof(*srv->taken)))
		return -EFAULT;
	return copy_to_user(argp, &args, size) ? -EFAULT : 0;
}

/* Called with the lock of a wait queue held, and from interrupts. */
static int poll_wake(struct wait_queue_entry *entry, unsigned int mode, int sync, void *key)
{
	struct lsw_server *srv = container_of(entry, struct lsw_server, poll_entry);
	__poll_t events = key_to_poll(key);

	if (events && !(events & (EPOLLIN | EPOLLERR | EPOLLHUP)))
		return 0;
	WRITE_ONCE(srv->poll_event, true);
	wake_up(&srv->wq);
	return 0;
}

static void poll_queue(struct file *file, struct wait_queue_head *head, poll_table *table)
{
	struct lsw_server *srv = container_of(table, struct lsw_server, poll_table);

	if (srv->poll_head) {
		srv->poll_failed = true;
		return;
	}
	srv->poll_head = head;
	add_wait_queue(head, &srv->poll_entry);
}

static void server_unpoll(struct lsw_server *srv)
{
	if (srv->poll_head)
		remove_wait_queue(srv->poll_head, &srv->poll_entry);
	srv->poll_head = NULL;
	if (srv->poll_file)
		fput(srv->poll_file);
	srv->poll_file = NULL;
}

/*
 * Only an epoll instance will do.  It holds no references to other files, so
 * this can't end in a circle that keeps itself alive, and a server can't be
 * part of what it waits for, because it can't be polled itself.
 */
static bool is_epoll(struct file *file)
{
	return is_anon_inode(file) &&
	       !strcmp(file->f_path.dentry->d_name.name, "[eventpoll]") &&
	       file_can_poll(file);
}

static long server_set_poll(struct lsw_server *srv, unsigned long fd)
{
	if (srv->poll_file)
		return -EBUSY;
	srv->poll_file = fget(fd);
	if (!srv->poll_file)
		return -EBADF;
	if (!is_epoll(srv->poll_file)) {
		server_unpoll(srv);
		return -EINVAL;
	}
	srv->poll_failed = false;
	init_waitqueue_func_entry(&srv->poll_entry, poll_wake);
	init_poll_funcptr(&srv->poll_table, poll_queue);
	vfs_poll(srv->poll_file, &srv->poll_table);
	if (srv->poll_failed || !srv->poll_head) {
		server_unpoll(srv);
		WRITE_ONCE(srv->poll_event, false);
		return -EINVAL;
	}
	WRITE_ONCE(srv->poll_event, true);
	return 0;
}

static long server_ioctl(struct file *file, unsigned int cmd, unsigned long parm)
{
	struct lsw_server *srv = file->private_data;
	void __user *argp = (void __user *)parm;
	long ret;

	if (!mutex_trylock(&srv->serve_lock))
		return -EBUSY;
	switch (cmd) {
	case LSW_IOC_SERVER_SERVE:
	case LSW_IOC_SERVER_SERVE0:
		ret = server_serve(srv, argp, _IOC_SIZE(cmd));
		break;
	case LSW_IOC_SERVER_POLL:
		ret = server_set_poll(srv, parm);
		break;
	case LSW_IOC_SERVER_CREATE_CHANNEL:
		ret = create_channel(srv, argp);
		break;
	case LSW_IOC_SERVER_DESTROY_CHANNEL:
		ret = destroy_channel(srv, parm);
		break;
	case LSW_IOC_SERVER_CREATE_TABLE:
		ret = create_table(srv);
		break;
	case LSW_IOC_SERVER_DESTROY_TABLE:
		ret = destroy_table(srv, parm);
		break;
	case LSW_IOC_SERVER_TAKE_HANDLE:
	case LSW_IOC_SERVER_TAKE_NEXT_HANDLE:
	case LSW_IOC_SERVER_RESERVE_HANDLE:
	case LSW_IOC_SERVER_FREE_HANDLE:
	case LSW_IOC_SERVER_COUNT_HANDLES:
	case LSW_IOC_SERVER_KEEP_HANDLE:
		ret = table_ioctl(srv, cmd, argp);
		break;
	case LSW_IOC_SERVER_KEEP_HANDLES:
		ret = keep_handles(srv);
		break;
	case LSW_IOC_SERVER_GET_CLOSED:
		ret = get_closed(srv, argp);
		break;
	default:
		ret = -ENOIOCTLCMD;
		break;
	}
	mutex_unlock(&srv->serve_lock);
	return ret;
}

static int server_release(struct inode *inode, struct file *file)
{
	struct lsw_server *srv = file->private_data;
	struct lsw_channel *ch;
	unsigned long id;
	void *table;

	server_unpoll(srv);
	xa_for_each(&srv->tables, id, table)
		destroy_table(srv, id);
	xa_for_each(&srv->channels, id, ch) {
		xa_erase(&srv->channels, id);
		kref_get(&ch->ref);
		channel_detach(ch);
		/* it is dead now, so ->process doesn't change any more */
		if (ch->process && !READ_ONCE(ch->closed))
			kill_pid(ch->process, SIGKILL, 1);
		kref_put(&ch->ref, channel_free);
		cond_resched();
	}
	kref_put(&srv->ref, server_free);
	return 0;
}

static const struct file_operations server_fops = {
	.owner		= THIS_MODULE,
	.release	= server_release,
	.unlocked_ioctl	= server_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

long lsw_create_server(struct lsw_inst *inst)
{
	struct lsw_server *srv;
	int fd;

	srv = kzalloc(sizeof(*srv), GFP_KERNEL_ACCOUNT);
	if (!srv)
		return -ENOMEM;
	srv->user = lsw_user_get();
	if (!srv->user) {
		kfree(srv);
		return -ENOMEM;
	}
	lsw_inst_get(inst);
	srv->inst = inst;
	kref_init(&srv->ref);
	spin_lock_init(&srv->lock);
	INIT_LIST_HEAD(&srv->pending);
	init_waitqueue_head(&srv->wq);
	mutex_init(&srv->serve_lock);
	xa_init_flags(&srv->channels, XA_FLAGS_ALLOC1);
	xa_init_flags(&srv->tables, XA_FLAGS_ALLOC1);

	fd = anon_inode_getfd("lsw-server", &server_fops, srv, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		kref_put(&srv->ref, server_free);
	return fd;
}
