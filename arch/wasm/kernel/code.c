// SPDX-License-Identifier: GPL-2.0-only
/*
 * Code a running process loads: shared libraries, and what a JIT emits.
 *
 * Each thread of a process is an instance of its own, in a worker of its own,
 * with its own function table, and engines cannot share a table between
 * workers. So the kernel keeps the process's code as a log, and every thread
 * replays the log into its own table. An entry holds all that takes: the
 * module, and what its imports bind to. Replaying it gives the same functions
 * at the same table indices in every thread, so function pointers mean the
 * same in all of them.
 *
 * A thread replays before it returns to userspace, where TIF_CODE_SYNC sends
 * it here, and a new thread replays before it first gets there. Loading waits
 * until no thread can still run on its old table. That needs no message to a
 * busy worker, and no cooperation from it beyond its next system call: a
 * thread that is not on a cpu is inside the kernel, as nothing preempts
 * userspace, and has the flag to meet on its way out.
 */

#include <asm/code.h>
#include <asm/exec_cache.h>
#include <asm/wasm_imports.h>
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/refcount.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <uapi/asm/code.h>

#define WASM_CODE_MAX_LINKS	100000
#define WASM_CODE_CHUNK		SZ_256K

struct wasm_code {
	struct list_head node;
	refcount_t ref;
	u32 seq;
	u32 handle;
	/* Whether this entry undoes the one that had its handle. */
	bool unload;
	struct wasm_code_load args;
	/*
	 * The module, for threads that existed when it was loaded: they cannot
	 * receive a Module while they run, so they compile their own. A new
	 * thread gets the Modules of the thread that made it.
	 */
	struct file *file;
	void *bytes;
	u32 size;
	struct wasm_code_link links[];
};

static void put_code(struct wasm_code *code)
{
	if (!refcount_dec_and_test(&code->ref))
		return;
	if (code->file)
		fput(code->file);
	kvfree(code->bytes);
	kvfree(code);
}

/* Hands the host the module's bytes, for its next code_link(). */
static int send_bytes(struct wasm_code *code)
{
	loff_t pos = 0;
	void *chunk;
	int ret;

	ret = wasm_user_compile_begin(code->size);
	if (ret)
		return ret;
	if (!code->file)
		return wasm_user_compile_write(code->bytes, 0, code->size);

	chunk = kmalloc(min_t(u32, code->size, WASM_CODE_CHUNK), GFP_KERNEL);
	if (!chunk)
		return -ENOMEM;
	while (pos < code->size) {
		u32 offset = pos;
		ssize_t n = kernel_read(code->file, chunk,
					min_t(u32, code->size - offset,
					      WASM_CODE_CHUNK), &pos);

		ret = n < 0 ? n : !n ? -EIO :
			wasm_user_compile_write(chunk, offset, n);
		if (ret)
			break;
	}
	kfree(chunk);
	return ret;
}

/* Links an entry into this thread's instance. */
static int link_code(struct wasm_code *code, struct wasm_exec_lookup *cache)
{
	struct wasm_code_host host = {
		.handle = code->handle,
		.links = code->links,
		.nr_imports = code->args.nr_imports,
		.nr_slots = code->args.nr_slots,
		.first_slot = code->args.first_slot,
		.table_base = code->args.table_base,
		.table_size = code->args.table_size,
	};
	struct thread_info *ti = current_thread_info();
	int ret;

	if (code->unload) {
		wasm_user_code_unlink(&host);
		return 0;
	}
	if (cache && cache->role == WASM_EXEC_HIT)
		host.cached = wasm_exec_cache_handle(cache);

	/* The module's start function gets no system calls. */
	ti->exec_preparing = true;
	ret = wasm_user_code_link(&host);
	ti->exec_preparing = false;
	if (ret != WASM_CODE_NEED_BYTES)
		return ret;

	ret = send_bytes(code);
	if (cache && !ret)
		host.image = wasm_exec_cache_image(cache);
	if (!ret) {
		ti->exec_preparing = true;
		ret = wasm_user_code_link(&host);
		ti->exec_preparing = false;
	}
	if (cache)
		wasm_exec_cache_compiled(cache, ret);
	if (ret)
		wasm_user_compile_abort();
	return ret;
}

/* Replays what this thread has yet to see of the log. */
void wasm_code_sync(void)
{
	struct wasm_code_log *log = &current->mm->context.code;
	struct thread_info *ti = current_thread_info();
	struct wasm_code *code, *next;

	/* Before the log is read: a later entry sets it again. */
	clear_thread_flag(TIF_CODE_SYNC);
	smp_mb__after_atomic();

	for (;;) {
		next = NULL;
		mutex_lock(&log->lock);
		list_for_each_entry(code, &log->entries, node) {
			if (code->seq > ti->code_seq) {
				next = code;
				refcount_inc(&next->ref);
				break;
			}
		}
		mutex_unlock(&log->lock);
		if (!next)
			return;
		/*
		 * This thread cannot go on without code that the others have.
		 * It linked in the thread that loaded it, so this is for want
		 * of memory.
		 */
		if (link_code(next, NULL)) {
			pr_warn_ratelimited("%s (%d): no memory for loaded code\n",
					    current->comm, task_pid_nr(current));
			put_code(next);
			force_fatal_sig(SIGKILL);
			return;
		}
		ti->code_seq = next->seq;
		put_code(next);
	}
}

/*
 * Waits until every other thread that uses this mm has either replayed the
 * log or is inside the kernel, to replay it on its way out.
 */
static void sync_others(bool wait)
{
	struct mm_struct *mm = current->mm;
	struct task_struct *group, *task;
	unsigned int us = 20;
	bool flag = true;
	bool busy;

	if (atomic_read(&mm->mm_users) == 1)
		return;
	do {
		busy = false;
		rcu_read_lock();
		for_each_process_thread(group, task) {
			if (task == current || READ_ONCE(task->mm) != mm)
				continue;
			if (flag)
				set_tsk_thread_flag(task, TIF_CODE_SYNC);
			/* Pairs with a task's reading its flags as it leaves. */
			smp_mb();
			if (task_curr(task) &&
			    test_tsk_thread_flag(task, TIF_CODE_SYNC))
				busy = true;
		}
		rcu_read_unlock();
		flag = false;
		if (!busy || !wait || fatal_signal_pending(current))
			return;
		usleep_range_state(us, us * 2, TASK_KILLABLE);
		us = min(us * 2, 2000u);
	} while (true);
}

static void append(struct wasm_code_log *log, struct wasm_code *code)
{
	code->seq = ++log->seq;
	list_add_tail(&code->node, &log->entries);
	current_thread_info()->code_seq = code->seq;
}

static int get_source(struct wasm_code *code)
{
	struct wasm_code_load *args = &code->args;
	loff_t size;

	if (args->code) {
		if (!args->size || args->size > SZ_1G)
			return -EINVAL;
		code->size = args->size;
		code->bytes = kvmalloc(code->size, GFP_KERNEL);
		if (!code->bytes)
			return -ENOMEM;
		if (copy_from_user(code->bytes, u64_to_user_ptr(args->code),
				   code->size))
			return -EFAULT;
		return 0;
	}
	code->file = fget(args->fd);
	if (!code->file)
		return -EBADF;
	if (!(code->file->f_mode & FMODE_READ))
		return -EBADF;
	if (path_noexec(&code->file->f_path))
		return -EPERM;
	size = i_size_read(file_inode(code->file));
	if (size <= 0 || size > SZ_1G)
		return -ENOEXEC;
	code->size = size;
	return 0;
}

SYSCALL_DEFINE2(wasm_code_load, struct wasm_code_load __user *, uargs,
		size_t, usize)
{
	struct wasm_code_log *log = &current->mm->context.code;
	struct wasm_exec_lookup cache = {};
	struct wasm_code_load args;
	struct wasm_code *code;
	size_t nr_links;
	int ret;

	BUILD_BUG_ON(sizeof(args) != WASM_CODE_LOAD_SIZE_VER0);
	if (usize < WASM_CODE_LOAD_SIZE_VER0 || usize > PAGE_SIZE)
		return -EINVAL;
	ret = copy_struct_from_user(&args, sizeof(args), uargs, usize);
	if (ret)
		return ret;
	if (args.flags & ~WASM_CODE_NOWAIT || args.pad)
		return -EINVAL;
	if (args.nr_imports > WASM_CODE_MAX_LINKS ||
	    args.nr_slots > WASM_CODE_MAX_LINKS)
		return -E2BIG;

	nr_links = args.nr_imports + args.nr_slots;
	code = kvzalloc(struct_size(code, links, nr_links), GFP_KERNEL);
	if (!code)
		return -ENOMEM;
	refcount_set(&code->ref, 1);
	code->args = args;
	ret = -EFAULT;
	if (copy_from_user(code->links, u64_to_user_ptr(args.links),
			   nr_links * sizeof(*code->links)))
		goto put;
	ret = get_source(code);
	if (ret)
		goto put;
	if (code->file) {
		loff_t size = code->size;

		ret = wasm_exec_cache_lookup(code->file, &size, &cache);
		if (ret)
			goto put;
		code->size = size;
	}

	/* The new module may import from any that came before it. */
	for (;;) {
		wasm_code_sync();
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto finish;
		}
		mutex_lock(&log->lock);
		if (log->seq == current_thread_info()->code_seq)
			break;
		mutex_unlock(&log->lock);
	}
	code->handle = ++log->next_handle;
	ret = link_code(code, &cache);
	if (!ret) {
		ret = code->handle;
		append(log, code);
		/* Nobody is left who would have to compile it. */
		if (atomic_read(&current->mm->mm_users) == 1) {
			kvfree(code->bytes);
			code->bytes = NULL;
		}
	}
	mutex_unlock(&log->lock);
finish:
	wasm_exec_cache_finish(&cache);
	if (ret > 0) {
		sync_others(!(args.flags & WASM_CODE_NOWAIT));
		return ret;
	}
put:
	put_code(code);
	return ret;
}

SYSCALL_DEFINE1(wasm_code_unload, int, handle)
{
	struct wasm_code_log *log = &current->mm->context.code;
	struct wasm_code *code, *found = NULL, *undo;

	undo = kvzalloc(sizeof(*undo), GFP_KERNEL);
	if (!undo)
		return -ENOMEM;
	refcount_set(&undo->ref, 1);
	wasm_code_sync();

	mutex_lock(&log->lock);
	list_for_each_entry(code, &log->entries, node) {
		if (!code->unload && code->handle == handle)
			found = code;
	}
	if (!found) {
		mutex_unlock(&log->lock);
		put_code(undo);
		return -EINVAL;
	}
	list_del(&found->node);
	undo->handle = handle;
	undo->unload = true;
	undo->args.table_base = found->args.table_base;
	undo->args.table_size = found->args.table_size;
	put_code(found);
	link_code(undo, NULL);
	append(log, undo);
	/* A thread that starts later never sees the module at all. */
	if (atomic_read(&current->mm->mm_users) == 1) {
		list_del(&undo->node);
		put_code(undo);
	}
	mutex_unlock(&log->lock);
	sync_others(true);
	return 0;
}

/* A COPY clone's worker replays its parent's log into its own copy. */
int wasm_code_init_mm(struct mm_struct *mm)
{
	struct wasm_code_log *log = &mm->context.code;
	/* dup_mm() copied the parent's; a new mm is all zeroes. */
	bool copied = log->entries.next;
	struct wasm_code *code, *copy;

	mutex_init(&log->lock);
	INIT_LIST_HEAD(&log->entries);
	if (!copied)
		return 0;
	/* The parent is single-threaded, and here: its log stands still. */
	list_for_each_entry(code, &current->mm->context.code.entries, node) {
		size_t size = struct_size(code, links, code->args.nr_imports +
					  code->args.nr_slots);

		if (code->unload)
			continue;
		copy = kvmalloc(size, GFP_KERNEL);
		if (!copy) {
			wasm_code_destroy_mm(mm);
			return -ENOMEM;
		}
		memcpy(copy, code, size);
		refcount_set(&copy->ref, 1);
		/* The child gets every Module from its parent's worker. */
		copy->file = code->file ? get_file(code->file) : NULL;
		copy->bytes = NULL;
		list_add_tail(&copy->node, &log->entries);
	}
	return 0;
}

void wasm_code_destroy_mm(struct mm_struct *mm)
{
	struct wasm_code *code, *next;

	list_for_each_entry_safe(code, next, &mm->context.code.entries, node) {
		list_del(&code->node);
		put_code(code);
	}
}
