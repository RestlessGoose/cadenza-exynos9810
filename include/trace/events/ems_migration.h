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
TRACE_DEFINE_ENUM(EMS_BALANCE_UNAVAILABLE);
TRACE_DEFINE_ENUM(EMS_BALANCE_COVERED);
TRACE_DEFINE_ENUM(EMS_BALANCE_TASK_ABOVE_CEILING);
TRACE_DEFINE_ENUM(EMS_BALANCE_TASK_NO_FAIR_SPARE);
TRACE_DEFINE_ENUM(EMS_BALANCE_IDLE_HISTORY);
TRACE_DEFINE_ENUM(EMS_BALANCE_BUSY_COVERAGE);
TRACE_DEFINE_ENUM(EMS_BALANCE_RELIEF_UNAVAILABLE);
TRACE_DEFINE_ENUM(EMS_BALANCE_RELIEF_NOT_SEEN);
TRACE_DEFINE_ENUM(EMS_BALANCE_RELIEF_POSSIBLE);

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
		__field(unsigned long, dst_orig)
		__field(unsigned long, dst_effective)
		__field(unsigned long, src_cfs)
		__field(unsigned int, src_fair_capacity)
		__field(unsigned int, src_cfs_running)
		__field(int, assessment)
		__field(int, relief)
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
		__entry->dst_orig = sample->dst_orig;
		__entry->dst_effective = sample->dst_effective;
		__entry->src_cfs = sample->src_cfs;
		__entry->src_fair_capacity = sample->src_fair_capacity;
		__entry->src_cfs_running = sample->src_cfs_running;
		__entry->assessment = sample->assessment;
		__entry->relief = sample->relief;
	),
	TP_printk("pid=%d src=%d scheduler_dst=%d level=%d shadow_dst=%d reason=%s eligible=%d same_group=%d dst_idle=%d overutilized=%d task_util=%lu dst_cfs=%lu dst_rt=%lu ceiling=%u fair_capacity=%u"
		  " assessment=%s relief=%s dst_orig=%lu dst_effective=%lu"
		  " src_cfs=%lu src_fair_capacity=%u src_cfs_running=%u",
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
		  __entry->dst_rt, __entry->ceiling, __entry->fair_capacity,
		  __print_symbolic(__entry->assessment,
			{ EMS_BALANCE_UNAVAILABLE, "unavailable" },
			{ EMS_BALANCE_COVERED, "covered" },
			{ EMS_BALANCE_TASK_ABOVE_CEILING, "task_above_ceiling" },
			{ EMS_BALANCE_TASK_NO_FAIR_SPARE, "task_no_fair_spare" },
			{ EMS_BALANCE_IDLE_HISTORY, "idle_history" },
			{ EMS_BALANCE_BUSY_COVERAGE, "busy_coverage" }),
		  __print_symbolic(__entry->relief,
			{ EMS_BALANCE_RELIEF_UNAVAILABLE, "unavailable" },
			{ EMS_BALANCE_RELIEF_NOT_SEEN, "not_seen" },
			{ EMS_BALANCE_RELIEF_POSSIBLE, "possible" }),
		  __entry->dst_orig, __entry->dst_effective, __entry->src_cfs,
		  __entry->src_fair_capacity, __entry->src_cfs_running)
);

TRACE_DEFINE_ENUM(ACTIVE_BALANCE_ASYM_PACKING);
TRACE_DEFINE_ENUM(ACTIVE_BALANCE_REDUCED_CAPACITY);
TRACE_DEFINE_ENUM(ACTIVE_BALANCE_TOP_PRESSURE);
TRACE_DEFINE_ENUM(ACTIVE_BALANCE_TOP_BOOST);
TRACE_DEFINE_ENUM(ACTIVE_BALANCE_UPWARD_PRESSURE);
TRACE_DEFINE_ENUM(ACTIVE_BALANCE_EMS_MISFIT);
TRACE_DEFINE_ENUM(ACTIVE_BALANCE_FAILED_PASSIVE);
TRACE_DEFINE_ENUM(EMS_BALANCE_CURRENT_PINNED);
TRACE_DEFINE_ENUM(EMS_BALANCE_PENDING);
TRACE_DEFINE_ENUM(EMS_BALANCE_QUEUED);
TRACE_DEFINE_ENUM(EMS_BALANCE_QUEUE_FAILED);
TRACE_DEFINE_ENUM(CPU_IDLE);
TRACE_DEFINE_ENUM(CPU_NOT_IDLE);
TRACE_DEFINE_ENUM(CPU_NEWLY_IDLE);

TRACE_EVENT(ems_balance_initiate,
	TP_PROTO(int src, int dst, int target, int level, enum cpu_idle_type idle,
		 int group_type, unsigned int group_running, unsigned int failures,
		 enum active_balance_reason reason, enum ems_balance_request outcome,
		 const struct ems_balance_pressure *p),
	TP_ARGS(src, dst, target, level, idle, group_type, group_running, failures,
		reason, outcome, p),
	TP_STRUCT__entry(
		__field(int, src)
		__field(int, evaluated_dst)
		__field(int, target)
		__field(int, level)
		__field(int, idle)
		__field(int, group_type)
		__field(unsigned int, group_running)
		__field(unsigned int, failures)
		__field(int, reason)
		__field(int, outcome)
		__field(unsigned int, src_util)
		__field(unsigned int, dst_util)
		__field(unsigned int, src_capacity)
		__field(unsigned int, dst_capacity)
		__field(unsigned int, src_orig)
		__field(unsigned int, dst_orig)
		__field(unsigned int, src_cfs_running)
		__field(bool, src_active)
		__field(bool, dst_active)
		__field(bool, src_misfit)
		__field(bool, root_overutilized)
	),
	TP_fast_assign(
		__entry->src = src;
		__entry->evaluated_dst = dst;
		__entry->target = target;
		__entry->level = level;
		__entry->idle = idle;
		__entry->group_type = group_type;
		__entry->group_running = group_running;
		__entry->failures = failures;
		__entry->reason = reason;
		__entry->outcome = outcome;
		__entry->src_util = p->src_util;
		__entry->dst_util = p->dst_util;
		__entry->src_capacity = p->src_capacity;
		__entry->dst_capacity = p->dst_capacity;
		__entry->src_orig = p->src_orig;
		__entry->dst_orig = p->dst_orig;
		__entry->src_cfs_running = p->src_cfs_running;
		__entry->src_active = p->src_active;
		__entry->dst_active = p->dst_active;
		__entry->src_misfit = p->src_misfit;
		__entry->root_overutilized = p->root_overutilized;
	),
	TP_printk("src=%d evaluated_dst=%d target=%d level=%d idle=%s group_type=%d group_running=%u failures=%u reason=%s outcome=%s"
		  " src_util=%u dst_util=%u src_cap=%u dst_cap=%u src_orig=%u dst_orig=%u"
		  " src_cfs_running=%u src_active=%d dst_active=%d src_misfit=%d root_overutilized=%d",
		  __entry->src, __entry->evaluated_dst, __entry->target, __entry->level,
		  __print_symbolic(__entry->idle,
			{ CPU_IDLE, "idle" }, { CPU_NOT_IDLE, "busy" },
			{ CPU_NEWLY_IDLE, "newly_idle" }),
		  __entry->group_type, __entry->group_running, __entry->failures,
		  __print_symbolic(__entry->reason,
			{ ACTIVE_BALANCE_ASYM_PACKING, "asym_packing" },
			{ ACTIVE_BALANCE_REDUCED_CAPACITY, "idle_reduced_capacity" },
			{ ACTIVE_BALANCE_TOP_PRESSURE, "ehmp_top_pressure" },
			{ ACTIVE_BALANCE_TOP_BOOST, "ehmp_top_boost" },
			{ ACTIVE_BALANCE_UPWARD_PRESSURE, "upward_pressure" },
			{ ACTIVE_BALANCE_EMS_MISFIT, "ems_misfit" },
			{ ACTIVE_BALANCE_FAILED_PASSIVE, "failed_passive" }),
		  __print_symbolic(__entry->outcome,
			{ EMS_BALANCE_CURRENT_PINNED, "current_pinned" },
			{ EMS_BALANCE_PENDING, "pending" },
			{ EMS_BALANCE_QUEUED, "queued" },
			{ EMS_BALANCE_QUEUE_FAILED, "queue_failed" }),
		  __entry->src_util, __entry->dst_util,
		  __entry->src_capacity, __entry->dst_capacity,
		  __entry->src_orig, __entry->dst_orig,
		  __entry->src_cfs_running, __entry->src_active,
		  __entry->dst_active, __entry->src_misfit,
		  __entry->root_overutilized)
);

TRACE_DEFINE_ENUM(EMS_BALANCE_STOP_INVALID);
TRACE_DEFINE_ENUM(EMS_BALANCE_STOP_NO_RUNNABLE);
TRACE_DEFINE_ENUM(EMS_BALANCE_STOP_NO_DOMAIN);
TRACE_DEFINE_ENUM(EMS_BALANCE_STOP_NO_CANDIDATE);
TRACE_DEFINE_ENUM(EMS_BALANCE_STOP_DETACHED);

TRACE_EVENT(ems_balance_stop,
	TP_PROTO(int src, int dst, enum ems_balance_stop outcome, pid_t pid),
	TP_ARGS(src, dst, outcome, pid),
	TP_STRUCT__entry(
		__field(int, src)
		__field(int, dst)
		__field(int, outcome)
		__field(pid_t, pid)
	),
	TP_fast_assign(
		__entry->src = src;
		__entry->dst = dst;
		__entry->outcome = outcome;
		__entry->pid = pid;
	),
	TP_printk("src=%d dst=%d outcome=%s pid=%d",
		  __entry->src, __entry->dst,
		  __print_symbolic(__entry->outcome,
			{ EMS_BALANCE_STOP_INVALID, "invalid_request" },
			{ EMS_BALANCE_STOP_NO_RUNNABLE, "no_runnable" },
			{ EMS_BALANCE_STOP_NO_DOMAIN, "no_domain" },
			{ EMS_BALANCE_STOP_NO_CANDIDATE, "no_candidate" },
			{ EMS_BALANCE_STOP_DETACHED, "detached" }),
		  __entry->pid)
);
#endif

#include <trace/define_trace.h>
