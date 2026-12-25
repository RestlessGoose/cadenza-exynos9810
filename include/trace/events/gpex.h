/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM gpex

#if !defined(_TRACE_GPEX_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_GPEX_H

#include <linux/tracepoint.h>

TRACE_EVENT(gpex_clock,
	TP_PROTO(int requested, int target, int actual, int floor,
		 int ceiling, int cal_ret),
	TP_ARGS(requested, target, actual, floor, ceiling, cal_ret),
	TP_STRUCT__entry(
		__field(int, requested)
		__field(int, target)
		__field(int, actual)
		__field(int, floor)
		__field(int, ceiling)
		__field(int, cal_ret)
	),
	TP_fast_assign(
		__entry->requested = requested;
		__entry->target = target;
		__entry->actual = actual;
		__entry->floor = floor;
		__entry->ceiling = ceiling;
		__entry->cal_ret = cal_ret;
	),
	TP_printk("requested=%d target=%d actual=%d floor=%d ceiling=%d cal_ret=%d",
		  __entry->requested, __entry->target, __entry->actual,
		  __entry->floor, __entry->ceiling, __entry->cal_ret)
);

TRACE_EVENT(gpex_sample,
	TP_PROTO(int util, int requested),
	TP_ARGS(util, requested),
	TP_STRUCT__entry(
		__field(int, util)
		__field(int, requested)
	),
	TP_fast_assign(
		__entry->util = util;
		__entry->requested = requested;
	),
	TP_printk("util=%d requested=%d",
		  __entry->util, __entry->requested)
);

TRACE_EVENT(gpex_lock,
	TP_PROTO(int owner, int cmd, int input, int slot, int floor, int cap),
	TP_ARGS(owner, cmd, input, slot, floor, cap),
	TP_STRUCT__entry(
		__field(int, owner)
		__field(int, cmd)
		__field(int, input)
		__field(int, slot)
		__field(int, floor)
		__field(int, cap)
	),
	TP_fast_assign(
		__entry->owner = owner;
		__entry->cmd = cmd;
		__entry->input = input;
		__entry->slot = slot;
		__entry->floor = floor;
		__entry->cap = cap;
	),
	TP_printk("owner=%d cmd=%d input=%d slot=%d floor=%d cap=%d",
		  __entry->owner, __entry->cmd, __entry->input,
		  __entry->slot, __entry->floor, __entry->cap)
);

TRACE_EVENT(gpex_delay,
	TP_PROTO(int expired, int delay_ms, int owns_mm),
	TP_ARGS(expired, delay_ms, owns_mm),
	TP_STRUCT__entry(
		__field(int, expired)
		__field(int, delay_ms)
		__field(int, owns_mm)
	),
	TP_fast_assign(
		__entry->expired = expired;
		__entry->delay_ms = delay_ms;
		__entry->owns_mm = owns_mm;
	),
	TP_printk("expired=%d delay_ms=%d owns_mm=%d",
		  __entry->expired, __entry->delay_ms, __entry->owns_mm)
);

TRACE_EVENT(gpex_qos,
	TP_PROTO(int flags, int value, int unset),
	TP_ARGS(flags, value, unset),
	TP_STRUCT__entry(
		__field(int, flags)
		__field(int, value)
		__field(int, unset)
	),
	TP_fast_assign(
		__entry->flags = flags;
		__entry->value = value;
		__entry->unset = unset;
	),
	TP_printk("flags=%d value=%d unset=%d",
		  __entry->flags, __entry->value, __entry->unset)
);

TRACE_EVENT(gpex_ifpo,
	TP_PROTO(int target, int result),
	TP_ARGS(target, result),
	TP_STRUCT__entry(
		__field(int, target)
		__field(int, result)
	),
	TP_fast_assign(
		__entry->target = target;
		__entry->result = result;
	),
	TP_printk("target=%d result=%d",
		  __entry->target, __entry->result)
);

#endif

#include <trace/define_trace.h>
