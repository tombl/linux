// SPDX-License-Identifier: GPL-2.0
#include <asm/user_mode.h>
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

/*
 * A walk and the memory instruction it authorizes are separate Wasm
 * instructions. Restricting a PTE cannot reclaim its frame until every
 * CPU that could have seen the old value has left user mode at least once.
 * The low word names the mm. The high word changes on each user entry, so
 * a CPU can return to the same mm without starving a concurrent flush.
 *
 * Only the task on this CPU changes the owner or epoch. Invalidators
 * can set the low bit to request a wakeup for this interval. A worker gives
 * up the slot before taking any lock or scheduling, including on faults.
 * User code polls on bounded work intervals and cannot block in atomic.wait.
 * No translated pointer lives across a kernel call. Kernel copies hold PTL.
 */
#define WASM_TLB_WAITERS 1ULL

struct wasm_translation {
	atomic64_t owner;
	u32 epoch;
} __aligned(64);

static struct wasm_translation translation[NR_CPUS] __aligned(64);

__attribute__((export_name("user_tlb_v2"))) unsigned long wasm_user_tlb(void)
{
	return (unsigned long)current_thread_info()->translations;
}

void wasm_enter_user(void)
{
	struct wasm_translation *slot = &translation[raw_smp_processor_id()];
	struct thread_info *ti = current_thread_info();
	struct mm_struct *mm = current->mm;
	struct wasm_user_tlb *tlb = ti->translations;
	u64 generation;

	atomic64_set(&slot->owner, ((u64)++slot->epoch << 32) | (unsigned long)mm);
	/* Before using a cached entry, either observe the new generation
	 * or force an invalidator to wait for us to leave user mode.
	 */
	smp_mb();
	generation = atomic64_read_acquire(&mm->context.tlb_generation);
	if (likely(ti->translations_mm == mm &&
		   ti->translations_generation == generation))
		return;

	/* A cleared primary tag names page zero. Only slot zero can
	 * match that tag, so initialize it with the tag of slot one.
	 */
	BUILD_BUG_ON(sizeof(*tlb) != 8192);
	memset(tlb, 0, sizeof(*tlb));
	tlb->primary[0].read_tag = PAGE_SIZE;
	tlb->primary[0].write_tag = PAGE_SIZE;
	ti->translations_mm = mm;
	ti->translations_generation = generation;
}

void wasm_leave_user(void)
{
	struct wasm_translation *slot = &translation[raw_smp_processor_id()];
	u64 owner = atomic64_xchg_release(&slot->owner, 0);

	if (unlikely(owner & WASM_TLB_WAITERS))
		__builtin_wasm_memory_atomic_notify((void *)&slot->owner.counter, INT_MAX);
}

void flush_tlb_mm(struct mm_struct *mm)
{
	unsigned int cpu;

	/* Publish the restrictive PTEs before a reader can see the new generation. */
	smp_mb__before_atomic();
	atomic64_inc(&mm->context.tlb_generation);
	/* Revoke before looking for readers. Later entrants see the new PTE. */
	smp_mb();
	for_each_online_cpu(cpu) {
		struct wasm_translation *slot = &translation[cpu];
		u64 owner = atomic64_read_acquire(&slot->owner);
		u64 expected;

		BUILD_BUG_ON(__alignof__(struct mm_struct) < 2);
		if ((u32)(owner & ~WASM_TLB_WAITERS) != (unsigned long)mm)
			continue;
		/*
		 * Mark exactly this user interval. If another invalidator
		 * got there first, share its wakeup. A change of owner or
		 * epoch means this reader already dropped its translations.
		 * wait64 checks the value again while joining the wait queue,
		 * closing the race with a release just before the wait.
		 */
		expected = owner | WASM_TLB_WAITERS;
		if (owner != expected)
			atomic64_cmpxchg(&slot->owner, owner, expected);
		while (atomic64_read_acquire(&slot->owner) == expected)
			__builtin_wasm_memory_atomic_wait64(&slot->owner.counter,
							  expected, -1);
	}
}
