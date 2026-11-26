/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM ems

#if !defined(_TRACE_EMS_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_EMS_H

#include <linux/sched.h>
#include <linux/tracepoint.h>

TRACE_DEFINE_ENUM(EMS_SHADOW_SELECTED);
TRACE_DEFINE_ENUM(EMS_SHADOW_NO_MODEL);
TRACE_DEFINE_ENUM(EMS_SHADOW_ZERO_UTIL);
TRACE_DEFINE_ENUM(EMS_SHADOW_UNSUPPORTED_UTIL);
TRACE_DEFINE_ENUM(EMS_SHADOW_SOURCE_THROTTLED);
TRACE_DEFINE_ENUM(EMS_SHADOW_NO_LIMITS);
TRACE_DEFINE_ENUM(EMS_SHADOW_NO_ELIGIBLE_CPU);
TRACE_DEFINE_ENUM(EMS_SHADOW_NO_FIT);
TRACE_DEFINE_ENUM(EMS_SHADOW_SNAPSHOT_CHANGED);

TRACE_EVENT(ems_shadow,

	TP_PROTO(struct task_struct *p, int prev_cpu, int ehmp_cpu,
		 const struct ems_shadow_result *r),

	TP_ARGS(p, prev_cpu, ehmp_cpu, r),

	TP_STRUCT__entry(
		__field(pid_t,	pid)
		__field(int,	prev_cpu)
		__field(int,	accounting_cpu)
		__field(int,	ehmp_cpu)
		__field(int,	ems_cpu)
		__field(int,	reason)
		__field(bool,	agree)
		__field(bool,	prev_cost_valid)
		__field(bool,	ehmp_cost_valid)
		__field(u32,	task_util)
		__field(u32,	capacity)
		__field(u32,	ceiling)
		__field(u32,	current_capacity)
		__field(u32,	spare_capacity)
		__field(u32,	ehmp_capacity)
		__field(u32,	ehmp_ceiling)
		__field(u32,	ehmp_spare_capacity)
		__field(s64,	delta)
		__field(s64,	ehmp_delta)
	),

	TP_fast_assign(
		__entry->pid = p->pid;
		__entry->prev_cpu = prev_cpu;
		__entry->accounting_cpu = task_cpu(p);
		__entry->ehmp_cpu = ehmp_cpu;
		__entry->ems_cpu = r->cpu;
		__entry->reason = r->reason;
		__entry->agree = r->reason == EMS_SHADOW_SELECTED && r->cpu == ehmp_cpu;
		__entry->prev_cost_valid = r->prev_cost_valid;
		__entry->ehmp_cost_valid = r->ehmp_cost_valid;
		__entry->task_util = r->task_util;
		__entry->capacity = r->capacity;
		__entry->ceiling = r->ceiling;
		__entry->current_capacity = r->current_capacity;
		__entry->spare_capacity = r->spare_capacity;
		__entry->ehmp_capacity = r->ehmp_capacity;
		__entry->ehmp_ceiling = r->ehmp_ceiling;
		__entry->ehmp_spare_capacity = r->ehmp_spare_capacity;
		__entry->delta = r->delta;
		__entry->ehmp_delta = r->ehmp_delta;
	),

	TP_printk("pid=%d prev_cpu=%d accounting_cpu=%d ehmp_candidate=%d ems_candidate=%d reason=%s agree=%d task_util=%u capacity=%u ceiling=%u current_capacity=%u spare=%u ehmp_capacity=%u ehmp_ceiling=%u ehmp_spare=%u prev_cost_valid=%d ehmp_cost_valid=%d delta=%lld ehmp_delta=%lld",
		__entry->pid, __entry->prev_cpu, __entry->accounting_cpu,
		__entry->ehmp_cpu, __entry->ems_cpu,
		__print_symbolic(__entry->reason,
			{ EMS_SHADOW_SELECTED, "selected" },
			{ EMS_SHADOW_NO_MODEL, "no_model" },
			{ EMS_SHADOW_ZERO_UTIL, "zero_util" },
			{ EMS_SHADOW_UNSUPPORTED_UTIL, "unsupported_util" },
			{ EMS_SHADOW_SOURCE_THROTTLED, "source_throttled" },
			{ EMS_SHADOW_NO_LIMITS, "no_limits" },
			{ EMS_SHADOW_NO_ELIGIBLE_CPU, "no_eligible_cpu" },
			{ EMS_SHADOW_NO_FIT, "no_fit" },
			{ EMS_SHADOW_SNAPSHOT_CHANGED, "snapshot_changed" }),
		__entry->agree, __entry->task_util, __entry->capacity,
		__entry->ceiling, __entry->current_capacity, __entry->spare_capacity,
		__entry->ehmp_capacity, __entry->ehmp_ceiling, __entry->ehmp_spare_capacity,
		__entry->prev_cost_valid, __entry->ehmp_cost_valid,
		__entry->delta, __entry->ehmp_delta)
);

#endif

#include <trace/define_trace.h>
