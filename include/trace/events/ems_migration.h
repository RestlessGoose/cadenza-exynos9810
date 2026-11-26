/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM ems_migration

#if !defined(_TRACE_EMS_MIGRATION_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_EMS_MIGRATION_H
#include <linux/tracepoint.h>

TRACE_DEFINE_ENUM(EMS_BALANCE_FITS);
TRACE_DEFINE_ENUM(EMS_BALANCE_INELIGIBLE);
TRACE_DEFINE_ENUM(EMS_BALANCE_NO_MODEL);
TRACE_DEFINE_ENUM(EMS_BALANCE_NO_LIMITS);
TRACE_DEFINE_ENUM(EMS_BALANCE_NO_CAPACITY);
TRACE_DEFINE_ENUM(EMS_BALANCE_UNKNOWN_UTIL);
TRACE_DEFINE_ENUM(EMS_BALANCE_NO_FIT);
TRACE_DEFINE_ENUM(EMS_BALANCE_CHANGED);

TRACE_EVENT(ems_balance_shadow,
	TP_PROTO(pid_t pid, int src, int dst, int level,
		 const struct ems_balance_sample *sample),
	TP_ARGS(pid, src, dst, level, sample),
	TP_STRUCT__entry(
		__field(pid_t, pid)
		__field(int, src)
		__field(int, scheduler_dst)
		__field(int, level)
		__field(int, shadow_dst)
		__field(int, reason)
		__field(bool, eligible)
		__field(bool, same_group)
		__field(bool, dst_idle)
		__field(bool, overutilized)
		__field(unsigned long, task_util)
		__field(unsigned long, dst_cfs)
		__field(unsigned long, dst_rt)
		__field(unsigned int, ceiling)
		__field(unsigned int, fair_capacity)
	),
	TP_fast_assign(
		__entry->pid = pid;
		__entry->src = src;
		__entry->scheduler_dst = dst;
		__entry->level = level;
		__entry->shadow_dst = sample->reason == EMS_BALANCE_FITS ? dst : -1;
		__entry->reason = sample->reason;
		__entry->eligible = sample->eligible;
		__entry->same_group = sample->same_group;
		__entry->dst_idle = sample->dst_idle;
		__entry->overutilized = sample->overutilized;
		__entry->task_util = sample->task_util;
		__entry->dst_cfs = sample->dst_cfs;
		__entry->dst_rt = sample->dst_rt;
		__entry->ceiling = sample->ceiling;
		__entry->fair_capacity = sample->fair_capacity;
	),
	TP_printk("pid=%d src=%d scheduler_dst=%d level=%d shadow_dst=%d reason=%s eligible=%d same_group=%d dst_idle=%d overutilized=%d task_util=%lu dst_cfs=%lu dst_rt=%lu ceiling=%u fair_capacity=%u",
		  __entry->pid, __entry->src, __entry->scheduler_dst, __entry->level,
		  __entry->shadow_dst,
		  __print_symbolic(__entry->reason,
			{ EMS_BALANCE_FITS, "fits" },
			{ EMS_BALANCE_INELIGIBLE, "ineligible" },
			{ EMS_BALANCE_NO_MODEL, "no_model" },
			{ EMS_BALANCE_NO_LIMITS, "no_limits" },
			{ EMS_BALANCE_NO_CAPACITY, "no_capacity" },
			{ EMS_BALANCE_UNKNOWN_UTIL, "unknown_util" },
			{ EMS_BALANCE_NO_FIT, "no_fit" },
			{ EMS_BALANCE_CHANGED, "snapshot_changed" }),
		  __entry->eligible, __entry->same_group, __entry->dst_idle,
		  __entry->overutilized, __entry->task_util, __entry->dst_cfs,
		  __entry->dst_rt, __entry->ceiling, __entry->fair_capacity)
);
#endif

#include <trace/define_trace.h>
