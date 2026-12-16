/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_WASM_TOPOLOGY_H
#define _ASM_WASM_TOPOLOGY_H

#include <asm-generic/topology.h>

/*
 * A vCPU is a host thread (a Web Worker) that the host schedules onto any of
 * its cores, so the guest can observe no cache hierarchy. Describe the one
 * thing that holds: every vCPU shares the same memory and none is closer to
 * one vCPU than another. A single MC (shared LLC) level lets the scheduler
 * look for an idle vCPU on wakeup across the whole machine, and makes the
 * workqueue's default cache affinity scope one pod, rather than one pod (and
 * so one set of unbound worker pools) per vCPU.
 */
#ifdef CONFIG_SCHED_MC
#define cpu_coregroup_mask(cpu)	((void)(cpu), cpu_possible_mask)
#endif

#endif /* _ASM_WASM_TOPOLOGY_H */
