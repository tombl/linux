/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_REMOTE_VM_H
#define _WASM_REMOTE_VM_H

/*
 * Gives other tasks access to current's mm, whose memory this worker hosts,
 * before the mm's first user code runs.
 */
void wasm_share_memory(void);

#endif
