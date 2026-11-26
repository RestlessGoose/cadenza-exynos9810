/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_ENERGY_H
#define _SCHED_EMS_ENERGY_H

#include "model.h"

struct ems_state_range {
	unsigned int first;
	unsigned int last;
	unsigned int ceiling;
};

struct ems_group_load {
	unsigned int sum;
	unsigned int peak;
	unsigned int active;
	unsigned int busy;
};

int ems_energy_range(const struct ems_group *group, unsigned int min_freq,
		     unsigned int max_freq, struct ems_state_range *range);

/* The caller clips each utilization to the highest modeled reachable state. */
void ems_energy_add(struct ems_group_load *load, unsigned int old_util,
		    unsigned int new_util);
unsigned int ems_energy_state(const struct ems_group *group,
			      const struct ems_state_range *range,
			      const struct ems_group_load *load);
u64 ems_group_energy(const struct ems_group *group, unsigned int state,
		     const struct ems_group_load *load);

#endif
