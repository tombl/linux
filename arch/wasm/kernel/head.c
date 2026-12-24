#include <asm/page.h>
#include <linux/percpu.h>

/*
 * The per-cpu section has to start on a page boundary. There is no linker
 * script to say so, but wasm-ld aligns a section to the most aligned variable
 * in it. This one takes no space, and scripts/head-object-list.txt has it
 * linked first, so that nothing before it needs padding.
 */
static char percpu_page_aligned_start[0] __used __aligned(PAGE_SIZE)
	__section(PER_CPU_BASE_SECTION);
