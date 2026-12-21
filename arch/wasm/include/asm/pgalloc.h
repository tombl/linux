/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_PGALLOC_H
#define _WASM_PGALLOC_H

#include <linux/mm.h>

pgd_t *pgd_alloc(struct mm_struct *mm);
void pgd_free(struct mm_struct *mm, pgd_t *pgd);

/*
 * pgd_alloc reserves the complete linear PTE array, so allocation only
 * supplies a reservation. The directory index is known at pmd_populate
 * time. A detached leaf is already empty and remains reserved for that
 * index until pgd_free. No page changes role while the mm is live.
 */
static inline pgtable_t pte_alloc_one(struct mm_struct *mm)
{
	return mm->context.leaves;
}

static inline void pte_free(struct mm_struct *mm, pgtable_t page)
{
}

static inline void pmd_populate(struct mm_struct *mm, pmd_t *pmdp,
				pgtable_t leaves)
{
	unsigned int index = (pgd_t *)pmdp - mm->pgd;

	set_pmd(pmdp, __pmd((unsigned long)page_address(leaves + index)));
}

#define __pte_free_tlb(tlb, pte, addr) do { } while (0)

/* There is no kernel virtual mapping range on wasm. */
static inline pte_t *pte_alloc_one_kernel(struct mm_struct *mm)
{
	return NULL;
}

static inline void pte_free_kernel(struct mm_struct *mm, pte_t *pte)
{
}

static inline void pmd_populate_kernel(struct mm_struct *mm, pmd_t *pmdp,
				       pte_t *pte)
{
	BUG();
}

#endif
