/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_DEMAND_H
#define _SCHED_EMS_DEMAND_H

#include <linux/sched_ems.h>

/*
 * Shadow-only workload predictor and recurrence tracker.
 * Kept strictly passive in Shelf #03; Shelf #04 may consume the read-only
 * helpers below after on-device MAE/under-prediction validation.
 */
enum ems_task_regime {
	EMS_REGIME_COLD,
	EMS_REGIME_SHORT_BURST,
	EMS_REGIME_PERIODIC,
	EMS_REGIME_SUSTAINED,
	EMS_REGIME_MIXED,
};

#ifdef EMS_DEMAND_SHADOW_ENABLED

#ifdef CONFIG_DEBUG_FS
extern bool ems_shadow_enabled;
void ems_shadow_record_wake(bool cold, bool periodic);
void ems_shadow_record_sleep(bool cold, bool sampled, bool periodic,
			     u32 delta_exec_us, unsigned int realized,
			     unsigned int util_est, unsigned int pred_util);
#else
#define ems_shadow_enabled false
static inline void ems_shadow_record_wake(bool cold, bool periodic) {}
static inline void ems_shadow_record_sleep(bool cold, bool sampled,
					   bool periodic, u32 delta_exec_us,
					   unsigned int realized,
					   unsigned int util_est,
					   unsigned int pred_util) {}
#endif

#define EMS_DEMAND_F_WAKE_VALID	BIT(0)
#define EMS_DEMAND_F_HAS_EXEC	BIT(1)
#define EMS_DEMAND_F_HAS_PERIOD	BIT(2)
#define EMS_DEMAND_F_PERIODIC	BIT(3)
#define EMS_DEMAND_F_SHORT	BIT(4)
#define EMS_DEMAND_F_HEAVY	BIT(5)
#define EMS_DEMAND_F_HAS_SAMPLE	BIT(6)

/* Timestamps use (u32)(rq_clock(rq) >> 10) (~1.024 us ticks, wraps ~4398 s). */
#define EMS_DEMAND_HALF_US		32768U
#define EMS_DEMAND_EXPIRE_US		(2U * EMS_DEMAND_HALF_US)
#define EMS_DEMAND_PERIOD_MIN_US	1000U
#define EMS_DEMAND_PERIOD_MAX_US	50000U
#define EMS_DEMAND_SHORT_US		1000U
#define EMS_DEMAND_HEAVY_US		4000U

static inline unsigned int
ems_demand_predict_age(const struct ems_demand_history *history, s32 age_us)
{
	unsigned int pred = 0;

	if (!(history->regime_flags & EMS_DEMAND_F_HAS_EXEC) ||
	    age_us <= 0 || age_us >= (s32)EMS_DEMAND_EXPIRE_US)
		return 0;

	if (history->regime_flags & EMS_DEMAND_F_HAS_SAMPLE)
		pred = age_us >= (s32)EMS_DEMAND_HALF_US ?
		       history->repeat >> 1 : history->repeat;

	if ((history->regime_flags & EMS_DEMAND_F_PERIODIC) &&
	    history->period_ewma_us > 0) {
		unsigned int duty = min_t(unsigned int, SCHED_CAPACITY_SCALE,
			((u32)history->exec_ewma_us << SCHED_CAPACITY_SHIFT) /
			history->period_ewma_us);

		pred = max(pred, duty);
	}
	return pred;
}

static inline unsigned int
ems_demand_predict(const struct ems_demand_history *history, u32 now_us)
{
	s32 age = (s32)(now_us - history->wake_stamp_us);

	return ems_demand_predict_age(history, age);
}

static inline unsigned int
ems_demand_wake(struct ems_demand_history *history, u32 now_us, u64 exec_ns)
{
	s32 period = (s32)(now_us - history->wake_stamp_us);
	unsigned int pred;

	if (history->regime_flags & EMS_DEMAND_F_HAS_EXEC) {
		if (period >= (s32)EMS_DEMAND_PERIOD_MIN_US &&
		    period <= (s32)EMS_DEMAND_PERIOD_MAX_US) {
			if (!(history->regime_flags & EMS_DEMAND_F_HAS_PERIOD)) {
				history->period_ewma_us = (u16)period;
				history->regime_flags |= EMS_DEMAND_F_HAS_PERIOD;
				history->regime_flags &= ~EMS_DEMAND_F_PERIODIC;
			} else {
				u32 prev = history->period_ewma_us;
				u32 diff = (u32)period > prev ?
					   (u32)period - prev : prev - (u32)period;

				if (diff <= (prev >> 2))
					history->regime_flags |= EMS_DEMAND_F_PERIODIC;
				else
					history->regime_flags &= ~EMS_DEMAND_F_PERIODIC;
				history->period_ewma_us =
					(u16)((3U * prev + (u32)period) >> 2);
			}
		} else {
			history->regime_flags &= ~EMS_DEMAND_F_PERIODIC;
			if (period <= 0 || period > (s32)U16_MAX) {
				history->regime_flags &= ~EMS_DEMAND_F_HAS_PERIOD;
				history->period_ewma_us = 0;
			}
		}
	}

	pred = ems_demand_predict_age(history, period);
	history->pred_util = (u16)pred;
	history->wake_stamp_us = now_us;
	history->wake_exec_ns = exec_ns;
	history->regime_flags |= EMS_DEMAND_F_WAKE_VALID;
	return pred;
}

static inline bool
ems_demand_sleep(struct ems_demand_history *history, u32 now_us, u64 exec_ns,
		 bool sampled, unsigned int measured, u32 *delta_exec_us_out)
{
	bool valid = !!(history->regime_flags & EMS_DEMAND_F_WAKE_VALID);
	u32 delta_exec_us = 0;

	history->regime_flags &= ~EMS_DEMAND_F_WAKE_VALID;
	if (valid && exec_ns >= history->wake_exec_ns)
		delta_exec_us = min_t(u64, (exec_ns - history->wake_exec_ns) >> 10,
				      U16_MAX);
	if (delta_exec_us_out)
		*delta_exec_us_out = delta_exec_us;

	if (valid) {
		if (!(history->regime_flags & EMS_DEMAND_F_HAS_EXEC)) {
			history->exec_ewma_us = (u16)delta_exec_us;
			history->regime_flags |= EMS_DEMAND_F_HAS_EXEC;
		} else {
			history->exec_ewma_us =
				(u16)((3U * history->exec_ewma_us + delta_exec_us) >> 2);
		}
		history->regime_flags &= ~(EMS_DEMAND_F_SHORT | EMS_DEMAND_F_HEAVY);
		if (history->exec_ewma_us < EMS_DEMAND_SHORT_US)
			history->regime_flags |= EMS_DEMAND_F_SHORT;
		else if (history->exec_ewma_us > EMS_DEMAND_HEAVY_US)
			history->regime_flags |= EMS_DEMAND_F_HEAVY;
	}

	/*
	 * Preserve recent/repeat across sub-1 ms bursts where PELT did not
	 * sample a new period so short IPC/UI wakes do not erase recurrence.
	 */
	if (sampled) {
		s32 wall = (s32)(now_us - history->wake_stamp_us);
		unsigned int low, high;

		measured = min_t(unsigned int, measured, SCHED_CAPACITY_SCALE);
		low = min(measured, (unsigned int)history->recent);
		high = max(measured, (unsigned int)history->recent);
		history->repeat = (history->regime_flags & EMS_DEMAND_F_HAS_SAMPLE) &&
				  wall > 0 && wall < (s32)EMS_DEMAND_EXPIRE_US &&
				  low && high - low <= low ? low : 0;
		history->recent = (u16)measured;
		history->regime_flags |= EMS_DEMAND_F_HAS_SAMPLE;
	}

	return valid;
}

/* Read-only Shelf #04 handoff API (no production callers wired in Shelf #03). */
static inline enum ems_task_regime
ems_shadow_task_regime(const struct task_struct *p)
{
	u8 flags = READ_ONCE(p->se.ems_demand_history.regime_flags);

	if (!(flags & EMS_DEMAND_F_HAS_EXEC))
		return EMS_REGIME_COLD;
	if (flags & EMS_DEMAND_F_PERIODIC)
		return EMS_REGIME_PERIODIC;
	if (flags & EMS_DEMAND_F_SHORT)
		return EMS_REGIME_SHORT_BURST;
	if (flags & EMS_DEMAND_F_HEAVY)
		return EMS_REGIME_SUSTAINED;
	return EMS_REGIME_MIXED;
}

static inline unsigned int
ems_shadow_task_util(const struct task_struct *p, u64 now_ns)
{
	struct ems_demand_history snapshot = READ_ONCE(p->se.ems_demand_history);

	return ems_demand_predict(&snapshot, (u32)(now_ns >> 10));
}

#else /* !EMS_DEMAND_SHADOW_ENABLED */

static inline enum ems_task_regime
ems_shadow_task_regime(const struct task_struct *p)
{
	return EMS_REGIME_COLD;
}

static inline unsigned int
ems_shadow_task_util(const struct task_struct *p, u64 now_ns)
{
	return 0;
}

#endif /* EMS_DEMAND_SHADOW_ENABLED */

#endif /* _SCHED_EMS_DEMAND_H */
