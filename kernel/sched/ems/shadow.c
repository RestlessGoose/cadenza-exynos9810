// SPDX-License-Identifier: GPL-2.0
#include <linux/sched.h>

#include "placement.h"

#define CREATE_TRACE_POINTS
#include <trace/events/ems.h>

void ems_shadow_wakeup(struct sched_domain *sd, struct task_struct *p,
		       int prev_cpu, int ehmp_cpu)
{
	struct ems_placement_result result;
	u64 start = 0;
	bool timed;

	if (!trace_ems_shadow_enabled())
		return;

	result = (struct ems_placement_result){};
	timed = trace_ems_shadow_timing_enabled();
	if (timed)
		start = sched_clock();
	ems_select_placement(sd, p, prev_cpu, ehmp_cpu, true, &result);
	if (timed) {
		u64 end = sched_clock();

		/* The wakeup caller keeps this CPU pinned and IRQs disabled. */
		if (end >= start)
			trace_ems_shadow_timing(p->pid, result.reason, end - start);
	}
	trace_ems_shadow(p, prev_cpu, ehmp_cpu, &result);
	if (result.reason == EMS_SHADOW_NO_LIMITS)
		trace_ems_shadow_limits(p->pid, &result.limits);
}
