#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <asm/chunk.h>
#include <asm/remote_vm.h>
#include <asm/spawn.h>
#include <asm/tmap.h>
#include <linux/auxvec.h>
#include <linux/binfmts.h>
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/personality.h>
#include <linux/ptrace.h>
#include <linux/random.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/syscalls.h>

#define WASM_ARG_LIMIT SZ_256K
#define WASM32_MAX_MEMORY_PAGES (1U << (32 - PAGE_SHIFT))

/*
 * binfmt_wasm hands userland its arguments through a flat blob rather than the
 * ELF stack, so nothing would otherwise supply an auxiliary vector. Unpatched
 * musl still walks for one immediately past envp[]'s NULL terminator, so we lay
 * a real auxv there (see copy_args). AT_RANDOM's 16 bytes live in the blob just
 * after the vector.
 */
#define WASM_AT_RANDOM_SIZE 16

/*
 * The process_args member is the userspace ABI. Everything before it is
 * kernel-private exec state, and process_size is the exact byte range copied
 * to userspace.
 */
struct wasm_process_args {
	int len, envc, argc;
	char **argv, **envp;
	char data[];
};

struct wasm_exec_args {
	size_t process_size;
	size_t arg_start;
	size_t arg_end;
	size_t env_start;
	size_t env_end;
	size_t auxv;
	size_t random;
	size_t execfn;
	int execfd;
	unsigned int secureexec : 1;
	unsigned int preserve_argv0 : 1;
	unsigned int have_execfd : 1;
	struct wasm_process_args process;
};

static int load_wasm_binary(struct linux_binprm *bprm);

static u32 user_memory_limit_pages(void)
{
	unsigned long limit = rlimit(RLIMIT_AS);

	/* WebAssembly memory limits are an intentional exec-time snapshot. */
	return limit == RLIM_INFINITY ? WASM32_MAX_MEMORY_PAGES :
				       limit / SZ_64K;
}

static struct linux_binfmt wasm_format = {
	.module = THIS_MODULE,
	.load_binary = load_wasm_binary,
};

static size_t process_offset(struct wasm_exec_args *exec, const void *ptr)
{
	return (const char *)ptr - (const char *)&exec->process;
}

static int consume_string(char **cursor, const char *end)
{
	size_t available = end - *cursor;
	size_t limit = min_t(size_t, available, MAX_ARG_STRLEN);
	size_t len = strnlen(*cursor, limit);

	if (len == limit)
		return -EINVAL;
	*cursor += len + 1;
	return 0;
}

static int copy_args(struct linux_binprm *bprm)
{
	const size_t argument_bytes = MAX_ARG_PAGES * PAGE_SIZE;
	struct wasm_arg_strings *saved;
	size_t strings_size;
	size_t pointer_count;
	size_t pointer_size;
	size_t auxv_size = sizeof(bprm->mm->saved_auxv);
	size_t data_size;
	size_t process_size;
	struct wasm_exec_args *exec;
	struct wasm_process_args *args;
	char *strings, *cursor, *end;
	int stop = bprm->p >> PAGE_SHIFT;
	int ret;

	if (bprm->p > argument_bytes)
		return -E2BIG;
	strings_size = argument_bytes - bprm->p;

	pointer_count = size_add((size_t)bprm->argc, (size_t)bprm->envc);
	pointer_count = size_add(pointer_count, 2);
	pointer_size = array_size(pointer_count, sizeof(char *));
	data_size = size_add(pointer_size, auxv_size);
	data_size = size_add(data_size, WASM_AT_RANDOM_SIZE);
	data_size = size_add(data_size, strings_size);
	process_size = size_add(sizeof(struct wasm_process_args), data_size);
	if (process_size == SIZE_MAX || process_size > WASM_ARG_LIMIT)
		return -E2BIG;
	if (bprm->exec < bprm->p ||
	    bprm->exec - bprm->p >= strings_size)
		return -E2BIG;

	exec = kzalloc(struct_size(exec, process.data, data_size), GFP_KERNEL);
	if (!exec)
		return -ENOMEM;
	args = &exec->process;

	exec->process_size = process_size;
	exec->auxv = process_offset(exec, args->data + pointer_size);
	exec->random = exec->auxv + auxv_size;
	exec->execfn = exec->random + WASM_AT_RANDOM_SIZE +
		       bprm->exec - bprm->p;
	exec->preserve_argv0 =
		bprm->interp_flags & BINPRM_FLAGS_PRESERVE_ARGV0;
	exec->have_execfd = bprm->have_execfd;

	args->argc = bprm->argc;
	args->envc = bprm->envc;
	args->len = data_size;
	args->argv = (char **)args->data;
	args->envp = args->argv + args->argc + 1;

	strings = (char *)&exec->process + exec->random +
		  WASM_AT_RANDOM_SIZE;
	cursor = strings + strings_size;
	for (int index = MAX_ARG_PAGES - 1; index >= stop; index--) {
		unsigned int offset = index == stop ?
					      bprm->p & ~PAGE_MASK :
					      0;
		size_t size = PAGE_SIZE - offset;
		char *src = kmap_local_page(bprm->page[index]) + offset;

		cursor -= size;
		memcpy(cursor, src, size);
		kunmap_local(src);
	}
	if (WARN_ON_ONCE(cursor != strings)) {
		ret = -EINVAL;
		goto err;
	}

	get_random_bytes((char *)&exec->process + exec->random,
			 WASM_AT_RANDOM_SIZE);

	end = strings + strings_size;
	exec->arg_start = process_offset(exec, cursor);
	for (int i = 0; i < args->argc; i++) {
		args->argv[i] = cursor;
		ret = consume_string(&cursor, end);
		if (ret)
			goto err;
	}
	args->argv[args->argc] = NULL;
	exec->arg_end = process_offset(exec, cursor);

	exec->env_start = process_offset(exec, cursor);
	for (int i = 0; i < args->envc; i++) {
		args->envp[i] = cursor;
		ret = consume_string(&cursor, end);
		if (ret)
			goto err;
	}
	args->envp[args->envc] = NULL;
	exec->env_end = process_offset(exec, cursor);

	if (exec->execfn >= exec->process_size) {
		ret = -EINVAL;
		goto err;
	}

	/* Save just the strings while exec can still fail with ENOMEM. */
	saved = kmalloc(struct_size(saved, data, exec->env_end - exec->arg_start),
			GFP_KERNEL);
	if (!saved) {
		ret = -ENOMEM;
		goto err;
	}
	refcount_set(&saved->refs, 1);
	saved->args = exec->arg_end - exec->arg_start;
	saved->env = exec->env_end - exec->env_start;
	memcpy(saved->data, strings, saved->args + saved->env);
	bprm->mm->context.strings = saved;
	bprm->mm->context.exec_args = exec;
	return 0;

err:
	kfree(exec);
	return ret;
}

static void create_wasm_auxv(unsigned long *auxv,
			     struct wasm_exec_args *exec,
			     unsigned long user_base)
{
	const struct cred *cred = current_cred();
	unsigned long flags = 0;

	memset(auxv, 0, sizeof(current->mm->saved_auxv));

#define NEW_AUX_ENT(id, val) \
	do { \
		*auxv++ = (id); \
		*auxv++ = (val); \
	} while (0)
	NEW_AUX_ENT(AT_HWCAP, 0);
	NEW_AUX_ENT(AT_PAGESZ, PAGE_SIZE);
	NEW_AUX_ENT(AT_CLKTCK, CLOCKS_PER_SEC);
	if (exec->preserve_argv0)
		flags |= AT_FLAGS_PRESERVE_ARGV0;
	NEW_AUX_ENT(AT_FLAGS, flags);
	NEW_AUX_ENT(AT_UID, from_kuid_munged(cred->user_ns, cred->uid));
	NEW_AUX_ENT(AT_EUID, from_kuid_munged(cred->user_ns, cred->euid));
	NEW_AUX_ENT(AT_GID, from_kgid_munged(cred->user_ns, cred->gid));
	NEW_AUX_ENT(AT_EGID, from_kgid_munged(cred->user_ns, cred->egid));
	NEW_AUX_ENT(AT_SECURE, exec->secureexec);
	NEW_AUX_ENT(AT_RANDOM, user_base + exec->random);
	NEW_AUX_ENT(AT_EXECFN, user_base + exec->execfn);
	if (exec->have_execfd)
		NEW_AUX_ENT(AT_EXECFD, exec->execfd);
	NEW_AUX_ENT(AT_NULL, 0);
#undef NEW_AUX_ENT
}

static void relocate_args(struct wasm_exec_args *exec,
			  struct wasm_process_args *args,
			  unsigned long user_base)
{
	struct wasm_process_args *template = &exec->process;
	char **argv = (void *)args + process_offset(exec, template->argv);
	char **envp = (void *)args + process_offset(exec, template->envp);

	for (int i = 0; i < template->argc; i++)
		argv[i] = (char *)(user_base +
				   process_offset(exec, template->argv[i]));
	for (int i = 0; i < template->envc; i++)
		envp[i] = (char *)(user_base +
				   process_offset(exec, template->envp[i]));
	args->argv = (char **)(user_base +
			       process_offset(exec, template->argv));
	args->envp = (char **)(user_base +
			       process_offset(exec, template->envp));
}

/*
 * A foreign worker can spend arbitrarily long in userspace. Give procfs
 * the original strings even then. Only readers in the same mm can see
 * later changes (including setproctitle or scrubbing an argument).
 */
ssize_t wasm_read_args(struct mm_struct *mm, bool env, char __user *buf,
		       size_t count, loff_t *pos)
{
	const struct wasm_arg_strings *s = mm->context.strings;

	if (!s)
		return 0;
	return simple_read_from_buffer(buf, count, pos, s->data + (env ? s->args : 0),
				       env ? s->env : s->args);
}

SYSCALL_DEFINE2(wasm_get_args, void __user *, buf, size_t, len)
{
	struct mm_struct *mm = current->mm;
	struct wasm_exec_args *exec;
	struct wasm_process_args *args;
	unsigned long *auxv;
	unsigned long user_base = (unsigned long)buf;
	int ret;

	exec = xchg(&mm->context.exec_args, NULL);
	if (!exec)
		return -EINVAL;
	if (len < exec->process_size) {
		ret = -E2BIG;
		goto restore;
	}
	if (!access_ok(buf, exec->process_size)) {
		ret = -EFAULT;
		goto restore;
	}

	args = kmemdup(&exec->process, exec->process_size, GFP_KERNEL);
	if (!args) {
		ret = -ENOMEM;
		goto restore;
	}
	auxv = (void *)args + exec->auxv;
	create_wasm_auxv(auxv, exec, user_base);
	relocate_args(exec, args, user_base);
	if (copy_to_user(buf, args, exec->process_size)) {
		ret = -EFAULT;
		goto free_args;
	}

	spin_lock(&mm->arg_lock);
	memcpy(mm->saved_auxv, auxv, sizeof(mm->saved_auxv));
	mm->arg_start = user_base + exec->arg_start;
	mm->arg_end = user_base + exec->arg_end;
	mm->env_start = user_base + exec->env_start;
	mm->env_end = user_base + exec->env_end;
	spin_unlock(&mm->arg_lock);

	kfree(args);
	kfree(exec);
	return 0;

free_args:
	kfree(args);
restore:
	WRITE_ONCE(mm->context.exec_args, exec);
	return ret;
}

/*
 * Spawn the worker that will run the program, while exec can still fail: the
 * successor allocates the program's memory, so -ENOMEM reaches the caller. See
 * wasm_exec_entry().
 */
static int spawn_exec_successor(struct linux_binprm *bprm, const u32 *handles,
				u32 nr_handles, u32 minimum_pages,
				u32 maximum_pages)
{
	struct wasm_worker_wait wait = {
		.handles = handles,
		.nr_handles = nr_handles,
		.minimum_pages = minimum_pages,
		.maximum_pages = maximum_pages,
	};
	char name[TASK_COMM_LEN + 16];
	int name_len;

	name_len = scnprintf(name, sizeof(name), "%.*s (%d)", TASK_COMM_LEN - 1,
			     kbasename(bprm->filename), task_pid_nr(current));

	return wasm_spawn_worker_wait(wasm_exec_entry, current, name, name_len,
				      WASM_USER_MEMORY_EXEC, &wait);
}

/*
 * A CLONE_VM child, such as a vfork, runs on its parent's user memory, so its
 * worker has no memory of its own to release by ending. Run the new image in
 * the same worker instead of paying for a successor. Once the child has
 * exec'd, the worker owns its memory and later execs hand off as usual. If
 * the parent has already gone, the child is the last user, and handing off
 * releases the memory.
 */
static bool exec_in_place(void)
{
	return current_thread_info()->borrowed_user_memory &&
	       atomic_read(&current->mm->mm_users) > 1;
}

/*
 * A dynamic program names a loader, which runs in its place and gets it as an
 * open file, AT_EXECFD. The loader maps it, with tmap(), and all it needs.
 */
static int load_interpreter(struct linux_binprm *bprm, const char *path)
{
	struct wasm_chunk_info info;
	struct wasm_chunk *image;
	struct file *interpreter;
	int ret;

	/* A loader has no loader, and there is one AT_EXECFD. */
	if (bprm->executable || bprm->have_execfd)
		return -ENOEXEC;
	image = wasm_chunk_find(bprm->file);
	bprm->mm->context.image = image;
	ret = image ? 0 : wasm_read_info(bprm->file, &info);
	if (ret)
		return ret;
	if (image)
		info = *wasm_chunk_info(image);
	if (!info.memory)
		return -ENOEXEC;
	bprm->mm->context.image_memory_max = info.memory_max;
	interpreter = open_exec(path);
	if (IS_ERR(interpreter))
		return PTR_ERR(interpreter);
	bprm->interpreter = interpreter;
	bprm->have_execfd = 1;
	/* Its set-user-ID bits count, and not the loader's. */
	bprm->execfd_creds = 1;
	bprm->mm->context.dynamic = true;
	return 0;
}

static int load_wasm_binary(struct linux_binprm *bprm)
{
	char interpreter[BINPRM_BUF_SIZE];
	struct thread_info *ti = current_thread_info();
	const struct wasm_chunk_info *info;
	u32 handles[WASM_IMAGE_CHUNKS], nr = 1;
	struct wasm_chunk *chunk;
	bool in_place = false;
	u32 maximum;
	int ret;

	if (memcmp(bprm->buf, WASM_HEADER, WASM_HEADER_SIZE))
		return -ENOEXEC;

	if (wasm_read_interp(bprm->buf, sizeof(bprm->buf), interpreter,
			     sizeof(interpreter)))
		return load_interpreter(bprm, interpreter);

	chunk = wasm_chunk_open(bprm->file);
	if (IS_ERR(chunk)) {
		ret = PTR_ERR(chunk);
		goto err;
	}
	/* The new mm's, which outlives this exec only if it succeeds. */
	bprm->mm->context.program = chunk;
	if (!wasm_chunk_is_program(chunk)) {
		ret = -ENOEXEC;
		goto err;
	}
	info = wasm_chunk_info(chunk);
	maximum = min(info->memory_max, user_memory_limit_pages());
	/* A loader takes as much as any program may ask for. */
	if (bprm->mm->context.image_memory_max)
		maximum = min(maximum, bprm->mm->context.image_memory_max);
	if (maximum < info->memory_min) {
		ret = -ENOMEM;
		goto err;
	}

	/* Fail on bad arguments before allocating the program's memory. */
	ret = copy_args(bprm);
	if (ret)
		goto err;

	/* The page can give a successor a cached module that this worker lacks. */
	handles[0] = wasm_chunk_handle(chunk);
	/* So the loader need not compile what it maps again. */
	if (bprm->mm->context.image)
		nr += wasm_chunk_needs(bprm->mm->context.image, handles + 1,
				       WASM_IMAGE_CHUNKS - 1);
	in_place = exec_in_place() && wasm_user_module_held(handles[0]);
	if (in_place)
		ret = wasm_user_space_new(handles, nr, info->memory_min,
					  maximum);
	else
		ret = spawn_exec_successor(bprm, handles, nr, info->memory_min,
					   maximum);
	if (ret)
		goto err;

	ret = begin_new_exec(bprm);
	if (ret)
		goto err;
	// point of no return starts here

	/*
	 * This worker keeps the old image until it leaves or enters the new
	 * one's space; until then, nothing can service remote access to the new
	 * mm.
	 */
	WRITE_ONCE(ti->context_mm, NULL);
	/* Either way, the task now owns the memory of its image. */
	ti->borrowed_user_memory = false;

	set_personality(PER_LINUX_32BIT);
	setup_new_exec(bprm);

	/*
	 * begin_new_exec() settled the new credentials, and with them whether
	 * this exec is secure, and opened AT_EXECFD's file: copy_args() ran too
	 * early to know.
	 */
	current->mm->context.exec_args->secureexec = bprm->secureexec;
	current->mm->context.exec_args->execfd = bprm->execfd;

	set_binfmt(&wasm_format);

	/* The process runs the program, and not its loader. */
	if (current->mm->context.dynamic) {
		struct file *program = fget_raw(bprm->execfd);

		/* It stays the loader if someone writes to the program. */
		if (program) {
			replace_mm_exe_file(current->mm, program);
			fput(program);
		}
	}

	finalize_exec(bprm);

	ti->entry = WASM_ENTRY_SLOT;
	ti->entry_arg = 0;
	ti->table_fresh = true;
	ti->table_seq = 0;
	if (in_place) {
		wasm_user_space_enter();
		WRITE_ONCE(ti->context_mm, current->mm);
		/* Serve remote access queued while there was no context. */
		wasm_service_remote_request(current);
		if (wasm_table_sync())
			force_fatal_sig(SIGSEGV);
		/* Enter the new image on the way back to userspace. */
		ti->exec_restart = true;
	} else {
		/* Hand the task to the successor on the way back to userspace. */
		ti->exec_handoff = true;
	}

	return 0;
err:
	/* This also frees the in-place memory or ends the successor. */
	wasm_user_space_drop();
	/*
	 * Dropping the memory of a failed image need not release it, as
	 * ending a worker does, so fail in place at most once per worker.
	 */
	if (in_place)
		ti->borrowed_user_memory = false;
	return ret;
}

static int __init init_wasm_binfmt(void)
{
	register_binfmt(&wasm_format);
	return 0;
}
core_initcall(init_wasm_binfmt);
