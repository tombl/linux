/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _WASM_USER_MODE_H
#define _WASM_USER_MODE_H

#include <asm/thread_info.h>
#include <linux/compiler.h>

void wasm_enter_kernel_slow(struct thread_info *ti);
void wasm_enter_user_slow(struct thread_info *ti);
void wasm_interrupt_user(int cpu);

/*
 * Every way out of user code comes through here before it touches any other
 * kernel memory, the shadow stack included. Waits while an interrupt has the
 * task, for ever if that killed it.
 */
static __always_inline void wasm_enter_kernel(struct thread_info *ti)
{
	unsigned long flags = __atomic_fetch_and(&ti->flags, ~_TIF_USER_MODE,
						 __ATOMIC_SEQ_CST);

	if (unlikely((flags & (_TIF_USER_MODE | _TIF_USER_MOVED)) !=
		     _TIF_USER_MODE))
		wasm_enter_kernel_slow(ti);
}

/*
 * The last step before user code. A fatal signal raised before this did not
 * see the task in user mode, so it is dealt with here.
 */
static __always_inline void wasm_enter_user(struct thread_info *ti)
{
	unsigned long flags = __atomic_fetch_or(&ti->flags, _TIF_USER_MODE,
						__ATOMIC_SEQ_CST);

	if (unlikely(flags & _TIF_SIGPENDING))
		wasm_enter_user_slow(ti);
}

#endif
