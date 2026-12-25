#ifndef _WASM_UACCESS_H
#define _WASM_UACCESS_H

#include <asm/wasm_imports.h>
#include <linux/align.h>
#include <linux/build_bug.h>
#include <linux/errno.h>
#include <linux/minmax.h>
#include <linux/unaligned.h>

#define __access_ok __access_ok
static inline int __access_ok(const void __user *ptr, unsigned long size)
{
	unsigned long limit = TASK_SIZE;
	unsigned long addr = (unsigned long)ptr;

	return (size <= limit) && (addr <= (limit - size));
}

/* Copies: other threads of the program may see any part of one half done. */
#define raw_copy_from_user wasm_user_read
#define raw_copy_to_user wasm_user_write
#define __clear_user wasm_user_write_zeroes

/*
 * Single values, for put_user(), get_user() and their variants.
 *
 * An aligned value of 1, 2 or 4 bytes is one access, so another thread sees
 * the old value or the new one. Programs rely on it: libc's thread list lock
 * is a word that the kernel clears when a thread exits.
 *
 * As on other 32-bit architectures, an aligned value of 8 bytes is two such
 * accesses, the low word first, and a misaligned value is a copy.
 */
static __always_inline int __put_user_fn(size_t size, void __user *ptr,
					 const void *x)
{
	const u32 *words = x;

	if (!IS_ALIGNED((unsigned long)ptr, min(size, sizeof(*words))))
		return raw_copy_to_user(ptr, x, size) ? -EFAULT : 0;

	switch (size) {
	case 1:
		return wasm_user_put(ptr, *(const u8 *)x, 1);
	case 2:
		return wasm_user_put(ptr, *(const u16 *)x, 2);
	case 4:
		return wasm_user_put(ptr, words[0], 4);
	case 8:
		return wasm_user_put(ptr, words[0], 4) ?:
		       wasm_user_put(ptr + 4, words[1], 4);
	default:
		BUILD_BUG();
	}
}
#define __put_user_fn __put_user_fn

static __always_inline int __get_user_fn(size_t size, const void __user *ptr,
					 void *x)
{
	u32 words[2];
	int err;

	if (!IS_ALIGNED((unsigned long)ptr, min(size, sizeof(*words))))
		return raw_copy_from_user(x, ptr, size) ? -EFAULT : 0;

	err = wasm_user_get(&words[0], ptr, min(size, sizeof(*words)));
	if (!err && size == 8)
		err = wasm_user_get(&words[1], ptr + 4, 4);
	if (err)
		return err;

	switch (size) {
	case 1:
		*(u8 *)x = words[0];
		return 0;
	case 2:
		*(u16 *)x = words[0];
		return 0;
	case 4:
		*(u32 *)x = words[0];
		return 0;
	case 8:
		*(u64 *)x = (u64)words[1] << 32 | words[0];
		return 0;
	default:
		BUILD_BUG();
	}
}
#define __get_user_fn __get_user_fn

#define __get_kernel_nofault(dst, src, type, err_label)			\
do {									\
	*((type *)dst) = get_unaligned((type *)(src));			\
	if (0)								\
		goto err_label;						\
} while (0)

#define __put_kernel_nofault(dst, src, type, err_label)			\
do {									\
	put_unaligned(*((type *)src), (type *)(dst));			\
	if (0)								\
		goto err_label;						\
} while (0)

#define INLINE_COPY_FROM_USER
#define INLINE_COPY_TO_USER

#include <asm-generic/uaccess.h>

#endif
