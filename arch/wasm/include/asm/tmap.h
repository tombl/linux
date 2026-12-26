/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_WASM_TMAP_H
#define _ASM_WASM_TMAP_H

#include <linux/list.h>
#include <linux/maple_tree.h>
#include <linux/rwsem.h>
#include <linux/types.h>

struct mm_struct;

/* What a process has mapped into its function table; see kernel/tmap.c. */
struct wasm_table {
	struct rw_semaphore lock;
	/* The mappings, by slot. */
	struct maple_tree tree;
	/* The same, in the order they were made. */
	struct list_head mapped;
	/* Those that some thread may still have, in the order they went. */
	struct list_head unmapped;
	/* Those of mapped with a copy, which some thread may still need. */
	struct list_head copies;
	/* Counts what was mapped and unmapped. */
	u32 seq;
};

int wasm_table_init(struct mm_struct *mm);
void wasm_table_destroy(struct mm_struct *mm);
int wasm_table_sync(void);

#endif
