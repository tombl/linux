// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test that reading /proc/cpuinfo does not wait for a CPU that is busy in user
 * space, and that it lists every online CPU.
 */
#undef NDEBUG
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Seconds of work on any machine, and far more than reading the file takes. */
#define SPINS (1ULL << 32)

static atomic_int spinning, stop, finished;

static void pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	assert(sched_setaffinity(0, sizeof(set), &set) == 0);
}

/*
 * Makes no syscall while it spins. It gives up on its own, so that a read that
 * waits for it fails the test rather than hanging it.
 */
static void *spin(void *cpu)
{
	pin(*(int *)cpu);
	atomic_store(&spinning, 1);
	for (unsigned long long i = 0; i < SPINS; i++)
		if (atomic_load_explicit(&stop, memory_order_relaxed))
			return NULL;
	atomic_store(&finished, 1);
	return NULL;
}

int main(void)
{
	int cpus[2], found = 0, listed = 0, waited;
	pthread_t thread;
	cpu_set_t set;
	char line[4096];
	long online;
	FILE *f;

	assert(sched_getaffinity(0, sizeof(set), &set) == 0);
	for (int cpu = 0; cpu < CPU_SETSIZE && found < 2; cpu++)
		if (CPU_ISSET(cpu, &set))
			cpus[found++] = cpu;
	if (found < 2)
		return 4;
	/* Before pinning this thread: some libcs count the CPUs it may use. */
	online = sysconf(_SC_NPROCESSORS_ONLN);

	pin(cpus[0]);
	assert(pthread_create(&thread, NULL, spin, &cpus[1]) == 0);
	while (!atomic_load(&spinning))
		usleep(1000);

	f = fopen("/proc/cpuinfo", "r");
	assert(f);
	while (fgets(line, sizeof(line), f))
		if (strncmp(line, "processor", 9) == 0)
			listed++;
	assert(!ferror(f));
	fclose(f);

	waited = atomic_load(&finished);
	atomic_store(&stop, 1);
	pthread_join(thread, NULL);
	assert(!waited);
	/* Not every architecture starts an entry with "processor". */
	if (listed)
		assert(listed >= online);
	return 0;
}
