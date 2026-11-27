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
#endif

#include <trace/define_trace.h>
