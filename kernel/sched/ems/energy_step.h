/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_ENERGY_STEP_H
#define _SCHED_EMS_ENERGY_STEP_H

#include "part.h"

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
	unsigned int previous, util;
	struct esg_range range;
	bool valid, cached;
};

struct esg_io {
	u64 stamp;
	unsigned int ratio, vote;
	bool pending;
};

struct ems_group;
struct rq;

int esg_map_power(const struct ems_group *group, const struct esg_opp *rates,
		  struct esg_opp *rows, unsigned int count);
unsigned int esg_measured_demand(struct rq *rq, const struct ems_group *group,
				 unsigned int reference);

#define ESG_INTERVAL_NS	(4ULL * NSEC_PER_MSEC)
#define ESG_STEP	4
#define ESG_PATIENT	0
#define ESG_DEFAULT_MEASURED_MARGIN	25
#define ESG_NO_WORK	100

static inline bool esg_same_range(const struct esg_range *a,
				  const struct esg_range *b)
{
	return a->first == b->first && a->last == b->last && a->boost == b->boost;
}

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
unsigned int esg_target_util(unsigned int measured, unsigned int part,
			    unsigned int step, unsigned int io, unsigned int capacity,
			    bool running, int boost, unsigned int measured_margin);
u64 esg_eligible_at(const struct esg_opp *rows, const struct esg_range *range,
		    unsigned int cur, unsigned int target, u64 last, bool margin);

#endif
