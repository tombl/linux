#ifndef _WASM_PERCPU_H
#define _WASM_PERCPU_H

/*
 * wasm-ld merges every section whose name starts with .data. into .data, but
 * this one has to stay apart.
 */
#define PER_CPU_BASE_SECTION ".percpu"

#include <asm-generic/percpu.h>

/*
 * The generic code sorts per-cpu variables into several sections, which a
 * linker script then gathers into one. wasm-ld has no linker scripts, so put
 * them all in one section to begin with: a variable's place in a cpu's copy
 * is then its link-time address plus a constant, as everywhere else. Each
 * variable still carries its own alignment.
 */
#undef __PCPU_ATTRS
#define __PCPU_ATTRS(sec)						\
	__percpu __attribute__((section(PER_CPU_BASE_SECTION)))		\
	PER_CPU_ATTRIBUTES

#endif
