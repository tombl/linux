#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <asm/remote_vm.h>
#include <asm/wasm_imports.h>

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
	atomic_long_set(&mm->context.user_pages, 0);
	return 0;
}

static void set_user_pages(struct mm_struct *mm, long wasm_pages)
{
	long pages = wasm_pages << (WASM_PAGE_SHIFT - PAGE_SHIFT);
	long old = atomic_long_xchg(&mm->context.user_pages, pages);

	if (pages != old)
		percpu_counter_add(&mm->rss_stat[MM_ANONPAGES], pages - old);
}

/*
 * Counts the current task's user memory as resident. A program grows its
 * memory without entering the kernel, so this asks the host for the size: as
 * the program starts, on every tick it takes, and before it exits or asks for
 * its usage. The size covers pages that were never touched, which only the
 * host's operating system can tell apart. A memory never shrinks, so the
 * latest size is also the peak.
 */
void wasm_account_user_memory(void)
{
	if (current->mm && !(current->flags & PF_KTHREAD))
		set_user_pages(current->mm, wasm_user_memory_size());
}

void wasm_destroy_context(struct mm_struct *mm)
{
	/* before check_mm() looks for counts that were never undone */
	set_user_pages(mm, 0);
	kfree(mm->context.exec_args);
	WARN_ON_ONCE(mm->context.remote.accepting);
	WARN_ON_ONCE(atomic_read(&mm->context.remote.state) !=
		     WASM_REMOTE_IDLE);
	WARN_ON_ONCE(mm->context.remote.request);
}

/*
 * The host commits memory when it is first written, and at 4 KiB per page the
 * struct pages of a 4 GiB machine are 32 MiB. So the memory that boot doesn't
 * need starts out unaccepted, a state meant for memory that a hypervisor has yet
 * to hand over: the page allocator accepts it one maximum-order block at a time
 * as it runs out, and initialises the struct pages of a block only then.
 */
static phys_addr_t unaccepted_start __ro_after_init = PHYS_ADDR_MAX;

bool range_contains_unaccepted_memory(phys_addr_t start, unsigned long size)
{
	return start >= unaccepted_start;
}

void accept_memory(phys_addr_t start, unsigned long size)
{
}

static void __init init_unaccepted_memory(void)
{
	const unsigned long block = MAX_ORDER_NR_PAGES;
	unsigned long end = round_down(PFN_DOWN(memblock_end_of_DRAM()), block);
	unsigned long start = 0;
	struct memblock_region *region;

	for_each_reserved_mem_region(region)
		start = max(start, PFN_UP(region->base + region->size));

	/* Leave room for the struct pages, and a block for the rest of boot. */
	start += PFN_UP(end * sizeof(struct page)) + block;
	start = round_up(start, block);
	if (start >= end)
		return;

	/* Part of a block can't wait, and would be used before whole ones. */
	memblock_remove(PFN_PHYS(end), PHYS_ADDR_MAX - PFN_PHYS(end));
	memblock_set_current_limit(PFN_PHYS(start));
	unaccepted_start = PFN_PHYS(start);
}

void __init arch_zone_limits_init(unsigned long *max_zone_pfn)
{
	init_unaccepted_memory();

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
