#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <asm/mmu_context.h>
#include <asm/user_memory.h>

int wasm_init_new_context(struct task_struct *tsk, struct mm_struct *mm)
{
	/*
	 * dup_mm() copied these from the parent, but a fork gets a distinct
	 * WebAssembly.Memory and never inherits pending exec or request state.
	 */
	mutex_init(&mm->context.remote.mutex);
	atomic_set(&mm->context.remote.state, WASM_REMOTE_IDLE);
	mm->context.remote.request = NULL;
	mm->context.remote.accepting = true;
	mm->context.exec_args = NULL;
	INIT_LIST_HEAD(&mm->context.user.folios);
	mm->context.user.pages = 0;
	mm->context.user.committed = 0;
	mm->total_vm = 0;
	return 0;
}

/* The last user of the memory is gone, so its worker is about to drop it. */
void wasm_exit_mmap(struct mm_struct *mm)
{
	wasm_remote_mm_shutdown(mm);
	wasm_user_memory_release(mm);
}

void wasm_destroy_context(struct mm_struct *mm)
{
	kfree(mm->context.exec_args);
	WARN_ON_ONCE(mm->context.user.pages);
	WARN_ON_ONCE(mm->context.remote.accepting);
	WARN_ON_ONCE(atomic_read(&mm->context.remote.state) !=
		     WASM_REMOTE_IDLE);
	WARN_ON_ONCE(mm->context.remote.request);
}

void __init arch_zone_limits_init(unsigned long *max_zone_pfn)
{
	max_low_pfn = PHYS_PFN(memblock_end_of_DRAM());
	max_pfn = max_low_pfn;
	max_mapnr = max_pfn;

	max_zone_pfn[ZONE_NORMAL] = max_low_pfn;
#ifdef CONFIG_HIGHMEM
	max_zone_pfn[ZONE_HIGHMEM] = max_pfn;
#endif
}

void __init mem_init(void)
{
}
