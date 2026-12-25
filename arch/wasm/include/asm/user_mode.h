/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _WASM_USER_MODE_H
#define _WASM_USER_MODE_H

#include <asm/thread_info.h>
#include <linux/atomic.h>
#include <linux/compiler.h>

void wasm_enter_kernel_slow(struct thread_info *ti);
void wasm_enter_user_slow(struct thread_info *ti);
void wasm_interrupt_user(int cpu);

/* For the watchdog, see user_mode.c. */
void wasm_watch_busy_cpu(void);
void wasm_watch_idle_cpu(void);
bool wasm_watch_deadline(u64 deadline_ns);

static __always_inline atomic_long_t *wasm_ti_flags(struct thread_info *ti)
{
	return (atomic_long_t *)&ti->flags;
}

/*
 * Every way out of user code comes through here before it touches any other
 * kernel memory, the shadow stack included. Waits while an interrupt has the
 * task, for ever if that killed it.
 */
static __always_inline void wasm_enter_kernel(struct thread_info *ti)
{
	unsigned long flags = raw_atomic_long_fetch_andnot(_TIF_USER_MODE,
							   wasm_ti_flags(ti));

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
	unsigned long flags = raw_atomic_long_fetch_or(_TIF_USER_MODE,
						       wasm_ti_flags(ti));

	if (unlikely(flags & _TIF_SIGPENDING))
		wasm_enter_user_slow(ti);
}

#endif
