/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _WASM_SPAWN_H
#define _WASM_SPAWN_H

#include <asm/wasm_imports.h>
#include <linux/completion.h>
#include <linux/list.h>
#include <linux/types.h>

struct task_struct;

/*
 * A wait for the host to start or end a worker. The host stores status (1 on
 * success, or a negative errno), then raises irq: from the new worker for
 * spawn_worker(), and once the old one is gone for end_worker(). The layout of
 * the fields up to done is part of the ABI of both imports.
 */
struct wasm_worker_wait {
	s32 status;
	u32 irq;
	/*
	 * For WASM_USER_MEMORY_EXEC: the modules for the new space, of which
	 * only the first has to exist, and its memory's limits.
	 */
	const u32 *handles;
	u32 nr_handles;
	u32 minimum_pages;
	u32 maximum_pages;
	struct completion done;
	struct list_head node;
	/* If set, nobody waits: the result drops this reference and the wait. */
	struct task_struct *task;
};

void wasm_wait_for_spawns(void);

void wasm_start_worker_wait(struct wasm_worker_wait *wait);
void wasm_finish_worker_wait(struct wasm_worker_wait *wait);
int wasm_spawn_worker_wait(void (*fn)(void *), void *arg, char *name,
			   size_t name_len, enum wasm_user_memory user_memory,
			   struct wasm_worker_wait *wait);

#endif
