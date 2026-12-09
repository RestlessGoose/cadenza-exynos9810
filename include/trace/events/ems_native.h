/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM ems_native

#if !defined(_TRACE_EMS_NATIVE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_EMS_NATIVE_H

#include <linux/exynos_sched_boost.h>
#include <linux/tracepoint.h>

#define EMS_WAKE_GLOBAL_ACTIVE	(1U << 3)
#define EMS_WAKE_PREF_SELECTED	(1U << 4)
#define EMS_WAKE_GLOBAL_SELECTED	(1U << 5)

TRACE_DEFINE_ENUM(KERNEL_PERF_TOUCH);
TRACE_DEFINE_ENUM(KERNEL_PERF_UFC);

TRACE_EVENT(ems_native_wake,
	TP_PROTO(pid_t pid, int prev, int cpu, const char *policy, unsigned int reasons),
	TP_ARGS(pid, prev, cpu, policy, reasons),
	TP_STRUCT__entry(
		__field(pid_t, pid)
		__field(int, prev)
		__field(int, cpu)
		__string(policy, policy)
		__field(unsigned int, reasons)
	),
	TP_fast_assign(
		__entry->pid = pid;
		__entry->prev = prev;
		__entry->cpu = cpu;
		__assign_str(policy, policy);
		__entry->reasons = reasons;
	),
	TP_printk("pid=%d prev=%d cpu=%d policy=%s reasons=%s",
		  __entry->pid, __entry->prev, __entry->cpu, __get_str(policy),
		  __print_flags(__entry->reasons, "|",
			{ 1U << KERNEL_PERF_TOUCH, "touch" },
			{ 1U << KERNEL_PERF_UFC, "ufc" },
			{ SCHEDTUNE_PERF_USER, "schedtune" },
			{ EMS_WAKE_GLOBAL_ACTIVE, "global_active" },
			{ EMS_WAKE_PREF_SELECTED, "prefer_perf_selected" },
			{ EMS_WAKE_GLOBAL_SELECTED, "global_selected" }))
);

TRACE_EVENT(ems_native_ontime,
	TP_PROTO(pid_t pid, int src, int dst, bool queue, bool success),
	TP_ARGS(pid, src, dst, queue, success),
	TP_STRUCT__entry(
		__field(pid_t, pid)
		__field(int, src)
		__field(int, dst)
		__field(bool, queue)
		__field(bool, success)
	),
	TP_fast_assign(
		__entry->pid = pid;
		__entry->src = src;
		__entry->dst = dst;
		__entry->queue = queue;
		__entry->success = success;
	),
	TP_printk("pid=%d src=%d dst=%d phase=%s success=%d",
		  __entry->pid, __entry->src, __entry->dst,
		  __entry->queue ? "queue" : "detach", __entry->success)
);
#if defined(CONFIG_SCHED_EMS_USS_SSE) && defined(CONFIG_TRACEPOINTS)
TRACE_EVENT(ems_demand_shadow,
	TP_PROTO(pid_t pid, int cpu, unsigned int class, bool sleep, bool sampled,
		 unsigned int measured, unsigned int runnable,
		 unsigned int util_est, unsigned int predicted),
	TP_ARGS(pid, cpu, class, sleep, sampled, measured, runnable, util_est, predicted),
	TP_STRUCT__entry(
		__field(pid_t, pid)
		__field(int, cpu)
		__field(unsigned int, class)
		__field(bool, sleep)
		__field(bool, sampled)
		__field(unsigned int, measured)
		__field(unsigned int, runnable)
		__field(unsigned int, util_est)
		__field(unsigned int, predicted)
	),
	TP_fast_assign(
		__entry->pid = pid;
		__entry->cpu = cpu;
		__entry->class = class;
		__entry->sleep = sleep;
		__entry->sampled = sampled;
		__entry->measured = measured;
		__entry->runnable = runnable;
		__entry->util_est = util_est;
		__entry->predicted = predicted;
	),
	TP_printk("pid=%d cpu=%d class=%u phase=%s sampled=%d measured=%u runnable=%u util_est=%u predicted=%u",
		  __entry->pid, __entry->cpu, __entry->class,
		  __entry->sleep ? "sleep" : "wake", __entry->sampled,
		  __entry->measured,
		  __entry->runnable, __entry->util_est, __entry->predicted)
);
#endif
#endif

#include <trace/define_trace.h>
