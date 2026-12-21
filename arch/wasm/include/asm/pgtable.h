/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_PGTABLE_H
#define _WASM_PGTABLE_H

#include <asm/page.h>
#include <asm-generic/pgtable-nopmd.h>

/* 32 bits: 2 directory, 14 leaf, 16 page offset. */
#define PGDIR_SHIFT	30
#define PGDIR_SIZE	(1UL << PGDIR_SHIFT)
#define PGDIR_MASK	(~(PGDIR_SIZE - 1))
#define PTRS_PER_PTE	(PAGE_SIZE / sizeof(pte_t))
#define PTRS_PER_PGD	(1UL << (32 - PGDIR_SHIFT))
#define USER_PTRS_PER_PGD PTRS_PER_PGD

extern pgd_t swapper_pg_dir[PTRS_PER_PGD];

/* Only userspace pointers are translated. */
#define VMALLOC_START	0xffff0000UL
#define VMALLOC_END	VMALLOC_START

/* Low bits are the ABI of the software walker in transformed user code. */
#define _PAGE_PRESENT	(1UL << 0)
#define _PAGE_DIRTY	(1UL << 1)
#define _PAGE_ACCESSED	(1UL << 2)
#define _PAGE_READ	(1UL << 3)
#define _PAGE_WRITE	(1UL << 4)
#define _PAGE_EXECUTE	(1UL << 5)
#define _PAGE_USER	(1UL << 6)
#define _PAGE_SPECIAL	(1UL << 7)

#define _PAGE_BASE	(_PAGE_PRESENT | _PAGE_ACCESSED)
#define PAGE_NONE	__pgprot(_PAGE_BASE)
#define PAGE_READONLY	__pgprot(_PAGE_BASE | _PAGE_USER | _PAGE_READ)
#define PAGE_COPY	PAGE_READONLY
#define PAGE_SHARED	__pgprot(pgprot_val(PAGE_READONLY) | _PAGE_WRITE)
#define PAGE_KERNEL	__pgprot(_PAGE_BASE | _PAGE_READ | _PAGE_WRITE | _PAGE_DIRTY)
#define PAGE_KERNEL_RO	__pgprot(_PAGE_BASE | _PAGE_READ)
#define PAGE_KERNEL_EXEC __pgprot(pgprot_val(PAGE_KERNEL) | _PAGE_EXECUTE)

/*
 * Missing leaves point to the immutable zero page. This lets the walker
 * read both levels unconditionally, then test the leaf flags once. Never
 * hand the sentinel page to a page table writer.
 */
extern u8 empty_zero_page[PAGE_SIZE];
#define WASM_EMPTY_TABLE ((unsigned long)empty_zero_page)
#define pmd_none(pmd)	(pmd_val(pmd) == WASM_EMPTY_TABLE)
#define pmd_present(pmd) (!pmd_none(pmd))
#define pmd_bad(pmd)	(!pmd_val(pmd) || (pmd_val(pmd) & ~PAGE_MASK))
#define pmd_page_vaddr(pmd) pmd_val(pmd)
#define pmd_pfn(pmd)	(pmd_val(pmd) >> PAGE_SHIFT)
#define pmd_page(pmd)	pfn_to_page(pmd_pfn(pmd))

static inline void set_pmd(pmd_t *pmdp, pmd_t pmd)
{
	__atomic_store_n(&pmd_val(*pmdp), pmd_val(pmd), __ATOMIC_RELEASE);
}

#define pmdp_get pmdp_get
static inline pmd_t pmdp_get(pmd_t *pmdp)
{
	return __pmd(__atomic_load_n(&pmd_val(*pmdp), __ATOMIC_ACQUIRE));
}

static inline void pmd_clear(pmd_t *pmdp)
{
	set_pmd(pmdp, __pmd(WASM_EMPTY_TABLE));
}

#define PFN_PTE_SHIFT	PAGE_SHIFT
#define pte_pfn(pte)	(pte_val(pte) >> PAGE_SHIFT)
#define pte_page(pte)	pfn_to_page(pte_pfn(pte))
#define pfn_pte(pfn, prot) __pte(((pfn) << PAGE_SHIFT) | pgprot_val(prot))

static inline void set_pte(pte_t *ptep, pte_t pte)
{
	__atomic_store_n(&pte_val(*ptep), pte_val(pte), __ATOMIC_RELEASE);
}

#define ptep_get ptep_get
static inline pte_t ptep_get(pte_t *ptep)
{
	return __pte(__atomic_load_n(&pte_val(*ptep), __ATOMIC_ACQUIRE));
}

static inline void pte_clear(struct mm_struct *mm, unsigned long addr, pte_t *ptep)
{
	set_pte(ptep, __pte(0));
}

#define pte_none(pte)	(!pte_val(pte))
#define pte_present(pte) (pte_val(pte) & _PAGE_PRESENT)
#define pte_dirty(pte)	(pte_val(pte) & _PAGE_DIRTY)
#define pte_young(pte)	(pte_val(pte) & _PAGE_ACCESSED)
#define pte_read(pte)	(pte_val(pte) & _PAGE_READ)
#define pte_write(pte)	(pte_val(pte) & _PAGE_WRITE)
#define pte_exec(pte)	(pte_val(pte) & _PAGE_EXECUTE)
#define pte_special(pte) (pte_val(pte) & _PAGE_SPECIAL)

#define pte_access_permitted pte_access_permitted
static inline bool pte_access_permitted(pte_t pte, bool write)
{
	unsigned long mask = _PAGE_PRESENT | _PAGE_USER |
			     (write ? _PAGE_WRITE : _PAGE_READ);

	return (pte_val(pte) & mask) == mask;
}

#define pte_wrprotect(pte) __pte(pte_val(pte) & ~_PAGE_WRITE)
#define pte_mkclean(pte) __pte(pte_val(pte) & ~_PAGE_DIRTY)
#define pte_mkold(pte)	__pte(pte_val(pte) & ~_PAGE_ACCESSED)
#define pte_mkwrite_novma(pte) __pte(pte_val(pte) | _PAGE_WRITE)
#define pte_mkdirty(pte) __pte(pte_val(pte) | _PAGE_DIRTY)
#define pte_mkyoung(pte) __pte(pte_val(pte) | _PAGE_ACCESSED)
#define pte_mkspecial(pte) __pte(pte_val(pte) | _PAGE_SPECIAL)

static inline pte_t pte_modify(pte_t pte, pgprot_t prot)
{
	unsigned long keep = PAGE_MASK | _PAGE_ACCESSED | _PAGE_DIRTY | _PAGE_SPECIAL;

	return __pte((pte_val(pte) & keep) | pgprot_val(prot));
}

/* A non-present PTE has the exclusive bit at 1 and type at [6:2]. */
#define __swp_type(x)	(((x).val >> 2) & 0x1f)
#define __swp_offset(x)	((x).val >> 7)
#define __swp_entry(type, offset) ((swp_entry_t){ ((type) << 2) | ((offset) << 7) })
#define __pte_to_swp_entry(pte) ((swp_entry_t){ pte_val(pte) })
#define __swp_entry_to_pte(x)	__pte((x).val)
#define pte_swp_exclusive(pte)	(pte_val(pte) & 2UL)
#define pte_swp_mkexclusive(pte) __pte(pte_val(pte) | 2UL)
#define pte_swp_clear_exclusive(pte) __pte(pte_val(pte) & ~2UL)

#define pte_ERROR(e) pr_err("bad pte %08lx\n", pte_val(e))
#define pgd_ERROR(e) pr_err("bad pgd %08lx\n", pgd_val(e))

/* The walker reads Linux's page tables directly. No refill is needed. */
struct vm_fault;
struct vm_area_struct;

static inline void update_mmu_cache_range(struct vm_fault *vmf,
					  struct vm_area_struct *vma,
					  unsigned long addr, pte_t *ptep,
					  unsigned int nr)
{
}

#define update_mmu_cache(vma, addr, ptep) \
	update_mmu_cache_range(NULL, vma, addr, ptep, 1)

#endif
