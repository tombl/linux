#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <asm/remote_vm.h>
#include <asm/wasm_imports.h>

int wasm_init_new_context(struct task_struct *tsk, struct mm_struct *mm)
{
	struct vm_area_struct *vma = vm_area_alloc(NULL);

	if (!vma)
		return -ENOMEM;
	vm_flags_init(vma, VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE);
	mm->context.gate_vma = vma;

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
	atomic_long_set(&mm->context.user_pages, 0);
	return 0;
}

static void set_user_pages(struct mm_struct *mm, long pages)
{
	long old = atomic_long_xchg(&mm->context.user_pages, pages);
	u64 size = (u64)pages << PAGE_SHIFT;

	if (pages != old)
		percpu_counter_add(&mm->rss_stat[MM_ANONPAGES], pages - old);
	/* The end of a 4 GiB memory doesn't fit. */
	WRITE_ONCE(mm->context.gate_vma->vm_end,
		   min_t(u64, size, TASK_SIZE & PAGE_MASK));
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

/*
 * No VMA covers a program's memory, because it is outside the kernel's. It is
 * one range from address 0, with the data, the stack and the heap. The code
 * isn't in it, and has no address.
 */
struct vm_area_struct *get_gate_vma(struct mm_struct *mm)
{
	if (!mm)
		return NULL;
	/* include what the program allocated since its last tick */
	if (mm == current->mm)
		wasm_account_user_memory();
	return READ_ONCE(mm->context.gate_vma->vm_end) ?
		mm->context.gate_vma : NULL;
}

int in_gate_area(struct mm_struct *mm, unsigned long addr)
{
	struct vm_area_struct *vma = get_gate_vma(mm);

	return vma && addr < vma->vm_end;
}

/* Kernel addresses are in another address space. */
int in_gate_area_no_mm(unsigned long addr)
{
	return 0;
}

void wasm_destroy_context(struct mm_struct *mm)
{
	/* before check_mm() looks for counts that were never undone */
	set_user_pages(mm, 0);
	vm_area_free(mm->context.gate_vma);
	kfree(mm->context.exec_args);
	if (mm->context.strings && refcount_dec_and_test(&mm->context.strings->refs))
		kfree_sensitive(mm->context.strings);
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
