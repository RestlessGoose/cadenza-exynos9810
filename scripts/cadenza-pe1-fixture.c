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
static bool pe_ready, pe_attempted, pe_suspended, pe_uncertain;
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

#define __init
#define PM_QOS_CPU_ONLINE_MIN 0
#define PM_QOS_CPU_ONLINE_MAX 1
#define PM_QOS_CPU_ONLINE_MIN_DEFAULT_VALUE 1
#define PM_QOS_CPU_ONLINE_MAX_DEFAULT_VALUE nr_cpu_ids
#define UPDATE_ONLINE_CPU 1
#define clamp_t(type, x, lo, hi) ((x) < (lo) ? (lo) : min((x), (hi)))
#define for_each_possible_cpu(cpu) for ((cpu) = 0; (cpu) < nr_cpu_ids; (cpu)++)
#define mutex_lock(x) ((void)(x))
#define mutex_unlock(x) ((void)(x))
#define scnprintf(...)
#define pr_info(...)
#define queue_delayed_work(...)
#define blocking_notifier_call_chain(...)
#define ktime_get() 0
#define update_cpu_hotplug_profiler(x)

struct pm_qos_request { int unused; };
static struct pm_qos_request user_min_cpu_hotplug_request, user_max_cpu_hotplug_request;
static struct notifier_block cpu_hotplug_qos_notifier;
static struct cpumask early_cpu_mask = { 0xff };
static const struct cpumask possible = { 0xff };
static const struct cpumask *cpu_possible_mask = &possible;
static struct {
	bool enabled, suspended, boot_ready;
	int lock;
} cpu_hotplug = { .enabled = true };
static int qos_min_cpus = 1, qos_max_cpus = 8;
static unsigned int qos_requests;

static void cpumask_clear(struct cpumask *m) { m->bits = 0; }
static void cpumask_copy(struct cpumask *out, const struct cpumask *in) { *out = *in; }
static bool cpumask_empty(const struct cpumask *m) { return !m->bits; }
static void cpumask_xor(struct cpumask *out, const struct cpumask *a, const struct cpumask *b)
{
	out->bits = a->bits ^ b->bits;
}
static void cpumask_andnot(struct cpumask *out, const struct cpumask *a, const struct cpumask *b)
{
	out->bits = a->bits & ~b->bits;
}
static void cpu_hotplug_suspend(bool enable) { cpu_hotplug.suspended = enable; }
static void pm_qos_add_notifier(int kind, struct notifier_block *nb) { }
static int pm_qos_request(int kind) { return kind == PM_QOS_CPU_ONLINE_MIN ? qos_min_cpus : qos_max_cpus; }

static void pm_qos_add_request(struct pm_qos_request *req, int kind, int value)
{
	qos_requests++;
	if (kind == PM_QOS_CPU_ONLINE_MIN && value > qos_min_cpus)
		qos_min_cpus = value;
	if (kind == PM_QOS_CPU_ONLINE_MAX && value < qos_max_cpus)
		qos_max_cpus = value;
}

static int do_cpu_up(struct cpumask mask, bool fast)
{
	online.bits |= mask.bits;
	assert(cpumask_weight(&online) <= qos_max_cpus);
	return 0;
}

static int do_cpu_down(struct cpumask mask, bool fast)
{
	online.bits &= ~mask.bits;
	return 0;
}

#include "backend.inc"

static void test_backend(void)
{
	cpu_hotplug_pm_qos_init();
	assert(qos_requests == 3 && qos_min_cpus == 8 && qos_max_cpus == 8);
	online.bits = 0x3f;
	assert(!do_cpu_hotplug(false) && online.bits == 0x3f);
	exynos_cpu_hotplug_cpufreq_ready();
	assert(online.bits == 0xff && create_cpumask().bits == 0xff);

	/* An independent maximum wins over the boot floor. */
	qos_max_cpus = 6;
	assert(!do_cpu_hotplug(true) && online.bits == 0x3f);
	exynos_cpu_hotplug_pm_notifier(NULL, PM_SUSPEND_PREPARE, NULL);
	qos_max_cpus = 5;
	assert(!do_cpu_hotplug(false) && online.bits == 0x3f);
	exynos_cpu_hotplug_pm_notifier(NULL, PM_POST_SUSPEND, NULL);
	assert(online.bits == 0x1f);

	/* Manual mode preserves manual placement while still honoring a maximum. */
	cpu_hotplug.enabled = false;
	online.bits = 0xf3;
	qos_max_cpus = 4;
	assert(!do_cpu_hotplug(false) && online.bits == 0x33);
	cpu_hotplug.enabled = true;
	assert(!do_cpu_hotplug(false) && online.bits == 0x0f);
	qos_max_cpus = 8;
	assert(!do_cpu_hotplug(false) && online.bits == 0xff);

	/* The platform must continue to honor a restrictive boot CPU mask. */
	early_cpu_mask.bits = 0x1f;
	assert(create_cpumask().bits == 0x1f);
}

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

	pe_ready = true;
	/* Match the old nominal online-count curve before the board clamp. */
	for (count = 1; count <= 4; count++) {
		online.bits = (1U << (4 + count)) - 1;
		pe_track(-1, false);
		assert(cadenza_pe_limit(pe_limits, count, false) ==
		       (count < 3 ? pe_limits[count] : pe_limits[4]));
		assert(cadenza_pe_ceiling(4) == (count < 3 ? 1924000 : 1794000));
		assert(cadenza_pe_ceiling(4) <= pe_limits[count]);
	}

	pe_board_max = 1794000;
	for (count = 0; count <= 4; count++) {
		pe_count = count;
		assert(cadenza_pe_ceiling(4) == 1794000);
	}
	pe_board_max = 1924000;
	online.bits = 0x0f;
	pe_track(-1, false);
	assert(cadenza_pe_ceiling(4) == 1794000);
	calls = update_calls;
	assert(!hp(CPU_UP_PREPARE, 4) && update_calls == calls);
	assert(cadenza_pe_validate_boot(4) == -EBUSY);
	actual = cached = 1794000;
	assert(!cadenza_pe_validate_boot(4));
	assert(!hp(CPU_UP_CANCELED, 4) && pe_count == 0);

	online.bits = 0x3f;
	pe_track(-1, false);
	actual = cached = 1924000;
	fail_rate = true;
	assert(hp(CPU_UP_PREPARE, 6) == -EBUSY && !pe_reserved.bits);
	assert(pe_count == 2 && cadenza_pe_ceiling(4) == 1924000);
	fail_rate = false;
	fail_policy = true;
	calls = update_calls;
	assert(hp(CPU_UP_PREPARE, 6) == -EBUSY && !pe_reserved.bits);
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
	assert(cadenza_pe_ceiling(4) == 1924000);
	cadenza_pe_uncertain_cpu(6);
	assert(cadenza_pe_ceiling(4) == 1794000);
	assert(hp(CPU_UP_PREPARE, 6) == -EBUSY);

	puts("PASS: PE1 limits, rejection, cancellation, hardware gate, suspend and uncertainty");
	test_backend();
	puts("PASS: PE2 boot reconciliation, QoS precedence, manual mode and suspend");
}
