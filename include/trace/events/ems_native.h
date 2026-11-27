/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM ems_native

#if !defined(_TRACE_EMS_NATIVE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_EMS_NATIVE_H

#include <linux/tracepoint.h>

TRACE_EVENT(ems_native_wake,
	TP_PROTO(pid_t pid, int prev, int cpu, const char *policy),
	TP_ARGS(pid, prev, cpu, policy),
	TP_STRUCT__entry(
		__field(pid_t, pid)
		__field(int, prev)
		__field(int, cpu)
		__string(policy, policy)
	),
	TP_fast_assign(
		__entry->pid = pid;
		__entry->prev = prev;
		__entry->cpu = cpu;
		__assign_str(policy, policy);
	),
	TP_printk("pid=%d prev=%d cpu=%d policy=%s",
		  __entry->pid, __entry->prev, __entry->cpu, __get_str(policy))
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
#endif

#include <trace/define_trace.h>
