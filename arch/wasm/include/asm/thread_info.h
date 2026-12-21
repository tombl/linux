#ifndef _WASM_THREAD_INFO_H
#define _WASM_THREAD_INFO_H

#include <asm/page.h>
#include <linux/types.h>

struct kernel_siginfo;
struct mm_struct;
struct task_bootstrap_args;

#define WASM_CPU_PARKED		(-1)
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
	unsigned long tp_value;
	struct wasm_user_tlb *translations;
	struct mm_struct *translations_mm;
	u64 translations_generation;
	const struct kernel_siginfo *active_siginfo;
	/* A signal handler escaped; rethrow on the way out of the syscall. */
	unsigned int handler_escaped;
	/* Counts SA_WASM_CANCEL handlers run, for wasm_do_syscall(). */
	unsigned int cancel_signals;
	/* Set from copy_thread() until the task's worker first runs it. */
	struct task_bootstrap_args *bootstrap;
	/* An exec replaced the user image in place; restart it on the way out. */
	bool exec_restart;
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
		.tp_value = U32_MAX,                 \
		.active_siginfo = NULL,              \
		.exec_restart = false,               \
	}

#include <asm-generic/thread_info_tif.h>

#endif
