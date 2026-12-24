// SPDX-License-Identifier: GPL-2.0-only
/*
 * Chunks: user code, each one whole wasm module. A program is a chunk.
 *
 * The kernel decides what a chunk may be and what it gets. The host compiles
 * it and makes instances of it when the kernel says so, without looking at what
 * it is.
 *
 * Each thread is an instance of its own, in a worker of its own, with its own
 * function table. All of them fill it with the same chunk, so a function
 * pointer means the same in every thread of a process, and in its forks.
 */

#include <asm/chunk.h>
#include <asm/wasm_imports.h>
#include <linux/cleanup.h>
#include <linux/fs.h>
#include <linux/refcount.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/stat.h>

/* Engines stop at 10,000,000. */
#define WASM_TABLE_SLOTS 10000000
#define WASM_CHUNK_MAX_SIZE SZ_1G

/* What the binary format calls types, and the ways to make them. */
enum wasm_type {
	TYPE_I32 = 0x7f,
	TYPE_I64 = 0x7e,
	TYPE_FUNCREF = 0x70,
	/* A reference to a type that follows. */
	TYPE_REF = 0x64,
	TYPE_REF_NULL = 0x63,
	TYPE_FUNCTION = 0x60,
	TYPE_STRUCT = 0x5f,
	TYPE_ARRAY = 0x5e,
	/* A subtype, after the types that it extends. */
	TYPE_SUB = 0x50,
	TYPE_SUB_FINAL = 0x4f,
	/* Types that refer to each other. */
	TYPE_GROUP = 0x4e,
};

/* Flags of a memory's or a table's limits. */
#define LIMITS_MAX BIT(0)
#define LIMITS_SHARED BIT(1)
#define LIMITS_64 BIT(2)

/* The kind of a data segment that only the chunk's code puts in memory. */
#define DATA_PASSIVE 1

struct wasm_chunk {
	refcount_t ref;
	struct wasm_chunk_info info;
};

/*
 * What a chunk may import. The kernel offers all of it to every chunk, and the
 * host passes it on.
 */
#define PTR (sizeof(long) == 8 ? TYPE_I64 : TYPE_I32)

long wasm_syscall(long nr, unsigned long arg0, unsigned long arg1,
		  unsigned long arg2, unsigned long arg3, unsigned long arg4,
		  unsigned long arg5);
unsigned long wasm_get_thread_area(void);
int wasm_copy_active_siginfo(siginfo_t __user *to);

static const struct {
	const char *module, *name;
	enum wasm_offer_kind kind;
	void *function;
	/* A function's number of pointer parameters, and its result. */
	u8 params, result;
} imports[] = {
	{ "env", "memory", WASM_OFFER_MEMORY },
	{ "env", "__indirect_function_table", WASM_OFFER_TABLE },
	{ "linux", "syscall", WASM_OFFER_FUNCTION, wasm_syscall, 7, PTR },
	{ "linux", "get_thread_area", WASM_OFFER_FUNCTION,
	  wasm_get_thread_area, 0, PTR },
	{ "linux", "copy_siginfo", WASM_OFFER_FUNCTION,
	  wasm_copy_active_siginfo, 1, TYPE_I32 },
};

/*
 * Reads the parts of a chunk that the kernel has to know: that instantiating
 * it does nothing but fill table slots, and that all it imports is on offer.
 * So a bad program fails its exec before the point of no return. Checking the
 * code itself is the engine's job.
 */
struct reader {
	struct file *file;
	u32 pos, end;
	/* A window of the chunk, at start. */
	u8 *window;
	u32 start, len;
	int err;
};

#define WINDOW_SIZE SZ_4K

enum wasm_section {
	SECTION_TYPE = 1,
	SECTION_IMPORT = 2,
	SECTION_TABLE = 4,
	SECTION_MEMORY = 5,
	SECTION_START = 8,
	SECTION_DATA = 11,
};

static u8 read_byte(struct reader *r)
{
	if (!r->err && r->pos >= r->end)
		r->err = -ENOEXEC;
	if (r->err)
		return 0;
	if (r->pos < r->start || r->pos - r->start >= r->len) {
		loff_t pos = r->pos;
		ssize_t n = kernel_read(r->file, r->window, WINDOW_SIZE, &pos);

		if (n <= 0) {
			r->err = n ?: -ENOEXEC;
			return 0;
		}
		r->start = r->pos;
		r->len = n;
	}
	return r->window[r->pos++ - r->start];
}

static u64 read_leb(struct reader *r)
{
	u64 value = 0;

	for (int shift = 0; shift < 64; shift += 7) {
		u8 byte = read_byte(r);

		value |= (u64)(byte & 0x7f) << shift;
		if (!(byte & 0x80))
			return value;
	}
	r->err = -ENOEXEC;
	return 0;
}

static void skip(struct reader *r, u64 size)
{
	if (!r->err && size > r->end - r->pos)
		r->err = -ENOEXEC;
	if (!r->err)
		r->pos += size;
}

/* Reads a name of at most size - 1 bytes; a longer one is none we know. */
static void read_name(struct reader *r, char *name, size_t size)
{
	u64 len = read_leb(r);

	name[0] = 0;
	if (len >= size) {
		skip(r, len);
		return;
	}
	for (u32 i = 0; i < len; i++)
		name[i] = read_byte(r);
	name[len] = 0;
}

static u8 read_type(struct reader *r)
{
	u8 type = read_byte(r);

	if (type == TYPE_REF || type == TYPE_REF_NULL)
		read_leb(r);
	return type;
}

/* Reads a list of types. Returns whether it is nr times the given one. */
static bool read_types(struct reader *r, u64 nr, u8 type)
{
	u64 count = read_leb(r);
	bool same = count == nr;

	while (count-- && !r->err)
		same &= read_type(r) == type;
	return same;
}

/* Skips the rest of an entry of the type section, which starts with form. */
static void skip_type(struct reader *r, u8 form)
{
	u64 fields = 1;

	if (form == TYPE_SUB || form == TYPE_SUB_FINAL) {
		for (u64 n = read_leb(r); n && !r->err; n--)
			read_leb(r);
		form = read_byte(r);
	}
	switch (form) {
	case TYPE_FUNCTION:
		read_types(r, 0, 0);
		read_types(r, 0, 0);
		break;
	case TYPE_STRUCT:
		fields = read_leb(r);
		fallthrough;
	case TYPE_ARRAY:
		while (fields-- && !r->err) {
			read_type(r);
			read_byte(r); /* whether it is mutable */
		}
		break;
	default:
		r->err = -ENOEXEC;
	}
}

/*
 * Whether a type of the type section takes params pointers and returns result.
 * Continues where it was, but needs the window for something else.
 */
static bool type_matches(struct reader *reader, u32 types, u32 end, u64 index,
			 u8 params, u8 result)
{
	struct reader r = *reader;
	bool same = false;

	reader->len = 0;
	r.len = 0;
	r.pos = types;
	r.end = end;
	for (u64 entries = read_leb(&r); entries && !r.err; entries--) {
		u8 form = read_byte(&r);
		u64 nr = 1;

		if (form == TYPE_FUNCTION && !index) {
			same = read_types(&r, params, PTR);
			same &= read_types(&r, result ? 1 : 0, result);
			break;
		}
		/* A group of types, which differ from the same types alone. */
		if (form == TYPE_GROUP) {
			nr = read_leb(&r);
			form = nr ? read_byte(&r) : 0;
		}
		if (index < nr)
			break;
		index -= nr;
		while (nr && !r.err) {
			skip_type(&r, form);
			if (--nr)
				form = read_byte(&r);
		}
	}
	reader->err = r.err;
	return same && !r.err;
}

/* Reads a memory's or a table's limits, and returns their flags. */
static u8 read_limits(struct reader *r, u32 *min, u32 *max)
{
	u8 flags = read_byte(r);
	u64 minimum = read_leb(r);
	u64 maximum = flags & LIMITS_MAX ? read_leb(r) : 0;

	if (minimum > U32_MAX || maximum > U32_MAX)
		r->err = -ENOEXEC;
	*min = minimum;
	*max = maximum;
	return flags;
}

static bool check_import(struct reader *r, u32 types, u32 types_end,
			 struct wasm_chunk_info *info)
{
	/* What wasm calls each kind of import. */
	enum { FUNCTION, TABLE, MEMORY };
	char module[8], name[32];
	u8 wide = sizeof(long) == 8 ? LIMITS_64 : 0;
	u32 max;
	u64 type;
	u8 kind;
	int i;

	read_name(r, module, sizeof(module));
	read_name(r, name, sizeof(name));
	kind = read_byte(r);
	for (i = 0; i < ARRAY_SIZE(imports); i++) {
		if (!strcmp(module, imports[i].module) &&
		    !strcmp(name, imports[i].name))
			break;
	}
	if (r->err || i == ARRAY_SIZE(imports))
		return false;

	switch (imports[i].kind) {
	case WASM_OFFER_MEMORY:
		/* Shared, with a maximum, and as wide as a pointer. */
		info->memory = true;
		return kind == MEMORY &&
		       read_limits(r, &info->memory_min, &info->memory_max) ==
			       (LIMITS_MAX | LIMITS_SHARED | wide);
	case WASM_OFFER_TABLE:
		info->table = true;
		return kind == TABLE && read_byte(r) == TYPE_FUNCREF &&
		       read_limits(r, &info->table_min, &max) == wide;
	case WASM_OFFER_FUNCTION:
		if (kind != FUNCTION)
			return false;
		break;
	}
	type = read_leb(r);
	return type_matches(r, types, types_end, type, imports[i].params,
			    imports[i].result);
}

static int check_chunk(struct file *file, u32 file_size,
		       struct wasm_chunk_info *info)
{
	u8 *window __free(kfree) = kmalloc(WINDOW_SIZE, GFP_KERNEL);
	struct reader r = { .file = file, .end = file_size, .window = window };
	u32 types = 0, types_end = 0;

	if (!window)
		return -ENOMEM;
	for (int i = 0; i < WASM_HEADER_SIZE; i++) {
		if (read_byte(&r) != WASM_HEADER[i])
			return r.err ?: -ENOEXEC;
	}
	while (r.pos < file_size) {
		u8 id = read_byte(&r);
		u64 size = read_leb(&r);
		u32 start = r.pos, end;

		skip(&r, size);
		if (r.err)
			return r.err;
		end = r.pos;
		r.pos = start;
		r.end = end;
		switch (id) {
		case SECTION_TYPE:
			types = start;
			types_end = end;
			break;
		case SECTION_IMPORT:
			for (u64 n = read_leb(&r); n; n--) {
				if (!check_import(&r, types, types_end, info))
					return r.err ?: -ENOEXEC;
			}
			break;
		case SECTION_TABLE:
		case SECTION_MEMORY:
			/* Each thread would get its own. */
			return -ENOEXEC;
		case SECTION_START:
			/* It would run in each thread, before the entry. */
			return -ENOEXEC;
		case SECTION_DATA:
			/* Passive only: filling memory is for its own code. */
			for (u64 n = read_leb(&r); n; n--) {
				if (read_byte(&r) != DATA_PASSIVE)
					return r.err ?: -ENOEXEC;
				skip(&r, read_leb(&r));
			}
			break;
		}
		if (r.err)
			return r.err;
		r.pos = end;
		r.end = file_size;
	}
	return 0;
}

/* The most bytes of a file to copy at once on their way to the host. */
#define COMPILE_BYTES SZ_256K

static int compile(struct file *file, u32 size)
{
	void *buffer __free(kfree) = kmalloc(min_t(u32, size, COMPILE_BYTES),
					     GFP_KERNEL);
	loff_t pos = 0;
	int ret = 0;

	if (!buffer)
		return -ENOMEM;
	while (!ret && pos < size) {
		u32 offset = pos;
		ssize_t n = kernel_read(file, buffer,
					min_t(u32, size - offset, COMPILE_BYTES),
					&pos);

		if (n <= 0)
			return n < 0 ? n : -EIO;
		ret = wasm_user_compile(buffer, offset, n, size);
	}
	return ret;
}

/*
 * Checks and compiles the chunk that a file holds. This worker then holds the
 * module, until it compiles another or drops its next space.
 */
struct wasm_chunk *wasm_chunk_open(struct file *file)
{
	struct wasm_chunk *chunk __free(kfree) = NULL;
	struct kstat stat;
	int ret;

	ret = vfs_getattr(&file->f_path, &stat, STATX_SIZE,
			  AT_STATX_SYNC_AS_STAT);
	if (ret)
		return ERR_PTR(ret);
	if (stat.size > WASM_CHUNK_MAX_SIZE)
		return ERR_PTR(-EFBIG);
	chunk = kzalloc_obj(*chunk, GFP_KERNEL);
	if (!chunk)
		return ERR_PTR(-ENOMEM);
	refcount_set(&chunk->ref, 1);
	ret = check_chunk(file, stat.size, &chunk->info) ?:
	      compile(file, stat.size);
	return ret ? ERR_PTR(ret) : no_free_ptr(chunk);
}

struct wasm_chunk *wasm_chunk_get(struct wasm_chunk *chunk)
{
	refcount_inc(&chunk->ref);
	return chunk;
}

void wasm_chunk_put(struct wasm_chunk *chunk)
{
	if (refcount_dec_and_test(&chunk->ref))
		kfree(chunk);
}

const struct wasm_chunk_info *wasm_chunk_info(const struct wasm_chunk *chunk)
{
	return &chunk->info;
}

bool wasm_chunk_is_program(const struct wasm_chunk *chunk)
{
	return chunk->info.memory && chunk->info.table &&
	       chunk->info.table_min > WASM_ENTRY_SLOT &&
	       chunk->info.table_min <= WASM_TABLE_SLOTS;
}

/*
 * Fills this worker's empty table with the program of current's mm. Exec and
 * clone make sure that the worker they start holds the module, so this fails
 * only for want of memory, or if the program puts functions past its table's
 * end.
 */
int wasm_load_program(void)
{
	struct wasm_chunk *chunk = current->mm->context.program;
	struct wasm_offer offers[ARRAY_SIZE(imports)];
	int ret;

	for (int i = 0; i < ARRAY_SIZE(imports); i++)
		offers[i] = (struct wasm_offer){
			.module = imports[i].module,
			.name = imports[i].name,
			.kind = imports[i].kind,
			.function = (uintptr_t)imports[i].function,
		};
	ret = wasm_user_instantiate(chunk->info.table_min, offers,
				    ARRAY_SIZE(offers));
	if (ret)
		pr_warn_ratelimited("%s (%d): cannot load the program: error %d\n",
				    current->comm, task_pid_nr(current), ret);
	return ret;
}
