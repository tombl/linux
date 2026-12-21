/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_USER_MODE_H
#define _WASM_USER_MODE_H

/* Accessed only by the running task. A restrictive PTE change revokes
 * the translations before that task can start another user interval.
 * This layout is shared with the Wasm rewriter via user_tlb_v2.
 */
struct wasm_user_tlb {
	struct {
		unsigned int read_tag, read_delta;
		unsigned int write_tag, write_delta;
	} primary[256];
	struct {
		unsigned int read, write;
	} victim[512];
};

/* Kernel exports bound directly to imports in transformed modules. */
struct siginfo;
long wasm_syscall(long nr, unsigned long arg0, unsigned long arg1,
		  unsigned long arg2, unsigned long arg3, unsigned long arg4,
		  unsigned long arg5);
unsigned long wasm_get_thread_area(void);
int wasm_copy_active_siginfo(struct siginfo __user *to);
void wasm_clear_active_siginfo(void);
unsigned long wasm_user_tlb(void);
unsigned long wasm_user_pgd(void);
unsigned long wasm_fault(unsigned long addr, int write);
void wasm_user_poll(void);

void wasm_finish_handler_escape(void);

/* Bracket every interval in which a worker can hold a translated pointer. */
void wasm_enter_user(void);
void wasm_leave_user(void);

#endif
