#ifndef _WASM_WASM_IMPORTS_H
#define _WASM_WASM_IMPORTS_H

#include <linux/types.h>

#define wasm_import(ns, name)                                   \
	__attribute__((import_module(#ns), import_name(#name))) \
	wasm_##ns##_##name

/*
 * Boot blobs are pulled from the host. Each call copies the blob into buf and
 * returns its size; called with (NULL, 0), it returns the size alone, which is
 * 0 when the host has no such blob.
 */
size_t wasm_import(boot, get_devicetree)(char *buf, size_t size);
size_t wasm_import(boot, get_initramfs)(char *buf, size_t size);
size_t wasm_import(boot, get_initrd)(char *buf, size_t size);

void wasm_import(kernel, breakpoint)(void);
void wasm_import(kernel, halt_worker)(void);

/*
 * Whole-machine lifecycle event. CLEAN is a power-off or halt, and REBOOT
 * asks the host to boot the machine again. Values are part of the
 * guest/host ABI.
 */
enum wasm_machine_termination_reason {
	WASM_MACHINE_TERMINATION_CLEAN = 0,
	WASM_MACHINE_TERMINATION_PANIC = 1,
	WASM_MACHINE_TERMINATION_REBOOT = 2,
};

void wasm_import(kernel, terminate_machine)(
	enum wasm_machine_termination_reason reason);

void wasm_import(kernel, boot_console_write)(const char *msg, size_t len);
void wasm_import(kernel, boot_console_close)(void);

void *wasm_import(kernel, return_address)(int level);

/*
 * Unix time in whole microseconds, monotonically advancing during the host
 * session. A double rather than an i64: JavaScript receives an i64 as a BigInt,
 * and creating one is a sizeable part of the cost of each clock read. A double
 * holds every whole microsecond exactly until the year 2255.
 */
double wasm_import(kernel, get_now_usec)(void);

static inline unsigned long long wasm_kernel_get_now_nsec(void)
{
	return (unsigned long long)wasm_kernel_get_now_usec() * 1000;
}

/*
 * How long a worker that is about to sleep may wait before it asks again, in
 * ms, or -1 for as long as it likes. waits counts the timed waits it has done
 * since it last had work.
 *
 * WebKit needs this. It collects garbage with threads that all workers share,
 * and a worker that sleeps in the middle of its own collection keeps them, so
 * that a collection which another worker or the page waits for never ends. The
 * host uses these calls to let the worker's collection finish.
 */
int wasm_import(kernel, next_wait_ms)(unsigned int waits);

#define WASM_WAIT_TIMED_OUT 2

/*
 * Sleep while *word is value, for a wait that another worker ends soon, like a
 * lock handoff. May return early: call it in a loop that checks the word.
 *
 * Every 20 ms without a wakeup it calls the host. If the host has ended the
 * worker that would notify, this one would otherwise sleep for ever in WebKit,
 * which ends a worker only when it runs, and would keep all of the machine's
 * memory. The call also lets a garbage collection finish, as above.
 */
static __always_inline void wasm_wait_briefly(int *word, int value)
{
	if (__builtin_wasm_memory_atomic_wait32(word, value, 20 * 1000 * 1000) ==
	    WASM_WAIT_TIMED_OUT)
		wasm_kernel_next_wait_ms(1);
}

void wasm_import(kernel, get_stacktrace)(char *buf, size_t size);

enum wasm_user_memory {
	WASM_USER_MEMORY_NONE = 0,
	WASM_USER_MEMORY_SHARE = 1,
	WASM_USER_MEMORY_COPY = 2,
	WASM_USER_MEMORY_EXEC = 3,
};

/* See asm/spawn.h. */
struct wasm_spawn_wait;

/*
 * spawn_worker never blocks: the new worker may not start until another one
 * exits, so the kernel sleeps for the result instead, see
 * wasm_spawn_worker_wait(). WASM_USER_MEMORY_COPY and WASM_USER_MEMORY_EXEC
 * take a wait, and the others pass NULL.
 *
 * For WASM_USER_MEMORY_COPY, success means the destination worker has
 * completed its private snapshot; allocation failure is -ENOMEM.
 *
 * WASM_USER_MEMORY_EXEC spawns the successor of the calling worker, which
 * hosts the image from the last successful compile_end. Success means the
 * successor has allocated the image's memory and instantiated it, and is
 * waiting for user_exec_handoff() before it calls fn(arg). compile_abort()
 * ends a successor that never received the handoff.
 */
int wasm_import(kernel, spawn_worker)(void (*fn)(void *), void *arg,
				      char *name, size_t name_len,
				      enum wasm_user_memory user_memory,
				      struct wasm_spawn_wait *wait);

void wasm_import(kernel, run_on_main)(void (*fn)(void *), void *arg);

/*
 * Drops the compiled image the page holds under handle, which compile_end()
 * published: no exec will ask for it again. See exec_cache.c.
 */
void wasm_import(kernel, exec_cache_drop)(u32 handle);

/*
 * An image for the exec cache, shared with the host. The kernel sets handle
 * and irq before compile_end(), which fills in the image's memory bounds and
 * hands the module to the page. The page stores it under handle, then sets
 * published to 1 and raises irq.
 */
struct wasm_exec_image {
	u32 handle;
	u32 irq;
	u32 minimum_pages;
	/* The image's own maximum, before any RLIMIT_AS. */
	u32 maximum_pages;
	u32 published;
};

int wasm_import(user, compile_begin)(u32 len);
int wasm_import(user, compile_write)(u8 *bytes, u32 offset, u32 len);
/*
 * Validates and compiles the image, for an exec whose RLIMIT_AS allows
 * maximum_memory_pages. With image, also publishes it for the exec cache,
 * once it passes every check.
 */
int wasm_import(user, compile_end)(u32 maximum_memory_pages,
				   struct wasm_exec_image *image);
/*
 * Makes the page's image under handle, which the exec cache found, this
 * worker's image from the last successful compile_end, with these bounds.
 * It runs in place in a worker that holds the image; exec_prepare() asks for
 * a successor in one that does not.
 */
void wasm_import(user, exec_cached)(u32 handle, u32 minimum_pages,
				    u32 maximum_pages);
void wasm_import(user, compile_abort)(void);
/* Lets the exec successor run, then ends this worker. */
void wasm_import(user, exec_handoff)(void) __attribute__((noreturn));
/*
 * Exec in place, for a worker that hosts borrowed user memory: allocate the
 * memory of the image from the last successful compile_end in this worker
 * and instantiate it, while exec can still fail (-ENOMEM, or -ENOEXEC if
 * instantiation fails; compile_abort() drops it). Past the point of no
 * return, exec_instantiate() installs it, which cannot fail. For a cached
 * image this worker lacks, it returns WASM_EXEC_PREPARE_SUCCESSOR.
 *
 * For a worker that hosts a COPY clone's own snapshot, exec_prepare() only
 * checks that the image can reuse the snapshot's memory, or returns
 * WASM_EXEC_PREPARE_SUCCESSOR, keeping the image for a successor. Past the
 * point of no return, exec_instantiate() zeroes that memory and instantiates
 * the image in it, which can fail (a negative errno), as when the image's
 * start function traps.
 */
#define WASM_EXEC_PREPARE_SUCCESSOR 1
int wasm_import(user, exec_prepare)(void);
int wasm_import(user, exec_instantiate)(void);
/*
 * Abandons the user stack and returns from call() with true, so the kernel
 * can enter the image that exec_instantiate() installed.
 */
void wasm_import(user, unwind)(void) __attribute__((noreturn));
/* Returns true if an exec in place replaced the image, see unwind(). */
bool wasm_import(user, call)(void);
void wasm_import(user, switch_entry)(uintptr_t fn, uintptr_t arg);
/*
 * A signal handler escapes when it leaves through a wasm exception, such as
 * siglongjmp() or a C++ throw, instead of returning. The host holds the
 * exception and user.rethrow throws it once the delivering syscall has
 * returned through the kernel. A siginfo handler otherwise reports the
 * result of its siginfo copy, which is negative if it failed.
 */
enum wasm_handler_result {
	WASM_HANDLER_RETURNED = 0,
	WASM_HANDLER_ESCAPED = 1,
};

int wasm_import(user, call_signal_handler)(uintptr_t fn, u32 sig);
int wasm_import(user, call_siginfo_handler)(uintptr_t trampoline, uintptr_t fn,
					    u32 sig);
/* Throws the exception a handler escaped with. Never returns. */
void __noreturn wasm_import(user, rethrow)(void);
void wasm_import(user, halt_signal_handler)(void);

int wasm_import(user, read)(void *to, const void __user *from, unsigned long n);
int wasm_import(user, write)(void __user *to, const void *from, unsigned long n);
int wasm_import(user, write_zeroes)(void __user *to, unsigned long n);
int wasm_import(user, futex_atomic_op)(int *oldval, u32 __user *uaddr,
				       int op, int oparg);
int wasm_import(user, futex_atomic_cmpxchg)(u32 *oldval, u32 __user *uaddr,
					    u32 expected, u32 replacement);

#ifdef CONFIG_VIRTIO_WASM
void wasm_import(virtio, set_features)(u32 id, u64 features);

void wasm_import(virtio, setup)(u32 id, u32 config_irq, u8 *config,
				u32 config_len);
/*
 * Once the device has finished with guest memory, the host sets *done to 1
 * and raises irq.
 */
void wasm_import(virtio, reset)(u32 id, u32 *done, u32 irq);

void wasm_import(virtio, enable_vring)(u32 id, u32 index, u32 size,
				       dma_addr_t desc, u32 irq);
void wasm_import(virtio, disable_vring)(u32 id, u32 index);

void wasm_import(virtio, notify)(u32 id, u32 index);
#endif

#undef wasm_import

#endif
