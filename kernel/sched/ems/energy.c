/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/math64.h>
#include <linux/pm_qos.h>

#include "energy.h"

static unsigned int ems_opp_bound(const struct ems_group *group, unsigned int freq,
				  bool upper)
{
	unsigned int lo = 0, hi = group->nr_opps;

	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;
		unsigned int point = group->opps[mid].freq;

		if (point < freq || (upper && point == freq))
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

/* An applied rate can be outside the current policy range during a transition. */
const struct ems_opp *ems_opp_at_frequency(const struct ems_group *group,
					  unsigned int freq)
{
	unsigned int index;

	if (!group || !freq)
		return NULL;
	index = ems_opp_bound(group, freq, false);
	if (index == group->nr_opps || group->opps[index].freq != freq)
		return NULL;
	return &group->opps[index];
}

enum ems_limit_issue ems_group_range(const struct ems_group *group,
				     const struct ems_limit_sample *limits,
				     struct ems_state_range *range)
{
	const struct ems_opp *opps = group->opps;
	bool final_floor = group->qos_max_class == PM_QOS_CLUSTER1_FREQ_MAX;
	unsigned int min_freq, max_freq, first, end;

	if (!limits->policy_max || limits->policy_min > limits->policy_max)
		return EMS_LIMIT_NO_POLICY;
	if (limits->qos_min < 0)
		return EMS_LIMIT_QOS_MIN;
	if (limits->qos_max <= 0)
		return EMS_LIMIT_QOS_MAX;

	min_freq = max_t(unsigned int, limits->policy_min, limits->qos_min);
	max_freq = min3(limits->policy_max, (unsigned int)limits->qos_max,
			limits->electrical_max);
	if (max_freq > group->ref_freq)
		return EMS_LIMIT_ABOVE_REFERENCE;

	end = ems_opp_bound(group, max_freq, true);
	if (!end)
		return EMS_LIMIT_NO_OPP;
	/*
	 * DM selects RELATION_H at its maximum. ACME's CL1 scaler also
	 * floors the live cap after CPUFreq table selection, even below
	 * policy->min. Other domains still need a row inside the policy.
	 */
	if (opps[end - 1].freq < limits->policy_min &&
	    (!final_floor || max_freq == limits->policy_max))
		return EMS_LIMIT_CONFLICT;

	first = ems_opp_bound(group, min_freq, false);
	if (first >= end) {
		if (!group->dm_ready && !final_floor)
			return min_freq > max_freq ? EMS_LIMIT_CONFLICT : EMS_LIMIT_NO_OPP;
		first = end - 1;
	}
	if (!opps[first].capacity || !opps[end - 1].capacity)
		return EMS_LIMIT_UNMODELED_OPP;

	range->first = first;
	range->last = end - 1;
	range->ceiling = ems_opp_capacity(group, &opps[range->last]);
	return EMS_LIMIT_OK;
}

void ems_energy_add(struct ems_group_load *load, unsigned int old_util,
		    unsigned int new_util)
{
	/* The old utilization was included, and placement can only add load. */
	load->sum += new_util - old_util;
	load->peak = max(load->peak, new_util);
	if (!old_util && new_util)
		load->busy++;
}

#ifdef CONFIG_SCHED_EMS_USS_SSE
static bool ems_class_fits(const struct ems_opp *opp, const struct ems_class_util *load)
{
	const unsigned int *util = load->value;
	unsigned int uss = opp->class_capacity[EMS_USS];
	unsigned int sse = opp->class_capacity[EMS_SSE];

	return (u64)util[EMS_USS] * sse + (u64)util[EMS_SSE] * uss <= (u64)uss * sse;
}

static bool ems_class_load_fits(const struct ems_opp *opp, const struct ems_group_load *load)
{
	unsigned int cpu;

	for (cpu = 0; cpu < load->active; cpu++)
		if (!ems_class_fits(opp, &load->classes[cpu]))
			return false;
	return true;
}

/*
 * The base state was computed for the unchanged group. With nondecreasing
 * calibrated capacities, only the destination can need a higher state.
 */
unsigned int ems_energy_class_add_state(const struct ems_group *group,
					const struct ems_state_range *range,
					const struct ems_class_util *load)
{
	unsigned int idx = range->first;

	while (idx < range->last && !ems_class_fits(&group->opps[idx], load))
		idx++;
	return idx;
}

static u64 ems_class_energy(const struct ems_opp *opp, const struct ems_group_load *load)
{
	u64 energy = 0, shared_duty = 0;
	unsigned int cpu;

	for (cpu = 0; cpu < load->active; cpu++) {
		const unsigned int *util = load->classes[cpu].value;
		u64 uss = div_u64((u64)util[EMS_USS] * SCHED_CAPACITY_SCALE,
				  opp->class_capacity[EMS_USS]);
		u64 sse = div_u64((u64)util[EMS_SSE] * SCHED_CAPACITY_SCALE,
				  opp->class_capacity[EMS_SSE]);
		u64 duty = uss + sse;

		/* Preserve the class mix if an existing CPU is over capacity. */
		if (duty > SCHED_CAPACITY_SCALE) {
			uss = div64_u64(uss * SCHED_CAPACITY_SCALE, duty);
			sse = SCHED_CAPACITY_SCALE - uss;
			duty = SCHED_CAPACITY_SCALE;
		}
		energy += uss * opp->class_core_power[EMS_USS];
		energy += sse * opp->class_core_power[EMS_SSE];
		shared_duty += duty;
	}

	/* One shared charge. Absolute idle and leakage are uncalibrated. */
	return energy + min_t(u64, shared_duty, SCHED_CAPACITY_SCALE) * opp->class_shared_power;
}
#endif

unsigned int ems_energy_state(const struct ems_group *group,
			      const struct ems_state_range *range,
			      const struct ems_group_load *load)
{
	unsigned int idx = range->first;

#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group)) {
		while (idx < range->last && !ems_class_load_fits(&group->opps[idx], load))
			idx++;
		return idx;
	}
#endif

	while (idx < range->last && ems_opp_capacity(group, &group->opps[idx]) < load->peak)
		idx++;
	return idx;
}

u64 ems_group_energy(const struct ems_group *group, unsigned int state,
		     const struct ems_group_load *load)
{
	const struct ems_energy_states *core = &group->core;
	const struct ems_energy_states *shared = &group->shared;
	const struct ems_opp *opp = &group->opps[state];
	u64 busy, shared_busy, energy;

#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group))
		return ems_class_energy(opp, load);
#endif
	if (!load->active)
		return 0;

	/*
	 * Q10 busy time across cores. For a shared domain, cap the sum at one
	 * (the pessimistic non-overlap estimate in legacy EAS).
	 */
	busy = div_u64((u64)load->sum * SCHED_CAPACITY_SCALE,
		       opp->capacity);
	shared_busy = min_t(u64, busy, SCHED_CAPACITY_SCALE);

	/* Unknown residency: use deepest idle for zero load and shallow
	 * idle for the unused fraction of a busy core or shared domain.
	 */
	energy = busy * opp->core_power;
	energy += (load->busy * (u64)SCHED_CAPACITY_SCALE - busy) *
		  core->idle_states[0].power;
	energy += (load->active - load->busy) * (u64)SCHED_CAPACITY_SCALE *
		  core->idle_states[core->nr_idle_states - 1].power;
	energy += shared_busy * opp->shared_power;
	energy += (SCHED_CAPACITY_SCALE - shared_busy) *
		  shared->idle_states[load->busy ? 0 : shared->nr_idle_states - 1].power;

	/* DT costs are u32, and ARM64's NR_CPUS keeps the sum in s64. */
	return energy;
}
