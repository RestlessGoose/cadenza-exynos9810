/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_PELT_H
#define _SCHED_EMS_PELT_H

/* CONFIG_SCHED_EMS_USS_SSE depends on ARM64 for single-copy u64 accesses. */
static inline u64 ems_pelt_pair(u32 uss, u32 sse)
{
	return (u64)sse << 32 | uss;
}

static inline u32 ems_pelt_uss(u64 pair)
{
	return (u32)pair;
}

static inline u32 ems_pelt_sse(u64 pair)
{
	return pair >> 32;
}

static inline u64 ems_pelt_add_pair(u64 pair, u32 uss, u32 sse)
{
	return ems_pelt_pair(min_t(u64, (u64)ems_pelt_uss(pair) + uss, U32_MAX),
			     min_t(u64, (u64)ems_pelt_sse(pair) + sse, U32_MAX));
}

#endif
