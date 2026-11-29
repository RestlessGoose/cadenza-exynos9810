// SPDX-License-Identifier: GPL-2.0
/*
 * Periodic Active Ratio Tracking, adapted from Samsung N975F Android 12
 * OSRC (Linux 4.14.113), kernel/sched/ems/multi_load.c.
 *
 * Original multi_load.c copyright (C) 2018 Samsung Electronics Co., Ltd.
 */
#include <linux/math64.h>
#include <linux/timekeeping.h>

#include "../sched.h"

static unsigned int low_patten_count = 3;
static unsigned int low_patten_thres = SCHED_CAPACITY_SCALE;
static unsigned int low_patten_stdev = 200;

static unsigned int part_ratio(u64 active)
{
	return div64_u64(active << SCHED_CAPACITY_SHIFT, PART_PERIOD_NS);
}

static void part_statistics(struct ems_part *part)
{
	unsigned int sum = 0, maximum = 0, pair_sum = 0, count = 0;
	unsigned int mean, variance = 0;
	int i;

	for (i = 0; i < PART_HISTORY_SIZE; i += 2) {
		unsigned int first = part->history[i];
		unsigned int second = part->history[i + 1];
		unsigned int pair = first + second;

		sum += pair;
		maximum = max(maximum, max(first, second));
		if (pair) {
			pair_sum += pair;
			count++;
		}
	}
	part->average = sum / PART_HISTORY_SIZE;
	part->maximum = maximum;
	part->estimate = 0;
	part->deviation = 0;

	if (count <= 1)
		return;
	mean = pair_sum / count;
	for (i = 0; i < PART_HISTORY_SIZE; i += 2) {
		int pair = part->history[i] + part->history[i + 1];
		int diff = pair - (int)mean;

		if (pair)
			variance += diff * diff;
	}
	part->deviation = int_sqrt(variance / (count - 1));
	if (count >= READ_ONCE(low_patten_count) &&
	    mean <= READ_ONCE(low_patten_thres) &&
	    part->deviation <= READ_ONCE(low_patten_stdev))
		part->estimate = mean / 2;
}

static void part_push_history(struct ems_part *part, u64 periods)
{
	unsigned int filled = part->running ? SCHED_CAPACITY_SCALE : 0;

	/*
	 * The first completed period may be partial. When the gap fills more
	 * than the ring, skip overwritten entries but keep the donor's ring
	 * position, including the alignment of adjacent pairs.
	 */
	part->last = (part->last + 1) % PART_HISTORY_SIZE;
	part->history[part->last] = part->recent;
	periods--;
	if (periods > PART_HISTORY_SIZE) {
		u64 skipped;

		div64_u64_rem(periods - PART_HISTORY_SIZE, PART_HISTORY_SIZE,
			      &skipped);
		part->last = (part->last + skipped) % PART_HISTORY_SIZE;
		periods = PART_HISTORY_SIZE;
	}
	while (periods--) {
		part->last = (part->last + 1) % PART_HISTORY_SIZE;
		part->history[part->last] = filled;
	}
	part_statistics(part);
}

static void part_account(struct ems_part *part, u64 now)
{
	u64 periods, remainder;

	if (now < part->updated)
		return;
	if (part->boosted && now - part->boost_start > PART_BOOST_NS)
		part->boosted = false;

	periods = div64_u64_rem(now - part->period_start, PART_PERIOD_NS,
				 &remainder);
	if (part->running) {
		u64 end = part->period_start + PART_PERIOD_NS;

		part->active_ns += min(now, end) - part->updated;
		part->recent = part_ratio(part->active_ns);
	}

	if (periods) {
		part_push_history(part, periods);
		part->active_ns = part->running ? remainder : 0;
		part->recent = part_ratio(part->active_ns);
		part->period_start = now - remainder;
	}
	part->updated = now;
}

static void part_begin(struct ems_part *part, u64 now, bool running)
{
	part->period_start = now;
	part->updated = now;
	part->running = running;
	part->initialized = true;
}

/* Producers and the local schedutil hook are serialized by rq->lock. */
void ems_part_start(struct rq *rq)
{
	if (!rq->part.initialized && !rq->part.offline)
		part_begin(&rq->part, ktime_get_ns(), rq->nr_running != 0);
}

void ems_part_transition(struct rq *rq, bool running)
{
	struct ems_part *part = &rq->part;
	u64 now;

	if (part->offline)
		return;
	now = ktime_get_ns();
	if (!part->initialized)
		part_begin(part, now, rq->nr_running != 0);

	part_account(part, now);
	part->running = running;
}

void ems_part_fork(struct rq *rq)
{
	struct ems_part *part = &rq->part;

	ems_part_start(rq);
	if (!part->initialized)
		return;
	part->boost_start = ktime_get_ns();
	part->boosted = true;
}

void ems_part_stop(struct rq *rq)
{
	rq->part = (struct ems_part) { .offline = true };
}

void ems_part_restart(struct rq *rq)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&rq->lock, flags);
	rq->part = (struct ems_part) {};
	raw_spin_unlock_irqrestore(&rq->lock, flags);
}
