#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/slab.h>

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
	if (mm->context.strings)
		refcount_inc(&mm->context.strings->refs);
	return 0;
}

void wasm_destroy_context(struct mm_struct *mm)
{
	kfree(mm->context.exec_args);
	if (mm->context.strings && refcount_dec_and_test(&mm->context.strings->refs))
		kfree_sensitive(mm->context.strings);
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
