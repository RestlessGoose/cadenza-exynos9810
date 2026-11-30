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
#include <soc/samsung/cadenza-power-envelope.h>
#include <soc/samsung/cal-if.h>

#include "../../../kernel/sched/sched.h"
#include "cadenza-power-envelope-policy.h"

static struct cpumask pe_cpus, pe_reserved;
static DEFINE_RAW_SPINLOCK(pe_lock);
static unsigned int pe_limits[CADENZA_PE_MAX_CPUS + 1];
static unsigned int pe_board_max, pe_safe_limit, pe_cal_id;
static unsigned int pe_dt_max, pe_dt_policy_max, pe_cal_max;
static unsigned int pe_opp_max, pe_table_max;
static int pe_opp_max_status;
static unsigned int pe_dt_ceilings[CADENZA_PE_MAX_CPUS];
static unsigned int pe_count;
static bool pe_ready, pe_attempted, pe_suspended, pe_uncertain;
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

enum pe_admission {
	PE_NOT_REQUESTED,
	PE_UNSUPPORTED_BOARD,
	PE_STATIC_POLICY_MISMATCH,
	PE_MISSING_DT,
	PE_INVALID_DT,
	PE_MISSING_OPP,
	PE_ADMITTED,
};

static enum pe_admission pe_admission;
static unsigned int pe_missing_opp;
static const char * const pe_admission_name[] = {
	[PE_NOT_REQUESTED] = "not_requested",
	[PE_UNSUPPORTED_BOARD] = "unsupported_board",
	[PE_STATIC_POLICY_MISMATCH] = "static_policy_mismatch",
	[PE_MISSING_DT] = "missing_dt",
	[PE_INVALID_DT] = "invalid_dt",
	[PE_MISSING_OPP] = "missing_cal_opp",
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
	return cadenza_pe_limit(pe_limits, smp_load_acquire(&pe_count),
				pe_safe_limit,
				READ_ONCE(pe_uncertain) || READ_ONCE(pe_suspended));
}

static unsigned int pe_applicable_max(void)
{
	if (pe_admission == PE_ADMITTED)
		return pe_table_max;
	return min(pe_table_max, pe_board_max);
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
	pe_notify();
	atomic_inc(&pe_rejected);
	pr_warn("cadenza-pe: CPU%u power state uncertain, holding quad ceiling\n", cpu);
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

static int pe_policy(struct notifier_block *nb, unsigned long event, void *data)
{
	struct cpufreq_policy *policy = data;

	if (event == CPUFREQ_ADJUST && cpumask_test_cpu(policy->cpu, &pe_cpus))
		cpufreq_verify_within_limits(policy, 0, cadenza_pe_ceiling(policy->cpu));
	return NOTIFY_OK;
}

static struct notifier_block pe_policy_nb = {
	.notifier_call = pe_policy,
};

/* Fast hotplug can reserve a batch before any secondary starts. */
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
	cpumask_and(&count, cpu_online_mask, &pe_cpus);
	cpumask_or(&count, &count, &pe_reserved);
	smp_store_release(&pe_count, cpumask_weight(&count));
	raw_spin_unlock_irqrestore(&pe_lock, flags);
	pe_notify();
}

static int pe_refresh_policy(unsigned int cpu, bool frozen)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(50);
	int ret;

	if (!frozen) {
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

static void pe_restore(int released)
{
	unsigned int cpu = cpumask_first_and(&pe_cpus, cpu_online_mask);

	pe_track(released, false);
	if (cpu < nr_cpu_ids && !READ_ONCE(pe_suspended)) {
		int ret = cpufreq_update_policy(cpu);

		if (ret)
			pr_warn_ratelimited("cadenza-pe: policy refresh failed: %d\n", ret);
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
		pe_track(cpu, false);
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
	if (event == PM_SUSPEND_PREPARE) {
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
	put_online_cpus();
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

static enum pe_admission pe_select_profile(bool requested, bool crown_v06,
					   unsigned int revision,
					   int opp_max_status, int ceiling_count,
					   const struct cpufreq_frequency_table *table)
{
	unsigned int candidate[CADENZA_PE_MAX_CPUS + 1];
	int i;

	pe_missing_opp = 0;
	if (!requested)
		return PE_NOT_REQUESTED;
	if (!crown_v06 || revision != 26)
		return PE_UNSUPPORTED_BOARD;
	/* Replace only the known rev-26 static policy, preserving other DT limits. */
	if (pe_dt_max != 1924000 || pe_dt_policy_max != 1924000 ||
	    pe_safe_limit != min(pe_cal_max, 1794000U))
		return PE_STATIC_POLICY_MISMATCH;
	if (opp_max_status == -ENOENT || ceiling_count == -ENOENT)
		return PE_MISSING_DT;
	if ((opp_max_status && opp_max_status != -ENODATA) ||
	    ceiling_count != CADENZA_PE_MAX_CPUS)
		return PE_INVALID_DT;
	candidate[0] = pe_dt_ceilings[CADENZA_PE_MAX_CPUS - 1];
	memcpy(candidate + 1, pe_dt_ceilings, sizeof(pe_dt_ceilings));
	if (!cadenza_pe_limits_valid(candidate) || candidate[1] > pe_opp_max)
		return PE_INVALID_DT;
	if (opp_max_status == -ENODATA) {
		pe_missing_opp = pe_opp_max;
		return PE_MISSING_OPP;
	}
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

	/* On this DT, the dynamic count policy replaces the static ACME policy. */
	memcpy(pe_limits, candidate, sizeof(pe_limits));
	return PE_ADMITTED;
}

int __init cadenza_pe_init(const struct cpumask *cpus, unsigned int cal_id, struct device_node *domain,
			  unsigned int opp_max, int opp_max_status,
			  const struct cpufreq_frequency_table *table)
{
	static const char * const props[] = { "dual_freq", "triple_freq", "quad_freq" };
	const struct cpufreq_frequency_table *entry;
	struct device_node *node;
	unsigned long maximum;
	u32 value, revision = 0;
	int ceiling_count = -ENOENT, i, ret = -EINVAL;

	WRITE_ONCE(pe_attempted, true);
	if (!cpus || !table ||
	    of_property_read_u32(domain, "max-freq", &pe_dt_max) || !pe_dt_max ||
	    of_property_read_u32(domain, "policy-max", &pe_dt_policy_max) || !pe_dt_policy_max ||
	    cpumask_weight(cpus) != CADENZA_PE_MAX_CPUS ||
	    !cpumask_subset(cpus, cpu_possible_mask) ||
	    cpumask_intersects(cpus, cpu_coregroup_mask(0)))
		return -EINVAL;
	cpufreq_for_each_valid_entry(entry, table)
		pe_table_max = max(pe_table_max, entry->frequency);
	if (!pe_table_max)
		return -ENODATA;

	node = of_find_node_by_name(NULL, "hotplug_governor");
	if (!node)
		return -ENODEV;
	if (of_property_read_u32(node, "cal-id", &value) || value != cal_id)
		goto put_node;
	maximum = cal_dfs_get_max_freq(cal_id);
	if (!maximum || maximum > INT_MAX)
		goto put_node;
	pe_limits[1] = maximum;
	for (i = 0; i < ARRAY_SIZE(props); i++) {
		if (of_property_read_u32(node, props[i], &value) || !value)
			goto put_node;
		pe_limits[i + 2] = min_t(unsigned long, value, maximum);
	}
	pe_limits[0] = pe_limits[4];
	if (!cadenza_pe_limits_valid(pe_limits))
		goto put_node;

	pe_safe_limit = pe_limits[4];
	pe_cal_max = maximum;
	pe_board_max = min(pe_dt_max, pe_dt_policy_max);
	pe_opp_max = opp_max;
	pe_opp_max_status = opp_max_status;
	if (of_find_property(domain, "cadenza,protected-m3-ceilings-khz", NULL)) {
		ceiling_count = of_property_count_u32_elems(domain, "cadenza,protected-m3-ceilings-khz");
		if (ceiling_count == CADENZA_PE_MAX_CPUS &&
		    of_property_read_u32_array(domain, "cadenza,protected-m3-ceilings-khz",
					       pe_dt_ceilings, CADENZA_PE_MAX_CPUS))
			ceiling_count = -EINVAL;
	}
	of_property_read_u32(of_root, "model_info-hw_rev", &revision);
	pe_admission = pe_select_profile(IS_ENABLED(CONFIG_CADENZA_POWER_ENVELOPE_EXPERIMENTAL),
					 of_machine_is_compatible("Samsung, Crown rev0.6"),
					 revision, opp_max_status, ceiling_count, table);
	if (pe_admission != PE_NOT_REQUESTED && pe_admission != PE_ADMITTED)
		pr_warn("cadenza-pe: conservative fallback (%s, revision %u, missing OPP %u kHz)\n",
			pe_admission_name[pe_admission], revision, pe_missing_opp);
	pe_cal_id = cal_id;
	cpumask_copy(&pe_cpus, cpus);
	ret = cpufreq_register_notifier(&pe_policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		goto put_node;
	ret = register_pm_notifier(&pe_pm_nb);
	if (ret)
		goto unregister_policy;

	cpu_maps_update_begin();
	pe_track(-1, false);
	ret = __register_cpu_notifier(&pe_cpu_nb);
	if (!ret)
		smp_store_release(&pe_ready, true);
	cpu_maps_update_done();
	if (ret)
		goto unregister_pm;

	pr_info("cadenza-pe: ready, %s ceilings %u/%u/%u/%u kHz, applicable max %u kHz\n",
		pe_admission == PE_ADMITTED ? "experimental" : "conservative",
		pe_limits[1], pe_limits[2], pe_limits[3], pe_limits[4], pe_applicable_max());
	goto put_node;

unregister_pm:
	unregister_pm_notifier(&pe_pm_nb);
unregister_policy:
	cpufreq_unregister_notifier(&pe_policy_nb, CPUFREQ_POLICY_NOTIFIER);
put_node:
	of_node_put(node);
	return ret;
}

#ifdef CONFIG_DEBUG_FS
static const char *pe_opp_status_name(void)
{
	switch (pe_opp_max_status) {
	case 0:
		return "applied";
	case -ENOENT:
		return "missing_dt";
	case -ENODATA:
		return "missing_cal_opp";
	case -ERANGE:
		return "no_opp_at_or_below_cap";
	default:
		return "invalid_dt";
	}
}

static int pe_show(struct seq_file *m, void *unused)
{
	unsigned int nominal, online, ceiling, policy_max, runtime_bound;
	int qos_max;
	struct cpumask mask;

	if (!smp_load_acquire(&pe_ready)) {
		seq_puts(m, "ready=0\n");
		return 0;
	}

	get_online_cpus();
	cpumask_and(&mask, &pe_cpus, cpu_online_mask);
	online = cpumask_first(&mask);
	nominal = pe_nominal_limit();
	ceiling = min(nominal, pe_applicable_max());
	policy_max = online < nr_cpu_ids ? cpufreq_quick_get_max(online) : 0;
	qos_max = pm_qos_request(PM_QOS_CLUSTER1_FREQ_MAX);
	runtime_bound = min(policy_max, ceiling);
	if (qos_max >= 0)
		runtime_bound = min(runtime_bound, (unsigned int)qos_max);
	seq_printf(m, "ready=1 online=%*pbl online_count=%u protected_count=%u pending=%*pbl suspended=%d uncertain=%d rejected=%d\n",
		   cpumask_pr_args(&mask), cpumask_weight(&mask), READ_ONCE(pe_count),
		   cpumask_pr_args(&pe_reserved), READ_ONCE(pe_suspended),
		   READ_ONCE(pe_uncertain), atomic_read(&pe_rejected));
	seq_printf(m, "profile=%s nominal_khz=%u/%u/%u/%u applicable_nominal_khz=%u safe_limit_khz=%u board_max_khz=%u ceiling_khz=%u policy_max_khz=%u\n",
		   pe_admission == PE_ADMITTED ? "experimental" : "conservative",
		   pe_limits[1], pe_limits[2], pe_limits[3], pe_limits[4],
		   nominal, pe_safe_limit, pe_admission == PE_ADMITTED ? 0 : pe_board_max,
		   ceiling, policy_max);
	seq_printf(m, "dt_max_freq_khz=%u dt_policy_max_khz=%u board_guard=%s cal_max_khz=%u qos_max_khz=%d runtime_upper_bound_khz=%u experimental_requested=%d admission=%s missing_opp_khz=%u\n",
		   pe_dt_max, pe_dt_policy_max,
		   pe_admission == PE_ADMITTED ? "dynamic_policy" : "retained_dt",
		   pe_cal_max, qos_max, runtime_bound,
		   IS_ENABLED(CONFIG_CADENZA_POWER_ENVELOPE_EXPERIMENTAL),
		   pe_admission_name[pe_admission], pe_missing_opp);
	seq_printf(m, "opp_max_khz=%u enumerated_max_khz=%u opp_max_status=%s dt_nominal_khz=%u/%u/%u/%u\n",
		   pe_opp_max, pe_table_max, pe_opp_status_name(),
		   pe_dt_ceilings[0], pe_dt_ceilings[1],
		   pe_dt_ceilings[2], pe_dt_ceilings[3]);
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
