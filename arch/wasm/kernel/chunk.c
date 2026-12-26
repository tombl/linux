// SPDX-License-Identifier: GPL-2.0-only
/*
 * Chunks: user code, each one whole wasm module. A program is a chunk, and so
 * is what tmap() maps.
 *
 * The kernel decides what a chunk may be and what it gets, and keeps track of
 * it. The host compiles it under a handle that the kernel gives it, and makes
 * instances of it where the kernel says, without looking at what it is.
 *
 * Each thread is an instance of its own, in a worker of its own, with its own
 * function table. All of them fill it with the same chunks, so a function
 * pointer means the same in every thread of a process, and in its forks.
 *
 * The cache keeps compiled programs under the identity of their file's contents,
 * so that running a program again skips reading, checking and compiling it.
 * The page holds the modules, as only it outlives every worker: whoever
 * compiles a chunk for the cache also hands it to the page, which says when it
 * has it. Every process that runs a chunk has a reference to it. The cache has
 * none: it keeps chunks without any for a while, and drops the oldest of those.
 */

#include <asm/chunk.h>
#include <asm/irq.h>
#include <asm/wasm_imports.h>
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/interrupt.h>
#include <linux/jhash.h>
#include <linux/moduleparam.h>
#include <linux/mount.h>
#include <linux/refcount.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/stat.h>
#include <linux/string.h>
#include <linux/workqueue.h>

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

/* Most chunks cached, and most bytes of them, by their files' sizes. */
static unsigned int cache_entries = 64;
module_param(cache_entries, uint, 0644);
static unsigned long cache_bytes = SZ_256M;
module_param(cache_bytes, ulong, 0644);
/* How long a chunk stays unused before it leaves the cache; 0 is for ever. */
static unsigned int cache_idle_secs = 300;
module_param(cache_idle_secs, uint, 0644);
/* Execs that found their program compiled. */
static unsigned long cache_hits;
module_param(cache_hits, ulong, 0444);

/*
 * The identity of a file's contents: within one boot, two execs get the same
 * key only if they read the same bytes.
 *
 * - The unique id of the oldest mount of the file's superblock. Device numbers
 *   are reused after an unmount, and these ids are not. A mount pins its
 *   superblock, so the numbers that follow cannot name another one's file.
 * - What stat reports, which for an overlay describes the file that holds the
 *   data, and the generation, which tells apart files that reuse a number.
 * - The count of the inode's changes, where the filesystem keeps one. Its
 *   times alone can repeat: within a clock tick, and when the clock is set.
 */
struct chunk_key {
	u64 mnt_id;
	u64 dev;
	u64 ino;
	u64 size;
	u64 changes;
	s64 mtime_sec;
	s64 ctime_sec;
	u32 mtime_nsec;
	u32 ctime_nsec;
	u32 generation;
	u32 counts_changes;
};

struct wasm_chunk {
	refcount_t ref;
	/* The host's name for the module, never reused within a boot. */
	u32 handle;
	struct wasm_chunk_info info;

	/* The rest is for the cache. In chunks while a key finds it. */
	struct hlist_node node;
	/* In publishing, then in lru while nothing uses it. */
	struct list_head list;
	struct chunk_key key;
	/* Completed once the page holds the module, or its compile failed. */
	struct completion done;
	bool ready;
	/* When it was last in use, in jiffies. */
	unsigned long used;
	struct wasm_publish publish;
	/*
	 * What a loader mapped for this program lately, by handle: the next
	 * exec's worker starts with those that are still cached.
	 */
	u32 needs[WASM_IMAGE_CHUNKS - 2];
	u32 nr_needs;
};

static atomic_t last_handle;

static DEFINE_SPINLOCK(cache_lock);
static DEFINE_HASHTABLE(chunks, 7);
/* Being compiled, or on their way to the page. */
static LIST_HEAD(publishing);
/* Those that nothing uses, longest unused first, and how many that is. */
static LIST_HEAD(lru);
static unsigned int entries;
static unsigned long bytes;
static int publish_irq = -1;

/* Numbers that depend on where the chunk goes. */
enum { MEMORY_BASE, TABLE_BASE };
/* The globals and tags of a space. */
enum { STACK_POINTER, TLS_BASE };
enum { CPP_EXCEPTION, C_LONGJMP };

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
	union {
		void *function;
		u32 number;
	};
	/* How many pointers it takes, and a function's result. */
	u8 params, result;
} imports[] = {
	{ "env", "memory", WASM_OFFER_MEMORY },
	{ "env", "__indirect_function_table", WASM_OFFER_TABLE },
	{ "env", "__memory_base", WASM_OFFER_NUMBER, { .number = MEMORY_BASE } },
	{ "env", "__table_base", WASM_OFFER_NUMBER, { .number = TABLE_BASE } },
	/*
	 * What all code in a thread shares, as the toolchain has it: registers,
	 * and what C++ and longjmp() throw. A static program has its own, so
	 * a chunk that imports one of these cannot go with it; see
	 * wasm_chunk_fits().
	 */
	{ "env", "__stack_pointer", WASM_OFFER_GLOBAL,
	  { .number = STACK_POINTER } },
	{ "env", "__tls_base", WASM_OFFER_GLOBAL, { .number = TLS_BASE } },
	{ "env", "__cpp_exception", WASM_OFFER_TAG,
	  { .number = CPP_EXCEPTION }, 1 },
	{ "env", "__c_longjmp", WASM_OFFER_TAG, { .number = C_LONGJMP }, 1 },
	{ "linux", "syscall", WASM_OFFER_FUNCTION, { wasm_syscall }, 7, PTR },
	{ "linux", "get_thread_area", WASM_OFFER_FUNCTION,
	  { wasm_get_thread_area }, 0, PTR },
	{ "linux", "copy_siginfo", WASM_OFFER_FUNCTION,
	  { wasm_copy_active_siginfo }, 1, TYPE_I32 },
};

static ssize_t read_source(const struct wasm_chunk_source *source, void *buffer,
			   size_t count, loff_t *pos)
{
	if (source->file)
		return kernel_read(source->file, buffer, count, pos);
	return memory_read_from_buffer(buffer, count, pos, source->memory,
				       source->size);
}

/*
 * Reads the parts of a chunk that the kernel has to know: that instantiating
 * it does nothing but fill table slots, and that all it imports is on offer.
 * So a bad program fails its exec before the point of no return. Checking the
 * code itself is the engine's job.
 */
struct reader {
	const struct wasm_chunk_source *source;
	u32 pos, end;
	/* A window of the chunk, at start. */
	u8 *window;
	u32 start, len;
	int err;
};

#define WINDOW_SIZE SZ_4K

enum wasm_section {
	SECTION_CUSTOM = 0,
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
		ssize_t n = read_source(r->source, r->window, WINDOW_SIZE, &pos);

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
	enum { FUNCTION, TABLE, MEMORY, GLOBAL, TAG };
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
	case WASM_OFFER_NUMBER:
		/* Immutable, and as wide as a pointer. */
		return kind == GLOBAL && read_byte(r) == PTR && !read_byte(r);
	case WASM_OFFER_GLOBAL:
		info->shares = true;
		/* Mutable, and as wide as a pointer. */
		return kind == GLOBAL && read_byte(r) == PTR && read_byte(r) == 1;
	case WASM_OFFER_TAG:
		info->shares = true;
		if (kind != TAG || read_byte(r))
			return false;
		break;
	case WASM_OFFER_FUNCTION:
		if (kind != FUNCTION)
			return false;
		break;
	}
	type = read_leb(r);
	return type_matches(r, types, types_end, type, imports[i].params,
			    imports[i].result);
}

static int check_chunk(const struct wasm_chunk_source *source,
		       struct wasm_chunk_info *info)
{
	u8 *window __free(kfree) = kmalloc(WINDOW_SIZE, GFP_KERNEL);
	struct reader r = { .source = source, .end = source->size,
			    .window = window };
	u32 types = 0, types_end = 0;

	if (!window)
		return -ENOMEM;
	for (int i = 0; i < WASM_HEADER_SIZE; i++) {
		if (read_byte(&r) != WASM_HEADER[i])
			return r.err ?: -ENOEXEC;
	}
	while (r.pos < source->size) {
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
		r.end = source->size;
	}
	return 0;
}

/*
 * Reads the path of the loader that a program asks for, like ELF's PT_INTERP,
 * from the start of its file: a custom section that comes before all others.
 */
bool wasm_read_interp(void *start, u32 size, char *path, size_t path_size)
{
	struct reader r = { .pos = WASM_HEADER_SIZE, .end = size,
			    .window = start, .len = size };
	char name[sizeof("linux.interp")];
	u64 length;

	if (read_byte(&r) != SECTION_CUSTOM)
		return false;
	length = read_leb(&r);
	if (r.err || length > r.end - r.pos)
		return false;
	r.end = r.pos + length;
	read_name(&r, name, sizeof(name));
	length = r.end - r.pos;
	if (r.err || strcmp(name, "linux.interp") || length >= path_size)
		return false;
	memcpy(path, start + r.pos, length);
	path[length] = 0;
	return true;
}

/* The most bytes to copy at once on their way to the host. */
#define COMPILE_BYTES SZ_256K

static int compile(struct wasm_chunk *chunk,
		   const struct wasm_chunk_source *source,
		   struct wasm_publish *publish)
{
	u32 size = source->size;
	void *buffer __free(kfree) = kmalloc(min_t(u32, size, COMPILE_BYTES),
					     GFP_KERNEL);
	loff_t pos = 0;
	int ret = 0;

	if (!buffer)
		return -ENOMEM;
	while (!ret && pos < size) {
		u32 offset = pos;
		ssize_t n = read_source(source, buffer,
					min_t(u32, size - offset, COMPILE_BYTES),
					&pos);

		if (n <= 0)
			return n < 0 ? n : -EIO;
		ret = wasm_user_compile(chunk->handle, buffer, offset, n, size,
					publish);
	}
	return ret;
}

/* Fills in key. Returns false if a change to the file could leave it alone. */
static bool get_key(struct file *file, const struct kstat *stat,
		    struct chunk_key *key)
{
	const u32 want = STATX_INO | STATX_MTIME | STATX_CTIME;

	if ((stat->result_mask & want) != want)
		return false;
	key->mnt_id = sb_oldest_mnt_id(file->f_path.mnt->mnt_sb);
	key->dev = stat->dev;
	key->ino = stat->ino;
	key->size = stat->size;
	key->mtime_sec = stat->mtime.tv_sec;
	key->mtime_nsec = stat->mtime.tv_nsec;
	key->ctime_sec = stat->ctime.tv_sec;
	key->ctime_nsec = stat->ctime.tv_nsec;
	key->generation = d_real_inode(file->f_path.dentry)->i_generation;
	if (stat->result_mask & STATX_CHANGE_COOKIE) {
		key->changes = stat->change_cookie;
		key->counts_changes = true;
		return true;
	}
	/*
	 * Another change could get the times of the last one until the clock
	 * that stamped it, which may be a server's, has clearly moved on.
	 */
	return key->ctime_sec + 2 < ktime_get_real_seconds();
}

struct wasm_chunk *wasm_chunk_get(struct wasm_chunk *chunk)
{
	refcount_inc(&chunk->ref);
	return chunk;
}

static void free_chunks(struct list_head *gone)
{
	struct wasm_chunk *chunk, *next;

	list_for_each_entry_safe(chunk, next, gone, list) {
		if (chunk->ready)
			wasm_kernel_module_drop(chunk->handle);
		kfree(chunk);
	}
}

static void lru_del(struct wasm_chunk *chunk)
{
	list_del(&chunk->list);
	entries--;
	bytes -= chunk->key.size;
}

static void evict(struct wasm_chunk *chunk, struct list_head *gone)
{
	hash_del(&chunk->node);
	lru_del(chunk);
	list_add_tail(&chunk->list, gone);
}

static void expire_chunks(struct work_struct *work);
static DECLARE_DELAYED_WORK(expiry, expire_chunks);

/* Has expiry run when the first chunk is due, by the idle time as it is now. */
static void schedule_expiry(void)
{
	unsigned long idle = secs_to_jiffies(READ_ONCE(cache_idle_secs));
	unsigned long now = jiffies, due;

	if (!idle || list_empty(&lru))
		return;
	due = list_first_entry(&lru, struct wasm_chunk, list)->used + idle;
	mod_delayed_work(system_percpu_wq, &expiry,
			 time_after(due, now) ? due - now : 0);
}

static void expire_chunks(struct work_struct *work)
{
	unsigned long idle = secs_to_jiffies(READ_ONCE(cache_idle_secs));
	struct wasm_chunk *chunk, *next;
	LIST_HEAD(gone);

	if (!idle)
		return;
	scoped_guard(spinlock_irq, &cache_lock) {
		list_for_each_entry_safe(chunk, next, &lru, list) {
			if (time_before(jiffies, chunk->used + idle))
				break;
			evict(chunk, &gone);
		}
		schedule_expiry();
	}
	free_chunks(&gone);
}

/* Keeps a chunk that lost its last reference, if the cache has room for it. */
static void lru_add(struct wasm_chunk *chunk, struct list_head *gone)
{
	chunk->used = jiffies;
	list_add_tail(&chunk->list, &lru);
	entries++;
	bytes += chunk->key.size;
	while (entries > READ_ONCE(cache_entries) ||
	       bytes > READ_ONCE(cache_bytes))
		evict(list_first_entry(&lru, struct wasm_chunk, list), gone);
	schedule_expiry();
}

void wasm_chunk_put(struct wasm_chunk *chunk)
{
	unsigned long flags;
	LIST_HEAD(gone);

	if (!refcount_dec_and_lock_irqsave(&chunk->ref, &cache_lock, &flags))
		return;
	if (hash_hashed(&chunk->node))
		lru_add(chunk, &gone);
	else
		list_add(&chunk->list, &gone);
	spin_unlock_irqrestore(&cache_lock, flags);
	free_chunks(&gone);
}

/* The page holds one or more of the chunks in publishing. */
static irqreturn_t publish_interrupt(int irq, void *dev_id)
{
	struct wasm_chunk *chunk, *next;
	LIST_HEAD(gone);

	scoped_guard(spinlock_irqsave, &cache_lock) {
		list_for_each_entry_safe(chunk, next, &publishing, list) {
			if (!smp_load_acquire(&chunk->publish.published))
				continue;
			chunk->ready = true;
			list_del(&chunk->list);
			complete_all(&chunk->done);
			if (refcount_dec_and_test(&chunk->ref))
				lru_add(chunk, &gone);
		}
	}
	free_chunks(&gone);
	return IRQ_HANDLED;
}

/* Like wasm_chunk_get(), for one from the cache, which nothing may use yet. */
static struct wasm_chunk *cache_get(struct wasm_chunk *chunk)
{
	lockdep_assert_held(&cache_lock);
	if (!refcount_inc_not_zero(&chunk->ref)) {
		lru_del(chunk);
		refcount_set(&chunk->ref, 1);
	}
	return chunk;
}

/* Finds a chunk that is in the cache, or on its way there. */
static struct wasm_chunk *lookup(const struct chunk_key *key, u32 hash)
{
	struct wasm_chunk *chunk;

	lockdep_assert_held(&cache_lock);
	hash_for_each_possible(chunks, chunk, node, hash) {
		if (!memcmp(&chunk->key, key, sizeof(*key)))
			return chunk;
	}
	return NULL;
}

/*
 * Returns the cached chunk that has fresh's key, or NULL if the caller is to
 * compile fresh. That is then in the cache, unless another task failed to
 * compile the same file. A task sleeps while another compiles what it needs.
 */
static struct wasm_chunk *find_or_add(struct wasm_chunk *fresh, bool *added)
{
	u32 hash = jhash(&fresh->key, sizeof(fresh->key), 0);
	struct wasm_chunk *chunk;

	scoped_guard(spinlock_irq, &cache_lock) {
		chunk = lookup(&fresh->key, hash);
		if (chunk) {
			cache_get(chunk);
			/* Also if the compile that it waits for fails. */
			cache_hits++;
			if (!chunk->ready)
				goto wait;
			return chunk;
		}
		/* For publishing. */
		wasm_chunk_get(fresh);
		fresh->publish.irq = publish_irq;
		hash_add(chunks, &fresh->node, hash);
		list_add_tail(&fresh->list, &publishing);
		*added = true;
		return NULL;
	}
wait:
	if (wait_for_completion_killable(&chunk->done)) {
		wasm_chunk_put(chunk);
		return ERR_PTR(-EINTR);
	}
	if (chunk->ready)
		return chunk;
	wasm_chunk_put(chunk);
	return NULL;
}

/*
 * FUSE keeps attributes for a while, in which a file that changed on the server
 * would still look the same, so this asks for fresh ones. The caller has checked
 * permissions.
 */
static int stat_file(struct file *file, struct kstat *stat)
{
	return vfs_getattr_nosec(&file->f_path, stat,
				 STATX_BASIC_STATS | STATX_CHANGE_COOKIE,
				 AT_STATX_FORCE_SYNC);
}

/* Returns the chunk that a file holds if the page has it, or NULL. */
struct wasm_chunk *wasm_chunk_find(struct file *file)
{
	struct chunk_key key = {};
	struct wasm_chunk *chunk;
	struct kstat stat;

	if (stat_file(file, &stat) || !get_key(file, &stat, &key))
		return NULL;
	guard(spinlock_irq)(&cache_lock);
	chunk = lookup(&key, jhash(&key, sizeof(key), 0));
	return chunk && chunk->ready ? cache_get(chunk) : NULL;
}

/* Notes that a process that runs image has mapped chunk. */
void wasm_chunk_add_need(struct wasm_chunk *image, struct wasm_chunk *chunk)
{
	guard(spinlock_irq)(&cache_lock);
	for (int i = 0; i < ARRAY_SIZE(image->needs); i++) {
		if (image->needs[i] == chunk->handle)
			return;
	}
	/* The oldest goes: it may be from before a library was replaced. */
	image->needs[image->nr_needs++ % ARRAY_SIZE(image->needs)] =
		chunk->handle;
}

/* Lists the handles of image and of what it needs, and returns how many. */
u32 wasm_chunk_needs(struct wasm_chunk *image, u32 *handles, u32 max)
{
	u32 nr = 0;

	guard(spinlock_irq)(&cache_lock);
	handles[nr++] = image->handle;
	for (int i = 0; i < ARRAY_SIZE(image->needs) && nr < max; i++) {
		if (image->needs[i])
			handles[nr++] = image->needs[i];
	}
	return nr;
}

/*
 * Returns the chunk that a file holds, from the cache or checked and compiled
 * now, in which case this worker holds the module until it compiles another or
 * drops its next space.
 */
struct wasm_chunk *wasm_chunk_open(struct file *file)
{
	struct wasm_chunk *chunk, *found;
	struct wasm_chunk_source source;
	bool added = false;
	struct kstat stat;
	int ret;

	ret = stat_file(file, &stat);
	if (ret)
		return ERR_PTR(ret);
	if (stat.size > WASM_CHUNK_MAX_SIZE)
		return ERR_PTR(-EFBIG);
	chunk = kzalloc_obj(*chunk, GFP_KERNEL);
	if (!chunk)
		return ERR_PTR(-ENOMEM);
	refcount_set(&chunk->ref, 1);
	init_completion(&chunk->done);

	if (publish_irq >= 0 && READ_ONCE(cache_entries) &&
	    get_key(file, &stat, &chunk->key)) {
		found = find_or_add(chunk, &added);
		if (found) {
			wasm_chunk_put(chunk);
			return found;
		}
	}

	source = (struct wasm_chunk_source){ .file = file, .size = stat.size };
	chunk->handle = atomic_inc_return(&last_handle);
	ret = check_chunk(&source, &chunk->info) ?:
	      compile(chunk, &source, added ? &chunk->publish : NULL);
	if (!ret)
		return chunk;
	if (added) {
		scoped_guard(spinlock_irq, &cache_lock) {
			hash_del(&chunk->node);
			list_del(&chunk->list);
		}
		complete_all(&chunk->done);
		wasm_chunk_put(chunk);
	}
	wasm_chunk_put(chunk);
	return ERR_PTR(ret);
}

/* Reads a chunk's headers, without compiling it. */
int wasm_read_info(struct file *file, struct wasm_chunk_info *info)
{
	struct wasm_chunk_source source;
	struct kstat stat;
	int ret;

	ret = stat_file(file, &stat);
	if (ret)
		return ret;
	if (stat.size > WASM_CHUNK_MAX_SIZE)
		return -EFBIG;
	source = (struct wasm_chunk_source){ .file = file, .size = stat.size };
	*info = (struct wasm_chunk_info){};
	return check_chunk(&source, info);
}

/* Returns the chunk in source, like wasm_chunk_open(), but uncached. */
struct wasm_chunk *
wasm_chunk_open_uncached(const struct wasm_chunk_source *source)
{
	struct wasm_chunk *chunk = kzalloc_obj(*chunk, GFP_KERNEL);
	int ret;

	if (!chunk)
		return ERR_PTR(-ENOMEM);
	refcount_set(&chunk->ref, 1);
	chunk->handle = atomic_inc_return(&last_handle);
	ret = check_chunk(source, &chunk->info) ?:
	      wasm_chunk_compile(chunk, source);
	if (ret) {
		wasm_chunk_put(chunk);
		return ERR_PTR(ret);
	}
	return chunk;
}

/*
 * Has this worker hold the module of a chunk again that is not cached, until it
 * compiles another.
 */
int wasm_chunk_compile(struct wasm_chunk *chunk,
		       const struct wasm_chunk_source *source)
{
	return compile(chunk, source, NULL);
}

static int __init chunk_cache_init(void)
{
	int irq = wasm_alloc_irq();
	int ret;

	if (irq < 0)
		return irq;
	ret = request_irq(irq, publish_interrupt, 0, "chunk-cache", NULL);
	if (ret)
		return ret;
	wasm_irq_prefer_idle_cpu(irq);
	publish_irq = irq;
	return 0;
}
device_initcall(chunk_cache_init);

u32 wasm_chunk_handle(const struct wasm_chunk *chunk)
{
	return chunk->handle;
}

/* Whether others that open the same file get the same chunk. */
bool wasm_chunk_is_cached(const struct wasm_chunk *chunk)
{
	return !hlist_unhashed(&chunk->node);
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
 * Whether a chunk that uses the registers and tags of a thread gets the ones
 * that the program uses. The loader of a dynamic program imports them, and a
 * static program keeps its own to itself: the chunk would run on a stack at
 * address 0, and neither would catch what the other throws.
 */
bool wasm_chunk_fits(const struct wasm_chunk *chunk,
		     const struct wasm_chunk *program)
{
	return !chunk->info.shares || program->info.shares;
}

/*
 * Fills slots of this worker's table with a chunk. Returns -ENOENT if this
 * worker does not hold its module.
 */
int wasm_chunk_instantiate(struct wasm_chunk *chunk, u32 slot, u32 slots,
			   unsigned long data, bool own)
{
	const unsigned long numbers[] = {
		[MEMORY_BASE] = data,
		[TABLE_BASE] = slot,
	};
	struct wasm_offer offers[ARRAY_SIZE(imports)];

	for (int i = 0; i < ARRAY_SIZE(imports); i++) {
		offers[i] = (struct wasm_offer){
			.module = imports[i].module,
			.name = imports[i].name,
			.kind = imports[i].kind,
		};
		if (imports[i].kind == WASM_OFFER_FUNCTION)
			offers[i].value = (uintptr_t)imports[i].function;
		else if (imports[i].kind == WASM_OFFER_NUMBER)
			offers[i].value = numbers[imports[i].number];
		else
			offers[i].value = imports[i].number;
	}
	return wasm_user_instantiate(chunk->handle, slot + slots, offers,
				     ARRAY_SIZE(offers), own);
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

	return wasm_chunk_instantiate(chunk, 0, chunk->info.table_min, 0,
				      false);
}
