/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_ENERGY_STEP_H
#define _SCHED_EMS_ENERGY_STEP_H

#include "part.h"

enum esg_calibration {
	ESG_MEASURED_MARGIN,
	ESG_STEP_DIVISOR,
	ESG_PATIENT_WINDOWS,
	ESG_CALIBRATION_COUNT,
};

struct esg_opp {
	unsigned int freq, capacity, power;
	bool boost;
};

struct esg_range {
	unsigned int first, last;
	bool boost;
};

struct esg_step {
	u64 epoch, generation;
	unsigned int previous, util, increment;
	struct esg_range range;
	bool valid, cached;
};

struct esg_io {
	u64 stamp;
	unsigned int ratio, vote;
	bool pending;
};

/*
 * Transient floor for newly runnable RT work. PELT cannot describe a task that
 * has not run yet, so util_avg is still near zero when the burst begins. The
 * floor covers that gap from runnable state alone and expires on its own clock,
 * independent of PELT convergence or further enqueue events.
 *
 * The grant names an OPP index rather than a utilization ratio. Calibrated
 * capacities are absolute CoreMark-scale values whose top entry is not 1024, so
 * converting one into a ratio and back loses the anchor; an index selects the
 * same row esg_ceil() would return and works for uncalibrated policies too.
 */
struct esg_rt {
	u64 stamp;
	unsigned int opp;
};

struct ems_group;
struct rq;

int esg_map_power(const struct ems_group *group, const struct esg_opp *rates,
		  struct esg_opp *rows, unsigned int count);
unsigned int esg_measured_demand(struct rq *rq, const struct ems_group *group,
				 unsigned int reference);

#define ESG_INTERVAL_NS	(4ULL * NSEC_PER_MSEC)
#define ESG_DEFAULT_STEP_DIVISOR	4
#define ESG_DEFAULT_PATIENT_WINDOWS	0
#define ESG_DEFAULT_MEASURED_MARGIN	25
#define ESG_NO_WORK	100

/*
 * The grant holds for one sampling interval and expires after a second, so a
 * burst is covered for at most 8ms. Re-arming requires the queue to have gone
 * idle in between, which bounds periodic RT activity without a separate timer:
 * each arming publishes its own recheck deadline through esg_recheck().
 */
#define ESG_RT_FLOOR_HOLD_NS	ESG_INTERVAL_NS
#define ESG_RT_FLOOR_EXPIRE_NS	(2ULL * ESG_INTERVAL_NS)
/* Second-lowest OPP, clamped into the live range by esg_rt_opp(). */
#define ESG_RT_FLOOR_OPP_INDEX	1

static inline bool esg_same_range(const struct esg_range *a,
				  const struct esg_range *b)
{
	return a->first == b->first && a->last == b->last && a->boost == b->boost;
}

unsigned int esg_step_power(const struct esg_opp *rows, unsigned int count,
			    unsigned int divisor);
bool esg_range(const struct esg_opp *rows, unsigned int count,
	       unsigned int min_freq, unsigned int max_freq, bool boost,
	       struct esg_range *range);
unsigned int esg_ceil(const struct esg_opp *rows, const struct esg_range *range,
		     unsigned int freq);
unsigned int esg_step_util(const struct esg_opp *rows, const struct esg_range *range,
			   struct esg_step *step, const struct ems_part_snapshot *part,
			   unsigned int freq, unsigned int capacity, unsigned int power,
			   unsigned int patient);
bool esg_io_update(struct esg_io *io, u64 now, bool event, unsigned int floor);
unsigned int esg_io_util(struct esg_io *io, u64 now, unsigned int floor, bool advance);
bool esg_rt_update(struct esg_rt *rt, u64 now, bool idle_transition,
		   bool runnable, unsigned int opp);
unsigned int esg_rt_opp(const struct esg_rt *rt, u64 now);
unsigned int esg_target_util(unsigned int measured, unsigned int part,
			    unsigned int step, unsigned int io, unsigned int capacity,
			    bool running, int boost, unsigned int measured_margin);
u64 esg_eligible_at(const struct esg_opp *rows, const struct esg_range *range,
		    unsigned int cur, unsigned int target, u64 last, bool margin);

#endif
