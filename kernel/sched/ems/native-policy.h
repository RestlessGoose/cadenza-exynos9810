/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_NATIVE_POLICY_H
#define _SCHED_EMS_NATIVE_POLICY_H

/* Same guard as the 125% legacy fair capacity margin. */
#define EMS_ONTIME_DEFAULT_PCT 80
#define EMS_BAND_STAGE_MASK 15ULL
#define EMS_BAND_UPDATE_NS 20000000ULL

static inline bool ems_native_fit(unsigned long task, unsigned long cfs,
				  unsigned int fair)
{
	return cfs < fair && task < fair - cfs;
}

static inline bool ems_ontime_promote(unsigned int util, unsigned int ceiling,
				      unsigned int up_pct)
{
	return util && ceiling && util * 100U >= ceiling * up_pct;
}

static inline bool ems_ontime_boundary(unsigned int util, unsigned int reference, int pct)
{
	return pct >= 0 && reference && (u64)util * 100 >= (u64)reference * pct;
}

static inline bool ems_ontime_covered(unsigned long cfs, unsigned int fair, unsigned int ratio)
{
	return (u64)cfs * 100 < (u64)fair * ratio;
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

static inline bool ems_frt_below_ratio(unsigned long util, unsigned long cap,
				       unsigned int ratio)
{
	return cap && (u64)util * 100 < (u64)cap * ratio;
}

static inline unsigned int ems_frt_domain_tier(bool covered, bool parked)
{
	return 2 * covered + !parked;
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
						   unsigned int dst_demand,
						   unsigned int dst_fair,
						   unsigned int down_pct,
						   unsigned int queued,
						   unsigned long src_util,
						   unsigned int src_fair)
{
	/* Callers have already declined unavailable OPP snapshots. */
	if (!dst_demand || dst_demand * 100U < dst_fair * down_pct)
		return true;

	/* Preserve the donor's source contention escape in source units. */
	return queued > 1 && src_util >= src_fair && src_task < (src_util >> 1);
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

static inline bool ems_lbt_ratio_pressure(unsigned long util, unsigned long cap,
					  unsigned int ratio)
{
	return (u64)util * 100 > (u64)cap * ratio;
}

/* A zero ratio selects the original platform predicate for that level. */
static inline bool ems_lbt_configured_pressure(unsigned long util,
		unsigned long orig, unsigned long fair, bool local,
		unsigned int ratios)
{
	unsigned int ratio = local ? ratios & 0xff : ratios >> 8;

	if (!ratio || !orig || !fair)
		return ems_lbt_pressure(util, orig, fair, local);
	return ems_lbt_ratio_pressure(util, local ? orig : fair, ratio);
}

static inline bool ems_lbt_allows(bool pressure, bool overloaded, bool misfit,
				  bool imbalanced, bool asym, bool retry)
{
	return pressure || overloaded || misfit || imbalanced || asym || retry;
}

#endif
