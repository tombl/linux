/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_USER_MEMORY_H
#define _WASM_USER_MEMORY_H

#include <asm/wasm_imports.h>
#include <linux/sched.h>
#include <linux/mm_types.h>
#include <linux/pfn.h>
#include <linux/sizes.h>

int wasm_user_memory_reserve(struct mm_struct *mm, unsigned long pages,
			     unsigned long maximum_pages);
int wasm_user_memory_copy(struct mm_struct *mm);
void wasm_user_memory_release(struct mm_struct *mm);
void wasm_user_memory_sync(void);

/*
 * Counts what the program grew by itself since its last system call. Runs in
 * the worker of the current task, the only place that can ask for the size.
 */
static inline void wasm_user_memory_check(void)
{
	if (unlikely(PFN_DOWN(SZ_64K) * wasm_user_memory_size() >
		     READ_ONCE(current->mm->context.user.pages)))
		wasm_user_memory_sync();
}

#endif
