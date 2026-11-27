// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include "cadenza-power-envelope-policy.h"

struct cpumask { unsigned int bits; };
struct notifier_block { int unused; };
static struct cpumask pe_cpus = { 0xf0 }, online = { 0x1f };
static const struct cpumask *cpu_online_mask = &online;
static unsigned int pe_limits[] = { 1794000, 2704000, 2314000, 1794000, 1794000 };
static unsigned int pe_board_max = 1924000, pe_cal_id;
static unsigned int pe_count;
static int pe_rejected;
static struct cpumask pe_reserved;
#define raw_spin_lock_irqsave(lock, flags) ((flags) = 0)
#define raw_spin_unlock_irqrestore(lock, flags) ((void)(flags))
static bool pe_ready, pe_attempted, pe_boost, pe_suspended, pe_uncertain;
static unsigned int thermal = UINT_MAX, qos = UINT_MAX;
static unsigned int actual, cached, policy_max, update_calls, last_target;
static bool fail_rate, fail_policy;
static unsigned long jiffies;
static int system_state;

#define nr_cpu_ids 8
#define SYSTEM_BOOTING 0
#define CPU_UP_PREPARE 1
#define CPU_ONLINE 2
#define CPU_DEAD 3
#define CPU_UP_CANCELED 4
#define CPU_TASKS_FROZEN 128
#define PM_SUSPEND_PREPARE 1
#define PM_POST_SUSPEND 2
#define NOTIFY_OK 0
#define notifier_from_errno(err) (err)
#define atomic_inc(ptr) (++*(ptr))
#define READ_ONCE(v) (v)
#define WRITE_ONCE(v, x) ((v) = (x))
#define smp_load_acquire(ptr) (*(ptr))
#define smp_store_release(ptr, v) (*(ptr) = (v))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define pr_warn_ratelimited(...)
#define pr_warn(...)
#define time_before(a, b) ((a) < (b))
#define msecs_to_jiffies(ms) (ms)
static void usleep_range(int a, int b) { jiffies++; }
static bool pe_big_cpu(unsigned int cpu) { return cpu >= 4; }
static unsigned long cal_dfs_get_rate(unsigned int id) { return actual; }
static void cadenza_pe_update_capacity(unsigned int cpu) { }
static void get_online_cpus(void) { }
static void put_online_cpus(void) { }
static bool cpumask_test_cpu(int cpu, const struct cpumask *m) { return (m->bits >> cpu) & 1; }
static void cpumask_and(struct cpumask *out, const struct cpumask *a, const struct cpumask *b)
{
	out->bits = a->bits & b->bits;
}
static void cpumask_set_cpu(int cpu, struct cpumask *m) { m->bits |= 1U << cpu; }
static void cpumask_clear_cpu(int cpu, struct cpumask *m) { m->bits &= ~(1U << cpu); }
static void cpumask_or(struct cpumask *out, const struct cpumask *a, const struct cpumask *b)
{
	out->bits = a->bits | b->bits;
}
static unsigned int cpumask_first_and(const struct cpumask *a, const struct cpumask *b)
{
	unsigned int mask = a->bits & b->bits;
	return mask ? __builtin_ctz(mask) : nr_cpu_ids;
}
static unsigned int cpumask_weight(const struct cpumask *m) { return __builtin_popcount(m->bits); }
static bool exynos_cpufreq_check_hardware_max(unsigned int cpu, unsigned int max)
{
	return cadenza_pe_rate_safe(actual, max) && cached <= max;
}

unsigned int cadenza_pe_ceiling(unsigned int cpu);

static int cpufreq_update_policy(unsigned int cpu)
{
	update_calls++;
	if (fail_policy)
		return -EIO;
	policy_max = min(cadenza_pe_ceiling(cpu), thermal);
	/* Another governor update may have raised its QoS request. */
	last_target = min(policy_max, qos);
	if (!fail_rate && last_target < actual)
		actual = cached = last_target;

	return 0;
}

#include "provider.inc"

static int hp(unsigned long action, unsigned long cpu)
{
	return pe_hotplug(NULL, action, (void *)cpu);
}

int main(void)
{
	unsigned int count, calls;

	assert(cadenza_pe_limits_valid(pe_limits));
	pe_limits[3] = 1794001;
	pe_limits[2] = 1793999;
	assert(!cadenza_pe_limits_valid(pe_limits));
	pe_limits[3] = 1794000;
	pe_limits[2] = 2314000;
	assert(cadenza_pe_ceiling(4) == 0 && cadenza_pe_ceiling(0) == UINT_MAX);
	assert(!cadenza_pe_validate_boot(4)); /* Pre-ACME firmware boot. */
	pe_attempted = true;
	assert(cadenza_pe_validate_boot(4) == -EBUSY);
	assert(cadenza_pe_validate_scale(4, 650000) == -ERANGE);

	pe_ready = pe_boost = true;
	/* Match the old nominal online-count curve before the board clamp. */
	for (count = 1; count <= 4; count++) {
		online.bits = (1U << (4 + count)) - 1;
		pe_track(-1, false);
		assert(cadenza_pe_limit(pe_limits, count, true, false) ==
		       (count < 3 ? pe_limits[count] : pe_limits[4]));
		assert(cadenza_pe_ceiling(4) == (count < 3 ? 1924000 : 1794000));
		assert(cadenza_pe_ceiling(4) <= pe_limits[count]);
	}

	online.bits = 0x3f;
	pe_track(-1, false);
	actual = cached = 1924000;
	fail_rate = true;
	assert(hp(CPU_UP_PREPARE, 6) == -EBUSY && !pe_reserved.bits);
	assert(pe_count == 2 && cadenza_pe_ceiling(4) == 1924000);
	fail_rate = false;
	fail_policy = true;
	calls = update_calls;
	assert(hp(CPU_UP_PREPARE, 6) == -EIO && !pe_reserved.bits);
	assert(update_calls > calls && jiffies >= 50);
	fail_policy = false;

	assert(!hp(CPU_UP_PREPARE, 6));
	assert(pe_count == 3 && actual == 1794000);
	assert(cadenza_pe_validate_scale(4, 1924000) == -ERANGE);
	assert(!cadenza_pe_validate_boot(6));
	actual = 0; /* Unknown CAL state cannot authorize CPU startup. */
	assert(cadenza_pe_validate_boot(6) == -EBUSY);
	assert(!hp(CPU_UP_CANCELED, 6) && pe_count == 2);
	actual = cached = 1794000;

	thermal = 1600000;
	qos = 1700000;
	assert(!hp(CPU_UP_PREPARE, 6) && actual == 1600000);
	online.bits |= 1U << 6;
	assert(!hp(CPU_ONLINE, 6) && !pe_reserved.bits && pe_count == 3);
	online.bits &= ~(1U << 6);
	assert(!hp(CPU_DEAD, 6) && pe_count == 2 && policy_max == thermal);
	thermal = qos = UINT_MAX;

	actual = cached = 1924000;
	assert(!pe_pm(NULL, PM_SUSPEND_PREPARE, NULL));
	assert(pe_suspended && actual == 1794000);
	calls = update_calls;
	assert(!hp(CPU_UP_PREPARE | CPU_TASKS_FROZEN, 6));
	assert(update_calls == calls && !cadenza_pe_validate_boot(6));
	assert(!hp(CPU_UP_CANCELED | CPU_TASKS_FROZEN, 6));
	assert(!pe_pm(NULL, PM_POST_SUSPEND, NULL));
	assert(!pe_suspended);
	/* Fast hotplug prepares multiple CPUs before starting any of them. */
	online.bits = 0x1f;
	pe_track(-1, false);
	assert(!hp(CPU_UP_PREPARE, 5) && !hp(CPU_UP_PREPARE, 6));
	assert(pe_count == 3 && !cadenza_pe_validate_boot(5) && !cadenza_pe_validate_boot(6));
	online.bits |= 1U << 5;
	assert(!hp(CPU_ONLINE, 5) && pe_count == 3);
	assert(!hp(CPU_UP_CANCELED, 6) && pe_count == 2);
	pe_boost = false;
	assert(cadenza_pe_ceiling(4) == 1794000);
	pe_boost = true;
	cadenza_pe_uncertain_cpu(6);
	assert(cadenza_pe_ceiling(4) == 1794000);
	assert(hp(CPU_UP_PREPARE, 6) == -EBUSY);

	puts("PASS: PE1 limits, rejection, cancellation, hardware gate, suspend and uncertainty");
}
