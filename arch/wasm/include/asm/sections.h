#ifndef _WASM_SECTIONS_H
#define _WASM_SECTIONS_H

// https://github.com/llvm/llvm-project/blob/d2e4a725da5b4cbef8b5c1446f29fed1487aeab0/lld/wasm/Symbols.h#L515
extern void __stack_low, __stack_high;
extern void __heap_base, __heap_end;

#include <asm-generic/sections.h>

#endif
