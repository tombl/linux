/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_WASM_CODE_H
#define _UAPI_ASM_WASM_CODE_H

#include <linux/types.h>

/*
 * wasm_code_load() adds a WebAssembly module to the calling process, and
 * wasm_code_unload() takes it out again. They are to code what mmap() with
 * PROT_EXEC and munmap() are elsewhere: once either returns, no thread of the
 * process runs another instruction of userspace without seeing the change.
 * That can take as long as another thread computes without a system call.
 *
 * The kernel knows nothing of symbols. The caller names what each import
 * binds to, so any loader or JIT can sit on top.
 */

/* Where an import, or a function to put in the table, comes from. */
struct wasm_code_link {
	/*
	 * The code whose export this is: 0 for the program's own image, else
	 * what wasm_code_load() returned. Or one of the WASM_CODE_ values.
	 */
	__s32 from;
	/* The export's index in its module's export section, or the value. */
	__u32 value;
};

/* An immutable global's value. */
#define WASM_CODE_VALUE		(-1)
/* A mutable global of this module's own, one per thread, with this value. */
#define WASM_CODE_CELL		(-2)
/* For a table entry: an export of the module being loaded. */
#define WASM_CODE_SELF		(-3)
/*
 * What every program has, by the import's own name: memory, the function
 * table, __stack_pointer, or a function of the kernel's module "linux".
 */
#define WASM_CODE_PROCESS	(-4)
/* The function at this table entry, as the code loaded before left it. */
#define WASM_CODE_ENTRY		(-5)

struct wasm_code_load {
	/* The module: size bytes at code, or all of the file fd if code is 0. */
	__aligned_u64 code;
	__aligned_u64 size;
	__s32 fd;
	__u32 flags;
	/*
	 * nr_imports links, one for each import in the module's own order, then
	 * nr_slots, for functions to put in the table from first_slot on.
	 */
	__aligned_u64 links;
	__u32 nr_imports;
	__u32 nr_slots;
	__u32 first_slot;
	/*
	 * The table entries this module uses, for its slots and its own
	 * elements. The table grows to hold them, and unloading clears them.
	 */
	__u32 table_base;
	__u32 table_size;
	__u32 pad;
};

#define WASM_CODE_LOAD_SIZE_VER0 56

/* Do not wait for threads that are computing; see membarrier(). */
#define WASM_CODE_NOWAIT	(1U << 0)

#endif
