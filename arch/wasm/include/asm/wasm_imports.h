#ifndef _WASM_WASM_IMPORTS_H
#define _WASM_WASM_IMPORTS_H

#include <linux/types.h>

#define wasm_import(ns, name)                                   \
	__attribute__((import_module(#ns), import_name(#name))) \
	wasm_##ns##_##name

size_t wasm_import(boot, get_devicetree)(char *buf, size_t size);
int wasm_import(boot, get_initramfs)(char *buf, size_t size);

void wasm_import(kernel, breakpoint)(void);
void wasm_import(kernel, halt_worker)(void);

/* Whole-machine lifecycle event. Values are part of the guest/host ABI. */
enum wasm_machine_termination_reason {
	WASM_MACHINE_TERMINATION_CLEAN = 0,
	WASM_MACHINE_TERMINATION_PANIC = 1,
};

void wasm_import(kernel, terminate_machine)(
	enum wasm_machine_termination_reason reason);

void wasm_import(kernel, boot_console_write)(const char *msg, size_t len);
void wasm_import(kernel, boot_console_close)(void);

void *wasm_import(kernel, return_address)(int level);

/* Unix time in nanoseconds, monotonically advancing during the host session. */
unsigned long long wasm_import(kernel, get_now_nsec)(void);

void wasm_import(kernel, get_stacktrace)(char *buf, size_t size);

enum wasm_user_memory {
	WASM_USER_MEMORY_NONE = 0,
	WASM_USER_MEMORY_SHARE = 1,
};

/* A user worker inherits the compiled module and binds the child's PGD. */
int wasm_import(kernel, spawn_worker)(void (*fn)(void *), void *arg,
				      char *name, size_t name_len,
				      enum wasm_user_memory user_memory);

void wasm_import(kernel, run_on_main)(void (*fn)(void *), void *arg);

int wasm_import(user, compile_begin)(u32 len);
int wasm_import(user, compile_write)(u8 *bytes, u32 offset, u32 len);
/* Returns the initial user image size in pages, or a negative errno. */
int wasm_import(user, compile_end)(void);
void wasm_import(user, compile_abort)(void);
int wasm_import(user, publish)(const char *symbol, u32 len);
/* Instantiate the transformed module without running its initializer. */
int wasm_import(user, prepare_flat)(unsigned long ptes);
void wasm_import(user, exec_instantiate)(void);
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
