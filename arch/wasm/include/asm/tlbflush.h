/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_TLBFLUSH_H
#define _WASM_TLBFLUSH_H

#include <linux/mm.h>

void flush_tlb_mm(struct mm_struct *mm);

static inline void flush_tlb_page(struct vm_area_struct *vma, unsigned long addr)
{
	flush_tlb_mm(vma->vm_mm);
}

static inline void flush_tlb_range(struct vm_area_struct *vma,
				   unsigned long start, unsigned long end)
{
	flush_tlb_mm(vma->vm_mm);
}

static inline void flush_tlb_kernel_range(unsigned long start, unsigned long end)
{
}

#endif
