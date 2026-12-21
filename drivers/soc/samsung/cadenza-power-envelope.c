// SPDX-License-Identifier: GPL-2.0
/*
 * Electrical limits from Samsung's Exynos9810 hotplug governor.
 * ACME remains the owner of hardware frequency transitions.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/exynos-cpufreq.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/seq_file.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include <linux/interrupt.h>
#include <linux/of_irq.h>
#include <linux/tick.h>
#ifndef CONFIG_EXYNOS_OCP
#include <asm/cputype.h>
#include "exynos-ocp-status.h"
#endif
#include <soc/samsung/cadenza-power-envelope.h>
#include <soc/samsung/cal-if.h>

#include "../../../kernel/sched/sched.h"
#include "cadenza-power-envelope-policy.h"

static struct cpumask pe_cpus, pe_reserved;
static DEFINE_RAW_SPINLOCK(pe_lock);
static unsigned int pe_limits[CADENZA_PE_MAX_CPUS + 1];
static const unsigned int pe_safe_limit = 1794000;
static unsigned int pe_cal_id;
static unsigned int pe_dt_max, pe_dt_policy_max, pe_cal_max;
static unsigned int pe_table_max;
static unsigned int pe_dt_ceilings[CADENZA_PE_MAX_CPUS];
static unsigned int pe_count;
static bool pe_ready, pe_attempted, pe_suspended, pe_uncertain;
static bool pe_started, pe_pmic_ready;
static DEFINE_MUTEX(pe_pm_lock);
static struct pe_recovery pe_recovery;
static u64 pe_events[CADENZA_PE_SOURCES], pe_epoch;
static bool pe_held, pe_ack_pending, pe_warn_irq;
static atomic_t pe_dirty = ATOMIC_INIT(0);

static void pe_reconcile(struct work_struct *work);
static DECLARE_DELAYED_WORK(pe_work, pe_reconcile);

static void pe_kick(void)
{
	atomic_set(&pe_dirty, 1);
	if (smp_load_acquire(&pe_started))
		mod_delayed_work(system_highpri_wq, &pe_work, 0);
}

/* pe_lock protects the warning latch and sample history, never ACME. */
static void pe_reset_samples(void)
{
	pe_epoch++;
	pe_recovery.start = pe_recovery.end = 0;
	pe_recovery.low_us = 0;
}

void cadenza_pe_ocp(enum cadenza_pe_source source)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&pe_lock, flags);
	if (pe_events[source] != U64_MAX)
		pe_events[source]++;
	if (!IS_ENABLED(CONFIG_EXYNOS_OCP) && source == CADENZA_PE_CPU_WARN)
		pe_ack_pending = true;
	WRITE_ONCE(pe_held, true);
	pe_reset_samples();
	raw_spin_unlock_irqrestore(&pe_lock, flags);
	pe_kick();
}

#ifndef CONFIG_EXYNOS_OCP
/* Only the dedicated M3 warning SPI. Never change GCUCTL, IRP or PMIC settings. */
static irqreturn_t pe_warn(int irq, void *unused)
{
	cadenza_pe_ocp(CADENZA_PE_CPU_WARN);
	return IRQ_HANDLED;
}

static void pe_ack(void *arg)
{
	bool *done = arg;

	if (read_cpuid_implementor() != ARM_CPU_IMP_SEC)
		return;
	if (check_ocp_interrupt())
		clear_ocp_interrupt();
	*done = true;
}

static int __init pe_request_irq(void)
{
	struct device_node *np;
	struct cpumask mask;
	const char *cpus;
	int irq = -ENODEV;
	u32 enabled;

	np = of_find_compatible_node(NULL, NULL, "samsung,s2mps18mfd");
	if (!IS_BUILTIN(CONFIG_REGULATOR_S2MPS18) || !np ||
	    !of_device_is_available(np) ||
	    of_property_read_u32(np, "cpu_ocp_warn_en", &enabled) || !enabled) {
		of_node_put(np);
		return -ENODEV;
	}
	of_node_put(np);
	np = of_find_compatible_node(NULL, NULL, "samsung,exynos-ocp");
	if (np && of_device_is_available(np) &&
	    !of_property_read_string(np, "sibling-cpus", &cpus) &&
	    !cpulist_parse(cpus, &mask) && cpumask_equal(&mask, &pe_cpus))
		irq = of_irq_get(np, 0);
	of_node_put(np);
	if (irq <= 0)
		return irq ?: -EINVAL;
	return request_irq(irq, pe_warn, IRQF_TRIGGER_RISING, "cadenza-m3-ocp", NULL);
}
#endif

static atomic_t pe_rejected = ATOMIC_INIT(0);
static ATOMIC_NOTIFIER_HEAD(pe_notifiers);

int cadenza_pe_register_notifier(struct notifier_block *nb)
{
	return atomic_notifier_chain_register(&pe_notifiers, nb);
}

int cadenza_pe_unregister_notifier(struct notifier_block *nb)
{
	return atomic_notifier_chain_unregister(&pe_notifiers, nb);
}

static void pe_notify(void)
{
	atomic_notifier_call_chain(&pe_notifiers, 0, NULL);
}

/* These rev26 boards share S2MPS18 BUCK2 (CL1) and BUCK7 (CL1_M). */
bool cadenza_pe_supported_board(void)
{
	return of_machine_is_compatible("Samsung, Crown rev0.6") ||
	       of_machine_is_compatible("Samsung, Star rev26") ||
	       of_machine_is_compatible("Samsung, Star2 rev26");
}

void cadenza_pe_pmic_ready(bool ready)
{
	smp_store_release(&pe_pmic_ready, ready);
	if (!ready && smp_load_acquire(&pe_ready)) {
		pe_kick();
		pe_notify();
	}
}

enum pe_admission {
	PE_NOT_REQUESTED,
	PE_UNSUPPORTED_BOARD,
	PE_MISSING_DT,
	PE_INVALID_DT,
	PE_MISSING_OPP,
	PE_NO_IRQ,
	PE_PARTIAL_DOMAIN,
	PE_ADMITTED,
};

static enum pe_admission pe_admission;
static unsigned int pe_missing_opp;
static const char * const pe_admission_name[] = {
	[PE_NOT_REQUESTED] = "not_requested",
	[PE_UNSUPPORTED_BOARD] = "unsupported_board",
	[PE_MISSING_DT] = "missing_dt",
	[PE_INVALID_DT] = "invalid_dt",
	[PE_MISSING_OPP] = "missing_admitted_opp",
	[PE_NO_IRQ] = "missing_warning_irq",
	[PE_PARTIAL_DOMAIN] = "partial_domain",
	[PE_ADMITTED] = "admitted",
};

static bool pe_big_cpu(unsigned int cpu)
{
	if (smp_load_acquire(&pe_ready))
		return cpumask_test_cpu(cpu, &pe_cpus);
	return !cpumask_test_cpu(cpu, cpu_coregroup_mask(0));
}

static unsigned int pe_nominal_limit(void)
{
	unsigned int limit = cadenza_pe_limit(pe_limits, smp_load_acquire(&pe_count),
				pe_safe_limit,
				pe_admission != PE_ADMITTED || !smp_load_acquire(&pe_pmic_ready) ||
				READ_ONCE(pe_uncertain) ||
				READ_ONCE(pe_suspended));

	return READ_ONCE(pe_held) ? min(limit, PE_OCP_LIMIT) : limit;
}

static unsigned int pe_applicable_max(void)
{
	return min(pe_table_max, pe_dt_policy_max);
}

unsigned int cadenza_pe_ceiling(unsigned int cpu)
{
	if (!pe_big_cpu(cpu))
		return UINT_MAX;
	if (!smp_load_acquire(&pe_ready))
		return 0;

	return min(pe_nominal_limit(), pe_applicable_max());
}

int cadenza_pe_validate_boot(unsigned int cpu)
{
	unsigned int limit;

	if (!pe_big_cpu(cpu))
		return 0;

	/* Secondary boot precedes ACME and continues to use firmware's boot OPP. */
	if (system_state == SYSTEM_BOOTING && !READ_ONCE(pe_attempted))
		return 0;

	limit = cadenza_pe_ceiling(cpu);
	if (limit && !READ_ONCE(pe_uncertain) && cpumask_test_cpu(cpu, &pe_reserved) &&
	    cadenza_pe_rate_safe(cal_dfs_get_rate(pe_cal_id), limit))
		return 0;

	atomic_inc(&pe_rejected);
	pr_warn_ratelimited("cadenza-pe: refused CPU%u startup (ceiling %u kHz)\n",
			    cpu, limit);
	return -EBUSY;
}

int cadenza_pe_validate_scale(unsigned int cpu, unsigned int target)
{
	unsigned int limit = cadenza_pe_ceiling(cpu);

	if (target <= limit)
		return 0;

	atomic_inc(&pe_rejected);
	pr_warn_ratelimited("cadenza-pe: rejected CPU%u request %u > %u kHz\n",
			    cpu, target, limit);
	return -ERANGE;
}

void cadenza_pe_uncertain_cpu(unsigned int cpu)
{
	if (!pe_big_cpu(cpu))
		return;

	WRITE_ONCE(pe_uncertain, true);
	pe_kick();
	pe_notify();
	atomic_inc(&pe_rejected);
	pr_warn("cadenza-pe: CPU%u power state uncertain, holding safe ceiling\n", cpu);
}

void cadenza_pe_update_capacity(unsigned int cpu)
{
	struct sched_domain *sd;

	if (!smp_load_acquire(&pe_ready) || !cpumask_test_cpu(cpu, &pe_cpus))
		return;

	rcu_read_lock();
	cpu = cpumask_first_and(&pe_cpus, cpu_active_mask);
	if (cpu < nr_cpu_ids) {
		sd = rcu_dereference(per_cpu(sd_ea, cpu));
		if (sd && sd->child)
			update_group_capacity(sd->child, cpu);
	}
	rcu_read_unlock();
}

static void pe_track(int cpu, bool reserve)
{
	struct cpumask count;
	unsigned long flags;

	raw_spin_lock_irqsave(&pe_lock, flags);
	if (cpu >= 0) {
		if (reserve)
			cpumask_set_cpu(cpu, &pe_reserved);
		else
			cpumask_clear_cpu(cpu, &pe_reserved);
	}
	/* Idle CPUs can run a migrated task without another admission hook. */
	cpumask_and(&count, cpu_online_mask, &pe_cpus);
	cpumask_or(&count, &count, &pe_reserved);
	pe_reset_samples();
	smp_store_release(&pe_count, cpumask_weight(&count));
	raw_spin_unlock_irqrestore(&pe_lock, flags);
	pe_notify();
}

static int pe_refresh_policy(unsigned int cpu, bool frozen)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(50);
	int ret;

	if (!frozen) {
		/* Publish first, drain in-flight scaling, then refresh both governors. */
		ret = exynos_cpufreq_enforce_envelope(cpu);
		if (ret)
			return ret;
		do {
			ret = cpufreq_update_policy(cpu);
			if (!ret)
				break;
			usleep_range(1000, 2000);
		} while (time_before(jiffies, deadline));
		if (ret)
			return ret;
	}

	/* Drain ACME transitions and verify hardware, rather than policy->cur. */
	if (!exynos_cpufreq_check_hardware_max(cpu, cadenza_pe_ceiling(cpu)))
		return -EBUSY;
	cadenza_pe_update_capacity(cpu);
	return 0;
}

static void pe_reconcile(struct work_struct *work)
{
	unsigned long long idle[CADENZA_PE_MAX_CPUS];
	unsigned int cpu, i, nr = 0;
	unsigned long delay = 0;
	bool refresh, released = false;
	u64 epoch, start, now;
#ifndef CONFIG_EXYNOS_OCP
	bool ack, done = false;
#endif

	get_online_cpus();
	mutex_lock(&pe_pm_lock);
	cpu = cpumask_first_and(&pe_cpus, cpu_online_mask);
	if (pe_suspended || cpu >= nr_cpu_ids)
		goto out;

	refresh = atomic_xchg(&pe_dirty, 0);
	raw_spin_lock_irq(&pe_lock);
	epoch = pe_epoch;
#ifndef CONFIG_EXYNOS_OCP
	ack = pe_ack_pending;
	pe_ack_pending = false;
#endif
	raw_spin_unlock_irq(&pe_lock);

	/* First drain even a scale that was already inside CAL at IRQ time. */
	if (refresh) {
		pe_notify();
		if (pe_refresh_policy(cpu, false)) {
			pr_warn_ratelimited("cadenza-pe: retrying policy reconciliation\n");
			atomic_set(&pe_dirty, 1);
			delay = msecs_to_jiffies(50);
		}
	}
#ifndef CONFIG_EXYNOS_OCP
	if (ack && (smp_call_function_single(cpu, pe_ack, &done, 1) || !done)) {
		raw_spin_lock_irq(&pe_lock);
		pe_ack_pending = true;
		raw_spin_unlock_irq(&pe_lock);
		delay = msecs_to_jiffies(50);
	}
#endif
	if (!READ_ONCE(pe_held) || delay)
		goto out;

	/* Bracket remote NO_HZ reads. Do not charge iowait as idle. */
	start = ktime_to_us(ktime_get());
	for_each_cpu_and(i, &pe_cpus, cpu_online_mask)
		idle[nr++] = get_cpu_idle_time_us(i, NULL);
	now = ktime_to_us(ktime_get());

	raw_spin_lock_irq(&pe_lock);
	/* A concurrent warning invalidates even an otherwise complete window. */
	if (epoch == pe_epoch && !pe_ack_pending &&
	    pe_low_load(&pe_recovery, start, now, idle, nr)) {
		WRITE_ONCE(pe_held, false);
		pe_reset_samples();
		released = true;
	}
	raw_spin_unlock_irq(&pe_lock);
	if (released)
		pe_kick();
	else
		delay = msecs_to_jiffies(PE_SAMPLE_MS);
out:
	mutex_unlock(&pe_pm_lock);
	put_online_cpus();
	/* Never postpone an urgent kick queued while this worker was running. */
	if (delay)
		queue_delayed_work(system_highpri_wq, &pe_work, delay);
}

void __init cadenza_pe_start(void)
{
	/* Probe-time CPUFreq policy setup runs with scaling disabled. */
	smp_store_release(&pe_started, true);
	pe_kick();
}

static void pe_restore(int released)
{
	unsigned int cpu = cpumask_first_and(&pe_cpus, cpu_online_mask);

	pe_track(released, false);
	if (cpu < nr_cpu_ids && !READ_ONCE(pe_suspended)) {
		int ret = cpufreq_update_policy(cpu);

		if (ret)
			pe_kick();
		else
			cadenza_pe_update_capacity(cpu);
	}
}

static int pe_hotplug(struct notifier_block *nb, unsigned long action, void *data)
{
	unsigned int cpu = (unsigned long)data, online;
	int ret;

	if (!cpumask_test_cpu(cpu, &pe_cpus))
		return NOTIFY_OK;

	switch (action & ~CPU_TASKS_FROZEN) {
	case CPU_UP_PREPARE:
		if (READ_ONCE(pe_uncertain))
			return notifier_from_errno(-EBUSY);
		/* Publish the prospective limit before waiting for ACME. */
		pe_track(cpu, true);
		online = cpumask_first_and(&pe_cpus, cpu_online_mask);
		if (online >= nr_cpu_ids)
			break; /* No policy yet. Validate at the architecture boot hook. */
		ret = pe_refresh_policy(online, READ_ONCE(pe_suspended));
		if (ret) {
			/* A rejecting notifier does not receive CPU_UP_CANCELED. */
			pe_restore(cpu);
			atomic_inc(&pe_rejected);
			pr_warn_ratelimited("cadenza-pe: CPU%u prepare failed: %d\n", cpu, ret);
			/* The backend reserves -EIO for a failed physical CPU startup. */
			if (ret == -EIO)
				ret = -EBUSY;
			return notifier_from_errno(ret);
		}
		break;
	case CPU_ONLINE:
		if (!cpumask_test_cpu(cpu, &pe_reserved))
			cadenza_pe_uncertain_cpu(cpu);
		pe_track(cpu, false);
		if (READ_ONCE(pe_held))
			pe_kick();
		break;
	case CPU_DEAD:
	case CPU_UP_CANCELED:
		pe_restore(cpu);
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block pe_cpu_nb = {
	.notifier_call = pe_hotplug,
	.priority = INT_MAX - 1,
};

static int pe_pm(struct notifier_block *nb, unsigned long event, void *data)
{
	unsigned int cpu;
	int ret = 0;

	if (event != PM_SUSPEND_PREPARE && event != PM_POST_SUSPEND)
		return NOTIFY_OK;

	get_online_cpus();
	mutex_lock(&pe_pm_lock);
	if (event == PM_SUSPEND_PREPARE) {
		raw_spin_lock_irq(&pe_lock);
		pe_reset_samples();
		raw_spin_unlock_irq(&pe_lock);
		WRITE_ONCE(pe_suspended, true);
		cpu = cpumask_first_and(&pe_cpus, cpu_online_mask);
		if (cpu < nr_cpu_ids)
			ret = pe_refresh_policy(cpu, false);
		if (ret) {
			WRITE_ONCE(pe_suspended, false);
			pe_restore(-1);
			atomic_inc(&pe_rejected);
		}
	} else {
		WRITE_ONCE(pe_suspended, false);
	}
	mutex_unlock(&pe_pm_lock);
	put_online_cpus();
	if (!READ_ONCE(pe_suspended))
		pe_kick();
	pe_notify();

	return notifier_from_errno(ret);
}

static struct notifier_block pe_pm_nb = {
	.notifier_call = pe_pm,
	.priority = INT_MAX - 1, /* Before ACME suspend. */
};

static bool pe_has_opp(const struct cpufreq_frequency_table *table,
		       unsigned int freq)
{
	const struct cpufreq_frequency_table *entry;

	cpufreq_for_each_valid_entry(entry, table)
		if (entry->frequency == freq)
			return true;
	return false;
}

static enum pe_admission pe_select_profile(bool requested, bool supported,
					   unsigned int revision,
					   int ceiling_count,
					   const struct cpufreq_frequency_table *table)
{
	unsigned int candidate[CADENZA_PE_MAX_CPUS + 1];
	int i;

	pe_missing_opp = 0;
	if (!requested)
		return PE_NOT_REQUESTED;
	if (!supported || revision != 26)
		return PE_UNSUPPORTED_BOARD;
	if (ceiling_count == -ENOENT)
		return PE_MISSING_DT;
	if (ceiling_count != CADENZA_PE_MAX_CPUS)
		return PE_INVALID_DT;
	candidate[0] = pe_dt_ceilings[CADENZA_PE_MAX_CPUS - 1];
	memcpy(candidate + 1, pe_dt_ceilings, sizeof(pe_dt_ceilings));
	if (!cadenza_pe_limits_valid(candidate) || candidate[1] > pe_dt_max ||
	    candidate[1] > PE_OCP_LIMIT)
		return PE_INVALID_DT;
	if (!table || !pe_has_opp(table, pe_safe_limit)) {
		pe_missing_opp = pe_safe_limit;
		return PE_MISSING_OPP;
	}
	for (i = 1; i <= CADENZA_PE_MAX_CPUS; i++) {
		if (!pe_has_opp(table, candidate[i])) {
			pe_missing_opp = candidate[i];
			return PE_MISSING_OPP;
		}
	}

	memcpy(pe_limits, candidate, sizeof(pe_limits));
	return PE_ADMITTED;
}

static void __init pe_connect_warning(bool complete)
{
#ifndef CONFIG_EXYNOS_OCP
	int ret;
#endif

	if (pe_admission != PE_ADMITTED)
		return;

	if (!complete) {
		pe_admission = PE_PARTIAL_DOMAIN;
		return;
	}
	if (!smp_load_acquire(&pe_pmic_ready)) {
		pe_admission = PE_NO_IRQ;
		pr_warn("cadenza-pe: PMIC warning or M3 rail IRQs unavailable\n");
		return;
	}
#ifndef CONFIG_EXYNOS_OCP
	ret = pe_request_irq();
	if (ret) {
		pe_admission = PE_NO_IRQ;
		pr_warn("cadenza-pe: M3 warning IRQ unavailable (%d), holding safe limit\n", ret);
	} else {
		pe_warn_irq = true;
	}
#endif
}

int __init cadenza_pe_init(const struct cpumask *cpus, unsigned int cal_id,
			  struct device_node *domain,
			  const struct cpufreq_frequency_table *table)
{
	const struct cpufreq_frequency_table *entry;
	unsigned int revision = 0;
	bool safe_opp = false;
	int ceiling_count = -ENOENT, i, ret;

	WRITE_ONCE(pe_attempted, true);
	if (!cpus || !table ||
	    of_property_read_u32(domain, "max-freq", &pe_dt_max) || !pe_dt_max ||
	    of_property_read_u32(domain, "policy-max", &pe_dt_policy_max) || !pe_dt_policy_max ||
	    cpumask_weight(cpus) != CADENZA_PE_MAX_CPUS ||
	    !cpumask_subset(cpus, cpu_possible_mask) ||
	    cpumask_intersects(cpus, cpu_coregroup_mask(0)))
		return -EINVAL;

	pe_cal_max = cal_dfs_get_max_freq(cal_id);
	if (!pe_cal_max || pe_cal_max > INT_MAX)
		return -EINVAL;

	cpufreq_for_each_valid_entry(entry, table) {
		pe_table_max = max(pe_table_max, entry->frequency);
		if (entry->frequency <= min(pe_dt_policy_max, pe_safe_limit))
			safe_opp = true;
	}
	if (!safe_opp)
		return -ENODATA;

	for (i = 0; i < ARRAY_SIZE(pe_limits); i++)
		pe_limits[i] = pe_safe_limit;

	if (of_find_property(domain, "cadenza,protected-m3-ceilings-khz", NULL)) {
		ceiling_count = of_property_count_u32_elems(domain, "cadenza,protected-m3-ceilings-khz");
		if (ceiling_count == CADENZA_PE_MAX_CPUS &&
		    of_property_read_u32_array(domain, "cadenza,protected-m3-ceilings-khz",
					       pe_dt_ceilings, CADENZA_PE_MAX_CPUS))
			ceiling_count = -EINVAL;
	}
	of_property_read_u32(of_root, "model_info-hw_rev", &revision);
	pe_admission = pe_select_profile(IS_ENABLED(CONFIG_CADENZA_POWER_ENVELOPE_EXPERIMENTAL),
					 cadenza_pe_supported_board(),
					 revision, ceiling_count, table);
	/* A partial ACME mask cannot be repaired by a later online event. */
	if (pe_admission == PE_ADMITTED && !cpumask_subset(cpus, cpu_online_mask))
		pe_admission = PE_PARTIAL_DOMAIN;
	if (pe_admission != PE_NOT_REQUESTED && pe_admission != PE_ADMITTED)
		pr_warn("cadenza-pe: conservative fallback (%s, revision %u, missing OPP %u kHz)\n",
			pe_admission_name[pe_admission], revision, pe_missing_opp);
	pe_cal_id = cal_id;
	cpumask_copy(&pe_cpus, cpus);
	ret = register_pm_notifier(&pe_pm_nb);
	if (ret)
		return ret;

	cpu_maps_update_begin();
	pe_track(-1, false);
	ret = __register_cpu_notifier(&pe_cpu_nb);
	if (!ret) {
		pe_connect_warning(cpumask_subset(cpus, cpu_online_mask));
		if (pe_admission != PE_ADMITTED)
			for (i = 0; i < ARRAY_SIZE(pe_limits); i++)
				pe_limits[i] = pe_safe_limit;
		smp_store_release(&pe_ready, true);
	}
	cpu_maps_update_done();
	if (ret)
		goto unregister_pm;

	pr_info("cadenza-pe: ready, %s ceilings %u/%u/%u/%u kHz, applicable max %u kHz\n",
		pe_admission == PE_ADMITTED ? "experimental" : "conservative",
		pe_limits[1], pe_limits[2], pe_limits[3], pe_limits[4], pe_applicable_max());
	return 0;

unregister_pm:
	unregister_pm_notifier(&pe_pm_nb);
	return ret;
}

#ifdef CONFIG_DEBUG_FS
static int pe_show(struct seq_file *m, void *unused)
{
	unsigned int nominal, online, ceiling, policy_max, runtime_bound;
	int qos_max;
	u64 warnings[CADENZA_PE_SOURCES];
	unsigned int low_us, effective = 0;
	struct cpufreq_policy *policy;
	const struct cpufreq_frequency_table *entry;
	bool held, pending;
	struct cpumask mask;

	if (!smp_load_acquire(&pe_ready)) {
		seq_puts(m, "ready=0\n");
		return 0;
	}

	get_online_cpus();
	cpumask_and(&mask, &pe_cpus, cpu_online_mask);
	online = cpumask_first(&mask);
	policy = online < nr_cpu_ids ? cpufreq_cpu_get(online) : NULL;
	policy_max = policy ? READ_ONCE(policy->max) : 0;
	qos_max = pm_qos_request(PM_QOS_CLUSTER1_FREQ_MAX);
	raw_spin_lock_irq(&pe_lock);
	nominal = pe_nominal_limit();
	memcpy(warnings, pe_events, sizeof(warnings));
	held = pe_held;
	pending = pe_ack_pending;
	low_us = pe_recovery.low_us;
	raw_spin_unlock_irq(&pe_lock);
	ceiling = min(nominal, pe_applicable_max());
	runtime_bound = min(policy_max, ceiling);
	if (qos_max >= 0)
		runtime_bound = min(runtime_bound, (unsigned int)qos_max);
	if (policy) {
		if (policy->freq_table) {
			cpufreq_for_each_valid_entry(entry, policy->freq_table)
				if (entry->frequency <= runtime_bound)
					effective = max(effective, entry->frequency);
		}
		cpufreq_cpu_put(policy);
	}
	seq_printf(m, "ready=1 online=%*pbl online_count=%u protected_count=%u pending=%*pbl suspended=%d uncertain=%d rejected=%d\n",
		   cpumask_pr_args(&mask), cpumask_weight(&mask), READ_ONCE(pe_count),
		   cpumask_pr_args(&pe_reserved), READ_ONCE(pe_suspended),
		   READ_ONCE(pe_uncertain), atomic_read(&pe_rejected));
	seq_printf(m, "profile=%s nominal_khz=%u/%u/%u/%u applicable_nominal_khz=%u safe_limit_khz=%u static_max_khz=%u ceiling_khz=%u policy_max_khz=%u\n",
		   pe_admission == PE_ADMITTED ? "experimental" : "conservative",
		   pe_limits[1], pe_limits[2], pe_limits[3], pe_limits[4],
		   nominal, pe_safe_limit, pe_applicable_max(),
		   ceiling, policy_max);
	seq_printf(m, "dt_max_freq_khz=%u dt_policy_max_khz=%u cal_max_khz=%u qos_max_khz=%d runtime_upper_bound_khz=%u experimental_requested=%d admission=%s missing_opp_khz=%u\n",
		   pe_dt_max, pe_dt_policy_max,
		   pe_cal_max, qos_max, runtime_bound,
		   IS_ENABLED(CONFIG_CADENZA_POWER_ENVELOPE_EXPERIMENTAL),
		   pe_admission_name[pe_admission], pe_missing_opp);
	seq_printf(m, "enumerated_max_khz=%u dt_nominal_khz=%u/%u/%u/%u\n",
		   pe_table_max,
		   pe_dt_ceilings[0], pe_dt_ceilings[1],
		   pe_dt_ceilings[2], pe_dt_ceilings[3]);
	seq_printf(m, "effective_khz=%u warn_irq=%s cpu_warn=%llu buck2_ocp=%llu buck7_ocp=%llu ack_pending=%d held=%d low_us=%u required_us=%u\n",
		   effective, pe_warn_irq ? "direct" : IS_ENABLED(CONFIG_EXYNOS_OCP) ? "native" : "off",
		   warnings[CADENZA_PE_CPU_WARN], warnings[CADENZA_PE_BUCK2],
		   warnings[CADENZA_PE_BUCK7], pending, held, low_us, PE_RECOVERY_US);
	put_online_cpus();
	return 0;
}

static int pe_open(struct inode *inode, struct file *file)
{
	return single_open(file, pe_show, NULL);
}

static const struct file_operations pe_fops = {
	.open = pe_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int __init pe_debugfs_init(void)
{
	debugfs_create_file("cadenza_power_envelope", 0444, NULL, NULL, &pe_fops);
	return 0;
}
late_initcall(pe_debugfs_init);
#endif
