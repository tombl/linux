// SPDX-License-Identifier: GPL-2.0

#include <asm/remote_vm.h>
#include <asm/wasm_imports.h>
#include <linux/mm.h>
#include <linux/mmu_context.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <linux/wait_bit.h>

/*
 * A worker reaches only the user memory it hosts, and it cannot be given
 * another: a WebAssembly.Memory arrives in a message, and a worker that runs a
 * task never returns to its event loop to receive one. The page has an event
 * loop, so it holds the memory of every mm under a handle, and copies between
 * it and kernel memory for a task in another mm. The target takes no part, so
 * it may be running a loop that makes no system calls.
 *
 * mm->context.memory is that handle. It is 0 from the mm's creation until the
 * worker that hosts its memory shares it, and WASM_MEMORY_RETIRED once no task
 * runs in the mm. The host reuses a memory for another mm after that, so
 * retiring waits, through memory_lock, for the copies under way.
 */
#define WASM_MEMORY_RETIRED U32_MAX

void wasm_share_memory(void)
{
	static atomic_t last_handle;
	mm_context_t *ctx = &current->mm->context;
	u32 handle;

	/* A CLONE_VM child runs in a memory its parent has shared. */
	if (READ_ONCE(ctx->memory))
		return;
	do
		handle = atomic_inc_return(&last_handle);
	while (!handle || handle == WASM_MEMORY_RETIRED);

	wasm_user_share_memory(handle);
	smp_store_release(&ctx->memory, handle);
	smp_mb(); /* Pairs with prepare_to_wait() in wait_var_event(). */
	wake_up_var(&ctx->memory);
}

void wasm_retire_memory(struct mm_struct *mm)
{
	mm_context_t *ctx = &mm->context;
	u32 handle;

	down_write(&ctx->memory_lock);
	handle = ctx->memory;
	WRITE_ONCE(ctx->memory, WASM_MEMORY_RETIRED);
	up_write(&ctx->memory_lock);

	smp_mb(); /* As in wasm_share_memory(). */
	wake_up_var(&ctx->memory);
	if (handle && handle != WASM_MEMORY_RETIRED)
		wasm_kernel_drop_memory(handle);
}

int wasm_access_remote_vm(struct mm_struct *mm, unsigned long addr, void *buf,
			  int len, unsigned int gup_flags)
{
	mm_context_t *ctx = &mm->context;
	u32 done = 0;

	if (len <= 0 || !access_ok((void __user *)addr, len))
		return 0;

	/* An exec's new mm is visible before its image's worker runs. */
	if (wait_var_event_killable(&ctx->memory, READ_ONCE(ctx->memory)))
		return 0;
	if (down_read_killable(&ctx->memory_lock))
		return 0;
	if (ctx->memory != WASM_MEMORY_RETIRED) {
		wasm_kernel_copy_memory(ctx->memory, addr, buf, len,
					gup_flags & FOLL_WRITE, &done);
		/*
		 * The page depends on no task, so keep the cpu. It writes to
		 * this stack and buf, so not even a kill ends the wait.
		 */
		while (!READ_ONCE(done))
			__builtin_wasm_memory_atomic_wait32((int *)&done, 0, -1);
	}
	up_read(&ctx->memory_lock);

	return done ? done - 1 : 0;
}
