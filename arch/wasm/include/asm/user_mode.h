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

unsigned long wasm_user_tlb(void);

/* Bracket every interval in which a worker can hold a translated pointer. */
void wasm_enter_user(void);
void wasm_leave_user(void);

#endif
