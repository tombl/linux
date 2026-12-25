// SPDX-License-Identifier: GPL-2.0-only
/*
 * Interrupts for a cpu that runs user code.
 *
 * Nothing interrupts Wasm code, so a cpu in a loop without system calls would
 * take no tick, run no other task and never see that its task was killed. But
 * the worker in that loop holds nothing of the kernel's: no lock, no per-cpu
 * state, and none of the kernel stack below user_sp. So another worker can be
 * the task for a while. It takes the interrupts of the task's cpu on the
 * task's kernel stack, and gives the cpu to other tasks if the scheduler wants
 * that. Then it hands the task back, or runs its exit if it was killed.
 * Meanwhile the user code runs on, and if it enters the kernel, waits there.
 *
 * TIF_USER_MODE decides who has the task. The worker sets it as the last thing
 * before user code, and clears it as the first thing after. An interrupt
 * exchanges it for TIF_USER_BORROWED, and back. All of these are atomic
 * operations on one word, so exactly one of the two takes the bit.
 *
 * TIF_SIGPENDING is in that word too. A fatal signal sets it, then looks for
 * TIF_USER_MODE, and interrupts the cpu if it finds that. Otherwise the bit is
 * set after the signal, and whoever sets it sees the signal.
 *
 * The worker of a killed task runs user code until the host has ended it, and
 * may yet look at its task's flags, so the task_struct outlives it. Nothing
 * else waits for its end, unless it could still write to memory that others
 * use.
 *
 * SIGKILL interrupts a cpu at once. Otherwise the watchdog does it, for a cpu
 * that has ignored its tick for TIMER_OVERDUE_NS. It is a worker of its own
 * that belongs to no cpu, as every cpu may be in such a loop.
 */

#include <asm/globals.h>
#include <asm/irq.h>
#include <asm/processor.h>
#include <asm/spawn.h>
#include <asm/user_mode.h>
#include <asm/wasm_imports.h>
#include <linux/entry-common.h>
#include <linux/interrupt.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>

/* No stack here either, until the task is this worker's again. */
void wasm_enter_kernel_slow(struct thread_info *ti)
{
	unsigned long flags;
	unsigned int waits = 0;

	for (;;) {
		s64 wait_ms;

		flags = __atomic_fetch_and(&ti->flags, ~_TIF_USER_MODE,
					   __ATOMIC_SEQ_CST);
		if (!(flags & _TIF_USER_BORROWED))
			break;
		wait_ms = wasm_kernel_next_wait_ms(waits++);
		__builtin_wasm_memory_atomic_wait32(
			(int *)&ti->flags, (int)flags,
			wait_ms < 0 ? -1 : wait_ms * NSEC_PER_MSEC);
	}

	/*
	 * An interrupt may have moved the task to another cpu. Or this is a
	 * trap or an unwind out of kernel code, which changes nothing here.
	 */
	__atomic_fetch_and(&ti->flags, ~_TIF_USER_MOVED, __ATOMIC_SEQ_CST);
	set_current_cpu(atomic_read(&ti->running_cpu));
}

static void __noreturn die(int sig)
{
	struct ksignal ksig;

	current_pt_regs()->user_mode = 0;
	/* SIGKILL also stands for a group exit, and does not return from here. */
	if (sig == SIGKILL)
		get_signal(&ksig);
	do_group_exit(sig);
}

static void __noreturn noinline die_at_user_mode(void)
{
	local_irq_disable();
	enter_from_user_mode(current_pt_regs());
	local_irq_enable();
	die(SIGKILL);
}

void wasm_enter_user_slow(struct thread_info *ti)
{
	/* The next syscall delivers any other signal. */
	if (!fatal_signal_pending(current))
		return;
	wasm_enter_kernel(ti);
	die_at_user_mode();
}

/*
 * Whether another process will use this memory once the task is gone. None that
 * shares it can appear any more.
 */
static bool memory_outlives_task(void)
{
	struct task_struct *group, *task;
	bool outlives = false;

	rcu_read_lock();
	for_each_process_thread(group, task) {
		if (READ_ONCE(task->mm) == current->mm &&
		    !same_thread_group(task, current))
			outlives = true;
	}
	rcu_read_unlock();
	return outlives;
}

static void end_lost_worker(u32 worker)
{
	/* The messages to the workers it spawned must arrive first. */
	wasm_wait_for_spawns();

	if (memory_outlives_task()) {
		struct wasm_spawn_wait wait = { .status = 0 };

		wasm_start_wait(&wait);
		wasm_kernel_end_worker(worker, &wait);
		wait_for_completion(&wait.done);
		wasm_finish_wait(&wait);
	} else {
		struct wasm_spawn_wait *wait;

		wait = kzalloc(sizeof(*wait), GFP_KERNEL | __GFP_NOFAIL);
		wait->task = get_task_struct(current);
		wasm_start_wait(wait);
		wasm_kernel_end_worker(worker, wait);
	}
}

/* Runs the exit of a killed task in this worker instead of its own. */
static void __noreturn exit_borrowed_task(int sig)
{
	struct thread_info *info = current_thread_info();
	u32 lost_worker = info->worker;

	info->worker = wasm_kernel_worker_id();
	/* This worker does not have the task's user memory. */
	WRITE_ONCE(info->context_mm, NULL);
	info->active_siginfo = NULL;

	end_lost_worker(lost_worker);
	die(sig);
}

/*
 * A signal that ends current, or 0. The sender turns most of these into
 * SIGKILL, but not those that would dump core, nor for a task that has another
 * signal pending and no cpu. A signal with a handler waits for a system call.
 */
static int pending_fatal_signal(void)
{
	struct sigpending *pending[] = { &current->pending,
					 &current->signal->shared_pending };

	if (fatal_signal_pending(current))
		return SIGKILL;
	if (!signal_pending(current) || current->ptrace ||
	    current->signal->flags & SIGNAL_UNKILLABLE)
		return 0;

	guard(spinlock_irq)(&current->sighand->siglock);
	for (int i = 0; i < ARRAY_SIZE(pending); i++) {
		sigset_t skip = current->blocked;
		int sig;

		while ((sig = next_signal(pending[i], &skip))) {
			if (sig_fatal(current, sig))
				return sig;
			sigaddset(&skip, sig);
		}
	}
	return 0;
}

/* Takes the interrupts of current's cpu. Does not return if it was killed. */
static void noinline_for_stack take_interrupts(void)
{
	struct pt_regs *regs = current_pt_regs();
	int sig;

	local_irq_disable();
	regs->user_mode = 1;
	enter_from_user_mode(regs);
	rcu_note_context_switch(false);
	wasm_timer_check();
	/* takes them */
	local_irq_enable();

	while (need_resched())
		schedule();

	sig = pending_fatal_signal();
	if (sig)
		exit_borrowed_task(sig);

	local_irq_disable();
	exit_to_user_mode();
}

/* Fails if there is more to do. */
static __always_inline bool hand_back(struct thread_info *ti, int old_cpu)
{
	unsigned long old = __atomic_load_n(&ti->flags, __ATOMIC_SEQ_CST);
	unsigned long new;

	do {
		if (old & (_TIF_NEED_RESCHED | _TIF_NEED_RESCHED_LAZY))
			return false;
		if (old & _TIF_SIGPENDING && fatal_signal_pending(current))
			return false;
		new = (old & ~_TIF_USER_BORROWED) | _TIF_USER_MODE;
		if (get_current_cpu() != old_cpu)
			new |= _TIF_USER_MOVED;
	} while (!__atomic_compare_exchange_n(&ti->flags, &old, new, false,
					      __ATOMIC_SEQ_CST,
					      __ATOMIC_SEQ_CST));
	return true;
}

/* How many workers may look at a task that they do not hold. */
static atomic_t looking;

/*
 * The task that runs user code on @cpu is freed only after it has left the
 * cpu. So once this sees that nobody looks, nobody will find the task again.
 */
void arch_release_task_struct(struct task_struct *task)
{
	smp_mb();
	while (atomic_read(&looking))
		cpu_relax();
}

/* Takes the task that runs user code on @cpu from its worker. */
static __always_inline struct task_struct *borrow_task(int cpu)
{
	struct task_struct *task;
	unsigned long *flags, old;

	__atomic_fetch_add(&looking.counter, 1, __ATOMIC_SEQ_CST);
	task = get_current_task_on(cpu);
	flags = &task_thread_info(task)->flags;
	old = __atomic_load_n(flags, __ATOMIC_SEQ_CST);
	do {
		if (!(old & _TIF_USER_MODE)) {
			task = NULL;
			break;
		}
	} while (!__atomic_compare_exchange_n(
		flags, &old, (old & ~_TIF_USER_MODE) | _TIF_USER_BORROWED,
		false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
	__atomic_fetch_sub(&looking.counter, 1, __ATOMIC_SEQ_CST);
	return task;
}

/*
 * An interrupt worker is busy for as long as the task it holds has no cpu, so
 * there can be many. Those that are done wait here for the next interrupt: a
 * program that computes takes one every TIMER_OVERDUE_NS, and starting a worker
 * takes the host far longer than the interrupt itself.
 */
static DEFINE_PER_CPU(int, interrupt_requested);
/* Workers that wait and have not been given a request. */
static atomic_t idle_workers;
/* Requests given to waiting workers that have yet to wake up. */
static atomic_t wakeups;

static __always_inline void interrupt_cpu(int cpu)
{
	struct task_struct *task = borrow_task(cpu);
	struct thread_info *ti;

	if (!task)
		return;
	ti = task_thread_info(task);
	/* The task may have moved here from the cpu it borrowed. */
	cpu = atomic_read(&ti->running_cpu);
	set_stack_pointer(ti->user_sp);
	set_current_cpu(cpu);
	set_current_task(task);
	do {
		take_interrupts();
	} while (!hand_back(ti, cpu));
	/* The task may be gone by now, but a stray wakeup does no harm. */
	__builtin_wasm_memory_atomic_notify((int *)&ti->flags, 1);
}

/*
 * This has a stack only while it holds a task: a new worker's own stack
 * pointer is shared by every worker that is starting. So it calls nothing that
 * needs one, except from interrupt_cpu().
 */
static void interrupt_worker(void *unused)
{
	for (;;) {
		unsigned int waits = 0;
		int count;

		/* There are as many requests as workers looking for one. */
		for (int cpu = 0; cpu < nr_cpu_ids; cpu++) {
			/* A later request may come too late for this worker. */
			if (__atomic_exchange_n(
				    per_cpu_ptr(&interrupt_requested, cpu), 0,
				    __ATOMIC_SEQ_CST)) {
				interrupt_cpu(cpu);
				break;
			}
		}

		/* Keep no more than all cpus need at once. */
		count = __atomic_load_n(&idle_workers.counter, __ATOMIC_SEQ_CST);
		do {
			if (count >= (int)nr_cpu_ids)
				wasm_kernel_halt_worker();
		} while (!__atomic_compare_exchange_n(&idle_workers.counter,
						      &count, count + 1, false,
						      __ATOMIC_SEQ_CST,
						      __ATOMIC_SEQ_CST));

		count = __atomic_load_n(&wakeups.counter, __ATOMIC_SEQ_CST);
		for (;;) {
			if (!count) {
				s64 wait_ms = wasm_kernel_next_wait_ms(waits++);

				__builtin_wasm_memory_atomic_wait32(
					&wakeups.counter, 0,
					wait_ms < 0 ? -1 : wait_ms * NSEC_PER_MSEC);
				count = __atomic_load_n(&wakeups.counter,
							__ATOMIC_SEQ_CST);
			} else if (__atomic_compare_exchange_n(
					   &wakeups.counter, &count, count - 1,
					   false, __ATOMIC_SEQ_CST,
					   __ATOMIC_SEQ_CST)) {
				break;
			}
		}
	}
}

/*
 * Runs in the page: whoever interrupts may end its own worker before a message
 * from there reaches the new one.
 */
static void spawn_interrupt_worker(void *cpu)
{
	if (wasm_kernel_spawn_worker(interrupt_worker, NULL, "interrupt",
				     sizeof("interrupt") - 1,
				     WASM_USER_MEMORY_NONE, NULL))
		WRITE_ONCE(*per_cpu_ptr(&interrupt_requested, (long)cpu), 0);
}

/*
 * If @cpu runs user code, makes it take its interrupts soon. Needs no cpu: the
 * watchdog calls this too.
 */
void wasm_interrupt_user(int cpu)
{
	bool user_mode;

	atomic_inc(&looking);
	smp_mb();
	user_mode = READ_ONCE(task_thread_info(get_current_task_on(cpu))->flags) &
		    _TIF_USER_MODE;
	atomic_dec(&looking);

	if (!user_mode || xchg(per_cpu_ptr(&interrupt_requested, cpu), 1))
		return;
	if (atomic_dec_if_positive(&idle_workers) >= 0) {
		atomic_inc(&wakeups);
		__builtin_wasm_memory_atomic_notify(&wakeups.counter, 1);
	} else {
		wasm_kernel_run_on_main(spawn_interrupt_worker,
					(void *)(long)cpu);
	}
}

/*
 * A cpu that has ignored its tick for this long is in user code that makes no
 * system calls. An interrupt costs such a program some time, so these come at
 * a fraction of the tick's rate.
 */
#define TIMER_OVERDUE_NS	(100 * NSEC_PER_MSEC)

static void noinline_for_stack watch_cpus(void)
{
	unsigned int waits = 0;

	for (;;) {
		static int never;
		u64 now, wake;
		s64 wait_ms;
		int cpu;

		/* Costs nothing while all cpus are idle. */
		while (!atomic_read(&wasm_busy_cpus)) {
			wait_ms = wasm_kernel_next_wait_ms(waits++);
			__builtin_wasm_memory_atomic_wait32(
				&wasm_busy_cpus.counter, 0,
				wait_ms < 0 ? -1 : wait_ms * NSEC_PER_MSEC);
		}

		now = wasm_kernel_get_now_nsec();
		wake = now + TIMER_OVERDUE_NS;
		for_each_online_cpu(cpu) {
			u64 deadline = wasm_get_timer_deadline(cpu);

			if (!deadline)
				continue;
			deadline += TIMER_OVERDUE_NS;
			if ((s64)(deadline - now) <= 0)
				wasm_interrupt_user(cpu);
			else
				wake = min(wake, deadline);
		}
		/* Only for what the call itself does: this wait has an end. */
		wasm_kernel_next_wait_ms(waits++);
		__builtin_wasm_memory_atomic_wait32(&never, 0, wake - now);
	}
}

static u8 watchdog_stack[1024] __aligned(16);

static void watchdog(void *unused)
{
	set_stack_pointer(watchdog_stack + sizeof(watchdog_stack));
	watch_cpus();
}

static int __init watchdog_init(void)
{
	return wasm_kernel_spawn_worker(watchdog, NULL, "watchdog",
					sizeof("watchdog") - 1,
					WASM_USER_MEMORY_NONE, NULL);
}
core_initcall(watchdog_init);
