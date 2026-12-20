// SPDX-License-Identifier: GPL-2.0-only
/*
 * The exec cache: compiled user images, kept for the rest of a boot under
 * the identity of the executable's contents, so that running a program again
 * skips reading, validating and compiling it. SpiderMonkey and JavaScriptCore
 * have no cache of their own, and V8's needs a live Module.
 *
 * The page holds the Modules, since only it outlives every worker; this file
 * holds everything else. An exec that misses reserves an entry and compiles
 * the image; compile_end() hands the Module to the page, which stores it
 * under the entry's handle, sets the entry's published word and raises
 * publish_irq. Only then is the entry READY, and concurrent execs of the
 * same file, which sleep on the entry until it is, take it. A hit runs the
 * page's Module in a successor worker, and holds the entry until that
 * successor has it. Once nothing holds an entry that the cache let go of,
 * the page drops its Module.
 */

#include <asm/exec_cache.h>
#include <asm/irq.h>
#include <asm/wasm_imports.h>
#include <linux/completion.h>
#include <linux/hashtable.h>
#include <linux/interrupt.h>
#include <linux/jhash.h>
#include <linux/moduleparam.h>
#include <linux/proc_fs.h>
#include <linux/refcount.h>
#include <linux/sched/clock.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/stat.h>
#include <linux/workqueue.h>

/* For mounts' unique ids, which nothing outside fs/ exports yet. */
#include "../../../fs/mount.h"

/* wasm_exec_cache.max_entries= and so on, on the command line. */
#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "wasm_exec_cache."

/* Most images kept, and most bytes of executables, counted by file size. */
static unsigned int max_entries = 64;
module_param(max_entries, uint, 0644);
static unsigned long max_bytes = SZ_256M;
module_param(max_bytes, ulong, 0644);
/* How long an image stays unused before the cache drops it; 0 never. */
static unsigned int idle_ms = 5 * 60 * 1000;
module_param(idle_ms, uint, 0644);

/*
 * Smaller images compile about as fast as a hit starts the successor it
 * needs, so they skip the cache: no stat and no waiting on another exec.
 */
#define MIN_SIZE SZ_256K

/*
 * Smaller images enter the cache only when they run a second time, so that
 * programs that run once do not push out those that run often. Larger ones
 * enter at once: they cost the most to compile again, and are few.
 */
#define ADMIT_ON_FIRST_USE_BYTES SZ_16M
/* Hashes of the keys of recent first uses, kept in a ring. */
#define SEEN_KEYS 64

/*
 * How long an exec sleeps on another's compile of the same image before
 * compiling it itself. Every compile ends in publication or failure, so
 * this only bounds a publication the page never makes.
 */
#define WAIT_TIMEOUT (10 * HZ)

/*
 * An exec that could run in place takes a hit only if what the last exec in
 * place of the image cost, from lookup to instantiation, is more than a
 * successor costs to start, which a hit needs. One in this many such hits
 * compiles in place anyway, to time it again: the first compile of an image
 * can cost more than the ones after it, which an engine may cache.
 */
#define IN_PLACE_SAMPLE_INTERVAL 8

/*
 * The identity of an executable's contents: within one boot, two execs get
 * the same key only if they read the same bytes, assuming the filesystem
 * reports changes the way stat does. The cache lives in kernel memory, so a
 * reboot, which restarts the counters below, starts it empty.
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

enum wasm_exec_state {
	/* An exec is compiling the image, or the page is storing it. */
	RESERVED,
	READY,
	/* Out of the cache: failed, evicted, expired or abandoned. */
	GONE,
};

struct wasm_exec_entry {
	/* In cache while the key finds it. */
	struct hlist_node node;
	/* In publishing until published, then in lru while READY. */
	struct list_head list;
	struct wasm_exec_key key;
	u32 hash;
	/* One for being in the cache's lists, and one per exec holding it. */
	refcount_t ref;
	enum wasm_exec_state state;
	/* Completed once the entry leaves RESERVED. */
	struct completion done;
	u32 size;
	/* What an exec in place of the image last cost, in ns. */
	u64 cost_ns;
	u32 in_place_hits;
	/* When an exec last took the image, in jiffies. */
	unsigned long used;
	struct wasm_exec_image image;
};

static DEFINE_SPINLOCK(cache_lock);
static DEFINE_HASHTABLE(cache, 7);
static LIST_HEAD(publishing);
/* READY entries, least recently used first. */
static LIST_HEAD(lru);
static unsigned int entries;
static unsigned long bytes;
/* RESERVED entries, compiling or being stored. */
static unsigned int compiling;
static u32 seen[SEEN_KEYS];
static unsigned int seen_next;
static u32 next_handle;
static int publish_irq = -1;

/* What a successor takes to start, averaged; 0 until one is timed. */
static u64 successor_ns;

static struct {
	unsigned long hits, misses, waits, inserts, evictions;
} stats;

static void expire_entries(struct work_struct *work);
static DECLARE_DELAYED_WORK(expiry, expire_entries);

static u64 oldest_mnt_id(struct super_block *sb)
{
	u64 id = U64_MAX;

	guard(mount_locked_reader)();
	for (struct mount *m = sb->s_mounts; m; m = m->mnt_next_for_sb)
		id = min(id, m->mnt_id_unique);
	return id;
}

/*
 * Returns whether the file has a key.
 *
 * The attributes come from the filesystem rather than from what the inode
 * last cached: FUSE and virtiofs keep attributes for a timeout, during which
 * a file the server changed would still describe its old contents. Forcing
 * the sync costs FUSE one GETATTR per exec and local filesystems nothing.
 * Exec has already checked permissions, so the getattr is not one the task
 * makes, and must not fail or log where the task could not stat the file.
 */
static bool get_key(struct file *file, struct wasm_exec_key *key)
{
	const u32 want = STATX_INO | STATX_SIZE | STATX_MTIME | STATX_CTIME;
	struct kstat stat;

	memset(key, 0, sizeof(*key));
	if (vfs_getattr_nosec(&file->f_path, &stat,
			      want | STATX_CHANGE_COOKIE, AT_STATX_FORCE_SYNC))
		return false;
	if ((stat.result_mask & want) != want)
		return false;

	key->mnt_id = oldest_mnt_id(file->f_path.mnt->mnt_sb);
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
	return true;
}

static void get_entry(struct wasm_exec_entry *e)
{
	refcount_inc(&e->ref);
}

static void put_entry(struct wasm_exec_entry *e)
{
	if (!refcount_dec_and_test(&e->ref))
		return;
	/* Nothing can ask the page for its image any more. */
	if (READ_ONCE(e->image.published))
		wasm_kernel_exec_cache_drop(e->image.handle);
	kfree(e);
}

/* Puts entries that left the cache, after dropping cache_lock. */
static void put_entries(struct list_head *gone)
{
	struct wasm_exec_entry *e, *next;

	list_for_each_entry_safe(e, next, gone, list) {
		list_del(&e->list);
		put_entry(e);
	}
}

static struct wasm_exec_entry *find_locked(struct wasm_exec_key *key, u32 hash)
{
	struct wasm_exec_entry *e;

	hash_for_each_possible(cache, e, node, hash) {
		if (e->hash == hash && !memcmp(&e->key, key, sizeof(*key)))
			return e;
	}
	return NULL;
}

/* Whether a missed image enters the cache now. */
static bool admit_locked(u32 hash, u64 size)
{
	if (size > READ_ONCE(max_bytes))
		return false;
	if (size >= ADMIT_ON_FIRST_USE_BYTES)
		return true;
	for (int i = 0; i < SEEN_KEYS; i++) {
		if (seen[i] == hash) {
			/* Each use after the first finds it cached, or compiling. */
			seen[i] = 0;
			return true;
		}
	}
	/* Another key with the same hash only gets in a use early. */
	seen[seen_next] = hash;
	seen_next = (seen_next + 1) % SEEN_KEYS;
	return false;
}

/* Whether an exec that could run in place should compile a READY image. */
static bool prefer_compile_locked(struct wasm_exec_entry *e)
{
	bool sample = ++e->in_place_hits % IN_PLACE_SAMPLE_INTERVAL == 0;

	return e->cost_ns <= successor_ns || sample;
}

/* Takes a READY entry out of the cache, onto gone. */
static void remove_ready_locked(struct wasm_exec_entry *e,
				struct list_head *gone)
{
	hash_del(&e->node);
	list_move_tail(&e->list, gone);
	e->state = GONE;
	entries--;
	bytes -= e->size;
	stats.evictions++;
}

/* Evicts the least recently used images that no exec holds, onto gone. */
static void evict_locked(struct list_head *gone)
{
	struct wasm_exec_entry *e, *next;

	list_for_each_entry_safe(e, next, &lru, list) {
		if (entries <= READ_ONCE(max_entries) &&
		    bytes <= READ_ONCE(max_bytes))
			return;
		/* Held by an exec whose successor has yet to take it. */
		if (refcount_read(&e->ref) > 1)
			continue;
		remove_ready_locked(e, gone);
	}
}

/* Takes a RESERVED entry out of the cache, failing its waiters. */
static void fail_locked(struct wasm_exec_entry *e)
{
	if (hash_hashed(&e->node))
		hash_del(&e->node);
	e->state = GONE;
	compiling--;
	complete_all(&e->done);
}

static void schedule_expiry(void)
{
	unsigned int ms = READ_ONCE(idle_ms);

	if (ms)
		schedule_delayed_work(&expiry, msecs_to_jiffies(ms) / 2 + 1);
}

/* Drops the images left unused for idle_ms, checking again while any remain. */
static void expire_entries(struct work_struct *work)
{
	unsigned int ms = READ_ONCE(idle_ms);
	struct wasm_exec_entry *e, *next;
	LIST_HEAD(gone);
	bool more;

	spin_lock_irq(&cache_lock);
	list_for_each_entry_safe(e, next, &lru, list) {
		if (!ms || time_before(jiffies, e->used + msecs_to_jiffies(ms)))
			break;
		if (refcount_read(&e->ref) == 1)
			remove_ready_locked(e, &gone);
	}
	more = !list_empty(&lru);
	spin_unlock_irq(&cache_lock);
	put_entries(&gone);
	if (more)
		schedule_expiry();
}

static irqreturn_t publish_interrupt(int irq, void *dev_id)
{
	struct wasm_exec_entry *e, *next;
	bool inserted = false;
	LIST_HEAD(gone);

	spin_lock(&cache_lock);
	list_for_each_entry_safe(e, next, &publishing, list) {
		/* Pairs with the page's store: the image's bounds come first. */
		if (!smp_load_acquire(&e->image.published))
			continue;
		if (e->state != RESERVED) {
			/* Abandoned while the page stored it: drop it there. */
			list_move_tail(&e->list, &gone);
			continue;
		}
		e->state = READY;
		compiling--;
		e->used = jiffies;
		list_move_tail(&e->list, &lru);
		entries++;
		bytes += e->size;
		stats.inserts++;
		inserted = true;
		complete_all(&e->done);
	}
	evict_locked(&gone);
	spin_unlock(&cache_lock);
	put_entries(&gone);
	if (inserted)
		schedule_expiry();
	return IRQ_HANDLED;
}

/*
 * Looks the executable up before the kernel reads it, and sets lookup's
 * role, which the caller ends with wasm_exec_cache_finish():
 * - HIT: the page holds the image. Give it to a successor with
 *   wasm_exec_cache_use(), which never runs in place.
 * - COMPILE: compile the image, passing wasm_exec_cache_image() to
 *   compile_end(), and report the result with wasm_exec_cache_compiled().
 * - SAMPLE, UNCACHED: compile the image, uncached.
 * Either way, read *filesize bytes: the size the key describes.
 *
 * An exec that finds another compiling the same image sleeps until the page
 * holds it, then takes it, or until the compile fails, then compiles it
 * uncached. A fatal signal ends the wait with -EINTR.
 */
int wasm_exec_cache_lookup(struct file *file, loff_t *filesize, bool in_place,
			   struct wasm_exec_lookup *lookup)
{
	unsigned long deadline = jiffies + WAIT_TIMEOUT;
	struct wasm_exec_entry *e, *fresh;
	struct wasm_exec_key key;
	long left;
	u32 hash;

	*lookup = (struct wasm_exec_lookup){ .started = sched_clock() };
	if (publish_irq < 0 || !READ_ONCE(max_entries) || *filesize < MIN_SIZE)
		return 0;
	if (!get_key(file, &key))
		return 0;
	/*
	 * The key's stat may find a size that FUSE had not yet seen within its
	 * attribute timeout. The inode now has it too, so read that many bytes.
	 */
	*filesize = key.size;
	if (*filesize > U32_MAX)
		return -EFBIG;
	if (*filesize < MIN_SIZE)
		return 0;
	hash = jhash(&key, sizeof(key), 0) ?: 1;

	fresh = kzalloc_obj(*fresh, GFP_KERNEL);
again:
	spin_lock_irq(&cache_lock);
	e = find_locked(&key, hash);
	if (e && e->state == READY) {
		get_entry(e);
		lookup->entry = e;
		if (in_place && prefer_compile_locked(e)) {
			stats.misses++;
			lookup->role = WASM_EXEC_SAMPLE;
		} else {
			stats.hits++;
			lookup->role = WASM_EXEC_HIT;
			e->used = jiffies;
			list_move_tail(&e->list, &lru);
		}
		spin_unlock_irq(&cache_lock);
		goto out;
	}
	if (e) {
		get_entry(e);
		stats.waits++;
		spin_unlock_irq(&cache_lock);
		left = max_t(long, deadline - jiffies, 1);
		left = wait_for_completion_killable_timeout(&e->done, left);
		if (!left) {
			/* The page has yet to store it: stop anyone else waiting. */
			spin_lock_irq(&cache_lock);
			if (e->state == RESERVED)
				fail_locked(e);
			spin_unlock_irq(&cache_lock);
		}
		if (left > 0 && READ_ONCE(e->state) == READY) {
			put_entry(e);
			goto again;
		}
		put_entry(e);
		kfree(fresh);
		return left < 0 ? -EINTR : 0;
	}
	stats.misses++;
	if (fresh && admit_locked(hash, key.size)) {
		e = fresh;
		fresh = NULL;
		e->key = key;
		e->hash = hash;
		/* The cache's, and this exec's. */
		refcount_set(&e->ref, 2);
		e->state = RESERVED;
		compiling++;
		init_completion(&e->done);
		e->size = key.size;
		e->image.handle = ++next_handle;
		e->image.irq = publish_irq;
		hash_add(cache, &e->node, hash);
		list_add_tail(&e->list, &publishing);
		lookup->entry = e;
		lookup->role = WASM_EXEC_COMPILE;
	}
	spin_unlock_irq(&cache_lock);
out:
	kfree(fresh);
	return 0;
}

/*
 * Makes a hit's image this worker's next, for a successor, with this exec's
 * RLIMIT_AS, as compile_end() applies it to an image it compiles.
 */
int wasm_exec_cache_use(struct wasm_exec_lookup *lookup,
			u32 maximum_memory_pages)
{
	struct wasm_exec_image *image = &lookup->entry->image;
	u32 maximum = min(image->maximum_pages, maximum_memory_pages);

	if (maximum < image->minimum_pages)
		return -ENOMEM;
	wasm_user_exec_cached(image->handle, image->minimum_pages, maximum);
	return 0;
}

struct wasm_exec_image *wasm_exec_cache_image(struct wasm_exec_lookup *lookup)
{
	return lookup->role == WASM_EXEC_COMPILE ? &lookup->entry->image : NULL;
}

/* Records compile_end()'s result for the image of a COMPILE lookup. */
void wasm_exec_cache_compiled(struct wasm_exec_lookup *lookup, int ret)
{
	struct wasm_exec_entry *e = lookup->entry;

	if (lookup->role != WASM_EXEC_COMPILE)
		return;
	if (!ret) {
		/* Until an exec in place times more, the compile alone. */
		WRITE_ONCE(e->cost_ns,
			   max_t(u64, sched_clock() - lookup->started, 1));
		lookup->compiled = true;
		return;
	}
	spin_lock_irq(&cache_lock);
	list_del(&e->list);
	if (e->state == RESERVED)
		fail_locked(e);
	spin_unlock_irq(&cache_lock);
	/* The cache's reference, then this exec's. */
	put_entry(e);
	lookup->role = WASM_EXEC_UNCACHED;
	lookup->entry = NULL;
	put_entry(e);
}

/* Records what this exec in place cost, from lookup to instantiation. */
void wasm_exec_cache_note_in_place(struct wasm_exec_lookup *lookup)
{
	if (lookup->role == WASM_EXEC_SAMPLE ||
	    (lookup->role == WASM_EXEC_COMPILE && lookup->compiled))
		WRITE_ONCE(lookup->entry->cost_ns,
			   max_t(u64, sched_clock() - lookup->started, 1));
}

/* Records what a successor took to start, in an average of the last few. */
void wasm_exec_cache_note_successor(u64 ns)
{
	u64 previous = READ_ONCE(successor_ns);

	WRITE_ONCE(successor_ns,
		   max_t(u64, previous ? (previous * 7 + ns) / 8 : ns, 1));
}

void wasm_exec_cache_finish(struct wasm_exec_lookup *lookup)
{
	struct wasm_exec_entry *e = lookup->entry;
	LIST_HEAD(gone);

	if (!e)
		return;
	if (lookup->role == WASM_EXEC_COMPILE && !lookup->compiled) {
		/* Killed or failed before compile_end(). */
		wasm_exec_cache_compiled(lookup, -EINTR);
		return;
	}
	lookup->entry = NULL;
	put_entry(e);
	if (lookup->role == WASM_EXEC_HIT) {
		/* Eviction may have been waiting for this. */
		spin_lock_irq(&cache_lock);
		evict_locked(&gone);
		spin_unlock_irq(&cache_lock);
		put_entries(&gone);
	}
}

static int stats_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	typeof(stats) now;
	unsigned int n, c;
	unsigned long b;

	spin_lock_irqsave(&cache_lock, flags);
	now = stats;
	n = entries;
	b = bytes;
	c = compiling;
	spin_unlock_irqrestore(&cache_lock, flags);
	seq_printf(m,
		   "hits %lu\nmisses %lu\nwaits %lu\ninserts %lu\n"
		   "evictions %lu\nentries %u\nbytes %lu\ncompiling %u\n",
		   now.hits, now.misses, now.waits, now.inserts, now.evictions,
		   n, b, c);
	return 0;
}

static int __init exec_cache_init(void)
{
	int irq = wasm_alloc_irq();
	int ret;

	if (irq < 0)
		return irq;
	ret = request_irq(irq, publish_interrupt, 0, "exec-cache", NULL);
	if (ret) {
		wasm_free_irq(irq);
		return ret;
	}
	/* Waking the execs waiting on an image can run on any cpu. */
	wasm_irq_prefer_idle_cpu(irq);
	publish_irq = irq;
	proc_create_single("wasm_exec_cache", 0444, NULL, stats_show);
	return 0;
}
device_initcall(exec_cache_init);
