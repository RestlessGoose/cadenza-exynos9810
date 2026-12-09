/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_ENERGY_H
#define _SCHED_EMS_ENERGY_H

#include <linux/math64.h>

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
	u32 electrical_max;
	u32 ref_freq;
};

struct ems_state_range {
	unsigned int first;
	unsigned int last;
	unsigned int ceiling;
};

#define EMS_CALIBRATED_CORES 4

struct ems_group_load {
	unsigned int sum;
	unsigned int peak;
	unsigned int active;
	unsigned int busy;
#ifdef CONFIG_SCHED_EMS_USS_SSE
	struct ems_class_util classes[EMS_CALIBRATED_CORES];
#endif
};

enum ems_limit_issue ems_group_range(const struct ems_group *group,
				     const struct ems_limit_sample *limits,
				     struct ems_state_range *range);

const struct ems_opp *ems_opp_at_frequency(const struct ems_group *group,
					  unsigned int freq);

/* Convert an uncapped reference to the capacity of a known frequency. */
static inline unsigned int ems_capacity_at_frequency(unsigned int capacity,
						      unsigned int freq,
						      unsigned int reference)
{
	if (!reference)
		return 0;
	return div_u64((u64)capacity * min(freq, reference), reference);
}

static inline unsigned int ems_convert_demand(unsigned long util, unsigned int from,
					       unsigned int to)
{
	return DIV_ROUND_UP_ULL((u64)min_t(unsigned long, util, from) * to, from);
}

static inline unsigned long ems_dl_util(s64 bandwidth)
{
	return bandwidth > 0 ? DIV_ROUND_UP_ULL(bandwidth, SCHED_CAPACITY_SCALE) : 0;
}

static inline unsigned int ems_available_capacity(unsigned int cap, unsigned int rt,
						  unsigned int dl)
{
	cap -= min(cap, rt);
	return cap - min(cap, dl);
}

/* Preserve the fraction left after RT/DL on a fresh policy/QoS ceiling. */
static inline unsigned int ems_scale_fair_capacity(unsigned long orig,
						   unsigned long fair,
						   unsigned int ceiling)
{
	if (!orig)
		return 0;
	if (fair >= orig)
		return ceiling;
	return div64_ul((u64)fair * ceiling, orig);
}

/* The caller clips each utilization to the highest modeled reachable state. */
void ems_energy_add(struct ems_group_load *load, unsigned int old_util,
		    unsigned int new_util);
unsigned int ems_energy_state(const struct ems_group *group,
			      const struct ems_state_range *range,
			      const struct ems_group_load *load);
#ifdef CONFIG_SCHED_EMS_USS_SSE
unsigned int ems_energy_class_add_state(const struct ems_group *group,
					const struct ems_state_range *range,
					const struct ems_class_util *load);
#endif
u64 ems_group_energy(const struct ems_group *group, unsigned int state,
		     const struct ems_group_load *load);

#endif
