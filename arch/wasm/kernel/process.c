#include <asm/delay.h>
#include <asm/globals.h>
#include <asm/irq.h>
#include <asm/remote_vm.h>
#include <asm/spawn.h>
#include <asm/sysmem.h>
#include <asm/wasm_imports.h>
#include <linux/cred.h>
#include <linux/entry-common.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/sched/task.h>
#include <linux/wait_bit.h>

/*
 * A new task's worker may start long after copy_thread(), and copy_process()
 * can still fail after copy_thread(), for example when a fatal signal arrives
 * while a COPY clone sleeps for its snapshot. The failed task and its stack
 * are freed, so the worker must not wait on them, or it later runs whichever
 * task reuses that memory alongside that task's own worker. The worker and
 * exit_thread() agree on its fate through state, which lives here because
 * these arguments outlive the task:
 *
 *   PENDING -> STARTED -> RELEASED	the worker waits on the task, and is
 *					stopped by exit_thread()
 *   PENDING -> CANCELLED -> RELEASED	the fork failed before the worker
 *					started, and it never touches the task
 *
 * The worker frees these arguments once it runs the task. If it was STARTED,
 * exit_thread() waits for RELEASED and frees them. If CANCELLED, they wait
 * on bootstrap_orphans until a later copy_thread() finds them RELEASED.
 */
enum {
	BOOTSTRAP_PENDING,
	BOOTSTRAP_STARTED,
	BOOTSTRAP_CANCELLED,
	BOOTSTRAP_RELEASED,
};

struct task_bootstrap_args {
	struct task_struct *task;
	int (*fn)(void *);
	void *fn_arg;
	atomic_t state;
	/* Holds a reference while it counts in spawner's spawns_pending. */
	struct task_struct *spawner;
	/* On bootstrap_orphans while CANCELLED. */
	struct list_head orphan;
};

/*
 * A worker that has not started yet may never start, so a failed fork leaves
 * its arguments here, and later forks free those whose workers have left.
 */
static LIST_HEAD(bootstrap_orphans);
static DEFINE_SPINLOCK(bootstrap_orphans_lock);

static void free_released_orphans(void)
{
	struct task_bootstrap_args *args, *next;
	LIST_HEAD(released);

	spin_lock(&bootstrap_orphans_lock);
	list_for_each_entry_safe(args, next, &bootstrap_orphans, orphan) {
		if (atomic_read_acquire(&args->state) == BOOTSTRAP_RELEASED)
			list_move(&args->orphan, &released);
	}
	spin_unlock(&bootstrap_orphans_lock);

	list_for_each_entry_safe(args, next, &released, orphan)
		kfree(args);
}

static __always_inline void release_bootstrap(struct task_bootstrap_args *args)
{
	atomic_set_release(&args->state, BOOTSTRAP_RELEASED);
	__builtin_wasm_memory_atomic_notify(&args->state.counter, 1);
}

/*
 * A worker sends the worker it spawns its first message over a MessagePort
 * that reaches the new worker through the page. If the sending worker closes
 * before that message is delivered, Firefox drops it, though the port carries
 * its queued messages with it, and the new task never runs. A task's worker
 * closes when the task exits or hands itself to an exec successor, so wait
 * then until every worker it spawned without waiting has run its task.
 *
 * A COPY clone or exec successor reports to a spawn wait before its spawner
 * goes on, so only workers spawned with no wait count. One that a browser's
 * worker limit holds back may need some worker to exit, possibly this one, so
 * the wait is bounded.
 */
#define SPAWN_START_TIMEOUT (30 * HZ)

void wasm_wait_for_spawns(void)
{
	atomic_t *pending = &current_thread_info()->spawns_pending;

	if (!wait_var_event_timeout(pending, !atomic_read_acquire(pending),
				    SPAWN_START_TIMEOUT))
		pr_warn("%s (%d): closing its worker with %d spawned tasks yet to run\n",
			current->comm, task_pid_nr(current),
			atomic_read(pending));
}

/*
 * Stops counting a spawned task in its spawner's spawns_pending, once it runs
 * or once its fork fails. See wasm_wait_for_spawns().
 */
static void spawn_settled(struct task_struct *spawner)
{
	atomic_t *pending = &task_thread_info(spawner)->spawns_pending;

	if (atomic_dec_and_test(pending))
		wake_up_var(pending);
	put_task_struct(spawner);
}

/*
 * Undoes copy_thread() for a task that never ran: its fork failed. A task
 * that exits calls this on itself, and its worker closes after.
 */
void exit_thread(struct task_struct *tsk)
{
	struct thread_info *info = task_thread_info(tsk);
	struct task_bootstrap_args *args = info->bootstrap;

	if (info->image_cred) {
		put_cred(info->image_cred);
		info->image_cred = NULL;
	}
	if (tsk == current)
		wasm_wait_for_spawns();
	if (!args)
		return;
	info->bootstrap = NULL;

	/* The task never runs, so the spawner stops waiting for it now. */
	if (args->spawner) {
		spawn_settled(args->spawner);
		args->spawner = NULL;
	}

	if (atomic_cmpxchg(&args->state, BOOTSTRAP_PENDING,
			   BOOTSTRAP_CANCELLED) == BOOTSTRAP_PENDING) {
		spin_lock(&bootstrap_orphans_lock);
		list_add_tail(&args->orphan, &bootstrap_orphans);
		spin_unlock(&bootstrap_orphans_lock);
		return;
	}

	/*
	 * The worker waits on the task for a cpu. It needs none to leave, so
	 * wait here until it is off the task's stack, which the caller frees.
	 */
	atomic_set(&info->running_cpu, WASM_CPU_CANCELLED);
	__builtin_wasm_memory_atomic_notify(&info->running_cpu.counter, 1);
	while (atomic_read_acquire(&args->state) != BOOTSTRAP_RELEASED)
		__builtin_wasm_memory_atomic_wait32(&args->state.counter,
						    BOOTSTRAP_STARTED, -1);
	kfree(args);
}

int arch_dup_task_struct(struct task_struct *dst, struct task_struct *src)
{
	*dst = *src;
	atomic_set(&task_thread_info(dst)->running_cpu, WASM_CPU_PARKED);
	task_thread_info(dst)->context_mm = NULL;
	task_thread_info(dst)->released_mm = NULL;
	task_thread_info(dst)->active_siginfo = NULL;
	task_thread_info(dst)->handler_escaped = 0;
	task_thread_info(dst)->exec_handoff = false;
	task_thread_info(dst)->bootstrap = NULL;
	task_thread_info(dst)->exec_restart = false;
	task_thread_info(dst)->borrowed_user_memory = false;
	task_thread_info(dst)->copied_user_memory = false;
	task_thread_info(dst)->image_cred = NULL;
	task_thread_info(dst)->exec_preparing = false;
	atomic_set(&task_thread_info(dst)->spawns_pending, 0);
	task_thread_info(dst)->start_fn = NULL;
	task_thread_info(dst)->stack_cpu = -1;
	task_thread_info(dst)->kthread_reporting = false;
	return 0;
}

/*
 * Runs the task's user image until its entry point returns or faults. An exec
 * in place abandons the old image's frames, including the kernel frames of a
 * syscall whose signal handler called execve, so restart the new image on the
 * kernel stack as this frame found it.
 */
static void __noreturn run_user(void)
{
	void *sp = get_stack_pointer();

	while (wasm_user_call())
		set_stack_pointer(sp);

	// if we're here, either the thread returned from its entrypoint without exiting,
	// or its entrypoint threw an error (likely either an `unreachable` instruction being
	// executed, or an out of range memory access.)

	local_irq_enable();
	/* A fatal fault ends the whole process, not only the faulting thread. */
	do_group_exit(SIGSEGV);
}

/*
 * A worker costs its engine megabytes, and a suspended wasm stack kilobytes.
 * Threads bound to one cpu never run at the same time, so the worker that runs
 * the cpu's idle task runs them all, each on a stack of its own. A thread that
 * can move between cpus needs its own worker: a stack cannot leave its worker,
 * and two cpus cannot share one.
 *
 * A kthread runs first to report to its creator, which may then bind it to a
 * cpu, and starts its function when it is next woken. It keeps no stack in
 * between, so it reports from the worker of whichever cpu it runs on, and only
 * then is given the place it stays in.
 */
bool wasm_cpu_stacks __ro_after_init;

/* The thread that a cpu's worker should run next, once it has none. */
static DEFINE_PER_CPU(atomic_t, cpu_next_thread);

/*
 * A per-cpu kthread runs elsewhere while its cpu is offline. It then uses a
 * worker of its own, which it leaves as it parks.
 */
static bool runs_on_cpu_stack(struct task_struct *task, int cpu)
{
	return nr_cpu_ids == 1 ||
	       (kthread_is_per_cpu(task) &&
		cpumask_equal(task->cpus_ptr, cpumask_of(cpu)));
}

/*
 * Called by the cpu's worker with none of its stacks running: the stack
 * pointer may point to a freed stack, so this must not use it.
 */
__attribute__((export_name("next_thread"))) struct task_struct *
wasm_next_thread(void)
{
	atomic_t *next = this_cpu_ptr(&cpu_next_thread);
	unsigned int waits = 0;

	for (;;) {
		int task = atomic_xchg(next, 0);
		s64 wait_ms;

		if (task)
			return (struct task_struct *)task;
		wait_ms = wasm_kernel_next_wait_ms(waits++);
		__builtin_wasm_memory_atomic_wait32(
			&next->counter, 0,
			/* timeout: */ wait_ms < 0 ? -1 :
						     wait_ms * NSEC_PER_MSEC);
	}
}

static void noinline_for_stack __noreturn
start_thread_inner(struct task_struct *task, bool switched)
{
	struct thread_info *info = task_thread_info(task);
	int (*fn)(void *) = info->start_fn;
	int cpu = atomic_read(&info->running_cpu);

	BUG_ON(cpu < 0 || cpu >= nr_cpu_ids || cpu != info->cpu);
	set_current_cpu(cpu);
	/* Pairs with wasm_kthread_cpu_fixed(): stack_cpu is set by now. */
	smp_store_release(&info->start_fn, NULL);

	if (switched) {
		struct task_struct *prev = get_current_task_on(cpu);

		set_current_task(task);
		schedule_tail(prev);
	} else {
		set_current_task(task);
		local_irq_enable();
		preempt_enable();
	}

	/* The stack is in this cpu's worker, but the task is not bound to it. */
	if (info->kthread_reporting)
		migrate_disable();

	fn(info->start_arg);
	BUG();
}

/* Runs a task that holds no stack, after __switch_to() gave it a cpu. */
__attribute__((export_name("start_thread"))) void wasm_start_thread(void *arg)
{
	struct task_struct *task = arg;

	set_stack_pointer(task_pt_regs(task) - 1);
	start_thread_inner(task, true);
}

/* Goes on with a task that left its stack while it was running. */
static void restart_thread(void *arg)
{
	struct task_struct *task = arg;

	set_stack_pointer(task_pt_regs(task) - 1);
	start_thread_inner(task, false);
}

static void start_in_worker(struct task_struct *task, void (*entry)(void *))
{
	BUG_ON(wasm_kernel_spawn_worker(entry, task, task->comm,
					strnlen(task->comm, TASK_COMM_LEN),
					WASM_USER_MEMORY_NONE, NULL));
}

static int call_restart(void *restart)
{
	((void (*)(void))restart)();
	return 0;
}

/* See arch_kthread_sleep(). */
void wasm_kthread_sleep(void (*restart)(void))
{
	struct thread_info *info = current_thread_info();
	bool reporting = info->kthread_reporting;

	if (wasm_cpu_stacks) {
		/* Have __switch_to() drop this stack. */
		info->start_arg = restart;
		info->start_fn = call_restart;
	}
	if (reporting) {
		info->kthread_reporting = false;
		migrate_enable();
	}
	schedule_preempt_disabled();

	/* It was woken before it could sleep, so it still has its stack. */
	if (reporting && !runs_on_cpu_stack(current, smp_processor_id())) {
		local_irq_disable();
		info->stack_cpu = -1;
		start_in_worker(current, restart_thread);
		/* The new worker runs the task now, with this cpu. */
		wasm_kernel_halt_worker();
	}
	info->start_fn = NULL;
}

/*
 * Whether a sleeping kthread has a stack in its cpu's worker, or gets one there
 * when it starts, which another cpu may be about to do.
 */
bool wasm_kthread_cpu_fixed(struct task_struct *task)
{
	struct thread_info *info = task_thread_info(task);

	return kthread_is_per_cpu(task) &&
	       (smp_load_acquire(&info->start_fn) || info->stack_cpu >= 0);
}

/* Calls fn(arg), which becomes the cpu's idle task, in the cpu's worker. */
void wasm_start_cpu(void (*fn)(void *), void *arg)
{
	if (wasm_cpu_stacks)
		wasm_kernel_start_stack(fn, arg);
	else
		fn(arg);
}

struct task_struct *__switch_to(struct task_struct *from,
				struct task_struct *to)
{
	struct thread_info *from_info = task_thread_info(from);
	struct thread_info *to_info = task_thread_info(to);
	struct task_struct *prev;
	unsigned int waits = 0;
	bool leave = from_info->start_fn;
	bool start = to_info->start_fn;
	int cpu, other_cpu, stack_cpu;
	s64 wait_ms;

	if (start)
		to_info->stack_cpu = to_info->kthread_reporting ||
				     runs_on_cpu_stack(to, from_info->cpu) ?
					     from_info->cpu : -1;
	/* Read it now: once it has the cpu, the next task may run and exit. */
	stack_cpu = to_info->stack_cpu;
	BUG_ON(stack_cpu >= 0 && stack_cpu != from_info->cpu);

	cpu = atomic_xchg(&from_info->running_cpu, WASM_CPU_PARKED);
	BUG_ON(current != from);
	BUG_ON(cpu < 0 || cpu != get_current_cpu());

	/*
	 * Give the current cpu to the new worker. A remote request may have
	 * changed PARKED to REMOTE_WAKE concurrently; either negative state is
	 * unscheduled and may receive the cpu. If this consumes REMOTE_WAKE,
	 * the worker services the still-published request after waking.
	 */
	do {
		other_cpu = atomic_read(&to_info->running_cpu);
		BUG_ON(other_cpu >= 0);
	} while (atomic_cmpxchg(&to_info->running_cpu, other_cpu, cpu) !=
		 other_cpu);

	// wake the other worker:
	// pr_info("wake cpu=%i task=%p\n", cpu, to);
	if (stack_cpu >= 0) {
		atomic_t *next = per_cpu_ptr(&cpu_next_thread, cpu);

		atomic_set(next, (int)to);
		__builtin_wasm_memory_atomic_notify(&next->counter, 1);
	} else if (start) {
		start_in_worker(to, wasm_start_thread);
	} else {
		BUG_ON(__builtin_wasm_memory_atomic_notify(
			       &to_info->running_cpu.counter,
			       /* at most, wake up: */ 1) > 1);
	}

	// pr_info("waiting cpu=%i task=%p in switch\n", cpu, from);

	/*
	 * do_task_dead() sets this. The host may give this worker, with the same
	 * instance, another task, which must not halt at its first switch.
	 */
	if (wasm_get_thread_done()) {
		wasm_set_thread_done(false);
		wasm_kernel_halt_worker();
	}
	/* The kthread restarts when it is next woken. */
	if (leave)
		wasm_kernel_halt_worker();

	if (from_info->stack_cpu >= 0) {
		void *sp = get_stack_pointer();

		wasm_kernel_switch_stack(from);
		set_stack_pointer(sp);
	}

	/*
	 * This task no longer owns a logical CPU. Service after publishing the
	 * parked state so a concurrent requester either sees its request here
	 * or changes the waited-on value to REMOTE_WAKE below.
	 */
	wasm_service_remote_request(from);

	// sleep this worker:
	for (;;) {
		cpu = atomic_read(&from_info->running_cpu);
		if (cpu >= 0)
			break;
		if (cpu == WASM_CPU_REMOTE_WAKE) {
			/*
			 * Acknowledge before servicing. Clearing afterward could
			 * erase the kick belonging to a newly-published request.
			 */
			if (atomic_cmpxchg(&from_info->running_cpu,
					   WASM_CPU_REMOTE_WAKE,
					   WASM_CPU_PARKED) ==
			    WASM_CPU_REMOTE_WAKE)
				wasm_service_remote_request(from);
			continue;
		}

		BUG_ON(cpu != WASM_CPU_PARKED);
		wait_ms = wasm_kernel_next_wait_ms(waits++);
		__builtin_wasm_memory_atomic_wait32(
			&from_info->running_cpu.counter,
			/* block if the value is: */ WASM_CPU_PARKED,
			/* timeout: */ wait_ms < 0 ? -1 :
						     wait_ms * NSEC_PER_MSEC);
	}

	BUG_ON(cpu >= nr_cpu_ids || cpu != from_info->cpu);
	set_current_cpu(cpu);
	prev = get_current_task_on(cpu);
	set_current_task(from);
	wasm_service_remote_request(from);

	// pr_info("woke up cpu=%i task=%p in switch\n", cpu, from);

	return prev;
}

/* Returns only if the task's fork failed, see exit_thread(). */
static void noinline_for_stack task_entry_inner(struct task_bootstrap_args *args)
{
	struct task_struct *task = args->task;
	int (*fn)(void *) = args->fn;
	int fn_ret;
	void *fn_arg = args->fn_arg;
	struct thread_info *info = task_thread_info(task);
	struct task_struct *prev, *spawner;
	unsigned int waits = 0;
	int cpu, ret;
	s64 wait_ms;

	// early_printk("                       waiting cpu=%i task=%p in entry\n",
	// 	     atomic_read(&info->running_cpu), task);

	// if we don't currently have a cpu, wait for one
	for (;;) {
		cpu = atomic_read(&info->running_cpu);
		if (cpu >= 0)
			break;
		if (cpu == WASM_CPU_CANCELLED)
			return;
		if (cpu == WASM_CPU_REMOTE_WAKE) {
			if (atomic_cmpxchg(&info->running_cpu,
					   WASM_CPU_REMOTE_WAKE,
					   WASM_CPU_PARKED) ==
			    WASM_CPU_REMOTE_WAKE)
				wasm_service_remote_request(task);
			continue;
		}

		BUG_ON(cpu != WASM_CPU_PARKED);
		wait_ms = wasm_kernel_next_wait_ms(waits++);
		ret = __builtin_wasm_memory_atomic_wait32(
			&info->running_cpu.counter,
			/* block if the value is: */ WASM_CPU_PARKED,
			/* timeout: */ wait_ms < 0 ? NSEC_PER_SEC :
						     wait_ms * NSEC_PER_MSEC);
		if (ret == 2 && wait_ms < 0 &&
		    atomic_read(&info->running_cpu) < 0)
			early_printk("task %p %s %d is waiting for cpu in entry\n",
				     task, task->comm, task->pid);
	}

	BUG_ON(cpu >= nr_cpu_ids || cpu != info->cpu);
	set_current_cpu(cpu);

	prev = get_current_task_on(raw_smp_processor_id());
	set_current_task(task);
	wasm_service_remote_request(task);

	/* Only exit_thread() clears it, for a task that never gets a cpu. */
	spawner = args->spawner;
	info->bootstrap = NULL;
	kfree(args);

	// early_printk(
	// 	"                       woke up cpu=%i task=%p prev=%p kcpu=%i in entry\n",
	// 	raw_smp_processor_id(), task, prev, info->cpu);

	schedule_tail(prev);

	if (spawner)
		spawn_settled(spawner);

	BUG_ON(!fn);

	// callback returns when the kernel thread execs a process
	fn_ret = fn(fn_arg);

	if (current_thread_info()->exec_handoff) {
		wasm_wait_for_spawns();
		wasm_user_exec_handoff();
	}

	run_user();
}

/*
 * Until the task is known to be live, this runs on no stack at all: a new
 * worker's stack pointer is shared by every worker that is starting.
 */
static void task_entry(void *arg)
{
	struct task_bootstrap_args *args = arg;

	if (atomic_cmpxchg(&args->state, BOOTSTRAP_PENDING,
			   BOOTSTRAP_STARTED) != BOOTSTRAP_PENDING) {
		release_bootstrap(args);
		wasm_kernel_halt_worker();
		return;
	}

	set_stack_pointer(task_pt_regs(args->task) - 1);
	task_entry_inner(args);

	/* The fork failed: leave without touching the task's stack again. */
	release_bootstrap(args);
	wasm_kernel_halt_worker();
}

/*
 * Exec runs the new image in a successor worker: each worker hosts one user
 * memory for its whole life, and ending the worker is the only way to release
 * that memory in every browser. The successor is spawned while exec can still
 * fail, and waits outside the kernel. Once the exec has succeeded, the old
 * worker hands over the task, still running on its logical CPU, and leaves
 * without touching the kernel stack again. The successor then completes the
 * return to userspace in the new image.
 *
 * The exception is a CLONE_VM child, whose worker hosts its parent's memory
 * until it execs: that exec runs in place, see load_wasm_binary(), and the
 * worker then hosts the child's own memory for the rest of its life.
 */
static void noinline_for_stack exec_entry_inner(struct task_struct *task)
{
	struct thread_info *info = task_thread_info(task);
	struct pt_regs *regs = task_pt_regs(task);
	int cpu = atomic_read(&info->running_cpu);

	BUG_ON(cpu < 0 || cpu >= nr_cpu_ids || cpu != info->cpu);
	set_current_cpu(cpu);
	set_current_task(task);

	info->exec_handoff = false;
	/* A signal handler that called execve was abandoned with the old image. */
	info->active_siginfo = NULL;
	/* Remote access can reach the new image through this worker now. */
	WRITE_ONCE(info->context_mm, task->mm);
	wasm_service_remote_request(task);

	syscall_exit_to_user_mode(regs);
	regs->user_mode = 1;
	run_user();
}

void wasm_exec_entry(void *arg)
{
	struct task_struct *task = arg;

	set_stack_pointer(task_pt_regs(task) - 1);
	exec_entry_inner(task);
}

/*
 * A spawn's result comes from the new worker, which may not start until
 * another worker exits: Firefox queues workers past its per-site limit. The
 * spawning task therefore sleeps on a completion and gives up its cpu, so the
 * tasks that would free a worker can run. The new worker stores its result
 * and raises spawn_irq; the handler completes every wait that has a result.
 * spawn_irq goes to an idle cpu where there is one: its target could be
 * running a long compute-bound process, and would hold every clone and exec
 * in the machine until that process's next syscall.
 */
static LIST_HEAD(spawn_waits);
static DEFINE_SPINLOCK(spawn_waits_lock);
static int spawn_irq = -1;

static irqreturn_t spawn_interrupt(int irq, void *dev_id)
{
	struct wasm_spawn_wait *wait, *next;
	unsigned long flags;

	spin_lock_irqsave(&spawn_waits_lock, flags);
	list_for_each_entry_safe(wait, next, &spawn_waits, node) {
		if (!READ_ONCE(wait->status))
			continue;
		list_del_init(&wait->node);
		complete(&wait->done);
	}
	spin_unlock_irqrestore(&spawn_waits_lock, flags);

	return IRQ_HANDLED;
}

static int __init spawn_wait_init(void)
{
	int irq = wasm_alloc_irq();
	int ret;

	if (irq < 0)
		return irq;
	ret = request_irq(irq, spawn_interrupt, 0, "wasm-spawn", NULL);
	if (ret) {
		wasm_free_irq(irq);
		return ret;
	}
	wasm_irq_prefer_idle_cpu(irq);
	spawn_irq = irq;
	return 0;
}
core_initcall(spawn_wait_init);

int wasm_spawn_worker_wait(void (*fn)(void *), void *arg, char *name,
			   size_t name_len, enum wasm_user_memory user_memory)
{
	struct wasm_spawn_wait wait = { .status = 0 };
	unsigned long flags;
	int ret;

	if (WARN_ON_ONCE(spawn_irq < 0))
		return -ENODEV;
	wait.irq = spawn_irq;
	init_completion(&wait.done);

	spin_lock_irqsave(&spawn_waits_lock, flags);
	list_add_tail(&wait.node, &spawn_waits);
	spin_unlock_irqrestore(&spawn_waits_lock, flags);

	ret = wasm_kernel_spawn_worker(fn, arg, name, name_len, user_memory,
				       &wait);
	if (!ret) {
		/*
		 * The new worker reads the parent's memory, so this cannot
		 * be interrupted: a COPY source must stay stable until then.
		 */
		wait_for_completion(&wait.done);
		ret = READ_ONCE(wait.status);
		ret = ret == 1 ? 0 : ret;
	}

	spin_lock_irqsave(&spawn_waits_lock, flags);
	list_del(&wait.node);
	spin_unlock_irqrestore(&spawn_waits_lock, flags);

	return ret;
}

int wasm_call_clone_fn(void *arg);

int copy_thread(struct task_struct *p, const struct kernel_clone_args *args)
{
	struct pt_regs *childregs = task_pt_regs(p);
	struct task_bootstrap_args *bootstrap_args;
	enum wasm_user_memory user_memory = WASM_USER_MEMORY_NONE;
	char name[TASK_COMM_LEN + 16] = { 0 };
	int name_len;
	int ret;

	memset(childregs, 0, sizeof(struct pt_regs));

	atomic_set(&task_thread_info(p)->running_cpu, WASM_CPU_PARKED);
	if (args->flags & CLONE_SETTLS)
		task_thread_info(p)->tp_value = args->tls;

	// don't spawn a worker for idle threads
	// this is probably a bad idea
	if (args->idle)
		return 0;

	/*
	 * __switch_to() finds a kthread its place when it first runs. Those
	 * that kthreadd creates report to their creator first.
	 */
	if (args->kthread && wasm_cpu_stacks) {
		task_thread_info(p)->start_fn = args->fn;
		task_thread_info(p)->start_arg = args->fn_arg;
		task_thread_info(p)->kthread_reporting =
			current == kthreadd_task;
		return 0;
	}

	bootstrap_args =
		kzalloc(sizeof(struct task_bootstrap_args), GFP_KERNEL);
	if (!bootstrap_args)
		return -ENOMEM;
	bootstrap_args->fn = args->fn;
	bootstrap_args->fn_arg = args->fn_arg;
	bootstrap_args->task = p;
	atomic_set(&bootstrap_args->state, BOOTSTRAP_PENDING);
	free_released_orphans();

	name_len = snprintf(name, ARRAY_SIZE(name), "%s (%d)", p->comm, p->pid);

	if (args->fn == wasm_call_clone_fn)
		user_memory = args->flags & CLONE_VM ?
			WASM_USER_MEMORY_SHARE : WASM_USER_MEMORY_COPY;
	if (user_memory != WASM_USER_MEMORY_NONE)
		task_thread_info(p)->context_mm = p->mm;
	/*
	 * A thread's exec ends the other threads, which leaves this worker the
	 * only user of the memory; another process sharing it lives on.
	 */
	if (user_memory == WASM_USER_MEMORY_SHARE &&
	    !(args->flags & CLONE_THREAD))
		task_thread_info(p)->borrowed_user_memory = true;

	/*
	 * A copy must not race a foreign write, such as a ptrace poke, into the
	 * memory being snapshotted. Holding the mm's remote-access mutex keeps
	 * any request from being published until the copy is complete.
	 */
	if (user_memory == WASM_USER_MEMORY_COPY) {
		mutex_lock(&current->mm->context.remote.mutex);
		ret = wasm_spawn_worker_wait(&task_entry, bootstrap_args, name,
					     name_len, user_memory);
		mutex_unlock(&current->mm->context.remote.mutex);
	} else {
		/* Counted until the task runs or its fork fails. */
		bootstrap_args->spawner = get_task_struct(current);
		atomic_inc(&current_thread_info()->spawns_pending);
		ret = wasm_kernel_spawn_worker(&task_entry, bootstrap_args,
					       name, name_len, user_memory,
					       NULL);
	}
	if (ret) {
		if (bootstrap_args->spawner)
			spawn_settled(bootstrap_args->spawner);
		kfree(bootstrap_args);
		return ret;
	}

	task_thread_info(p)->bootstrap = bootstrap_args;
	/* COPY needs !CLONE_VM, so the snapshot is this process's alone. */
	if (user_memory == WASM_USER_MEMORY_COPY)
		task_thread_info(p)->copied_user_memory = true;
	/* exit_thread() puts it, even if the fork fails after this. */
	if (task_thread_info(p)->borrowed_user_memory ||
	    task_thread_info(p)->copied_user_memory)
		task_thread_info(p)->image_cred = get_cred(p->cred);
	return 0;
}
