#ifndef _WASM_TIMER_H
#define _WASM_TIMER_H

#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/percpu.h>

/*
 * The clockevent deadline of each cpu, in host nanoseconds, or 0 when none is
 * armed. TIMER_DUE is a hint that the deadline is due or close, see
 * wasm_timer_check().
 */
#define TIMER_DUE	BIT_ULL(63)
DECLARE_PER_CPU(atomic64_t, timer_deadline_ns);

void wasm_timer_poll(void);

/*
 * A running task never enters arch_cpu_idle, so the per-cpu deadline armed by
 * the clockevent's set_next_event would only be noticed once the cpu next goes
 * idle. That starves timers for a busy task: setitimer()/alarm() and per-process
 * posix timers program an hrtimer whose expiry raises SIGALRM, but with nothing
 * polling the deadline the hrtimer never fires while the task keeps running (or
 * spins in a tight syscall loop), so the signal is never delivered.
 *
 * So every syscall polls the deadline, as it enters the kernel and once it is
 * done. The two polls also tell the tick whose time it samples: a deadline seen
 * on entry passed in user code, and one seen after the syscall in the kernel.
 *
 * Reading the host clock is a large part of the cost of a cheap syscall, so
 * only a deadline marked TIMER_DUE is polled: the timer thread marks each one
 * shortly before it expires. If the task does not enter the kernel for longer,
 * another worker polls, see user_mode.c.
 */
static __always_inline void wasm_timer_check(void)
{
	/* wasm has no asynchronous interrupts, so this task stays on this cpu */
	if (atomic64_read(raw_cpu_ptr(&timer_deadline_ns)) & TIMER_DUE)
		wasm_timer_poll();
}

#endif
