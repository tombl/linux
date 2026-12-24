#include <linux/clockchips.h>
#include <linux/clocksource.h>
#include <linux/cpuhotplug.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/kernel_stat.h>
#include <linux/sched/cputime.h>
#include <linux/sched/task_stack.h>
#include <linux/timekeeping.h>
#include <asm/irq.h>
#include <asm/irq_regs.h>
#include <asm/remote_vm.h>
#include <asm/wasm_imports.h>
#include <asm/param.h>
#include <asm/timex.h>
#include <asm/processor.h>

extern unsigned long loops_per_jiffy;
extern void wasm_set_timer_deadline(u64 deadline_ns);

static int timer_irq;
void calibrate_delay(void)
{
	loops_per_jiffy = 1000000000 / HZ;
}

void __delay(unsigned long cycles)
{
	static int zero = 0;
	int ret = __builtin_wasm_memory_atomic_wait32(&zero, 0, cycles);
	BUG_ON(ret != 2); // 2 means timeout
}

void __udelay(unsigned long usecs)
{
	__delay(usecs * 1000);
}
void __ndelay(unsigned long nsecs)
{
	__delay(nsecs);
}
void __const_udelay(unsigned long xloops)
{
	__delay(xloops / 0x10c7ul); /* 2**32 / 1000000 (rounded up) */
}

unsigned long long sched_clock(void)
{
	static u64 origin = 0;
	if (!origin)
		origin = wasm_kernel_get_now_nsec();
	return wasm_kernel_get_now_nsec() - origin;
}

static u64 clock_read(struct clocksource *cs)
{
	return sched_clock();
}

static struct clocksource clocksource = {
	.name = "wasm",
	.rating = 499,
	.read = clock_read,
	.flags = CLOCK_SOURCE_IS_CONTINUOUS,
	.mask = CLOCKSOURCE_MASK(64),
};

void read_persistent_clock64(struct timespec64 *ts)
{
	*ts = ns_to_timespec64(wasm_kernel_get_now_nsec());
}

static DEFINE_PER_CPU(struct clock_event_device, clockevent);
static DEFINE_PER_CPU(seqcount_t, tick_seq);
static DEFINE_PER_CPU(bool, in_tick);

/* A remote renice can change which bucket the next tick will charge. */
struct user_sample {
	raw_spinlock_t lock;
	u64 raw_user;
	u64 user, nice;
};

static DEFINE_PER_CPU(struct user_sample, user_samples) = {
	.lock = __RAW_SPIN_LOCK_UNLOCKED(user_samples.lock),
};

/*
 * A running task takes timer interrupts only as it enters or leaves the
 * kernel, so one interrupt can stand for many ticks. The tick handler charges
 * the task for one of them. Charge it for the rest here, or a program that
 * computes for a second between two syscalls would seem to use 10 ms.
 */
static u64 missed_ticks(struct clock_event_device *evt)
{
	/* the tick is due at the first multiple of its period from here */
	ktime_t next = READ_ONCE(evt->next_event);
	u64 tick = roundup_u64(ktime_to_ns(next), TICK_NSEC);
	u64 now = ktime_get_ns();

	if (next == KTIME_MAX || now < tick + TICK_NSEC)
		return 0;
	return div_u64(now - tick, TICK_NSEC) * TICK_NSEC;
}

/*
 * A CPU in userspace belongs to its worker until the next kernel entry.
 * Include exactly the ticks that entry would charge, in the snapshot only.
 * Retry if the interrupt charged them or advanced next_event under us.
 */
static u64 pending_user_time(struct task_struct *p, int cpu)
{
	u64 pending;

	if (cpu == raw_smp_processor_id() || !p || is_idle_task(p) ||
	    READ_ONCE(per_cpu(in_tick, cpu)) || p != get_current_task_on(cpu) ||
	    !try_get_task_stack(p))
		return 0;
	pending = missed_ticks(per_cpu_ptr(&clockevent, cpu));
	if (!READ_ONCE(task_pt_regs(p)->user_mode))
		pending = 0;
	put_task_stack(p);
	return pending;
}

bool wasm_task_cputime(struct task_struct *p, u64 *utime, u64 *stime)
{
	int cpu = task_cpu(p);
	seqcount_t *seq = per_cpu_ptr(&tick_seq, cpu);
	unsigned int start;
	u64 pending;

	do {
		start = read_seqcount_begin(seq);
		*utime = READ_ONCE(p->utime);
		*stime = READ_ONCE(p->stime);
		pending = pending_user_time(p, cpu);
	} while (read_seqcount_retry(seq, start));

	*utime += pending;
	return pending != 0;
}

/*
 * Attribute only the increase since the last sample. If renice moved
 * some already visible ticks between user and nice, leave those ticks
 * where they were and apply the new split to subsequent increases.
 */
static void split_user_time(struct kernel_cpustat *dst, int cpu)
{
	struct user_sample *s = per_cpu_ptr(&user_samples, cpu);
	u64 *user = &dst->cpustat[CPUTIME_USER];
	u64 *nice = &dst->cpustat[CPUTIME_NICE];
	u64 total = *user + *nice;

	guard(raw_spinlock_irqsave)(&s->lock);
	if (total >= s->user + s->nice) {
		u64 delta = total - s->user - s->nice;

		s->user += clamp_t(s64, *user - s->raw_user, 0, delta);
		s->nice = total - s->user;
		s->raw_user = *user;
	}
	*user = s->user;
	*nice = s->nice;
}

void kcpustat_cpu_fetch(struct kernel_cpustat *dst, int cpu)
{
	seqcount_t *seq = per_cpu_ptr(&tick_seq, cpu);
	unsigned int start;
	struct task_struct *p;
	u64 pending;

	guard(rcu)();
	do {
		start = read_seqcount_begin(seq);
		kcpustat_cpu_fetch_default(dst, cpu);
		p = get_current_task_on(cpu);
		pending = pending_user_time(p, cpu);
		if (pending) {
			int index = task_nice(p) > 0 ? CPUTIME_NICE : CPUTIME_USER;

			dst->cpustat[index] += pending;
		}
	} while (read_seqcount_retry(seq, start));

	split_user_time(dst, cpu);
}

static void account_missed_ticks(struct clock_event_device *evt)
{
	u64 missed = missed_ticks(evt);

	if (is_idle_task(current) || !missed)
		return;
	if (user_mode(get_irq_regs()))
		account_user_time(current, missed);
	else
		account_system_time(current, HARDIRQ_OFFSET, missed);
}

static irqreturn_t timer_interrupt(int irq, void *dev)
{
	struct clock_event_device *evt = this_cpu_ptr(&clockevent);

	/* Don't make a reader spin across arbitrary timer callbacks. */
	write_seqcount_begin(this_cpu_ptr(&tick_seq));
	__this_cpu_write(in_tick, true);
	account_missed_ticks(evt);
	write_seqcount_end(this_cpu_ptr(&tick_seq));
	wasm_account_user_memory();
	if (evt->event_handler)
		evt->event_handler(evt);
	__this_cpu_write(in_tick, false);

	return IRQ_HANDLED;
}

static int timer_set_next_event(unsigned long delta,
				struct clock_event_device *evt)
{
	u64 now = wasm_kernel_get_now_nsec();
	u64 deadline = now + delta;
	wasm_set_timer_deadline(deadline);
	return 0;
}

static int timer_set_oneshot(struct clock_event_device *evt)
{
	return 0;
}

static int wasm_timer_shutdown(struct clock_event_device *evt)
{
	wasm_set_timer_deadline(0);
	return 0;
}

static int timer_starting_cpu(unsigned int cpu)
{
	struct clock_event_device *evt = this_cpu_ptr(&clockevent);

	seqcount_init(per_cpu_ptr(&tick_seq, cpu));
	evt->name = "wasm-timer";
	evt->features = CLOCK_EVT_FEAT_ONESHOT;
	evt->rating = 300;
	evt->set_next_event = timer_set_next_event;
	evt->set_state_oneshot = timer_set_oneshot;
	evt->set_state_shutdown = wasm_timer_shutdown;
	evt->cpumask = cpumask_of(cpu);
	evt->irq = timer_irq;

	clockevents_config_and_register(evt, NSEC_PER_SEC, 1000, LONG_MAX);

	return 0;
}

void __init time_init(void)
{
	int ret;

	if (clocksource_register_khz(&clocksource, 1000 * 1000))
		panic("unable to register clocksource\n");

	timer_irq = irq_create_mapping(NULL, TIMER_IRQ);
	if (!timer_irq)
		panic("unable to create IRQ mapping for timer\n");

	if (request_irq(timer_irq, timer_interrupt, IRQF_TIMER, "timer", NULL))
		panic("unable to request timer IRQ\n");

	ret = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "wasm/timer:online",
				timer_starting_cpu, NULL);
	if (ret < 0)
		panic("unable to setup CPU hotplug state\n");

	wasm_timer_thread_start();
}
