#include <asm/chunk.h>
#include <asm/tmap.h>
#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <asm/mmu_context.h>
#include <asm/remote_vm.h>
#include <asm/wasm_imports.h>

int wasm_init_new_context(struct task_struct *tsk, struct mm_struct *mm)
{
	int ret;

	/*
	 * dup_mm() copied these from the parent, but a fork gets a distinct
	 * WebAssembly.Memory and never inherits pending exec or request state.
	 */
	mutex_init(&mm->context.remote.mutex);
	atomic_set(&mm->context.remote.state, WASM_REMOTE_IDLE);
	mm->context.remote.request = NULL;
	mm->context.remote.accepting = true;
	mm->context.exec_args = NULL;
	ret = wasm_table_init(tsk, mm);
	if (ret)
		return ret;
	if (mm->context.strings)
		refcount_inc(&mm->context.strings->refs);
	atomic_long_set(&mm->context.user_pages, 0);
	/* A fork runs the same program. */
	if (mm->context.program)
		wasm_chunk_get(mm->context.program);
	if (mm->context.image)
		wasm_chunk_get(mm->context.image);
	return 0;
}

static void set_user_pages(struct mm_struct *mm, long pages)
{
	long old = atomic_long_xchg(&mm->context.user_pages, pages);

	if (pages != old)
		percpu_counter_add(&mm->rss_stat[MM_ANONPAGES], pages - old);
}

/*
 * Counts the current task's user memory as resident. A program grows its
 * memory without entering the kernel, so this asks the host for the size: as
 * the program starts, on every tick it takes, whenever it leaves the cpu, and
 * before it exits or asks for its usage. The size covers pages that were never
 * touched, which only the host's operating system can tell apart. A memory
 * never shrinks, so the latest size is also the peak.
 */
void wasm_account_user_memory(void)
{
	struct mm_struct *mm = current->mm;
	unsigned long pages;

	/*
	 * During exec, the worker holds the old program's memory for a while
	 * after the task got its new mm. A kernel thread has neither.
	 */
	if (!mm || READ_ONCE(current_thread_info()->context_mm) != mm)
		return;
	/* A worker without the task's memory has nothing to say about it. */
	pages = wasm_user_memory_size() * (SZ_64K / PAGE_SIZE);
	if (pages)
		set_user_pages(mm, pages);
}

static void put_chunks(struct mm_struct *mm)
{
	wasm_table_destroy(mm);
	if (mm->context.program)
		wasm_chunk_put(mm->context.program);
	mm->context.program = NULL;
	if (mm->context.image)
		wasm_chunk_put(mm->context.image);
	mm->context.image = NULL;
}

/*
 * Nothing runs in mm any more. An idle cpu may borrow it until it runs another
 * process, so what the page holds for it cannot wait for its context to go.
 */
void wasm_exit_mmap(struct mm_struct *mm)
{
	wasm_remote_mm_shutdown(mm);
	put_chunks(mm);
}

void wasm_destroy_context(struct mm_struct *mm)
{
	/* before check_mm() looks for counts that were never undone */
	set_user_pages(mm, 0);
	kfree(mm->context.exec_args);
	if (mm->context.strings && refcount_dec_and_test(&mm->context.strings->refs))
		kfree_sensitive(mm->context.strings);
	put_chunks(mm);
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
