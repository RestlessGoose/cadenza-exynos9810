// SPDX-License-Identifier: GPL-2.0
/*
 * Observe the generic stopper's selected task. The destination coverage
 * check is inspired by N975F OSRC 4.14.113, kernel/sched/ems/ontime.c,
 * ontime_select_target_cpu(). Here cover CFS plus RT at the live OPP
 * ceiling and reserve RT/DL capacity using Cadenza's existing scale.
 */
#include <linux/pm_qos.h>

#include "../sched.h"
#include "energy.h"
#include "migration.h"

enum ems_balance_reason {
	EMS_BALANCE_FITS,
	EMS_BALANCE_INELIGIBLE,
	EMS_BALANCE_NO_MODEL,
	EMS_BALANCE_NO_LIMITS,
	EMS_BALANCE_NO_CAPACITY,
	EMS_BALANCE_UNKNOWN_UTIL,
	EMS_BALANCE_NO_FIT,
	EMS_BALANCE_CHANGED,
};

struct ems_balance_sample {
	enum ems_balance_reason reason;
	unsigned long task_util, dst_cfs, dst_rt;
	unsigned int ceiling, fair_capacity;
	bool eligible, same_group, dst_idle, overutilized;
};

#define CREATE_TRACE_POINTS
#include <trace/events/ems_migration.h>

static bool ems_balance_eligible(struct sched_domain *sd, struct task_struct *p,
				struct rq *src, struct rq *dst)
{
	int cpu = cpu_of(dst);
	const struct root_domain *rd = READ_ONCE(src->rd);

	/* Generic can_migrate_task() has already checked task/group policy. */
	return task_on_rq_queued(p) && task_cpu(p) == cpu_of(src) &&
	       !task_running(src, p) && cpu_active(cpu_of(src)) &&
	       cpu_active(cpu) && cpu_online(cpu) &&
	       cpumask_test_cpu(cpu, tsk_cpus_allowed(p)) &&
	       cpumask_test_cpu(cpu, sched_domain_span(sd)) &&
	       cpumask_test_cpu(cpu_of(src), sched_domain_span(sd)) &&
	       rd == READ_ONCE(dst->rd);
}

static enum ems_balance_reason
ems_balance_fit(const struct ems_balance_sample *sample)
{
	unsigned long task = sample->task_util;
	unsigned long cfs = sample->dst_cfs;
	unsigned long rt = sample->dst_rt;
	unsigned int fair = sample->fair_capacity;
	unsigned int ceiling = sample->ceiling;

	if (!fair)
		return EMS_BALANCE_NO_CAPACITY;
	if (!task)
		return EMS_BALANCE_UNKNOWN_UTIL;

	/* Compare spare space to avoid overflow when adding remote samples. */
	if (cfs >= fair || task >= fair - cfs ||
	    rt >= ceiling || cfs >= ceiling - rt || task >= ceiling - rt - cfs)
		return EMS_BALANCE_NO_FIT;

	return EMS_BALANCE_FITS;
}

static void ems_sample_balance(struct sched_domain *sd, struct task_struct *p,
			       struct rq *src, struct rq *dst,
			       struct ems_balance_sample *sample)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_group *group = NULL;
	struct ems_limit_sample limits;
	struct ems_state_range range;
	int cpu = cpu_of(dst);
	unsigned int i;
	u64 policy;

	sample->eligible = ems_balance_eligible(sd, p, src, dst);
	if (!sample->eligible) {
		sample->reason = EMS_BALANCE_INELIGIBLE;
		return;
	}

	sample->task_util = READ_ONCE(p->se.avg.util_avg);
	sample->dst_idle = idle_cpu(cpu);
	/* RCU protects the root domain; the indicator is advisory. */
	sample->overutilized = READ_ONCE(src->rd->overutilized);
	sample->reason = EMS_BALANCE_NO_MODEL;
	if (!model)
		return;

	for (i = 0; i < model->nr_groups; i++)
		if (cpumask_test_cpu(cpu, &model->groups[i].possible_cpus)) {
			group = &model->groups[i];
			break;
		}
	if (!group)
		return;
	sample->same_group = cpumask_test_cpu(cpu_of(src), &group->possible_cpus);

	policy = ems_policy_range(cpu);
	limits = (struct ems_limit_sample) {
		.policy_min = (u32)policy,
		.policy_max = policy >> 32,
		.qos_min = pm_qos_request(group->qos_min_class),
		.qos_max = pm_qos_request(group->qos_max_class),
	};
	sample->reason = EMS_BALANCE_NO_LIMITS;
	if (ems_group_range(group, &limits, &range) == EMS_LIMIT_OK) {
		sample->ceiling = range.ceiling;
		sample->fair_capacity = ems_scale_fair_capacity(
			READ_ONCE(dst->cpu_capacity_orig),
			READ_ONCE(dst->cpu_capacity), range.ceiling);
		/* The task is on src, so its utilization is added only at dst. */
		sample->dst_cfs = READ_ONCE(dst->cfs.avg.util_avg);
		sample->dst_rt = READ_ONCE(dst->rt.avg.util_avg);
		sample->reason = ems_balance_fit(sample);
	}

	sample->eligible = ems_balance_eligible(sd, p, src, dst);
	if (!sample->eligible || ems_policy_range(cpu) != policy ||
	    pm_qos_request(group->qos_min_class) != limits.qos_min ||
	    pm_qos_request(group->qos_max_class) != limits.qos_max)
		sample->reason = EMS_BALANCE_CHANGED;
}

void ems_observe_active_balance(struct sched_domain *sd, struct task_struct *p,
				int src_cpu, int dst_cpu)
{
	struct ems_balance_sample sample = {};
	struct rq *src = cpu_rq(src_cpu);

	if (!trace_ems_balance_shadow_enabled())
		return;

	lockdep_assert_held(&src->lock);
	ems_sample_balance(sd, p, src, cpu_rq(dst_cpu), &sample);
	trace_ems_balance_shadow(p->pid, src_cpu, dst_cpu, sd->level, &sample);
}
