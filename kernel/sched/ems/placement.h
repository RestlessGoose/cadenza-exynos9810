/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_PLACEMENT_H
#define _SCHED_EMS_PLACEMENT_H

#include "energy.h"

enum ems_shadow_reason {
	EMS_SHADOW_SELECTED,
	EMS_SHADOW_NO_MODEL,
	EMS_SHADOW_ZERO_UTIL,
	EMS_SHADOW_UNSUPPORTED_UTIL,
	EMS_SHADOW_SOURCE_THROTTLED,
	EMS_SHADOW_NO_LIMITS,
	EMS_SHADOW_NO_ELIGIBLE_CPU,
	EMS_SHADOW_NO_FIT,
	EMS_SHADOW_SNAPSHOT_CHANGED,
};

enum ems_active_outcome {
	EMS_ACTIVE_ACCEPTED,
	EMS_ACTIVE_DECLINED,
	EMS_ACTIVE_INVALID,
	EMS_ACTIVE_ONTIME_BYPASS,
	EMS_ACTIVE_ONTIME_OVERRIDE,
};

enum ems_energy_path {
	EMS_ENERGY_ACTIVE,
	EMS_ENERGY_EHMP,
	EMS_ENERGY_EHMP_FALLBACK,
};

struct sched_domain;
struct root_domain;
struct task_struct;

struct ems_placement_guard {
	const struct ems_group *group;
	const struct root_domain *rd;
	u64 policy;
	int qos_min;
	int qos_max;
};

struct ems_placement_result {
	enum ems_shadow_reason reason;
	int cpu;
	int raw_cpu;
	unsigned int task_util;
	unsigned int capacity;
	unsigned int ceiling;
	unsigned int current_capacity;
	unsigned int spare_capacity;
	unsigned int ehmp_capacity;
	unsigned int ehmp_ceiling;
	unsigned int ehmp_spare_capacity;
	unsigned int ehmp_util;
	bool ehmp_eligible;
	bool ehmp_fits;
	bool ehmp_ranked;
	bool ehmp_cost_valid;
	bool prev_cost_valid;
	bool margin_valid;
	u64 prev_total;
	s64 delta;
	s64 raw_delta;
	s64 ehmp_delta;
	struct ems_limit_sample limits;
	struct ems_placement_guard guard;
};

/* An ehmp_cpu of -1 omits the comparison. Caller holds sched wakeup context. */
void ems_select_placement(struct sched_domain *sd, struct task_struct *p,
			  int prev_cpu, int ehmp_cpu, bool report,
			  struct ems_placement_result *result);
bool ems_placement_valid(struct sched_domain *sd, struct task_struct *p,
			 int prev_cpu, const struct ems_placement_result *result);
void ems_shadow_wakeup(struct sched_domain *sd, struct task_struct *p,
		       int prev_cpu, int ehmp_cpu);

#endif
