/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM sec_home

#if !defined(_TRACE_SEC_HOME_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_SEC_HOME_H

#include <linux/tracepoint.h>

TRACE_EVENT(sec_home,
	TP_PROTO(const char *stage, int value),
	TP_ARGS(stage, value),
	TP_STRUCT__entry(
		__string(stage, stage)
		__field(int, value)
	),
	TP_fast_assign(
		__assign_str(stage, stage);
		__entry->value = value;
	),
	TP_printk("%s=%d", __get_str(stage), __entry->value)
);

#endif
#include <trace/define_trace.h>
