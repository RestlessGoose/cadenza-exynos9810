// SPDX-License-Identifier: GPL-2.0
/*
 * Candidate ranking adapted from find_min_util_cpu() and select_eco_cpu()
 * in Samsung N975F OSRC 4.14.113, kernel/sched/ems/energy.c.
 */
#include <linux/math64.h>
#include <linux/pm_qos.h>
#include <linux/sched/sysctl.h>

#include "../sched.h"
#include "placement.h"
#include "util.h"

struct ems_candidate {
	int cpu;
	unsigned int util;
	unsigned int old_util;
	unsigned int capacity;
	unsigned int ceiling;
	unsigned int spare_capacity;
	bool eligible;
	bool fits;
	s64 gain;
	struct ems_placement_guard guard;
#ifdef CONFIG_SCHED_EMS_USS_SSE
	unsigned int load_slot;
	struct ems_class_util added;
#endif
};

struct ems_wake {
	struct task_struct *task;
	struct sched_domain *sd;
	const struct root_domain *rd;
	const struct cpumask *active;
	int prev_cpu;
	unsigned int util;
	bool has_eligible;
	bool incomplete_cost;
	u64 base_total;
	struct ems_candidate best;
	struct ems_candidate prev;
#ifdef CONFIG_SCHED_EMS_USS_SSE
	struct ems_class_util task_classes;
#endif
};

static bool ems_group_needed(const struct ems_wake *wake, const struct ems_group *group)
{
	int cpu;

	for_each_cpu_and(cpu, wake->active, &group->possible_cpus)
		if (cpu == wake->prev_cpu ||
		    ems_cpu_eligible(wake->task, wake->sd, wake->rd, cpu))
			return true;

	/* This group's unchanged cost cancels in every placement delta. */
	return false;
}

static s64 ems_placement_gain(const struct ems_group *group,
			      const struct ems_state_range *range,
			      struct ems_group_load load,
			      const struct ems_candidate *candidate, u64 base)
{
	unsigned int new_util = min(candidate->util, range->ceiling);
	unsigned int state;

#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group)) {
		struct ems_class_util *util = &load.classes[candidate->load_slot];

		util->value[EMS_USS] += candidate->added.value[EMS_USS];
		util->value[EMS_SSE] += candidate->added.value[EMS_SSE];
	} else
#endif
	{
		if (new_util == candidate->old_util)
			return 0;
		ems_energy_add(&load, candidate->old_util, new_util);
	}
	state = ems_energy_state(group, range, &load);
	return (s64)ems_group_energy(group, state, &load) - (s64)base;
}

static bool ems_is_better(const struct ems_wake *wake,
			  const struct ems_candidate *candidate)
{
	const struct ems_candidate *best = &wake->best;

	if (best->cpu < 0 || candidate->gain < best->gain)
		return true;
	if (candidate->gain != best->gain || best->cpu == wake->prev_cpu)
		return false;
	return candidate->cpu == wake->prev_cpu || candidate->cpu < best->cpu;
}

static void ems_test_candidate(struct ems_wake *wake, const struct ems_group *group,
			       const struct ems_state_range *range,
			       const struct ems_group_load *load, u64 base,
			       const struct ems_placement_guard *guard,
			       struct ems_candidate *candidate)
{
	candidate->guard = *guard;
	candidate->gain = ems_placement_gain(group, range, *load, candidate, base);
	if (ems_is_better(wake, candidate))
		wake->best = *candidate;
}

static bool ems_limits_changed(const struct ems_group *group,
			       const struct ems_limit_sample *limits, u64 policy)
{
	return !cpu_online(limits->cpu) || ems_policy_range(limits->cpu) != policy ||
	       pm_qos_request(group->qos_min_class) != limits->qos_min ||
	       pm_qos_request(group->qos_max_class) != limits->qos_max;
}

static bool ems_guard_changed(const struct ems_placement_guard *guard, int cpu)
{
	return ems_policy_range(cpu) != guard->policy ||
	       pm_qos_request(guard->group->qos_min_class) != guard->qos_min ||
	       pm_qos_request(guard->group->qos_max_class) != guard->qos_max;
}

static enum ems_placement_reason ems_eval_group(struct ems_wake *wake,
					      const struct ems_group *group,
					      bool accounted)
{
	struct ems_candidate least = { .cpu = -1 };
	struct ems_state_range range;
	struct ems_limit_sample limits;
	struct ems_placement_guard guard;
	struct ems_group_load load = {};
	unsigned int original;
	int cpu, first;
	bool prev_here = false, eligible = false;
	u64 policy, base;

	first = cpumask_first_and(wake->active, &group->possible_cpus);
	if (first >= nr_cpu_ids)
		return EMS_PLACEMENT_SELECTED;

	policy = ems_policy_range(first);
	limits = (struct ems_limit_sample) {
		.cpu = first,
		.policy_min = (u32)policy,
		.policy_max = policy >> 32,
		.qos_min = pm_qos_request(group->qos_min_class),
		.qos_max = pm_qos_request(group->qos_max_class),
	};
	limits.issue = ems_group_range(group, &limits, &range);
	if (limits.issue != EMS_LIMIT_OK) {
		if (!ems_group_needed(wake, group)) {
			wake->incomplete_cost = true;
			return EMS_PLACEMENT_SELECTED;
		}
		if (ems_limits_changed(group, &limits, policy))
			return EMS_PLACEMENT_SNAPSHOT_CHANGED;
		return EMS_PLACEMENT_NO_LIMITS;
	}

	original = ems_max_capacity(group);
	guard = (struct ems_placement_guard) {
		.group = group,
		.rd = wake->rd,
		.policy = policy,
		.qos_min = limits.qos_min,
		.qos_max = limits.qos_max,
	};

	for_each_cpu_and(cpu, wake->active, &group->possible_cpus) {
		struct ems_candidate candidate = { .cpu = cpu };
		struct rq *rq = cpu_rq(cpu);
		unsigned long fair, rt, task = wake->util;

		if (!cpu_online(cpu) || ems_policy_range(cpu) != policy)
			return EMS_PLACEMENT_SNAPSHOT_CHANGED;

		rt = min_t(unsigned long, ems_rt_util_group(group, rq), original);
#ifdef CONFIG_SCHED_EMS_USS_SSE
		if (ems_group_calibrated(group)) {
			const struct ems_class_util *attached = NULL;
			struct ems_class_util fair_class;

			if (accounted && cpu == task_cpu(wake->task))
				attached = &wake->task_classes;
			fair_class = ems_cfs_class_util(cpu, attached);
			fair = min(ems_uss_util(fair_class, group->class_max), original);
			task = ems_uss_util(wake->task_classes, group->class_max);
			candidate.load_slot = load.active;
			candidate.added = wake->task_classes;
			fair_class.value[EMS_USS] += rt;
			load.classes[load.active] = fair_class;
		} else
#endif
			fair = ems_cfs_util(group, cpu, wake->task, wake->util, accounted, original);
		candidate.util = fair + rt + task;
		candidate.old_util = min_t(unsigned long, fair + rt, range.ceiling);
		candidate.capacity = ems_fair_capacity(rq, range.ceiling);
		candidate.ceiling = range.ceiling;
		candidate.spare_capacity = candidate.capacity -
					  min_t(unsigned long, fair, candidate.capacity);
		candidate.eligible = ems_cpu_eligible(wake->task, wake->sd, wake->rd, cpu);
		candidate.fits = candidate.eligible &&
				 task < candidate.spare_capacity &&
				 candidate.util < range.ceiling;
		load.active++;
		ems_energy_add(&load, 0, candidate.old_util);

		if (cpu == wake->prev_cpu) {
			wake->prev = candidate;
			prev_here = true;
		}
		eligible |= candidate.eligible;
		if (!candidate.fits || cpu == wake->prev_cpu)
			continue;
		if (least.cpu < 0 || candidate.util < least.util)
			least = candidate;
	}

	wake->has_eligible |= eligible;
	/* Placement only adds demand, so a candidate never needs a lower state. */
	range.first = ems_energy_state(group, &range, &load);
	base = ems_group_energy(group, range.first, &load);
	if (prev_here && wake->prev.fits)
		ems_test_candidate(wake, group, &range, &load, base, &guard, &wake->prev);
	if (least.cpu >= 0)
		ems_test_candidate(wake, group, &range, &load, base, &guard, &least);

	if (ems_limits_changed(group, &limits, policy)) {
		if (eligible || prev_here)
			return EMS_PLACEMENT_SNAPSHOT_CHANGED;
		wake->incomplete_cost = true;
	} else {
		wake->base_total += base;
	}
	return EMS_PLACEMENT_SELECTED;
}

static void ems_active_snapshot(struct cpumask *active)
{
	unsigned int i;

	for (i = 0; i < BITS_TO_LONGS(nr_cpumask_bits); i++)
		cpumask_bits(active)[i] = READ_ONCE(cpumask_bits(cpu_active_mask)[i]);
}

static bool ems_active_changed(const struct cpumask *active)
{
	unsigned int i;

	for (i = 0; i < BITS_TO_LONGS(nr_cpumask_bits); i++)
		if (cpumask_bits(active)[i] != READ_ONCE(cpumask_bits(cpu_active_mask)[i]))
			return true;
	return false;
}

static bool ems_candidate_changed(const struct ems_wake *wake,
				  const struct ems_candidate *candidate)
{
	int cpu = candidate->cpu;

	return !cpu_online(cpu) ||
	       !ems_cpu_eligible(wake->task, wake->sd, wake->rd, cpu) ||
	       ems_fair_capacity(cpu_rq(cpu), candidate->ceiling) != candidate->capacity ||
	       ems_guard_changed(&candidate->guard, cpu);
}

static const struct ems_candidate *ems_apply_margin(const struct ems_wake *wake)
{
	u64 prev_total, best_total;

	/* The donor compares absolute costs over the whole active system. */
	if (wake->incomplete_cost || !wake->prev.fits)
		return &wake->best;

	prev_total = (s64)wake->base_total + wake->prev.gain;
	best_total = (s64)wake->base_total + wake->best.gain;
	if (best_total < prev_total - (prev_total >> 6))
		return &wake->best;
	return &wake->prev;
}

void ems_select_placement(struct sched_domain *sd, struct task_struct *p,
			  int prev_cpu,
			  struct ems_placement_result *result)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_candidate *selected;
	cpumask_t active;
	struct ems_wake wake = {
		.task = p,
		.sd = sd,
		.rd = READ_ONCE(cpu_rq(prev_cpu)->rd),
		.active = &active,
		.prev_cpu = prev_cpu,


		.best.cpu = -1,
		.prev.cpu = -1,

	};
	unsigned int i;
	bool accounted;

	result->cpu = -1;
	result->task_util = wake.util = ems_task_util(p);
	if (!model) {
		result->reason = EMS_PLACEMENT_NO_MODEL;
		return;
	}
#ifdef CONFIG_SCHED_EMS_USS_SSE
	wake.task_classes = ems_read_class_util(&p->se.avg.ems_running);
	result->task_util = wake.util = ems_task_util_group(
		ems_group_for_cpu(model, task_cpu(p)), p, wake.util);
#endif
	if (!wake.util) {
		result->reason = EMS_PLACEMENT_ZERO_UTIL;
		return;
	}
#ifdef CONFIG_SCHED_WALT
	if (!READ_ONCE(walt_disabled) &&
	    (READ_ONCE(sysctl_sched_use_walt_cpu_util) ||
	     READ_ONCE(sysctl_sched_use_walt_task_util))) {
		result->reason = EMS_PLACEMENT_UNSUPPORTED_UTIL;
		return;
	}
#endif
	ems_active_snapshot(&active);
	accounted = READ_ONCE(p->se.avg.last_update_time) &&
		    cpumask_test_cpu(task_cpu(p), &active);
	if (accounted && ems_cpu_throttled(p, task_cpu(p))) {
		result->reason = EMS_PLACEMENT_SOURCE_THROTTLED;
		return;
	}

	for (i = 0; i < model->nr_groups; i++) {
		result->reason = ems_eval_group(&wake, &model->groups[i], accounted);
		if (result->reason != EMS_PLACEMENT_SELECTED)
			return;
	}

	if (ems_active_changed(&active) ||
	    READ_ONCE(cpu_rq(prev_cpu)->rd) != wake.rd ||
	    (wake.best.cpu >= 0 && ems_candidate_changed(&wake, &wake.best))) {
		result->reason = EMS_PLACEMENT_SNAPSHOT_CHANGED;
		return;
	}

	if (wake.best.cpu < 0) {
		result->reason = wake.has_eligible ? EMS_PLACEMENT_NO_FIT :
						   EMS_PLACEMENT_NO_ELIGIBLE_CPU;
		return;
	}

	if (!wake.incomplete_cost && wake.prev.fits && wake.prev.cpu != wake.best.cpu &&
	    ems_candidate_changed(&wake, &wake.prev)) {
		result->reason = EMS_PLACEMENT_SNAPSHOT_CHANGED;
		return;
	}

	selected = ems_apply_margin(&wake);
	result->cpu = selected->cpu;
	result->capacity = selected->capacity;
	result->ceiling = selected->ceiling;
	result->guard = selected->guard;
	result->task_util = ems_task_util_group(selected->guard.group, p, result->task_util);
}

bool ems_placement_valid(struct sched_domain *sd, struct task_struct *p,
			 int prev_cpu, const struct ems_placement_result *result)
{
	const struct ems_placement_guard *guard = &result->guard;
	const struct ems_group *group = guard->group;
	unsigned int original, fair_cap;
	unsigned long fair, rt, task;
	int cpu = result->cpu;
	bool accounted;

	if (result->reason != EMS_PLACEMENT_SELECTED || cpu < 0 || cpu >= nr_cpu_ids ||
	    !cpu_active(cpu) || !cpu_online(cpu) ||
	    READ_ONCE(cpu_rq(prev_cpu)->rd) != guard->rd ||
	    READ_ONCE(guard->rd->overutilized) ||
	    !ems_cpu_eligible(p, sd, guard->rd, cpu))
		return false;

	fair_cap = ems_fair_capacity(cpu_rq(cpu), result->ceiling);
	if (fair_cap != result->capacity)
		return false;

	accounted = READ_ONCE(p->se.avg.last_update_time) && cpu_active(task_cpu(p));
	if (accounted && ems_cpu_throttled(p, task_cpu(p)))
		return false;
	original = ems_max_capacity(group);
	fair = ems_cfs_util(group, cpu, p, result->task_util, accounted, original);
	rt = min_t(unsigned long, ems_rt_util_group(group, cpu_rq(cpu)), original);
	task = ems_task_util_group(group, p, result->task_util);

	return fair + task < fair_cap &&
	       fair + rt + task < result->ceiling &&
	       !ems_guard_changed(guard, cpu) &&
	       cpu_active(cpu);
}
