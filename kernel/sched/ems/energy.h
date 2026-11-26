/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_ENERGY_H
#define _SCHED_EMS_ENERGY_H

#include "model.h"

enum ems_limit_issue {
	EMS_LIMIT_OK,
	EMS_LIMIT_NO_POLICY,
	EMS_LIMIT_QOS_MIN,
	EMS_LIMIT_QOS_MAX,
	EMS_LIMIT_CONFLICT,
	EMS_LIMIT_ABOVE_REFERENCE,
	EMS_LIMIT_NO_OPP,
	EMS_LIMIT_UNMODELED_OPP,
};

struct ems_limit_sample {
	enum ems_limit_issue issue;
	unsigned int group;
	int cpu;
	u32 policy_min;
	u32 policy_max;
	s32 qos_min;
	s32 qos_max;
	u32 ref_freq;
};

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

enum ems_limit_issue ems_group_range(const struct ems_group *group,
				     const struct ems_limit_sample *limits,
				     struct ems_state_range *range);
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
