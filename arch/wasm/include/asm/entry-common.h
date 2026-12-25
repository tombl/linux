#ifndef _WASM_ENTRY_COMMON_H
#define _WASM_ENTRY_COMMON_H

#include <asm/thread_info.h>
#include <asm/tmap.h>
#include <linux/sched/signal.h>

#define ARCH_EXIT_TO_USER_MODE_WORK _TIF_TABLE_SYNC

static __always_inline void arch_exit_to_user_mode_work(struct pt_regs *regs,
							unsigned long ti_work)
{
	/* Leaves by the loop's next look at the flags. */
	if (ti_work & _TIF_TABLE_SYNC && wasm_table_sync())
		force_fatal_sig(SIGSEGV);
}
#define arch_exit_to_user_mode_work arch_exit_to_user_mode_work

#endif
