// SPDX-License-Identifier: GPL-2.0
/*
 * Cadenza's adaptation of N975F Android 12 OSRC 4.14.113.
 * Wake ordering follows ems/core.c:exynos_wakeup_balance(); the performance,
 * idle and cross-group choices follow ems/pcf.c, st_addon.c and ontime.c.
 */
#include <linux/pm_qos.h>
#include <linux/cpuidle.h>
#include <linux/exynos_sched_boost.h>

#include "../sched.h"
#include "../tune.h"
#include "native.h"
#include "native-policy.h"
#include "pressure.h"
#include "placement.h"
#include "util.h"

extern unsigned int sysctl_sched_sync_hint_enable;

static atomic_t native_epoch = ATOMIC_INIT(0);

unsigned int ems_native_epoch(void)
{
	return atomic_read_acquire(&native_epoch);
}

void ems_native_advance_epoch(void)
{
	atomic_inc_return(&native_epoch);
}

#define CREATE_TRACE_POINTS
#include <trace/events/ems_native.h>

enum ems_native_pick {
	EMS_PICK_PROMOTE,
	EMS_PICK_PERFORMANCE,
	EMS_PICK_IDLE,
	EMS_PICK_PROPER,
	EMS_PICK_BAND,
};

struct ems_native_cpu {
	int cpu;
	unsigned int nominal, fair, spare, util, performance, exit_latency;
	bool idle;
	const struct ems_group *group;
	struct ems_cpu_limits limits;
};

static bool ems_native_rank(enum ems_native_pick pick,
			    const struct ems_native_cpu *trial,
			    const struct ems_native_cpu *best, int prev)
{
	if (best->cpu < 0)
		return true;
	if (pick == EMS_PICK_PERFORMANCE && trial->performance != best->performance)
		return trial->performance > best->performance;
	if ((pick == EMS_PICK_PROMOTE || pick == EMS_PICK_IDLE || pick == EMS_PICK_PROPER) &&
	    trial->nominal != best->nominal)
		return trial->nominal < best->nominal;
	if (pick != EMS_PICK_PROPER && trial->idle != best->idle)
		return trial->idle;
	if (pick == EMS_PICK_PROMOTE && trial->idle && trial->exit_latency != best->exit_latency)
		return trial->exit_latency < best->exit_latency;
	if (pick == EMS_PICK_BAND && trial->util != best->util)
		return trial->util < best->util;
	if (pick != EMS_PICK_BAND && trial->spare != best->spare)
		return trial->spare > best->spare;
	return trial->cpu == prev || (best->cpu != prev && trial->cpu < best->cpu);
}

/* Caller holds the wakeup serialization and domain RCU read-side section. */
static bool ems_native_sample(struct task_struct *p, struct sched_domain *sd,
			      const struct root_domain *rd,
			      struct ems_native_cpu *trial, unsigned int task,
			      bool accounted, enum ems_native_pick pick)
{
	int cpu = trial->cpu;
	struct rq *rq = cpu_rq(cpu);
	unsigned long cfs;

	if (!cpu_active(cpu) || !cpu_online(cpu) || !ems_cpu_eligible(p, sd, rd, cpu))
		return false;
	trial->fair = ems_cpu_budget(trial->group, rq, &trial->limits.range, 0).fair;
	/* Stopper callers assess measured load; ttwu marks tasks before selection. */
	if (READ_ONCE(p->state) == TASK_WAKING) {
		struct task_struct *attached = accounted && cpu == task_cpu(p) ? p : NULL;

		cfs = ems_wake_cfs_util(trial->group, cpu, attached, &trial->limits.range);
		task = ems_reachable_wake_util(trial->group, &trial->limits.range, p);
	} else {
		cfs = ems_cfs_util(trial->group, cpu, p, task, accounted, &trial->limits.range);
		task = ems_reachable_task_util(trial->group, &trial->limits.range, p, task);
	}
	if (!ems_native_fit(task, cfs, trial->fair))
		return false;
	trial->idle = idle_cpu(cpu);
	if (pick == EMS_PICK_PROMOTE && trial->group->ontime.mode == EMS_ONTIME_OVERRIDE) {
		if (trial->idle) {
			struct cpuidle_state *state = idle_get_state(rq);

			trial->exit_latency = state ? state->exit_latency : 0;
		} else if (!ems_ontime_covered(cfs + task, trial->fair,
					      trial->group->ontime.coverage)) {
			return false;
		}
	}
	trial->performance = ems_task_capacity(trial->group, p, &trial->limits.range,
					       trial->fair);
	trial->util = cfs;
	trial->spare = trial->fair - cfs - task;
	return true;
}

static int ems_native_pick_cpu(const struct ems_model *model,
			       struct sched_domain *sd, struct task_struct *p,
			       int prev, unsigned int task, bool accounted,
			       enum ems_native_pick pick, unsigned int min_nominal,
			       const struct cpumask *mask)
{
	const struct root_domain *rd = READ_ONCE(cpu_rq(prev)->rd);
	struct ems_native_cpu best = { .cpu = -1 };
	unsigned int i;

	for (i = 0; i < model->nr_groups; i++) {
		const struct ems_group *group = &model->groups[i];
		unsigned int nominal = ems_task_capacity(group, p, NULL, ems_max_capacity(group));
		struct ems_cpu_limits limits;
		int cpu, first;

		if (nominal <= min_nominal ||
		    (mask && !cpumask_intersects(mask, &group->possible_cpus)))
			continue;
		first = cpumask_first_and(cpu_active_mask, &group->possible_cpus);
		if (first >= nr_cpu_ids || !ems_read_cpu_limits(group, first, &limits))
			continue;

		for_each_cpu_and(cpu, tsk_cpus_allowed(p), &group->possible_cpus) {
			struct ems_native_cpu trial = {
				.cpu = cpu, .group = group, .nominal = nominal, .limits = limits,
			};

			if ((mask && !cpumask_test_cpu(cpu, mask)) ||
			    ems_policy_range(cpu) != ems_limit_policy(&limits.sample) ||
			    !ems_native_sample(p, sd, rd, &trial, task, accounted, pick))
				continue;
			if (ems_native_rank(pick, &trial, &best, prev))
				best = trial;
		}
	}

	if (best.cpu < 0 || READ_ONCE(cpu_rq(prev)->rd) != rd ||
	    !ems_cpu_limits_valid(best.group, best.cpu, &best.limits) ||
	    !ems_native_sample(p, sd, rd, &best, task, accounted, pick))
		return -1;
	return best.cpu;
}

/*
 * The caller holds the source rq lock. A specific destination is used by
 * the stopper to revalidate the original request without searching again.
 */
int ems_native_ontime_cpu(struct task_struct *p, int src, int dst)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_group *from;
	struct ems_cpu_limits limits;
	struct sched_domain *sd;
	unsigned int task;
	int target = -1;

	if (!model)
		return -1;
	from = ems_group_for_cpu(model, src);
	if (!from)
		return -1;

	task = ems_task_util(p);
	if (!ems_read_cpu_limits(from, src, &limits) ||
	    ems_ontime_action(model, from, &limits.range, p, true) != EMS_ONTIME_PROMOTE)
		return -1;

	rcu_read_lock();
	sd = rcu_dereference(per_cpu(sd_ea, src));
	if (sd)
		target = ems_native_pick_cpu(model, sd, p, src, task, true,
					     EMS_PICK_PROMOTE,
						     ems_task_capacity(from, p, NULL, ems_max_capacity(from)),
					     dst < 0 ? NULL : cpumask_of(dst));
	if (!ems_cpu_limits_valid(from, src, &limits))
		target = -1;
	rcu_read_unlock();
	return target;
}

static int ems_native_service_masks(const struct ems_model *model,
				     struct sched_domain *sd, struct task_struct *p,
				     int prev, unsigned int task, bool accounted,
				     const struct ems_service_masks *set)
{
	unsigned int i;

	for (i = 0; i < set->count; i++) {
		int cpu = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
					     EMS_PICK_IDLE, 0, &set->masks[i]);

		if (cpu >= 0)
			return cpu;
	}
	return -1;
}

static int ems_native_service(const struct ems_model *model,
			       struct sched_domain *sd, struct task_struct *p,
			       int prev, unsigned int task, bool accounted, int pref)
{
	const struct ems_service *rule;
	const struct ems_group *group = ems_group_for_cpu(model, task_cpu(p));
	unsigned int class = ems_task_class(group, p);
	unsigned int demand = ems_service_demand(group, p, task);
	unsigned int i;
	int cpu = -1;

	for (i = 0; i < model->nr_services; i++)
		if (model->services[i].preference == pref)
			break;
	if (i == model->nr_services)
		return -1;

	rule = &model->services[i];
	if (demand <= rule->light_threshold[class] && rule->light.count)
		cpu = ems_native_service_masks(model, sd, p, prev, task, accounted, &rule->light);
	else if (demand >= rule->heavy_threshold[class] && rule->heavy.count)
		cpu = ems_native_service_masks(model, sd, p, prev, task, accounted, &rule->heavy);
	if (cpu >= 0)
		return cpu;
	return ems_native_service_masks(model, sd, p, prev, task, accounted, &rule->normal);
}

static int ems_native_band(const struct ems_model *model, struct sched_domain *sd,
			   struct task_struct *p, int prev, unsigned int task,
			   bool accounted)
{
#ifdef CONFIG_CGROUP_SCHEDTUNE
	const struct ems_band_stage *stage;
	int cpu;

	if (!model->nr_band_stages || !schedtune_process_band(p))
		return -1;
	stage = ems_band_stage(model, p);
	if (!stage)
		return -1;
	cpu = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
				     EMS_PICK_BAND, 0, &stage->cpus);
	if (cpu >= 0 && ems_band_stage_available(stage))
		return cpu;
#endif
	return -1;
}

static int ems_native_energy(const struct ems_model *model, struct sched_domain *sd,
			      struct task_struct *p, int prev, unsigned int task,
			      bool sync, bool accounted)
{
	struct ems_placement_result result = {};

	if (!task || !sched_feat(ENERGY_AWARE) || ems_domain_busy(sd) ||
	    READ_ONCE(cpu_rq(prev)->rd->overutilized))
		return -1;
	if (sync && READ_ONCE(sysctl_sched_sync_hint_enable)) {
		int local = smp_processor_id();

		/* Only an uncontended waker can hand its CPU directly to the wakee. */
		if (READ_ONCE(cpu_rq(local)->nr_running) == 1) {
			int cpu = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
						      EMS_PICK_PROPER, 0, cpumask_of(local));

			if (cpu >= 0 && READ_ONCE(cpu_rq(local)->nr_running) == 1 &&
			    !ems_domain_busy(sd) && !READ_ONCE(cpu_rq(prev)->rd->overutilized))
				return cpu;
		}
	}
	ems_select_placement(sd, p, prev, &result);
	if (sd == rcu_dereference(per_cpu(sd_ea, prev)) && !ems_domain_busy(sd) &&
	    ems_placement_valid(sd, p, prev, &result))
		return result.cpu;
	return -1;
}

static int ems_native_ontime_wake(const struct ems_model *model,
				  const struct ems_group *group,
				  struct sched_domain *sd, struct task_struct *p,
				  int prev, bool sync, unsigned int task, bool accounted)
{
	const struct cpumask *mask = NULL;
	unsigned int nominal = ems_task_capacity(group, p, NULL, ems_max_capacity(group));
	unsigned int minimum = nominal;
	struct ems_cpu_limits limits;
	enum ems_ontime_action action;
	int src = task_cpu(p), target = -1;

	if (!ems_read_cpu_limits(group, src, &limits))
		return -1;
	action = ems_ontime_action(model, group, &limits.range, p, false);
	if (action == EMS_ONTIME_NONE)
		return -1;
	if (action == EMS_ONTIME_LOCAL) {
		unsigned int i;

		for (i = 0; i < model->nr_groups; i++) {
			const struct ems_group *other = &model->groups[i];

			if (ems_task_capacity(other, p, NULL, ems_max_capacity(other)) < nominal)
				break;
		}
		if (i == model->nr_groups)
			return -1;
		minimum = 0;
		mask = &group->possible_cpus;
	}
	if (sync && READ_ONCE(sysctl_sched_sync_hint_enable)) {
		int cpu = smp_processor_id();

		if (!mask || cpumask_test_cpu(cpu, mask))
			target = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
						     EMS_PICK_PROMOTE, minimum, cpumask_of(cpu));
	}
	if (target < 0)
		target = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
					     EMS_PICK_PROMOTE, minimum, mask);
	return ems_cpu_limits_valid(group, src, &limits) ? target : -1;
}

static int ems_native_select(struct task_struct *p, int prev, bool sync,
			     struct sched_domain *sd, const struct ems_model *model,
			     const char **policy, unsigned int *reasons)
{
	int source = task_cpu(p), target = -1;
	unsigned int task = ems_wake_task_util(p);
	const struct ems_group *group = ems_group_for_cpu(model, source);
	unsigned int known_task = task;
	bool accounted = READ_ONCE(p->se.avg.last_update_time) && cpu_active(source);
	struct schedtune_wake_hints hints;
	long boost;
	int pref;
	bool idle;
	bool efficiency;

#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group))
		known_task = ems_uss_util_ceil(ems_task_class_demand(group, p), group->class_max);
#endif

	if (accounted && ems_cpu_throttled(p, source))
		return -1;

	schedtune_task_wake_hints(p, &hints, reasons);
	boost = hints.boost;
	pref = hints.prefer_perf;
	idle = hints.prefer_idle;
	efficiency = boost < 0 || sched_feat(EMS_NATIVE_EFF);
	if (pref > 0 && model->nr_services) {
		target = ems_native_service(model, sd, p, prev, task, accounted, pref);
		if (target >= 0) {
			*policy = "service";
			return target;
		}
	}

	/* Ontime takes priority over preferences on ordinary wakes. */
	if (group && cpu_active(source))
		target = ems_native_ontime_wake(model, group, sd, p, prev, sync, task, accounted);
	if (target >= 0) {
		*policy = "ontime";
		return target;
	}

	if (pref > 0) {
		target = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
					     EMS_PICK_PERFORMANCE, 0, NULL);
		if (target >= 0) {
			*policy = "performance";
			if (reasons)
				*reasons |= EMS_WAKE_PREF_SELECTED;
			return target;
		}
	}

	target = ems_native_band(model, sd, p, prev, task, accounted);
	if (target >= 0) {
		*policy = "band";
		return target;
	}

	if (global_boost()) {
		target = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
					     EMS_PICK_PERFORMANCE, 0, NULL);
		if (target >= 0) {
			*policy = "performance";
			if (reasons)
				*reasons |= EMS_WAKE_GLOBAL_SELECTED;
			return target;
		}
	}

	/* The donor's efficiency mode precedes prefer-idle. Reuse CAL costs. */
	if (efficiency) {
		target = ems_native_energy(model, sd, p, prev, known_task, sync, accounted);
		if (target >= 0) {
			*policy = "efficiency";
			return target;
		}
	}

	if (idle || boost < 0) {
		target = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
					     EMS_PICK_IDLE, 0, NULL);
		if (target >= 0) {
			*policy = "idle";
			return target;
		}
	}

	if (!efficiency) {
		target = ems_native_energy(model, sd, p, prev, known_task, sync, accounted);
		if (target >= 0) {
			*policy = "energy";
			return target;
		}
	}

	/* Last resort on known demand; generic fair handles unknown/no-fit. */
	if (!known_task)
		return -1;
	target = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
				     EMS_PICK_PROPER, 0, NULL);
	if (target >= 0)
		*policy = "spare";
	return target;
}

int ems_native_wakeup(struct task_struct *p, int prev, bool sync)
{
	const struct ems_model *model = ems_model_get();
	struct sched_domain *sd;
	const char *policy = "generic_fallback";
	bool trace = trace_ems_native_wake_enabled();
	unsigned int reasons = 0;
	int cpu = -1;

	rcu_read_lock();
	sd = rcu_dereference(per_cpu(sd_ea, prev));
	if (sd && model)
		cpu = ems_native_select(p, prev, sync, sd, model, &policy,
					trace ? &reasons : NULL);
	if (cpu >= 0 &&
	    (sd != rcu_dereference(per_cpu(sd_ea, prev)) ||
	     !cpu_active(cpu) || !cpu_online(cpu) ||
	     READ_ONCE(cpu_rq(cpu)->rd) != READ_ONCE(cpu_rq(prev)->rd) ||
	     !ems_cpu_eligible(p, sd, READ_ONCE(cpu_rq(prev)->rd), cpu))) {
		cpu = -1;
		policy = "generic_fallback";
		reasons &= ~(EMS_WAKE_PREF_SELECTED | EMS_WAKE_GLOBAL_SELECTED);
	}
	rcu_read_unlock();
	if (trace) {
		if (global_boost())
			reasons |= EMS_WAKE_GLOBAL_ACTIVE;
		trace_ems_native_wake(p->pid, prev, cpu, policy, reasons);
	}
	return cpu;
}

/* A negative destination asks only whether the task fits its source. */
enum ems_misfit_result ems_native_misfit(struct task_struct *p, int src, int dst)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_group *from, *to = NULL;
	struct ems_cpu_limits source, destination;
	unsigned int src_task, dst_task, src_fair, dst_fair;
	bool misfit;

	if (!model)
		return EMS_MISFIT_UNKNOWN;
	from = ems_group_for_cpu(model, src);
	if (!from || !ems_read_cpu_limits(from, src, &source))
		return EMS_MISFIT_UNKNOWN;
	if (dst >= 0) {
		to = ems_group_for_cpu(model, dst);
		if (!to || ems_group_calibrated(from) != ems_group_calibrated(to) ||
		    !ems_read_cpu_limits(to, dst, &destination))
			return EMS_MISFIT_UNKNOWN;
	}

	/* The ongoing task has a live PELT signal even without a completed activation. */
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(from)) {
		struct ems_class_util task = ems_read_class_util(&p->se.avg.ems_running);

		src_task = ems_opp_uss_util(from, &source.range, task);
		dst_task = to ? ems_opp_uss_util(to, &destination.range, task) : 0;
	} else
#endif
		src_task = dst_task = ems_task_util(p);

	src_fair = ems_cpu_budget(from, cpu_rq(src), &source.range, 0).fair;
	misfit = src_task > src_fair;
	if (misfit && to) {
		dst_fair = ems_cpu_budget(to, cpu_rq(dst), &destination.range, 0).fair;
		/* Compare the fraction of the same demand each CPU can serve. */
		misfit = (u64)dst_fair * src_task > (u64)src_fair * dst_task;
	}

	if (!ems_cpu_limits_valid(from, src, &source) ||
	    (to && !ems_cpu_limits_valid(to, dst, &destination)))
		return EMS_MISFIT_UNKNOWN;
	return misfit ? EMS_MISFIT_YES : EMS_MISFIT_NO;
}

/* Called only for optional fair balancing with the source rq already locked. */
bool ems_native_can_migrate(struct task_struct *p, int src, int dst,
			    bool misfit_push, const struct ems_migration_load *pending)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_group *from, *to;
	struct rq *rq = cpu_rq(src);
	struct ems_cpu_limits source, destination;
	unsigned int task, src_task, dst_task, src_fair, dst_fair;
	unsigned long src_util, dst_util;
	bool allowed;

	if (!model)
		return true;
	from = ems_group_for_cpu(model, src);
	to = ems_group_for_cpu(model, dst);
	if (!from || !to || from == to ||
	    ems_task_capacity(from, p, NULL, ems_max_capacity(from)) <=
	    ems_task_capacity(to, p, NULL, ems_max_capacity(to)))
		return true;
#ifdef CONFIG_CGROUP_SCHEDTUNE
	if (schedtune_prefer_perf(p) > 0)
		return false;
#endif
	/* The stopper revalidates live misfit relief separately. */
	if (misfit_push || !schedtune_ontime_enabled(p) ||
	    from->ontime.mode == EMS_ONTIME_DISABLED)
		return true;

	/* Missing or changing limits must not veto optional balancing. */
	if (!ems_read_cpu_limits(from, src, &source) ||
	    !ems_read_cpu_limits(to, dst, &destination))
		return true;

	task = ems_task_util(p);
	dst_task = ems_reachable_task_util(to, &destination.range, p, task);
	dst_fair = ems_cpu_budget(to, cpu_rq(dst), &destination.range, 0).fair;
	/* Idle queues have no runnable CFS work, even if their PELT retains history. */
	dst_util = idle_cpu(dst) ? 0 : ems_cfs_util(to, dst, NULL, 0, false,
						  &destination.range);
	/* Pending tasks have left the source but are still absent from dst. */
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(to))
		dst_util += ems_opp_uss_util(to, &destination.range, pending->classes);
	else
#endif
		dst_util += pending->util;

	if (!ems_native_fit(dst_task, dst_util, dst_fair)) {
		allowed = false;
	} else {
		src_task = ems_reachable_task_util(from, &source.range, p, task);
		src_fair = ems_cpu_budget(from, rq, &source.range, 0).fair;
		src_util = ems_cfs_util(from, src, NULL, 0, false, &source.range);

		if (from->ontime.mode == EMS_ONTIME_OVERRIDE) {
			unsigned int class = ems_task_class(from, p);
			unsigned int runnable = ems_task_runnable_group(from, NULL, p);

			allowed = !ems_ontime_boundary(runnable, ems_max_capacity(from),
						       from->ontime.lower[class]) ||
				  (rq->cfs.h_nr_running > 1 &&
				   !ems_ontime_covered(src_util, src_fair, from->ontime.coverage) &&
				   src_task < (src_util >> 1));
		} else {
			allowed = ems_ontime_allow_demote_between(src_task, dst_task + dst_util,
					dst_fair, model->ontime_down_pct, rq->cfs.h_nr_running,
					src_util, src_fair);
		}
	}
	return allowed || !ems_cpu_limits_valid(from, src, &source) ||
	       !ems_cpu_limits_valid(to, dst, &destination);
}
