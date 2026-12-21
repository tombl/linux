// SPDX-License-Identifier: GPL-2.0
#include <asm/user_mode.h>
#include <linux/entry-common.h>
#include <linux/mm.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <asm/futex.h>
#include <asm/irq.h>
#include <asm/wasm_imports.h>

/*
 * The same permission test as the inline user walker. Linux must see the
 * first access to an old page and the first write to a clean page.
 */
static bool usable(pte_t pte, bool write)
{
	return pte_access_permitted(pte, write) && pte_young(pte) &&
	       (!write || pte_dirty(pte));
}

static void *physical(pte_t pte, unsigned long addr)
{
	return __va((pte_val(pte) & PAGE_MASK) | offset_in_page(addr));
}

/*
 * Keep the PTE locked across each page-sized copy or atomic operation.
 * No physical address survives a fault. In particular, a write through a
 * kernel pointer has to break COW exactly like a store from the guest.
 */
struct user_page {
	spinlock_t *ptl;
	pte_t *ptep;
};

static void unlock_user_page(struct user_page *page)
{
	pte_unmap_unlock(page->ptep, page->ptl);
}

static void *lock_user_page(struct user_page *page, unsigned long addr, bool write)
{
	struct mm_struct *mm = current->mm;
	unsigned int flags = write ? FAULT_FLAG_WRITE : 0;
	pmd_t *pmd;
	pte_t pte;
	bool unlocked;
	int ret;

	if (!mm || addr >= TASK_SIZE)
		return NULL;

	for (;;) {
		pmd = pmd_off(mm, addr);
		page->ptep = pte_offset_map_lock(mm, pmd, addr, &page->ptl);
		if (page->ptep) {
			pte = ptep_get(page->ptep);
			if (usable(pte, write))
				return physical(pte, addr);
			unlock_user_page(page);
		}

		if (faulthandler_disabled() || mmap_read_lock_killable(mm))
			return NULL;
		unlocked = false;
		ret = fixup_user_fault(mm, addr, flags, &unlocked);
		mmap_read_unlock(mm);
		if (ret)
			return NULL;
	}
}

static unsigned long copy_user(void *buf, unsigned long addr, unsigned long n,
			       bool write)
{
	while (n) {
		struct user_page page;
		unsigned long len = min(n, PAGE_SIZE - offset_in_page(addr));
		void *mem = lock_user_page(&page, addr, write);

		if (!mem)
			break;
		if (!buf)
			memset(mem, 0, len);
		else if (write)
			memcpy(mem, buf, len);
		else
			memcpy(buf, mem, len);
		unlock_user_page(&page);
		if (buf)
			buf += len;
		addr += len;
		n -= len;
	}
	return n;
}

unsigned long wasm_user_read(void *to, const void __user *from, unsigned long n)
{
	return copy_user(to, (unsigned long)from, n, false);
}

unsigned long wasm_user_write(void __user *to, const void *from, unsigned long n)
{
	return copy_user((void *)from, (unsigned long)to, n, true);
}

unsigned long wasm_user_write_zeroes(void __user *to, unsigned long n)
{
	return copy_user(NULL, (unsigned long)to, n, true);
}

int wasm_user_futex_atomic_op(int *oldval, u32 __user *uaddr, int op, int arg)
{
	struct user_page page;
	unsigned long addr = (unsigned long)uaddr;
	u32 *word;
	int ret = 0;

	if (!IS_ALIGNED(addr, sizeof(*word)))
		return -EFAULT;
	word = lock_user_page(&page, addr, true);
	if (!word)
		return -EFAULT;

	switch (op) {
	case FUTEX_OP_SET:
		*oldval = __atomic_exchange_n(word, arg, __ATOMIC_SEQ_CST);
		break;
	case FUTEX_OP_ADD:
		*oldval = __atomic_fetch_add(word, arg, __ATOMIC_SEQ_CST);
		break;
	case FUTEX_OP_OR:
		*oldval = __atomic_fetch_or(word, arg, __ATOMIC_SEQ_CST);
		break;
	case FUTEX_OP_ANDN:
		*oldval = __atomic_fetch_and(word, ~arg, __ATOMIC_SEQ_CST);
		break;
	case FUTEX_OP_XOR:
		*oldval = __atomic_fetch_xor(word, arg, __ATOMIC_SEQ_CST);
		break;
	default:
		ret = -ENOSYS;
	}
	unlock_user_page(&page);
	return ret;
}

int wasm_user_futex_atomic_cmpxchg(u32 *oldval, u32 __user *uaddr,
				  u32 expected, u32 replacement)
{
	struct user_page page;
	unsigned long addr = (unsigned long)uaddr;
	u32 *word;

	if (!IS_ALIGNED(addr, sizeof(*word)))
		return -EFAULT;
	word = lock_user_page(&page, addr, true);
	if (!word)
		return -EFAULT;
	*oldval = cmpxchg(word, expected, replacement);
	unlock_user_page(&page);
	return 0;
}

static void user_fault(unsigned long addr, bool write, struct pt_regs *regs)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned int flags = FAULT_FLAG_DEFAULT | FAULT_FLAG_USER;
	vm_fault_t fault;

	if (write)
		flags |= FAULT_FLAG_WRITE;
retry:
	if (addr >= TASK_SIZE || mmap_read_lock_killable(mm))
		goto unmapped;
	vma = vma_lookup(mm, addr);
	if (!vma) {
		mmap_read_unlock(mm);
		goto unmapped;
	}
	if (!(vma->vm_flags & (write ? VM_WRITE : VM_READ | VM_WRITE | VM_EXEC))) {
		mmap_read_unlock(mm);
		force_sig_fault(SIGSEGV, SEGV_ACCERR, (void __user *)addr);
		return;
	}

	fault = handle_mm_fault(vma, addr, flags, regs);
	if (fault & VM_FAULT_COMPLETED)
		return;
	if (fault & VM_FAULT_RETRY) {
		if (signal_pending(current))
			return;
		flags |= FAULT_FLAG_TRIED;
		goto retry;
	}
	mmap_read_unlock(mm);
	if (!(fault & VM_FAULT_ERROR))
		return;
	if (fault & VM_FAULT_OOM)
		pagefault_out_of_memory();
	else if (fault & VM_FAULT_SIGSEGV)
		goto unmapped;
	else
		force_sig_fault(SIGBUS, BUS_ADRERR, (void __user *)addr);
	return;

unmapped:
	force_sig_fault(SIGSEGV, SEGV_MAPERR, (void __user *)addr);
}

void wasm_finish_handler_escape(void);

/* A poll or a page fault interrupts computation, never a syscall to restart. */
static noinline void user_trap(unsigned long addr, bool write, bool fault)
{
	struct pt_regs *regs = current_pt_regs();

	wasm_leave_user();
	local_irq_disable();
	rcu_note_context_switch(false);
	irqentry_enter_from_user_mode(regs);
	regs->user_mode = 0;
	regs->syscall_nr = -1;
	regs->syscall_return = 0;
	regs->restart_syscall_nr = -1;
	local_irq_enable();

	wasm_timer_check();
	if (fault)
		user_fault(addr, write, regs);

	local_irq_disable();
	irqentry_exit_to_user_mode(regs);
	regs->user_mode = 1;
}

/* Keep all shadow-stack frames out of the non-local exit. */
static __always_inline void finish_trap(void)
{
	struct thread_info *ti = current_thread_info();

	if (unlikely(ti->exec_restart)) {
		ti->exec_restart = false;
		ti->active_siginfo = NULL;
		wasm_user_unwind();
	}
	wasm_enter_user();
	if (unlikely(ti->handler_escaped)) {
		ti->handler_escaped = 0;
		wasm_finish_handler_escape();
		wasm_user_rethrow();
	}
}

__attribute__((export_name("poll"))) void wasm_user_poll(void)
{
	user_trap(0, false, false);
	finish_trap();
}

__attribute__((export_name("user_ptes"))) unsigned long wasm_user_ptes(void)
{
	return (unsigned long)page_address(current->mm->context.leaves);
}

__attribute__((export_name("fault"))) unsigned long
wasm_fault(unsigned long addr, int write)
{
	for (;;) {
		pte_t pte;
		pmd_t pmd;

		user_trap(addr, write, true);
		finish_trap();

		/* A handler can change the mapping, or repair it and return. */
		if (addr >= TASK_SIZE)
			continue;
		pmd = pmdp_get(pmd_off(current->mm, addr));
		pte = ptep_get(pte_offset_kernel(&pmd, addr));
		if (usable(pte, write))
			return (unsigned long)physical(pte, addr);
	}
}
