// SPDX-License-Identifier: GPL-2.0
/*
 * Candidate ranking adapted from find_min_util_cpu() and select_eco_cpu()
 * in Samsung N975F OSRC 4.14.113, kernel/sched/ems/energy.c.
 */
#include <linux/cpufreq.h>
#include <linux/math64.h>
#include <linux/pm_qos.h>
#include <linux/sched/sysctl.h>

#include "../sched.h"
#include "placement.h"

/* eHMP's unboosted PELT value. */
extern unsigned long task_util(struct task_struct *p);

struct ems_candidate {
	int cpu;
	unsigned int util;
	unsigned int old_util;
	unsigned int capacity;
	unsigned int ceiling;
	unsigned int current_capacity;
	unsigned int spare_capacity;
	bool eligible;
	bool fits;
	s64 gain;
	struct ems_placement_guard guard;
};

struct ems_wake {
	struct task_struct *task;
	struct sched_domain *sd;
	const struct root_domain *rd;
	const struct cpumask *active;
	int prev_cpu;
	int ehmp_cpu;
	unsigned int util;
	bool report;
	bool has_eligible;
	bool ehmp_ranked;
	bool incomplete_cost;
	u64 base_total;
	struct ems_candidate best;
	struct ems_candidate prev;
	struct ems_candidate ehmp;
};

static bool ems_cpu_throttled(struct task_struct *p, int cpu)
{
#ifdef CONFIG_CFS_BANDWIDTH
	return READ_ONCE(task_group(p)->cfs_rq[cpu]->throttle_count);
#else
	return false;
#endif
}

static bool ems_cpu_eligible(struct task_struct *p, struct sched_domain *sd,
			     const struct root_domain *rd, int cpu)
{
	return cpumask_test_cpu(cpu, tsk_cpus_allowed(p)) &&
	       cpumask_test_cpu(cpu, sched_domain_span(sd)) &&
	       READ_ONCE(cpu_rq(cpu)->rd) == rd &&
	       !ems_cpu_throttled(p, cpu);
}

static bool ems_group_needed(const struct ems_wake *wake, const struct ems_group *group)
{
	int cpu;

	for_each_cpu_and(cpu, wake->active, &group->possible_cpus)
		if (cpu == wake->prev_cpu || cpu == wake->ehmp_cpu ||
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

	if (new_util == candidate->old_util)
		return 0;
	ems_energy_add(&load, candidate->old_util, new_util);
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

/* cpu_capacity is already reduced for RT/DL. Scale its remaining fraction
 * to the fresh ceiling, then compare it with CFS demand alone.
 */
static unsigned int ems_fair_capacity(struct rq *rq, unsigned int ceiling)
{
	unsigned long orig = READ_ONCE(rq->cpu_capacity_orig);
	unsigned long fair = READ_ONCE(rq->cpu_capacity);

	if (!orig)
		return 0;
	if (fair >= orig)
		return ceiling;
	return div64_ul((u64)fair * ceiling, orig);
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

static unsigned long ems_cfs_util(int cpu, struct task_struct *p,
				 unsigned int task_util, bool accounted,
				 unsigned int original)
{
	unsigned long fair = READ_ONCE(cpu_rq(cpu)->cfs.avg.util_avg);

	if (accounted && cpu == task_cpu(p))
		fair -= min_t(unsigned long, fair, task_util);
	return min_t(unsigned long, fair, original);
}

static enum ems_shadow_reason ems_eval_group(struct ems_wake *wake,
					      const struct ems_group *group,
					      bool accounted, unsigned int group_idx,
					      struct ems_limit_sample *failure)
{
	struct ems_candidate least = { .cpu = -1 };
	struct ems_state_range range;
	struct ems_limit_sample limits;
	struct ems_placement_guard guard;
	struct ems_group_load load = {};
	unsigned int original, current_cap = 0;
	int cpu, first;
	bool prev_here = false, ehmp_here = false, eligible = false;
	u64 policy, base;

	first = cpumask_first_and(wake->active, &group->possible_cpus);
	if (first >= nr_cpu_ids)
		return EMS_SHADOW_SELECTED;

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
			return EMS_SHADOW_SELECTED;
		}
		if (ems_limits_changed(group, &limits, policy))
			return EMS_SHADOW_SNAPSHOT_CHANGED;
		limits.group = group_idx;
		limits.ref_freq = group->ref_freq;
		*failure = limits;
		return EMS_SHADOW_NO_LIMITS;
	}

	original = group->core.cap_states[group->core.nr_cap_states - 1].cap;
	guard = (struct ems_placement_guard) {
		.group = group,
		.rd = wake->rd,
		.policy = policy,
		.qos_min = limits.qos_min,
		.qos_max = limits.qos_max,
	};
	if (wake->report) {
		/* freq_scale is cur/policy_max, independent of ACME QoS. */
		current_cap = div_u64((u64)original * min(limits.policy_max, group->ref_freq),
				      group->ref_freq);
		current_cap = current_cap *
			      min_t(unsigned long, cpufreq_scale_freq_capacity(NULL, first),
				    SCHED_CAPACITY_SCALE) >> SCHED_CAPACITY_SHIFT;
	}

	for_each_cpu_and(cpu, wake->active, &group->possible_cpus) {
		struct ems_candidate candidate = { .cpu = cpu };
		struct rq *rq = cpu_rq(cpu);
		unsigned long fair, rt;

		if (!cpu_online(cpu) || ems_policy_range(cpu) != policy)
			return EMS_SHADOW_SNAPSHOT_CHANGED;

		fair = ems_cfs_util(cpu, wake->task, wake->util, accounted, original);
		rt = min_t(unsigned long, READ_ONCE(rq->rt.avg.util_avg), original);
		candidate.util = fair + rt + wake->util;
		candidate.old_util = min_t(unsigned long, fair + rt, range.ceiling);
		candidate.capacity = ems_fair_capacity(rq, range.ceiling);
		candidate.ceiling = range.ceiling;
		candidate.current_capacity = current_cap;
		candidate.spare_capacity = candidate.capacity -
					  min_t(unsigned long, fair, candidate.capacity);
		candidate.eligible = ems_cpu_eligible(wake->task, wake->sd, wake->rd, cpu);
		candidate.fits = candidate.eligible &&
				 wake->util < candidate.spare_capacity &&
				 candidate.util < range.ceiling;
		load.active++;
		ems_energy_add(&load, 0, candidate.old_util);

		if (cpu == wake->prev_cpu) {
			wake->prev = candidate;
			prev_here = true;
		}
		if (cpu == wake->ehmp_cpu) {
			wake->ehmp = candidate;
			ehmp_here = true;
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
	if (prev_here) {
		if (wake->prev.fits)
			ems_test_candidate(wake, group, &range, &load, base, &guard, &wake->prev);
		else
			wake->prev.gain = ems_placement_gain(group, &range, load, &wake->prev, base);
	}
	if (least.cpu >= 0)
		ems_test_candidate(wake, group, &range, &load, base, &guard, &least);
	if (ehmp_here) {
		wake->ehmp_ranked = (wake->ehmp.cpu == wake->prev.cpu && wake->prev.fits) ||
				    wake->ehmp.cpu == least.cpu;
		if (wake->ehmp.cpu == wake->prev.cpu)
			wake->ehmp.gain = wake->prev.gain;
		else if (wake->ehmp.cpu == least.cpu)
			wake->ehmp.gain = least.gain;
		else
			wake->ehmp.gain = ems_placement_gain(group, &range, load,
							     &wake->ehmp, base);
	}

	if (ems_limits_changed(group, &limits, policy)) {
		if (eligible || prev_here || ehmp_here)
			return EMS_SHADOW_SNAPSHOT_CHANGED;
		wake->incomplete_cost = true;
	} else {
		wake->base_total += base;
	}
	return EMS_SHADOW_SELECTED;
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
	       (wake->ehmp_cpu < 0 && ems_guard_changed(&candidate->guard, cpu));
}

static const struct ems_candidate *ems_apply_margin(const struct ems_wake *wake,
						    struct ems_placement_result *result)
{
	u64 prev_total, best_total;

	/* The donor compares absolute costs over the whole active system. */
	if (wake->incomplete_cost || !wake->prev.fits)
		return &wake->best;

	prev_total = (s64)wake->base_total + wake->prev.gain;
	best_total = (s64)wake->base_total + wake->best.gain;
	result->prev_total = prev_total;
	result->margin_valid = true;
	if (best_total < prev_total - (prev_total >> 6))
		return &wake->best;
	return &wake->prev;
}

void ems_select_placement(struct sched_domain *sd, struct task_struct *p,
			  int prev_cpu, int ehmp_cpu, bool report,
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
		.ehmp_cpu = ehmp_cpu,
		.report = report,
		.best.cpu = -1,
		.prev.cpu = -1,
		.ehmp.cpu = -1,
	};
	unsigned int i;
	bool accounted;

	result->cpu = -1;
	result->raw_cpu = -1;
	result->task_util = wake.util = min_t(unsigned long, task_util(p),
					     SCHED_CAPACITY_SCALE);
	if (!model) {
		result->reason = EMS_SHADOW_NO_MODEL;
		return;
	}
	if (!wake.util) {
		result->reason = EMS_SHADOW_ZERO_UTIL;
		return;
	}
#ifdef CONFIG_SCHED_WALT
	if (!READ_ONCE(walt_disabled) &&
	    (READ_ONCE(sysctl_sched_use_walt_cpu_util) ||
	     READ_ONCE(sysctl_sched_use_walt_task_util))) {
		result->reason = EMS_SHADOW_UNSUPPORTED_UTIL;
		return;
	}
#endif
	ems_active_snapshot(&active);
	accounted = READ_ONCE(p->se.avg.last_update_time) &&
		    cpumask_test_cpu(task_cpu(p), &active);
	if (accounted && ems_cpu_throttled(p, task_cpu(p))) {
		result->reason = EMS_SHADOW_SOURCE_THROTTLED;
		return;
	}

	for (i = 0; i < model->nr_groups; i++) {
		result->reason = ems_eval_group(&wake, &model->groups[i], accounted,
						i, &result->limits);
		if (result->reason != EMS_SHADOW_SELECTED)
			return;
	}

	if (ems_active_changed(&active) ||
	    READ_ONCE(cpu_rq(prev_cpu)->rd) != wake.rd ||
	    (wake.best.cpu >= 0 && ems_candidate_changed(&wake, &wake.best))) {
		result->reason = EMS_SHADOW_SNAPSHOT_CHANGED;
		return;
	}

	result->prev_cost_valid = wake.prev.cpu >= 0;
	result->ehmp_cost_valid = wake.ehmp.cpu >= 0;
	if (result->ehmp_cost_valid) {
		result->ehmp_delta = wake.ehmp.gain - wake.prev.gain;
		result->ehmp_capacity = wake.ehmp.capacity;
		result->ehmp_ceiling = wake.ehmp.ceiling;
		result->ehmp_spare_capacity = wake.ehmp.spare_capacity;
		result->ehmp_util = wake.ehmp.util;
		result->ehmp_eligible = wake.ehmp.eligible;
		result->ehmp_fits = wake.ehmp.fits;
		result->ehmp_ranked = wake.ehmp_ranked;
	}
	if (wake.best.cpu < 0) {
		result->reason = wake.has_eligible ? EMS_SHADOW_NO_FIT :
						   EMS_SHADOW_NO_ELIGIBLE_CPU;
		return;
	}

	if (!wake.incomplete_cost && wake.prev.fits && wake.prev.cpu != wake.best.cpu &&
	    ems_candidate_changed(&wake, &wake.prev)) {
		result->reason = EMS_SHADOW_SNAPSHOT_CHANGED;
		return;
	}

	selected = ems_apply_margin(&wake, result);
	result->raw_cpu = wake.best.cpu;
	result->raw_delta = wake.best.gain - wake.prev.gain;
	result->cpu = selected->cpu;
	result->capacity = selected->capacity;
	result->ceiling = selected->ceiling;
	result->current_capacity = selected->current_capacity;
	result->spare_capacity = selected->spare_capacity;
	result->delta = selected->gain - wake.prev.gain;
	result->guard = selected->guard;
}

bool ems_placement_valid(struct sched_domain *sd, struct task_struct *p,
			 int prev_cpu, const struct ems_placement_result *result)
{
	const struct ems_placement_guard *guard = &result->guard;
	const struct ems_group *group = guard->group;
	unsigned int original, fair_cap;
	unsigned long fair, rt;
	int cpu = result->cpu;
	bool accounted;

	if (result->reason != EMS_SHADOW_SELECTED || cpu < 0 || cpu >= nr_cpu_ids ||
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
	original = group->core.cap_states[group->core.nr_cap_states - 1].cap;
	fair = ems_cfs_util(cpu, p, result->task_util, accounted, original);
	rt = min_t(unsigned long, READ_ONCE(cpu_rq(cpu)->rt.avg.util_avg), original);

	return fair + result->task_util < fair_cap &&
	       fair + rt + result->task_util < result->ceiling &&
	       !ems_guard_changed(guard, cpu) &&
	       cpu_active(cpu);
}
