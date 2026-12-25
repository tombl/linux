/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_MMU_H
#define _WASM_MMU_H

#ifndef __ASSEMBLY__

#include <asm/tmap.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/refcount.h>

struct wasm_arg_strings {
	refcount_t refs;
	size_t args, env;
	char data[];
};

struct mm_struct;
ssize_t wasm_read_args(struct mm_struct *mm, bool env, char __user *buf,
		       size_t count, loff_t *pos);

struct wasm_chunk;
struct wasm_exec_args;
struct wasm_remote_request;

enum wasm_remote_state {
	WASM_REMOTE_IDLE,
	WASM_REMOTE_PUBLISHED,
	WASM_REMOTE_CLAIMED,
	WASM_REMOTE_DONE,
};

struct wasm_remote_slot {
	struct mutex mutex;
	atomic_t state;
	struct wasm_remote_request *request;
	bool accepting;
};

typedef struct {
	unsigned long end_brk;

#ifdef CONFIG_BINFMT_ELF_FDPIC
	unsigned long exec_fdpic_loadmap;
	unsigned long interp_fdpic_loadmap;
#endif

	/*
	 * Foreign access is serialized per mm. The request payload belongs to
	 * the requester; state and request publication are protected by the
	 * ordering documented in arch/wasm/kernel/remote_vm.c.
	 */
	struct wasm_remote_slot remote;

	/* The memory's size when last seen, counted in MM_ANONPAGES. */
	atomic_long_t user_pages;

	/* Owned by the new mm between exec and the userspace startup call. */
	struct wasm_exec_args *exec_args;

	/* Immutable after startup. A fork shares the strings until exec. */
	struct wasm_arg_strings *strings;

	/* What fills the function table's first slots; NULL before exec. */
	struct wasm_chunk *program;
	/* Whether that is the loader of a dynamic program. */
	bool dynamic;
	/*
	 * If so, the cached chunk of the program that it runs, once there is
	 * one.
	 */
	struct wasm_chunk *image;
	/* The most pages of memory that program asks for, until it runs. */
	u32 image_memory_max;
	/* What the process has mapped into the rest. */
	struct wasm_table table;
} mm_context_t;

#endif /* !__ASSEMBLY__ */

#endif /* _WASM_MMU_H */
