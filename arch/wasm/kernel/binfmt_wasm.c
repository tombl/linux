#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <asm/user_mode.h>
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

static size_t args_size(struct linux_binprm *bprm)
{
	size_t count = size_add(bprm->argc, bprm->envc);
	size_t vectors = array_size(size_add(count, 2), sizeof(char *));

	return size_add(sizeof(struct wasm_process_args) + sizeof(bprm->mm->saved_auxv),
			vectors);
}

/*
 * Lay out the blob for wasm_get_args, once setup_arg_pages() has placed the
 * strings on the new stack: argv[] and envp[] point at them there, like the
 * ELF stack's would.
 */
static int create_wasm_args(struct linux_binprm *bprm, size_t process_size)
{
	struct mm_struct *mm = current->mm;
	unsigned long p = bprm->p;
	unsigned long u_rand;
	u8 random[WASM_AT_RANDOM_SIZE];
	size_t data_size = process_size - sizeof(struct wasm_process_args);
	size_t auxv_size = sizeof(mm->saved_auxv);
	struct wasm_exec_args *exec;
	struct wasm_process_args *args;
	unsigned long *auxv;
	int ret;

	u_rand = (p - WASM_AT_RANDOM_SIZE) & ~15UL;
	get_random_bytes(random, sizeof(random));
	if (copy_to_user((void __user *)u_rand, random, sizeof(random)))
		return -EFAULT;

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
	auxv = (unsigned long *)(args->data + data_size - auxv_size);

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

/*
 * Optional initial data stored in the executable as page-aligned extents, so
 * exec maps it copy-on-write instead of the module copying it in. The packer
 * (distro scripts/pack-wasm-data.mjs) also marks LLD's init-once start
 * function done in that data. The table is a fixed-layout custom section that
 * must be the module's first section, so all of it is in bprm->buf.
 */
#define WASM_IMAGE_NAME "lowland.image"
#define WASM_IMAGE_MAX_EXTENTS 8

struct wasm_image_extent {
	__le32 vaddr, offset, size;
};

struct wasm_image_header {
	u8 magic[8];
	u8 id;
	u8 size[5];		/* padded LEB128 */
	u8 name_len;
	char name[sizeof(WASM_IMAGE_NAME) - 1];
	__le32 version;
	__le32 count;
	struct wasm_image_extent extents[WASM_IMAGE_MAX_EXTENTS];
} __packed;
static_assert(offsetof(struct wasm_image_header, extents) == 36);
static_assert(sizeof(struct wasm_image_header) <= BINPRM_BUF_SIZE);

struct wasm_image {
	u32 count, skip;
	struct {
		u32 vaddr, offset, size;
	} extents[WASM_IMAGE_MAX_EXTENTS];
};

/* Returns 0 with image->count == 0 for modules without a table. */
static int parse_wasm_image(struct linux_binprm *bprm, loff_t filesize,
			    struct wasm_image *image)
{
	const struct wasm_image_header *h = (const void *)bprm->buf;
	u64 end, prev = 0;
	u32 size = 0;

	image->skip = 0;
	image->count = 0;
	if (h->id != 0 || h->name_len != sizeof(h->name) ||
	    memcmp(h->name, WASM_IMAGE_NAME, sizeof(h->name)))
		return 0;

	for (int i = 0; i < 5; i++) {
		if ((i < 4) != !!(h->size[i] & 0x80) || (i == 4 && h->size[i] > 15))
			return -ENOEXEC;
		size |= (u32)(h->size[i] & 0x7f) << (7 * i);
	}
	end = offsetof(struct wasm_image_header, name_len) + (u64)size;
	image->count = le32_to_cpu(h->count);
	if (le32_to_cpu(h->version) != 1 || !image->count ||
	    image->count > WASM_IMAGE_MAX_EXTENTS || end > filesize)
		return -ENOEXEC;

	image->skip = end - 8;

	for (u32 i = 0; i < image->count; i++) {
		u32 vaddr = le32_to_cpu(h->extents[i].vaddr);
		u32 offset = le32_to_cpu(h->extents[i].offset);
		u32 len = le32_to_cpu(h->extents[i].size);

		if (!PAGE_ALIGNED(vaddr) || !PAGE_ALIGNED(offset) ||
		    !PAGE_ALIGNED(len) || !len || !offset || vaddr < prev ||
		    (u64)offset + len > end)
			return -ENOEXEC;
		prev = (u64)vaddr + len;
		image->extents[i].vaddr = vaddr;
		image->extents[i].offset = offset;
		image->extents[i].size = len;
	}
	return 0;
}

/* Extents are sorted, so the last one bounds them all. */
static bool wasm_image_fits(const struct wasm_image *image, u32 pages)
{
	if (!image->count)
		return true;
	return (u64)image->extents[image->count - 1].vaddr +
	       image->extents[image->count - 1].size <=
	       (u64)pages * WASM_PAGE_SIZE;
}

static int map_wasm_data(struct linux_binprm *bprm,
			 const struct wasm_image *image)
{
	for (u32 i = 0; i < image->count; i++) {
		unsigned long addr = vm_mmap(bprm->file, image->extents[i].vaddr,
					     image->extents[i].size,
					     PROT_READ | PROT_WRITE,
					     MAP_FIXED | MAP_PRIVATE,
					     image->extents[i].offset);
		if (IS_ERR_VALUE(addr))
			return addr;
	}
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
	struct wasm_image image;
	struct thread_info *ti = current_thread_info();
	size_t process_size;

	if (memcmp(bprm->buf, "\0asm\1\0\0\0", 8))
		return -ENOEXEC;

	process_size = args_size(bprm);
	if (process_size > WASM_ARG_LIMIT)
		return -E2BIG;
	ret = file_get_size(bprm->file, &filesize);
	if (ret < 0)
		return ret;
	if (filesize > U32_MAX)
		return -EFBIG;
	ret = parse_wasm_image(bprm, filesize, &image);
	if (ret)
		return ret;

	chunk_size = min_t(loff_t, filesize, WASM_EXEC_MAX_CHUNK_SIZE);
	chunk = kmalloc(chunk_size, GFP_KERNEL);
	if (!chunk)
		return -ENOMEM;

	ret = wasm_user_compile_begin((u32)filesize - image.skip);
	if (ret)
		goto err;
	compiling = true;
	if (image.skip) {
		/* File-backed pages never need to pass through the compiler or
		 * the module cache. Retain only the standard module header.
		 */
		ret = wasm_user_compile_write(bprm->buf, 0, 8);
		if (ret)
			goto err;
		offset = 8 + image.skip;
	}

	while (offset < filesize) {
		u32 size = min_t(loff_t, filesize - offset, chunk_size);
		loff_t chunk_offset = offset - image.skip;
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

	ret = wasm_user_compile_end();
	if (ret < 0)
		goto err;
	image_pages = ret;
	if (!image_pages || image_pages > STACK_TOP / WASM_PAGE_SIZE ||
	    image_pages > rlimit(RLIMIT_AS) / WASM_PAGE_SIZE) {
		ret = -ENOMEM;
		goto err;
	}
	if (!wasm_image_fits(&image, image_pages)) {
		ret = -ENOEXEC;
		goto err;
	}

	if (!ti->translations) {
		ti->translations = kmalloc(sizeof(*ti->translations), GFP_KERNEL_ACCOUNT);
		if (!ti->translations) {
			ret = -ENOMEM;
			goto err;
		}
	}
	/* No start function runs until the new mm is installed. */
	ret = wasm_user_prepare_mmu((unsigned long)bprm->mm->pgd);
	if (ret)
		goto err;

	kfree(chunk);
	chunk = NULL;

	ret = begin_new_exec(bprm);
	if (ret)
		goto err;
	// point of no return starts here

	set_personality(PER_LINUX_32BIT);
	setup_new_exec(bprm);

	ret = setup_arg_pages(bprm, STACK_TOP, EXSTACK_DISABLE_X);
	if (ret)
		goto err;
	ret = map_wasm_image(image_pages);
	if (ret)
		goto err;
	ret = map_wasm_data(bprm, &image);
	if (ret)
		goto err;
	ret = create_wasm_args(bprm, process_size);
	if (ret)
		goto err;
	current->mm->start_stack = bprm->p;

	set_binfmt(&wasm_format);

	finalize_exec(bprm);

	wasm_user_exec_instantiate();
	/* Enter the new image on the way back to userspace. */
	ti->translations_mm = NULL;
	ti->exec_restart = true;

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

/*
 * A Wasm instruction address is a typed table slot, not an offset into RAM.
 * Snapshot a complete module from one RX mapping and publish a named function.
 * Both an mmap'd file and code generated into an anonymous mapping follow the
 * same path. Source pages can be unmapped after publication. Slots live until
 * exec; existing Workers cannot synchronously acquire a new Module, so publish
 * before creating threads.
 */
SYSCALL_DEFINE3(wasm_publish, const void __user *, base, size_t, len,
		const char __user *, name)
{
	unsigned long addr = (unsigned long)base;
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	char symbol[256];
	unsigned int offset, chunk_size;
	int ret;
	u8 *chunk;

	if (!len || !access_ok(base, len))
		return -EINVAL;
	if (atomic_read(&mm->mm_users) != 1)
		return -EBUSY;
	ret = strncpy_from_user(symbol, name, sizeof(symbol));
	if (ret < 0)
		return ret;
	if (!ret || ret >= sizeof(symbol))
		return -EINVAL;

	mmap_read_lock(mm);
	vma = vma_lookup(mm, addr);
	if (!vma || addr + len > vma->vm_end ||
	    (vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC)) != (VM_READ | VM_EXEC)) {
		mmap_read_unlock(mm);
		return -EACCES;
	}
	mmap_read_unlock(mm);

	chunk_size = min_t(size_t, len, WASM_EXEC_MAX_CHUNK_SIZE);
	chunk = kmalloc(chunk_size, GFP_KERNEL);
	if (!chunk)
		return -ENOMEM;
	ret = wasm_user_compile_begin(len);
	if (ret)
		goto out;
	for (offset = 0; offset < len;) {
		unsigned int size = min(len - offset, chunk_size);

		ret = -EFAULT;
		if (copy_from_user(chunk, base + offset, size))
			goto abort;
		ret = wasm_user_compile_write(chunk, offset, size);
		if (ret)
			goto abort;
		offset += size;
	}
	ret = wasm_user_publish(symbol, strlen(symbol));
abort:
	wasm_user_compile_abort();
out:
	kfree(chunk);
	return ret;
}
