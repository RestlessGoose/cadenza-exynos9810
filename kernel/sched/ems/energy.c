/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/math64.h>
#include <linux/errno.h>

#include "energy.h"

int ems_energy_range(const struct ems_group *group, unsigned int min_freq,
		     unsigned int max_freq, struct ems_state_range *range)
{
	const struct ems_opp *opps = group->opps;
	unsigned int nr = group->nr_opps;
	unsigned int i;

	if (!max_freq || min_freq > max_freq || max_freq > group->ref_freq)
		return -ERANGE;

	for (i = 0; i < nr && opps[i].freq < min_freq; i++)
		;
	range->first = i;
	for (; i < nr && opps[i].freq <= max_freq; i++)
		;
	if (i == range->first)
		return -ENOENT;
	range->last = i - 1;
	/* All mappable OPPs form a contiguous interval in frequency order. */
	if (!opps[range->first].capacity || !opps[range->last].capacity)
		return -ERANGE;
	range->ceiling = opps[range->last].capacity;
	return 0;
}

enum ems_limit_issue ems_group_range(const struct ems_group *group,
				     const struct ems_limit_sample *limits,
				     struct ems_state_range *range)
{
	unsigned int min_freq, max_freq;
	int ret;

	if (!limits->policy_max)
		return EMS_LIMIT_NO_POLICY;
	if (limits->qos_min < 0)
		return EMS_LIMIT_QOS_MIN;
	if (limits->qos_max <= 0)
		return EMS_LIMIT_QOS_MAX;

	min_freq = max_t(unsigned int, limits->policy_min, limits->qos_min);
	max_freq = min_t(unsigned int, limits->policy_max, limits->qos_max);
	if (max_freq < limits->policy_min)
		return EMS_LIMIT_CONFLICT;
	if (min_freq > max_freq) {
		if (!group->dm_ready)
			return EMS_LIMIT_CONFLICT;
		/* Match __policy_update_call_to_DM() for a crossed minimum. */
		min_freq = max_freq;
	}
	if (max_freq > group->ref_freq)
		return EMS_LIMIT_ABOVE_REFERENCE;
	ret = ems_energy_range(group, min_freq, max_freq, range);
	if (ret == -ENOENT)
		return EMS_LIMIT_NO_OPP;
	if (ret)
		return EMS_LIMIT_UNMODELED_OPP;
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

unsigned int ems_energy_state(const struct ems_group *group,
			      const struct ems_state_range *range,
			      const struct ems_group_load *load)
{
	unsigned int idx = range->first;

	while (idx < range->last && group->opps[idx].capacity < load->peak)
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
