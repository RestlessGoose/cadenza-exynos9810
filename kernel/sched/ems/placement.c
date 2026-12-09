// SPDX-License-Identifier: GPL-2.0
/*
 * Candidate ranking adapted from find_min_util_cpu() and select_eco_cpu()
 * in Samsung N975F OSRC 4.14.113, kernel/sched/ems/energy.c.
 */
#include <linux/cpuidle.h>
#include <linux/math64.h>
#include <linux/pm_qos.h>
#include <linux/sched/sysctl.h>

#include "../sched.h"
#include "placement.h"
#include "native-policy.h"
#include "util.h"

struct ems_candidate {
	int cpu;
	unsigned int util;
	unsigned int old_util;
	unsigned int capacity;
	unsigned int exit_latency;
	bool idle;
	bool reuses_group;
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
			      const struct ems_candidate *candidate, u64 base,
			      unsigned int *state)
{
	unsigned int new_util = min(candidate->util, range->ceiling);

	*state = range->first;

#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group)) {
		struct ems_class_util *util = &load.classes[candidate->load_slot];

		util->value[EMS_USS] += candidate->added.value[EMS_USS];
		util->value[EMS_SSE] += candidate->added.value[EMS_SSE];
		*state = ems_energy_class_add_state(group, range, util);
	} else
#endif
	{
		if (new_util == candidate->old_util)
			return 0;
		ems_energy_add(&load, candidate->old_util, new_util);
		*state = ems_energy_state(group, range, &load);
	}
	return (s64)ems_group_energy(group, *state, &load) - (s64)base;
}

static bool ems_is_better(const struct ems_wake *wake,
			  const struct ems_candidate *candidate)
{
	const struct ems_candidate *best = &wake->best;

	if (best->cpu < 0 || candidate->gain < best->gain)
		return true;
	if (candidate->gain != best->gain || best->cpu == wake->prev_cpu)
		return false;
	if (candidate->cpu == wake->prev_cpu)
		return true;
	if (candidate->guard.group == best->guard.group) {
		if (candidate->idle && best->idle && candidate->exit_latency != best->exit_latency)
			return candidate->exit_latency < best->exit_latency;
		/*
		 * A polling or zero-exit-latency idle CPU can take the wakee
		 * without queueing. Deep idle and a busy rq have no common
		 * latency estimate here.
		 */
		if (candidate->idle != best->idle) {
			const struct ems_candidate *idle = candidate->idle ? candidate : best;

			if (!idle->exit_latency)
				return candidate->idle;
		}
	}
	/*
	 * On an exact cross-group energy tie, avoid activating an idle group
	 * when the existing group can absorb the wakee at its base state.
	 * Require comparable, known idle latency and preserve locality above.
	 */
	if (candidate->guard.group != best->guard.group && candidate->idle && best->idle &&
	    candidate->exit_latency != UINT_MAX && candidate->exit_latency == best->exit_latency &&
	    candidate->reuses_group != best->reuses_group)
		return candidate->reuses_group;

	return candidate->cpu < best->cpu;
}

static void ems_test_candidate(struct ems_wake *wake, const struct ems_group *group,
			       const struct ems_state_range *range,
			       const struct ems_group_load *load, u64 base,
			       const struct ems_placement_guard *guard,
			       struct ems_candidate *candidate, bool group_runnable)
{
	unsigned int state;

	candidate->guard = *guard;
	candidate->gain = ems_placement_gain(group, range, *load, candidate, base, &state);
	candidate->reuses_group = candidate->idle && group_runnable && state == range->first;
	if (ems_is_better(wake, candidate))
		wake->best = *candidate;
}

static bool ems_guard_changed(const struct ems_placement_guard *guard, int cpu)
{
	return !ems_cpu_limits_valid(guard->group, cpu, &guard->limits);
}

static enum ems_placement_reason ems_eval_group(struct ems_wake *wake,
					      const struct ems_group *group,
					      bool accounted)
{
	struct ems_candidate least[2] = { { .cpu = -1 }, { .cpu = -1 } };
	struct ems_state_range range;
	struct ems_limit_sample limits;
	struct ems_placement_guard guard;
	struct ems_group_load load = {};
	unsigned int original;
	int cpu, first;
	bool prev_here = false, eligible = false, group_runnable = false;
	u64 base;
#ifdef CONFIG_SCHED_EMS_USS_SSE
	struct ems_class_util task_classes = {};
	bool calibrated = ems_group_calibrated(group);
#endif

	first = cpumask_first_and(wake->active, &group->possible_cpus);
	if (first >= nr_cpu_ids)
		return EMS_PLACEMENT_SELECTED;

	ems_sample_limits(group, first, &limits);
	limits.issue = ems_group_range(group, &limits, &range);
	if (limits.issue != EMS_LIMIT_OK) {
		if (!ems_group_needed(wake, group)) {
			wake->incomplete_cost = true;
			return EMS_PLACEMENT_SELECTED;
		}
		if (!ems_limit_sample_valid(group, first, &limits))
			return EMS_PLACEMENT_SNAPSHOT_CHANGED;
		return EMS_PLACEMENT_NO_LIMITS;
	}

	original = ems_max_capacity(group);
	guard = (struct ems_placement_guard) {
		.group = group,
		.rd = wake->rd,
		.limits = { .sample = limits, .range = range },
	};

#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (calibrated)
		task_classes = ems_task_class_demand(group, wake->task);
#endif

	for_each_cpu_and(cpu, wake->active, &group->possible_cpus) {
		struct ems_candidate candidate = { .cpu = cpu };
		struct ems_candidate *slot;
		struct rq *rq = cpu_rq(cpu);
		struct ems_cpu_budget budget;
		unsigned long fair, rt, task = wake->util;
		struct task_struct *attached =
			accounted && cpu == task_cpu(wake->task) ? wake->task : NULL;

		if (!ems_limit_sample_valid(group, cpu, &limits))
			return EMS_PLACEMENT_SNAPSHOT_CHANGED;

		budget = ems_cpu_budget(group, rq, &range, 0);
		rt = budget.rt;
#ifdef CONFIG_SCHED_EMS_USS_SSE
		if (calibrated) {
			struct ems_class_util fair_class = ems_cfs_class_demand(group, cpu, attached);

			candidate.added = task_classes;
			fair = min(ems_opp_uss_util(group, &range, fair_class), original);
			task = ems_opp_uss_util(group, &range, candidate.added);
			candidate.load_slot = load.active;
			fair_class.value[EMS_USS] += rt;
			load.classes[load.active] = fair_class;
		} else
#endif
			fair = ems_wake_cfs_util(group, cpu, attached, &range);
		candidate.util = fair + rt + task;
		candidate.old_util = min_t(unsigned long, fair + rt, range.ceiling);
		candidate.capacity = budget.fair;
		candidate.eligible = ems_cpu_eligible(wake->task, wake->sd, wake->rd, cpu);
		candidate.fits = candidate.eligible && ems_native_fit(task, fair, budget.fair);
		load.active++;
		ems_energy_add(&load, 0, candidate.old_util);
		group_runnable = group_runnable || READ_ONCE(rq->nr_running);

		if (candidate.fits && idle_cpu(cpu)) {
			struct cpuidle_state *state = idle_get_state(rq);

			candidate.idle = true;
			/* An unreported idle state gives no latency guarantee. */
			candidate.exit_latency = state ? state->exit_latency : UINT_MAX;
		}
		if (cpu == wake->prev_cpu) {
			wake->prev = candidate;
			prev_here = true;
		}
		eligible |= candidate.eligible;
		if (!candidate.fits || cpu == wake->prev_cpu)
			continue;
		slot = &least[candidate.idle];
		if (slot->cpu < 0 || candidate.util < slot->util ||
		    (candidate.util == slot->util && candidate.exit_latency < slot->exit_latency))
			*slot = candidate;
	}

	wake->has_eligible |= eligible;
	/* Placement only adds demand, so a candidate never needs a lower state. */
	range.first = ems_energy_state(group, &range, &load);
	base = ems_group_energy(group, range.first, &load);
	if (prev_here && wake->prev.fits)
		ems_test_candidate(wake, group, &range, &load, base, &guard,
				   &wake->prev, group_runnable);
	for (cpu = 0; cpu < ARRAY_SIZE(least); cpu++)
		if (least[cpu].cpu >= 0)
			ems_test_candidate(wake, group, &range, &load, base, &guard,
					   &least[cpu], group_runnable);

	if (!ems_limit_sample_valid(group, first, &limits)) {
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
	       ems_cpu_budget(candidate->guard.group, cpu_rq(cpu),
			      &candidate->guard.limits.range, 0).fair != candidate->capacity ||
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
	result->task_util = wake.util = ems_wake_task_util(p);
	if (!model) {
		result->reason = EMS_PLACEMENT_NO_MODEL;
		return;
	}
#ifdef CONFIG_SCHED_EMS_USS_SSE
	{
		const struct ems_group *group = ems_group_for_cpu(model, task_cpu(p));

		if (ems_group_calibrated(group)) {
			struct ems_class_util task = ems_task_class_demand(group, p);

			result->task_util = ems_uss_util_ceil(task, group->class_max);
		}
	}
#endif
	if (!result->task_util) {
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
	result->guard = selected->guard;
	result->task_util = ems_reachable_wake_util(selected->guard.group,
						    &selected->guard.limits.range, p);
}

bool ems_placement_valid(struct sched_domain *sd, struct task_struct *p,
			 int prev_cpu, const struct ems_placement_result *result)
{
	const struct ems_placement_guard *guard = &result->guard;
	const struct ems_group *group = guard->group;
	unsigned int fair_cap;
	unsigned long fair, task;
	int cpu = result->cpu;
	bool accounted;

	if (result->reason != EMS_PLACEMENT_SELECTED || cpu < 0 || cpu >= nr_cpu_ids ||
	    !cpu_active(cpu) || !cpu_online(cpu) ||
	    READ_ONCE(cpu_rq(prev_cpu)->rd) != guard->rd ||
	    READ_ONCE(guard->rd->overutilized) ||
	    !ems_cpu_eligible(p, sd, guard->rd, cpu))
		return false;

	fair_cap = ems_cpu_budget(group, cpu_rq(cpu), &guard->limits.range, 0).fair;
	if (fair_cap != result->capacity)
		return false;

	accounted = READ_ONCE(p->se.avg.last_update_time) && cpu_active(task_cpu(p));
	if (accounted && ems_cpu_throttled(p, task_cpu(p)))
		return false;
	fair = ems_wake_cfs_util(group, cpu,
				accounted && cpu == task_cpu(p) ? p : NULL, &guard->limits.range);
	task = ems_reachable_wake_util(group, &guard->limits.range, p);

	return ems_native_fit(task, fair, fair_cap) &&
	       !ems_guard_changed(guard, cpu) &&
	       cpu_active(cpu);
}
