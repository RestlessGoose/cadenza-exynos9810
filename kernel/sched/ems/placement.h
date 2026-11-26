/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_PLACEMENT_H
#define _SCHED_EMS_PLACEMENT_H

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

struct sched_domain;
struct task_struct;

struct ems_shadow_result {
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
};

void ems_select_shadow(struct sched_domain *sd, struct task_struct *p,
		       int prev_cpu, int ehmp_cpu, struct ems_shadow_result *result);
void ems_shadow_wakeup(struct sched_domain *sd, struct task_struct *p,
		       int prev_cpu, int ehmp_cpu);

#endif
