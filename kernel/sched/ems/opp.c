// SPDX-License-Identifier: GPL-2.0
#include <linux/math64.h>

#include "model.h"

static u32 ems_interpolate(const struct capacity_state *low,
			   const struct capacity_state *high, unsigned int cap)
{
	u64 power = (u64)low->power * (high->cap - cap) +
		    (u64)high->power * (cap - low->cap);

	return DIV_ROUND_UP_ULL(power, high->cap - low->cap);
}

void ems_map_opp(const struct ems_group *group, struct ems_opp *opp)
{
	const struct capacity_state *core = group->core.cap_states;
	const struct capacity_state *shared = group->shared.cap_states;
	unsigned int last = group->core.nr_cap_states - 1;
	unsigned int cap, i;

	/*
	 * A CPUFreq OPP is a real selectable frequency. Legacy rows are
	 * samples in scheduler capacity units with no frequency field.
	 * Use the scheduler's proportional scale, without extrapolating.
	 */
	if (!opp->freq || opp->freq > group->ref_freq)
		return;
	cap = div_u64((u64)core[last].cap * opp->freq, group->ref_freq);
	if (cap < core[0].cap)
		return;

	for (i = 0; core[i].cap < cap; i++)
		;

	opp->capacity = cap;
	if (core[i].cap == cap) {
		opp->core_power = core[i].power;
		opp->shared_power = shared[i].power;
	} else {
		opp->core_power = ems_interpolate(&core[i - 1], &core[i], cap);
		opp->shared_power = ems_interpolate(&shared[i - 1], &shared[i], cap);
	}
}
