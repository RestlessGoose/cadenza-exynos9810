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
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/sched_energy.h>
#include <linux/topology.h>

#include "model.h"

static DEFINE_MUTEX(ems_model_lock);
static const struct ems_model *model;

const struct ems_model *ems_model_get(void)
{
	return smp_load_acquire(&model);
}

int ems_group_check_policy(const struct cpumask *group)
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
		up_read(&policy->rwsem);
		cpufreq_cpu_put(policy);
		if (!matches)
			return -EINVAL;
		ret = 0;
	}

	return ret;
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

static int ems_read_group(struct ems_group *group, const struct cpumask *cpus)
{
	unsigned int first = cpumask_first(cpus);
	int package = topology_physical_package_id(first);
	unsigned int i;
	int cpu, ret;

	ret = ems_group_check_policy(cpus);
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
	return 0;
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

int ems_model_prepare(void)
{
	struct ems_model *candidate;
	int ret = 0;

	mutex_lock(&ems_model_lock);
	if (model)
		goto out;

	if (!sched_energy_costs_loaded) {
		ret = -ENODATA;
		goto out;
	}

	candidate = kzalloc(struct_size(candidate, groups, num_possible_cpus()),
			    GFP_KERNEL);
	if (!candidate) {
		ret = -ENOMEM;
		goto out;
	}

	ret = ems_build_model(candidate);
	if (ret)
		kfree(candidate);
	else
		smp_store_release(&model, candidate);
out:
	mutex_unlock(&ems_model_lock);
	return ret;
}

static int __init ems_model_init(void)
{
	/* ACME registers at device_initcall. A debugfs read can retry. */
	ems_model_prepare();
	return 0;
}
late_initcall(ems_model_init);
