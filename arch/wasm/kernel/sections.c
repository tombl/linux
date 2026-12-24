#define __con_initcall_start __xxx_con_initcall_start
#define __con_initcall_end __xxx_con_initcall_end

#include <linux/memblock.h>
#include <linux/of_fdt.h>

#undef __con_initcall_start
#undef __con_initcall_end

char __init_begin[0], __init_end[0];
char __start___ex_table, __stop___ex_table;
char __sched_text_start, __sched_text_end;
char __cpuidle_text_start, __cpuidle_text_end;
char __lock_text_start, __lock_text_end;
char _etext[0], _einittext[0], _end[0];

#define INITCALL_LEVEL(n)						\
	initcall_entry_t *__initcall##n##_start, *__initcall##n##_end;

INITCALL_LEVEL(early)
INITCALL_LEVEL(0) INITCALL_LEVEL(0s)
INITCALL_LEVEL(1) INITCALL_LEVEL(1s)
INITCALL_LEVEL(2) INITCALL_LEVEL(2s)
INITCALL_LEVEL(3) INITCALL_LEVEL(3s)
INITCALL_LEVEL(4) INITCALL_LEVEL(4s)
INITCALL_LEVEL(5) INITCALL_LEVEL(5s)
INITCALL_LEVEL(rootfs)
INITCALL_LEVEL(6) INITCALL_LEVEL(6s)
INITCALL_LEVEL(7) INITCALL_LEVEL(7s)

#undef INITCALL_LEVEL

initcall_entry_t *__con_initcall_start, *__con_initcall_end;
const struct kernel_param *__start___param, *__stop___param;
const struct module_version_attribute *__start___modver, *__stop___modver;
const void *__start_notes, *__stop_notes;
void *__start_builtin_fw, *__end_builtin_fw;
void *__per_cpu_load, *__per_cpu_start, *__per_cpu_end;
const struct obs_kernel_param *__setup_start, *__setup_end;
void *__start_once, *__end_once;
void *__wasm_rodata_start, *__wasm_rodata_end;

void __init init_sections(unsigned long node)
{
	const __be32 *prop;
	u64 base, _;
	int len;

#define SECTION(name, start, size, end)                             \
	prop = of_get_flat_dt_prop(node, name, &len);               \
	if (prop) {                                                 \
		base = dt_mem_next_cell(dt_root_addr_cells, &prop); \
		size = dt_mem_next_cell(dt_root_size_cells, &prop); \
		start = (void *)base;                               \
		end = (void *)(base + size);                        \
	} else {                                                    \
		start = 0;                                          \
		size = 0;                                           \
		end = 0;                                            \
	}

	/* Keep in sync with %keep in arch/wasm/scripts/sections.pl. */

#define INITCALL_LEVEL(n) \
	SECTION(".initcall" #n ".init", __initcall##n##_start, _, \
		__initcall##n##_end)

	INITCALL_LEVEL(early)
	INITCALL_LEVEL(0) INITCALL_LEVEL(0s)
	INITCALL_LEVEL(1) INITCALL_LEVEL(1s)
	INITCALL_LEVEL(2) INITCALL_LEVEL(2s)
	INITCALL_LEVEL(3) INITCALL_LEVEL(3s)
	INITCALL_LEVEL(4) INITCALL_LEVEL(4s)
	INITCALL_LEVEL(5) INITCALL_LEVEL(5s)
	INITCALL_LEVEL(rootfs)
	INITCALL_LEVEL(6) INITCALL_LEVEL(6s)
	INITCALL_LEVEL(7) INITCALL_LEVEL(7s)

#undef INITCALL_LEVEL

	SECTION("__param",		__start___param,	_,	__stop___param);
	SECTION("__modver",		__start___modver,	_,	__stop___modver);
	SECTION(".note.Linux",		__start_notes,		_,	__stop_notes);
	SECTION(".builtin_fw",		__start_builtin_fw,	_,	__end_builtin_fw);
	SECTION(".con_initcall.init",	__con_initcall_start,	_,	__con_initcall_end);
	SECTION(".init.setup",		__setup_start,		_,	__setup_end);
	SECTION(".data.once",		__start_once,		_,	__end_once);
	SECTION(".rodata",		__wasm_rodata_start,	_,	__wasm_rodata_end);
	SECTION(".data..percpu",	__per_cpu_start,	_,	__per_cpu_end);

	/* pcpu_embed_first_chunk() copies the initial values from here. */
	__per_cpu_load = __per_cpu_start;
}
