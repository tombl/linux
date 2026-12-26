/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_WASM_CHUNK_H
#define _ASM_WASM_CHUNK_H

#include <linux/types.h>

struct file;
struct wasm_chunk;

/* What a wasm module starts with: its magic number and version 1. */
#define WASM_HEADER "\0asm\1\0\0\0"
#define WASM_HEADER_SIZE 8

/*
 * The slot of the function table that starts a program, and the first that a
 * chunk may use. SIG_DFL, SIG_IGN and SIG_HOLD are function pointers 0 to 2.
 */
#define WASM_ENTRY_SLOT 3
/* Engines stop at 10,000,000. */
#define WASM_TABLE_SLOTS 10000000
#define WASM_CHUNK_MAX_SIZE SZ_1G

/* A program, its loader, and what that maps. */
#define WASM_IMAGE_CHUNKS 16

/* What the kernel reads from a chunk's headers. */
struct wasm_chunk_info {
	/* The memory and table it imports. A program must import both. */
	bool memory, table;
	/* In 64 KiB pages. */
	u32 memory_min, memory_max;
	u32 table_min;
	/* It imports a register or a tag that all code in a thread shares. */
	bool shares;
};

/* Where to read a chunk: in file, or if that is NULL, in memory. */
struct wasm_chunk_source {
	struct file *file;
	void *memory;
	u32 size;
};

struct wasm_chunk *wasm_chunk_open(struct file *file);
struct wasm_chunk *wasm_chunk_find(struct file *file);
void wasm_chunk_add_need(struct wasm_chunk *image, struct wasm_chunk *chunk);
u32 wasm_chunk_needs(struct wasm_chunk *image, u32 *handles, u32 max);
struct wasm_chunk *
wasm_chunk_open_uncached(const struct wasm_chunk_source *source);
int wasm_chunk_compile(struct wasm_chunk *chunk,
		       const struct wasm_chunk_source *source);
struct wasm_chunk *wasm_chunk_get(struct wasm_chunk *chunk);
void wasm_chunk_put(struct wasm_chunk *chunk);
u32 wasm_chunk_handle(const struct wasm_chunk *chunk);
bool wasm_chunk_is_cached(const struct wasm_chunk *chunk);
const struct wasm_chunk_info *wasm_chunk_info(const struct wasm_chunk *chunk);
bool wasm_chunk_is_program(const struct wasm_chunk *chunk);
bool wasm_chunk_fits(const struct wasm_chunk *chunk,
		     const struct wasm_chunk *program);
int wasm_chunk_instantiate(struct wasm_chunk *chunk, u32 slot, u32 slots,
			   unsigned long data, bool own);
int wasm_load_program(void);
bool wasm_read_interp(void *start, u32 size, char *path, size_t path_size);
int wasm_read_info(struct file *file, struct wasm_chunk_info *info);

#endif
