/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_MMU_H
#define _WASM_MMU_H

#ifndef __ASSEMBLY__
struct wasm_exec_args;

typedef struct {
	atomic64_t tlb_generation;
	/* Owned by the new mm between exec and the userspace startup call. */
	struct wasm_exec_args *exec_args;
} mm_context_t;
#endif

#endif
