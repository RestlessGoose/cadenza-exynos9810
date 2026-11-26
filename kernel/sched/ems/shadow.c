// SPDX-License-Identifier: GPL-2.0
#include <linux/sched.h>

#include "placement.h"

#define CREATE_TRACE_POINTS
#include <trace/events/ems.h>

void ems_shadow_wakeup(struct sched_domain *sd, struct task_struct *p,
		       int prev_cpu, int ehmp_cpu)
{
	struct ems_shadow_result result;

	if (!trace_ems_shadow_enabled())
		return;

	result = (struct ems_shadow_result){};
	ems_select_shadow(sd, p, prev_cpu, ehmp_cpu, &result);
	trace_ems_shadow(p, prev_cpu, ehmp_cpu, &result);
	if (result.reason == EMS_SHADOW_NO_LIMITS)
		trace_ems_shadow_limits(p->pid, &result.limits);
}
