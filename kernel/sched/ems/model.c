/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Exynos9810 adapter for the existing scheduler energy tables.
 *
 * The separation of CPUFreq domains and EMS model construction follows
 * Samsung N975F OSRC (4.14.113), kernel/sched/ems/energy.c and
 * drivers/cpufreq/exynos-acme.c. Table format and accounting stay with
 * Cadenza's original Exynos9810 scheduler.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/sched_energy.h>
#include <linux/sort.h>
#include <linux/topology.h>
#include <linux/workqueue.h>

#include "model.h"
#include "native-policy.h"

static const struct ems_model *model;
static int model_error = -EAGAIN;
static DEFINE_PER_CPU(u64, policy_ranges);

#define EMS_MODEL_RETRIES 5
static unsigned int retries = EMS_MODEL_RETRIES;
static bool ems_model_started;
static bool ems_cpu_notifier_registered;

static void ems_model_retry(struct work_struct *work);
static DECLARE_DELAYED_WORK(ems_model_work, ems_model_retry);

const struct ems_model *ems_model_get(void)
{
	return smp_load_acquire(&model);
}

const struct ems_group *ems_group_for_cpu(const struct ems_model *model, int cpu)
{
	unsigned int i;

	for (i = 0; i < model->nr_groups; i++)
		if (cpumask_test_cpu(cpu, &model->groups[i].possible_cpus))
			return &model->groups[i];
	return NULL;
}

int ems_model_error(void)
{
	return READ_ONCE(model_error);
}

u64 ems_policy_range(int cpu)
{
	return READ_ONCE(per_cpu(policy_ranges, cpu));
}

static void ems_store_policy(const struct cpufreq_policy *policy, u64 range)
{
	int cpu;

	for_each_cpu(cpu, policy->related_cpus)
		WRITE_ONCE(per_cpu(policy_ranges, cpu), range);
}

static u64 ems_read_policy(const struct cpufreq_policy *policy)
{
	return ((u64)policy->max << 32) | policy->min;
}

static void ems_queue_model_prepare(void)
{
	if (smp_load_acquire(&ems_model_started) && !ems_model_get())
		mod_delayed_work(system_wq, &ems_model_work, 0);
}

static int ems_policy_notify(struct notifier_block *nb, unsigned long event,
			     void *data)
{
	const struct cpufreq_policy *policy = data;

	/* NOTIFY sees the verified limits after all ADJUST notifiers. */
	if (event == CPUFREQ_NOTIFY)
		ems_store_policy(policy, ems_read_policy(policy));
	else if (event == CPUFREQ_REMOVE_POLICY)
		ems_store_policy(policy, 0);

	if (event == CPUFREQ_CREATE_POLICY || event == CPUFREQ_NOTIFY)
		ems_queue_model_prepare();
	return NOTIFY_DONE;
}

static struct notifier_block ems_policy_notifier = {
	.notifier_call = ems_policy_notify,
};

static int ems_cpu_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	switch (event & ~CPU_TASKS_FROZEN) {
	case CPU_ONLINE:
	case CPU_DOWN_FAILED:
		ems_queue_model_prepare();
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block ems_cpu_notifier = {
	.notifier_call = ems_cpu_notify,
};

static int ems_check_policy(const struct cpumask *group, unsigned int *ref_freq)
{
	struct cpufreq_policy *policy;
	bool matches;
	int cpu, ret = -EAGAIN;

	/* Check online members, including when the first CPU is offline. */
	for_each_cpu_and(cpu, group, cpu_online_mask) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			return -EAGAIN;

		down_read(&policy->rwsem);
		matches = cpumask_equal(policy->related_cpus, group);
		if (matches && ref_freq) {
			unsigned int reference = cpufreq_capacity_ref_freq(&policy->cpuinfo);

			matches = reference && (!*ref_freq || *ref_freq == reference);
			if (matches) {
				*ref_freq = reference;
				ems_store_policy(policy, ems_read_policy(policy));
			}
		}
		up_read(&policy->rwsem);
		cpufreq_cpu_put(policy);
		if (!matches)
			return -EINVAL;
		ret = 0;
	}

	return ret;
}

int ems_group_check_policy(const struct cpumask *group)
{
	return ems_check_policy(group, NULL);
}

static int ems_read_states(struct device_node *node, int cpu, int level,
			   struct ems_energy_states *states)
{
	const struct sched_group_energy *energy = sge_array[cpu][level];
	struct device_node *costs;
	int busy, idle;
	unsigned int i;
	unsigned long prev = 0;

	costs = of_parse_phandle(node, "sched-energy-costs", level);
	if (!costs || !energy) {
		of_node_put(costs);
		return -ENODATA;
	}

	busy = of_property_count_u32_elems(costs, "busy-cost-data");
	idle = of_property_count_u32_elems(costs, "idle-cost-data");
	of_node_put(costs);
	if (busy <= 0 || busy % 2 || idle <= 0 ||
	    busy / 2 != energy->nr_cap_states ||
	    idle != energy->nr_idle_states ||
	    ZERO_OR_NULL_PTR(energy->cap_states) ||
	    ZERO_OR_NULL_PTR(energy->idle_states))
		return -EINVAL;

	for (i = 0; i < energy->nr_cap_states; i++) {
		unsigned long cap = energy->cap_states[i].cap;

		if (!cap || cap < prev || cap > SCHED_CAPACITY_SCALE)
			return -EINVAL;
		prev = cap;
	}

	states->nr_cap_states = energy->nr_cap_states;
	states->cap_states = energy->cap_states;
	states->nr_idle_states = energy->nr_idle_states;
	states->idle_states = energy->idle_states;
	return 0;
}

static bool ems_same_states(const struct ems_energy_states *a,
			    const struct ems_energy_states *b)
{
	unsigned int i;

	if (a->nr_cap_states != b->nr_cap_states ||
	    a->nr_idle_states != b->nr_idle_states)
		return false;

	for (i = 0; i < a->nr_cap_states; i++)
		if (a->cap_states[i].cap != b->cap_states[i].cap ||
		    a->cap_states[i].power != b->cap_states[i].power)
			return false;

	for (i = 0; i < a->nr_idle_states; i++)
		if (a->idle_states[i].power != b->idle_states[i].power)
			return false;

	return true;
}

static int ems_opp_cmp(const void *a, const void *b)
{
	const struct ems_opp *oa = a, *ob = b;

	return (oa->freq > ob->freq) - (oa->freq < ob->freq);
}

static int ems_read_opps(struct ems_group *group, const struct cpumask *cpus)
{
	struct cpufreq_frequency_table *entry;
	struct cpufreq_policy *policy;
	struct ems_opp *opps;
	unsigned int count = 0, i = 0;
	int cpu, ret = -EAGAIN;

	cpu = cpumask_first_and(cpus, cpu_online_mask);
	if (cpu >= nr_cpu_ids)
		return ret;
	policy = cpufreq_cpu_get(cpu);
	if (!policy)
		return ret;

	down_read(&policy->rwsem);
	if (!policy->freq_table || cpufreq_capacity_ref_freq(&policy->cpuinfo) != group->ref_freq ||
	    !cpumask_equal(policy->related_cpus, cpus))
		goto out;
	cpufreq_for_each_valid_entry(entry, policy->freq_table)
		count++;
	if (!count) {
		ret = -ENODATA;
		goto out;
	}
	opps = kcalloc(count, sizeof(*opps), GFP_KERNEL);
	if (!opps) {
		ret = -ENOMEM;
		goto out;
	}
	cpufreq_for_each_valid_entry(entry, policy->freq_table)
		opps[i++].freq = entry->frequency;
	up_read(&policy->rwsem);
	cpufreq_cpu_put(policy);

	sort(opps, count, sizeof(*opps), ems_opp_cmp, NULL);
	for (i = 0; i < count; i++)
		ems_map_opp(group, &opps[i]);
	group->opps = opps;
	group->nr_opps = count;
	return 0;
out:
	up_read(&policy->rwsem);
	cpufreq_cpu_put(policy);
	return ret;
}

static int ems_read_group(struct ems_group *group, const struct cpumask *cpus)
{
	unsigned int first = cpumask_first(cpus);
	int package = topology_physical_package_id(first);
	unsigned int i;
	int cpu, ret;

	ret = ems_check_policy(cpus, &group->ref_freq);
	if (ret)
		return ret;
	ret = exynos_cpufreq_qos_classes(cpus, &group->qos_min_class,
				       &group->qos_max_class, &group->dm_ready);
	if (ret)
		return ret;

	for_each_cpu(cpu, cpus) {
		struct ems_energy_states core, shared;
		struct device_node *node;

		if (topology_physical_package_id(cpu) != package ||
		    !cpumask_equal(cpu_coregroup_mask(cpu), cpus))
			return -EINVAL;

		node = of_get_cpu_node(cpu, NULL);
		if (!node)
			return -ENODATA;
		ret = ems_read_states(node, cpu, SD_LEVEL0, &core);
		if (!ret)
			ret = ems_read_states(node, cpu, SD_LEVEL1, &shared);
		of_node_put(node);
		if (ret)
			return ret;

		if (core.nr_cap_states != shared.nr_cap_states)
			return -EINVAL;
		for (i = 0; i < core.nr_cap_states; i++)
			if (core.cap_states[i].cap != shared.cap_states[i].cap)
				return -EINVAL;

		if (cpu == first) {
			group->core = core;
			group->shared = shared;
		} else if (!ems_same_states(&group->core, &core) ||
			   !ems_same_states(&group->shared, &shared)) {
			return -EINVAL;
		}
	}

	cpumask_copy(&group->possible_cpus, cpus);
	return ems_read_opps(group, cpus);
}

static int ems_build_model(struct ems_model *candidate)
{
	cpumask_t covered;
	int cpu, ret = 0;

	cpumask_clear(&covered);
	get_online_cpus();
	for_each_possible_cpu(cpu) {
		const struct cpumask *cpus = cpu_coregroup_mask(cpu);

		if (cpumask_test_cpu(cpu, &covered))
			continue;

		if (topology_physical_package_id(cpu) < 0) {
			ret = -EAGAIN;
			break;
		}
		if (!cpumask_test_cpu(cpu, cpus) ||
		    !cpumask_subset(cpus, cpu_possible_mask) ||
		    cpumask_intersects(cpus, &covered)) {
			ret = -EINVAL;
			break;
		}

		ret = ems_read_group(&candidate->groups[candidate->nr_groups],
				     cpus);
		if (ret)
			break;
		candidate->nr_groups++;
		cpumask_or(&covered, &covered, cpus);
	}
	put_online_cpus();
	if (ret)
		return ret;
	return cpumask_equal(&covered, cpu_possible_mask) ? 0 : -ENODATA;
}

static bool ems_read_ontime_bounds(struct device_node *node, const char *upper_name,
				   const char *lower_name, s32 *upper, s32 *lower)
{
	return of_property_count_u32_elems(node, upper_name) == 1 &&
	       of_property_count_u32_elems(node, lower_name) == 1 &&
	       !of_property_read_s32(node, upper_name, upper) &&
	       !of_property_read_s32(node, lower_name, lower) &&
	       *upper >= -1 && *upper <= 100 && *lower >= 0 && *lower <= 100 &&
	       (*upper == -1 || *lower <= *upper);
}

static enum ems_ontime_mode ems_ontime_dt_mode(struct device_node *node)
{
	const char *status;

	if (!of_find_property(node, "status", NULL))
		return EMS_ONTIME_OVERRIDE;
	if (of_property_count_strings(node, "status") != 1 ||
	    of_property_read_string(node, "status", &status))
		return EMS_ONTIME_DEFAULT;
	if (!strcmp(status, "disabled"))
		return EMS_ONTIME_DISABLED;
	if (!strcmp(status, "okay") || !strcmp(status, "ok"))
		return EMS_ONTIME_OVERRIDE;
	return EMS_ONTIME_DEFAULT;
}

static void ems_read_ontime_domain(struct ems_group *group, struct device_node *node)
{
	struct ems_ontime_domain domain = { .mode = ems_ontime_dt_mode(node) };

	if (domain.mode != EMS_ONTIME_OVERRIDE) {
		if (domain.mode == EMS_ONTIME_DISABLED)
			group->ontime.mode = domain.mode;
		return;
	}

	if (!ems_read_ontime_bounds(node, "upper-boundary", "lower-boundary",
				   &domain.upper[EMS_USS], &domain.lower[EMS_USS]) ||
	    !ems_read_ontime_bounds(node, "upper-boundary-s", "lower-boundary-s",
				   &domain.upper[EMS_SSE], &domain.lower[EMS_SSE]) ||
	    of_property_count_u32_elems(node, "coverage-ratio") != 1 ||
	    of_property_read_u32(node, "coverage-ratio", &domain.coverage) ||
	    domain.coverage > 100)
		return;

	group->ontime = domain;
}

static void ems_read_ontime(struct ems_model *candidate)
{
	struct device_node *node = of_find_node_by_path("/cpus/ems");
	struct device_node *domains = node ? of_get_child_by_name(node, "ontime") : NULL;
	u32 up = EMS_ONTIME_DEFAULT_PCT, down = EMS_ONTIME_DEFAULT_PCT;
	u32 residency = 8192; /* Exynos9810 legacy default, in microseconds. */
	unsigned int i;

	if (node) {
		of_property_read_u32(node, "ontime-up-pct", &up);
		of_property_read_u32(node, "ontime-down-pct", &down);
		of_property_read_u32(node, "ontime-min-residency-us", &residency);
		of_node_put(node);
	}

	if (!down || down > up || up > 100) {
		pr_warn("EMS: invalid ontime percentages, using legacy capacity margin\n");
		up = down = EMS_ONTIME_DEFAULT_PCT;
	}
	candidate->ontime_up_pct = up;
	candidate->ontime_down_pct = down;
	candidate->ontime_residency_us = residency;
	if (!domains)
		return;
	if (ems_ontime_dt_mode(domains) != EMS_ONTIME_OVERRIDE)
		goto put_domains;

	for (i = 0; i < candidate->nr_groups; i++) {
		struct device_node *child;
		char name[24];

		snprintf(name, sizeof(name), "coregroup%u", i);
		child = of_get_child_by_name(domains, name);
		if (!child)
			continue;
		ems_read_ontime_domain(&candidate->groups[i], child);
		of_node_put(child);
	}
put_domains:
	of_node_put(domains);
}

/* N975F rt.c:frt_parse_dt(), indexed by validated performance group. */
static void ems_read_frt(struct ems_model *model)
{
	struct device_node *node = of_find_node_by_path("/cpus/ems/frt");
	unsigned int i;

	if (!node)
		return;
	for (i = 0; of_device_is_available(node) && i < model->nr_groups; i++) {
		struct ems_group *group = &model->groups[i];
		struct device_node *child;
		u32 coverage = 100, active = 0;
		char name[24];

		snprintf(name, sizeof(name), "coregroup%u", i);
		child = of_get_child_by_name(node, name);
		if (!child)
			continue;
		if (of_device_is_available(child) &&
		    (!of_find_property(child, "coverage-ratio", NULL) ||
		     !of_property_read_u32(child, "coverage-ratio", &coverage)) &&
		    (!of_find_property(child, "active-ratio", NULL) ||
		     !of_property_read_u32(child, "active-ratio", &active)) &&
		    coverage <= 100 && active <= 100) {
			group->frt.coverage = coverage ?: 100;
			group->frt.active = active;
			group->frt.configured = true;
			model->frt_domains = true;
		}
		of_node_put(child);
	}
	of_node_put(node);
}

static int ems_model_prepare(void)
{
	struct ems_model *candidate;
	unsigned int i;
	int ret;

	if (!sched_energy_costs_loaded)
		return -ENODATA;

	candidate = kzalloc(struct_size(candidate, groups, num_possible_cpus()),
			    GFP_KERNEL);
	if (!candidate)
		return -ENOMEM;

	ret = ems_build_model(candidate);
	if (ret) {
		for (i = 0; i < candidate->nr_groups; i++)
			kfree(candidate->groups[i].opps);
		kfree(candidate);
		return ret;
	}
	ems_calibrate_model(candidate);
	ems_read_ontime(candidate);
	ems_read_frt(candidate);
	ems_read_lbt(candidate);
	ems_read_services(candidate);
	ems_read_band_stages(candidate);
	smp_store_release(&model, candidate);
	ems_cl1_budget_start(candidate);
	return 0;
}

static void ems_model_retry(struct work_struct *work)
{
	int ret;

	/* All preparation runs on this work item, including the first attempt. */
	if (ems_model_get())
		return;

	ret = ems_model_prepare();
	WRITE_ONCE(model_error, ret);
	if (!ret) {
		if (ems_cpu_notifier_registered)
			unregister_hotcpu_notifier(&ems_cpu_notifier);
		/* CPUFreq notifications still maintain the live policy ranges. */
		return;
	}
	if ((ret == -EAGAIN || ret == -ENOMEM) && retries) {
		retries--;
		schedule_delayed_work(&ems_model_work, HZ);
	}
}

static int __init ems_model_init(void)
{
	int ret;

	if (!sched_energy_costs_loaded) {
		WRITE_ONCE(model_error, -ENODATA);
		return 0;
	}
	ret = cpufreq_register_notifier(&ems_policy_notifier, CPUFREQ_POLICY_NOTIFIER);
	if (ret) {
		WRITE_ONCE(model_error, ret);
		return 0;
	}
	ret = register_hotcpu_notifier(&ems_cpu_notifier);
	if (ret)
		pr_warn("EMS: could not register CPU lifecycle notifier: %d\n", ret);
	else
		ems_cpu_notifier_registered = true;

	smp_store_release(&ems_model_started, true);
	ems_queue_model_prepare();
	return 0;
}
late_initcall(ems_model_init);
