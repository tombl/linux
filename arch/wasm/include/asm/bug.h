#ifndef _WASM_BUG_H
#define _WASM_BUG_H

#include <linux/compiler.h>
#include <asm/wasm_imports.h>

/* Out of line, because the kernel has a thousand of these. */
void __noreturn __cold wasm_bug(const char *file, int line, const char *func);

#define HAVE_ARCH_BUG
#define BUG() wasm_bug(__FILE__, __LINE__, __func__)

#include <asm-generic/bug.h>

#endif
