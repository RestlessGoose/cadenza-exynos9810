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

	u64 interval_ns, next_run, timer_at, eligible_at, recheck_at;
	u64 requested_at, serviced_at, applied_at;
	u64 constraints, handled_constraints;
	unsigned int requested, resolved, applied, handled;
	unsigned int failures;
	bool active, armed, retry_pending;
};

/*
 * The governor owns the policy, state lock and work mutex. The resolver
 * runs under state_lock and must not sleep. The limits callback may use work_lock
 * to serialize synchronous driver operations with deferred work.
 */
void cpufreq_deferred_init(struct cpufreq_deferred *update,
			   struct cpufreq_policy *policy,
			   raw_spinlock_t *state_lock, struct mutex *work_lock,
			   unsigned int (*resolve)(struct cpufreq_deferred *, unsigned int));
/*
 * Start only after draining the prior instance. Request publishes the latest
 * target, with zero withdrawing it. Invalidate after refreshing live limits
 * or any other input to resolve(). These operations require state_lock.
 */
void cpufreq_deferred_start(struct cpufreq_deferred *update, u64 interval_ns);
void cpufreq_deferred_disable(struct cpufreq_deferred *update);
void cpufreq_deferred_request(struct cpufreq_deferred *update, unsigned int target);
void cpufreq_deferred_request_at(struct cpufreq_deferred *update, unsigned int target, u64 at);
/*
 * Request one resolver pass even if the vote equals the applied rate. Zero
 * withdraws the deadline. The resolver still owns transition eligibility.
 */
void cpufreq_deferred_recheck_at(struct cpufreq_deferred *update, u64 at);
void cpufreq_deferred_invalidate(struct cpufreq_deferred *update);
/* After disabling and quiescing external publishers, drain without either lock. */
void cpufreq_deferred_drain(struct cpufreq_deferred *update);

#endif
