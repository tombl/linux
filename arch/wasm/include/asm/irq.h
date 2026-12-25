#ifndef _WASM_IRQ_H
#define _WASM_IRQ_H

#include <linux/types.h>

#define IPI_IRQ 1
#define TIMER_IRQ 2
#define FIRST_EXT_IRQ 3
/*
 * Each virtio device takes an irq for config changes and one per queue, so
 * this bounds how many devices a machine can have, about 500 disks. The
 * pending bitmap in irq.c covers at most 64 * 64.
 */
#define NR_IRQS 1024

int wasm_alloc_irq(void);
void wasm_irq_prefer_idle_cpu(unsigned int irq);
void wasm_free_irq(int irq);
u64 wasm_get_timer_deadline(int cpu);
void wasm_timer_check(void);
void wasm_timer_poll(void);

/*
 * The watchdog marks a deadline this long before it expires, so that a busy cpu
 * is already reading the clock on each kernel entry when the deadline passes,
 * even if the watchdog wakes up late.
 */
#define TIMER_DUE_LEAD_NS	(500 * NSEC_PER_USEC)

u64 wasm_mark_timer_due(int cpu, u64 now);

#include <asm-generic/irq.h>

#endif
