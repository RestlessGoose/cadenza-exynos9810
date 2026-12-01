/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _KERNEL_SCHED_PELT_H
#define _KERNEL_SCHED_PELT_H

#define LOAD_AVG_PERIOD 32
#define LOAD_AVG_MAX 47742
#define PELT_PERIOD 1024

/* Precomputed fixed inverse multiplies for multiplication by y^n */
static const u32 runnable_avg_yN_inv[] = {
	0xffffffff, 0xfa83b2da, 0xf5257d14, 0xefe4b99a, 0xeac0c6e6, 0xe5b906e6,
	0xe0ccdeeb, 0xdbfbb796, 0xd744fcc9, 0xd2a81d91, 0xce248c14, 0xc9b9bd85,
	0xc5672a10, 0xc12c4cc9, 0xbd08a39e, 0xb8fbaf46, 0xb504f333, 0xb123f581,
	0xad583ee9, 0xa9a15ab4, 0xa5fed6a9, 0xa2704302, 0x9ef5325f, 0x9b8d39b9,
	0x9837f050, 0x94f4efa8, 0x91c3d373, 0x8ea4398a, 0x8b95c1e3, 0x88980e80,
	0x85aac367, 0x82cd8698,
};

/*
 * Approximate:
 *   val * y^n,    where y^32 ~= 0.5 (~1 scheduling period)
 */
static inline u64 decay_load(u64 val, u64 n)
{
	unsigned int local_n;

	if (!n)
		return val;
	else if (unlikely(n > LOAD_AVG_PERIOD * 63))
		return 0;

	/* after bounds checking we can collapse to 32-bit */
	local_n = n;

	/*
	 * As y^PERIOD = 1/2, we can combine
	 *    y^n = 1/2^(n/PERIOD) * y^(n%PERIOD)
	 * With a look-up table which covers y^n (n<PERIOD)
	 *
	 * To achieve constant time decay_load.
	 */
	if (unlikely(local_n >= LOAD_AVG_PERIOD)) {
		val >>= local_n / LOAD_AVG_PERIOD;
		local_n %= LOAD_AVG_PERIOD;
	}

	val = mul_u64_u32_shr(val, runnable_avg_yN_inv[local_n], 32);
	return val;
}

static inline u32 pelt_divider(const struct sched_avg *sa)
{
	return LOAD_AVG_MAX - PELT_PERIOD + sa->period_contrib;
}

/* Round phase conversions once, keeping the residual below one average unit. */
static inline u64 pelt_rebase(u64 sum, u32 from, u32 to)
{
	u32 rem;
	u64 whole;

	if (!sum || from == to)
		return sum;

	whole = div_u64_rem(sum, from, &rem);
	return whole * to + min((rem * to + from / 2) / from, to - 1);
}

static inline void pelt_publish(struct sched_avg *sa, u32 divider)
{
	sa->load_avg = div_u64(sa->load_sum, divider);
	sa->util_avg = sa->util_sum / divider;
}

static inline u64 pelt_elapsed(u64 now, struct sched_avg *sa)
{
	u64 delta = now - sa->last_update_time;

	if ((s64)delta < 0) {
		sa->last_update_time = now;
		return 0;
	}

	delta >>= 10;
	sa->last_update_time += delta << 10;
	return delta;
}

static inline u64 pelt_accumulate(u64 delta, struct sched_avg *sa, u32 *contrib,
				  bool active)
{
	u32 phase = sa->period_contrib;
	u64 total = delta + phase;
	u64 periods = total / PELT_PERIOD;
	u32 tail = total % PELT_PERIOD;

	sa->period_contrib = tail;
	*contrib = active ? delta : 0;
	if (periods) {
		sa->load_sum = decay_load(sa->load_sum, periods);
		sa->util_sum = decay_load(sa->util_sum, periods);
		/* Previous partial period, full periods, and current tail. */
		if (active)
			*contrib = decay_load(PELT_PERIOD - phase, periods) +
				LOAD_AVG_MAX - decay_load(LOAD_AVG_MAX, periods) -
				PELT_PERIOD + tail;
	}

	return periods;
}

static inline void pelt_align(struct sched_avg *sa, const struct sched_avg *rq)
{
	u32 from = pelt_divider(sa);
	u32 to = pelt_divider(rq);

	sa->load_sum = pelt_rebase(sa->load_sum, from, to);
	sa->util_sum = pelt_rebase(sa->util_sum, from, to);
	sa->last_update_time = rq->last_update_time;
	sa->period_contrib = rq->period_contrib;
	pelt_publish(sa, to);
}

#ifdef CONFIG_SMP
/* Close the old batch before publishing the next window to removers. */
static inline bool pelt_drain_removed(struct pelt_removed *removed,
				      struct sched_avg *sa, u64 now,
				      struct pelt_removed_sums *sum)
{
	s64 elapsed = now - sa->last_update_time;
	u64 units = elapsed < 0 ? 0 : elapsed >> 10;
	bool next = elapsed < 0 || units + sa->period_contrib >= PELT_PERIOD;
	bool pending;

	if (!next && !READ_ONCE(removed->pending))
		return false;

	raw_spin_lock(&removed->lock);
	pending = removed->pending;
	if (pending) {
		*sum = removed->sum;
		removed->sum = (struct pelt_removed_sums) {};
		WRITE_ONCE(removed->pending, false);
	}
	if (next)
		removed->clock = elapsed < 0 ? now :
			sa->last_update_time + (units << 10);
	raw_spin_unlock(&removed->lock);

	if (pending) {
		sa->load_sum -= min(sa->load_sum, sum->load_sum);
		sa->util_sum -= min_t(u64, sa->util_sum, sum->util_sum);
		pelt_publish(sa, pelt_divider(sa));
	}
	return pending;
}

static inline void pelt_queue_removed(struct pelt_removed *removed,
				      const struct sched_avg *sa, bool split)
{
	unsigned long flags;
	s64 elapsed;
	u64 periods;

	raw_spin_lock_irqsave(&removed->lock, flags);
	elapsed = removed->clock - sa->last_update_time;
	periods = elapsed <= 0 ? 0 : ((elapsed >> 10) + sa->period_contrib) / PELT_PERIOD;
	removed->sum.load_sum += decay_load(sa->load_sum, periods);
	removed->sum.util_sum += decay_load(sa->util_sum, periods);
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (split) {
		removed->sum.class_sum[EMS_USS] += decay_load(sa->ems_running.sum[EMS_USS], periods);
		removed->sum.class_sum[EMS_SSE] += decay_load(sa->ems_running.sum[EMS_SSE], periods);
	}
#endif
	WRITE_ONCE(removed->pending, true);
	raw_spin_unlock_irqrestore(&removed->lock, flags);
}

static inline void pelt_copy(const struct sched_avg *from, struct sched_avg *to,
			     unsigned int ratio)
{
	/* Carry the sums, then let attachment establish the destination clock. */
	to->last_update_time = 0;
	to->period_contrib = from->period_contrib;
	to->util_sum = div_u64((u64)from->util_sum * ratio, 100);
	to->load_sum = mul_u64_u32_div(from->load_sum, ratio, 100);
	pelt_publish(to, pelt_divider(to));
}
#endif /* CONFIG_SMP */

#endif /* _KERNEL_SCHED_PELT_H */
