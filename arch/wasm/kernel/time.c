#include <linux/clockchips.h>
#include <linux/clocksource.h>
#include <linux/cpuhotplug.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/kernel_stat.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <asm/irq.h>
#include <asm/irq_regs.h>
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
	/* it counts nanoseconds */
	.mult = 1 << 23,
	.shift = 23,
};

/*
 * Without this the kernel counts ticks until late in boot. It takes few timer
 * interrupts by then, so the wall clock would start behind by most of the
 * time that boot took.
 */
struct clocksource *__init clocksource_default_clock(void)
{
	return &clocksource;
}

void read_persistent_clock64(struct timespec64 *ts)
{
	*ts = ns_to_timespec64(wasm_kernel_get_now_nsec());
}

static DEFINE_PER_CPU(struct clock_event_device, clockevent);

/*
 * A running task takes timer interrupts only as it enters or leaves the
 * kernel, so one interrupt can stand for many ticks. The tick handler charges
 * the task for one of them. Charge it for the rest here, or a program that
 * computes for a second between two syscalls would seem to use 10 ms.
 */
static void account_missed_ticks(struct clock_event_device *evt)
{
	/* the tick is due at the first multiple of its period from here */
	u64 tick = roundup_u64(ktime_to_ns(evt->next_event), TICK_NSEC);
	u64 now = ktime_get_ns();
	u64 missed;

	if (is_idle_task(current) || now < tick + TICK_NSEC)
		return;

	missed = div_u64(now - tick, TICK_NSEC) * TICK_NSEC;
	if (user_mode(get_irq_regs()))
		account_user_time(current, missed);
	else
		account_system_time(current, HARDIRQ_OFFSET, missed);
}

static irqreturn_t timer_interrupt(int irq, void *dev)
{
	struct clock_event_device *evt = this_cpu_ptr(&clockevent);

	account_missed_ticks(evt);
	if (evt->event_handler)
		evt->event_handler(evt);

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

	if (__clocksource_register(&clocksource))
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

/*
 * The clocksource is the host's performance.now(), which browsers stop while
 * a Linux or macOS host sleeps. Move the wall clock past the sleep, as resume
 * does elsewhere. Steps of the host's clock look the same, so small ones wait
 * here until they add up, and backward ones are not followed.
 */
#define HOST_CLOCK_INTERVAL HZ
#define HOST_CLOCK_STEP NSEC_PER_SEC

static void follow_host_clock(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(host_clock_work, follow_host_clock);

/* How far the host's wall clock is ahead of the clocksource. */
static s64 host_clock_offset(void)
{
	return (s64)wasm_kernel_get_wall_msec() * NSEC_PER_MSEC -
	       (s64)wasm_kernel_get_now_nsec();
}

static s64 followed_offset;

static void follow_host_clock(struct work_struct *work)
{
	s64 slept = host_clock_offset() - followed_offset;

	if (slept >= HOST_CLOCK_STEP) {
		struct timespec64 now =
			ns_to_timespec64(ktime_get_real_ns() + slept);

		followed_offset += slept;
		do_settimeofday64(&now);
	}
	schedule_delayed_work(&host_clock_work, HOST_CLOCK_INTERVAL);
}

static int __init follow_host_clock_init(void)
{
	followed_offset = host_clock_offset();
	schedule_delayed_work(&host_clock_work, HOST_CLOCK_INTERVAL);
	return 0;
}
late_initcall(follow_host_clock_init);
