/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_NATIVE_POLICY_H
#define _SCHED_EMS_NATIVE_POLICY_H

/* Same guard as the 125% legacy fair capacity margin. */
#define EMS_ONTIME_DEFAULT_PCT 80

static inline bool ems_native_fit(unsigned long task, unsigned long cfs,
				  unsigned long rt, unsigned int fair,
				  unsigned int ceiling)
{
	return cfs < fair && task < fair - cfs &&
	       rt < ceiling && cfs < ceiling - rt && task < ceiling - rt - cfs;
}

static inline bool ems_ontime_promote(unsigned int util, unsigned int ceiling,
				      unsigned int up_pct)
{
	return util && ceiling && util * 100U >= ceiling * up_pct;
}

/* Encode timestamp zero separately from the unarmed state. */
static inline bool ems_ontime_mature(u64 start, u64 runtime, u64 residency)
{
	return start && runtime - (start - 1) >= residency;
}

static inline bool ems_band_has_room(u64 util, u64 cap, unsigned int crowd)
{
	return cap && util * 100 <= cap * crowd;
}

static inline bool ems_rt_fits(unsigned long task, unsigned long cfs,
			       unsigned long rt, unsigned long dl, unsigned long cap)
{
	return dl < cap && cfs < cap - dl && rt < cap - dl - cfs &&
	       task < cap - dl - cfs - rt;
}

static inline bool ems_rt_victim_eligible(int task_prio, int incumbent_prio,
					   int max_rt_prio, unsigned long task,
					   unsigned long dl, unsigned long cap)
{
	return task_prio < incumbent_prio && incumbent_prio < max_rt_prio &&
	       dl < cap && task < cap - dl;
}

/* Callers cap utilization and capacity to the scheduler's 1024 scale. */
static inline bool ems_rt_lighter(unsigned long util, unsigned long cap,
				  unsigned long best_util, unsigned long best_cap)
{
	return util * best_cap < best_util * cap;
}

static inline bool ems_ontime_allow_demote_between(unsigned int src_task,
						   unsigned int dst_task,
						   unsigned int dst_fair,
						   unsigned int down_pct,
						   unsigned int queued,
						   unsigned long src_util,
						   unsigned int src_fair)
{
	/* Invalid views defer to generic balancing. */
	if (!dst_task || !dst_fair || !src_fair || dst_task * 100U < dst_fair * down_pct)
		return true;

	/* Preserve the donor's source contention escape in source units. */
	return queued > 1 && src_util >= src_fair && src_task < (src_util >> 1);
}

static inline bool ems_ontime_allow_demote(unsigned int task,
					   unsigned int dst_fair,
					   unsigned int down_pct,
					   unsigned int queued,
					   unsigned long src_util,
					   unsigned int src_fair)
{
	return ems_ontime_allow_demote_between(task, task, dst_fair, down_pct,
					      queued, src_util, src_fair);
}

static inline bool ems_lbt_pressure(unsigned long util, unsigned long orig,
				    unsigned long fair, bool local)
{
	if (!orig || !fair)
		return true; /* Unknown capacity must not block balancing. */
	if (local)
		return util * 100 > orig * 35; /* Existing crownlte bottom threshold. */
	return util * (orig + (orig >> 2)) > fair * orig;
}

/* A zero ratio selects the original platform predicate for that level. */
static inline bool ems_lbt_configured_pressure(unsigned long util,
		unsigned long orig, unsigned long fair, bool local,
		unsigned int ratios)
{
	unsigned int ratio = local ? ratios & 0xff : ratios >> 8;

	if (!ratio || !orig || !fair)
		return ems_lbt_pressure(util, orig, fair, local);
	return util * 100 > (local ? orig : fair) * ratio;
}

static inline bool ems_lbt_allows(bool pressure, bool overloaded, bool misfit,
				  bool imbalanced, bool asym, bool retry)
{
	return pressure || overloaded || misfit || imbalanced || asym || retry;
}

#endif
