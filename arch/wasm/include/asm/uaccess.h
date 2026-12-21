#ifndef _WASM_UACCESS_H
#define _WASM_UACCESS_H

#include <linux/types.h>
#include <linux/unaligned.h>

#define __access_ok __access_ok
static inline int __access_ok(const void __user *ptr, unsigned long size)
{
	unsigned long limit = TASK_SIZE;
	unsigned long addr = (unsigned long)ptr;

	return (size <= limit) && (addr <= (limit - size));
}

unsigned long wasm_user_read(void *to, const void __user *from, unsigned long n);
unsigned long wasm_user_write(void __user *to, const void *from, unsigned long n);
unsigned long wasm_user_write_zeroes(void __user *to, unsigned long n);

#define raw_copy_from_user wasm_user_read
#define raw_copy_to_user wasm_user_write
#define __clear_user wasm_user_write_zeroes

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
