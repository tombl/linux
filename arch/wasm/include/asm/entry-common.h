#ifndef _WASM_ENTRY_COMMON_H
#define _WASM_ENTRY_COMMON_H

#include <asm/code.h>
#include <asm/thread_info.h>

#define ARCH_EXIT_TO_USER_MODE_WORK _TIF_CODE_SYNC

static __always_inline void arch_exit_to_user_mode_work(struct pt_regs *regs,
							unsigned long ti_work)
{
	if (ti_work & _TIF_CODE_SYNC)
		wasm_code_sync();
}
#define arch_exit_to_user_mode_work arch_exit_to_user_mode_work

#endif
