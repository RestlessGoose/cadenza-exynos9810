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
		 const struct ems_placement_result *r),

	TP_ARGS(p, prev_cpu, ehmp_cpu, r),

	TP_STRUCT__entry(
		__field(pid_t,	pid)
		__field(int,	prev_cpu)
		__field(int,	accounting_cpu)
		__field(int,	ehmp_cpu)
		__field(int,	ems_cpu)
		__field(int,	raw_cpu)
		__field(int,	reason)
		__field(bool,	agree)
		__field(bool,	prev_cost_valid)
		__field(bool,	ehmp_cost_valid)
		__field(bool,	margin_valid)
		__field(bool,	ehmp_eligible)
		__field(bool,	ehmp_fits)
		__field(bool,	ehmp_ranked)
		__field(u32,	task_util)
		__field(u32,	capacity)
		__field(u32,	ceiling)
		__field(u32,	current_capacity)
		__field(u32,	spare_capacity)
		__field(u32,	ehmp_capacity)
		__field(u32,	ehmp_ceiling)
		__field(u32,	ehmp_spare_capacity)
		__field(u32,	ehmp_util)
		__field(u64,	prev_total)
		__field(s64,	delta)
		__field(s64,	raw_delta)
		__field(s64,	ehmp_delta)
	),

	TP_fast_assign(
		__entry->pid = p->pid;
		__entry->prev_cpu = prev_cpu;
		__entry->accounting_cpu = task_cpu(p);
		__entry->ehmp_cpu = ehmp_cpu;
		__entry->ems_cpu = r->cpu;
		__entry->raw_cpu = r->raw_cpu;
		__entry->reason = r->reason;
		__entry->agree = r->reason == EMS_SHADOW_SELECTED && r->cpu == ehmp_cpu;
		__entry->prev_cost_valid = r->prev_cost_valid;
		__entry->ehmp_cost_valid = r->ehmp_cost_valid;
		__entry->margin_valid = r->margin_valid;
		__entry->ehmp_eligible = r->ehmp_eligible;
		__entry->ehmp_fits = r->ehmp_fits;
		__entry->ehmp_ranked = r->ehmp_ranked;
		__entry->task_util = r->task_util;
		__entry->capacity = r->capacity;
		__entry->ceiling = r->ceiling;
		__entry->current_capacity = r->current_capacity;
		__entry->spare_capacity = r->spare_capacity;
		__entry->ehmp_capacity = r->ehmp_capacity;
		__entry->ehmp_ceiling = r->ehmp_ceiling;
		__entry->ehmp_spare_capacity = r->ehmp_spare_capacity;
		__entry->ehmp_util = r->ehmp_util;
		__entry->prev_total = r->prev_total;
		__entry->delta = r->delta;
		__entry->raw_delta = r->raw_delta;
		__entry->ehmp_delta = r->ehmp_delta;
	),

	TP_printk("pid=%d prev_cpu=%d accounting_cpu=%d ehmp_candidate=%d ems_candidate=%d reason=%s agree=%d task_util=%u capacity=%u ceiling=%u current_capacity=%u spare=%u ehmp_capacity=%u ehmp_ceiling=%u ehmp_spare=%u prev_cost_valid=%d ehmp_cost_valid=%d delta=%lld ehmp_delta=%lld raw_candidate=%d raw_delta=%lld margin_valid=%d prev_total=%llu ehmp_util=%u ehmp_eligible=%d ehmp_fits=%d ehmp_ranked=%d",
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
		__entry->delta, __entry->ehmp_delta, __entry->raw_cpu,
		__entry->raw_delta, __entry->margin_valid, __entry->prev_total,
		__entry->ehmp_util, __entry->ehmp_eligible, __entry->ehmp_fits,
		__entry->ehmp_ranked)
);

TRACE_DEFINE_ENUM(EMS_LIMIT_NO_POLICY);
TRACE_DEFINE_ENUM(EMS_LIMIT_QOS_MIN);
TRACE_DEFINE_ENUM(EMS_LIMIT_QOS_MAX);
TRACE_DEFINE_ENUM(EMS_LIMIT_CONFLICT);
TRACE_DEFINE_ENUM(EMS_LIMIT_ABOVE_REFERENCE);
TRACE_DEFINE_ENUM(EMS_LIMIT_NO_OPP);
TRACE_DEFINE_ENUM(EMS_LIMIT_UNMODELED_OPP);

TRACE_EVENT(ems_shadow_limits,

	TP_PROTO(pid_t pid, const struct ems_limit_sample *s),

	TP_ARGS(pid, s),

	TP_STRUCT__entry(
		__field(pid_t,	pid)
		__field(int,	issue)
		__field(u32,	group)
		__field(int,	active_cpu)
		__field(u32,	policy_min)
		__field(u32,	policy_max)
		__field(s32,	qos_min)
		__field(s32,	qos_max)
		__field(u32,	ref_freq)
	),

	TP_fast_assign(
		__entry->pid = pid;
		__entry->issue = s->issue;
		__entry->group = s->group;
		__entry->active_cpu = s->cpu;
		__entry->policy_min = s->policy_min;
		__entry->policy_max = s->policy_max;
		__entry->qos_min = s->qos_min;
		__entry->qos_max = s->qos_max;
		__entry->ref_freq = s->ref_freq;
	),

	TP_printk("pid=%d group=%u active_cpu=%d issue=%s policy_min=%u policy_max=%u qos_min=%d qos_max=%d ref_freq=%u",
		__entry->pid, __entry->group, __entry->active_cpu,
		__print_symbolic(__entry->issue,
			{ EMS_LIMIT_NO_POLICY, "no_policy" },
			{ EMS_LIMIT_QOS_MIN, "invalid_qos_min" },
			{ EMS_LIMIT_QOS_MAX, "invalid_qos_max" },
			{ EMS_LIMIT_CONFLICT, "conflicting_bounds" },
			{ EMS_LIMIT_ABOVE_REFERENCE, "above_reference" },
			{ EMS_LIMIT_NO_OPP, "no_opp" },
			{ EMS_LIMIT_UNMODELED_OPP, "unmodeled_opp" }),
		__entry->policy_min, __entry->policy_max, __entry->qos_min,
		__entry->qos_max, __entry->ref_freq)
);

TRACE_EVENT(ems_shadow_timing,

	TP_PROTO(pid_t pid, int reason, u64 duration_ns),

	TP_ARGS(pid, reason, duration_ns),

	TP_STRUCT__entry(
		__field(pid_t,	pid)
		__field(int,	reason)
		__field(u64,	duration_ns)
	),

	TP_fast_assign(
		__entry->pid = pid;
		__entry->reason = reason;
		__entry->duration_ns = duration_ns;
	),

	TP_printk("pid=%d reason=%d duration_ns=%llu",
		__entry->pid, __entry->reason, __entry->duration_ns)
);

TRACE_DEFINE_ENUM(EMS_ACTIVE_ACCEPTED);
TRACE_DEFINE_ENUM(EMS_ACTIVE_DECLINED);
TRACE_DEFINE_ENUM(EMS_ACTIVE_INVALID);
TRACE_DEFINE_ENUM(EMS_ACTIVE_ONTIME_BYPASS);
TRACE_DEFINE_ENUM(EMS_ACTIVE_ONTIME_OVERRIDE);

TRACE_EVENT(ems_active_choice,
	TP_PROTO(struct task_struct *p, int prev, int ehmp, int target,
		 enum ems_active_outcome outcome,
		 const struct ems_placement_result *r),
	TP_ARGS(p, prev, ehmp, target, outcome, r),
	TP_STRUCT__entry(
		__field(pid_t, pid)
		__field(int, prev_cpu)
		__field(int, ehmp_cpu)
		__field(int, dispatcher_cpu)
		__field(int, outcome)
		__field(int, reason)
		__field(int, raw_cpu)
		__field(int, ems_cpu)
		__field(u32, task_util)
		__field(u32, capacity)
		__field(bool, margin_valid)
	),
	TP_fast_assign(
		__entry->pid = p->pid;
		__entry->prev_cpu = prev;
		__entry->ehmp_cpu = ehmp;
		__entry->dispatcher_cpu = target;
		__entry->outcome = outcome;
		__entry->reason = outcome == EMS_ACTIVE_ONTIME_BYPASS ? -1 :
				  (int)r->reason;
		__entry->raw_cpu = r->raw_cpu;
		__entry->ems_cpu = r->cpu;
		__entry->task_util = r->task_util;
		__entry->capacity = r->capacity;
		__entry->margin_valid = r->margin_valid;
	),
	TP_printk("pid=%d prev_cpu=%d outcome=%s reason=%d raw_candidate=%d ems_candidate=%d ehmp_candidate=%d dispatcher_cpu=%d task_util=%u capacity=%u margin_valid=%d",
		__entry->pid, __entry->prev_cpu,
		__print_symbolic(__entry->outcome,
			{ EMS_ACTIVE_ACCEPTED, "accepted" },
			{ EMS_ACTIVE_DECLINED, "declined_fallback" },
			{ EMS_ACTIVE_INVALID, "invalid_fallback" },
			{ EMS_ACTIVE_ONTIME_BYPASS, "ontime_bypass" },
			{ EMS_ACTIVE_ONTIME_OVERRIDE, "ontime_override_fallback" }),
		__entry->reason, __entry->raw_cpu, __entry->ems_cpu,
		__entry->ehmp_cpu, __entry->dispatcher_cpu, __entry->task_util,
		__entry->capacity, __entry->margin_valid)
);

TRACE_DEFINE_ENUM(EMS_ENERGY_ACTIVE);
TRACE_DEFINE_ENUM(EMS_ENERGY_EHMP);
TRACE_DEFINE_ENUM(EMS_ENERGY_EHMP_FALLBACK);

TRACE_EVENT(ems_energy_timing,
	TP_PROTO(pid_t pid, enum ems_energy_path path, u64 duration_ns),
	TP_ARGS(pid, path, duration_ns),
	TP_STRUCT__entry(
		__field(pid_t, pid)
		__field(int, path)
		__field(u64, duration_ns)
	),
	TP_fast_assign(
		__entry->pid = pid;
		__entry->path = path;
		__entry->duration_ns = duration_ns;
	),
	TP_printk("pid=%d path=%s duration_ns=%llu",
		__entry->pid, __print_symbolic(__entry->path,
			{ EMS_ENERGY_ACTIVE, "active" },
			{ EMS_ENERGY_EHMP, "ehmp" },
			{ EMS_ENERGY_EHMP_FALLBACK, "ehmp_fallback" }),
		__entry->duration_ns)
);

#endif

#include <trace/define_trace.h>
