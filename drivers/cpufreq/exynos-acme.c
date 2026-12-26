/*
 * Copyright (c) 2016 Park Bumgyu, Samsung Electronics Co., Ltd <bumgyu.park@samsung.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * Exynos ACME(A Cpufreq that Meets Every chipset) driver implementation
 */

#define pr_fmt(fmt)	KBUILD_MODNAME ": " fmt

#include <linux/init.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/cpufreq.h>
#include <linux/exynos-cpufreq.h>
#include <linux/pm_opp.h>
#include <linux/exynos-ss.h>
#include <linux/cpu_cooling.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/suspend.h>

#include <soc/samsung/cal-if.h>
#include <soc/samsung/ect_parser.h>
#include <soc/samsung/cadenza-power-envelope.h>
#include <soc/samsung/exynos-cpu_hotplug.h>

#include "exynos-acme.h"

/*
 * list head of cpufreq domain
 */
LIST_HEAD(domains);

/*********************************************************************
 *                          HELPER FUNCTION                          *
 *********************************************************************/
static struct exynos_cpufreq_domain *find_domain(unsigned int cpu)
{
	struct exynos_cpufreq_domain *domain;

	list_for_each_entry(domain, &domains, list)
		if (cpumask_test_cpu(cpu, &domain->cpus))
			return domain;

	pr_err("cannot find cpufreq domain by cpu\n");
	return NULL;
}

static
struct exynos_cpufreq_domain *find_domain_pm_qos_class(int pm_qos_class)
{
	struct exynos_cpufreq_domain *domain;

	list_for_each_entry(domain, &domains, list)
		if (domain->pm_qos_min_class == pm_qos_class ||
			domain->pm_qos_max_class == pm_qos_class)
			return domain;

	pr_err("cannot find cpufreq domain by PM QoS class\n");
	return NULL;
}

struct
exynos_cpufreq_domain *find_domain_cpumask(const struct cpumask *mask)
{
	struct exynos_cpufreq_domain *domain;

	list_for_each_entry(domain, &domains, list)
		if (cpumask_intersects(mask, &domain->cpus))
			return domain;

	pr_err("cannot find cpufreq domain by cpumask\n");
	return NULL;
}

#ifdef CONFIG_SCHED_EMS
/* Called at model construction, after the built-in driver's device initcall. */
int exynos_cpufreq_qos_classes(const struct cpumask *cpus, unsigned int *min,
			      unsigned int *max, bool *dm_ready)
{
	struct exynos_cpufreq_domain *domain = find_domain_cpumask(cpus);

	if (!domain || !cpumask_equal(cpus, &domain->cpus) ||
	    !domain->pm_qos_min_class || !domain->pm_qos_max_class ||
	    domain->pm_qos_min_class >= PM_QOS_NUM_CLASSES ||
	    domain->pm_qos_max_class >= PM_QOS_NUM_CLASSES)
		return -EINVAL;

	*min = domain->pm_qos_min_class;
	*max = domain->pm_qos_max_class;
	*dm_ready = domain->ems_dm_ready;
	return 0;
}
#endif

struct list_head *get_domain_list(void)
{
	return &domains;
}

struct exynos_cpufreq_domain *first_domain(void)
{
	return list_first_entry(&domains,
			struct exynos_cpufreq_domain, list);
}

struct exynos_cpufreq_domain *last_domain(void)
{
	return list_last_entry(&domains,
			struct exynos_cpufreq_domain, list);
}

int exynos_cpufreq_domain_count(void)
{
	return list_empty(&domains) ? 0 : last_domain()->id + 1;
}

static void enable_domain(struct exynos_cpufreq_domain *domain)
{
	mutex_lock(&domain->lock);
	domain->enabled = true;
	mutex_unlock(&domain->lock);
}

static void disable_domain(struct exynos_cpufreq_domain *domain)
{
	mutex_lock(&domain->lock);
	domain->enabled = false;
	mutex_unlock(&domain->lock);
}

static bool static_governor(struct cpufreq_policy *policy)
{
	/*
	 * During cpu hotplug in sequence, governor can be empty for
	 * a while. In this case, we regard governor as default
	 * governor. Exynos never use static governor as default.
	 */
	if (!policy->governor)
		return false;

	if ((strcmp(policy->governor->name, "userspace") == 0)
		|| (strcmp(policy->governor->name, "performance") == 0)
		|| (strcmp(policy->governor->name, "powersave") == 0))
		return true;

	return false;
}

static unsigned int index_to_freq(struct cpufreq_frequency_table *table,
					unsigned int index)
{
	return table[index].frequency;
}

/*********************************************************************
 *                         FREQUENCY SCALING                         *
 *********************************************************************/
static unsigned int get_freq(struct exynos_cpufreq_domain *domain)
{
	unsigned int freq = (unsigned int)cal_dfs_get_rate(domain->cal_id);

	/* On changing state, CAL returns 0 */
	if (!freq)
		return domain->old;

	return freq;
}

static int set_freq(struct exynos_cpufreq_domain *domain,
					unsigned int target_freq)
{
	int err;

	exynos_ss_printk("ID %d: %d -> %d (%d)\n",
		domain->id, domain->old, target_freq, ESS_FLAG_IN);

	err = cal_dfs_set_rate(domain->cal_id, target_freq);
	if (err < 0)
		pr_err("failed to scale frequency of domain%d (%d -> %d)\n",
			domain->id, domain->old, target_freq);

	exynos_ss_printk("ID %d: %d -> %d (%d)\n",
		domain->id, domain->old, target_freq, ESS_FLAG_OUT);

	return err;
}

static unsigned int apply_pm_qos(struct exynos_cpufreq_domain *domain,
					struct cpufreq_policy *policy,
					unsigned int target_freq)
{
	unsigned int freq;
	int qos_min, qos_max;

	/*
	 * In case of static governor, it should garantee to scale to
	 * target, it does not apply PM QoS.
	 */
	if (static_governor(policy))
		return target_freq;

	qos_min = pm_qos_request(domain->pm_qos_min_class);
	qos_max = pm_qos_request(domain->pm_qos_max_class);

	if (qos_min < 0 || qos_max < 0)
		return target_freq;

	freq = max((unsigned int)qos_min, target_freq);
	freq = min((unsigned int)qos_max, freq);

	return freq;
}

static int pre_scale(void)
{
	return 0;
}

static int post_scale(void)
{
	return 0;
}

static int scale(struct exynos_cpufreq_domain *domain,
				struct cpufreq_policy *policy,
				unsigned int target_freq)
{
	int ret;
	struct cpufreq_freqs freqs = {
		.cpu		= policy->cpu,
		.old		= domain->old,
		.new		= target_freq,
		.flags		= 0,
	};

	cpufreq_freq_transition_begin(policy, &freqs);
	exynos_ss_freq(domain->id, domain->old, target_freq, ESS_FLAG_IN);

	ret = pre_scale();
	if (ret)
		goto fail_scale;

	/* Scale frequency by hooked function, set_freq() */
	ret = set_freq(domain, target_freq);
	if (ret)
		goto fail_scale;

	ret = post_scale();
	if (ret)
		goto fail_scale;

fail_scale:
	/* In scaling failure case, logs -1 to exynos snapshot */
	exynos_ss_freq(domain->id, domain->old, target_freq,
					ret < 0 ? ret : ESS_FLAG_OUT);
	cpufreq_freq_transition_end(policy, &freqs, ret);

	return ret;
}

static int exynos_cpufreq_target(struct cpufreq_policy *policy,
				unsigned int target_freq, unsigned int relation);

static int update_freq(struct exynos_cpufreq_domain *domain,
					 unsigned int freq, bool qos_max)
{
	struct cpufreq_policy *policy;
	int ret;
	struct cpumask mask;

	pr_debug("update frequency of domain%d to %d kHz\n",
						domain->id, freq);

	cpumask_and(&mask, &domain->cpus, cpu_online_mask);
	if (cpumask_empty(&mask))
		return -ENODEV;
	policy = cpufreq_cpu_get(cpumask_first(&mask));
	if (!policy)
		return -EINVAL;

	/*
	 * A maximum is mandatory even when the generic CPUFreq minimum or
	 * a static governor would short-circuit the reduction.
	 */
	if (qos_max) {
		ret = exynos_cpufreq_target(policy, freq, CPUFREQ_RELATION_H);
		/* DM may report a target even if its scaler failed. */
		if (!ret && !exynos_cpufreq_check_hardware_max(policy->cpu, freq))
			ret = -EBUSY;
	} else if (static_governor(policy)) {
		ret = 0;
	} else {
		ret = __cpufreq_driver_target(policy, freq, CPUFREQ_RELATION_H);
	}
	cpufreq_cpu_put(policy);

	return ret;
}

/*********************************************************************
 *                   EXYNOS CPUFREQ DRIVER INTERFACE                 *
 *********************************************************************/
static int exynos_cpufreq_driver_init(struct cpufreq_policy *policy)
{
	struct exynos_cpufreq_domain *domain = find_domain(policy->cpu);
	int ret;

	if (!domain)
		return -EINVAL;

	ret = cpufreq_table_validate_and_show(policy, domain->freq_table);
	if (ret) {
		pr_err("%s: invalid frequency table: %d\n", __func__, ret);
		return ret;
	}

	policy->cur = get_freq(domain);
	policy->cpuinfo.capacity_ref_freq = domain->capacity_ref_freq;
	policy->cpuinfo.transition_latency = TRANSITION_LATENCY;
	cpumask_copy(policy->cpus, &domain->cpus);

	pr_info("CPUFREQ domain%d registered\n", domain->id);

	return 0;
}

static unsigned int
exynos_cpufreq_opp_floor(const struct cpufreq_frequency_table *table,
			unsigned int max_freq)
{
	const struct cpufreq_frequency_table *entry;
	unsigned int floor = 0;

	cpufreq_for_each_valid_entry(entry, table)
		if (entry->frequency <= max_freq && entry->frequency > floor)
			floor = entry->frequency;

	return floor;
}

static unsigned int
exynos_cpufreq_qos_max(unsigned int max_freq, int qos_max)
{
	return qos_max < 0 ? max_freq : min(max_freq, (unsigned int)qos_max);
}

static unsigned int
exynos_cpufreq_limit_target(const struct cpufreq_frequency_table *table,
			   unsigned int target, unsigned int max_freq, int qos_max)
{
	max_freq = exynos_cpufreq_qos_max(max_freq, qos_max);
	return target <= max_freq ? target : exynos_cpufreq_opp_floor(table, max_freq);
}

unsigned int exynos_cpufreq_effective_max(struct exynos_cpufreq_domain *domain)
{
	unsigned int cpu = cpumask_first_and(&domain->cpus, cpu_online_mask);
	unsigned int max_freq, policy_max;
	int qos_max = pm_qos_request(domain->pm_qos_max_class);

	max_freq = exynos_cpufreq_qos_max(domain->max_freq, qos_max);
	if (cpu < nr_cpu_ids) {
		max_freq = min(max_freq, cadenza_pe_ceiling(cpu));
		policy_max = cpufreq_quick_get_max(cpu);
		if (policy_max)
			max_freq = min(max_freq, policy_max);
	}
	return exynos_cpufreq_opp_floor(domain->freq_table, max_freq);
}

static int exynos_cpufreq_verify(struct cpufreq_policy *policy)
{
	struct exynos_cpufreq_domain *domain = find_domain(policy->cpu);
	unsigned int ceiling = policy->max, max_opp;

	if (!domain)
		return -EINVAL;

	if (domain->pm_qos_max_class == PM_QOS_CLUSTER1_FREQ_MAX) {
		ceiling = min(ceiling, domain->policy_max_freq);
		ceiling = min(ceiling, cadenza_pe_ceiling(policy->cpu));
	}

	/* The generic verifier can round an empty interval above its cap. */
	max_opp = exynos_cpufreq_opp_floor(domain->freq_table, ceiling);
	if (!max_opp)
		return -ERANGE;
	cpufreq_verify_within_limits(policy, 0, max_opp);
	return cpufreq_frequency_table_verify(policy, domain->freq_table);
}

static unsigned int exynos_cpufreq_ap_max(struct exynos_cpufreq_domain *domain,
					  struct cpufreq_policy *policy)
{
	return min(READ_ONCE(policy->max), READ_ONCE(domain->transition_max_freq));
}

static int __exynos_cpufreq_target(struct cpufreq_policy *policy,
				  unsigned int target_freq,
				  unsigned int relation, bool exact)
{
	struct exynos_cpufreq_domain *domain = find_domain(policy->cpu);
	unsigned int planned = target_freq;
	int index;
	int ret = 0;

	if (!domain)
		return -EINVAL;

	mutex_lock(&domain->lock);

	if (!domain->enabled) {
		ret = exact ? -EAGAIN : 0;
		goto out;
	}

	if (domain->old != get_freq(domain)) {
		ret = -EIO;
		goto out;
	}

	if (!exact) {
		index = cpufreq_frequency_table_target(policy, target_freq, relation);
		if (index < 0) {
			ret = index;
			goto out;
		}
		target_freq = index_to_freq(domain->freq_table, index);
	}

	/* The selected row must also obey limits published during resolution. */
	target_freq = exynos_cpufreq_limit_target(domain->freq_table, target_freq,
			min(exynos_cpufreq_ap_max(domain, policy),
			    cadenza_pe_ceiling(policy->cpu)),
			pm_qos_request(domain->pm_qos_max_class));
	if (!target_freq) {
		ret = -ERANGE;
		goto out;
	}

	/* A changed ceiling invalidates the dependency plan. */
	if (exact && target_freq != planned) {
		ret = -EAGAIN;
		goto out;
	}

	/*
	 * Check the final table entry under the domain mutex, including a
	 * pending CPU-up reservation. A stale DM or QoS target can race it.
	 */
	ret = cadenza_pe_validate_scale(policy->cpu, target_freq);
	if (ret)
		goto out;

	/* Target is same as current, skip scaling */
	if (domain->old == target_freq)
		goto out;

	ret = scale(domain, policy, target_freq);
	if (ret)
		goto out;

	pr_debug("CPUFREQ domain%d frequency change %u kHz -> %u kHz\n",
			domain->id, domain->old, target_freq);

	domain->old = target_freq;

out:
	mutex_unlock(&domain->lock);

	return ret;
}

static int exynos_cpufreq_target(struct cpufreq_policy *policy,
				 unsigned int target_freq, unsigned int relation)
{
	struct exynos_cpufreq_domain *domain = find_domain(policy->cpu);
	unsigned int policy_min, policy_max;
	unsigned long freq;
	int pm_qos_min, pm_qos_max;

	if (!domain)
		return -EINVAL;

	target_freq = apply_pm_qos(domain, policy, target_freq);
	if (list_empty(&domain->dm_list))
		return __exynos_cpufreq_target(policy, target_freq, relation, false);

	policy_min = READ_ONCE(policy->min);
	pm_qos_min = pm_qos_request(domain->pm_qos_min_class);
	if (pm_qos_min >= 0)
		policy_min = max(policy_min, (unsigned int)pm_qos_min);

	policy_max = min(exynos_cpufreq_ap_max(domain, policy),
			 cadenza_pe_ceiling(policy->cpu));
	pm_qos_max = pm_qos_request(domain->pm_qos_max_class);
	policy_max = exynos_cpufreq_qos_max(policy_max, pm_qos_max);
	/* Send DM and ACPM an admitted rate when the ceiling is binding. */
	if (policy_max < domain->max_freq)
		policy_max = exynos_cpufreq_opp_floor(domain->freq_table, policy_max);
	if (!policy_max)
		return -ERANGE;

	freq = min(target_freq, policy_max);
	return policy_update_with_DM_CALL(domain->dm_type, min(policy_min, policy_max),
					 policy_max, &freq);
}

static unsigned int exynos_cpufreq_get(unsigned int cpu)
{
	struct exynos_cpufreq_domain *domain = find_domain(cpu);

	if (!domain)
		return 0;

	return get_freq(domain);
}

static int __exynos_cpufreq_suspend(struct exynos_cpufreq_domain *domain)
{
	unsigned int freq;

	if (!domain)
		return -EINVAL;

	/* To handle reboot faster, it does not thrrotle frequency of domain0 */
	if (system_state == SYSTEM_RESTART && domain->id != 0)
		freq = domain->min_freq;
	else
		freq = domain->resume_freq;

	pm_qos_update_request(&domain->min_qos_req, freq);
	pm_qos_update_request(&domain->max_qos_req, freq);

	/* To guarantee applying frequency, update_freq() is called explicitly */
	update_freq(domain, freq, false);

	/*
	 * Although cpufreq governor is stopped in cpufreq_suspend(),
	 * afterwards, frequency change can be requested by
	 * PM QoS. To prevent chainging frequency after
	 * cpufreq suspend, disable scaling for all domains.
	 */
	disable_domain(domain);

	return 0;
}

static int exynos_cpufreq_suspend(struct cpufreq_policy *policy)
{
	struct exynos_cpufreq_domain *domain = find_domain(policy->cpu);

	return __exynos_cpufreq_suspend(domain);
}

static int __exynos_cpufreq_resume(struct exynos_cpufreq_domain *domain)
{
	if (!domain)
		return -EINVAL;

	enable_domain(domain);

	pm_qos_update_request(&domain->min_qos_req, domain->min_freq);
	pm_qos_update_request(&domain->max_qos_req, domain->max_freq);

	return 0;
}

static int exynos_cpufreq_resume(struct cpufreq_policy *policy)
{
	struct exynos_cpufreq_domain *domain = find_domain(policy->cpu);

	return __exynos_cpufreq_resume(domain);
}

static int exynos_cpufreq_pm_notifier(struct notifier_block *notifier,
				       unsigned long pm_event, void *v)
{
	struct exynos_cpufreq_domain *domain;

	switch (pm_event) {
	case PM_SUSPEND_PREPARE:
		list_for_each_entry_reverse(domain, &domains, list)
			if (__exynos_cpufreq_suspend(domain))
				return NOTIFY_BAD;
		break;
	case PM_POST_SUSPEND:
		list_for_each_entry_reverse(domain, &domains, list)
			if (__exynos_cpufreq_resume(domain))
				return NOTIFY_BAD;
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block exynos_cpufreq_pm = {
	.notifier_call = exynos_cpufreq_pm_notifier,
};

static void exynos_cpufreq_get_freq_limits(struct cpufreq_policy *policy,
					   unsigned int *min_freq,
					   unsigned int *max_freq)
{
	struct exynos_cpufreq_domain *domain = find_domain(policy->cpu);
	int qos_min, qos_max;

	if (!domain)
		return;

	qos_min = pm_qos_request(domain->pm_qos_min_class);
	qos_max = pm_qos_request(domain->pm_qos_max_class);
	if (qos_min >= 0)
		*min_freq = max(*min_freq, (unsigned int)qos_min);
	*max_freq = min(*max_freq, cadenza_pe_ceiling(policy->cpu));
	*max_freq = exynos_cpufreq_qos_max(*max_freq, qos_max);
}

static struct cpufreq_driver exynos_driver = {
	.name		= "exynos_cpufreq",
	.flags		= CPUFREQ_STICKY | CPUFREQ_HAVE_GOVERNOR_PER_POLICY,
	.init		= exynos_cpufreq_driver_init,
	.verify		= exynos_cpufreq_verify,
	.target		= exynos_cpufreq_target,
	.get_freq_limits = exynos_cpufreq_get_freq_limits,
	.get		= exynos_cpufreq_get,
	.suspend	= exynos_cpufreq_suspend,
	.resume		= exynos_cpufreq_resume,
	.attr		= cpufreq_generic_attr,
};

/*********************************************************************
 *                      SUPPORT for DVFS MANAGER                     *
 *********************************************************************/
static int dm_cpu_select(void *ctx, u32 request, u32 ceiling, u32 *rate)
{
	struct exynos_cpufreq_domain *domain = ctx;
	struct cpufreq_frequency_table *entry;
	u32 best = UINT_MAX, floor = 0;

	/* Frozen domains retain their last committed skew vote. */
	if (!READ_ONCE(domain->enabled) ||
	    !cpumask_intersects(&domain->cpus, cpu_online_mask)) {
		*rate = READ_ONCE(domain->old);
		return *rate && *rate <= ceiling ? 0 : -EAGAIN;
	}

	ceiling = min(ceiling, exynos_cpufreq_effective_max(domain));
	ceiling = min(ceiling, READ_ONCE(domain->transition_max_freq));
	cpufreq_for_each_valid_entry(entry, domain->freq_table) {
		if (entry->frequency > ceiling)
			continue;
		floor = max(floor, entry->frequency);
		if (entry->frequency >= request)
			best = min(best, entry->frequency);
	}
	*rate = best == UINT_MAX ? floor : best;
	return *rate ? 0 : -ERANGE;
}

static int dm_cpu_apply(void *ctx, u32 constrained, u32 selected)
{
	struct exynos_cpufreq_domain *domain = ctx;
	unsigned int cpu = cpumask_first_and(&domain->cpus, cpu_online_mask);
	struct cpufreq_policy *policy;
	int ret;

	if (cpu >= nr_cpu_ids)
		return -EAGAIN;
	policy = cpufreq_cpu_get(cpu);
	if (!policy)
		return -ENODEV;
	ret = __exynos_cpufreq_target(policy, selected, CPUFREQ_RELATION_L, true);
	cpufreq_cpu_put(policy);
	return ret;
}

static int dm_cpu_read(void *ctx, u32 *rate)
{
	struct exynos_cpufreq_domain *domain = ctx;
	u32 observed;
	int ret = -EAGAIN;

	if (!cpumask_intersects(&domain->cpus, cpu_online_mask))
		return -EAGAIN;
	mutex_lock(&domain->lock);
	observed = cal_dfs_get_rate(domain->cal_id);
	if (observed && exynos_cpufreq_opp_floor(domain->freq_table, observed) == observed) {
		domain->old = observed;
		*rate = observed;
		ret = 0;
	}
	mutex_unlock(&domain->lock);
	return ret;
}

static const struct exynos_dm_ops dm_cpu_ops = {
	.select = dm_cpu_select,
	.apply = dm_cpu_apply,
	.read = dm_cpu_read,
};

/*********************************************************************
 *                       CPUFREQ PM QOS HANDLER                      *
 *********************************************************************/
static int need_update_freq(struct exynos_cpufreq_domain *domain,
			    int pm_qos_class, unsigned int freq)
{
	unsigned int cur;

	if (pm_qos_class == domain->pm_qos_max_class) {
		/*
		 * The vote is live already. Wait for a transition that passed
		 * the previous ceiling before deciding whether to downscale.
		 */
		mutex_lock(&domain->lock);
		cur = get_freq(domain);
		mutex_unlock(&domain->lock);
		return cur > freq;
	}

	if (pm_qos_class == domain->pm_qos_min_class)
		return get_freq(domain) < freq;

	return -EINVAL;
}

#ifdef CONFIG_CADENZA_POWER_ENVELOPE
/* Drain an old target, then use the mandatory QoS path even for a busy governor. */
int exynos_cpufreq_enforce_envelope(unsigned int cpu)
{
	struct exynos_cpufreq_domain *domain = find_domain(cpu);
	unsigned int limit;

	if (!domain)
		return -ENODEV;
	limit = exynos_cpufreq_effective_max(domain);
	if (!limit)
		return -ERANGE;
	if (need_update_freq(domain, domain->pm_qos_max_class, limit))
		return update_freq(domain, limit, true);
	return 0;
}
#endif

static int exynos_cpufreq_pm_qos_callback(struct notifier_block *nb,
					unsigned long val, void *v)
{
	int pm_qos_class = *((int *)v);
	struct exynos_cpufreq_domain *domain;
	int ret;

	pr_debug("update PM QoS class %d to %ld kHz\n", pm_qos_class, val);

	domain = find_domain_pm_qos_class(pm_qos_class);
	if (!domain)
		return NOTIFY_BAD;

	ret = need_update_freq(domain, pm_qos_class, val);
	if (ret < 0)
		return NOTIFY_BAD;
	if (!ret)
		return NOTIFY_OK;

	if (update_freq(domain, val, pm_qos_class == domain->pm_qos_max_class))
		return NOTIFY_BAD;

	return NOTIFY_OK;
}

/*********************************************************************
 *                       EXTERNAL EVENT HANDLER                      *
 *********************************************************************/
static int exynos_cpufreq_policy_callback(struct notifier_block *nb,
				unsigned long event, void *data)
{
	struct cpufreq_policy *policy = data;
	struct exynos_cpufreq_domain *domain = find_domain(policy->cpu);

	if (!domain)
		return NOTIFY_OK;

	if (event == CPUFREQ_NOTIFY) {
		/*
		 * Serialize with an in-flight ACME scaler before CPUFreq
		 * publishes the new policy limits and calls governor limits.
		 */
		mutex_lock(&domain->lock);
		WRITE_ONCE(domain->transition_max_freq, policy->max);
		mutex_unlock(&domain->lock);
	}

	return NOTIFY_OK;
}

static struct notifier_block exynos_cpufreq_policy_notifier = {
	.notifier_call = exynos_cpufreq_policy_callback,
};

static int exynos_cpufreq_cpu_up_callback(struct notifier_block *notifier,
					unsigned long action, void *hcpu)
{
	unsigned int cpu = (unsigned long)hcpu;
	struct exynos_cpufreq_domain *domain;
	struct cpumask mask;

	/*
	 * enable_nonboot_cpus() sends CPU_ONLINE_FROZEN notify event,
	 * but cpu_up() sends just CPU_ONLINE. We don't want that
	 * this callback does nothing before cpufreq_resume().
	 */
	if (action != CPU_ONLINE && action != CPU_DOWN_FAILED)
		return NOTIFY_OK;

	domain = find_domain(cpu);
	if (!domain)
		return NOTIFY_BAD;

	/*
	 * The first incomming cpu in domain enables frequency scaling
	 * and clears limit of frequency.
	 */
	cpumask_and(&mask, &domain->cpus, cpu_online_mask);
	if (cpumask_weight(&mask) == 1) {
		enable_domain(domain);
		pm_qos_update_request(&domain->max_qos_req, domain->max_freq);
	}

	return NOTIFY_OK;
}

static struct notifier_block __refdata exynos_cpufreq_cpu_up_notifier = {
	.notifier_call = exynos_cpufreq_cpu_up_callback,
	.priority = INT_MIN,
};

static int exynos_cpufreq_cpu_down_callback(struct notifier_block *notifier,
					unsigned long action, void *hcpu)
{
	unsigned int cpu = (unsigned long)hcpu;
	struct exynos_cpufreq_domain *domain;
	struct cpumask mask;

	/*
	 * disable_nonboot_cpus() sends CPU_DOWN_PREPARE_FROZEN notify
	 * event, but cpu_down() sends just CPU_DOWN_PREPARE. We don't
	 * want that this callback does nothing after cpufreq_suspend().
	 */
	if (action != CPU_DOWN_PREPARE)
		return NOTIFY_OK;

	domain = find_domain(cpu);
	if (!domain)
		return NOTIFY_BAD;

	/*
	 * The last outgoing cpu in domain limits frequency to minimum
	 * and disables frequency scaling.
	 */
	cpumask_and(&mask, &domain->cpus, cpu_online_mask);
	if (cpumask_weight(&mask) == 1) {
		pm_qos_update_request(&domain->max_qos_req, domain->min_freq);
		disable_domain(domain);
	}

	return NOTIFY_OK;
}

static struct notifier_block __refdata exynos_cpufreq_cpu_down_notifier = {
	.notifier_call = exynos_cpufreq_cpu_down_callback,
	/*
	 * This notifier should be perform before cpufreq_cpu_notifier.
	 */
	.priority = INT_MIN + 2,
};

/*********************************************************************
 *                       EXTERNAL REFERENCE APIs                     *
 *********************************************************************/
unsigned int exynos_cpufreq_get_max_freq(struct cpumask *mask)
{
	struct exynos_cpufreq_domain *domain = find_domain_cpumask(mask);

	return domain->max_freq;
}
EXPORT_SYMBOL(exynos_cpufreq_get_max_freq);

bool exynos_cpufreq_check_hardware_max(unsigned int cpu, unsigned long max)
{
	struct exynos_cpufreq_domain *domain = find_domain(cpu);
	unsigned long actual;
	bool allow;

	if (!domain)
		return false;

	mutex_lock(&domain->lock);
	actual = cal_dfs_get_rate(domain->cal_id);
	allow = actual && actual <= max && domain->old <= max;
	mutex_unlock(&domain->lock);

	return allow;
}

#ifdef CONFIG_SEC_BOOTSTAT
void sec_bootstat_get_cpuinfo(int *freq, int *online)
{
	int cpu;
	int cluster;
	struct exynos_cpufreq_domain *domain;

	get_online_cpus();
	*online = cpumask_bits(cpu_online_mask)[0];
	for_each_online_cpu(cpu) {
		domain = find_domain(cpu);
		if (!domain)
			continue;

		cluster = 0;
		if (domain->dm_type == DM_CPU_CL1)
			cluster = 1;

		freq[cluster] = get_freq(domain);
	}
	put_online_cpus();
}
#endif

/*********************************************************************
 *                  INITIALIZE EXYNOS CPUFREQ DRIVER                 *
 *********************************************************************/
static void print_domain_info(struct exynos_cpufreq_domain *domain)
{
	int i;
	char buf[10];

	pr_info("CPUFREQ of domain%d cal-id : %#x\n",
			domain->id, domain->cal_id);

	scnprintf(buf, sizeof(buf), "%*pbl", cpumask_pr_args(&domain->cpus));
	pr_info("CPUFREQ of domain%d sibling cpus : %s\n",
			domain->id, buf);

	pr_info("CPUFREQ of domain%d boot freq = %d kHz, resume freq = %d kHz\n",
			domain->id, domain->boot_freq, domain->resume_freq);

	pr_info("CPUFREQ of domain%d max freq : %d kHz, min freq : %d kHz\n",
			domain->id,
			domain->max_freq, domain->min_freq);

	pr_info("CPUFREQ of domain%d PM QoS max-class-id : %d, min-class-id : %d\n",
			domain->id,
			domain->pm_qos_max_class, domain->pm_qos_min_class);

	pr_info("CPUFREQ of domain%d table size = %d\n",
			domain->id, domain->table_size);

	for (i = 0; i < domain->table_size; i++) {
		if (domain->freq_table[i].frequency == CPUFREQ_ENTRY_INVALID)
			continue;

		pr_info("CPUFREQ of domain%d : L%2d  %7d kHz\n",
			domain->id,
			domain->freq_table[i].driver_data,
			domain->freq_table[i].frequency);
	}
}

static __init void set_policy(struct exynos_cpufreq_domain *domain)
{
	struct cpufreq_policy *policy;
	u32 max;

	policy = cpufreq_cpu_get_raw(cpumask_first(&domain->cpus));
	/* CL1 applies its DT policy maximum through the normal verifier. */
	if (!policy || domain->pm_qos_max_class == PM_QOS_CLUSTER1_FREQ_MAX)
		return;
	if (!of_property_read_u32(domain->dn, "policy-max", &max))
		policy->max = max;
}

static __init void init_sysfs(void) { }

static bool exynos_cpufreq_rate_valid(unsigned long rate, unsigned int min_freq,
				      unsigned int max_freq)
{
	return rate >= min_freq && rate <= max_freq;
}

static unsigned int exynos_cpufreq_cal_floor(const unsigned long *rates,
					     unsigned int count,
					     unsigned int min_freq,
					     unsigned int max_freq)
{
	unsigned int i, floor = 0;

	for (i = 0; i < count; i++)
		if (exynos_cpufreq_rate_valid(rates[i], min_freq, max_freq) && rates[i] > floor)
			floor = rates[i];
	return floor;
}

static unsigned int exynos_cpufreq_compact_dm_table(struct exynos_dm_freq *rows,
				const struct cpufreq_frequency_table *table, unsigned int size)
{
	unsigned int i, count = 0;

	for (i = 0; i < size; i++)
		if (table[i].frequency != CPUFREQ_ENTRY_INVALID)
			rows[count++] = rows[i];
	return count;
}

static int exynos_cpufreq_extra_opp_index(const unsigned long *rates,
					 unsigned int count, unsigned int rate,
					 unsigned int min, unsigned int max)
{
	int index = -ENODATA;
	unsigned int i;

	if (!rate || rate < min || rate > max)
		return -ERANGE;

	for (i = 0; i < count; i++) {
		if (rates[i] != rate)
			continue;
		if (index >= 0)
			return -EINVAL;
		index = i;
	}

	return index;
}

static __init void init_extra_opps(struct exynos_cpufreq_domain *domain,
				   const unsigned long *rates, struct device *dev,
				   bool high)
{
	const char *name = high ? "cadenza,extra-high-opp-khz" :
				  "cadenza,extra-low-opp-khz";
	const struct property *prop;
	const __be32 *allowlist;
	unsigned int qos_class, cal_min, lower, upper, prev = 0;
	int bytes, count, i;

	prop = of_find_property(domain->dn, name, NULL);
	if (!prop)
		return;

	allowlist = prop->value;
	bytes = prop->length;
	if (of_property_read_u32(domain->dn, "pm_qos-max-class", &qos_class) ||
	    (qos_class != PM_QOS_CLUSTER0_FREQ_MAX &&
	     (high || qos_class != PM_QOS_CLUSTER1_FREQ_MAX)) ||
	    !allowlist || bytes <= 0 || bytes % sizeof(*allowlist))
		goto malformed;

	count = bytes / sizeof(*allowlist);
	if (count > domain->table_size)
		goto malformed;
	for (i = 0; i < count; i++) {
		unsigned int rate = be32_to_cpu(allowlist[i]);

		if (rate <= prev)
			goto malformed;
		prev = rate;
	}

	cal_min = cal_dfs_get_min_freq(domain->cal_id);
	if (!cal_min || cal_min > domain->base_max_freq ||
	    !domain->base_min_freq || domain->base_min_freq > domain->base_max_freq ||
	    (high && domain->capacity_ref_freq <= domain->base_max_freq))
		goto malformed;

	/* CL0 board exceptions extend ACME's enumeration while leaving CAL intact. */
	lower = high ? domain->base_max_freq + 1 :
		       (qos_class == PM_QOS_CLUSTER0_FREQ_MAX ? 1 : cal_min);
	upper = high ? domain->capacity_ref_freq : domain->base_min_freq - 1;
	for (i = 0; i < count; i++) {
		unsigned int rate = be32_to_cpu(allowlist[i]);
		unsigned int voltage;
		int index, ret;

		index = exynos_cpufreq_extra_opp_index(rates, domain->table_size,
						     rate, lower, upper);
		if (index < 0) {
			pr_warn("domain%d: rejected extra OPP %u kHz: %d\n",
				domain->id, rate, index);
			continue;
		}

		ret = cal_dfs_get_opp_voltage(domain->cal_id, rate, &voltage);
		if (ret) {
			pr_warn("domain%d: no valid FVMAP pair for %u kHz: %d\n",
				domain->id, rate, ret);
			continue;
		}

		ret = dev ? dev_pm_opp_add(dev, rate * 1000UL, voltage) : -ENODEV;
		if (ret) {
			pr_warn("domain%d: failed to register extra OPP %u kHz: %d\n",
				domain->id, rate, ret);
			continue;
		}

		domain->freq_table[index].frequency = rate;
		if (high)
			domain->max_freq = max(domain->max_freq, rate);
		else
			domain->min_freq = min(domain->min_freq, rate);
		pr_info("domain%d: admitted extra OPP %u kHz at %u uV\n",
			domain->id, rate, voltage);
	}
	return;

malformed:
	pr_warn("domain%d: invalid %s allowlist or bounds\n", domain->id, name);
}

static __init int init_table(struct exynos_cpufreq_domain *domain, bool cl1)
{
	unsigned int index, admitted_min = UINT_MAX, admitted_max = 0;
	unsigned long *table;
	unsigned int *volt_table;
	struct exynos_cpufreq_dm *dm;
	struct exynos_ufc *ufc;
	struct device *dev;
	int ret = 0;

	/*
	 * Initialize frequency and voltage table of domain.
	 * Allocate temporary table to get DVFS table from CAL.
	 * Deliver this table to CAL API, then CAL fills the information.
	 */
	table = kzalloc(sizeof(unsigned long) * domain->table_size, GFP_KERNEL);
	if (!table)
		return -ENOMEM;

	volt_table = kzalloc(sizeof(unsigned int) * domain->table_size, GFP_KERNEL);
	if (!volt_table) {
		ret = -ENOMEM;
		goto free_table;
	}

	cal_dfs_get_rate_table(domain->cal_id, table);
	cal_dfs_get_asv_table(domain->cal_id, volt_table, domain->table_size);

	if (cl1) {
		/* Preserve normalization when max-freq filters the M3 OPP table. */
		domain->capacity_ref_freq = exynos_cpufreq_cal_floor(table, domain->table_size,
						domain->min_freq, domain->capacity_ref_freq);
		domain->max_freq = exynos_cpufreq_cal_floor(table, domain->table_size,
						domain->min_freq, domain->max_freq);
	}
	if (!domain->max_freq) {
		ret = -ERANGE;
		goto free_volt_table;
	}

	domain->base_max_freq = domain->max_freq;
	dev = get_cpu_device(cpumask_first_and(&domain->cpus, cpu_online_mask));
	domain->opp_dev = dev;
	init_extra_opps(domain, table, dev, false);
	init_extra_opps(domain, table, dev, true);
	for (index = 0; index < domain->table_size; index++) {
		domain->freq_table[index].driver_data = index;

		if (exynos_cpufreq_rate_valid(table[index], domain->base_min_freq,
						   domain->base_max_freq)) {
			unsigned int voltage = volt_table[index];
			int err = 0;

			if (cl1)
				err = cal_dfs_get_opp_voltage(domain->cal_id, table[index], &voltage);
			if (!err && dev)
				err = dev_pm_opp_add(dev, table[index] * 1000UL, voltage);
			if (cl1 && (err || !dev)) {
				pr_warn("domain%d: rejected M3 OPP %lu kHz: %d\n",
					domain->id, table[index], err ?: -ENODEV);
				domain->freq_table[index].frequency = CPUFREQ_ENTRY_INVALID;
			} else {
				domain->freq_table[index].frequency = table[index];
				admitted_max = max_t(unsigned int, admitted_max, table[index]);
			}
		} else if (!domain->freq_table[index].frequency) {
			domain->freq_table[index].frequency = CPUFREQ_ENTRY_INVALID;
		}
		if (domain->freq_table[index].frequency != CPUFREQ_ENTRY_INVALID)
			admitted_min = min(admitted_min, domain->freq_table[index].frequency);

		/* Initialize table of DVFS manager constraint */
		list_for_each_entry(dm, &domain->dm_list, list)
			dm->c.freq_table[index].master_freq = table[index];

		/* Initialize table of UFC */
		list_for_each_entry(ufc, &domain->ufc_list, list)
			ufc->info.freq_table[index].master_freq =
					domain->freq_table[index].frequency;

	}
	domain->freq_table[index].driver_data = index;
	domain->freq_table[index].frequency = CPUFREQ_TABLE_END;

	ret = 0;
	if (cl1) {
		if (!admitted_max) {
			ret = -ENODATA;
			goto free_volt_table;
		}
		domain->base_max_freq = domain->max_freq = admitted_max;
		domain->min_freq = admitted_min;
	}

free_volt_table:
	kfree(volt_table);

free_table:
	kfree(table);

	return ret;
}

static __init void set_boot_qos(struct exynos_cpufreq_domain *domain)
{
	unsigned int boot_qos, val;
	struct device_node *dn = domain->dn;

	/*
	 * Use the original domain ceiling during the boot QoS window, or a
	 * lower pm_qos-booting limit from DT.
	 */
	boot_qos = domain->base_max_freq;
	if (!of_property_read_u32(dn, "pm_qos-booting", &val))
		boot_qos = min(boot_qos, val);

	pm_qos_update_request_timeout(&domain->min_qos_req,
			boot_qos, 40 * USEC_PER_SEC);
	pm_qos_update_request_timeout(&domain->max_qos_req,
			boot_qos, 40 * USEC_PER_SEC);

}

static __init int init_pm_qos(struct exynos_cpufreq_domain *domain,
					struct device_node *dn)
{
	int ret;

	ret = of_property_read_u32(dn, "pm_qos-min-class",
					&domain->pm_qos_min_class);
	if (ret)
		return ret;

	ret = of_property_read_u32(dn, "pm_qos-max-class",
					&domain->pm_qos_max_class);
	if (ret)
		return ret;

	domain->pm_qos_min_notifier.notifier_call = exynos_cpufreq_pm_qos_callback;
	domain->pm_qos_min_notifier.priority = INT_MAX;
	domain->pm_qos_max_notifier.notifier_call = exynos_cpufreq_pm_qos_callback;
	domain->pm_qos_max_notifier.priority = INT_MAX;
	/* Let the CL1 policy refresh queue before a transition can stop the chain. */
	if (IS_ENABLED(CONFIG_SCHED_EMS_CL1_BUDGET) &&
	    domain->pm_qos_max_class == PM_QOS_CLUSTER1_FREQ_MAX)
		domain->pm_qos_max_notifier.priority--;

	pm_qos_add_notifier(domain->pm_qos_min_class,
				&domain->pm_qos_min_notifier);
	pm_qos_add_notifier(domain->pm_qos_max_class,
				&domain->pm_qos_max_notifier);

	pm_qos_add_request(&domain->min_qos_req,
			domain->pm_qos_min_class, domain->min_freq);
	pm_qos_add_request(&domain->max_qos_req,
			domain->pm_qos_max_class, domain->max_freq);
	return 0;
}

static int init_constraint_table_ect(struct exynos_cpufreq_domain *domain,
					struct exynos_cpufreq_dm *dm,
					struct device_node *dn)
{
	struct ect_minlock_header *block;
	struct ect_minlock_domain *ect_domain;
	const char *ect_name;
	unsigned int index, c_index;
	unsigned int base_vote = 0;
	bool valid_row = false;
	int ret;

	if (dm->c.constraint_dm_type != DM_MIF)
		return -EINVAL;

	ret = of_property_read_string(dn, "ect-name", &ect_name);
	if (ret)
		return ret;

	block = ect_get_block(BLOCK_MINLOCK);
	if (!block || block->num_of_domain <= 0 || !block->domain_list)
		return -ENODEV;

	ect_domain = ect_minlock_get_domain(block, (char *)ect_name);
	/* Note9 ECT can omit CL0 skew while DT still describes it. */
	if (!ect_domain && domain->dm_type == DM_CPU_CL0 &&
	    dm->c.constraint_type == CONSTRAINT_MIN &&
	    !strcmp(dn->name, "mif-skew") && !strcmp(ect_name, "dvfs_cpucl0"))
		return -ENOENT;
	if (!ect_domain || ect_domain->num_of_level <= 0 || !ect_domain->level)
		return -ENODEV;

	for (index = 0; index < domain->table_size; index++) {
		unsigned int freq = domain->freq_table[index].frequency;

		for (c_index = 0; c_index < ect_domain->num_of_level; c_index++) {
			/* find row same as frequency */
			if (freq == ect_domain->level[c_index].main_frequencies) {
				dm->c.freq_table[index].constraint_freq
					= ect_domain->level[c_index].sub_frequencies;
				valid_row = true;
				break;
			}
		}

		/*
		 * Due to higher levels of constraint_freq should not be NULL,
		 * they should be filled with highest value of sub_frequencies of ect
		 * until finding first(highest) domain frequency fit with main_frequeucy of ect.
		 */
		if (!valid_row)
			dm->c.freq_table[index].constraint_freq
				= ect_domain->level[0].sub_frequencies;

		if (freq == domain->base_min_freq)
			base_vote = dm->c.freq_table[index].constraint_freq;
		/* Preserve the old CL0 floor vote when ECT lacks a new row. */
		if (domain->pm_qos_max_class == PM_QOS_CLUSTER0_FREQ_MAX &&
		    freq < domain->base_min_freq &&
		    c_index == ect_domain->num_of_level)
			dm->c.freq_table[index].constraint_freq = base_vote;
	}

	return 0;
}

static int init_constraint_table_dt(struct exynos_cpufreq_domain *domain,
					struct exynos_cpufreq_dm *dm,
					struct device_node *dn)
{
	struct exynos_dm_freq *table;
	int size, index, c_index;

	/*
	 * A DVFS Manager table row consists of CPU and MIF frequency
	 * value, the size of a row is 64bytes. Divide size in half when
	 * table is allocated.
	 */
	size = of_property_count_u32_elems(dn, "table");
	if (size <= 0 || size % 2)
		return -EINVAL;

	table = kcalloc(size / 2, sizeof(*table), GFP_KERNEL);
	if (!table)
		return -ENOMEM;

	if (of_property_read_u32_array(dn, "table", (unsigned int *)table, size)) {
		kfree(table);
		return -EINVAL;
	}
	for (index = 0; index < domain->table_size; index++) {
		unsigned int freq = domain->freq_table[index].frequency;

		if (freq == CPUFREQ_ENTRY_INVALID)
			continue;

		for (c_index = 0; c_index < size / 2; c_index++) {
			/* find row same or nearby frequency */
			if (freq <= table[c_index].master_freq)
				dm->c.freq_table[index].constraint_freq
					= table[c_index].constraint_freq;

			if (freq >= table[c_index].master_freq)
				break;

		}
	}

	kfree(table);
	return 0;
}

static int init_dm(struct exynos_cpufreq_domain *domain,
				struct device_node *dn)
{
	struct device_node *root, *child;
	struct exynos_cpufreq_dm *dm;
	int ret;

	if (list_empty(&domain->dm_list))
		return 0;

	ret = of_property_read_u32(dn, "dm-type", &domain->dm_type);
	if (ret)
		return ret;

	ret = exynos_dm_data_init(domain->dm_type, domain->min_freq,
				domain->max_freq, domain->old);
	if (ret)
		return ret;

	root = of_get_child_by_name(dn, "dm-constraints");
	dm = list_first_entry(&domain->dm_list, struct exynos_cpufreq_dm, list);
	for_each_child_of_node(root, child) {
		ret = of_property_read_u32(child, "const-type", &dm->c.constraint_type);
		if (ret)
			goto fail;
		ret = of_property_read_u32(child, "dm-type", &dm->c.constraint_dm_type);
		if (ret)
			goto fail;

		dm->c.guidance = of_property_read_bool(child, "guidance");
		dm->c.optional = !dm->c.guidance && !strcmp(child->name, "mif-perf");
		if (dm->c.guidance) {
			ret = init_constraint_table_ect(domain, dm, child);
			if (ret == -ENOENT)
				goto next_constraint;
		} else {
			ret = init_constraint_table_dt(domain, dm, child);
		}
		if (ret)
			goto fail;

		dm->c.table_length = exynos_cpufreq_compact_dm_table(dm->c.freq_table,
						domain->freq_table, domain->table_size);
		ret = register_exynos_dm_constraint_table(domain->dm_type, &dm->c);
		if (ret)
			goto fail;
next_constraint:
		dm = list_next_entry(dm, list);
	}
	ret = register_exynos_dm_freq_scaler(domain->dm_type, &dm_cpu_ops, domain);
	domain->dm_registered = !ret;
fail:
	of_node_put(child);
	of_node_put(root);
	return ret;
}

static __init int init_domain(struct exynos_cpufreq_domain *domain,
					struct device_node *dn)
{
	unsigned int val;
	bool cl1;
	int ret;

	mutex_init(&domain->lock);

	domain->max_freq = cal_dfs_get_max_freq(domain->cal_id);
	domain->min_freq = cal_dfs_get_min_freq(domain->cal_id);
	cl1 = !of_property_read_u32(dn, "pm_qos-max-class", &val) &&
	      val == PM_QOS_CLUSTER1_FREQ_MAX;
	if (cl1)
		domain->capacity_ref_freq = domain->max_freq;

	if (!of_property_read_u32(dn, "max-freq", &val))
		domain->max_freq = min(domain->max_freq, val);
	if (!of_property_read_u32(dn, "min-freq", &val))
		domain->min_freq = max(domain->min_freq, val);
	domain->base_min_freq = domain->min_freq;
	/*
	 * The CL0 accounting reference describes the DT curves. Keep it fixed
	 * when the live OPP table or a thermal / QoS cap has a lower maximum.
	 */
	if (!of_property_read_u32(dn, "pm_qos-max-class", &val) &&
	    val == PM_QOS_CLUSTER0_FREQ_MAX &&
	    of_find_property(dn, "cadenza,capacity-ref-khz", NULL)) {
		if (of_property_count_u32_elems(dn, "cadenza,capacity-ref-khz") == 1 &&
		    !of_property_read_u32(dn, "cadenza,capacity-ref-khz", &val) &&
		    val && val >= domain->max_freq && val <= INT_MAX)
			domain->capacity_ref_freq = val;
		else
			pr_warn("domain%d: invalid fixed capacity reference\n", domain->id);
	}

	domain->boot_freq = cal_dfs_get_boot_freq(domain->cal_id);
	domain->resume_freq = cal_dfs_get_resume_freq(domain->cal_id);

	ufc_domain_init(domain);

	ret = init_table(domain, cl1);
	if (ret)
		return ret;

	domain->transition_max_freq = domain->max_freq;
	if (cl1) {
		domain->policy_max_freq = domain->max_freq;
		if (!of_property_read_u32(dn, "policy-max", &val))
			domain->policy_max_freq = min(domain->policy_max_freq, val);
	}

	domain->old = get_freq(domain);

	/* Initialize PM QoS */
	ret = init_pm_qos(domain, dn);
	if (ret)
		return ret;

	ret = init_dm(domain, dn);
	if (ret) {
		pm_qos_remove_notifier(domain->pm_qos_min_class, &domain->pm_qos_min_notifier);
		pm_qos_remove_notifier(domain->pm_qos_max_class, &domain->pm_qos_max_notifier);
		pm_qos_remove_request(&domain->min_qos_req);
		pm_qos_remove_request(&domain->max_qos_req);
		return ret;
	}
#ifdef CONFIG_SCHED_EMS
	domain->ems_dm_ready = IS_ENABLED(CONFIG_EXYNOS_DVFS_MANAGER) &&
			       !ret && !list_empty(&domain->dm_list);
#endif

	pr_info("Complete to initialize cpufreq-domain%d\n", domain->id);

	return 0;
}

static __init int early_init_domain(struct exynos_cpufreq_domain *domain,
					struct device_node *dn)
{
	const char *buf;
	int ret;

	/* Initialize list head of DVFS Manager constraints */
	INIT_LIST_HEAD(&domain->dm_list);
	INIT_LIST_HEAD(&domain->ufc_list);

	ret = of_property_read_u32(dn, "cal-id", &domain->cal_id);
	if (ret)
		return ret;

	/* Get size of frequency table from CAL */
	domain->table_size = cal_dfs_get_lv_num(domain->cal_id);

	/* Get cpumask which belongs to domain */
	ret = of_property_read_string(dn, "sibling-cpus", &buf);
	if (ret)
		return ret;
	cpulist_parse(buf, &domain->cpus);
	cpumask_and(&domain->cpus, &domain->cpus, cpu_online_mask);
	if (cpumask_weight(&domain->cpus) == 0)
		return -ENODEV;

	return 0;
}

static __init void __free_domain(struct exynos_cpufreq_domain *domain)
{
	struct exynos_cpufreq_dm *dm;

	while (!list_empty(&domain->dm_list)) {
		dm = list_last_entry(&domain->dm_list,
				struct exynos_cpufreq_dm, list);
		if (dm->c.registered)
			unregister_exynos_dm_constraint_table(domain->dm_type, &dm->c);
		list_del(&dm->list);
		kfree(dm->c.freq_table);
		kfree(dm);
	}

	kfree(domain->freq_table);
	kfree(domain);
}

static __init void free_domain(struct exynos_cpufreq_domain *domain)
{
	list_del(&domain->list);
	if (domain->dm_registered)
		unregister_exynos_dm_freq_scaler(domain->dm_type);

	__free_domain(domain);
}

static __init struct exynos_cpufreq_domain *alloc_domain(struct device_node *dn)
{
	struct exynos_cpufreq_domain *domain;
	struct device_node *root, *child;

	domain = kzalloc(sizeof(struct exynos_cpufreq_domain), GFP_KERNEL);
	if (!domain)
		return NULL;

	/*
	 * early_init_domain() initailize the domain information requisite
	 * to allocate domain and table.
	 */
	if (early_init_domain(domain, dn))
		goto free;

	/*
	 * Allocate frequency table.
	 * Last row of frequency table must be set to CPUFREQ_TABLE_END.
	 * Table size should be one larger than real table size.
	 */
	domain->freq_table =
		kzalloc(sizeof(struct cpufreq_frequency_table)
				* (domain->table_size + 1), GFP_KERNEL);
	if (!domain->freq_table)
		goto free;

	/*
	 * Allocate DVFS Manager constraints.
	 * Constraints are needed only by DVFS Manager, these are not
	 * created when DVFS Manager is disabled. If constraints does
	 * not exist, driver does scaling without DVFS Manager.
	 */
#ifndef CONFIG_EXYNOS_DVFS_MANAGER
	return domain;
#endif

	root = of_get_child_by_name(dn, "dm-constraints");
	for_each_child_of_node(root, child) {
		struct exynos_cpufreq_dm *dm;

		dm = kzalloc(sizeof(struct exynos_cpufreq_dm), GFP_KERNEL);
		if (!dm)
			goto free_nodes;

		dm->c.freq_table = kzalloc(sizeof(struct exynos_dm_freq)
					* domain->table_size, GFP_KERNEL);
		if (!dm->c.freq_table) {
			kfree(dm);
			goto free_nodes;
		}

		list_add_tail(&dm->list, &domain->dm_list);
	}

	of_node_put(root);
	return domain;

free_nodes:
	of_node_put(child);
	of_node_put(root);
free:
	__free_domain(domain);

	return NULL;
}

#ifdef CONFIG_CADENZA_POWER_ENVELOPE
static int __init exynos_cpufreq_init_envelope(void)
{
	struct exynos_cpufreq_domain *domain;
	struct cpumask cluster, online;
	const char *siblings;

	list_for_each_entry(domain, &domains, list) {
		if (domain->pm_qos_max_class != PM_QOS_CLUSTER1_FREQ_MAX)
			continue;
		/* ACME's domain mask is limited to CPUs present at init. */
		if (of_property_read_string(domain->dn, "sibling-cpus", &siblings) ||
		    cpulist_parse(siblings, &cluster))
			return -EINVAL;
		cpumask_and(&online, &cluster, cpu_online_mask);
		if (!cpumask_equal(&online, &domain->cpus))
			return -EINVAL;
		return cadenza_pe_init(&cluster, domain->cal_id, domain->dn,
				       domain->freq_table);
	}
	return -ENODEV;
}
#endif

#ifdef CONFIG_DEBUG_FS
static int exynos_cpufreq_readback_show(struct seq_file *s, void *unused)
{
	struct exynos_cpufreq_domain *domain;

	get_online_cpus();
	list_for_each_entry(domain, &domains, list) {
		unsigned long actual = 0;

		mutex_lock(&domain->lock);
		if (domain->enabled && cpumask_intersects(&domain->cpus, cpu_online_mask))
			actual = cal_dfs_get_rate(domain->cal_id);
		seq_printf(s, "domain=%u cpus=%*pbl cal_id=%#x cal_khz=%lu cached_khz=%u boot_khz=%u resume_khz=%u\n",
			   domain->id, cpumask_pr_args(&domain->cpus), domain->cal_id,
			   actual, domain->old, domain->boot_freq, domain->resume_freq);
		mutex_unlock(&domain->lock);
	}
	put_online_cpus();
	return 0;
}

static int exynos_cpufreq_readback_open(struct inode *inode, struct file *file)
{
	return single_open(file, exynos_cpufreq_readback_show, NULL);
}

static const struct file_operations exynos_cpufreq_readback_fops = {
	.open = exynos_cpufreq_readback_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};
#endif

static int __init exynos_cpufreq_init(void)
{
	struct device_node *dn = NULL;
	struct exynos_cpufreq_domain *domain;
	int ret = 0;
	unsigned int domain_id = 0;

	while ((dn = of_find_node_by_type(dn, "cpufreq-domain"))) {
		domain = alloc_domain(dn);
		if (!domain) {
			pr_err("failed to allocate domain%d\n", domain_id);
			continue;
		}

		list_add_tail(&domain->list, &domains);

		domain->dn = dn;
		domain->id = domain_id;
		ret = init_domain(domain, dn);
		if (ret) {
			pr_err("failed to initialize cpufreq domain%d\n",
							domain_id);
			free_domain(domain);
			continue;
		}

		print_domain_info(domain);
		domain_id++;
	}

	if (!domain_id) {
		pr_err("Can't find device type cpufreq-domain\n");
		return -ENODATA;
	}

#ifdef CONFIG_CADENZA_POWER_ENVELOPE
	ret = exynos_cpufreq_init_envelope();
	if (ret) {
		pr_err("cadenza-pe: unable to initialize electrical protection: %d\n", ret);
		return ret;
	}
#endif

	ret = cpufreq_register_driver(&exynos_driver);
	if (ret) {
		pr_err("failed to register cpufreq driver\n");
		return ret;
	}

	init_sysfs();

	register_hotcpu_notifier(&exynos_cpufreq_cpu_up_notifier);
	register_hotcpu_notifier(&exynos_cpufreq_cpu_down_notifier);

	cpufreq_register_notifier(&exynos_cpufreq_policy_notifier,
					CPUFREQ_POLICY_NOTIFIER);

	register_pm_notifier(&exynos_cpufreq_pm);

	/*
	 * Enable scale of domain.
	 * Update frequency as soon as domain is enabled.
	 */
	list_for_each_entry(domain, &domains, list) {
		set_policy(domain);
		enable_domain(domain);
		exynos_cpufreq_cooling_register(domain->dn, &domain->cpus);

		set_boot_qos(domain);
	}

#ifdef CONFIG_CADENZA_POWER_ENVELOPE
	cadenza_pe_start();
	exynos_cpu_hotplug_cpufreq_ready();
#endif

#ifdef CONFIG_DEBUG_FS
	debugfs_create_file("exynos_cpufreq_readback", 0444, NULL, NULL,
			    &exynos_cpufreq_readback_fops);
#endif

	pr_info("Initialized Exynos cpufreq driver\n");

	return ret;
}
device_initcall(exynos_cpufreq_init);
