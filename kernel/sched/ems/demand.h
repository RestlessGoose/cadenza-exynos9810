/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_DEMAND_H
#define _SCHED_EMS_DEMAND_H

/*
 * Shadow-only recurrence candidate from completed class PELT observations.
 * PELT handles increases during execution. Keep only recent evidence of
 * comparable activations so an isolated spike cannot train a prediction.
 */
#define EMS_DEMAND_HALF_NS	(32ULL * NSEC_PER_MSEC)
#define EMS_DEMAND_EXPIRE_NS	(2 * EMS_DEMAND_HALF_NS)

static inline unsigned int
ems_demand_predict(const struct ems_demand_history *history, u64 now)
{
	u64 age = now - history->stamp;

	if (age >= EMS_DEMAND_EXPIRE_NS)
		return 0;
	return age >= EMS_DEMAND_HALF_NS ? history->repeat >> 1 : history->repeat;
}

static inline void ems_demand_complete(struct ems_demand_history *history,
				       u64 now, unsigned int measured)
{
	unsigned int low, high;

	measured = min_t(unsigned int, measured, SCHED_CAPACITY_SCALE);
	low = min(measured, (unsigned int)history->recent);
	high = max(measured, (unsigned int)history->recent);
	history->repeat = now - history->stamp < EMS_DEMAND_EXPIRE_NS &&
			  low && high - low <= low ? low : 0;
	history->recent = measured;
	history->stamp = now;
}

#endif
