#ifndef _WASM_PERCPU_H
#define _WASM_PERCPU_H

#include <linux/compiler.h>

#define arch_remap_percpu_ptr(ptr) __percpu_section_remap(ptr)

#include <asm-generic/percpu.h>

/*
 * Per-cpu variables are linked into five .data..percpu* sections, which
 * init_sections() copies into one allocation. Every per-cpu access remaps a
 * variable's link-time address into that copy. Plain .data..percpu and
 * ..shared_aligned (the runqueues, rcu_data) hold nearly all of them, so
 * those two ranges are checked inline before the walk over all five.
 */
enum {
	WASM_PERCPU_FIRST,
	WASM_PERCPU_PAGE_ALIGNED,
	WASM_PERCPU_READ_MOSTLY,
	WASM_PERCPU_DATA,
	WASM_PERCPU_SHARED_ALIGNED,
	WASM_PERCPU_NR_SECTIONS,
};

struct wasm_percpu_section {
	void *start, *end, *mapped;
};

extern struct wasm_percpu_section wasm_percpu_sections[WASM_PERCPU_NR_SECTIONS];
void *__percpu_section_remap_slow(const void __percpu *addr);

static __always_inline void *__percpu_section_remap(const void __percpu *addr)
{
	const struct wasm_percpu_section *s =
		&wasm_percpu_sections[WASM_PERCPU_DATA];
	void *p = (__force void *)addr;

	if (likely(s->start <= p && p < s->end))
		return s->mapped + (p - s->start);
	s = &wasm_percpu_sections[WASM_PERCPU_SHARED_ALIGNED];
	if (likely(s->start <= p && p < s->end))
		return s->mapped + (p - s->start);
	return __percpu_section_remap_slow(addr);
}

#endif
