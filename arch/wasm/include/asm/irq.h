#ifndef _WASM_IRQ_H
#define _WASM_IRQ_H

#include <linux/atomic.h>
#include <linux/types.h>

#define IPI_IRQ 1
#define TIMER_IRQ 2
#define FIRST_EXT_IRQ 3
#define NR_IRQS 256

int wasm_alloc_irq(void);
void wasm_irq_prefer_idle_cpu(unsigned int irq);
void wasm_free_irq(int irq);
u64 wasm_get_timer_deadline(int cpu);
void wasm_timer_check(void);

/* How many cpus are not asleep in arch_cpu_idle(). */
extern atomic_t wasm_busy_cpus;

#include <asm-generic/irq.h>

#endif
