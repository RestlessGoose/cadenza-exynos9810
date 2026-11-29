/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_PLACEMENT_H
#define _SCHED_EMS_PLACEMENT_H

#include "energy.h"

enum ems_placement_reason {
	EMS_PLACEMENT_SELECTED,
	EMS_PLACEMENT_NO_MODEL,
	EMS_PLACEMENT_ZERO_UTIL,
	EMS_PLACEMENT_UNSUPPORTED_UTIL,
	EMS_PLACEMENT_SOURCE_THROTTLED,
	EMS_PLACEMENT_NO_LIMITS,
	EMS_PLACEMENT_NO_ELIGIBLE_CPU,
	EMS_PLACEMENT_NO_FIT,
	EMS_PLACEMENT_SNAPSHOT_CHANGED,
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
	struct ems_state_range range;
};

struct ems_placement_result {
	enum ems_placement_reason reason;
	int cpu;
	unsigned int task_util;
	unsigned int capacity;
	struct ems_placement_guard guard;
};

/* Caller holds sched wakeup context. */
void ems_select_placement(struct sched_domain *sd, struct task_struct *p,
			  int prev_cpu,
			  struct ems_placement_result *result);
bool ems_placement_valid(struct sched_domain *sd, struct task_struct *p,
			 int prev_cpu, const struct ems_placement_result *result);

#endif
