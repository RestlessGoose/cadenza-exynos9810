/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/math64.h>

#include "energy.h"

bool ems_energy_range(const struct ems_group *group, unsigned int min_freq,
		      unsigned int max_freq, struct ems_state_range *range)
{
	const struct capacity_state *states = group->core.cap_states;
	unsigned int nr = group->core.nr_cap_states;
	unsigned int cap = states[nr - 1].cap;
	unsigned int floor, i;

	if (!max_freq || min_freq > max_freq || max_freq > group->ref_freq)
		return false;

	/*
	 * As in ARM64's scheduler scaling, use capacity proportional to the
	 * policy frequency. These model rows do not identify actual OPPs.
	 */
	floor = DIV_ROUND_UP_ULL((u64)cap * min_freq, group->ref_freq);
	range->ceiling = div_u64((u64)cap * max_freq, group->ref_freq);
	for (i = 0; i < nr && states[i].cap < floor; i++)
		;
	range->first = i;
	for (; i < nr && states[i].cap <= range->ceiling; i++)
		;
	if (i == range->first)
		return false;
	range->last = i - 1;
	return true;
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

u64 ems_group_energy(const struct ems_group *group,
		     const struct ems_state_range *range,
		     const struct ems_group_load *load)
{
	const struct ems_energy_states *core = &group->core;
	const struct ems_energy_states *shared = &group->shared;
	unsigned int idx = range->first;
	u64 busy, shared_busy, energy;

	if (!load->active)
		return 0;

	while (idx < range->last && core->cap_states[idx].cap < load->peak)
		idx++;

	/*
	 * Q10 busy time across cores. For a shared domain, cap the sum at one
	 * (the pessimistic non-overlap estimate in legacy EAS).
	 */
	busy = div_u64((u64)load->sum * SCHED_CAPACITY_SCALE,
		       core->cap_states[idx].cap);
	shared_busy = min_t(u64, busy, SCHED_CAPACITY_SCALE);

	/* Unknown residency: use deepest idle for zero load and shallow
	 * idle for the unused fraction of a busy core or shared domain.
	 */
	energy = busy * core->cap_states[idx].power;
	energy += (load->busy * (u64)SCHED_CAPACITY_SCALE - busy) *
		  core->idle_states[0].power;
	energy += (load->active - load->busy) * (u64)SCHED_CAPACITY_SCALE *
		  core->idle_states[core->nr_idle_states - 1].power;
	energy += shared_busy * shared->cap_states[idx].power;
	energy += (SCHED_CAPACITY_SCALE - shared_busy) *
		  shared->idle_states[load->busy ? 0 : shared->nr_idle_states - 1].power;

	/* DT costs are u32, and ARM64's NR_CPUS keeps the sum in s64. */
	return energy;
}
