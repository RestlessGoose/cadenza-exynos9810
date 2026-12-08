// SPDX-License-Identifier: GPL-2.0
#include <linux/cpufreq.h>

#include "cpufreq_deferred.h"

#define CPUFREQ_DEFERRED_MAX_FAILURE_SHIFT 4

struct cpufreq_deferred_attempt {
	u64 constraints;
	unsigned int requested, resolved, before;
	bool submit;
};

static bool cpufreq_deferred_pending(struct cpufreq_deferred *update)
{
	unsigned int cur = READ_ONCE(update->policy->cur);

	lockdep_assert_held(update->state_lock);
	return update->active && update->requested &&
		(update->constraints != update->handled_constraints ||
		 (update->requested != cur &&
		  (update->retry_pending || update->requested != update->handled ||
		   cur != update->applied)));
}

static u64 cpufreq_deferred_run_at(struct cpufreq_deferred *update)
{
	u64 at = U64_MAX;

	if (cpufreq_deferred_pending(update))
		at = update->eligible_at;
	if (update->recheck_at)
		at = min(at, update->recheck_at);
	return max(at, update->next_run);
}

static void cpufreq_deferred_arm(struct cpufreq_deferred *update)
{
	u64 at = cpufreq_deferred_run_at(update);

	lockdep_assert_held(update->state_lock);
	/* Preserve ownership while queued or running, and never push out a timer. */
	if (!update->active || at == U64_MAX ||
	    (update->armed && (!update->timer_at || at >= update->timer_at)))
		return;

	update->armed = true;
	/* Zero denotes no timer, including when the monotonic clock starts at zero. */
	update->timer_at = max_t(u64, at, 1);
	hrtimer_start(&update->timer, ns_to_ktime(update->timer_at), HRTIMER_MODE_ABS);
}

void cpufreq_deferred_request_at(struct cpufreq_deferred *update, unsigned int target, u64 at)
{
	lockdep_assert_held(update->state_lock);
	if (!update->active)
		return;
	update->eligible_at = at;
	if (target != update->requested) {
		update->requested = target;
		update->requested_at = ktime_get_ns();
	}
	cpufreq_deferred_arm(update);
}

void cpufreq_deferred_request(struct cpufreq_deferred *update, unsigned int target)
{
	cpufreq_deferred_request_at(update, target, 0);
}

void cpufreq_deferred_invalidate(struct cpufreq_deferred *update)
{
	lockdep_assert_held(update->state_lock);
	if (!update->active)
		return;
	update->constraints++;
	cpufreq_deferred_arm(update);
}

void cpufreq_deferred_recheck_at(struct cpufreq_deferred *update, u64 at)
{
	lockdep_assert_held(update->state_lock);
	if (!update->active || update->recheck_at == at)
		return;
	update->recheck_at = at;
	if (at)
		cpufreq_deferred_arm(update);
}

static bool cpufreq_deferred_timer_due(struct cpufreq_deferred *update, u64 now)
{
	lockdep_assert_held(update->state_lock);
	if (!update->active || !update->timer_at || now < update->timer_at)
		return false;

	update->timer_at = 0;
	return true;
}

static struct cpufreq_deferred_attempt
cpufreq_deferred_begin(struct cpufreq_deferred *update, unsigned int target)
{
	struct cpufreq_deferred_attempt attempt = {
		.constraints = update->constraints,
		.requested = update->requested,
		.resolved = target,
		.before = READ_ONCE(update->policy->cur),
	};

	lockdep_assert_held(update->state_lock);
	update->serviced_at = ktime_get_ns();
	if (attempt.before != update->applied)
		update->applied_at = update->serviced_at;
	attempt.submit = update->active && target && target != attempt.before &&
		(update->retry_pending || !update->handled ||
		 update->handled_constraints != attempt.constraints ||
		 update->resolved != target || update->applied != attempt.before);
	return attempt;
}

static void cpufreq_deferred_complete(struct cpufreq_deferred *update,
				      const struct cpufreq_deferred_attempt *attempt, int ret)
{
	unsigned int applied = READ_ONCE(update->policy->cur);
	u64 now = ktime_get_ns();
	bool retry = false;

	lockdep_assert_held(update->state_lock);
	if (ret) {
		/* A changed resolved target or constraint generation earns a retry. */
		retry = !update->failures ||
			update->resolved != attempt->resolved ||
			update->handled_constraints != attempt->constraints;
		if (update->failures < CPUFREQ_DEFERRED_MAX_FAILURE_SHIFT)
			update->failures++;
	} else if (attempt->submit && applied != attempt->before) {
		update->failures = 0;
	}
	if (applied != attempt->before)
		update->applied_at = now;
	update->resolved = attempt->resolved;
	update->applied = applied;
	update->handled = attempt->requested;
	update->handled_constraints = attempt->constraints;
	update->retry_pending = retry;
	update->next_run = now + (update->interval_ns << update->failures);
	update->armed = false;
}

static enum hrtimer_restart cpufreq_deferred_timer(struct hrtimer *timer)
{
	struct cpufreq_deferred *update = container_of(timer, struct cpufreq_deferred, timer);
	unsigned long flags;
	bool queue = false;
	u64 now;

	raw_spin_lock_irqsave(update->state_lock, flags);
	now = ktime_get_ns();
	if (cpufreq_deferred_timer_due(update, now)) {
		if (now < cpufreq_deferred_run_at(update)) {
			update->armed = false;
			cpufreq_deferred_arm(update);
		} else {
			queue = true;
		}
	}
	raw_spin_unlock_irqrestore(update->state_lock, flags);

	/* A worker wakeup can run the governor hook while enqueueing the task. */
	if (queue)
		queue_work(system_unbound_wq, &update->work);
	return HRTIMER_NORESTART;
}

static void cpufreq_deferred_work(struct work_struct *work)
{
	struct cpufreq_deferred *update = container_of(work, struct cpufreq_deferred, work);
	struct cpufreq_deferred_attempt attempt;
	unsigned long flags;
	unsigned int target;
	u64 now;
	int ret;

	mutex_lock(update->work_lock);
	raw_spin_lock_irqsave(update->state_lock, flags);
	now = ktime_get_ns();
	if (!update->active || now < cpufreq_deferred_run_at(update))
		goto postpone;
	if (update->recheck_at && now >= update->recheck_at)
		update->recheck_at = 0;
	target = update->resolve(update, update->requested);
	/* The resolver can postpone a newly selected target. */
	if (ktime_get_ns() < update->eligible_at)
		goto postpone;

	attempt = cpufreq_deferred_begin(update, target);
	raw_spin_unlock_irqrestore(update->state_lock, flags);
	ret = attempt.submit ? __cpufreq_driver_target(update->policy, attempt.resolved,
						       CPUFREQ_RELATION_L) : 0;
	raw_spin_lock_irqsave(update->state_lock, flags);
	cpufreq_deferred_complete(update, &attempt, ret);
	cpufreq_deferred_arm(update);
	goto unlock;
postpone:
	update->armed = false;
	cpufreq_deferred_arm(update);
unlock:
	raw_spin_unlock_irqrestore(update->state_lock, flags);
	mutex_unlock(update->work_lock);
}

void cpufreq_deferred_init(struct cpufreq_deferred *update,
			   struct cpufreq_policy *policy,
			   raw_spinlock_t *state_lock, struct mutex *work_lock,
			   unsigned int (*resolve)(struct cpufreq_deferred *, unsigned int))
{
	update->policy = policy;
	update->state_lock = state_lock;
	update->work_lock = work_lock;
	update->resolve = resolve;
	hrtimer_init(&update->timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	update->timer.function = cpufreq_deferred_timer;
	INIT_WORK(&update->work, cpufreq_deferred_work);
}

void cpufreq_deferred_start(struct cpufreq_deferred *update, u64 interval_ns)
{
	u64 now = ktime_get_ns();

	lockdep_assert_held(update->state_lock);
	update->interval_ns = interval_ns;
	update->next_run = now;
	update->timer_at = 0;
	update->eligible_at = 0;
	update->recheck_at = 0;
	update->requested_at = 0;
	update->serviced_at = 0;
	update->applied_at = now;
	update->constraints = 0;
	update->handled_constraints = 0;
	update->requested = 0;
	update->resolved = 0;
	update->applied = READ_ONCE(update->policy->cur);
	update->handled = 0;
	update->failures = 0;
	update->retry_pending = false;
	update->armed = false;
	update->active = true;
}

void cpufreq_deferred_disable(struct cpufreq_deferred *update)
{
	lockdep_assert_held(update->state_lock);
	update->active = false;
	update->armed = false;
	update->timer_at = 0;
	update->recheck_at = 0;
}

void cpufreq_deferred_drain(struct cpufreq_deferred *update)
{
	/* The timer can still publish work after dropping state_lock. */
	hrtimer_cancel(&update->timer);
	cancel_work_sync(&update->work);
}
