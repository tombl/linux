#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <asm/remote_vm.h>
#include <asm/wasm_imports.h>
#include <linux/auxvec.h>
#include <linux/binfmts.h>
#include <linux/cred.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/overflow.h>
#include <linux/personality.h>
#include <linux/ptrace.h>
#include <linux/random.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>

/* Four pages amortize host calls without requiring a large kernel allocation. */
#define WASM_EXEC_MAX_CHUNK_SIZE SZ_256K
#define WASM_ARG_LIMIT SZ_256K
#define WASM32_MAX_MEMORY_PAGES (1U << (32 - PAGE_SHIFT))
#define WASM_PAGE_SIZE SZ_64K

/*
 * binfmt_wasm hands userland its arguments through a flat blob rather than the
 * ELF stack, so nothing would otherwise supply an auxiliary vector. Unpatched
 * musl still walks for one immediately past envp[]'s NULL terminator, so we lay
 * a real auxv there (see create_wasm_args). As in ELF, the strings and the 16
 * AT_RANDOM bytes live on the stack that setup_arg_pages() built.
 */
#define WASM_AT_RANDOM_SIZE 16

/* The process member is the userspace ABI, copied out by wasm_get_args. */
struct wasm_process_args {
	int len, envc, argc;
	char **argv, **envp;
	char data[];
};

struct wasm_exec_args {
	size_t process_size;
	struct wasm_process_args process;
};

static int load_wasm_binary(struct linux_binprm *bprm);

static u32 user_memory_limit_pages(void)
{
	unsigned long limit = rlimit(RLIMIT_AS);

	/* WebAssembly memory limits are an intentional exec-time snapshot. */
	return limit == RLIM_INFINITY ? WASM32_MAX_MEMORY_PAGES :
				       limit / WASM_PAGE_SIZE;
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

struct wasm_reader {
	const u8 *pos, *end;
};

static int read_u8(struct wasm_reader *r, u8 *out)
{
	if (r->pos >= r->end)
		return -ENOEXEC;
	*out = *r->pos++;
	return 0;
}

static int read_u32(struct wasm_reader *r, u32 *out)
{
	u32 value = 0;

	for (int shift = 0; shift < 35; shift += 7) {
		u8 byte;

		if (read_u8(r, &byte))
			return -ENOEXEC;
		if (shift == 28 && byte > 0x0f)
			return -ENOEXEC;
		value |= (u32)(byte & 0x7f) << shift;
		if (!(byte & 0x80)) {
			*out = value;
			return 0;
		}
	}
	return -ENOEXEC;
}

static int read_name(struct wasm_reader *r, const u8 **name, u32 *len)
{
	if (read_u32(r, len) || *len > r->end - r->pos)
		return -ENOEXEC;
	*name = r->pos;
	r->pos += *len;
	return 0;
}

static int read_limits(struct wasm_reader *r, u8 *flags, u32 *min)
{
	u32 max;

	if (read_u8(r, flags) || (*flags & ~3) || read_u32(r, min))
		return -ENOEXEC;
	if ((*flags & 1) && read_u32(r, &max))
		return -ENOEXEC;
	return 0;
}

static bool name_is(const u8 *name, u32 len, const char *expected)
{
	return len == strlen(expected) && !memcmp(name, expected, len);
}

/*
 * Find the minimum size, in pages, of the env.memory import, which is the
 * module's initial image: data, globals and its shadow stack. The import
 * section precedes everything but types, so it is in the first chunk.
 */
static int wasm_image_pages(const u8 *module, size_t size, u32 *pages)
{
	struct wasm_reader r = { module + 8, module + size };

	while (r.pos < r.end) {
		struct wasm_reader section;
		u32 count, len;
		u8 id;

		if (read_u8(&r, &id) || read_u32(&r, &len) ||
		    len > r.end - r.pos)
			return -ENOEXEC;
		section = (struct wasm_reader){ r.pos, r.pos + len };
		r.pos += len;
		if (id == 0 || id == 1)
			continue;
		if (id != 2)
			break;

		if (read_u32(&section, &count))
			return -ENOEXEC;
		while (count--) {
			const u8 *module_name, *field;
			u32 module_len, field_len, index, min;
			u8 kind, byte, flags;

			if (read_name(&section, &module_name, &module_len) ||
			    read_name(&section, &field, &field_len) ||
			    read_u8(&section, &kind))
				return -ENOEXEC;
			switch (kind) {
			case 0: /* function */
				if (read_u32(&section, &index))
					return -ENOEXEC;
				break;
			case 1: /* table */
				if (read_u8(&section, &byte) ||
				    read_limits(&section, &flags, &min))
					return -ENOEXEC;
				break;
			case 2: /* memory */
				if (read_limits(&section, &flags, &min))
					return -ENOEXEC;
				if (name_is(module_name, module_len, "env") &&
				    name_is(field, field_len, "memory")) {
					*pages = min;
					return 0;
				}
				break;
			case 3: /* global */
				if (read_u8(&section, &byte) ||
				    read_u8(&section, &byte))
					return -ENOEXEC;
				break;
			case 4: /* tag */
				if (read_u8(&section, &byte) ||
				    read_u32(&section, &index))
					return -ENOEXEC;
				break;
			default:
				return -ENOEXEC;
			}
		}
		break;
	}
	return -ENOEXEC;
}

static void create_wasm_auxv(unsigned long *auxv, struct linux_binprm *bprm,
			     unsigned long u_rand)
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
	if (bprm->interp_flags & BINPRM_FLAGS_PRESERVE_ARGV0)
		flags |= AT_FLAGS_PRESERVE_ARGV0;
	NEW_AUX_ENT(AT_FLAGS, flags);
	NEW_AUX_ENT(AT_UID, from_kuid_munged(cred->user_ns, cred->uid));
	NEW_AUX_ENT(AT_EUID, from_kuid_munged(cred->user_ns, cred->euid));
	NEW_AUX_ENT(AT_GID, from_kgid_munged(cred->user_ns, cred->gid));
	NEW_AUX_ENT(AT_EGID, from_kgid_munged(cred->user_ns, cred->egid));
	NEW_AUX_ENT(AT_SECURE, bprm->secureexec);
	NEW_AUX_ENT(AT_RANDOM, u_rand);
	NEW_AUX_ENT(AT_EXECFN, bprm->exec);
	if (bprm->have_execfd)
		NEW_AUX_ENT(AT_EXECFD, bprm->execfd);
	NEW_AUX_ENT(AT_NULL, 0);
#undef NEW_AUX_ENT
}

static int walk_strings(char **vec, int count, unsigned long *p)
{
	for (int i = 0; i < count; i++) {
		size_t len = strnlen_user((void __user *)*p, MAX_ARG_STRLEN);

		if (!len || len > MAX_ARG_STRLEN)
			return -EINVAL;
		vec[i] = (char *)*p;
		*p += len;
	}
	vec[count] = NULL;
	return 0;
}

/*
 * Lay out the blob for wasm_get_args, once setup_arg_pages() has placed the
 * strings on the new stack: argv[] and envp[] point at them there, like the
 * ELF stack's would.
 */
static int create_wasm_args(struct linux_binprm *bprm)
{
	struct mm_struct *mm = current->mm;
	unsigned long p = bprm->p;
	unsigned long u_rand;
	u8 random[WASM_AT_RANDOM_SIZE];
	size_t pointer_size, data_size, process_size;
	size_t auxv_size = sizeof(mm->saved_auxv);
	struct wasm_exec_args *exec;
	struct wasm_process_args *args;
	unsigned long *auxv;
	int ret;

	u_rand = (p - WASM_AT_RANDOM_SIZE) & ~15UL;
	get_random_bytes(random, sizeof(random));
	if (copy_to_user((void __user *)u_rand, random, sizeof(random)))
		return -EFAULT;

	pointer_size = size_add((size_t)bprm->argc, (size_t)bprm->envc);
	pointer_size = array_size(size_add(pointer_size, 2), sizeof(char *));
	data_size = size_add(pointer_size, auxv_size);
	process_size = size_add(sizeof(struct wasm_process_args), data_size);
	if (process_size > WASM_ARG_LIMIT)
		return -E2BIG;

	exec = kzalloc(struct_size(exec, process.data, data_size), GFP_KERNEL);
	if (!exec)
		return -ENOMEM;
	args = &exec->process;
	exec->process_size = process_size;
	args->argc = bprm->argc;
	args->envc = bprm->envc;
	args->len = data_size;
	args->argv = (char **)args->data;
	args->envp = args->argv + args->argc + 1;
	auxv = (unsigned long *)(args->data + pointer_size);

	mm->arg_start = p;
	ret = walk_strings(args->argv, args->argc, &p);
	if (ret)
		goto err;
	mm->arg_end = mm->env_start = p;
	ret = walk_strings(args->envp, args->envc, &p);
	if (ret)
		goto err;
	mm->env_end = p;

	create_wasm_auxv(auxv, bprm, u_rand);
	memcpy(mm->saved_auxv, auxv, auxv_size);

	kfree(xchg(&mm->context.exec_args, exec));
	return 0;
err:
	kfree(exec);
	return ret;
}

SYSCALL_DEFINE2(wasm_get_args, void __user *, buf, size_t, len)
{
	struct mm_struct *mm = current->mm;
	struct wasm_exec_args *exec;
	struct wasm_process_args *args;
	unsigned long user_base = (unsigned long)buf;
	int ret;

	exec = xchg(&mm->context.exec_args, NULL);
	if (!exec)
		return -EINVAL;
	if (len < exec->process_size) {
		ret = -E2BIG;
		goto restore;
	}

	args = kmemdup(&exec->process, exec->process_size, GFP_KERNEL);
	if (!args) {
		ret = -ENOMEM;
		goto restore;
	}
	args->argv = (char **)(user_base + offsetof(struct wasm_process_args,
						    data));
	args->envp = args->argv + args->argc + 1;
	if (copy_to_user(buf, args, exec->process_size)) {
		kfree(args);
		ret = -EFAULT;
		goto restore;
	}

	kfree(args);
	kfree(exec);
	return 0;

restore:
	WRITE_ONCE(mm->context.exec_args, exec);
	return ret;
}

/*
 * Map the module's initial memory at address 0, where its linker placed it.
 * The module fills in its data segments on first entry, in this mm.
 */
static int map_wasm_image(u32 pages)
{
	unsigned long size = (unsigned long)pages * WASM_PAGE_SIZE;
	unsigned long addr;
	struct mm_struct *mm = current->mm;

	if (!pages || pages > STACK_TOP / WASM_PAGE_SIZE)
		return -ENOMEM;

	/* Never replace the argument stack: fail if they would overlap. */
	addr = vm_mmap(NULL, 0, size, PROT_READ | PROT_WRITE,
		       MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, 0);
	if (IS_ERR_VALUE(addr))
		return addr;

	mm->start_code = mm->end_code = 0;
	mm->start_data = 0;
	mm->end_data = size;
	mm->start_brk = mm->brk = PAGE_ALIGN(size);
	return 0;
}

static int load_wasm_binary(struct linux_binprm *bprm)
{
	loff_t offset = 0;
	u8 *chunk = NULL;
	int ret;
	loff_t filesize;
	bool compiling = false;
	u32 chunk_size, image_pages = 0;

	if (strncmp(bprm->buf, "\0asm\1\0\0\0", 8))
		return -ENOEXEC;

	ret = file_get_size(bprm->file, &filesize);
	if (ret < 0)
		return ret;
	if (filesize > U32_MAX)
		return -EFBIG;

	chunk_size = min_t(loff_t, filesize, WASM_EXEC_MAX_CHUNK_SIZE);
	chunk = kmalloc(chunk_size, GFP_KERNEL);
	if (!chunk)
		return -ENOMEM;

	ret = wasm_user_compile_begin((u32)filesize);
	if (ret)
		goto err;
	compiling = true;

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
		if (!chunk_offset) {
			ret = wasm_image_pages(chunk, read, &image_pages);
			if (ret)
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

	ret = begin_new_exec(bprm);
	if (ret)
		goto err;
	// point of no return starts here

	/* Nothing services remote access until the new image is installed. */
	WRITE_ONCE(current_thread_info()->context_mm, NULL);

	set_personality(PER_LINUX_32BIT);
	setup_new_exec(bprm);

	ret = setup_arg_pages(bprm, STACK_TOP, EXSTACK_DISABLE_X);
	if (ret)
		goto err;
	ret = map_wasm_image(image_pages);
	if (ret)
		goto err;
	ret = create_wasm_args(bprm);
	if (ret)
		goto err;
	current->mm->start_stack = bprm->p;

	set_binfmt(&wasm_format);

	finalize_exec(bprm);

	/*
	 * Every exec replaces the image in this worker. The image's memory is
	 * the mm, so instantiating it allocates nothing, and its start function
	 * runs on first entry, in the new mm. A failure here is past the point
	 * of no return, like a failed mapping in ELF.
	 */
	current_thread_info()->exec_preparing = true;
	ret = wasm_user_exec_prepare();
	current_thread_info()->exec_preparing = false;
	if (ret)
		goto err;
	compiling = false;

	wasm_user_exec_instantiate();
	WRITE_ONCE(current_thread_info()->context_mm, current->mm);
	/* Serve remote access queued while there was no context. */
	wasm_service_remote_request(current);
	/* Enter the new image on the way back to userspace. */
	current_thread_info()->exec_restart = true;

	return 0;
err:
	if (compiling)
		wasm_user_compile_abort();
	kfree(chunk);
	return ret;
}

static int __init init_wasm_binfmt(void)
{
	register_binfmt(&wasm_format);
	return 0;
}
core_initcall(init_wasm_binfmt);
