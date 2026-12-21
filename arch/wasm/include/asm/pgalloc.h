/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_PGALLOC_H
#define _WASM_PGALLOC_H

#include <linux/mm.h>

#define __HAVE_ARCH_PGD_FREE
#include <asm-generic/pgalloc.h>

pgd_t *pgd_alloc(struct mm_struct *mm);
void pgd_free(struct mm_struct *mm, pgd_t *pgd);

static inline void pmd_populate_kernel(struct mm_struct *mm, pmd_t *pmdp,
				       pte_t *pte)
{
	set_pmd(pmdp, __pmd((unsigned long)pte));
}

static inline void pmd_populate(struct mm_struct *mm, pmd_t *pmdp,
				struct page *page)
{
	pmd_populate_kernel(mm, pmdp, page_address(page));
}

#define __pte_free_tlb(tlb, pte, addr) tlb_remove_ptdesc(tlb, page_ptdesc(pte))

#endif
