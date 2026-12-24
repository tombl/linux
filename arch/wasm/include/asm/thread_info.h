#ifndef _WASM_THREAD_INFO_H
#define _WASM_THREAD_INFO_H

#include <asm/page.h>
#include <linux/types.h>

struct kernel_siginfo;
struct mm_struct;
struct task_bootstrap_args;

/*
 * A remote wake changes the value parked workers wait on, so publishing a
 * request cannot race between their mailbox check and atomic.wait().
 */
#define WASM_CPU_PARKED		(-1)
#define WASM_CPU_REMOTE_WAKE	(-2)
/* The task's fork failed before it ever ran; its worker must leave. */
#define WASM_CPU_CANCELLED	(-3)

/* THREAD_SIZE is the size of the task_struct + kernel stack
 * This is asserted in setup, but the stack should be 1 page,
 * and a task_struct should be *way* less than a page big. */
#define THREAD_SIZE_ORDER 1
#define THREAD_SIZE (PAGE_SIZE << THREAD_SIZE_ORDER)

struct thread_info {
	unsigned long flags;
	unsigned long syscall_work; /* SYSCALL_WORK_ flags */
	int preempt_count;
	int cpu; // this is for the kernel
	atomic_t running_cpu; // negative means unscheduled
	/* The mm represented by this worker's local JS user context. */
	struct mm_struct *context_mm;
	/* The mm this task last finished with; see wasm_deactivate_mm(). */
	struct mm_struct *released_mm;
	unsigned long tp_value;
	const struct kernel_siginfo *active_siginfo;
	/* A signal handler escaped; rethrow on the way out of the syscall. */
	unsigned int handler_escaped;
	/* A successful exec has to move the task to its successor worker. */
	bool exec_handoff;
	/* Set from copy_thread() until the task's worker first runs it. */
	struct task_bootstrap_args *bootstrap;
	/* An exec replaced the user image in place; restart it on the way out. */
	bool exec_restart;
	/*
	 * This worker hosts another process's user memory: the task is a
	 * CLONE_VM child that has not exec'd yet. See load_wasm_binary().
	 */
	bool borrowed_user_memory;
	/*
	 * This worker made the task's user memory as a COPY clone's snapshot,
	 * and the task has not exec'd since. See exec_in_place().
	 */
	bool copied_user_memory;
	/*
	 * The credentials the task had when this worker took on its user
	 * memory, held while an exec may still run in place in this worker.
	 * See exec_in_place().
	 */
	const struct cred *image_cred;
	/* exec_prepare() is instantiating the new image; see wasm_syscall(). */
	bool exec_preparing;
	/*
	 * Workers this task's worker spawned whose tasks have yet to run. See
	 * wasm_wait_for_spawns().
	 */
	atomic_t spawns_pending;
	/* The host's name for the worker that runs this task. */
	u32 worker;
	/* The kernel stack pointer in user mode, below which an interrupt runs. */
	void *user_sp;
};

#ifndef current_thread_info
#include <asm/current.h>
#define current_thread_info() ((struct thread_info *)current)
#endif

#define INIT_THREAD_INFO(tsk)                        \
	{                                            \
		.flags = 0,                          \
		.preempt_count = INIT_PREEMPT_COUNT, \
		.cpu = 0,                            \
		.running_cpu = ATOMIC_INIT(0),       \
		.context_mm = NULL,                  \
		.released_mm = NULL,                 \
		.tp_value = U32_MAX,                 \
		.active_siginfo = NULL,              \
		.exec_handoff = false,               \
		.exec_restart = false,               \
		.borrowed_user_memory = false,       \
		.copied_user_memory = false,         \
		.image_cred = NULL,                  \
		.exec_preparing = false,             \
		.spawns_pending = ATOMIC_INIT(0),    \
	}

#include <asm-generic/thread_info_tif.h>

/*
 * TIF_USER_MODE: the task runs user code, and its worker touches no kernel
 * memory until it has cleared this bit.
 * TIF_USER_BORROWED: an interrupt has taken the task from there. The worker
 * that runs it does not have the task's user memory.
 * TIF_USER_MOVED: that left the task on another cpu. See user_mode.c.
 */
#define TIF_USER_MODE		16
#define _TIF_USER_MODE		BIT(TIF_USER_MODE)
#define TIF_USER_BORROWED	17
#define _TIF_USER_BORROWED	BIT(TIF_USER_BORROWED)
#define TIF_USER_MOVED		18
#define _TIF_USER_MOVED		BIT(TIF_USER_MOVED)

#endif
