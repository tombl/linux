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
		/* This exec runs the page's image of entry. */
		WASM_EXEC_HIT,
		/* This exec compiles entry's image for the cache. */
		WASM_EXEC_COMPILE,
	} role;
	/* compile_end() published the image of a COMPILE entry. */
	bool compiled;
};

int wasm_exec_cache_lookup(struct file *file, loff_t *filesize,
			   struct wasm_exec_lookup *lookup);
int wasm_exec_cache_use(struct wasm_exec_lookup *lookup,
			u32 maximum_memory_pages);
/* The page's handle for the image of a HIT. */
u32 wasm_exec_cache_handle(struct wasm_exec_lookup *lookup);
struct wasm_exec_image *wasm_exec_cache_image(struct wasm_exec_lookup *lookup);
void wasm_exec_cache_compiled(struct wasm_exec_lookup *lookup, int ret);
void wasm_exec_cache_finish(struct wasm_exec_lookup *lookup);

#endif
