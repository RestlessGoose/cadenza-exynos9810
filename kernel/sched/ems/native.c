// SPDX-License-Identifier: GPL-2.0
/*
 * Cadenza's adaptation of N975F Android 12 OSRC 4.14.113.
 * Wake ordering follows ems/core.c:exynos_wakeup_balance(); the performance,
 * idle and cross-group choices follow ems/pcf.c, st_addon.c and ontime.c.
 */
#include <linux/pm_qos.h>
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
	EMS_PICK_SPARE,
	EMS_PICK_BAND,
};

struct ems_native_limits {
	u64 policy;
	int qos_min, qos_max;
	unsigned int ceiling;
};

struct ems_native_cpu {
	int cpu;
	unsigned int nominal, fair, spare, util, performance;
	bool idle;
	const struct ems_group *group;
	struct ems_native_limits limits;
};

static bool ems_native_limits_valid(const struct ems_group *group, int cpu,
				    const struct ems_native_limits *limits)
{
	return ems_policy_range(cpu) == limits->policy &&
	       pm_qos_request(group->qos_min_class) == limits->qos_min &&
	       pm_qos_request(group->qos_max_class) == limits->qos_max;
}

static bool ems_native_read_limits(const struct ems_group *group, int cpu,
				   struct ems_native_limits *limits)
{
	struct ems_limit_sample sample;
	struct ems_state_range range;

	limits->policy = ems_policy_range(cpu);
	limits->qos_min = pm_qos_request(group->qos_min_class);
	limits->qos_max = pm_qos_request(group->qos_max_class);
	sample = (struct ems_limit_sample) {
		.policy_min = (u32)limits->policy,
		.policy_max = limits->policy >> 32,
		.qos_min = limits->qos_min,
		.qos_max = limits->qos_max,
	};
	if (ems_group_range(group, &sample, &range) != EMS_LIMIT_OK)
		return false;
	limits->ceiling = range.ceiling;
	return true;
}

static bool ems_native_rank(enum ems_native_pick pick,
			    const struct ems_native_cpu *trial,
			    const struct ems_native_cpu *best, int prev)
{
	if (best->cpu < 0)
		return true;
	if (pick == EMS_PICK_PERFORMANCE && trial->performance != best->performance)
		return trial->performance > best->performance;
	if ((pick == EMS_PICK_PROMOTE || pick == EMS_PICK_IDLE) &&
	    trial->nominal != best->nominal)
		return trial->nominal < best->nominal;
	if (pick != EMS_PICK_SPARE && trial->idle != best->idle)
		return trial->idle;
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
			      bool accounted)
{
	int cpu = trial->cpu;
	struct rq *rq = cpu_rq(cpu);
	unsigned long cfs, rt;

	if (!cpu_active(cpu) || !cpu_online(cpu) || !ems_cpu_eligible(p, sd, rd, cpu))
		return false;
	trial->fair = ems_fair_capacity(rq, trial->limits.ceiling);
	cfs = ems_cfs_util(trial->group, cpu, p, task, accounted, ems_max_capacity(trial->group));
	task = ems_task_util_group(trial->group, p, task);
	rt = ems_rt_util_group(trial->group, rq);
	if (!ems_native_fit(task, cfs, rt, trial->fair, trial->limits.ceiling))
		return false;
	trial->performance = ems_task_capacity(trial->group, p, trial->fair);
	trial->idle = idle_cpu(cpu);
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
		unsigned int nominal = ems_task_capacity(group, p, ems_max_capacity(group));
		struct ems_native_limits limits;
		int cpu, first;

		if (nominal <= min_nominal)
			continue;
		first = cpumask_first_and(cpu_active_mask, &group->possible_cpus);
		if (first >= nr_cpu_ids || !ems_native_read_limits(group, first, &limits))
			continue;

		for_each_cpu_and(cpu, tsk_cpus_allowed(p), &group->possible_cpus) {
			struct ems_native_cpu trial = {
				.cpu = cpu, .group = group, .nominal = nominal, .limits = limits,
			};

			if ((mask && !cpumask_test_cpu(cpu, mask)) ||
			    ems_policy_range(cpu) != limits.policy ||
			    !ems_native_sample(p, sd, rd, &trial, task, accounted))
				continue;
			if (ems_native_rank(pick, &trial, &best, prev))
				best = trial;
		}
	}

	if (best.cpu < 0 || READ_ONCE(cpu_rq(prev)->rd) != rd ||
	    !ems_native_limits_valid(best.group, best.cpu, &best.limits) ||
	    !ems_native_sample(p, sd, rd, &best, task, accounted))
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
	struct ems_native_limits limits;
	struct sched_domain *sd;
	unsigned int task;
	int target = -1;

	if (!model)
		return -1;
	from = ems_group_for_cpu(model, src);
	if (!from)
		return -1;

	task = ems_task_util(p);
	if (!ems_native_read_limits(from, src, &limits) ||
	    !ems_ontime_promote(ems_task_runnable_group(from, p), limits.ceiling, model->ontime_up_pct))
		return -1;

	rcu_read_lock();
	sd = rcu_dereference(per_cpu(sd_ea, src));
	if (sd)
		target = ems_native_pick_cpu(model, sd, p, src, task, true,
					     EMS_PICK_PROMOTE,
						     ems_task_capacity(from, p, ems_max_capacity(from)),
					     dst < 0 ? NULL : cpumask_of(dst));
	if (!ems_native_limits_valid(from, src, &limits))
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
	unsigned int i;
	int cpu = -1;

	for (i = 0; i < model->nr_services; i++)
		if (model->services[i].preference == pref)
			break;
	if (i == model->nr_services)
		return -1;

	rule = &model->services[i];
	/* DT service thresholds retain their legacy units. */
	if (task <= rule->light_threshold && rule->light.count)
		cpu = ems_native_service_masks(model, sd, p, prev, task, accounted, &rule->light);
	else if (task >= rule->heavy_threshold && rule->heavy.count)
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
	unsigned int i;

	if (!model->nr_band_stages || !schedtune_process_band(p))
		return -1;
	for (i = 0; i < model->nr_band_stages; i++) {
		const struct ems_band_stage *stage = &model->band_stages[i];
		int cpu;

		if (!ems_band_stage_available(stage, sd))
			continue;
		cpu = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
					     EMS_PICK_BAND, 0, &stage->cpus);
		if (cpu >= 0 && ems_band_stage_available(stage, sd))
			return cpu;
	}
#endif
	return -1;
}

static int ems_native_energy(struct sched_domain *sd, struct task_struct *p,
			      int prev, unsigned int task)
{
	struct ems_placement_result result = {};

	if (!task || !sched_feat(ENERGY_AWARE) || ems_domain_busy(sd) ||
	    READ_ONCE(cpu_rq(prev)->rd->overutilized))
		return -1;
	ems_select_placement(sd, p, prev, &result);
	if (sd == rcu_dereference(per_cpu(sd_ea, prev)) && !ems_domain_busy(sd) &&
	    ems_placement_valid(sd, p, prev, &result))
		return result.cpu;
	return -1;
}

static int ems_native_select(struct task_struct *p, int prev, bool sync,
			     struct sched_domain *sd, const struct ems_model *model,
			     const char **policy)
{
	int source = task_cpu(p), target = -1;
	unsigned int task = ems_task_util(p);
	const struct ems_group *group = ems_group_for_cpu(model, source);
	unsigned int known_task = ems_task_util_group(group, p, task);
	struct ems_native_limits limits;
	bool accounted = READ_ONCE(p->se.avg.last_update_time) && cpu_active(source);
	long boost = schedtune_task_boost(p);
	int pref = 0;
	bool idle = false;
	bool efficiency = boost < 0 || sched_feat(EMS_NATIVE_EFF);

	if (accounted && ems_cpu_throttled(p, source))
		return -1;

#ifdef CONFIG_CGROUP_SCHEDTUNE
	pref = schedtune_prefer_perf(p);
	idle = schedtune_prefer_idle(p) > 0;
#endif
	if (pref > 0 && model->nr_services) {
		target = ems_native_service(model, sd, p, prev, task, accounted, pref);
		if (target >= 0) {
			*policy = "service";
			return target;
		}
	}

	/* Ontime promotion takes priority over preferences on ordinary wakes. */
	if (group && cpu_active(source) && ems_native_read_limits(group, source, &limits) &&
	    ems_ontime_promote(ems_task_runnable_group(group, p), limits.ceiling, model->ontime_up_pct) &&
	    ems_native_limits_valid(group, source, &limits))
		target = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
					     EMS_PICK_PROMOTE,
						     ems_task_capacity(group, p, ems_max_capacity(group)), NULL);
	if (target >= 0) {
		*policy = "ontime";
		return target;
	}

	if (pref > 0) {
		target = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
					     EMS_PICK_PERFORMANCE, 0, NULL);
		if (target >= 0) {
			*policy = "performance";
			return target;
		}
	}

	target = ems_native_band(model, sd, p, prev, task, accounted);
	if (target >= 0) {
		*policy = "band";
		return target;
	}

	if (pref <= 0 && (boost > 0 || global_boost())) {
		target = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
					     EMS_PICK_PERFORMANCE, 0, NULL);
		if (target >= 0) {
			*policy = "performance";
			return target;
		}
	}

	if (sync && READ_ONCE(sysctl_sched_sync_hint_enable)) {
		int cpu = smp_processor_id();
		const struct root_domain *rd = READ_ONCE(cpu_rq(prev)->rd);

		if (cpu_active(cpu) && cpu_online(cpu) && ems_cpu_eligible(p, sd, rd, cpu)) {
			*policy = "sync";
			return cpu;
		}
	}

	/* The donor's efficiency mode precedes prefer-idle. Reuse CAL costs. */
	if (efficiency) {
		target = ems_native_energy(sd, p, prev, known_task);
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
		target = ems_native_energy(sd, p, prev, known_task);
		if (target >= 0) {
			*policy = "energy";
			return target;
		}
	}

	/* Last resort on known demand; generic fair handles unknown/no-fit. */
	if (!known_task)
		return -1;
	target = ems_native_pick_cpu(model, sd, p, prev, task, accounted,
				     EMS_PICK_SPARE, 0, NULL);
	if (target >= 0)
		*policy = "spare";
	return target;
}

int ems_native_wakeup(struct task_struct *p, int prev, bool sync)
{
	const struct ems_model *model = ems_model_get();
	struct sched_domain *sd;
	const char *policy = "generic_fallback";
	int cpu = -1;

	rcu_read_lock();
	sd = rcu_dereference(per_cpu(sd_ea, prev));
	if (sd && model)
		cpu = ems_native_select(p, prev, sync, sd, model, &policy);
	if (cpu >= 0 &&
	    (sd != rcu_dereference(per_cpu(sd_ea, prev)) ||
	     !cpu_active(cpu) || !cpu_online(cpu) ||
	     READ_ONCE(cpu_rq(cpu)->rd) != READ_ONCE(cpu_rq(prev)->rd) ||
	     !cpumask_test_cpu(cpu, tsk_cpus_allowed(p)))) {
		cpu = -1;
		policy = "generic_fallback";
	}
	rcu_read_unlock();
	trace_ems_native_wake(p->pid, prev, cpu, policy);
	return cpu;
}

/* Called only for optional fair balancing with the source rq already locked. */
bool ems_native_can_migrate(struct task_struct *p, int src, int dst)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_group *from, *to;
	struct rq *rq = cpu_rq(src);
	unsigned int task = ems_task_util(p);

	if (!model)
		return true;
	from = ems_group_for_cpu(model, src);
	to = ems_group_for_cpu(model, dst);
	if (!from || !to || from == to || ems_max_capacity(from) <= ems_max_capacity(to))
		return true;
#ifdef CONFIG_CGROUP_SCHEDTUNE
	if (schedtune_prefer_perf(p) > 0)
		return false;
#endif
	/*
	 * The source lock covers the queued task and source count. Use cached
	 * rq capacity here: an OPP search for every detach candidate would
	 * grow the IRQ-off scanning cost. A missing policy is not a veto.
	 */
	if (!ems_policy_range(src) || !ems_policy_range(dst))
		return true;
	if (ems_group_calibrated(from)) {
		unsigned long src_cap = READ_ONCE(rq->cpu_capacity);
		unsigned long dst_cap = READ_ONCE(cpu_rq(dst)->cpu_capacity);
		unsigned long util = ems_cfs_util(from, src, p, task, false,
						  ems_max_capacity(from));

		src_cap = div_u64((u64)src_cap * ems_max_capacity(from), ems_legacy_capacity(from));
		dst_cap = div_u64((u64)dst_cap * ems_max_capacity(to), ems_legacy_capacity(to));
		return ems_ontime_allow_demote_between(ems_task_util_group(from, p, task),
						      ems_task_util_group(to, p, task), dst_cap,
						      model->ontime_down_pct, rq->cfs.h_nr_running,
						      util, src_cap);
	}
	return ems_ontime_allow_demote(task, READ_ONCE(cpu_rq(dst)->cpu_capacity),
				       model->ontime_down_pct, rq->cfs.h_nr_running,
				       READ_ONCE(rq->cfs.avg.util_avg),
				       READ_ONCE(rq->cpu_capacity));
}
