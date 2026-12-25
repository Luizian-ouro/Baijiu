// SPDX-License-Identifier: GPL-2.0-only
/*
 * lsw_syscall.c - raw NT system calls without signals
 *
 * Copy protection, anti-cheat and some runtimes issue the "syscall"
 * instruction themselves instead of calling ntdll.  User space has two ways to
 * intercept that, and both end in a SIGSYS: a seccomp filter, which also taxes
 * every ordinary Linux system call of the process, or Syscall User Dispatch,
 * which costs next to nothing until it triggers.
 *
 * We use the latter and remove the signal.  When a thread whose dispatch
 * selector is a struct lsw_syscall_desc makes a blocked call, the kernel is
 * about to call force_sig_info() with SYS_USER_DISPATCH; that call is diverted
 * here and turned into a jump to the user-space dispatcher.  Only blocked calls
 * get that far, so native system calls never see the hook.
 */
#include <linux/audit.h>
#include <linux/delay.h>
#include <linux/ftrace.h>
#include <linux/module.h>
#include <linux/percpu.h>
#include <linux/ptrace.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>
#include <linux/syscall_user_dispatch.h>
#include <linux/uaccess.h>

#include "lsw.h"

#if defined(CONFIG_X86_64) && defined(CONFIG_GENERIC_ENTRY) && \
	defined(CONFIG_DYNAMIC_FTRACE_WITH_ARGS)

static bool hooked;

/* Calls diverted by the callback that have not finished yet. */
static DEFINE_PER_CPU(long, inflight);

static bool desc_valid(const struct lsw_syscall_desc *desc)
{
	return desc->magic == LSW_SYSCALL_MAGIC && desc->dispatcher < TASK_SIZE_MAX;
}

/* Runs instead of force_sig_info(), in the context of the system call. */
static int lsw_redirect(struct kernel_siginfo *info)
{
	struct pt_regs *regs = current_pt_regs();
	struct lsw_syscall_desc desc;
	unsigned long sp = regs->sp - sizeof(u64);

	/*
	 * Read the descriptor again now that faults are fine; it was valid a
	 * moment ago.  syscall_rollback() has restored the call number in %rax.
	 */
	if (copy_from_user(&desc, (void __user *)current->syscall_dispatch.selector,
			   sizeof(desc)) ||
	    !desc_valid(&desc) ||
	    put_user((u64)regs->ip, (u64 __user *)sp)) {
		force_sig(SIGSEGV);
	} else {
		regs->sp = sp;
		regs->ip = desc.dispatcher;
		regs->cx = desc.dispatcher;	/* lets the exit path use SYSRET */
	}
	this_cpu_dec(inflight);
	return 0;
}

/*
 * Divert only what lsw_redirect() is certain to handle, because it has no way
 * to call the original.  If the descriptor happens to be paged out the thread
 * sees an ordinary SIGSYS, which user space has to handle anyway.
 */
static void notrace hook(unsigned long ip, unsigned long parent_ip,
			 struct ftrace_ops *op, struct ftrace_regs *fregs)
{
	struct kernel_siginfo *info = (void *)ftrace_regs_get_argument(fregs, 0);
	const void __user *udesc = (void __user *)current->syscall_dispatch.selector;
	struct lsw_syscall_desc desc;

	if (info->si_signo != SIGSYS || info->si_code != SYS_USER_DISPATCH)
		return;
	/*
	 * Leave int 0x80 and 32-bit code, which mean nothing to NT, and
	 * single-stepping, which would trap in the dispatcher, to user space.
	 */
	if (info->si_arch != AUDIT_ARCH_X86_64 || !user_64bit_mode(current_pt_regs()) ||
	    (current_pt_regs()->flags & X86_EFLAGS_TF))
		return;
	if (!udesc ||
	    copy_from_user_nofault(&desc, udesc, sizeof(desc)) || !desc_valid(&desc))
		return;

	this_cpu_inc(inflight);
	ftrace_regs_set_instruction_pointer(fregs, (unsigned long)lsw_redirect);
}

static struct ftrace_ops lsw_ops = {
	.func = hook,
	.flags = FTRACE_OPS_FL_IPMODIFY | FTRACE_OPS_FL_RECURSION |
#ifndef CONFIG_HAVE_DYNAMIC_FTRACE_WITH_ARGS
		 FTRACE_OPS_FL_SAVE_REGS |
#endif
		 FTRACE_OPS_FL_DYNAMIC,
};

int __init lsw_syscall_init(void)
{
	static char func[] = "force_sig_info";
	int ret;

	ret = ftrace_set_filter(&lsw_ops, func, strlen(func), 1);
	if (ret)
		return ret;
	ret = register_ftrace_function(&lsw_ops);
	if (ret) {
		ftrace_free_filter(&lsw_ops);
		return ret;
	}
	hooked = true;
	return 0;
}

void lsw_syscall_exit(void)
{
	if (!hooked)
		return;
	unregister_ftrace_function(&lsw_ops);
	ftrace_free_filter(&lsw_ops);
	/*
	 * No new calls are diverted from here on.  Wait for the ones under way,
	 * which may be asleep in a page fault, and then for the last of them to
	 * get past the instructions that follow the decrement.
	 */
	for (;;) {
		long sum = 0;
		int cpu;

		for_each_possible_cpu(cpu)
			sum += per_cpu(inflight, cpu);
		if (!sum)
			break;
		msleep(1);
	}
	synchronize_rcu_tasks();
}

bool lsw_syscall_available(void)
{
	return hooked;
}

#else

int __init lsw_syscall_init(void)
{
	return -EOPNOTSUPP;
}

void lsw_syscall_exit(void)
{
}

bool lsw_syscall_available(void)
{
	return false;
}

#endif
