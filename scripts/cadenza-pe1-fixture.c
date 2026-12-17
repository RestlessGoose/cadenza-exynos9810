// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "cadenza-power-envelope-policy.h"

#define max(a, b) ((a) > (b) ? (a) : (b))

struct cpumask { unsigned int bits; };
struct notifier_block { int unused; };
static struct cpumask pe_cpus = { 0xf0 }, online = { 0x1f };
static const struct cpumask *cpu_online_mask = &online;
static unsigned int pe_limits[] = { 1794000, 2704000, 2314000, 1794000, 1794000 };
static unsigned int pe_safe_limit = 1794000, pe_cal_id;
static unsigned int pe_dt_max, pe_dt_policy_max = 1924000, pe_cal_max = 2704000;
static unsigned int pe_table_max = 2704000, pe_dt_ceilings[4];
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
#define PM_QOS_CLUSTER1_FREQ_MAX 3
#define PM_QOS_CLUSTER0_FREQ_MAX 4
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
#define CPUFREQ_ENTRY_INVALID (~0U)
#define CPUFREQ_TABLE_END (~1U)
struct cpufreq_frequency_table { unsigned int frequency; };
struct exynos_dm_freq { unsigned int master_freq, constraint_freq; };
struct cpufreq_policy {
	unsigned int cpu, min, max;
	struct { unsigned int min_freq, max_freq; } cpuinfo;
};
struct mock_dm_list { bool empty; };
struct exynos_cpufreq_domain {
	struct cpufreq_frequency_table *freq_table;
	struct mock_dm_list dm_list;
	unsigned int transition_max_freq, max_freq;
	unsigned int pm_qos_min_class, pm_qos_max_class, dm_type, policy_max_freq;
};
static struct exynos_cpufreq_domain domain = { .transition_max_freq = UINT_MAX, .max_freq = 2314000, .policy_max_freq = 2314000 };
static struct exynos_cpufreq_domain *find_domain(unsigned int cpu) { return &domain; }
#define cpufreq_for_each_valid_entry(pos, table)				\
	for (pos = table; pos->frequency != CPUFREQ_TABLE_END; pos++)	\
		if (pos->frequency == CPUFREQ_ENTRY_INVALID)		\
			continue;					\
		else
#define pr_warn_ratelimited(...)
#define pr_warn(...)
#define pr_debug(...)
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

static int exynos_cpufreq_enforce_envelope(unsigned int cpu)
{
	unsigned int cap = min(cadenza_pe_ceiling(cpu), min(thermal, qos));

	if (!fail_rate && actual > cap)
		actual = cached = cap;
	return 0;
}

typedef unsigned long long u64;
typedef int atomic_t;
struct work_struct { int unused; };
static bool pe_started = true, inject_warning;
static int pe_pm_lock, irq_error;
static unsigned int queued;
static u64 clock_us, idle_us[8];
static int pe_request_irq(void) { return irq_error; }
static u64 idle_read(unsigned int cpu);
#define __init
#define U64_MAX UINT64_MAX
#define IS_ENABLED(x) 0
#define ATOMIC_INIT(x) (x)
#define atomic_set(p, x) (*(p) = (x))
#define atomic_xchg(p, x) __atomic_exchange_n(p, x, __ATOMIC_SEQ_CST)
#define raw_spin_lock_irq(lock) ((void)0)
#define raw_spin_unlock_irq(lock) ((void)0)
#define mutex_lock(x) ((void)(x))
#define mutex_unlock(x) ((void)(x))
#define mod_delayed_work(wq, work, delay) (queued = (delay))
#define queue_delayed_work(wq, work, delay) (queued = min(queued, (delay)))
#define smp_call_function_single(cpu, fn, data, wait) (*(data) = true, 0)
#define for_each_cpu_and(i, a, b) for (i = 0; i < 8; i++) if (((a)->bits & (b)->bits) & (1U << i))
#define get_cpu_idle_time_us(cpu, unused) idle_read(cpu)
#define ktime_get() clock_us
#define ktime_to_us(x) (x)
static void pe_notify(void) {}
#include "provider.inc"
#include "boards.inc"

#define __init
#define PM_QOS_CPU_ONLINE_MIN 0
#define PM_QOS_CPU_ONLINE_MAX 1
#define PM_QOS_M3_MIN 2
#define PM_QOS_M3_MAX PM_QOS_CLUSTER1_FREQ_MAX
#define PM_QOS_CPU_ONLINE_MIN_DEFAULT_VALUE 1
#define PM_QOS_CPU_ONLINE_MAX_DEFAULT_VALUE nr_cpu_ids
#define UPDATE_ONLINE_CPU 1
#define clamp_t(type, x, lo, hi) ((x) < (lo) ? (lo) : min((x), (hi)))
#define for_each_possible_cpu(cpu) for ((cpu) = 0; (cpu) < nr_cpu_ids; (cpu)++)
#define mutex_lock(x) ((void)(x))
#define mutex_unlock(x) ((void)(x))
#define scnprintf(...)
#define pr_info(...)
#undef queue_delayed_work
#define queue_delayed_work(...)
#define blocking_notifier_call_chain(...)
#undef ktime_get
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
static unsigned int freq_min;
static int pm_qos_request(int kind)
{
	switch (kind) {
	case PM_QOS_CPU_ONLINE_MIN: return qos_min_cpus;
	case PM_QOS_CPU_ONLINE_MAX: return qos_max_cpus;
	case PM_QOS_M3_MIN: return freq_min;
	default: return qos;
	}
}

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

static unsigned int dm_upper;
static unsigned long dm_demand;

static bool list_empty(const struct mock_dm_list *list) { return list->empty; }

/* Model a static governor whose earlier apply_pm_qos() leaves demand alone. */
static unsigned int apply_pm_qos(struct exynos_cpufreq_domain *domain,
				struct cpufreq_policy *policy, unsigned int target)
{
	return target;
}

static int __exynos_cpufreq_target(struct cpufreq_policy *policy,
				  unsigned int target, unsigned int relation)
{
	return -EOPNOTSUPP;
}

static int policy_update_with_DM_CALL(unsigned int dm_type, unsigned int floor,
				      unsigned int max, unsigned long *demand)
{
	dm_upper = max;
	dm_demand = *demand;
	return 0;
}

#include "acme-target.inc"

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

static void test_dm_demand(const unsigned int *targets)
{
	struct cpufreq_policy policy = { 4, 650000, 2314000, { 650000, 2314000 } };
	unsigned int count, busy;

	domain.pm_qos_min_class = PM_QOS_M3_MIN;
	domain.pm_qos_max_class = PM_QOS_M3_MAX;
	for (count = 1; count <= 4; count++) {
		online.bits = (1U << (4 + count)) - 1;
		pe_track(-1, false);
		qos = INT_MAX;
		/* Zero busy cores takes the single tier in the CrownTrail scheme. */
		for (busy = 0; busy <= count; busy++) {
			assert(!exynos_cpufreq_target(&policy, targets[busy ? busy : 1], 0));
			assert(dm_demand == targets[count] && dm_upper == targets[count]);
		}
	}
	assert(exynos_cpufreq_qos_max(targets[4], -1) == targets[4]);
	qos = 1980000;
	freq_min = 2314000;
	assert(!exynos_cpufreq_target(&policy, 2314000, 0));
	assert(dm_upper == 1924000 && dm_demand == dm_upper);
	assert(exynos_cpufreq_limit_target(domain.freq_table, targets[4], dm_upper, qos) ==
	       1924000);
	policy.max = 1794000;
	assert(!exynos_cpufreq_target(&policy, 2314000, 0));
	assert(dm_upper == 1794000 && dm_demand == dm_upper);
	assert(!exynos_cpufreq_target(&policy, 1690000, 0));
	assert(dm_demand == 1690000);
	/* Preserve demand semantics for domains outside the electrical provider. */
	policy.cpu = 0;
	domain.pm_qos_max_class = PM_QOS_CLUSTER0_FREQ_MAX;
	assert(!exynos_cpufreq_target(&policy, 1950000, 0));
	assert(dm_upper == 1794000 && dm_demand == 1794000);
	domain.pm_qos_max_class = PM_QOS_M3_MAX;
	qos = UINT_MAX;
	freq_min = 0;
}

static u64 idle_read(unsigned int cpu)
{
	if (inject_warning) {
		inject_warning = false;
		cadenza_pe_ocp(CADENZA_PE_CPU_WARN);
	}
	return idle_us[cpu];
}

static void sample(unsigned int us, unsigned int busy)
{
	clock_us += us;
	for (unsigned int cpu = 4; cpu < 8; cpu++)
		idle_us[cpu] += us - busy;
	queued = UINT_MAX;
	pe_reconcile(NULL);
}

static void test_warnings(void)
{
	unsigned int i;

	irq_error = -EBUSY;
	pe_connect_warning();
	assert(pe_admission == PE_NO_IRQ && cadenza_pe_ceiling(4) == 1794000);
	irq_error = 0;
	pe_admission = PE_ADMITTED;
	pe_connect_warning();
	assert(pe_warn_irq);
	actual = cached = 2314000;
	cadenza_pe_ocp(CADENZA_PE_CPU_WARN);
	assert(pe_held && pe_ack_pending && !queued && actual == 2314000);
	assert(cadenza_pe_validate_scale(4, 2314000) == -ERANGE);
	fail_rate = true;
	sample(100000, 0);
	assert(pe_held && !pe_ack_pending && queued == 50);
	fail_rate = false;
	sample(100000, 0);
	assert(actual == 2106000 && queued == PE_SAMPLE_MS);
	sample(100000, 0);
	assert(pe_recovery.low_us == 100000);
	cadenza_pe_ocp(CADENZA_PE_BUCK2);
	cadenza_pe_ocp(CADENZA_PE_BUCK7);
	assert(!pe_recovery.low_us && !queued);
	qos = 1794000;
	sample(100000, 0);
	assert(actual == 1794000);
	sample(100000, 30000);
	assert(!pe_recovery.low_us);
	sample(300000, 0);
	assert(!pe_recovery.low_us);
	assert(!hp(CPU_UP_PREPARE, 5));
	online.bits |= 1U << 5;
	assert(!hp(CPU_ONLINE, 5));
	sample(100000, 0);
	sample(100000, 15000); /* Two light CPUs, aggregate load too high. */
	assert(!pe_recovery.low_us && pe_held);
	online.bits &= ~(1U << 5);
	assert(!hp(CPU_DEAD, 5));
	assert(!pe_pm(NULL, PM_SUSPEND_PREPARE, NULL));
	sample(1500000, 0);
	assert(pe_held && !pe_recovery.low_us);
	assert(!pe_pm(NULL, PM_POST_SUSPEND, NULL));
	idle_us[4] = U64_MAX;
	sample(0, 0);
	assert(!pe_recovery.end);
	idle_us[4] = 0;
	for (i = 0; i < 10; i++)
		sample(100000, 0);
	assert(pe_held && pe_recovery.low_us == 900000);
	inject_warning = true; /* Interrupt during the last sample wins. */
	sample(100000, 0);
	assert(pe_held && !pe_recovery.low_us && !queued);
	for (i = 0; i < 10; i++)
		sample(100000, 0);
	assert(pe_held);
	sample(100000, 0);
	assert(!pe_held && !queued && cadenza_pe_ceiling(4) == 2314000);
	sample(0, 0);
	assert(queued == UINT_MAX && last_target == 1794000);
	assert(pe_events[CADENZA_PE_CPU_WARN] == 2 &&
	       pe_events[CADENZA_PE_BUCK2] == 1 && pe_events[CADENZA_PE_BUCK7] == 1);
	qos = UINT_MAX;
	puts("PASS M3 IRQ fallback, retry, overlapping limits and warning-free recovery");
}

static void test_candidate(void)
{
	static const unsigned int candidate[] = {
		2106000, 2314000, 2106000, 2106000, 2106000,
	};
	static const unsigned long rates[] = {
		2704000, 2496000, 2314000, 2106000, 2002000, 1924000, 1794000, 1690000, 650000,
	};
	enum { ROW_TOP = 2, ROW_2106, ROW_2002, ROW_1924, ROW_SAFE };
	struct cpufreq_frequency_table table[sizeof(rates) / sizeof(rates[0]) + 1];
	const unsigned int nr_rates = sizeof(rates) / sizeof(rates[0]);
	unsigned int stock[5], board, count, mode, i;

	memcpy(stock, pe_limits, sizeof(stock));
	pe_uncertain = false;
	assert(exynos_cpufreq_cal_floor(rates, nr_rates, 650000, 2704000) == 2704000);
	assert(!exynos_cpufreq_cal_floor(rates, nr_rates, 650000, 600000));
	for (board = 0; board < sizeof(board_caps) / sizeof(board_caps[0]); board++) {
		unsigned int revision = board_caps[board][2];
		bool crown_v06 = board_caps[board][3];

		pe_dt_max = board_caps[board][0];
		pe_dt_policy_max = board_caps[board][1];
		memcpy(pe_dt_ceilings, &board_caps[board][4], sizeof(pe_dt_ceilings));
		assert(pe_dt_policy_max == (revision == 26 ? 2314000 : 1794000));
		pe_table_max = exynos_cpufreq_cal_floor(rates, nr_rates, 650000,
						       min(pe_dt_max, pe_cal_max));
		for (i = 0; i < nr_rates; i++)
			table[i].frequency = exynos_cpufreq_rate_valid(rates[i], 650000, pe_table_max) ?
					     rates[i] : CPUFREQ_ENTRY_INVALID;
		table[nr_rates].frequency = CPUFREQ_TABLE_END;
		for (mode = 0; mode < 2; mode++) {
			memcpy(pe_limits, stock, sizeof(pe_limits));
			pe_admission = pe_select_profile(mode, crown_v06, revision,
				crown_v06 ? 4 : -ENOENT, table);
			assert(pe_admission == (!mode ? PE_NOT_REQUESTED :
					       revision == 26 ? PE_ADMITTED : PE_UNSUPPORTED_BOARD));
			for (count = 1; count <= 4; count++) {
				online.bits = (1U << (4 + count)) - 1;
				pe_track(-1, false);
				assert(cadenza_pe_ceiling(4) == (pe_admission == PE_ADMITTED ?
				       candidate[count] : pe_safe_limit));
			}
		}
	}
	assert(pe_table_max == 2314000 && table[0].frequency == CPUFREQ_ENTRY_INVALID &&
	       table[1].frequency == CPUFREQ_ENTRY_INVALID && table[ROW_TOP].frequency == 2314000);
	{
		struct exynos_dm_freq rows[sizeof(rates) / sizeof(rates[0])];

		for (i = 0; i < nr_rates; i++)
			rows[i] = (struct exynos_dm_freq) { rates[i], i };
		assert(exynos_cpufreq_compact_dm_table(rows, table, nr_rates) == nr_rates - ROW_TOP);
		assert(rows[0].master_freq == 2314000 && rows[0].constraint_freq == ROW_TOP);
		assert(rows[1].master_freq == 2106000 && rows[1].constraint_freq == ROW_2106);
	}
	memcpy(pe_limits, stock, sizeof(pe_limits));
	pe_admission = pe_select_profile(true, true, 26, -ENOENT, table);
	assert(pe_admission == PE_MISSING_DT && cadenza_pe_ceiling(4) == 1794000);
	assert(pe_select_profile(true, true, 26, -EINVAL, table) == PE_INVALID_DT);
	assert(pe_select_profile(true, true, 26, 3, table) == PE_INVALID_DT);
	assert(pe_select_profile(true, true, 26, 5, table) == PE_INVALID_DT);
	pe_dt_ceilings[1] = 0;
	assert(pe_select_profile(true, true, 26, 4, table) == PE_INVALID_DT);
	pe_dt_ceilings[1] = 2496000;
	assert(pe_select_profile(true, true, 26, 4, table) == PE_INVALID_DT);
	pe_dt_ceilings[1] = 2106000;
	pe_dt_ceilings[0] = 2496000;
	assert(pe_select_profile(true, true, 26, 4, table) == PE_INVALID_DT);
	pe_dt_ceilings[0] = 2314000;

	pe_dt_policy_max = 1690000;
	pe_admission = pe_select_profile(true, true, 26, 4, table);
	assert(pe_admission == PE_ADMITTED && cadenza_pe_ceiling(4) == 1690000);
	memcpy(pe_limits, stock, sizeof(stock));
	pe_admission = PE_NOT_REQUESTED;
	pe_dt_policy_max = 2314000;
	assert(pe_select_profile(true, false, 26, 4, table) == PE_UNSUPPORTED_BOARD);

	table[ROW_TOP].frequency = CPUFREQ_ENTRY_INVALID;
	assert(pe_select_profile(true, true, 26, 4, table) == PE_MISSING_OPP &&
	       pe_missing_opp == 2314000);
	table[ROW_TOP].frequency = 2314000;
	table[ROW_2106].frequency = CPUFREQ_ENTRY_INVALID;
	pe_admission = pe_select_profile(true, true, 26, 4, table);
	assert(pe_admission == PE_MISSING_OPP && pe_missing_opp == 2106000 &&
	       cadenza_pe_ceiling(4) == 1794000);
	table[ROW_2106].frequency = 2106000;
	table[ROW_SAFE].frequency = CPUFREQ_ENTRY_INVALID;
	assert(pe_select_profile(true, true, 26, 4, table) == PE_MISSING_OPP &&
	       pe_missing_opp == 1794000);
	table[ROW_SAFE].frequency = 1794000;

	/* Restrictive maxima cannot round up in CPUFreq or the final ACME selection. */
	{
		struct cpufreq_policy policy = { 4, 1750000, 1770000, { 650000, 2314000 } };
		struct cpufreq_policy legacy = policy;

		domain.freq_table = table;
		domain.pm_qos_max_class = PM_QOS_M3_MAX;
		assert(!cpufreq_frequency_table_verify(&legacy, table) && legacy.max == 1794000);
		assert(!exynos_cpufreq_verify(&policy) && policy.min == 1690000 &&
		       policy.max == 1690000);
		policy.min = 600000;
		policy.max = 600000;
		assert(exynos_cpufreq_verify(&policy) == -ERANGE);

		online.bits = 0xff;
		pe_track(-1, false);
		pe_admission = pe_select_profile(true, true, 26, 4, table);
		assert(pe_admission == PE_ADMITTED && !pe_missing_opp &&
		       cadenza_pe_ceiling(4) == 2106000);
		policy.min = 650000;
		policy.max = 2314000;
		assert(!exynos_cpufreq_verify(&policy) && policy.max == 2106000);
		assert(exynos_cpufreq_limit_target(table, 2002000, policy.max, 1980000) == 1924000);
		assert(exynos_cpufreq_limit_target(table, 2002000, 1794000, 2314000) == 1794000);
	}
	test_dm_demand(candidate);

	/* Exercise transitions after admission through the real selection helper. */
	online.bits = 0x1f;
	pe_track(-1, false);
	test_warnings();
	for (count = 1; count < 4; count++) {
		unsigned int cpu = 4 + count;

		actual = cached = candidate[count];
		assert(cadenza_pe_validate_scale(4, 2496000) == -ERANGE);
		if (count == 1) {
			fail_rate = true;
			assert(hp(CPU_UP_PREPARE, cpu) == -EBUSY && !pe_reserved.bits);
			assert(cadenza_pe_ceiling(4) == candidate[count]);
			fail_rate = false;
		}
		assert(!hp(CPU_UP_PREPARE, cpu) && actual == candidate[count + 1]);
		assert(cadenza_pe_validate_scale(4, candidate[count]) ==
		       (candidate[count] > candidate[count + 1] ? -ERANGE : 0));
		assert(!cadenza_pe_validate_boot(cpu));
		online.bits |= 1U << cpu;
		assert(!hp(CPU_ONLINE, cpu));
	}
	for (count = 4; count > 1; count--) {
		unsigned int cpu = 3 + count;

		online.bits &= ~(1U << cpu);
		assert(!hp(CPU_DEAD, cpu));
		assert(cadenza_pe_ceiling(4) == candidate[count - 1]);
	}
	assert(!pe_pm(NULL, PM_SUSPEND_PREPARE, NULL));
	assert(actual <= 1794000 && cadenza_pe_ceiling(4) == 1794000);
	assert(!pe_pm(NULL, PM_POST_SUSPEND, NULL));
	assert(cadenza_pe_ceiling(4) == candidate[1]);
	/* A batch reserves both incoming CPUs before the first starts. */
	actual = cached = candidate[1];
	assert(!hp(CPU_UP_PREPARE, 5) && actual == candidate[2]);
	assert(!hp(CPU_UP_PREPARE, 6) && actual == candidate[3]);
	assert(pe_count == 3 && !cadenza_pe_validate_boot(5));
	assert(!hp(CPU_UP_CANCELED, 6) && pe_count == 2);
	assert(!hp(CPU_UP_CANCELED, 5) && pe_count == 1);
	online.bits = 0x0f;
	assert(!hp(CPU_DEAD, 4) && !pe_count && cadenza_pe_ceiling(4) == 1794000);
	assert(!hp(CPU_UP_PREPARE, 4));
	actual = 0;
	assert(cadenza_pe_validate_boot(4) == -EBUSY);
	assert(!hp(CPU_UP_CANCELED, 4));
	cadenza_pe_uncertain_cpu(6);
	assert(cadenza_pe_ceiling(4) == 1794000);
	assert(hp(CPU_UP_PREPARE, 5) == -EBUSY);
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
	pe_admission = PE_ADMITTED;
	/* Match the old nominal online-count curve before the board clamp. */
	for (count = 1; count <= 4; count++) {
		online.bits = (1U << (4 + count)) - 1;
		pe_track(-1, false);
		assert(cadenza_pe_limit(pe_limits, count, pe_safe_limit, false) ==
		       (count < 3 ? pe_limits[count] : pe_limits[4]));
		assert(cadenza_pe_ceiling(4) == (count < 3 ? 1924000 : 1794000));
		assert(cadenza_pe_ceiling(4) <= pe_limits[count]);
	}

	pe_dt_policy_max = 1794000;
	for (count = 0; count <= 4; count++) {
		pe_count = count;
		assert(cadenza_pe_ceiling(4) == 1794000);
	}
	pe_dt_policy_max = 1924000;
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
	test_candidate();
	puts("PASS: PE3A board ceilings, OPP availability, max precedence and count transitions");
	test_backend();
	puts("PASS: PE2 boot reconciliation, QoS precedence, manual mode and suspend");
}
