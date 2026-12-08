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
	bool valid;
};

struct esg_io {
	u64 stamp;
	unsigned int ratio;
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
#define ESG_MARGIN	25
#define ESG_NO_WORK	100

#endif
