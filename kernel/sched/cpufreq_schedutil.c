/*
 * CPUFreq governor based on scheduler-provided CPU utilization data.
 *
 * Copyright (C) 2016, Intel Corporation
 * Author: Rafael J. Wysocki <rafael.j.wysocki@intel.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cpufreq.h>
#include <linux/debugfs.h>
#include <linux/hrtimer.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/pragmatica.h>
#include <linux/cpu_pm.h>

#include <trace/events/power.h>

#include "sched.h"
#include "tune.h"
#include "util_est.h"
#include "cpufreq_pragmatica.h"
#include "pragmatica_thermal.h"
#include "pragmatica_budget.h"
#include "pragmatica_config.h"
#include "ems/model.h"
#ifdef CONFIG_SCHED_EMS_USS_SSE
#include "ems/native.h"
#include "ems/util.h"
#endif

unsigned long boosted_cpu_util(int cpu);

/* Stub out fast switch routines present on mainline to reduce the backport
 * overhead. */
#define cpufreq_driver_fast_switch(x, y) 0
#define cpufreq_enable_fast_switch(x)
#define cpufreq_disable_fast_switch(x)
#define LATENCY_MULTIPLIER			(1000)

struct sugov_tunables {
	struct gov_attr_set attr_set;
	unsigned int up_rate_limit_us;
	unsigned int down_rate_limit_us;
};

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
/* Bound backoff at sixteen service intervals under sustained rejection. */
#define PRAGMATICA_MAX_FAILURE_SHIFT 4

struct pragmatica_update {
	struct hrtimer timer;
	u64 interval_ns;
	u64 next_run;
	u64 timer_at;
	unsigned int requested;
	unsigned int resolved;
	unsigned int applied;
	unsigned int handled;
	unsigned int failures;
	bool active;
	bool armed;
};
#endif

struct sugov_policy {
	struct cpufreq_policy *policy;

	struct sugov_tunables *tunables;
	struct list_head tunables_hook;

	raw_spinlock_t update_lock;
	u64 last_freq_update_time;
	s64 min_rate_limit_ns;
	s64 up_rate_delay_ns;
	s64 down_rate_delay_ns;
	unsigned int next_freq;
	unsigned int cached_raw_freq;

	/* The next fields are only needed if fast switch cannot be used. */
	struct irq_work irq_work;
	struct work_struct work;
	struct mutex work_lock;
	bool work_in_progress;

	bool need_freq_update;
	bool pragmatica;

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	struct pragmatica_update update;
	struct gov_attr_set *pragmatica_attrs;
	const struct pragmatica_policy_params *pragmatica_params;
	struct pragmatica_freq_table *pragmatica_freqs;
	struct pragmatica_demand demand;
	struct pragmatica_load load;
	struct pragmatica_turbo turbo;
	struct list_head profile_node;
	unsigned int thermal_ceiling, thermal_epoch, thermal_profile, sustainable;
	unsigned int request_profile;
	bool demand_valid, reselect;
#endif
};

struct sugov_cpu {
	struct update_util_data update_util;
	struct sugov_policy *sg_policy;

	unsigned long iowait_boost;
	unsigned long iowait_boost_max;
	u64 last_update;

	/* The fields below are only needed when sharing a policy. */
	unsigned long util;
	unsigned long max;
	unsigned int flags;

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	struct pragmatica_workload workload;
	u64 iowait_until;
#endif

	/* The field below is for single-CPU policies only. */
#ifdef CONFIG_NO_HZ_COMMON
	unsigned long saved_idle_calls;
#endif
};

static DEFINE_PER_CPU(struct sugov_cpu, sugov_cpu);

/******************* exynos specific function *******************/
#define DEFAULT_EXPIRED_TIME	70
struct sugov_exynos {
	/* for slack timer */
	unsigned long min;
	int enabled;
	bool started;
	int expired_time;
	struct timer_list timer;

	/* pm_qos_class */
	int qos_min_class;
	struct sugov_policy __rcu *qos_policy;
};
static DEFINE_PER_CPU(struct sugov_exynos, sugov_exynos);
static void sugov_stop_slack(int cpu);
static void sugov_start_slack(int cpu);
static void sugov_update_min(struct cpufreq_policy *policy);

/************************ Governor internals ***********************/

static bool sugov_should_update_freq(struct sugov_policy *sg_policy, u64 time)
{
	s64 delta_ns;

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica)
		return true;
#endif
	if (smp_load_acquire(&sg_policy->work_in_progress))
		return false;

	if (unlikely(sg_policy->need_freq_update)) {
		sg_policy->need_freq_update = false;
		/*
		 * This happens when limits change, so forget the previous
		 * next_freq value and force an update.
		 */
		sg_policy->next_freq = UINT_MAX;
		return true;
	}

	delta_ns = time - sg_policy->last_freq_update_time;

	/* No need to recalculate next freq for min_rate_limit_us at least */
	return delta_ns >= sg_policy->min_rate_limit_ns;
}

static bool sugov_up_down_rate_limit(struct sugov_policy *sg_policy, u64 time,
				     unsigned int next_freq)
{
	s64 delta_ns;

	delta_ns = time - sg_policy->last_freq_update_time;

	if (next_freq > sg_policy->next_freq &&
	    delta_ns < sg_policy->up_rate_delay_ns)
			return true;

	if (next_freq < sg_policy->next_freq &&
	    delta_ns < sg_policy->down_rate_delay_ns)
			return true;

	return false;
}

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
static LIST_HEAD(pragmatica_policies);

static unsigned int pragmatica_policy_ceiling(struct sugov_policy *sg_policy,
					     unsigned int profile)
{
	unsigned int ceiling = sg_policy->thermal_ceiling;

	if (sg_policy->thermal_epoch != pragmatica_thermal_epoch() ||
	    pragmatica_thermal_paused())
		return 0;
	/* Reuse the last sustainable bound until Powersave has a budget. */
	if (sg_policy->thermal_profile != profile &&
	    pragmatica_profile(profile) == PRAGMATICA_POWERSAVE &&
	    sg_policy->sustainable)
		ceiling = min(ceiling ?: UINT_MAX, sg_policy->sustainable);
	return ceiling;
}

static unsigned int pragmatica_demand_freq(const struct pragmatica_policy_params *params,
					  unsigned int freq, unsigned long util,
					  unsigned long max, bool burst)
{
	unsigned int headroom = READ_ONCE(params->demand_pct);
	unsigned int high = READ_ONCE(params->high_demand_pct);

	if (!max)
		return 0;
	util = min(util, max);
	if (burst)
		headroom += headroom * READ_ONCE(params->race_pct) / 100;
	/* Ramp additional headroom above one-quarter demand. */
	if (high && 4 * util > max)
		headroom += div_u64((u64)high * (4 * util - max), 3 * max);
	return min_t(u64, UINT_MAX, div64_ul((u64)freq * util * (100 + headroom),
					    max * 100));
}

static unsigned int pragmatica_ceiling(struct sugov_policy *sg_policy,
				       unsigned int profile)
{
	const struct pragmatica_policy_params *params;
	unsigned int ceiling, turbo;

	params = &sg_policy->pragmatica_params[pragmatica_profile(profile)];
	ceiling = pragmatica_policy_ceiling(sg_policy, profile);
	turbo = pragmatica_turbo_limit(&sg_policy->turbo, sg_policy->policy,
				     &params->turbo, profile,
				     &sg_policy->demand);
	return turbo && (!ceiling || turbo < ceiling) ? turbo : ceiling;
}

/* Called with update_lock held by a scheduler hook or the worker. */
static unsigned int pragmatica_target(struct sugov_policy *sg_policy, unsigned int profile)
{
	const struct pragmatica_policy_params *params;
	struct cpufreq_policy *policy = sg_policy->policy;
	struct pragmatica_demand *demand = &sg_policy->demand;
	unsigned int next, ceiling, weight, ref;

	params = &sg_policy->pragmatica_params[pragmatica_profile(profile)];
	ceiling = pragmatica_ceiling(sg_policy, profile);
	weight = READ_ONCE(params->energy_weight);
	ref = arch_scale_freq_invariant() ? policy->max : policy->cur;
	next = demand->deadline ? policy->cpuinfo.max_freq :
		pragmatica_demand_freq(params, ref, demand->peak_util,
				       demand->peak_capacity ?: 1, demand->burst);
	next = pragmatica_resolve_freq(policy, sg_policy->pragmatica_freqs, next, ceiling);

	/* Keep the demand OPP when it fits the modeled work. */
	if (next && weight && !demand->deadline &&
	    (ceiling || !pragmatica_thermal_enabled())) {
		unsigned int energy_freq, fit;

		energy_freq = pragmatica_energy_freq(policy, sg_policy->pragmatica_freqs,
						    &sg_policy->load, ceiling, next, &fit);
		if (energy_freq > next)
			next = pragmatica_weight_freq(policy, sg_policy->pragmatica_freqs,
						      max(next, fit), energy_freq, weight);
	}
	return next;
}

/* All deferred state except the timer itself is protected by update_lock. */
static bool pragmatica_pending(struct sugov_policy *sg_policy)
{
	struct pragmatica_update *update = &sg_policy->update;
	unsigned int cur = READ_ONCE(sg_policy->policy->cur);

	lockdep_assert_held(&sg_policy->update_lock);
	if (!update->active || pragmatica_thermal_paused())
		return false;
	if (sg_policy->turbo.expired)
		return true;
	if (!sg_policy->demand_valid)
		return false;

	return sg_policy->reselect ||
	       (update->requested && update->requested != cur &&
		(update->requested != update->handled ||
		 cur != update->applied));
}

static void pragmatica_arm(struct sugov_policy *sg_policy)
{
	struct pragmatica_update *update = &sg_policy->update;
	u64 at = sg_policy->turbo.deadline;

	lockdep_assert_held(&sg_policy->update_lock);
	if (!update->active || pragmatica_thermal_paused() ||
	    (update->armed && !update->timer_at))
		return;

	/* Only a fresh exhaustion can bring work ahead of the service cadence. */
	if (sg_policy->turbo.expired)
		at = ktime_get_ns();
	else if (pragmatica_pending(sg_policy))
		at = at ? min(at, update->next_run) : update->next_run;
	else if (!at)
		return;

	/*
	 * One owner from timer arm through worker completion. The timer can
	 * service a request or an earlier credit deadline. New demand never
	 * delays an already armed timer.
	 */
	if (update->armed && at >= update->timer_at)
		return;

	update->armed = true;
	update->timer_at = at;
	hrtimer_start(&update->timer, ns_to_ktime(at), HRTIMER_MODE_ABS);
}

static void pragmatica_set_deadline(struct pragmatica_update *update)
{
	update->next_run = ktime_get_ns() +
			   (update->interval_ns << update->failures);
}

static enum hrtimer_restart pragmatica_timer(struct hrtimer *timer)
{
	struct pragmatica_update *update;
	struct sugov_policy *sg_policy;
	unsigned long flags;
	bool pending = false;
	u64 now;

	update = container_of(timer, struct pragmatica_update, timer);
	sg_policy = container_of(update, struct sugov_policy, update);
	raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
	now = ktime_get_ns();
	/* A concurrent rearm can leave a callback from the old expiry. */
	if (!update->timer_at || now < update->timer_at)
		goto out;

	update->timer_at = 0;
	if (sg_policy->turbo.deadline && now >= sg_policy->turbo.deadline)
		pragmatica_turbo_account(&sg_policy->turbo, now);
	pending = (sg_policy->turbo.expired || now >= update->next_run) &&
		  pragmatica_pending(sg_policy);
	if (!pending) {
		/* Bound timer churn when demand returns to the current OPP. */
		if (now >= update->next_run)
			pragmatica_set_deadline(update);
		update->armed = false;
		pragmatica_arm(sg_policy);
	}
out:
	raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);

	if (pending)
		queue_work(system_unbound_wq, &sg_policy->work);
	return HRTIMER_NORESTART;
}

static void pragmatica_reselect(struct sugov_policy *sg_policy)
{
	unsigned long flags;
	unsigned int profile;

	raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
	if (!sg_policy->update.active)
		goto out;
	profile = READ_ONCE(pragmatica_profile_seq);
	if (sg_policy->turbo.stamp && sg_policy->turbo.profile != profile)
		pragmatica_ceiling(sg_policy, profile);
	sg_policy->reselect = true;
	pragmatica_arm(sg_policy);
out:
	raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);
}

void pragmatica_turbo_transition(struct cpufreq_policy *policy,
				 unsigned int khz)
{
	struct sugov_policy *sg_policy;
	unsigned long flags;
	unsigned int cpu = READ_ONCE(policy->cpu);

	rcu_read_lock_sched();
	sg_policy = rcu_dereference_sched(
				per_cpu(sugov_exynos, cpu).qos_policy);
	if (sg_policy && sg_policy->policy == policy && sg_policy->pragmatica &&
	    READ_ONCE(sg_policy->turbo.stamp)) {
		raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
		if (sg_policy->turbo.stamp) {
			pragmatica_turbo_applied(&sg_policy->turbo, khz,
						ktime_get_ns());
			pragmatica_arm(sg_policy);
		}
		raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);
	}
	rcu_read_unlock_sched();
}

void pragmatica_profiles_changed(void)
{
	struct sugov_policy *sg_policy;

	list_for_each_entry(sg_policy, &pragmatica_policies, profile_node)
		pragmatica_reselect(sg_policy);
}

void pragmatica_resume_updates(void)
{
	struct sugov_policy *sg_policy;
	unsigned long flags;

	down_read(&pragmatica_profile_sem);
	list_for_each_entry(sg_policy, &pragmatica_policies, profile_node) {
		raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
		pragmatica_arm(sg_policy);
		raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);
	}
	up_read(&pragmatica_profile_sem);
}

static int pragmatica_turbo_show(struct seq_file *m, void *unused)
{
	struct sugov_policy *sg_policy;

	down_read(&pragmatica_profile_sem);
	list_for_each_entry(sg_policy, &pragmatica_policies, profile_node) {
		struct pragmatica_turbo turbo;
		unsigned long flags;
		unsigned int cpu;
		u64 now;

		raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
		turbo = sg_policy->turbo;
		cpu = READ_ONCE(sg_policy->policy->cpu);
		now = ktime_get_ns();
		raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);

		if (!turbo.stamp)
			continue;
		/* Project the current credit without changing governor state. */
		pragmatica_turbo_account(&turbo, now);
		seq_printf(m, "policy_cpu=%u profile=%s applied_khz=%u now_ns=%llu\n",
			   cpu, pragmatica_profile(turbo.profile) == PRAGMATICA_OPTIMAL ?
			   "optimal" : "powersave", turbo.applied, now);
		seq_printf(m, "credit_uj=%llu capacity_uj=%llu spend_uw=%u recharge_uw=%u\n",
			   div_u64(turbo.credit, NSEC_PER_SEC),
			   div_u64(turbo.capacity, NSEC_PER_SEC),
			   turbo.spend_uw, turbo.recharge_uw);
		seq_printf(m, "deadline_ns=%llu rearm_ns=%llu locked=%u expired=%u\n",
			   turbo.deadline, turbo.rearm_at, turbo.locked,
			   turbo.expired);
	}
	up_read(&pragmatica_profile_sem);
	return 0;
}

static int pragmatica_turbo_open(struct inode *inode, struct file *file)
{
	return single_open(file, pragmatica_turbo_show, NULL);
}

static const struct file_operations pragmatica_turbo_fops = {
	.open = pragmatica_turbo_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};
#endif

static void sugov_update_commit(struct sugov_policy *sg_policy, u64 time,
				unsigned int next_freq)
{
	struct cpufreq_policy *policy = sg_policy->policy;

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica) {
		unsigned int profile = READ_ONCE(pragmatica_profile_seq);

		if (!sg_policy->update.active)
			return;
		sg_policy->demand_valid = true;
		sg_policy->request_profile = profile;
		sg_policy->update.requested =
			pragmatica_target(sg_policy, profile);
		pragmatica_arm(sg_policy);
		return;
	}
#endif
	if (sugov_up_down_rate_limit(sg_policy, time, next_freq))
		return;
	if (sg_policy->next_freq == next_freq)
		return;

	WRITE_ONCE(sg_policy->next_freq, next_freq);
	sg_policy->last_freq_update_time = time;

	if (policy->fast_switch_enabled) {
		next_freq = cpufreq_driver_fast_switch(policy, next_freq);
		if (next_freq == CPUFREQ_ENTRY_INVALID)
			return;

		policy->cur = next_freq;
		trace_cpu_frequency(next_freq, smp_processor_id());
	} else {
		WRITE_ONCE(sg_policy->work_in_progress, true);
		/*
		 * Queue on the CPU running the update hook. Remote selection
		 * can race CPU teardown and strand the work on an offline CPU.
		 */
		irq_work_queue(&sg_policy->irq_work);
	}
}

#ifdef CONFIG_FREQVAR_TUNE
unsigned int freqvar_tipping_point(int cpu, unsigned int freq);
#else
static inline unsigned int freqvar_tipping_point(int cpu, unsigned int freq)
{
	return  freq + (freq >> 2);
}
#endif

/**
 * get_next_freq - Compute a new frequency for a given cpufreq policy.
 * @sg_policy: schedutil policy object to compute the new frequency for.
 * @util: Current CPU utilization.
 * @max: CPU capacity.
 *
 * If the utilization is frequency-invariant, choose the new frequency to be
 * proportional to it, that is
 *
 * next_freq = C * max_freq * util / max
 *
 * Otherwise, approximate the would-be frequency-invariant utilization by
 * util_raw * (curr_freq / max_freq) which leads to
 *
 * next_freq = C * curr_freq * util_raw / max
 *
 * Take C = 1.25 for the frequency tipping point at (util / max) = 0.8.
 *
 * The lowest driver-supported frequency which is equal or greater than the raw
 * next_freq (as calculated above) is returned, subject to policy min/max and
 * cpufreq driver limitations.
 */
static unsigned int get_next_freq(struct sugov_policy *sg_policy,
				  unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned int freq = arch_scale_freq_invariant() ?
				policy->max : policy->cur;

	freq = freqvar_tipping_point(policy->cpu, freq) * util / max;
	if (freq == sg_policy->cached_raw_freq && sg_policy->next_freq != UINT_MAX)
		return sg_policy->next_freq;
	sg_policy->cached_raw_freq = freq;
	return cpufreq_driver_resolve_freq(policy, freq);
}

static inline bool use_pelt(void)
{
#ifdef CONFIG_SCHED_WALT
	return (!sysctl_sched_use_walt_cpu_util || walt_disabled);
#else
	return true;
#endif
}

extern unsigned int sched_rt_remove_ratio_for_freq;

#ifndef CONFIG_SCHED_HMP
static unsigned long sugov_fair_demand(struct rq *rq)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_native_enabled()) {
		int cpu = cpu_of(rq);
		const struct ems_group *group = ems_group_for_cpu(ems_model_get(), cpu);

		if (ems_group_calibrated(group)) {
			struct ems_class_util classes = ems_cfs_class_demand(group, cpu, NULL);
			unsigned int cap = ems_max_capacity(group);
			unsigned int util = min(ems_uss_util(classes, group->class_max), cap);

			return div_u64((u64)util * ems_legacy_capacity(group), cap);
		}
	}
#endif
	return max(READ_ONCE(rq->cfs.avg.util_avg), cfs_util_est(rq, NULL));
}
#endif

static void sugov_apply_part(struct rq *rq, unsigned long *util, unsigned long *max)
{
#ifdef CONFIG_SCHED_EMS_PART
	unsigned long base = *util, cap = *max;

	ems_part_apply(rq, util, max);

	/* The enqueue hook can see an estimate before PART sees the CPU run. */
	if (!*util && base && sched_feat(UTIL_EST) &&
	    (READ_ONCE(rq->cfs.util_est)
#ifdef CONFIG_SCHED_EMS_USS_SSE
	     || READ_ONCE(rq->cfs.class_util_est)
#endif
	    )) {
		*util = base;
		*max = cap;
	}
#endif
}

static void sugov_get_util(unsigned long *util, unsigned long *max, u64 time)
{
	int cpu = smp_processor_id();
	struct rq *rq = cpu_rq(cpu);
	unsigned long rt_avg = READ_ONCE(rq->rt.avg.util_avg);
	unsigned int rt_ratio = READ_ONCE(sched_rt_remove_ratio_for_freq);
	bool pelt = use_pelt();

#ifndef CONFIG_SCHED_HMP
	if (likely(pelt))
		*util = boost_cpu_util(cpu, min_t(u64, (u64)sugov_fair_demand(rq) + rt_avg,
						capacity_orig_of(cpu)));
	else
#endif
		*util = boosted_cpu_util(cpu);
	if (rt_ratio)
		*util -= min_t(u64, *util, div_u64((u64)rt_avg * rt_ratio, 100));

	*max = arch_scale_cpu_capacity(NULL, cpu);
	if (likely(pelt))
		*util = min(*util, *max);
	sugov_apply_part(rq, util, max);
}

static void sugov_set_iowait_boost(struct sugov_cpu *sg_cpu, u64 time,
				   unsigned int flags)
{
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_cpu->sg_policy->pragmatica) {
		/* Enqueue can publish demand just after the I/O-wait hint. */
		if (flags & SCHED_CPUFREQ_IOWAIT)
			sg_cpu->iowait_until = time + TICK_NSEC;
		return;
	}
#endif
	if (flags & SCHED_CPUFREQ_IOWAIT) {
		sg_cpu->iowait_boost = sg_cpu->iowait_boost_max;
	} else if (sg_cpu->iowait_boost) {
		s64 delta_ns = time - sg_cpu->last_update;

		/* Clear iowait_boost if the CPU apprears to have been idle. */
		if (delta_ns > TICK_NSEC)
			sg_cpu->iowait_boost = 0;
	}

	/* HACK: block iowait boost to avoid unnecessary setting max frequency */
	sg_cpu->iowait_boost = 0;
}

static void sugov_iowait_boost(struct sugov_cpu *sg_cpu, unsigned long *util,
			       unsigned long *max)
{
	unsigned long boost_util = sg_cpu->iowait_boost;
	unsigned long boost_max = sg_cpu->iowait_boost_max;

	if (!boost_util)
		return;

	if (*util * boost_max < *max * boost_util) {
		*util = boost_util;
		*max = boost_max;
	}
	sg_cpu->iowait_boost >>= 1;
}

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
static bool pragmatica_burst(const struct sugov_cpu *sg_cpu,
			    const struct pragmatica_workload *workload, u64 time)
{
	return workload->burst || (s64)(sg_cpu->iowait_until - time) > 0;
}
#endif

#ifdef CONFIG_NO_HZ_COMMON
static bool sugov_cpu_is_busy(struct sugov_cpu *sg_cpu)
{
	unsigned long idle_calls = tick_nohz_get_idle_calls();
	bool ret = idle_calls == sg_cpu->saved_idle_calls;

	sg_cpu->saved_idle_calls = idle_calls;
	return ret;
}
#else
static inline bool sugov_cpu_is_busy(struct sugov_cpu *sg_cpu) { return false; }
#endif /* CONFIG_NO_HZ_COMMON */

static void sugov_update_single(struct update_util_data *hook, u64 time,
				unsigned int flags)
{
	struct sugov_cpu *sg_cpu = container_of(hook, struct sugov_cpu, update_util);
	struct sugov_policy *sg_policy = sg_cpu->sg_policy;
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned long util, max;
	unsigned int next_f;
	bool busy;

	sugov_set_iowait_boost(sg_cpu, time, flags);
	sg_cpu->last_update = time;

	if (!sugov_should_update_freq(sg_policy, time))
		return;

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica) {
		struct pragmatica_workload workload;
		bool deadline = flags & SCHED_CPUFREQ_DL;

		raw_spin_lock(&sg_policy->update_lock);
		sg_policy->demand = (struct pragmatica_demand) {};
		pragmatica_begin_load(sg_policy->pragmatica_freqs, &sg_policy->load);
		if (deadline) {
			pragmatica_add_demand(&sg_policy->demand, 0, 1, true);
		} else {
			pragmatica_read_demand(cpu_rq(smp_processor_id()), &util, &max, &workload);
			pragmatica_add_demand(&sg_policy->demand, util, max, false);
			sg_policy->demand.burst = util &&
				pragmatica_burst(sg_cpu, &workload, time);
			pragmatica_add_work(&sg_policy->load, &workload);
		}
		sugov_update_commit(sg_policy, time, 0);
		raw_spin_unlock(&sg_policy->update_lock);
		return;
	}
#endif

	busy = sugov_cpu_is_busy(sg_cpu);

	if (flags & SCHED_CPUFREQ_DL) {
		next_f = policy->cpuinfo.max_freq;
	} else {
		sugov_get_util(&util, &max, time);
		sugov_iowait_boost(sg_cpu, &util, &max);
		next_f = get_next_freq(sg_policy, util, max);
		/*
		 * Do not reduce the frequency if the CPU has not been idle
		 * recently, as the reduction is likely to be premature then.
		 */
		if (busy && next_f < sg_policy->next_freq)
			next_f = sg_policy->next_freq;
	}
	sugov_update_commit(sg_policy, time, next_f);
}

static unsigned int sugov_next_freq_shared(struct sugov_policy *sg_policy, u64 time)
{
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned long util = 0, max = 1;
	unsigned int j;
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	struct pragmatica_demand demand = {};

	if (sg_policy->pragmatica)
		pragmatica_begin_load(sg_policy->pragmatica_freqs, &sg_policy->load);
#endif

	for_each_cpu_and(j, policy->related_cpus, cpu_online_mask) {
		struct sugov_cpu *j_sg_cpu = &per_cpu(sugov_cpu, j);
		unsigned long j_util, j_max;
		s64 delta_ns;

		/* Only discard an old sample if its CPU is now idle. */
		delta_ns = time - j_sg_cpu->last_update;
		if (delta_ns > TICK_NSEC && idle_cpu(j)) {
			j_sg_cpu->iowait_boost = 0;
			continue;
		}
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
		if (sg_policy->pragmatica) {
			j_util = j_sg_cpu->util;
			j_max = j_sg_cpu->max;
			pragmatica_add_demand(&demand, j_util, j_max,
					      j_sg_cpu->flags & SCHED_CPUFREQ_DL);
			if (j_max) {
				bool burst = j_util && delta_ns <= TICK_NSEC &&
					     pragmatica_burst(j_sg_cpu, &j_sg_cpu->workload,
							      time);

				demand.burst |= burst;
				pragmatica_add_work(&sg_policy->load, &j_sg_cpu->workload);
			} else if (!idle_cpu(j))
				sg_policy->load.energy = NULL;
			continue;
		}
#endif
		if (j_sg_cpu->flags & SCHED_CPUFREQ_DL)
			return policy->cpuinfo.max_freq;

		j_util = j_sg_cpu->util;
		j_max = j_sg_cpu->max;
		if (j_util * max > j_max * util) {
			util = j_util;
			max = j_max;
		}

		sugov_iowait_boost(j_sg_cpu, &util, &max);
	}

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica) {
		sg_policy->demand = demand;
		return 0;
	}
#endif
	return get_next_freq(sg_policy, util, max);
}

static void sugov_update_shared(struct update_util_data *hook, u64 time,
				unsigned int flags)
{
	struct sugov_cpu *sg_cpu = container_of(hook, struct sugov_cpu, update_util);
	struct sugov_policy *sg_policy = sg_cpu->sg_policy;
	unsigned long util, max;
	unsigned int next_f;

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	struct pragmatica_workload workload;

	if (sg_policy->pragmatica)
		pragmatica_read_demand(cpu_rq(smp_processor_id()), &util, &max, &workload);
	else
#endif
		sugov_get_util(&util, &max, time);

	raw_spin_lock(&sg_policy->update_lock);

	sg_cpu->util = util;
	sg_cpu->max = max;
	sg_cpu->flags = flags;
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica)
		sg_cpu->workload = workload;
#endif

	sugov_set_iowait_boost(sg_cpu, time, flags);
	sg_cpu->last_update = time;

	if (sugov_should_update_freq(sg_policy, time)) {
		if (!sg_policy->pragmatica && (flags & SCHED_CPUFREQ_DL))
			next_f = sg_policy->policy->cpuinfo.max_freq;
		else
			next_f = sugov_next_freq_shared(sg_policy, time);

		sugov_update_commit(sg_policy, time, next_f);
	}

	raw_spin_unlock(&sg_policy->update_lock);
}

void sugov_refresh_demand(struct rq *rq, bool estimate_changed)
{
	struct update_util_data *data;
	struct sugov_cpu *sg_cpu;

	if (cpu_of(rq) != smp_processor_id())
		return;

	data = rcu_dereference_sched(*this_cpu_ptr(&cpufreq_update_util_data));
	if (!data || (data->func != sugov_update_single && data->func != sugov_update_shared))
		return;

	sg_cpu = container_of(data, struct sugov_cpu, update_util);
	if (sg_cpu->sg_policy->pragmatica || (estimate_changed && use_pelt()))
		data->func(data, rq_clock(rq), rq->dl.dl_nr_running ? SCHED_CPUFREQ_DL : 0);
}

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
static void pragmatica_work(struct sugov_policy *sg_policy)
{
	struct pragmatica_update *update = &sg_policy->update;
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned int profile, requested, target = 0, before, applied;
	unsigned int ceiling = 0;
	unsigned long flags;
	bool force = false, attempt = false, retry = false;
	bool expired = false, turbo_locked, turbo_active;
	u64 credit, deadline;
	int ret = 0;

	down_read(&pragmatica_profile_sem);
	mutex_lock(&sg_policy->work_lock);
	profile = pragmatica_profile_seq;
	raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
	requested = update->requested;
	before = applied = READ_ONCE(policy->cur);
	if (sg_policy->turbo.stamp)
		pragmatica_turbo_account(&sg_policy->turbo, ktime_get_ns());
	if (!pragmatica_pending(sg_policy)) {
		/* Demand may have returned to the applied OPP. */
		pragmatica_set_deadline(update);
		update->armed = false;
		pragmatica_arm(sg_policy);
		goto unlock;
	}

	force = sg_policy->reselect || sg_policy->request_profile != profile;
	expired = sg_policy->turbo.expired;
	if (force || expired) {
		if (policy_is_shared(policy))
			sugov_next_freq_shared(sg_policy,
					       sched_clock_cpu(policy->cpu));
		else if (idle_cpu(policy->cpu)) {
			sg_policy->demand = (struct pragmatica_demand) {};
			pragmatica_begin_load(sg_policy->pragmatica_freqs,
					      &sg_policy->load);
		}
		update->requested = pragmatica_target(sg_policy, profile);
		if (force)
			update->failures = 0;
		sg_policy->turbo.expired = false;
		sg_policy->request_profile = profile;
		sg_policy->reselect = false;
	}
	requested = update->requested;
	if (requested) {
		ceiling = pragmatica_ceiling(sg_policy, profile);
		target = pragmatica_resolve_freq(policy,
					       sg_policy->pragmatica_freqs,
					       requested, ceiling);
	}
	before = READ_ONCE(policy->cur);
	/*
	 * A different scheduler request can still resolve to the same
	 * driver target. Reuse its outcome while the applied OPP and
	 * constraints still match. A retry has no handled outcome.
	 */
	attempt = target && target != before &&
		  (force || expired || !update->handled ||
		   update->resolved != target || update->applied != before);
	raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);

	if (attempt)
		ret = __cpufreq_driver_target(policy, target, CPUFREQ_RELATION_L);
	pragmatica_prepare_energy(policy, sg_policy->pragmatica_freqs);

	raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
	applied = READ_ONCE(policy->cur);
	update->resolved = target;
	update->applied = applied;
	update->handled = requested;
	if (ret) {
		/*
		 * One automatic retry per failure streak. A new target can
		 * still get an attempt, with backoff, after the retry fails.
		 */
		retry = !update->failures;
		if (retry)
			update->handled = 0;
		if (update->failures < PRAGMATICA_MAX_FAILURE_SHIFT)
			update->failures++;
	} else if (attempt && applied != before) {
		update->failures = 0;
	}
	pragmatica_set_deadline(update);
	update->armed = false;
	/* Keep any newer target or forced reselection published during I/O. */
	pragmatica_arm(sg_policy);
unlock:
	turbo_active = sg_policy->turbo.stamp != 0;
	credit = sg_policy->turbo.credit;
	deadline = sg_policy->turbo.deadline;
	turbo_locked = sg_policy->turbo.locked;
	raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);
	mutex_unlock(&sg_policy->work_lock);
	up_read(&pragmatica_profile_sem);
	if (turbo_active && trace_pragmatica_turbo_budget_enabled())
		trace_pragmatica_turbo_budget(policy->cpu,
					      div_u64(credit, NSEC_PER_SEC),
					      deadline, ceiling, turbo_locked,
					      expired);
	trace_pragmatica_deferred_update(policy->cpu, requested, target,
					before, applied, attempt, force, ret,
					retry);
}

#endif

static void sugov_work(struct work_struct *work)
{
	struct sugov_policy *sg_policy = container_of(work, struct sugov_policy, work);
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned int target;
	int ret;

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica) {
		pragmatica_work(sg_policy);
		return;
	}
#endif
	target = READ_ONCE(sg_policy->next_freq);
	mutex_lock(&sg_policy->work_lock);
	ret = target ? __cpufreq_driver_target(policy, target, CPUFREQ_RELATION_L) : -ERANGE;
	if (ret) {
		/*
		 * Retry under the normal rate limits. Compare direction with
		 * the current frequency and resolve the next request again.
		 */
		WRITE_ONCE(sg_policy->next_freq, READ_ONCE(policy->cur));
		sg_policy->cached_raw_freq = UINT_MAX;
	}
	mutex_unlock(&sg_policy->work_lock);

	smp_store_release(&sg_policy->work_in_progress, false);
}

static void sugov_irq_work(struct irq_work *irq_work)
{
	struct sugov_policy *sg_policy;

	sg_policy = container_of(irq_work, struct sugov_policy, irq_work);
	schedule_work(&sg_policy->work);
}

static struct cpufreq_governor schedutil_gov;
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
static struct cpufreq_governor pragmatica_gov;
#endif

#ifdef CONFIG_FREQVAR_TUNE
void freqvar_tune_attach(struct cpufreq_policy *policy);
void freqvar_tune_start(struct cpufreq_policy *policy);
#endif

/************************ Governor externals ***********************/
static void update_min_rate_limit_us(struct sugov_policy *sg_policy);
void sugov_update_rate_limit_us(struct cpufreq_policy *policy,
			int up_rate_limit_ms, int down_rate_limit_ms)
{
	struct sugov_policy *sg_policy;
	struct sugov_tunables *tunables;
	unsigned int cpu = READ_ONCE(policy->cpu);
	s64 up = (s64)up_rate_limit_ms * NSEC_PER_MSEC;
	s64 down = (s64)down_rate_limit_ms * NSEC_PER_MSEC;

	rcu_read_lock_sched();
	sg_policy = rcu_dereference_sched(per_cpu(sugov_exynos, cpu).qos_policy);
	if (sg_policy && sg_policy->policy == policy && sg_policy->tunables) {
		tunables = sg_policy->tunables;
		WRITE_ONCE(tunables->up_rate_limit_us, up_rate_limit_ms * USEC_PER_MSEC);
		WRITE_ONCE(tunables->down_rate_limit_us, down_rate_limit_ms * USEC_PER_MSEC);
		WRITE_ONCE(sg_policy->up_rate_delay_ns, up);
		WRITE_ONCE(sg_policy->down_rate_delay_ns, down);
		WRITE_ONCE(sg_policy->min_rate_limit_ns, min(up, down));
	}
	rcu_read_unlock_sched();
}

int sugov_sysfs_add_attr(struct cpufreq_policy *policy, const struct attribute *attr)
{
	struct sugov_policy *sg_policy;
	struct sugov_tunables *tunables;

	if (policy->governor != &schedutil_gov)
		return -ENODEV;
	sg_policy = policy->governor_data;
	if (!sg_policy)
		return -ENODEV;

	tunables = sg_policy->tunables;
	if (!tunables)
		return -ENODEV;

	return sysfs_create_file(&tunables->attr_set.kobj, attr);
}

struct cpufreq_policy *sugov_get_attr_policy(struct gov_attr_set *attr_set)
{
	struct sugov_policy *sg_policy = list_first_entry(&attr_set->policy_list,
						typeof(*sg_policy), tunables_hook);
	return sg_policy->policy;
}

/************************** sysfs interface ************************/

static struct sugov_tunables *global_tunables;
static DEFINE_MUTEX(global_tunables_lock);

static inline struct sugov_tunables *to_sugov_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct sugov_tunables, attr_set);
}

static DEFINE_MUTEX(min_rate_lock);

static void update_min_rate_limit_us(struct sugov_policy *sg_policy)
{
	mutex_lock(&min_rate_lock);
	sg_policy->min_rate_limit_ns = min(sg_policy->up_rate_delay_ns,
					   sg_policy->down_rate_delay_ns);
	mutex_unlock(&min_rate_lock);
}

static ssize_t up_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);

	return sprintf(buf, "%u\n", tunables->up_rate_limit_us);
}

static ssize_t down_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);

	return sprintf(buf, "%u\n", tunables->down_rate_limit_us);
}

static ssize_t up_rate_limit_us_store(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);
	struct sugov_policy *sg_policy;
	unsigned int rate_limit_us;

	if (kstrtouint(buf, 10, &rate_limit_us))
		return -EINVAL;

	tunables->up_rate_limit_us = rate_limit_us;

	list_for_each_entry(sg_policy, &attr_set->policy_list, tunables_hook) {
		sg_policy->up_rate_delay_ns = rate_limit_us * NSEC_PER_USEC;
		update_min_rate_limit_us(sg_policy);
	}

	return count;
}

static ssize_t down_rate_limit_us_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);
	struct sugov_policy *sg_policy;
	unsigned int rate_limit_us;

	if (kstrtouint(buf, 10, &rate_limit_us))
		return -EINVAL;

	tunables->down_rate_limit_us = rate_limit_us;

	list_for_each_entry(sg_policy, &attr_set->policy_list, tunables_hook) {
		sg_policy->down_rate_delay_ns = rate_limit_us * NSEC_PER_USEC;
		update_min_rate_limit_us(sg_policy);
	}

	return count;
}

static struct governor_attr up_rate_limit_us = __ATTR_RW(up_rate_limit_us);
static struct governor_attr down_rate_limit_us = __ATTR_RW(down_rate_limit_us);

static struct attribute *sugov_attributes[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	NULL
};

static void sugov_tunables_free(struct kobject *kobj)
{
	struct gov_attr_set *attr_set = container_of(kobj, struct gov_attr_set, kobj);

	kfree(to_sugov_tunables(attr_set));
}

static struct kobj_type sugov_tunables_ktype = {
	.default_attrs = sugov_attributes,
	.sysfs_ops = &governor_sysfs_ops,
	.release = &sugov_tunables_free,
};

/********************** cpufreq governor interface *********************/

static struct sugov_policy *sugov_policy_alloc(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy;

	sg_policy = kzalloc(sizeof(*sg_policy), GFP_KERNEL);
	if (!sg_policy)
		return NULL;

	sg_policy->policy = policy;
	init_irq_work(&sg_policy->irq_work, sugov_irq_work);
	INIT_WORK(&sg_policy->work, sugov_work);
	mutex_init(&sg_policy->work_lock);
	raw_spin_lock_init(&sg_policy->update_lock);
	return sg_policy;
}

static void sugov_policy_free(struct sugov_policy *sg_policy)
{
	mutex_destroy(&sg_policy->work_lock);
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	pragmatica_free_freqs(sg_policy->pragmatica_freqs);
#endif
	kfree(sg_policy);
}

static struct sugov_tunables *sugov_tunables_alloc(struct sugov_policy *sg_policy)
{
	struct sugov_tunables *tunables;

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (tunables) {
		gov_attr_set_init(&tunables->attr_set, &sg_policy->tunables_hook);
		if (!have_governor_per_policy())
			global_tunables = tunables;
	}
	return tunables;
}

static void sugov_clear_global_tunables(void)
{
	if (!have_governor_per_policy())
		global_tunables = NULL;
}

static int sugov_init(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy;
	struct sugov_tunables *tunables;
	unsigned int lat;
	int ret = 0;

	/* State should be equivalent to EXIT */
	if (policy->governor_data)
		return -EBUSY;

	cpufreq_enable_fast_switch(policy);

	sg_policy = sugov_policy_alloc(policy);
	if (!sg_policy) {
		ret = -ENOMEM;
		goto disable_fast_switch;
	}

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (policy->governor == &pragmatica_gov) {
		sg_policy->pragmatica_attrs = pragmatica_attrs_get(policy, &sg_policy->tunables_hook,
								  &sg_policy->pragmatica_params);
		if (IS_ERR(sg_policy->pragmatica_attrs)) {
			ret = PTR_ERR(sg_policy->pragmatica_attrs);
			sugov_policy_free(sg_policy);
			goto disable_fast_switch;
		}
		sg_policy->pragmatica = true;
		hrtimer_init(&sg_policy->update.timer, CLOCK_MONOTONIC,
			     HRTIMER_MODE_ABS);
		sg_policy->update.timer.function = pragmatica_timer;
		policy->governor_data = sg_policy;
		return 0;
	}
#endif
	mutex_lock(&global_tunables_lock);

	if (global_tunables) {
		if (WARN_ON(have_governor_per_policy())) {
			ret = -EINVAL;
			goto free_sg_policy;
		}
		policy->governor_data = sg_policy;
		sg_policy->tunables = global_tunables;

		gov_attr_set_get(&global_tunables->attr_set, &sg_policy->tunables_hook);
		goto out;
	}

	tunables = sugov_tunables_alloc(sg_policy);
	if (!tunables) {
		ret = -ENOMEM;
		goto free_sg_policy;
	}

	tunables->up_rate_limit_us = UP_LATENCY_MULTIPLIER;
	tunables->down_rate_limit_us = DOWN_LATENCY_MULTIPLIER;
	lat = policy->cpuinfo.transition_latency / NSEC_PER_USEC;
	if (lat) {
		tunables->up_rate_limit_us *= lat;
		tunables->down_rate_limit_us *= lat;
	}

	policy->governor_data = sg_policy;
	sg_policy->tunables = tunables;

	ret = kobject_init_and_add(&tunables->attr_set.kobj, &sugov_tunables_ktype,
				   get_governor_parent_kobj(policy), "%s",
				   schedutil_gov.name);
	if (ret)
		goto fail;

#ifdef CONFIG_FREQVAR_TUNE
	freqvar_tune_attach(policy);
#endif
out:
	mutex_unlock(&global_tunables_lock);
	return 0;

fail:
	policy->governor_data = NULL;
	sugov_clear_global_tunables();
	gov_attr_set_put(&tunables->attr_set, &sg_policy->tunables_hook);

 free_sg_policy:
	mutex_unlock(&global_tunables_lock);

	sugov_policy_free(sg_policy);

disable_fast_switch:
	cpufreq_disable_fast_switch(policy);

	pr_err("initialization failed (error %d)\n", ret);
	return ret;
}

static void sugov_exit(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	struct sugov_tunables *tunables = sg_policy->tunables;
	unsigned int count;

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica) {
		policy->governor_data = NULL;
		pragmatica_attrs_put(sg_policy->pragmatica_attrs, &sg_policy->tunables_hook);
		sugov_policy_free(sg_policy);
		return;
	}
#endif
	mutex_lock(&global_tunables_lock);

	policy->governor_data = NULL;
	if (tunables) {
		count = gov_attr_set_put(&tunables->attr_set, &sg_policy->tunables_hook);
		if (!count)
			sugov_clear_global_tunables();
	}

	sugov_policy_free(sg_policy);
	mutex_unlock(&global_tunables_lock);
}

static int sugov_start(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	unsigned int cpu;

	if (sg_policy->tunables) {
		sg_policy->up_rate_delay_ns =
			sg_policy->tunables->up_rate_limit_us * NSEC_PER_USEC;
		sg_policy->down_rate_delay_ns =
			sg_policy->tunables->down_rate_limit_us * NSEC_PER_USEC;
		update_min_rate_limit_us(sg_policy);
	}
	sg_policy->last_freq_update_time = 0;
	sg_policy->next_freq = UINT_MAX;
	sg_policy->work_in_progress = false;
	sg_policy->need_freq_update = false;
	sg_policy->cached_raw_freq = 0;
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica) {
		struct pragmatica_update *update = &sg_policy->update;
		unsigned int latency = policy->cpuinfo.transition_latency;

		/*
		 * Use the cpufreq upward sampling budget for the deferred
		 * path in both directions. Hardware constraints still apply
		 * synchronously in the limits and thermal paths.
		 */
		if (latency == CPUFREQ_ETERNAL)
			latency = 0;
		update->interval_ns = max_t(u64, TICK_NSEC,
					  (u64)latency * UP_LATENCY_MULTIPLIER);
		update->next_run = ktime_get_ns();
		update->timer_at = 0;
		update->requested = 0;
		update->resolved = 0;
		update->applied = READ_ONCE(policy->cur);
		update->handled = 0;
		update->failures = 0;
		update->armed = false;
		pragmatica_free_freqs(sg_policy->pragmatica_freqs);
		sg_policy->pragmatica_freqs = pragmatica_prepare_freqs(policy);
		pragmatica_prepare_energy(policy, sg_policy->pragmatica_freqs);
		sg_policy->demand = (struct pragmatica_demand) {};
		sg_policy->demand_valid = false;
		sg_policy->reselect = false;
		sg_policy->thermal_ceiling = 0;
		sg_policy->sustainable = 0;
		sg_policy->request_profile = READ_ONCE(pragmatica_profile_seq);
		sg_policy->thermal_profile = sg_policy->request_profile;
	}
#endif

	for_each_cpu(cpu, policy->cpus) {
		struct sugov_cpu *sg_cpu = &per_cpu(sugov_cpu, cpu);

		memset(sg_cpu, 0, sizeof(*sg_cpu));
		sg_cpu->sg_policy = sg_policy;
		sg_cpu->flags = 0;
		sugov_start_slack(cpu);
		sg_cpu->iowait_boost_max = policy->cpuinfo.max_freq;
	}

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica) {
		unsigned long flags;

		raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
		sg_policy->update.active = true;
		raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);
	}
#endif
	/* A shared callback can read any peer's sample once hooks are live. */
	for_each_cpu(cpu, policy->cpus) {
		struct sugov_cpu *sg_cpu = &per_cpu(sugov_cpu, cpu);

		rcu_assign_pointer(per_cpu(sugov_exynos, cpu).qos_policy, sg_policy);
		cpufreq_add_update_util_hook(cpu, &sg_cpu->update_util,
					     policy_is_shared(policy) ?
							sugov_update_shared :
							sugov_update_single);
	}

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica) {
		unsigned long flags;

		down_write(&pragmatica_profile_sem);
		list_add(&sg_policy->profile_node, &pragmatica_policies);
		raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
		pragmatica_ceiling(sg_policy, pragmatica_profile_seq);
		if (sg_policy->thermal_profile != pragmatica_profile_seq)
			sg_policy->reselect = true;
		pragmatica_arm(sg_policy);
		raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);
		up_write(&pragmatica_profile_sem);
		pragmatica_thermal_start();
	}
#endif
#ifdef CONFIG_FREQVAR_TUNE
	if (!sg_policy->pragmatica)
		freqvar_tune_start(policy);
#endif
	ems_cl1_budget_governor_changed(policy->cpu);
	return 0;
}

static void sugov_stop(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	unsigned int cpu;

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica) {
		unsigned long flags;

		raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
		sg_policy->update.active = false;
		raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);

		/* Include the result of any worker already changing the OPP. */
		down_write(&pragmatica_profile_sem);
		list_del(&sg_policy->profile_node);
		raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
		if (sg_policy->turbo.stamp)
			pragmatica_turbo_stop(&sg_policy->turbo,
					      ktime_get_ns());
		raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);
		up_write(&pragmatica_profile_sem);
	}
#endif

	for_each_cpu(cpu, policy->cpus) {
		sugov_stop_slack(cpu);
		cpufreq_remove_update_util_hook(cpu);
		rcu_assign_pointer(per_cpu(sugov_exynos, cpu).qos_policy, NULL);
	}

	synchronize_sched();

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica)
		hrtimer_cancel(&sg_policy->update.timer);
	else
#endif
		irq_work_sync(&sg_policy->irq_work);
	cancel_work_sync(&sg_policy->work);
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica)
		pragmatica_thermal_stop(policy);
#endif
	ems_cl1_budget_governor_changed(policy->cpu);
}

static void sugov_limits(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;

	mutex_lock(&global_tunables_lock);

	if (!sg_policy) {
		mutex_unlock(&global_tunables_lock);
		return;
	}

	if (!policy->fast_switch_enabled) {
		mutex_lock(&sg_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&sg_policy->work_lock);
	}

	sugov_update_min(policy);

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica)
		pragmatica_reselect(sg_policy);
	else
#endif
		WRITE_ONCE(sg_policy->need_freq_update, true);

	mutex_unlock(&global_tunables_lock);
}

static struct cpufreq_governor schedutil_gov = {
	.name = "schedutil",
	.owner = THIS_MODULE,
	.init = sugov_init,
	.exit = sugov_exit,
	.start = sugov_start,
	.stop = sugov_stop,
	.limits = sugov_limits,
};

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
static struct cpufreq_governor pragmatica_gov = {
	.name = "pragmatica",
	.owner = THIS_MODULE,
	.init = sugov_init,
	.exit = sugov_exit,
	.start = sugov_start,
	.stop = sugov_stop,
	.limits = sugov_limits,
};
#endif

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
bool pragmatica_budget_active(struct cpufreq_policy *policy)
{
	return policy->governor == &pragmatica_gov && policy->governor_data;
}

void pragmatica_budget_apply(struct cpufreq_policy *policy, unsigned int sustainable,
			     unsigned int ceiling, unsigned int epoch,
			     unsigned int profile, bool idle)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	unsigned int cur, target;
	unsigned long flags;
	bool changed, switched, reselect;

	down_read(&pragmatica_profile_sem);
	if (profile != pragmatica_profile_seq)
		goto out;

	mutex_lock(&sg_policy->work_lock);
	if (pragmatica_thermal_paused() || epoch != pragmatica_thermal_epoch()) {
		mutex_unlock(&sg_policy->work_lock);
		goto out;
	}

	raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
	switched = sg_policy->thermal_profile != profile;
	changed = sg_policy->thermal_ceiling != ceiling;
	sg_policy->thermal_ceiling = ceiling;
	reselect = switched || changed || sg_policy->thermal_epoch != epoch;
	sg_policy->sustainable = sustainable;
	sg_policy->thermal_profile = profile;
	sg_policy->thermal_epoch = epoch;
	raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);

	cur = READ_ONCE(policy->cur);
	if ((ceiling && ceiling != UINT_MAX && (changed || cur > ceiling)) ||
	    (idle && sustainable && cur > sustainable)) {
		/* An idle policy can drop to its live minimum after turbo. */
		target = pragmatica_resolve_freq(policy, sg_policy->pragmatica_freqs,
					       idle ? 0 : ceiling, ceiling);
		if (target && epoch == pragmatica_thermal_epoch() &&
		    !pragmatica_thermal_paused() && READ_ONCE(policy->cur) > target) {
			__cpufreq_driver_target(policy, target, CPUFREQ_RELATION_L);
			reselect = true;
		}
	}

	mutex_unlock(&sg_policy->work_lock);
	pragmatica_thermal_watch(policy, sustainable, ceiling);
	if (reselect)
		pragmatica_reselect(sg_policy);
out:
	up_read(&pragmatica_profile_sem);
}

#endif

#if defined(CONFIG_CPU_FREQ_DEFAULT_GOV_SCHEDUTIL) || defined(CONFIG_CPU_FREQ_DEFAULT_GOV_PRAGMATICA)
struct cpufreq_governor *cpufreq_default_governor(void)
{
#ifdef CONFIG_CPU_FREQ_DEFAULT_GOV_PRAGMATICA
	return &pragmatica_gov;
#else
	return &schedutil_gov;
#endif
}
#endif
static void sugov_update_min(struct cpufreq_policy *policy)
{
	int cpu, max_cap;
	struct sugov_exynos *sg_exynos;
	int min_cap;

	max_cap = arch_scale_cpu_capacity(NULL, policy->cpu);

	/* min_cap is minimum value making higher frequency than policy->min */
	min_cap = max_cap * policy->min / policy->max;
	min_cap = (min_cap * 4 / 5) + 1;

	for_each_cpu(cpu, policy->cpus) {
		sg_exynos = &per_cpu(sugov_exynos, cpu);
		sg_exynos->min = min_cap;
	}
}

static void sugov_nop_timer(unsigned long data)
{
	/*
	 * The purpose of slack-timer is to wake up the CPU from IDLE, in order
	 * to decrease its frequency if it is not set to minimum already.
	 *
	 * This is important for platforms where CPU with higher frequencies
	 * consume higher power even at IDLE.
	 */
	trace_sugov_slack_func(smp_processor_id());
}

static void sugov_start_slack(int cpu)
{
	struct sugov_exynos *sg_exynos = &per_cpu(sugov_exynos, cpu);

	if (!sg_exynos->enabled)
		return;

	sg_exynos->min = ULONG_MAX;
	sg_exynos->started = true;
}

static void sugov_stop_slack(int cpu)
{
	struct sugov_exynos *sg_exynos = &per_cpu(sugov_exynos, cpu);

	sg_exynos->started = false;
	if (timer_pending(&sg_exynos->timer))
		del_timer_sync(&sg_exynos->timer);
}

static s64 get_next_event_time_ms(void)
{
	return ktime_to_us(tick_nohz_get_sleep_length());
}

static int sugov_need_slack_timer(unsigned int cpu)
{
	struct sugov_cpu *sg_cpu = &per_cpu(sugov_cpu, cpu);
	struct sugov_exynos *sg_exynos = &per_cpu(sugov_exynos, cpu);

	if (schedtune_cpu_boost(cpu))
		return 0;

	if (sg_cpu->util > sg_exynos->min &&
		get_next_event_time_ms() > sg_exynos->expired_time)
		return 1;

	return 0;
}

static int sugov_pm_notifier(struct notifier_block *self,
						unsigned long action, void *v)
{
	unsigned int cpu = raw_smp_processor_id();
	struct sugov_exynos *sg_exynos = &per_cpu(sugov_exynos, cpu);
	struct sugov_cpu *sg_cpu = &per_cpu(sugov_cpu, cpu);
	struct timer_list *timer = &sg_exynos->timer;

	if (!sg_exynos->started)
		return NOTIFY_OK;

	switch (action) {
	case CPU_PM_ENTER_PREPARE:
		if (timer_pending(timer))
			del_timer_sync(timer);

		if (sugov_need_slack_timer(cpu)) {
			timer->expires = jiffies + msecs_to_jiffies(sg_exynos->expired_time);
			add_timer_on(timer, cpu);
			trace_sugov_slack(cpu, sg_cpu->util, sg_exynos->min, action, 1);
		}
		break;

	case CPU_PM_ENTER:
		if (timer_pending(timer) && !sugov_need_slack_timer(cpu)) {
			del_timer_sync(timer);
			trace_sugov_slack(cpu, sg_cpu->util, sg_exynos->min, action, -1);
		}
		break;

	case CPU_PM_EXIT_POST:
		if (timer_pending(timer) && (time_after(timer->expires, jiffies))) {
			del_timer_sync(timer);
			trace_sugov_slack(cpu, sg_cpu->util, sg_exynos->min, action, -1);
		}
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block sugov_pm_nb = {
	.notifier_call = sugov_pm_notifier,
};

static int find_cpu_pm_qos_class(int pm_qos_class)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct sugov_exynos *sg_exynos = &per_cpu(sugov_exynos, cpu);

		if ((sg_exynos->qos_min_class == pm_qos_class) &&
				cpumask_test_cpu(cpu, cpu_active_mask))
			return cpu;
	}

	pr_err("cannot find cpu of PM QoS class\n");
	return -EINVAL;
}

static int sugov_pm_qos_callback(struct notifier_block *nb,
					unsigned long val, void *v)
{
	struct sugov_policy *sg_policy;
	struct cpufreq_policy *policy;
	int pm_qos_class = *((int *)v);
	unsigned int next_freq;
	int cpu;

	cpu = find_cpu_pm_qos_class(pm_qos_class);
	if (cpu < 0)
		return NOTIFY_BAD;

	policy = cpufreq_cpu_get(cpu);
	if (!policy)
		return NOTIFY_BAD;

	rcu_read_lock_sched();
	sg_policy = rcu_dereference_sched(per_cpu(sugov_exynos, cpu).qos_policy);
	if (!sg_policy || sg_policy->policy != policy)
		goto no_target;
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (sg_policy->pragmatica) {
		/* The driver's notifier still applies the QoS constraint. */
		pragmatica_reselect(sg_policy);
		rcu_read_unlock_sched();
		cpufreq_cpu_put(policy);
		return NOTIFY_OK;
	}
#endif
	next_freq = READ_ONCE(sg_policy->next_freq);
	rcu_read_unlock_sched();

	if (!next_freq || val >= policy->cur)
		goto put_policy;

	__cpufreq_driver_target(policy, next_freq, CPUFREQ_RELATION_L);
	cpufreq_cpu_put(policy);

	return NOTIFY_OK;

no_target:
	rcu_read_unlock_sched();
put_policy:
	cpufreq_cpu_put(policy);
	return NOTIFY_BAD;
}

static struct notifier_block sugov_min_qos_notifier = {
	.notifier_call = sugov_pm_qos_callback,
	.priority = INT_MIN,
};

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
static int pragmatica_max_qos_callback(struct notifier_block *nb,
				       unsigned long val, void *v)
{
	int pm_qos_class = *(int *)v;
	struct sugov_policy *sg_policy;
	int cpu;

	pm_qos_class = pm_qos_class == PM_QOS_CLUSTER0_FREQ_MAX ?
		       PM_QOS_CLUSTER0_FREQ_MIN : PM_QOS_CLUSTER1_FREQ_MIN;
	cpu = find_cpu_pm_qos_class(pm_qos_class);
	if (cpu < 0)
		return NOTIFY_DONE;

	rcu_read_lock_sched();
	sg_policy = rcu_dereference_sched(
				per_cpu(sugov_exynos, cpu).qos_policy);
	if (sg_policy && sg_policy->pragmatica)
		pragmatica_reselect(sg_policy);
	rcu_read_unlock_sched();
	return NOTIFY_DONE;
}

static struct notifier_block pragmatica_cl0_max_qos_notifier = {
	.notifier_call = pragmatica_max_qos_callback,
	.priority = INT_MIN,
};
static struct notifier_block pragmatica_cl1_max_qos_notifier = {
	.notifier_call = pragmatica_max_qos_callback,
	.priority = INT_MIN,
};
#endif

static int __init sugov_parse_dt(struct device_node *dn, int cpu)
{
	struct sugov_exynos *sg_exynos = &per_cpu(sugov_exynos, cpu);

	/* parsing slack info */
	if (of_property_read_u32(dn, "enabled", &sg_exynos->enabled))
		return -EINVAL;
	if (sg_exynos->enabled)
		if (of_property_read_u32(dn, "expired_time", &sg_exynos->expired_time))
			sg_exynos->expired_time = DEFAULT_EXPIRED_TIME;

	/* parsing pm_qos_class info */
	if (of_property_read_u32(dn, "qos_min_class", &sg_exynos->qos_min_class))
		return -EINVAL;

	return 0;
}

static void __init sugov_exynos_init(void)
{
	int cpu, ret;
	struct device_node *dn = NULL;
	const char *buf;

	while ((dn = of_find_node_by_type(dn, "schedutil-domain"))) {
		struct cpumask shared_mask;
		/* Get shared cpus */
		ret = of_property_read_string(dn, "shared-cpus", &buf);
		if (ret)
			goto exit;

		cpulist_parse(buf, &shared_mask);
		for_each_cpu(cpu, &shared_mask)
			if (sugov_parse_dt(dn, cpu))
				goto exit;
	}

	for_each_possible_cpu(cpu) {
		struct sugov_exynos *sg_exynos = &per_cpu(sugov_exynos, cpu);

		if (!sg_exynos->enabled)
			continue;

		/* Initialize slack-timer */
		init_timer_pinned(&sg_exynos->timer);
		sg_exynos->timer.function = sugov_nop_timer;
	}

	pm_qos_add_notifier(PM_QOS_CLUSTER0_FREQ_MIN, &sugov_min_qos_notifier);
	pm_qos_add_notifier(PM_QOS_CLUSTER1_FREQ_MIN, &sugov_min_qos_notifier);
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	pm_qos_add_notifier(PM_QOS_CLUSTER0_FREQ_MAX,
			    &pragmatica_cl0_max_qos_notifier);
	pm_qos_add_notifier(PM_QOS_CLUSTER1_FREQ_MAX,
			    &pragmatica_cl1_max_qos_notifier);
#endif
	cpu_pm_register_notifier(&sugov_pm_nb);

	return;
exit:
	pr_info("%s: failed to initialized slack_timer, pm_qos handler\n", __func__);
}

static int __init sugov_register(void)
{
	int ret;

	sugov_exynos_init();

	ret = cpufreq_register_governor(&schedutil_gov);
#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
	if (!ret) {
		if (cpufreq_register_governor(&pragmatica_gov))
			pr_warn("failed to register Pragmatica\n");
		else
			debugfs_create_file("pragmatica_turbo", 0444, NULL, NULL,
					    &pragmatica_turbo_fops);
	}
#endif
	return ret;
}
fs_initcall(sugov_register);
