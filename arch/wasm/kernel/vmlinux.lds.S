/* SPDX-License-Identifier: GPL-2.0 */
/*
 * This lays out linear memory, which holds data only. Functions live in the
 * module's code section and have no address, so the text patterns match nothing
 * and every text range is empty: is_kernel_text() is false for any address.
 */
#include <asm/cache.h>
#include <asm/thread_info.h>
#include <asm-generic/vmlinux.lds.h>

jiffies = jiffies_64;

SECTIONS
{
	/* Below is the stack that _start() runs on. */
	. = ALIGN(PAGE_SIZE);

	_stext = .;
	.text : {
		NOINSTR_TEXT
		SCHED_TEXT
		LOCK_TEXT
		KPROBES_TEXT
		ENTRY_TEXT
		IRQENTRY_TEXT
		SOFTIRQENTRY_TEXT
	}
	_etext = .;

	RO_DATA(PAGE_SIZE)

	_sdata = .;
	RW_DATA(L1_CACHE_BYTES, PAGE_SIZE, THREAD_SIZE)
	EXCEPTION_TABLE(4)
	_edata = .;

	. = ALIGN(PAGE_SIZE);
	__init_begin = .;
	INIT_TEXT_SECTION(PAGE_SIZE)
	INIT_DATA_SECTION(16)
	PERCPU_SECTION(L1_CACHE_BYTES)
	. = ALIGN(PAGE_SIZE);
	__init_end = .;

	BSS_SECTION(0, 0, 0)
	_end = .;

	/DISCARD/ : { *(.modinfo) }
	DISCARDS
}
