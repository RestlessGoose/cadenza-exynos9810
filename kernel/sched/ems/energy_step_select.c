// SPDX-License-Identifier: GPL-2.0
/*
 * Energy Step recurrence and postponement derived from Samsung Exynos 2100
 * SM-G998B Android 15 OSRC, kernel/sched/ems/energy_step.c and energy.c.
 * Copyright (C) 2019 Samsung Electronic Corporation
 */
#include "../sched.h"
#include "energy_step.h"

unsigned int esg_step_power(const struct esg_opp *rows, unsigned int count,
			    unsigned int divisor)
{
	return (rows[count - 1].power - rows[0].power) / divisor;
}

bool esg_range(const struct esg_opp *rows, unsigned int count,
	       unsigned int min_freq, unsigned int max_freq, bool boost,
	       struct esg_range *range)
{
	unsigned int i;

	range->first = range->last = count;
	range->boost = boost;
	for (i = 0; i < count && rows[i].freq <= max_freq; i++) {
		if (rows[i].boost && !boost)
			continue;
		range->last = i;
		if (range->first == count && rows[i].freq >= min_freq)
			range->first = i;
	}
	/* If the floor is impossible, keep the highest OPP under the ceiling. */
	if (range->first == count)
		range->first = range->last;
	return range->last != count;
}

unsigned int esg_ceil(const struct esg_opp *rows, const struct esg_range *range,
		     unsigned int freq)
{
	unsigned int i;

	for (i = range->first; i < range->last; i++)
		if ((!rows[i].boost || range->boost) && rows[i].freq >= freq)
			return i;
	return range->last;
}

unsigned int esg_step_util(const struct esg_opp *rows, const struct esg_range *range,
			   struct esg_step *step, const struct ems_part_snapshot *part,
			   unsigned int freq, unsigned int capacity, unsigned int power,
			   unsigned int patient)
{
	unsigned int i, base, occupancy;
	u64 budget;

	if (!part->valid || !part->completed || !power)
		return 0;

	if (!step->valid || step->epoch != part->epoch) {
		*step = (struct esg_step) { .valid = true, .epoch = part->epoch,
					  .generation = part->generation };
	} else if (step->generation != part->generation) {
		step->generation = part->generation;
		step->previous = step->util;
		step->cached = false;
	}

	if (!step->cached || step->increment != power ||
	    !esg_same_range(&step->range, range)) {
		/* Reuse the original input after a range or power change. */
		base = esg_ceil(rows, range, div_u64((u64)step->previous * freq, capacity));
		budget = (u64)rows[base].power + power;
		for (i = base; i < range->last; i++)
			if ((!rows[i].boost || range->boost) && rows[i].power >= budget)
				break;

		occupancy = (part->history[0] + part->history[1]) / 2;
		step->util = ((u64)rows[i].capacity * occupancy) >> SCHED_CAPACITY_SHIFT;
		step->range = *range;
		step->increment = power;
		step->cached = true;
	}
	if (patient > part->completed)
		return 0;
	for (i = 0; i < patient; i++)
		if (part->history[i] <= 950)
			return 0;
	return part->running ? step->util : 0;
}

bool esg_io_update(struct esg_io *io, u64 now, bool event, unsigned int floor)
{
	bool changed = false;

	if (now - io->stamp > TICK_NSEC) {
		changed = io->vote || io->pending;
		/* Expire the published vote before a new callback refreshes stamp. */
		*io = (struct esg_io) {};
	}
	if (event && !io->pending) {
		io->ratio = io->ratio ? min_t(unsigned int, io->ratio * 2, SCHED_CAPACITY_SCALE) : floor;
		io->pending = true;
		changed = true;
	}
	io->stamp = now;
	return changed;
}

unsigned int esg_io_util(struct esg_io *io, u64 now, unsigned int floor, bool advance)
{
	if (now - io->stamp > TICK_NSEC) {
		*io = (struct esg_io) {};
		return 0;
	}
	if (advance) {
		if (!io->pending && (io->ratio >>= 1) < floor)
			io->ratio = 0;
		io->pending = false;
		io->vote = io->ratio;
	}
	return io->vote;
}

bool esg_rt_update(struct esg_rt *rt, u64 now, bool runnable, unsigned int ratio)
{
	if (rt->ratio && now - rt->stamp > 2 * ESG_RT_FLOOR_HOLD_NS)
		*rt = (struct esg_rt) {};
	if (!runnable) {
		if (!rt->ratio)
			return false;
		*rt = (struct esg_rt) {};
		return true;
	}
	/*
	 * The stamp marks when the burst began and is never refreshed, so decay
	 * stays on its own clock and repeated enqueues cannot renew urgency. A
	 * new burst may arm only after the previous floor has fully expired.
	 */
	if (rt->ratio)
		return false;
	rt->ratio = ratio;
	rt->stamp = now;
	return true;
}

unsigned int esg_rt_util(const struct esg_rt *rt, u64 now)
{
	u64 age = now - rt->stamp;

	if (!rt->ratio || age > 2 * ESG_RT_FLOOR_HOLD_NS)
		return 0;
	/* One halving per interval bounds the tail without PELT convergence. */
	return age <= ESG_RT_FLOOR_HOLD_NS ? rt->ratio : rt->ratio >> 1;
}

unsigned int esg_target_util(unsigned int measured, unsigned int part,
			    unsigned int step, unsigned int io, unsigned int capacity,
			    bool running, int boost, unsigned int measured_margin)
{
	int util;

	measured = min(capacity, measured + measured * measured_margin / 100);
	if (!running)
		measured = measured * ESG_NO_WORK / 100;
	io = (io * capacity) >> SCHED_CAPACITY_SHIFT;
	io += io >> 2;
	util = min(capacity, max(max(measured, part), max(step, io)));
	return clamp(util + (boost >= 0 ? (int)capacity - util : util) * boost / 100,
		     0, (int)capacity);
}

u64 esg_eligible_at(const struct esg_opp *rows, const struct esg_range *range,
		    unsigned int cur, unsigned int target, u64 last, bool margin)
{
	unsigned int from, to, i, distance = 0;
	u64 intervals;

	if (!last)
		return 0;
	if (target == cur || (!margin && target > cur))
		return last + ESG_INTERVAL_NS;

	from = esg_ceil(rows, range, cur);
	to = esg_ceil(rows, range, target);
	for (i = min(from, to) + 1; i <= max(from, to); i++)
		if (!rows[i].boost || range->boost)
			distance++;
	/* First period for which distance > 5 - periods (or periods > 5). */
	intervals = 6 - min(distance, 5U);
	return last + max_t(u64, ESG_INTERVAL_NS,
			    intervals * ESG_INTERVAL_NS - ESG_INTERVAL_NS / 4);
}
