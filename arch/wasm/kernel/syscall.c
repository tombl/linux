#include <asm/user_mode.h>
#include <linux/entry-common.h>
#include <linux/rcupdate.h>
#include <linux/syscalls.h>
#include <asm/irq.h>
#include <asm/wasm_imports.h>

#define sys_mmap2 sys_wasm_mmap2
#define sys_sigaltstack sys_wasm_sigaltstack
#undef __SYSCALL
#define __SYSCALL(nr, sym) asmlinkage long sym(const struct pt_regs *regs);
#include <asm/unistd.h>

typedef asmlinkage long (*syscall_handler_t)(const struct pt_regs *regs);

#undef __SYSCALL
#define __SYSCALL(nr, sym) [nr] = (syscall_handler_t)sym,

syscall_handler_t syscall_table[__NR_syscalls] = {
	[0 ... __NR_syscalls - 1] = (syscall_handler_t)sys_ni_syscall,
#include <asm/unistd.h>
#undef sys_sigaltstack
#undef sys_mmap2
};

static noinline long wasm_do_syscall(long nr, unsigned long arg0,
				     unsigned long arg1, unsigned long arg2,
				     unsigned long arg3, unsigned long arg4,
				     unsigned long arg5)
{
	struct pt_regs *regs = current_pt_regs();
	struct thread_info *ti = current_thread_info();
	bool cancellation_point = nr & __WASM_SYSCALL_CP;
	/*
	 * A snapshot rather than a flag cleared here, because a handler that
	 * runs during this syscall can make a nested cancellation point.
	 */
	unsigned int cancel_signals = ti->cancel_signals;

	nr &= ~__WASM_SYSCALL_CP;

	regs->syscall_args[0] = arg0;
	regs->syscall_args[1] = arg1;
	regs->syscall_args[2] = arg2;
	regs->syscall_args[3] = arg3;
	regs->syscall_args[4] = arg4;
	regs->syscall_args[5] = arg5;

	for (;;) {
		/*
		 * WebAssembly has no asynchronous trap from user mode.  Reaching
		 * this boundary therefore proves that the CPU passed through a
		 * userspace RCU quiescent state.  It also gives the generic entry
		 * code the IRQ-disabled state it expects.
		 */
		local_irq_disable();
		rcu_note_context_switch(false);
		regs->user_mode = 0;
		nr = syscall_enter_from_user_mode(regs, nr);
		regs->syscall_nr = nr;
		regs->restart_syscall_nr = -1;

		/*
		 * Deliver timers armed against a busy task that only enters the
		 * kernel for syscalls; nothing else polls the clockevent deadline
		 * for it.
		 */
		wasm_timer_check();

		if (nr < 0 || nr >= ARRAY_SIZE(syscall_table))
			regs->syscall_return = -ENOSYS;
		else
			regs->syscall_return = syscall_table[nr](regs);

		syscall_exit_to_user_mode(regs);
		regs->user_mode = 1;

		if (unlikely(current_thread_info()->exec_restart)) {
			current_thread_info()->exec_restart = false;
			/* The handler that called execve, if any, is gone. */
			current_thread_info()->active_siginfo = NULL;
			wasm_user_unwind();
		}

		if (regs->restart_syscall_nr < 0)
			return regs->syscall_return;

		/*
		 * Native libc leaves a cancelled cancellation point by rewriting
		 * the interrupted PC. Here, refuse the restart instead, so the
		 * caller sees -EINTR and acts on its cancel flag. Checking after
		 * the whole signal-exit loop also catches a cancel signal that a
		 * nested handler's own syscall consumed.
		 */
		if (cancellation_point && ti->cancel_signals != cancel_signals)
			return -EINTR;

		nr = regs->restart_syscall_nr;
	}
}

void wasm_finish_handler_escape(void);

/*
 * Userspace imports this export as linux.syscall, and the host links it
 * directly, so a syscall is a wasm-to-wasm call with no JS frame. The number,
 * the six argument slots and the result are longs, so the signature is
 * (i32, i32 x 6) -> i32 on wasm32. See asm/syscall_wrapper.h for how a 64-bit
 * argument spans two slots.
 *
 * Exec unwinds to run_user(), which enters the new image with the
 * old image's shadow stack reclaimed.
 *
 * A signal handler that escaped through an exception, such as siglongjmp(),
 * left the kernel frames beneath it to finish normally. Its exception is
 * rethrown here, after the inner call has returned, so this frame keeps
 * nothing on the shadow stack.
 */
__attribute__((export_name("syscall"))) long
wasm_syscall(long nr, unsigned long arg0, unsigned long arg1,
	     unsigned long arg2, unsigned long arg3, unsigned long arg4,
	     unsigned long arg5)
{
	struct thread_info *ti = current_thread_info();
	long ret;

	wasm_leave_user();
	ret = wasm_do_syscall(nr, arg0, arg1, arg2, arg3, arg4, arg5);
	wasm_enter_user();
	if (unlikely(ti->handler_escaped)) {
		ti->handler_escaped = 0;
		wasm_finish_handler_escape();
		wasm_user_rethrow();
	}
	return ret;
}

/*
 * The generic implementation queries the unavailable wasm userspace stack
 * pointer and traps. Until alternate signal stacks are implementable, expose
 * the unsupported syscall honestly instead.
 */
SYSCALL_DEFINE0(wasm_sigaltstack)
{
	return -ENOSYS;
}

SYSCALL_DEFINE1(set_thread_area, unsigned long, addr)
{
	struct thread_info *ti = task_thread_info(current);
	ti->tp_value = addr;
	return 0;
}

__attribute__((export_name("get_thread_area"))) unsigned long
wasm_get_thread_area(void)
{
	struct thread_info *ti = task_thread_info(current);
	return ti->tp_value;
}

/* mmap2 offsets use 4 KiB units independently of the Linux page size. */
SYSCALL_DEFINE6(wasm_mmap2, unsigned long, addr, unsigned long, len,
		unsigned long, prot, unsigned long, flags,
		unsigned long, fd, unsigned long, offset)
{
	if (offset & (~PAGE_MASK >> 12))
		return -EINVAL;
	return ksys_mmap_pgoff(addr, len, prot, flags, fd,
			       offset >> (PAGE_SHIFT - 12));
}
