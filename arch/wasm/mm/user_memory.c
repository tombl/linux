// SPDX-License-Identifier: GPL-2.0-only
/*
 * The pages behind user memory.
 *
 * A process's memory is a WebAssembly memory of its own, which the host
 * allocates and the kernel cannot address. The kernel owns the budget all the
 * same: for each 64 KiB of user memory it takes 64 KiB from its own page
 * allocator, as the page fault that backs anonymous memory would with an MMU,
 * and returns it when the process exits. Nothing ever writes to those pages,
 * so the host never backs them, and the bytes the program sees are the only
 * copy. Free memory, reclaim, the OOM killer, /proc and the memory controller
 * then need to know nothing about WebAssembly.
 *
 * Two figures describe a WebAssembly memory:
 * - Its size. It starts at the image's minimum and only grows. Every page is
 *   counted when the memory gets it, touched or not: the host's operating
 *   system alone knows which were touched. These are the pages held here.
 * - Its maximum, fixed when the memory is made. Engines reserve that much
 *   address space for a shared memory at once, and a browser gives a tab
 *   little of it. That is a commitment of memory not yet in use, which Linux
 *   counts in Committed_AS and bounds with vm.overcommit_memory=2.
 *
 * libc grows the memory with brk(), so growth is counted before it happens
 * and can fail. A program can also execute memory.grow itself, up to its
 * maximum. No engine reports that, so each system call starts by comparing the
 * sizes and counts what it finds. By then the program has the memory, so if
 * there is none to count, it is killed.
 */

#include <asm/user_memory.h>
#include <asm/wasm_imports.h>
#include <linux/gfp.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/security.h>
#include <linux/sizes.h>
#include <linux/syscalls.h>
#include <linux/vmstat.h>

/* The unit of a WebAssembly memory's size, in kernel pages. */
#define WASM_PAGE_ORDER (16 - PAGE_SHIFT)
/* Leaves out the last page, so that the end of a 4 GiB memory fits a long. */
#define MAX_USER_PAGES ((1UL << (32 - PAGE_SHIFT)) - (1UL << WASM_PAGE_ORDER))

static void free_user_pages(struct mm_struct *mm, unsigned long keep)
{
	struct wasm_user_pages *user = &mm->context.user;
	struct folio *folio;

	while (user->pages > keep) {
		long nr;

		folio = list_last_entry(&user->folios, struct folio, lru);
		nr = folio_nr_pages(folio);
		list_del(&folio->lru);
		lruvec_stat_mod_folio(folio, NR_ANON_MAPPED, -nr);
		percpu_counter_sub(&mm->rss_stat[MM_ANONPAGES], nr);
		mm->total_vm -= nr;
		user->pages -= nr;
		folio_put(folio);
	}
}

/*
 * Takes pages for @mm until it has @pages, on behalf of @charge_mm's cgroup.
 *
 * For a running program, as with its page faults, running out invokes the OOM
 * killer, which finds the largest process, here counting the pages taken so
 * far. A new @mm belongs to no task yet, so the killer could not count it and
 * would take others in its place, but its fork or exec can fail: then, and
 * with strict overcommit, the caller gets -ENOMEM and nothing is killed.
 * Failure gives back what this call took.
 */
static int alloc_user_pages(struct mm_struct *mm, struct mm_struct *charge_mm,
			    unsigned long pages)
{
	bool may_kill = mm == current->mm &&
			sysctl_overcommit_memory != OVERCOMMIT_NEVER;
	struct wasm_user_pages *user = &mm->context.user;
	unsigned long had = user->pages;
	int order = MAX_PAGE_ORDER;
	int ret = -ENOMEM;

	/* An obvious overcommit, by the rule for mappings. */
	if (pages > had && sysctl_overcommit_memory == OVERCOMMIT_GUESS &&
	    pages - had > totalram_pages())
		return -ENOMEM;

	while (user->pages < pages) {
		gfp_t gfp = GFP_HIGHUSER;
		struct folio *folio;

		order = min_t(int, order, ilog2(pages - user->pages));
		/* Whole blocks only if they are there for the taking. */
		if (order)
			gfp = (gfp & ~__GFP_DIRECT_RECLAIM) | __GFP_NOWARN |
			      __GFP_NORETRY;
		else if (!may_kill)
			gfp |= __GFP_RETRY_MAYFAIL | __GFP_NOWARN;

		folio = folio_alloc(gfp, order);
		if (folio && mem_cgroup_charge(folio, charge_mm, gfp)) {
			folio_put(folio);
			folio = NULL;
		}
		if (!folio) {
			if (order) {
				order--;
				continue;
			}
			goto fail;
		}

		list_add_tail(&folio->lru, &user->folios);
		lruvec_stat_mod_folio(folio, NR_ANON_MAPPED, 1L << order);
		/* add_mm_counter() would trace it, which needs an MMU. */
		percpu_counter_add(&mm->rss_stat[MM_ANONPAGES], 1L << order);
		mm->total_vm += 1UL << order;
		user->pages += 1UL << order;

		/* The OOM killer chose this process: do not eat the reserves. */
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto fail;
		}
		cond_resched();
	}
	mm->hiwater_vm = max(mm->hiwater_vm, mm->total_vm);
	/* Exact, unlike what update_hiwater_rss() reads. */
	mm->hiwater_rss = max(mm->hiwater_rss, user->pages);
	return 0;

fail:
	free_user_pages(mm, had);
	return ret;
}

static int commit_user_memory(struct mm_struct *mm, unsigned long maximum)
{
	/*
	 * As for a MAP_NORESERVE mapping, only strict overcommit refuses: most
	 * programs never come near their maximum, which can exceed all of RAM.
	 */
	if (sysctl_overcommit_memory != OVERCOMMIT_NEVER)
		vm_acct_memory(maximum);
	else if (security_vm_enough_memory_mm(mm, maximum))
		return -ENOMEM;
	mm->context.user.committed = maximum;
	return 0;
}

/*
 * Counts the memory of a new image, before the host makes it. The sizes are
 * in WebAssembly pages.
 */
int wasm_user_memory_reserve(struct mm_struct *mm, unsigned long pages,
			     unsigned long maximum_pages)
{
	int ret;

	ret = commit_user_memory(mm, maximum_pages << WASM_PAGE_ORDER);
	if (ret)
		return ret;
	ret = alloc_user_pages(mm, mm, pages << WASM_PAGE_ORDER);
	if (ret) {
		wasm_user_memory_release(mm);
		return ret;
	}
	mm->start_brk = mm->brk = mm->context.user.pages << PAGE_SHIFT;
	return 0;
}

/*
 * Counts the copy a fork is about to make of current's memory, for its new
 * @mm. The child has yet to join its cgroup, and starts in its parent's.
 */
int wasm_user_memory_copy(struct mm_struct *mm)
{
	struct wasm_user_pages *user = &current->mm->context.user;
	unsigned long pages = READ_ONCE(user->pages);
	int ret;

	ret = commit_user_memory(mm, user->committed);
	if (ret)
		return ret;
	/* The caller frees @mm, and with it what this took, if it fails. */
	ret = alloc_user_pages(mm, current->mm, pages);
	/* Another thread may have moved it since dup_mm() copied it. */
	mm->brk = min(pages, MAX_USER_PAGES) << PAGE_SHIFT;
	return ret;
}

/* The last user of @mm is gone, or an exec that never happened. */
void wasm_user_memory_release(struct mm_struct *mm)
{
	free_user_pages(mm, 0);
	vm_unacct_memory(mm->context.user.committed);
	mm->context.user.committed = 0;
}

/*
 * The break is the end of the memory, which libc hands out from the linker's
 * __heap_end up. It never moves down: a WebAssembly memory cannot shrink.
 * RLIMIT_AS and RLIMIT_DATA apply as they stand now, unlike the maximum, which
 * took RLIMIT_AS at exec.
 */
SYSCALL_DEFINE1(wasm_brk, unsigned long, brk)
{
	struct mm_struct *mm = current->mm;
	struct wasm_user_pages *user = &mm->context.user;
	unsigned long old, want;

	if (mmap_write_lock_killable(mm))
		return mm->brk;
	old = user->pages;
	want = ALIGN(PFN_UP(brk), 1UL << WASM_PAGE_ORDER);
	/* The program may have grown past the break by itself. */
	if (brk <= mm->brk || want <= old || want > min(user->committed, MAX_USER_PAGES))
		goto out;
	if (want << PAGE_SHIFT > rlimit(RLIMIT_AS) ||
	    check_data_rlimit(rlimit(RLIMIT_DATA), want << PAGE_SHIFT,
			      mm->start_brk, mm->end_data, mm->start_data))
		goto out;
	if (alloc_user_pages(mm, mm, want))
		goto out;
	/* The host can refuse: the pages are ours, but not the tab's. */
	if (wasm_user_memory_grow((want - old) >> WASM_PAGE_ORDER) < 0) {
		free_user_pages(mm, old);
		goto out;
	}
	mm->brk = user->pages << PAGE_SHIFT;
out:
	brk = mm->brk;
	mmap_write_unlock(mm);
	return brk;
}

void wasm_user_memory_sync(void)
{
	struct mm_struct *mm = current->mm;
	unsigned long pages;

	if (mmap_write_lock_killable(mm))
		return;
	pages = (unsigned long)wasm_user_memory_size() << WASM_PAGE_ORDER;
	if (pages > mm->context.user.pages) {
		if (alloc_user_pages(mm, mm, pages))
			force_fatal_sig(SIGKILL);
		else
			mm->brk = min(pages, MAX_USER_PAGES) << PAGE_SHIFT;
	}
	mmap_write_unlock(mm);
}
