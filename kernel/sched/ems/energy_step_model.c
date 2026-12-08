// SPDX-License-Identifier: GPL-2.0
#include "../sched.h"
#include "util.h"
#include "energy_step.h"

int esg_map_power(const struct ems_group *group, const struct esg_opp *rates,
		  struct esg_opp *rows, unsigned int count)
{
	unsigned int i, j = 0;

	if (!ems_group_calibrated(group) || !count)
		return -ENODATA;

	for (i = 0; i < count; i++) {
		const struct ems_opp *opp;

		while (j < group->nr_opps && group->opps[j].freq < rates[i].freq)
			j++;
		if (j == group->nr_opps || group->opps[j].freq != rates[i].freq)
			return -ENODATA;
		opp = &group->opps[j++];
		rows[i] = rates[i];
		rows[i].capacity = opp->class_capacity[EMS_USS];
		rows[i].power = opp->class_core_power[EMS_USS];
		if (!rows[i].capacity || !rows[i].power ||
		    (i && (rows[i].freq <= rows[i - 1].freq ||
			   rows[i].capacity < rows[i - 1].capacity ||
			   rows[i].power < rows[i - 1].power)))
			return -EINVAL;
	}
	return 0;
}

extern unsigned int sched_rt_remove_ratio_for_freq;

unsigned int esg_measured_demand(struct rq *rq, const struct ems_group *group,
				 unsigned int reference)
{
	unsigned long fair, rt = READ_ONCE(rq->rt.avg.util_avg);
	unsigned int remove = READ_ONCE(sched_rt_remove_ratio_for_freq);

	if (group) {
		struct ems_class_util classes = ems_cfs_class_demand(group, cpu_of(rq), NULL);

		fair = ems_uss_util(classes, group->class_max);
		rt = ems_legacy_demand(group, rt);
	} else {
		fair = max(READ_ONCE(rq->cfs.avg.util_avg), cfs_util_est(rq, NULL));
	}
	return min_t(u64, reference, (u64)fair + rt -
		     min_t(u64, rt, div_u64((u64)rt * remove, 100)));
}
