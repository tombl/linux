// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/slab.h>
#include <asm/pgalloc.h>
#include <asm/tlbflush.h>

pgd_t swapper_pg_dir[PTRS_PER_PGD] = {
	[0 ... PTRS_PER_PGD - 1] = __pgd(WASM_EMPTY_TABLE),
};

pgd_t *pgd_alloc(struct mm_struct *mm)
{
	/* This is a 16-byte directory, not a whole 64 KiB table. */
	return kmemdup(swapper_pg_dir, sizeof(swapper_pg_dir), GFP_KERNEL_ACCOUNT);
}

void pgd_free(struct mm_struct *mm, pgd_t *pgd)
{
	kfree(pgd);
}

pgprot_t vm_get_page_prot(vm_flags_t flags)
{
	unsigned long prot = _PAGE_BASE;

	/* As on x86, write and execute permissions imply read. */
	if (flags & (VM_READ | VM_WRITE | VM_EXEC))
		prot |= _PAGE_USER | _PAGE_READ;
	if (flags & VM_EXEC)
		prot |= _PAGE_EXECUTE;
	/* Private writable mappings start out copy-on-write. */
	if ((flags & (VM_WRITE | VM_SHARED)) == (VM_WRITE | VM_SHARED))
		prot |= _PAGE_WRITE;

	return __pgprot(prot);
}
EXPORT_SYMBOL(vm_get_page_prot);

void flush_tlb_mm(struct mm_struct *mm)
{
	/* Single CPU: a user translation never survives kernel entry. */
	smp_mb();
}
