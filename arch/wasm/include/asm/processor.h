#ifndef _WASM_PROCESSOR_H
#define _WASM_PROCESSOR_H

#include <asm/bug.h>
#include <asm/current.h>
#include <asm/globals.h>
#include <asm/thread_info.h>
#include <asm/wasm_imports.h>

struct task_struct;

void cpu_relax(void);

#define current_text_addr() wasm_kernel_return_address(-1)

static inline unsigned long thread_saved_pc(struct task_struct *tsk)
{
	BUG();
	return 0;
}

static inline void prepare_to_copy(struct task_struct *tsk)
{
	BUG();
}

static inline unsigned long __get_wchan(struct task_struct *p)
{
	BUG();
	return 0;
}

static inline void flush_thread(void)
{
}

struct thread_struct {};

#define INIT_THREAD \
	{           \
	}

#define task_pt_regs(task) ((struct pt_regs *)(task->stack + THREAD_SIZE) - 1)

/* Keep the last page unmapped so addresses cannot alias ERR_PTRs. */
#define TASK_SIZE 0xffff0000UL
#define TASK_UNMAPPED_BASE 0x40000000UL
#define STACK_TOP TASK_SIZE
#define STACK_TOP_MAX STACK_TOP

#define KSTK_EIP(tsk) (0)
#define KSTK_ESP(tsk) (0)

#define on_thread_stack() \
	((unsigned long)(current->stack - get_stack_pointer()) < THREAD_SIZE)

#endif
