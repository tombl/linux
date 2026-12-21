#ifndef _WASM_PAGE_H
#define _WASM_PAGE_H

#include <linux/pfn.h>
#include <vdso/page.h>

#define PAGE_OFFSET 0UL
#define PHYS_OFFSET 0UL

#define clear_page(pgaddr) memset((pgaddr), 0, PAGE_SIZE)
#define copy_page(to, from) memcpy((to), (from), PAGE_SIZE)

#define copy_user_page(vto, vfrom, vaddr, topg) \
	memcpy((vto), (vfrom), PAGE_SIZE)

typedef struct {
	/* page table entry */
	unsigned long pte;
} pte_t;

typedef struct {
	/* page global directory */
	unsigned long pgd;
} pgd_t;
typedef struct {
	/* page protection */
	unsigned long pgprot;
} pgprot_t;

typedef struct page *pgtable_t;

#define pte_val(x) ((x).pte)
#define pgd_val(x) ((x).pgd)
#define pgprot_val(x) ((x).pgprot)
#define __pte(x) ((pte_t){ (x) })
#define __pgd(x) ((pgd_t){ (x) })
#define __pgprot(x) ((pgprot_t){ (x) })

/* convert virtual address to physical address */
#define __pa(virt) ((unsigned long)(virt)-PAGE_OFFSET + PHYS_OFFSET)

/* convert physical address to virtual address */
#define __va(phys) ((void *)((unsigned long)(phys)-PHYS_OFFSET + PAGE_OFFSET))

#define virt_to_page(kaddr) pfn_to_page(__pa(kaddr) >> PAGE_SHIFT)
#define page_to_virt(page) __va(page_to_pfn(page) << PAGE_SHIFT)
#define virt_addr_valid(kaddr) pfn_valid(__pa(kaddr) >> PAGE_SHIFT)

void arch_alloc_page(struct page *page, int order);
#define HAVE_ARCH_ALLOC_PAGE

#include <asm-generic/memory_model.h>
#include <asm-generic/getorder.h>

#endif
