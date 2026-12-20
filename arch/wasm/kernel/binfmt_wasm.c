#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <asm/remote_vm.h>
#include <asm/spawn.h>
#include <linux/auxvec.h>
#include <linux/binfmts.h>
#include <linux/capability.h>
#include <linux/cred.h>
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

/* For mounts' unique ids, which nothing outside fs/ exports yet. */
#include "../../../fs/mount.h"

/* Four pages amortize host calls without requiring a large kernel allocation. */
#define WASM_EXEC_MAX_CHUNK_SIZE SZ_256K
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

static int file_get_size(struct file *f, loff_t *size)
{
	struct kstat stat;
	int ret = vfs_getattr(&f->f_path, &stat, STATX_SIZE,
			      AT_STATX_SYNC_AS_STAT);
	if (ret)
		return ret;
	*size = stat.size;
	return 0;
}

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
	exec->secureexec = bprm->secureexec;
	exec->preserve_argv0 =
		bprm->interp_flags & BINPRM_FLAGS_PRESERVE_ARGV0;
	exec->have_execfd = bprm->have_execfd;
	exec->execfd = bprm->execfd;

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
 * Spawn the worker that will run the compiled image, while exec can still
 * fail: the successor allocates the image's memory, so -ENOMEM reaches the
 * caller. See wasm_exec_entry().
 */
static int spawn_exec_successor(struct linux_binprm *bprm)
{
	char name[TASK_COMM_LEN + 16];
	int name_len;

	name_len = scnprintf(name, sizeof(name), "%.*s (%d)", TASK_COMM_LEN - 1,
			     kbasename(bprm->filename), task_pid_nr(current));

	return wasm_spawn_worker_wait(wasm_exec_entry, current, name, name_len,
				      WASM_USER_MEMORY_EXEC);
}

/*
 * Whether begin_new_exec() could give the task other credentials than it
 * has: set-id and file-capability executables, and the transitions
 * cap_bprm_creds_from_file() makes for set-id callers, for root, and for
 * other holders of permitted capabilities. It runs only later, inside
 * begin_new_exec(), after the choice of worker, so this predicts it, erring
 * towards a change. load_wasm_binary() kills a task whose exec in place
 * changed credentials anyway, as an LSM transition could.
 */
static bool exec_may_change_creds(struct linux_binprm *bprm)
{
	const struct cred *cred = current_cred();
	struct file *file = bprm->file;
	umode_t mode = READ_ONCE(file_inode(file)->i_mode);
	struct cpu_vfs_cap_data caps;

	if ((mode & S_ISUID) ||
	    (mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP))
		return true;
	if (!uid_eq(cred->uid, cred->euid) || !uid_eq(cred->uid, cred->suid) ||
	    !uid_eq(cred->uid, cred->fsuid) || !gid_eq(cred->gid, cred->egid) ||
	    !gid_eq(cred->gid, cred->sgid) || !gid_eq(cred->gid, cred->fsgid))
		return true;
	if (uid_eq(cred->uid, GLOBAL_ROOT_UID)) {
		if (!cap_isidentical(cred->cap_permitted, cred->cap_bset) ||
		    !cap_isidentical(cred->cap_effective, cred->cap_bset))
			return true;
	} else if (!cap_isclear(cred->cap_permitted)) {
		return true;
	}
	/* Last, as it may read an xattr. */
	return !get_vfs_caps_from_disk(file_mnt_idmap(file),
				       file->f_path.dentry, &caps);
}

/* Whether two credentials grant the same identities and capabilities. */
static bool exec_creds_equal(const struct cred *a, const struct cred *b)
{
	return uid_eq(a->uid, b->uid) && uid_eq(a->euid, b->euid) &&
	       uid_eq(a->suid, b->suid) && uid_eq(a->fsuid, b->fsuid) &&
	       gid_eq(a->gid, b->gid) && gid_eq(a->egid, b->egid) &&
	       gid_eq(a->sgid, b->sgid) && gid_eq(a->fsgid, b->fsgid) &&
	       a->securebits == b->securebits &&
	       cap_isidentical(a->cap_permitted, b->cap_permitted) &&
	       cap_isidentical(a->cap_effective, b->cap_effective) &&
	       cap_isidentical(a->cap_inheritable, b->cap_inheritable) &&
	       cap_isidentical(a->cap_ambient, b->cap_ambient) &&
	       cap_isidentical(a->cap_bset, b->cap_bset) &&
	       a->group_info == b->group_info && a->user_ns == b->user_ns;
}

/*
 * An exec whose credentials differ, either way, from those under which this
 * worker took on its memory gets a fresh worker. That covers set-id and
 * file-capability executables, and a task that changed its credentials
 * since, as login and sudo's child do with setuid() before they exec. The
 * worker's heap keeps referencing the memory that ran under the old
 * credentials until it collects garbage, so only a successor keeps that
 * memory out of the realm that runs the new image. Any commit_creds() since,
 * even one that changed nothing, fails the pointer comparison: that is
 * deliberately conservative.
 */
static bool exec_keeps_creds(struct linux_binprm *bprm)
{
	const struct cred *image_cred = current_thread_info()->image_cred;

	return image_cred && current_cred() == image_cred &&
	       !exec_may_change_creds(bprm);
}

/*
 * A CLONE_VM child, such as a vfork, runs on its parent's user memory, so its
 * worker has no memory of its own to release by ending. Run the new image in
 * the same worker instead of paying for a successor, unless the exec changes
 * credentials (see exec_keeps_creds()). Once the child has exec'd, the
 * worker owns its memory and later execs hand off as usual. If the parent
 * has already gone, the child is the last user, and handing off releases
 * the memory.
 *
 * A COPY clone's first exec, as when a shell forks to run a command, also
 * runs in place, if no other task uses the snapshot: the host zeroes the
 * snapshot's memory past the point of no return and instantiates the new
 * image in it, or asks for a successor if the image cannot use that memory.
 * That memory must be reused, not dropped for a new one. Only a garbage
 * collection of the worker's own heap frees a dropped memory, and the worker
 * then sits in Atomics.wait inside this kernel for the process's whole life:
 * - V8 (Node, Chromium) never collects it there. Its memory reducer's timer
 *   is a task on the isolate's own runner, which a blocked isolate never
 *   runs, and nothing allocates to cross a limit. Each resident process held
 *   one more reservation (8 GiB of address space in Node, about 10 GiB of
 *   Chromium's 1 TiB sandbox) and about 17 MB more RSS, for as long as it
 *   lived; Chromium then ran out of memories at 80 resident processes rather
 *   than passing 120. Returning to the event loop for up to 50 ms did not
 *   help.
 * - SpiderMonkey (Firefox) collects it within about 5 s, through worker GC
 *   timers that interrupt Atomics.wait, holding two reservations per process
 *   until then.
 * - Only Node's gc() frees it at once. An engine's external-memory trigger
 *   (allocating and dropping a large ArrayBuffer) works in some engines but
 *   leaves its own buffer as garbage.
 * - No engine can detach or transfer a shared memory's buffer, and
 *   memory.discard (memory-control, phase 1) would release pages, not the
 *   reservation.
 * Reusing the memory frees nothing and allocates nothing, so it does not
 * depend on any engine's collector.
 */
static bool exec_in_place(bool keeps_creds)
{
	struct thread_info *ti = current_thread_info();
	int users = atomic_read(&current->mm->mm_users);

	if (!keeps_creds)
		return false;
	return (ti->borrowed_user_memory && users > 1) ||
	       (ti->copied_user_memory && users == 1);
}

/* Past exec's last use of the memory and credentials this worker took on. */
static void exec_drop_image_cred(void)
{
	struct thread_info *ti = current_thread_info();

	ti->borrowed_user_memory = false;
	ti->copied_user_memory = false;
	if (ti->image_cred) {
		put_cred(ti->image_cred);
		ti->image_cred = NULL;
	}
}

/*
 * The identity of an executable's contents, the key of the host's compiled
 * image cache: within one boot, two execs get the same key only if they
 * read the same bytes, assuming the filesystem reports changes the way stat
 * does. The host drops its cache when the machine reboots, which restarts
 * the counters below.
 *
 * - mnt_id: the unique id of the oldest live mount of the file's
 *   superblock, never reused within a boot. A mount belongs to one
 *   superblock, and while it lives it pins that superblock, and an overlay
 *   mount its layers, so the device and inode numbers that follow cannot
 *   name another filesystem's file. (st_dev alone can: anonymous and block
 *   device numbers are reused once unmounted, and so can a superblock's
 *   address.) Every mount namespace and bind mount adds newer mounts of the
 *   same superblock, so a file reached through any of them gets one key. If
 *   the oldest mount goes away, the key changes, which only costs a miss.
 * - What stat reports: device, inode number, size and times, and the change
 *   cookie (i_version) where the filesystem keeps one, queried so that the
 *   next change bumps it. For an overlay, these describe the upper or lower
 *   file that holds the data, so a copy-up changes the key.
 * - The generation of that file's inode, which tells apart inodes that
 *   reuse a number.
 */
struct wasm_exec_key {
	u64 mnt_id;
	u64 dev;
	u64 ino;
	u64 change_cookie;
	u64 size;
	s64 mtime_sec;
	s64 ctime_sec;
	u32 mtime_nsec;
	u32 ctime_nsec;
	u32 generation;
	u32 pad;
};

static u64 wasm_exec_oldest_mnt_id(struct super_block *sb)
{
	u64 id = U64_MAX;

	guard(mount_locked_reader)();
	for (struct mount *m = sb->s_mounts; m; m = m->mnt_next_for_sb)
		id = min(id, m->mnt_id_unique);
	return id;
}

/*
 * Returns the key's length, or 0 if the file cannot be keyed.
 *
 * The attributes come from the filesystem rather than from what the inode
 * last cached: FUSE and virtiofs keep attributes for a timeout, during which
 * a file the server changed would still describe its old contents. Forcing
 * the sync costs FUSE one GETATTR per exec and local filesystems nothing.
 * Exec has already checked permissions, so the getattr is not one the task
 * makes, and must not fail or log where the task could not stat the file.
 */
static u32 wasm_exec_key(struct file *file, struct wasm_exec_key *key)
{
	struct kstat stat;

	memset(key, 0, sizeof(*key));
	if (vfs_getattr_nosec(&file->f_path, &stat,
			      STATX_INO | STATX_SIZE | STATX_MTIME |
				      STATX_CTIME | STATX_CHANGE_COOKIE,
			      AT_STATX_FORCE_SYNC))
		return 0;
	if ((stat.result_mask & (STATX_INO | STATX_SIZE | STATX_MTIME |
				 STATX_CTIME)) !=
	    (STATX_INO | STATX_SIZE | STATX_MTIME | STATX_CTIME))
		return 0;

	key->mnt_id = wasm_exec_oldest_mnt_id(file->f_path.mnt->mnt_sb);
	key->dev = stat.dev;
	key->ino = stat.ino;
	if (stat.result_mask & STATX_CHANGE_COOKIE)
		key->change_cookie = stat.change_cookie;
	key->size = stat.size;
	key->mtime_sec = stat.mtime.tv_sec;
	key->mtime_nsec = stat.mtime.tv_nsec;
	key->ctime_sec = stat.ctime.tv_sec;
	key->ctime_nsec = stat.ctime.tv_nsec;
	key->generation = d_real_inode(file->f_path.dentry)->i_generation;
	return sizeof(*key);
}

/* How long an exec waits for another to compile the same image. */
#define WASM_EXEC_CACHE_BUSY_TIMEOUT (10 * HZ)

/*
 * Smaller images compile about as fast as the host looks them up and starts
 * the successor a hit needs, so they skip the cache: no stat, no host call,
 * and no waiting a tick on another exec's compile.
 */
#define WASM_EXEC_CACHE_MIN_SIZE SZ_256K

/*
 * Asks the host for the image compiled from this file. Returns a
 * WASM_EXEC_CACHE_ value or an error. After a miss, the caller must end with
 * compile_end() or compile_abort(), which the host needs to finish or release
 * any entry that it reserved for the key, and read *filesize bytes: the size
 * the key describes.
 */
static int wasm_exec_cache_lookup(struct linux_binprm *bprm, loff_t *filesize,
				  bool in_place)
{
	struct wasm_exec_key key;
	u32 key_len;
	unsigned long deadline = jiffies + WASM_EXEC_CACHE_BUSY_TIMEOUT;
	u32 flags = in_place ? WASM_EXEC_CACHE_IN_PLACE : 0;
	int ret;

	if (*filesize < WASM_EXEC_CACHE_MIN_SIZE)
		return WASM_EXEC_CACHE_MISS;

	/*
	 * The key's stat may find a size that FUSE had not yet seen within its
	 * attribute timeout. The inode now has it too, so read that many bytes.
	 */
	key_len = wasm_exec_key(bprm->file, &key);
	if (key_len)
		*filesize = key.size;
	if (*filesize > U32_MAX)
		return -EFBIG;
	if (*filesize < WASM_EXEC_CACHE_MIN_SIZE)
		return WASM_EXEC_CACHE_MISS;

	for (;;) {
		/* With no key, the host would only answer a miss. */
		if (!key_len)
			return WASM_EXEC_CACHE_MISS;
		ret = wasm_user_compile_cached(&key, key_len,
					       user_memory_limit_pages(), flags);
		if (ret != WASM_EXEC_CACHE_BUSY)
			return ret;
		if (fatal_signal_pending(current))
			return -EINTR;
		/* Compile it ourselves, uncached, rather than wait on and on. */
		if (time_after(jiffies, deadline))
			key_len = 0;
		else
			schedule_timeout_killable(1);
	}
}

static int load_wasm_binary(struct linux_binprm *bprm)
{
	loff_t offset = 0;
	u8 *chunk = NULL;
	int ret;
	loff_t filesize;
	bool compiling = false;
	bool cached = false;
	bool in_place = false;
	bool keeps_creds;
	const struct cred *old_cred = NULL;
	u32 chunk_size;

	if (strncmp(bprm->buf, "\0asm\1\0\0\0", 8))
		return -ENOEXEC;

	ret = file_get_size(bprm->file, &filesize);
	if (ret < 0)
		return ret;

	/*
	 * Exec denies writes to the file until it is done, so the bytes read
	 * below are the ones the key describes.
	 */
	keeps_creds = exec_keeps_creds(bprm);
	ret = wasm_exec_cache_lookup(bprm, &filesize, exec_in_place(keeps_creds));
	if (ret < 0)
		return ret;
	/* From here on, the host holds an image or a reservation to release. */
	compiling = true;
	if (ret == WASM_EXEC_CACHE_HIT) {
		cached = true;
		goto compiled;
	}

	chunk_size = min_t(loff_t, filesize, WASM_EXEC_MAX_CHUNK_SIZE);
	chunk = kmalloc(chunk_size, GFP_KERNEL);
	if (!chunk) {
		ret = -ENOMEM;
		goto err;
	}

	ret = wasm_user_compile_begin((u32)filesize);
	if (ret)
		goto err;

	while (offset < filesize) {
		u32 size = min_t(loff_t, filesize - offset, chunk_size);
		loff_t chunk_offset = offset;
		ssize_t read = kernel_read(bprm->file, chunk, size, &offset);

		if (read < 0) {
			ret = read;
			goto err;
		}
		if (!read) {
			ret = -EIO;
			goto err;
		}
		ret = wasm_user_compile_write(chunk, (u32)chunk_offset,
					      (u32)read);
		if (ret)
			goto err;
	}

	ret = wasm_user_compile_end(user_memory_limit_pages());
	if (ret)
		goto err;

	kfree(chunk);
	chunk = NULL;

compiled:
	/* Fail on bad arguments before allocating the image's memory. */
	ret = copy_args(bprm);
	if (ret)
		goto err;

	/* The host hands a cached image only to a successor. */
	in_place = !cached && exec_in_place(keeps_creds);
	if (in_place) {
		/*
		 * Instantiating runs the image's start function, while this
		 * worker still hosts the parent's memory and exec can fail.
		 */
		current_thread_info()->exec_preparing = true;
		ret = wasm_user_exec_prepare();
		current_thread_info()->exec_preparing = false;
		if (ret == WASM_EXEC_PREPARE_SUCCESSOR) {
			in_place = false;
			ret = spawn_exec_successor(bprm);
		}
	} else
		ret = spawn_exec_successor(bprm);
	if (ret)
		goto err;

	if (in_place)
		old_cred = get_current_cred();
	ret = begin_new_exec(bprm);
	if (ret)
		goto err;
	// point of no return starts here

	if (in_place) {
		/* exec_may_change_creds() missed a change: never run it here. */
		if (!exec_creds_equal(old_cred, current_cred())) {
			pr_warn_ratelimited("%s: credentials changed by an exec in place\n",
					    bprm->filename);
			force_fatal_sig(SIGKILL);
		}
		put_cred(old_cred);
		old_cred = NULL;
	}

	/*
	 * This worker keeps the old image until it leaves or instantiates the
	 * new one; until then, nothing can service remote access to the new mm.
	 */
	WRITE_ONCE(current_thread_info()->context_mm, NULL);
	/* Either way, the task now owns the memory of its image. */
	exec_drop_image_cred();

	set_personality(PER_LINUX_32BIT);
	setup_new_exec(bprm);

	set_binfmt(&wasm_format);

	finalize_exec(bprm);

	if (in_place) {
		/*
		 * Instantiating a reused COPY snapshot runs the image's start
		 * function only now, which gets no syscalls, as in
		 * exec_prepare(). If it fails, the task dies, as one that
		 * faulted in its new image would.
		 */
		current_thread_info()->exec_preparing = true;
		ret = wasm_user_exec_instantiate();
		current_thread_info()->exec_preparing = false;
		if (ret)
			force_fatal_sig(SIGSEGV);
		WRITE_ONCE(current_thread_info()->context_mm, current->mm);
		/* Serve remote access queued while there was no context. */
		wasm_service_remote_request(current);
		/* Enter the new image on the way back to userspace. */
		current_thread_info()->exec_restart = true;
	} else {
		/* Hand the task to the successor on the way back to userspace. */
		current_thread_info()->exec_handoff = true;
	}

	return 0;
err:
	/* This also frees the in-place memory or ends the successor. */
	if (compiling)
		wasm_user_compile_abort();
	/*
	 * Dropping the memory of a failed image need not release it, as
	 * ending a worker does, so fail in place at most once per worker.
	 */
	if (in_place)
		exec_drop_image_cred();
	if (old_cred)
		put_cred(old_cred);
	kfree(chunk);
	return ret;
}

static int __init init_wasm_binfmt(void)
{
	register_binfmt(&wasm_format);
	return 0;
}
core_initcall(init_wasm_binfmt);
