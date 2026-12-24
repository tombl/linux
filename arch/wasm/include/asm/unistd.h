/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */

/*
 * A child starts at the function its parent gives clone(). clone3() has no
 * place for one, so libc and programs must fall back to clone().
 */
#define __ARCH_BROKEN_SYS_CLONE3

#include <uapi/asm/unistd.h>
