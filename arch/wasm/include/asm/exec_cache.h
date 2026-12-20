/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_WASM_EXEC_CACHE_H
#define _ASM_WASM_EXEC_CACHE_H

#include <linux/fs.h>
#include <linux/types.h>

struct wasm_exec_entry;

/* What an exec holds of the exec cache, from lookup until finish. */
struct wasm_exec_lookup {
	struct wasm_exec_entry *entry;
	enum {
		WASM_EXEC_UNCACHED,
		/* A successor runs the page's image of entry. */
		WASM_EXEC_HIT,
		/* This exec compiles entry's image for the cache. */
		WASM_EXEC_COMPILE,
		/* This exec compiles entry's image in place, to time it. */
		WASM_EXEC_SAMPLE,
	} role;
	/* compile_end() published the image of a COMPILE entry. */
	bool compiled;
	u64 started;
};

int wasm_exec_cache_lookup(struct file *file, loff_t *filesize, bool in_place,
			   struct wasm_exec_lookup *lookup);
int wasm_exec_cache_use(struct wasm_exec_lookup *lookup,
			u32 maximum_memory_pages);
struct wasm_exec_image *wasm_exec_cache_image(struct wasm_exec_lookup *lookup);
void wasm_exec_cache_compiled(struct wasm_exec_lookup *lookup, int ret);
void wasm_exec_cache_note_in_place(struct wasm_exec_lookup *lookup);
void wasm_exec_cache_note_successor(u64 ns);
void wasm_exec_cache_finish(struct wasm_exec_lookup *lookup);

#endif
