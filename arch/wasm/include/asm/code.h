/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_WASM_CODE_H
#define _ASM_WASM_CODE_H

#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/types.h>

struct mm_struct;

/* The code a process loaded, in order; see kernel/code.c. */
struct wasm_code_log {
	struct mutex lock;
	struct list_head entries;
	/* The last entry's seq. */
	u32 seq;
	u32 next_handle;
};

int wasm_code_init_mm(struct mm_struct *mm);
void wasm_code_destroy_mm(struct mm_struct *mm);
void wasm_code_sync(void);

#endif
