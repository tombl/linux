#include <linux/memblock.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/panic.h>
#include <linux/spinlock.h>

/* The memory grows by at least its current size divided by this. */
#define MEMORY_GROW_DIVISOR 8

static DEFINE_RAW_SPINLOCK(memory_grow_lock);

static void materialize_memory(unsigned long desired)
{
	unsigned long flags, current_pages, target;
	long previous;

	/* Linear memory never shrinks, so most calls need no lock. */
	if (__builtin_wasm_memory_size(0) >= desired)
		return;

	raw_spin_lock_irqsave(&memory_grow_lock, flags);
	current_pages = __builtin_wasm_memory_size(0);
	if (current_pages < desired) {
		/*
		 * Grow in proportion to the size, up to the memory's maximum
		 * (max_pfn, from the devicetree; growth is exact until
		 * arch_zone_limits_init() sets it). Growing for each allocation
		 * would be too often: the engine has to update every worker,
		 * and in WebKit before Safari 27.3 this can crash the page
		 * while another worker destroys an instance of the memory.
		 * Growing by much more would waste memory: depending on the
		 * engine and platform, the extra pages count against the
		 * page's limit before the kernel uses them. If the engine
		 * cannot provide that much, settle for the request itself.
		 */
		target = current_pages + current_pages / MEMORY_GROW_DIVISOR;
		target = max(desired, min(target, max_pfn));
		previous = __builtin_wasm_memory_grow(0, target - current_pages);
		if (previous < 0 && target != desired)
			previous = __builtin_wasm_memory_grow(0, desired - current_pages);
		if (previous < 0)
			panic("wasm: failed to grow kernel memory from %lu to %lu pages",
			      current_pages, desired);
	}
	raw_spin_unlock_irqrestore(&memory_grow_lock, flags);
}

void __init arch_memblock_materialize(phys_addr_t base, phys_addr_t size)
{
	materialize_memory(PFN_UP(base + size));
}

void arch_alloc_page(struct page *page, int order)
{
	materialize_memory(page_to_pfn(page) + (1UL << order));
}
