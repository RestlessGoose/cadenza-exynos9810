/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_CPUFREQ_DEFERRED_H
#define _SCHED_CPUFREQ_DEFERRED_H

#include <linux/hrtimer.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

struct cpufreq_policy;

struct cpufreq_deferred {
	struct hrtimer timer;
	struct work_struct work;
	struct cpufreq_policy *policy;
	raw_spinlock_t *state_lock;
	struct mutex *work_lock;
	unsigned int (*resolve)(struct cpufreq_deferred *, unsigned int);

	u64 interval_ns, next_run, timer_at;
	u64 requested_at, serviced_at, applied_at;
	u64 constraints, handled_constraints;
	unsigned int requested, resolved, applied, handled;
	unsigned int failures;
	bool active, armed, retry_pending;
};

struct cpufreq_deferred_attempt {
	u64 constraints;
	unsigned int requested, resolved, before;
	bool submit;
};

/*
 * The governor owns the policy, state lock and work mutex. The resolver
 * runs under state_lock and must not sleep. limits may use work_lock
 * to serialize synchronous driver operations with deferred work.
 */
void cpufreq_deferred_init(struct cpufreq_deferred *update,
			   struct cpufreq_policy *policy,
			   raw_spinlock_t *state_lock, struct mutex *work_lock,
			   unsigned int (*resolve)(struct cpufreq_deferred *, unsigned int));
/* Start only after draining the prior instance. Helpers below need state_lock. */
void cpufreq_deferred_start(struct cpufreq_deferred *update, u64 interval_ns);
void cpufreq_deferred_disable(struct cpufreq_deferred *update);
void cpufreq_deferred_request(struct cpufreq_deferred *update, unsigned int target, u64 now);
void cpufreq_deferred_invalidate(struct cpufreq_deferred *update);
/* After disabling and quiescing external publishers, drain without either lock. */
void cpufreq_deferred_drain(struct cpufreq_deferred *update);

/* Shared primitives for dispatch and completion. */
bool cpufreq_deferred_pending(struct cpufreq_deferred *update);
void cpufreq_deferred_arm(struct cpufreq_deferred *update, u64 at);
bool cpufreq_deferred_timer_due(struct cpufreq_deferred *update, u64 now);
void cpufreq_deferred_schedule_next(struct cpufreq_deferred *update, u64 now);
struct cpufreq_deferred_attempt cpufreq_deferred_begin(struct cpufreq_deferred *update,
						     unsigned int target, bool force);
int cpufreq_deferred_apply(struct cpufreq_deferred *update,
			   const struct cpufreq_deferred_attempt *attempt);
bool cpufreq_deferred_complete(struct cpufreq_deferred *update,
			       const struct cpufreq_deferred_attempt *attempt, int ret);

#endif
