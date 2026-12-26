/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
#ifndef _UAPI_ASM_WASM_TMAP_H
#define _UAPI_ASM_WASM_TMAP_H

#include <linux/types.h>

/*
 * tmap() maps a chunk, which is one whole wasm module, onto a range of slots
 * of the process's function table, as mmap() maps a file's bytes onto a range
 * of its memory. tunmap() empties a range; its flags must be 0. A slot is a
 * function pointer. The chunk is to fill slots of its own range only, which
 * start at what it imports as env.__table_base.
 *
 * Both return once no other thread can run on the old table, so they wait for a
 * thread that computes until it next makes a system call. Do not call them with
 * a lock held that others spin on without one, such as a pthread_spin_lock():
 * they would never return.
 */
struct tmap_args {
	/* The file that holds the chunk, or -1 if it is in memory. */
	__s32 fd;
	__u32 flags;
	/* The chunk, in the file, or its address if fd is -1. */
	__aligned_u64 offset;
	__aligned_u64 length;
	/* The first slot, or 0 for the kernel to pick, and how many. */
	__aligned_u64 slot;
	__aligned_u64 slots;
	/* What the chunk imports as env.__memory_base. */
	__aligned_u64 data;
};

#define TMAP_ARGS_SIZE_VER0	48

/* Map no chunk: keep the slots, empty. */
#define TMAP_RESERVE	1
/* Exactly at slot, in place of what is there. */
#define TMAP_FIXED	2
/*
 * Return without waiting for threads that run user code. Such a thread can call
 * the new slots after its next system call.
 */
#define TMAP_NOWAIT	4
/*
 * For the calling thread only, which has to be the one to unmap it. In every
 * other thread the slots are empty, but taken: tunmap() and TMAP_FIXED fail
 * there with EPERM. They are free again once the thread exits. A clone() has
 * the chunk too, unless it shares the memory.
 *
 * Neither call waits for other threads then. If the chunk replaces one that all
 * threads have, that one goes as with TMAP_NOWAIT. Not with TMAP_RESERVE.
 */
#define TMAP_THREAD	8

#endif
