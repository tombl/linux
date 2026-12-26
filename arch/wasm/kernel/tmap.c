// SPDX-License-Identifier: GPL-2.0-only
/*
 * A process's second address space: its function table. The program takes the
 * first slots, and tmap() and tunmap() map chunks (see chunk.c) onto ranges of
 * the rest.
 *
 * Each thread of a process is an instance of its own, in a worker of its own,
 * with its own function table, and engines cannot share a table between
 * workers. So the kernel keeps the mappings, and every thread makes them in
 * its own table. That gives the same functions at the same slots in every
 * thread, so function pointers mean the same in all of them.
 *
 * A thread catches up before it returns to userspace, where TIF_TABLE_SYNC
 * sends it here, and a new thread before it first gets there. tmap() waits
 * until no thread can still run on its old table. That needs no message to a
 * busy worker, and no cooperation from it beyond its next system call: a
 * thread that is in the kernel has the flag to meet on its way out.
 */

#include <asm/chunk.h>
#include <asm/tmap.h>
#include <asm/wasm_imports.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/security.h>
#include <linux/shmem_fs.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <uapi/asm/tmap.h>

/* How long tmap() waits for a computing thread before it says so. */
#define SYNC_WARN (10 * HZ)
/*
 * The most bytes of a chunk to copy at once. A copy of no more than this is in
 * memory, as a file would take whole pages for it.
 */
#define COPY_BYTES SZ_64K

struct wasm_mapping {
	/* In the table's mapped list, then in its unmapped one. */
	struct list_head node;
	/* In the table's copies, or empty. */
	struct list_head copies;
	/* The table's seq with this change. */
	u32 mapped_seq, unmapped_seq;
	u32 slot, slots;
	unsigned long data;
	/* NULL for a reservation. */
	struct wasm_chunk *chunk;
	/*
	 * A copy of the chunk, which nothing can change, for threads that
	 * existed when it was mapped: they cannot receive a module while they
	 * run, so they compile their own. A new thread gets the modules of the
	 * thread that made it.
	 */
	struct wasm_chunk_source copy;
	/* For prune(). */
	bool needed;
};

static void free_copy(struct wasm_mapping *m)
{
	list_del_init(&m->copies);
	if (m->copy.file)
		fput(m->copy.file);
	kfree(m->copy.memory);
	m->copy = (struct wasm_chunk_source){};
}

static void free_mapping(struct wasm_mapping *m)
{
	if (m->chunk)
		wasm_chunk_put(m->chunk);
	free_copy(m);
	kfree(m);
}

/* Undoes a mapping in this thread's table, also one that was half made. */
static void undo(struct wasm_table *table, struct wasm_mapping *m)
{
	struct wasm_mapping *other;

	wasm_user_clear(m->slot, m->slots);
	/* The same file may be mapped twice, by way of the cache. */
	if (wasm_chunk_is_cached(m->chunk)) {
		list_for_each_entry(other, &table->mapped, node) {
			if (other->chunk == m->chunk)
				return;
		}
	}
	wasm_user_module_drop(wasm_chunk_handle(m->chunk));
}

/* Makes a mapping in this thread's table. */
static int apply(struct wasm_mapping *m)
{
	int ret;

	if (!m->chunk)
		return 0;
	ret = wasm_chunk_instantiate(m->chunk, m->slot, m->slots, m->data);
	if (ret != -ENOENT || WARN_ON_ONCE(!m->copy.size))
		return ret;
	ret = wasm_chunk_compile(m->chunk, &m->copy);
	return ret ?: wasm_chunk_instantiate(m->chunk, m->slot, m->slots,
					     m->data);
}

static int sync_locked(struct wasm_table *table)
{
	struct thread_info *ti = current_thread_info();
	struct wasm_mapping *m;
	int ret = 0;

	/* Before the lists are read: a later change sets it again. */
	clear_thread_flag(TIF_TABLE_SYNC);
	smp_mb__after_atomic();

	if (!ti->table_fresh && ti->table_seq == table->seq)
		return 0;

	if (ti->table_fresh) {
		ret = wasm_load_program();
		if (ret)
			goto fail;
	}
	/* These go first, as others may have their slots by now. */
	list_for_each_entry_reverse(m, &table->unmapped, node) {
		if (m->unmapped_seq <= ti->table_seq)
			break;
		undo(table, m);
	}
	/* Find the first that is new here, from the end. */
	m = list_entry(&table->mapped, struct wasm_mapping, node);
	list_for_each_entry_continue_reverse(m, &table->mapped, node) {
		if (!ti->table_fresh && m->mapped_seq <= ti->table_seq)
			break;
	}
	list_for_each_entry_continue(m, &table->mapped, node) {
		ret = apply(m);
		if (ret)
			goto fail;
	}
	ti->table_fresh = false;
	WRITE_ONCE(ti->table_seq, table->seq);
	return 0;
fail:
	/* Not back to userspace like this. */
	set_thread_flag(TIF_TABLE_SYNC);
	return ret;
}

/*
 * Brings this thread's table up to date, which for an empty one starts with the
 * program. A thread cannot go on without code that the others have, so if this
 * fails, the process has to die. The thread that called tmap() has mapped the
 * same chunk, so that is for want of memory, or as the program puts functions
 * past its table's end.
 */
int wasm_table_sync(void)
{
	struct wasm_table *table = &current->mm->context.table;
	int ret;

	down_read(&table->lock);
	ret = sync_locked(table);
	up_read(&table->lock);
	if (ret)
		pr_warn_ratelimited("%s (%d): cannot map code: error %d\n",
				    current->comm, task_pid_nr(current), ret);
	return ret;
}

/* An io_uring worker, say, uses the mm but never runs user code. */
static bool has_table(struct task_struct *task)
{
	return !(task->flags & (PF_KTHREAD | PF_USER_WORKER));
}

/*
 * Frees what no thread needs any more: the copies of what all of them have
 * mapped, and what was unmapped and none of them still has. One that has seen
 * neither change needs nothing of the latter, however long it sleeps.
 */
static void prune(struct mm_struct *mm)
{
	struct wasm_table *table = &mm->context.table;
	int users = atomic_read(&mm->mm_users), found = 0;
	struct task_struct *group, *task;
	struct wasm_mapping *m, *next;
	u32 oldest = U32_MAX, seq;

	if (list_empty(&table->copies) && list_empty(&table->unmapped))
		return;
	/* No thread is halfway through catching up while this has the lock. */
	if (!down_write_trylock(&table->lock))
		return;
	list_for_each_entry(m, &table->unmapped, node)
		m->needed = false;
	rcu_read_lock();
	for_each_process_thread(group, task) {
		if (READ_ONCE(task->mm) != mm)
			continue;
		found++;
		if (!has_table(task))
			continue;
		seq = READ_ONCE(task_thread_info(task)->table_seq);
		oldest = min(oldest, seq);
		list_for_each_entry_reverse(m, &table->unmapped, node) {
			if (m->unmapped_seq <= seq)
				break;
			if (m->mapped_seq <= seq)
				m->needed = true;
		}
	}
	rcu_read_unlock();
	/* There may be a thread that is only being made. */
	if (found < users)
		goto unlock;
	list_for_each_entry_safe(m, next, &table->copies, copies) {
		if (m->mapped_seq > oldest)
			break;
		free_copy(m);
	}
	list_for_each_entry_safe(m, next, &table->unmapped, node) {
		if (m->needed)
			continue;
		list_del(&m->node);
		free_mapping(m);
	}
unlock:
	up_write(&table->lock);
}

/*
 * Whether a thread may be running user code. One that is not on a cpu is in the
 * kernel, as nothing preempts userspace.
 */
static bool may_run_user_code(struct task_struct *task)
{
	return task_curr(task);
}

/*
 * One look at the other threads that run user code in this mm. Returns one
 * that may still run on its old table.
 */
static struct task_struct *busy_thread(struct mm_struct *mm, bool flag)
{
	struct task_struct *group, *task, *busy = NULL;

	rcu_read_lock();
	for_each_process_thread(group, task) {
		if (READ_ONCE(task->mm) != mm || task == current ||
		    !has_table(task))
			continue;
		if (flag)
			set_tsk_thread_flag(task, TIF_TABLE_SYNC);
		/* Pairs with a task's reading its flags as it leaves. */
		smp_mb();
		if (!busy && may_run_user_code(task) &&
		    test_tsk_thread_flag(task, TIF_TABLE_SYNC))
			busy = get_task_struct(task);
	}
	rcu_read_unlock();
	return busy;
}

/*
 * Has every other thread that uses this mm catch up on its way out of the
 * kernel, and waits for those that run user code to get there.
 */
static void sync_others(bool wait)
{
	struct mm_struct *mm = current->mm;
	unsigned long start = jiffies;
	struct task_struct *busy;
	unsigned int us = 20;
	bool warned = false;
	bool flag = true;
	ktime_t delay;

	while (atomic_read(&mm->mm_users) > 1) {
		busy = busy_thread(mm, flag);
		flag = false;
		if (!busy)
			break;
		/*
		 * It may compute for long, or spin on a lock that this thread
		 * holds, and then this never ends. Nothing here tells which.
		 */
		if (wait && !warned && time_after(jiffies, start + SYNC_WARN)) {
			warned = true;
			pr_warn_ratelimited("%s (%d): tmap() still waits for thread %d, which makes no system calls\n",
					    current->comm, task_pid_nr(current),
					    task_pid_nr(busy));
		}
		put_task_struct(busy);
		if (!wait || fatal_signal_pending(current))
			break;
		/* Unlike usleep_range_state(), this ends when a signal comes. */
		delay = us_to_ktime(us);
		set_current_state(TASK_KILLABLE);
		schedule_hrtimeout_range(&delay, delay, HRTIMER_MODE_REL);
		us = min(us * 2, 2000u);
	}
	prune(mm);
}

/*
 * Empties a range. Like a file mapping without an MMU, a chunk is unmapped
 * whole.
 */
static int unmap_locked(struct wasm_table *table, unsigned long slot,
			unsigned long slots)
{
	unsigned long index = slot, last = slot + slots - 1;
	struct wasm_mapping *m;

	mt_for_each(&table->tree, m, index, last) {
		if (m->slot < slot || m->slot + m->slots - 1 > last)
			return -EINVAL;
	}
	index = slot;
	mt_for_each(&table->tree, m, index, last) {
		mtree_erase(&table->tree, m->slot);
		list_del(&m->node);
		if (!m->chunk) {
			free_mapping(m);
			continue;
		}
		/* A thread that has not seen it yet never will. */
		free_copy(m);
		m->unmapped_seq = ++table->seq;
		list_add_tail(&m->node, &table->unmapped);
		undo(table, m);
	}
	WRITE_ONCE(current_thread_info()->table_seq, table->seq);
	return 0;
}

/* The program has the slots before this. */
static u32 first_slot(void)
{
	return wasm_chunk_info(current->mm->context.program)->table_min;
}

/* Finds slots for a mapping, as mmap() would, and takes them. */
static int place_locked(struct wasm_table *table, struct wasm_mapping *m,
			unsigned long slot, unsigned long slots, bool fixed)
{
	int ret;

	if (fixed) {
		ret = unmap_locked(table, slot, slots);
		if (ret)
			return ret;
	}
	ret = slot < first_slot() ? -EEXIST :
		mtree_insert_range(&table->tree, slot, slot + slots - 1, m,
				   GFP_KERNEL);
	if (ret == -EEXIST && !fixed)
		ret = mtree_alloc_range(&table->tree, &slot, m, slots,
					first_slot(), WASM_TABLE_SLOTS - 1,
					GFP_KERNEL);
	m->slot = slot;
	m->slots = slots;
	return ret == -EBUSY ? -ENOMEM : ret;
}

/*
 * Copies the chunk that args describe, from the file that they name or from
 * the program's memory. The caller frees the copy, also if this fails.
 */
static int copy_chunk(const struct tmap_args *args, struct file *file,
		      struct wasm_chunk_source *copy)
{
	const char __user *bytes = u64_to_user_ptr(args->offset);
	void *buffer __free(kfree) = NULL;
	loff_t from = args->offset, pos = 0;
	ssize_t n;

	buffer = kmalloc(min(args->length, COPY_BYTES), GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;
	if (args->length > COPY_BYTES) {
		struct file *whole = shmem_kernel_file_setup("tmap", 0,
							     EMPTY_VMA_FLAGS);

		if (IS_ERR(whole))
			return PTR_ERR(whole);
		copy->file = whole;
	}
	while (copy->size < args->length) {
		void *to = copy->file ? buffer : buffer + copy->size;

		n = min(args->length - copy->size, COPY_BYTES);
		if (file)
			n = kernel_read(file, to, n, &from);
		else if (copy_from_user(to, bytes + copy->size, n))
			n = -EFAULT;
		if (n > 0 && copy->file)
			n = kernel_write(copy->file, buffer, n, &pos);
		if (n <= 0)
			return n ?: -ENOEXEC;
		copy->size += n;
	}
	if (!copy->file)
		copy->memory = no_free_ptr(buffer);
	return 0;
}

/* Checks whether a file may be mapped as code, as mmap() would. */
static int may_map(struct file *file)
{
	if (!(file->f_mode & FMODE_READ))
		return -EACCES;
	if (path_noexec(&file->f_path))
		return -EPERM;
	if (!S_ISREG(file_inode(file)->i_mode))
		return -ENODEV;
	return security_mmap_file(file, PROT_READ | PROT_EXEC, MAP_PRIVATE);
}

/*
 * Maps a whole file by way of the cache, and notes that the program needs it.
 * Returns NULL if this worker did not get the module, as it only gets one that
 * is cached when it starts, or if the file is open for writing: the cache takes
 * a file that cannot change until it has been read.
 */
static struct wasm_chunk *get_cached(struct file *file)
{
	mm_context_t *context = &current->mm->context;
	struct wasm_chunk *chunk;
	struct file *program;

	if (deny_write_access(file))
		return NULL;
	chunk = wasm_chunk_open(file);
	allow_write_access(file);
	if (IS_ERR(chunk))
		return chunk;
	if (context->image) {
		wasm_chunk_add_need(context->image, chunk);
	} else {
		program = get_mm_exe_file(current->mm);
		if (program && file_inode(program) == file_inode(file))
			context->image = wasm_chunk_get(chunk);
		if (program)
			fput(program);
	}
	if (wasm_user_module_held(wasm_chunk_handle(chunk)))
		return chunk;
	wasm_chunk_put(chunk);
	return NULL;
}

/* Compiles the chunk that args describe, unless it is there already. */
static int get_chunk(const struct tmap_args *args, struct wasm_mapping *m)
{
	struct file *file __free(fput) = NULL;
	struct wasm_chunk *chunk = NULL;
	int ret;

	if (args->length > WASM_CHUNK_MAX_SIZE)
		return -EFBIG;
	if (args->fd != -1) {
		file = fget(args->fd);
		if (!file)
			return -EBADF;
		if ((loff_t)args->offset < 0)
			return -EINVAL;
		ret = may_map(file);
	} else {
		if (args->offset != (uintptr_t)args->offset ||
		    !access_ok(u64_to_user_ptr(args->offset), args->length))
			return -EFAULT;
		ret = security_mmap_file(NULL, PROT_READ | PROT_EXEC,
					 MAP_PRIVATE | MAP_ANONYMOUS);
	}
	if (ret)
		return ret;

	/* Other threads would need a copy; see wasm_mapping. */
	if (file && !args->offset &&
	    args->length == i_size_read(file_inode(file)) &&
	    atomic_read(&current->mm->mm_users) == 1)
		chunk = get_cached(file);
	if (!chunk) {
		ret = copy_chunk(args, file, &m->copy);
		if (ret)
			return ret;
		chunk = wasm_chunk_open_uncached(&m->copy);
	}
	if (IS_ERR(chunk))
		return PTR_ERR(chunk);
	m->chunk = chunk;
	if (!wasm_chunk_fits(chunk, current->mm->context.program))
		return -ENOEXEC;
	return 0;
}

SYSCALL_DEFINE2(tmap, const struct tmap_args __user *, uargs, size_t, usize)
{
	struct wasm_table *table = &current->mm->context.table;
	struct wasm_mapping *m;
	struct tmap_args args;
	bool fixed;
	long ret;

	BUILD_BUG_ON(sizeof(args) != TMAP_ARGS_SIZE_VER0);
	if (usize < TMAP_ARGS_SIZE_VER0)
		return -EINVAL;
	if (usize > PAGE_SIZE)
		return -E2BIG;
	ret = copy_struct_from_user(&args, sizeof(args), uargs, usize);
	if (ret)
		return ret;
	fixed = args.flags & TMAP_FIXED;
	if (args.flags & ~(TMAP_RESERVE | TMAP_FIXED | TMAP_NOWAIT))
		return -EINVAL;
	if (!args.slots || args.data != (unsigned long)args.data)
		return -EINVAL;
	if (args.slots > WASM_TABLE_SLOTS || args.slot > WASM_TABLE_SLOTS - args.slots)
		return fixed ? -EINVAL : -ENOMEM;
	if (fixed && args.slot < first_slot())
		return -EINVAL;
	if (args.flags & TMAP_RESERVE ?
		    args.fd != -1 || args.offset || args.length || args.data :
		    !args.length)
		return -EINVAL;

	m = kzalloc_obj(*m, GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	INIT_LIST_HEAD(&m->copies);
	m->data = args.data;
	if (!(args.flags & TMAP_RESERVE)) {
		ret = get_chunk(&args, m);
		if (ret)
			goto free;
	}

	ret = down_write_killable(&table->lock);
	if (ret)
		goto free;
	ret = sync_locked(table);
	if (!ret)
		ret = place_locked(table, m, args.slot, args.slots, fixed);
	if (!ret) {
		ret = apply(m);
		if (ret) {
			mtree_erase(&table->tree, m->slot);
			undo(table, m);
		}
	}
	if (!ret) {
		m->mapped_seq = ++table->seq;
		list_add_tail(&m->node, &table->mapped);
		if (m->copy.size)
			list_add_tail(&m->copies, &table->copies);
		WRITE_ONCE(current_thread_info()->table_seq, table->seq);
		ret = m->slot;
	}
	up_write(&table->lock);
	if (ret > 0) {
		sync_others(!(args.flags & TMAP_NOWAIT));
		return ret;
	}
	/* TMAP_FIXED may have unmapped what was there. */
	sync_others(false);
free:
	free_mapping(m);
	return ret;
}

SYSCALL_DEFINE3(tunmap, unsigned long, slot, unsigned long, slots,
		unsigned int, flags)
{
	struct wasm_table *table = &current->mm->context.table;
	int ret;

	if (flags)
		return -EINVAL;
	if (!slots || slots > WASM_TABLE_SLOTS || slot > WASM_TABLE_SLOTS - slots)
		return -EINVAL;
	ret = down_write_killable(&table->lock);
	if (ret)
		return ret;
	ret = sync_locked(table);
	if (!ret)
		ret = unmap_locked(table, slot, slots);
	up_write(&table->lock);
	if (!ret)
		sync_others(true);
	return ret;
}

/* A COPY clone gets its parent's mappings, which its worker has yet to make. */
int wasm_table_init(struct mm_struct *mm)
{
	struct wasm_table *table = &mm->context.table;
	/* dup_mm() copied the parent's; a new mm is all zeroes. */
	bool copied = table->mapped.next;
	struct wasm_mapping *m, *child;
	int ret = 0;

	init_rwsem(&table->lock);
	mt_init_flags(&table->tree, MT_FLAGS_ALLOC_RANGE);
	INIT_LIST_HEAD(&table->mapped);
	INIT_LIST_HEAD(&table->unmapped);
	INIT_LIST_HEAD(&table->copies);
	if (!copied)
		return 0;

	/* The parent is alone in its mm, so its mappings stand still. */
	list_for_each_entry(m, &current->mm->context.table.mapped, node) {
		child = kmalloc_obj(*child, GFP_KERNEL);
		if (!child) {
			ret = -ENOMEM;
			goto fail;
		}
		*child = *m;
		INIT_LIST_HEAD(&child->copies);
		if (child->chunk)
			wasm_chunk_get(child->chunk);
		/* The child gets every module from its parent's worker. */
		child->copy = (struct wasm_chunk_source){};
		ret = mtree_insert_range(&table->tree, child->slot,
					 child->slot + child->slots - 1, child,
					 GFP_KERNEL);
		if (ret) {
			free_mapping(child);
			goto fail;
		}
		list_add_tail(&child->node, &table->mapped);
	}
	return 0;
fail:
	wasm_table_destroy(mm);
	return ret;
}

void wasm_table_destroy(struct mm_struct *mm)
{
	struct wasm_table *table = &mm->context.table;
	struct wasm_mapping *m, *next;

	list_splice_init(&table->unmapped, &table->mapped);
	list_for_each_entry_safe(m, next, &table->mapped, node)
		free_mapping(m);
	INIT_LIST_HEAD(&table->mapped);
	mtree_destroy(&table->tree);
}
