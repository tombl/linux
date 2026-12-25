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

/* Unix time in nanoseconds, monotonically advancing during the host session. */
unsigned long long wasm_import(kernel, get_now_nsec)(void);

/* The host's wall clock, Date.now(), which keeps going while the host sleeps. */
double wasm_import(kernel, get_wall_msec)(void);

void wasm_import(kernel, get_stacktrace)(char *buf, size_t size);

enum wasm_user_memory {
	WASM_USER_MEMORY_NONE = 0,
	WASM_USER_MEMORY_SHARE = 1,
	WASM_USER_MEMORY_COPY = 2,
	WASM_USER_MEMORY_EXEC = 3,
	WASM_USER_MEMORY_BORROW = 4,
};

/* See asm/spawn.h. */
struct wasm_worker_wait;

/*
 * spawn_worker never blocks: the new worker may not start until another one
 * exits, so the kernel sleeps for the result instead, see
 * wasm_spawn_worker_wait(). WASM_USER_MEMORY_COPY and WASM_USER_MEMORY_EXEC
 * take a wait, and the others pass NULL.
 *
 * With WASM_USER_MEMORY_SHARE and WASM_USER_MEMORY_COPY, the new worker gets
 * a space with this space's memory, or a copy of it, and an empty table. It
 * holds the module that fills this space's table. For COPY, success means the
 * destination worker has completed its private snapshot; allocation failure is
 * -ENOMEM.
 *
 * WASM_USER_MEMORY_BORROW is SHARE for another process, which probably execs
 * soon: its worker also gets every module that the page holds.
 *
 * WASM_USER_MEMORY_EXEC spawns the successor of the calling worker, with the
 * new space that wait describes. Success means the successor has allocated
 * its memory, and is waiting for user_exec_handoff() before it calls fn(arg).
 * space_drop() ends a successor that never received the handoff.
 */
int wasm_import(kernel, spawn_worker)(void (*fn)(void *), void *arg,
				      char *name, size_t name_len,
				      enum wasm_user_memory user_memory,
				      struct wasm_worker_wait *wait);

void wasm_import(kernel, run_on_main)(void (*fn)(void *), void *arg);

/* The host's name for this worker, which no later worker gets. */
u32 wasm_import(kernel, worker_id)(void);
/*
 * Ends a worker from outside, whatever it is running, and completes the wait
 * once none of its code can run any more. That can take seconds, and WebKit
 * never ends a worker that loops in Wasm.
 */
void wasm_import(kernel, end_worker)(u32 worker, struct wasm_worker_wait *wait);

/* Drops a module that the page holds. */
void wasm_import(kernel, module_drop)(u32 handle);

/*
 * User code. The host holds modules, by the handles the kernel gives them, and
 * a space for each worker that runs user code: a memory, a function table, and
 * the module that fills the table. The kernel decides what goes where; see
 * chunk.c.
 */

/*
 * Says that the page holds a module: the host sets published to 1 and raises
 * irq.
 */
struct wasm_publish {
	u32 irq;
	u32 published;
};

/*
 * Compiles a module of size bytes, which come in order, in one call or more.
 * The last returns the result: 0, -ENOEXEC or -ENOMEM. This worker then holds
 * the module until its next compile or space_drop(). With publish, the page
 * holds it too, until module_drop().
 */
int wasm_import(user, compile)(u32 handle, const void *bytes, u32 offset,
			       u32 len, u32 size, struct wasm_publish *publish);
/* Whether this worker holds a module, for a space or in it. */
bool wasm_import(user, module_held)(u32 handle);

/*
 * Makes a new space for this worker to enter, with those of the modules that it
 * holds. Returns 0 or -ENOMEM.
 */
int wasm_import(user, space_new)(const u32 *handles, u32 nr, u32 minimum_pages,
				 u32 maximum_pages);
/* Replaces this worker's space with the new one. */
void wasm_import(user, space_enter)(void);
/* Drops the new space, or ends the successor that has it. */
void wasm_import(user, space_drop)(void);

/*
 * One import to offer a module. The kernel offers the same ones to every
 * module, and the host passes them on: a module gets those it asks for by
 * name, and fails to instantiate if one it asks for is missing.
 */
enum wasm_offer_kind {
	/* The kernel function in slot value of the kernel's table. */
	WASM_OFFER_FUNCTION,
	/* The space's own. */
	WASM_OFFER_MEMORY,
	WASM_OFFER_TABLE,
	/* A global that holds value. */
	WASM_OFFER_NUMBER,
	/* The space's own, by number: a mutable global, and an exception tag. */
	WASM_OFFER_GLOBAL,
	WASM_OFFER_TAG,
};

struct wasm_offer {
	const char *module, *name;
	u32 kind;
	u32 value;
};

/*
 * Instantiates a module in this worker's space, after growing the table to
 * hold table_size slots. Returns 0, -ENOENT if this worker does not hold the
 * module, -ENOEXEC or -ENOMEM.
 */
int wasm_import(user, instantiate)(u32 handle, u32 table_size,
				   const struct wasm_offer *offers, u32 nr);
/* Empties slots. */
void wasm_import(user, clear)(u32 slot, u32 slots);
/* Lets go of a module that this worker's space holds. */
void wasm_import(user, module_drop)(u32 handle);
/*
 * Calls a slot. Returns true if unwind() ended the call, so that the kernel
 * enters the space an exec in place put there.
 */
bool wasm_import(user, call)(uintptr_t slot, uintptr_t arg);
/* Abandons the user stack and returns from call() with true. */
void wasm_import(user, unwind)(void) __attribute__((noreturn));
/* Lets the exec successor run, then ends this worker. */
void wasm_import(user, exec_handoff)(void) __attribute__((noreturn));
/*
 * A signal handler escapes when it leaves through a wasm exception, such as
 * siglongjmp() or a C++ throw, instead of returning. The host holds the
 * exception and user.rethrow throws it once the delivering syscall has
 * returned through the kernel.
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
/*
 * One access to an aligned value of 1, 2 or 4 bytes, extended with zeros in
 * the kernel. They return 0 or -EFAULT.
 */
int wasm_import(user, put)(void __user *to, u32 value, u32 size);
int wasm_import(user, get)(u32 *value, const void __user *from, u32 size);
/* The size of this worker's user memory in 64 KiB pages, or 0 if it has none. */
u32 wasm_import(user, memory_size)(void);
int wasm_import(user, futex_atomic_op)(int *oldval, u32 __user *uaddr,
				       int op, int oparg);
int wasm_import(user, futex_atomic_cmpxchg)(u32 *oldval, u32 __user *uaddr,
					    u32 expected, u32 replacement);

#ifdef CONFIG_VIRTIO_WASM
void wasm_import(virtio, set_features)(u32 id, u64 features);

void wasm_import(virtio, setup)(u32 id, u32 config_irq, u8 *config,
				u32 config_len);
void wasm_import(virtio, reset)(u32 id, u32 *done);

void wasm_import(virtio, enable_vring)(u32 id, u32 index, u32 size,
				       dma_addr_t desc, u32 irq);
void wasm_import(virtio, disable_vring)(u32 id, u32 index);

void wasm_import(virtio, notify)(u32 id, u32 index);
#endif

#undef wasm_import

#endif
