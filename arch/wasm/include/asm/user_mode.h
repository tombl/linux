/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_USER_MODE_H
#define _WASM_USER_MODE_H

/* Bracket every interval in which a worker can hold a translated pointer. */
void wasm_enter_user(void);
void wasm_leave_user(void);

#endif
