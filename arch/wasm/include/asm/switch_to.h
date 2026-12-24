/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_WASM_SWITCH_TO_H
#define _ASM_WASM_SWITCH_TO_H

#include <asm/globals.h>
#include <asm-generic/switch_to.h>

#define arch_task_dead()	wasm_set_thread_done(true)

/*
 * Whether each cpu's worker runs all the threads bound to the cpu, see
 * process.c. False on a host that lacks WebAssembly stack switching.
 */
extern bool wasm_cpu_stacks;

void wasm_start_cpu(void (*fn)(void *), void *arg);

#endif
