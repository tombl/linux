#include <asm/delay.h>
#include <asm/globals.h>
#include <asm/remote_vm.h>
#include <asm/spawn.h>
#include <asm/sysmem.h>
#include <asm/wasm_imports.h>
#include <linux/entry-common.h>
#include <linux/interrupt.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/sched/task.h>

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

/* Undoes copy_thread() for a task that never ran: its fork failed. */
void exit_thread(struct task_struct *tsk)
{
	struct thread_info *info = task_thread_info(tsk);
	struct task_bootstrap_args *args = info->bootstrap;

	if (!args)
		return;
	info->bootstrap = NULL;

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
	task_thread_info(dst)->active_siginfo = NULL;
	task_thread_info(dst)->handler_escaped = 0;
	task_thread_info(dst)->exec_handoff = false;
	task_thread_info(dst)->bootstrap = NULL;
	task_thread_info(dst)->exec_restart = false;
	task_thread_info(dst)->exec_preparing = false;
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
	do_exit(SIGSEGV);
}

struct task_struct *__switch_to(struct task_struct *from,
				struct task_struct *to)
{
	struct thread_info *from_info = task_thread_info(from);
	struct thread_info *to_info = task_thread_info(to);
	struct task_struct *prev;
	int cpu, other_cpu;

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
	BUG_ON(__builtin_wasm_memory_atomic_notify(
		       &to_info->running_cpu.counter,
		       /* at most, wake up: */ 1) > 1);

	// pr_info("waiting cpu=%i task=%p in switch\n", cpu, from);

	// this is set to true in do_task_dead:
	if (wasm_get_thread_done())
		wasm_kernel_halt_worker();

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
		__builtin_wasm_memory_atomic_wait32(
			&from_info->running_cpu.counter,
			/* block if the value is: */ WASM_CPU_PARKED,
			/* timeout: */ -1);
	}

	BUG_ON(cpu >= nr_cpu_ids || cpu != from_info->cpu);
	set_current_cpu(cpu);
	prev = get_current_task_on(cpu);
	set_current_task(current);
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
	struct task_struct *prev;
	int cpu, ret;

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
		ret = __builtin_wasm_memory_atomic_wait32(
			&info->running_cpu.counter,
			/* block if the value is: */ WASM_CPU_PARKED,
			/* timeout: 1s */ 1000 * 1000 * 1000);
		if (ret == 2 && atomic_read(&info->running_cpu) < 0)
			early_printk("task %p %s %d is waiting for cpu in entry\n",
				     task, task->comm, task->pid);
	}

	BUG_ON(cpu >= nr_cpu_ids || cpu != info->cpu);
	set_current_cpu(cpu);

	prev = get_current_task_on(raw_smp_processor_id());
	set_current_task(task);
	wasm_service_remote_request(task);

	info->bootstrap = NULL;
	kfree(args);

	// early_printk(
	// 	"                       woke up cpu=%i task=%p prev=%p kcpu=%i in entry\n",
	// 	raw_smp_processor_id(), task, prev, info->cpu);

	schedule_tail(prev);

	BUG_ON(!fn);

	// callback returns when the kernel thread execs a process
	fn_ret = fn(fn_arg);

	/*
	 * A kernel thread that exec'd, such as init, enters its image here.
	 * The image was installed in place, see load_wasm_binary().
	 */
	if (info->exec_restart) {
		info->exec_restart = false;
		syscall_exit_to_user_mode(task_pt_regs(task));
		task_pt_regs(task)->user_mode = 1;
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
 * A spawn's result comes from the new worker, which may not start until
 * another worker exits: Firefox queues workers past its per-site limit. The
 * spawning task therefore sleeps on a completion and gives up its cpu, so the
 * tasks that would free a worker can run. The new worker stores its result
 * and raises spawn_irq; the handler completes every wait that has a result.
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

	/*
	 * Every user image lives in the machine's RAM behind the task's page
	 * tables, so a fork's worker shares the parent's module as a thread's
	 * does, and copy-on-write keeps the memory apart.
	 */
	if (args->fn == wasm_call_clone_fn) {
		user_memory = WASM_USER_MEMORY_SHARE;
		task_thread_info(p)->context_mm = p->mm;
	}

	ret = wasm_kernel_spawn_worker(&task_entry, bootstrap_args, name,
				       name_len, user_memory, NULL);
	if (ret) {
		kfree(bootstrap_args);
		return ret;
	}

	task_thread_info(p)->bootstrap = bootstrap_args;
	return 0;
}
