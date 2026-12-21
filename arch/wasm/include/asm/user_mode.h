/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_USER_MODE_H
#define _WASM_USER_MODE_H

/* One read and one write translation per slot. Only the task's worker
 * accesses these words. See the probe in the host's Wasm transformer.
 */
struct wasm_user_tlb {
	struct {
		unsigned int read, write;
	} slot[1024];
};

/* Bracket every interval in which a worker can hold a translated pointer. */
unsigned long wasm_user_tlb(void);
void wasm_enter_user(void);
void wasm_leave_user(void);

#endif
