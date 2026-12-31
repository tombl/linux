#include <asm/globals.h>
#include <asm/smp.h>
#include <asm/timex.h>
#include <linux/cpu.h>
#include <linux/bitops.h>
#include <linux/hardirq.h>
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/processor.h>
#include <linux/sched.h>

/*
 * Two-level pending bitmap. A wasm atomic wait can only watch a single
 * address, so idle waits on the summary word; bit w of the summary means
 * words[w] has pending irqs.
 */
struct pending_irqs {
	atomic64_t summary;
	atomic64_t words[NR_IRQS / 64];
};
static_assert(NR_IRQS % 64 == 0 && NR_IRQS / 64 <= 64);

static DEFINE_PER_CPU(unsigned long, irqflags);
static DEFINE_PER_CPU(struct pending_irqs, irq_pending);
/* irqs that found no idle cpu, for the first cpu that can take them */
static struct pending_irqs irq_unclaimed;

/*
 * The clockevent deadline of each cpu, in host nanoseconds, or 0 when none is
 * armed. TIMER_DUE is a hint that the deadline is due or close, see
 * wasm_timer_check().
 */
#define TIMER_DUE	BIT_ULL(63)
static DEFINE_PER_CPU(atomic64_t, timer_deadline_ns);

/* delivery target per hwirq, maintained by wasm_irq_set_affinity */
static u32 irq_target[NR_IRQS];
/* hwirqs that trigger_irq() moves off a busy target, see below */
static DECLARE_BITMAP(irq_prefer_idle, NR_IRQS);

/* set the pending bit, then the summary bit: consumers read in reverse */
static void pend_irq(struct pending_irqs *pending, irq_hw_number_t irq)
{
	atomic64_or(BIT_ULL(irq % 64), &pending->words[irq / 64]);
	atomic64_or(BIT_ULL(irq / 64), &pending->summary);
}

/* false if a cpu has taken the irq already */
static bool unpend_irq(struct pending_irqs *pending, irq_hw_number_t irq)
{
	u64 bit = BIT_ULL(irq % 64);

	return atomic64_fetch_andnot(bit, &pending->words[irq / 64]) & bit;
}

/*
 * The timer thread marks a deadline TIMER_DUE this long before it expires, so
 * that a busy cpu is already reading the clock on each kernel entry when the
 * deadline passes, even if the thread wakes up late.
 */
#define TIMER_DUE_LEAD_NS	(500 * NSEC_PER_USEC)

/* Bumped on every new deadline; the timer thread sleeps on it. */
static atomic_t timer_seq;
/* The earliest deadline the timer thread is sleeping for. */
static atomic64_t timer_wake = ATOMIC64_INIT(U64_MAX);
/* Until the timer thread runs, every deadline is marked TIMER_DUE. */
static bool timer_thread_ready;

void wasm_set_timer_deadline(u64 deadline_ns)
{
	if (!deadline_ns) {
		atomic64_set(this_cpu_ptr(&timer_deadline_ns), 0);
		return;
	}

	atomic64_set(this_cpu_ptr(&timer_deadline_ns),
		     deadline_ns |
			     (smp_load_acquire(&timer_thread_ready) ? 0 : TIMER_DUE));

	/*
	 * The bump makes a timer thread that has not slept yet scan again; the
	 * notify wakes one sleeping past the new deadline.
	 */
	atomic_inc(&timer_seq);
	if (deadline_ns < atomic64_read(&timer_wake))
		__builtin_wasm_memory_atomic_notify(&timer_seq.counter, 1);
}

u64 wasm_get_timer_deadline(void)
{
	return atomic64_read(this_cpu_ptr(&timer_deadline_ns)) & ~TIMER_DUE;
}

void __cpuidle arch_cpu_idle(void)
{
	struct pending_irqs *pending = this_cpu_ptr(&irq_pending);
	u64 deadline = wasm_get_timer_deadline();
	u64 now;
	s64 timeout_ns;
	int ret;

	if (deadline == 0) {
		timeout_ns = -1; // forever
	} else {
		now = wasm_kernel_get_now_nsec();
		if ((s64)(deadline - now) <= 0) {
			atomic64_set(this_cpu_ptr(&timer_deadline_ns), 0);
			pend_irq(pending, TIMER_IRQ);
			raw_local_irq_enable();
			return;
		}
		timeout_ns = deadline - now;
	}

	/*
	 * trigger_irq() leaves an irq unclaimed, then looks for an idle cpu. This
	 * cpu became idle, then looks for an irq, so one of them sees the other.
	 */
	smp_mb();
	if (atomic64_read(&irq_unclaimed.summary)) {
		raw_local_irq_enable();
		return;
	}

	ret = __builtin_wasm_memory_atomic_wait64(&pending->summary.counter, 0,
						  timeout_ns);

	if (ret == 2 /* timeout reached */) {
		atomic64_set(this_cpu_ptr(&timer_deadline_ns), 0);
		pend_irq(pending, TIMER_IRQ);
	}

	raw_local_irq_enable();
}

/*
 * Raise TIMER_IRQ if this cpu's deadline has passed. Restoring the (enabled)
 * irq state then runs hrtimer_interrupt, which expires the timer and, for
 * example, makes a SIGALRM pending so that it is delivered on the way back to
 * user space.
 */
void wasm_timer_poll(void)
{
	atomic64_t *timer = this_cpu_ptr(&timer_deadline_ns);
	unsigned long flags;
	u64 deadline;

	local_irq_save(flags);
	deadline = atomic64_read(timer) & ~TIMER_DUE;
	if (deadline &&
	    (s64)(wasm_kernel_get_now_nsec() - deadline) >= 0) {
		atomic64_set(timer, 0);
		pend_irq(this_cpu_ptr(&irq_pending), TIMER_IRQ);
	}
	local_irq_restore(flags);
}

/*
 * A running task never enters arch_cpu_idle, so the per-cpu deadline armed by
 * the clockevent's set_next_event would only be noticed once the cpu next goes
 * idle. That starves timers for a busy task: setitimer()/alarm() and per-process
 * posix timers program an hrtimer whose expiry raises SIGALRM, but with nothing
 * polling the deadline the hrtimer never fires while the task keeps running (or
 * spins in a tight syscall loop), so the signal is never delivered.
 *
 * So every entry to the kernel from user mode polls the deadline. Reading the
 * host clock is a large part of the cost of a cheap syscall, though, so only a
 * deadline marked TIMER_DUE is polled: the timer thread marks each one shortly
 * before it expires. Cooperative-only: a task that never re-enters the kernel
 * still cannot be preempted.
 */
void wasm_timer_check(void)
{
	/* wasm has no asynchronous interrupts, so this task stays on this cpu */
	if (atomic64_read(raw_cpu_ptr(&timer_deadline_ns)) & TIMER_DUE)
		wasm_timer_poll();
}

static void noinline_for_stack timer_thread_loop(void)
{
	/* no cpu: a fresh instance would otherwise claim cpu 0 */
	set_current_cpu(-2);
	smp_store_release(&timer_thread_ready, true);

	for (;;) {
		int seq = atomic_read(&timer_seq);
		u64 now = wasm_kernel_get_now_nsec();
		u64 wake = U64_MAX;
		s64 timeout_ns = -1;
		int cpu;

		for_each_possible_cpu(cpu) {
			atomic64_t *timer = per_cpu_ptr(&timer_deadline_ns, cpu);
			u64 deadline = atomic64_read(timer);

			if (!deadline || deadline & TIMER_DUE)
				continue;
			if ((s64)(deadline - TIMER_DUE_LEAD_NS - now) <= 0)
				/* fails if the cpu armed a new deadline meanwhile */
				atomic64_cmpxchg(timer, deadline,
						 deadline | TIMER_DUE);
			else
				wake = min(wake, deadline);
		}

		atomic64_set(&timer_wake, wake);
		if (wake != U64_MAX)
			timeout_ns = wake - TIMER_DUE_LEAD_NS - now;
		__builtin_wasm_memory_atomic_wait32(&timer_seq.counter, seq,
						    timeout_ns);
	}
}

static u8 timer_thread_stack[1024] __aligned(16);

/*
 * The timer thread is a worker of its own that belongs to no cpu: it touches
 * only the deadlines, so it needs no current task and only a small stack.
 */
static void timer_thread(void *unused)
{
	set_stack_pointer(timer_thread_stack + sizeof(timer_thread_stack));
	timer_thread_loop();
}

void __init wasm_timer_thread_start(void)
{
	if (wasm_kernel_spawn_worker(timer_thread, NULL, "timer",
				     sizeof("timer") - 1,
				     WASM_USER_MEMORY_NONE, NULL))
		pr_warn("no timer thread: busy cpus poll the clock on every syscall\n");
}

/*
 * cpu_relax() is the "about to re-test a condition" hint. wasm has no pause
 * instruction, so it waits on the irq summary instead: an interrupt wakes it
 * the moment one arrives (trigger_irq_for_cpu() notifies the summary), and
 * the timeout bounds conditions that change without an interrupt, like a
 * lock handoff. Sleeping keeps a spinning worker from pegging a core.
 */
#define CPU_RELAX_TIMEOUT_NS	(100 * 1000)

void cpu_relax(void)
{
	unsigned long flags;
	struct pending_irqs *pending;
	local_irq_save(flags);
	pending = this_cpu_ptr(&irq_pending);
	__builtin_wasm_memory_atomic_wait64(&pending->summary.counter, 0,
					    CPU_RELAX_TIMEOUT_NS);
	local_irq_restore(flags);
}

static void run_irq(irq_hw_number_t hwirq)
{
	static struct pt_regs dummy;
	unsigned long flags;
	struct pt_regs *old_regs = set_irq_regs((struct pt_regs *)&dummy);

	/* interrupt handlers need to run with interrupts disabled */
	local_irq_save(flags);
	irq_enter();
	generic_handle_domain_irq(NULL, hwirq);
	irq_exit();
	set_irq_regs(old_regs);
	local_irq_restore(flags);
}

unsigned long arch_local_save_flags(void)
{
	return __this_cpu_read(irqflags);
}

static void run_pending(struct pending_irqs *p)
{
	u64 summary = atomic64_xchg(&p->summary, 0);

	while (summary) {
		int word = __ffs64(summary);
		u64 pending = atomic64_xchg(&p->words[word], 0);

		summary &= summary - 1;

		while (pending) {
			int bit = __ffs64(pending);

			pending &= pending - 1;
			run_irq(word * 64 + bit);
		}
	}
}

static void run_irqs(void)
{
	run_pending(this_cpu_ptr(&irq_pending));
	if (atomic64_read(&irq_unclaimed.summary))
		run_pending(&irq_unclaimed);
}

__attribute__((export_name("trigger_irq_for_cpu"))) void
trigger_irq_for_cpu(unsigned int cpu, irq_hw_number_t irq)
{
	struct pending_irqs *pending = per_cpu_ptr(&irq_pending, cpu);

	pend_irq(pending, irq);

	__builtin_wasm_memory_atomic_notify((void *)&pending->summary.counter,
					    /* at most, wake up: */ 1);
}

/*
 * The kernel never preempts user code, so a cpu running it takes an irq only
 * at its next kernel entry, which a compute-bound process can put off for
 * seconds. An irq that any cpu can serve goes to an idle cpu instead of a busy
 * target. With none idle, some may still be in the kernel, about to go idle or
 * to run something else, so the irq is left to the first cpu that enables irqs
 * or goes idle rather than to one that may be computing.
 */
void wasm_irq_prefer_idle_cpu(unsigned int irq)
{
	set_bit(irq, irq_prefer_idle);
}

/* An idle cpu, the target if it is one, or -1. */
static int find_idle_cpu(unsigned int target)
{
	unsigned int cpu;

	for_each_online_cpu_wrap(cpu, target) {
		if (idle_cpu(cpu))
			return cpu;
	}
	return -1;
}

__attribute__((export_name("trigger_irq"))) void
trigger_irq(irq_hw_number_t irq)
{
	int cpu = READ_ONCE(irq_target[irq]);

	if (IS_ENABLED(CONFIG_SMP) && test_bit(irq, irq_prefer_idle)) {
		unsigned int target = cpu;

		cpu = find_idle_cpu(target);
		if (cpu < 0) {
			pend_irq(&irq_unclaimed, irq);
			/* pairs with arch_cpu_idle() */
			smp_mb();
			cpu = find_idle_cpu(target);
			if (cpu < 0 || !unpend_irq(&irq_unclaimed, irq))
				return;
		}
	}
	trigger_irq_for_cpu(cpu, irq);
}

void arch_local_irq_restore(unsigned long flags)
{
	if (flags == ARCH_IRQ_ENABLED && !in_interrupt())
		run_irqs();
	__this_cpu_write(irqflags, flags);
}

#ifdef CONFIG_SMP
static int wasm_irq_set_affinity(struct irq_data *data,
				 const struct cpumask *dest, bool force)
{
	unsigned int cpu;

	if (force)
		cpu = cpumask_first_and(dest, cpu_online_mask);
	else
		cpu = cpumask_any_and_distribute(dest, cpu_online_mask);

	if (cpu >= nr_cpu_ids)
		return -EINVAL;

	WRITE_ONCE(irq_target[data->hwirq], cpu);
	irq_data_update_effective_affinity(data, cpumask_of(cpu));

	return IRQ_SET_MASK_OK;
}
#endif

static void wasm_irq_noop(struct irq_data *data)
{
}

static int wasm_irq_retrigger(struct irq_data *data)
{
	trigger_irq(data->hwirq);
	return 1;
}

static struct irq_chip wasm_irq_chip = {
	.name = "wasm",
	/* pending bits are latched per-cpu; there is nothing to ack or mask */
	.irq_ack = wasm_irq_noop,
	.irq_mask = wasm_irq_noop,
	.irq_unmask = wasm_irq_noop,
	.irq_retrigger = wasm_irq_retrigger,
#ifdef CONFIG_SMP
	.irq_set_affinity = wasm_irq_set_affinity,
#endif
};

static int wasm_irq_map(struct irq_domain *d, unsigned int irq,
			irq_hw_number_t hw)
{
	if (hw < FIRST_EXT_IRQ) {
		/* IPI and timer fire on the cpu that handles them */
		irq_set_chip_and_handler(irq, &dummy_irq_chip,
					 handle_percpu_irq);
	} else {
		irq_set_chip_and_handler(irq, &wasm_irq_chip, handle_edge_irq);
	}

	return 0;
}

static const struct irq_domain_ops wasm_irq_ops = {
	.xlate = irq_domain_xlate_onecell,
	.map = wasm_irq_map,
};

void __init init_IRQ(void)
{
	struct irq_domain *root_domain;

	root_domain = irq_domain_add_linear(NULL, NR_IRQS, &wasm_irq_ops, NULL);
	if (!root_domain)
		panic("root irq domain not available\n");

	irq_set_default_domain(root_domain);

#ifdef CONFIG_SMP
	irq_create_mapping(root_domain, IPI_IRQ);
	setup_smp_ipi();
#endif

	pr_info("IRQs enabled\n");
}

static DECLARE_BITMAP(irqalloc, NR_IRQS);
// TODO: wrap request_irq and free_irq instead expecting the caller to call these then them
int wasm_alloc_irq(void)
{
	for (int i = FIRST_EXT_IRQ; i < NR_IRQS; i++) {
		if (!test_and_set_bit(i, irqalloc))
			return irq_create_mapping(NULL, i);
	}
	return -ENOSPC;
}
void wasm_free_irq(int irq)
{
	WARN(!test_and_clear_bit(irq, irqalloc),
	     "irq %d not allocated. double free?\n", irq);
}
