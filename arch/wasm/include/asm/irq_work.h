/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_WASM_IRQ_WORK_H
#define _ASM_WASM_IRQ_WORK_H

/* arch_irq_work_raise() sends this cpu an IPI, which SMP kernels have. */
static inline bool arch_irq_work_has_interrupt(void)
{
	return IS_ENABLED(CONFIG_SMP);
}

#endif /* _ASM_WASM_IRQ_WORK_H */
