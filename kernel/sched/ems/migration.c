// SPDX-License-Identifier: GPL-2.0
/*
 * Observe the generic stopper's selected task. The destination coverage
 * check is inspired by N975F OSRC 4.14.113, kernel/sched/ems/ontime.c,
 * ontime_select_target_cpu(). Here cover CFS plus RT at the live OPP
 * ceiling and reserve RT/DL capacity using Cadenza's existing scale.
 */
#include <linux/pm_qos.h>
#include <linux/ehmp.h>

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

enum ems_balance_assessment {
	EMS_BALANCE_UNAVAILABLE,
	EMS_BALANCE_COVERED,
	EMS_BALANCE_TASK_ABOVE_CEILING,
	EMS_BALANCE_TASK_NO_FAIR_SPARE,
	EMS_BALANCE_IDLE_HISTORY,
	EMS_BALANCE_BUSY_COVERAGE,
};

enum ems_balance_relief {
	EMS_BALANCE_RELIEF_UNAVAILABLE,
	EMS_BALANCE_RELIEF_NOT_SEEN,
	EMS_BALANCE_RELIEF_POSSIBLE,
};

struct ems_balance_sample {
	enum ems_balance_reason reason;
	enum ems_balance_assessment assessment;
	enum ems_balance_relief relief;
	unsigned long task_util, dst_cfs, dst_rt;
	unsigned long dst_orig, dst_effective, src_cfs;
	unsigned int ceiling, fair_capacity, src_fair_capacity, src_cfs_running;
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
ems_balance_fit(struct ems_balance_sample *sample)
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

	/* Preserve the original strict spare-capacity tests and trace reasons. */
	if (task > ceiling)
		sample->assessment = EMS_BALANCE_TASK_ABOVE_CEILING;
	else if (task >= fair)
		sample->assessment = EMS_BALANCE_TASK_NO_FAIR_SPARE;
	else if (cfs >= fair - task || rt >= ceiling - task ||
		 cfs >= ceiling - task - rt)
		sample->assessment = sample->dst_idle ?
			EMS_BALANCE_IDLE_HISTORY : EMS_BALANCE_BUSY_COVERAGE;
	else {
		sample->assessment = EMS_BALANCE_COVERED;
		return EMS_BALANCE_FITS;
	}

	return EMS_BALANCE_NO_FIT;
}

/* A descriptive signal, independent of the destination's aggregate coverage. */
static enum ems_balance_relief
ems_balance_relief(const struct ems_balance_sample *sample)
{
	if (!sample->src_fair_capacity)
		return EMS_BALANCE_RELIEF_UNAVAILABLE;
	if (sample->src_cfs_running > 1 &&
	    sample->src_cfs >= sample->src_fair_capacity &&
	    sample->fair_capacity > sample->src_fair_capacity &&
	    sample->task_util < sample->fair_capacity)
		return EMS_BALANCE_RELIEF_POSSIBLE;
	return EMS_BALANCE_RELIEF_NOT_SEEN;
}

static const struct ems_group *ems_balance_group(const struct ems_model *model,
						 int cpu)
{
	unsigned int i;

	for (i = 0; i < model->nr_groups; i++)
		if (cpumask_test_cpu(cpu, &model->groups[i].possible_cpus))
			return &model->groups[i];
	return NULL;
}

static void ems_balance_read_limits(const struct ems_group *group, int cpu,
				    struct ems_limit_sample *limits)
{
	u64 policy = ems_policy_range(cpu);

	*limits = (struct ems_limit_sample) {
		.policy_min = (u32)policy,
		.policy_max = policy >> 32,
		.qos_min = pm_qos_request(group->qos_min_class),
		.qos_max = pm_qos_request(group->qos_max_class),
	};
}

static bool ems_balance_limits_changed(const struct ems_group *group, int cpu,
				       const struct ems_limit_sample *limits)
{
	struct ems_limit_sample now;

	ems_balance_read_limits(group, cpu, &now);
	return now.policy_min != limits->policy_min || now.policy_max != limits->policy_max ||
	       now.qos_min != limits->qos_min || now.qos_max != limits->qos_max;
}

static void ems_sample_balance_source(const struct ems_model *model,
				      struct rq *src,
				      struct ems_balance_sample *sample)
{
	int cpu = cpu_of(src);
	const struct ems_group *group = ems_balance_group(model, cpu);
	struct ems_limit_sample limits;
	struct ems_state_range range;

	sample->src_cfs = src->cfs.avg.util_avg;
	sample->src_cfs_running = src->cfs.h_nr_running;
	if (!group)
		return;

	ems_balance_read_limits(group, cpu, &limits);
	if (ems_group_range(group, &limits, &range) != EMS_LIMIT_OK ||
	    ems_balance_limits_changed(group, cpu, &limits))
		return;

	sample->src_fair_capacity = ems_scale_fair_capacity(
		READ_ONCE(src->cpu_capacity_orig), READ_ONCE(src->cpu_capacity),
		range.ceiling);
	sample->relief = ems_balance_relief(sample);
}

static void ems_sample_balance(struct sched_domain *sd, struct task_struct *p,
			       struct rq *src, struct rq *dst,
			       struct ems_balance_sample *sample)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_group *group;
	struct ems_limit_sample limits;
	struct ems_state_range range;
	int cpu = cpu_of(dst);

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

	group = ems_balance_group(model, cpu);
	if (!group)
		return;
	sample->same_group = cpumask_test_cpu(cpu_of(src), &group->possible_cpus);

	ems_balance_read_limits(group, cpu, &limits);
	sample->reason = EMS_BALANCE_NO_LIMITS;
	if (ems_group_range(group, &limits, &range) == EMS_LIMIT_OK) {
		sample->ceiling = range.ceiling;
		sample->dst_orig = READ_ONCE(dst->cpu_capacity_orig);
		sample->dst_effective = READ_ONCE(dst->cpu_capacity);
		sample->fair_capacity = ems_scale_fair_capacity(
			sample->dst_orig, sample->dst_effective, range.ceiling);
		/* The task is on src, so its utilization is added only at dst. */
		sample->dst_cfs = READ_ONCE(dst->cfs.avg.util_avg);
		sample->dst_rt = READ_ONCE(dst->rt.avg.util_avg);
		sample->reason = ems_balance_fit(sample);
		if (sample->reason == EMS_BALANCE_FITS || sample->reason == EMS_BALANCE_NO_FIT)
			ems_sample_balance_source(model, src, sample);
	}

	sample->eligible = ems_balance_eligible(sd, p, src, dst);
	if (!sample->eligible || ems_balance_limits_changed(group, cpu, &limits)) {
		sample->reason = EMS_BALANCE_CHANGED;
		sample->assessment = EMS_BALANCE_UNAVAILABLE;
		sample->relief = EMS_BALANCE_RELIEF_UNAVAILABLE;
	}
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

void ems_observe_balance_initiation(struct sched_domain *sd, int src, int dst,
				    int target, enum cpu_idle_type idle,
				    int group_type, unsigned int group_running,
				    enum active_balance_reason reason,
				    enum ems_balance_request outcome)
{
	struct rq *src_rq = cpu_rq(src);
	struct rq *dst_rq = cpu_rq(dst);
	struct root_domain *rd;
	struct ems_balance_pressure sample;

	if (!trace_ems_balance_initiate_enabled())
		return;

	/* The initiating domain is still RCU protected, but the rqs may change. */
	rd = READ_ONCE(dst_rq->rd);
	sample = (struct ems_balance_pressure) {
		.src_util = cpu_util(src),
		.dst_util = cpu_util(dst),
		.src_capacity = READ_ONCE(src_rq->cpu_capacity),
		.dst_capacity = READ_ONCE(dst_rq->cpu_capacity),
		.src_orig = READ_ONCE(src_rq->cpu_capacity_orig),
		.dst_orig = READ_ONCE(dst_rq->cpu_capacity_orig),
		.src_cfs_running = READ_ONCE(src_rq->cfs.h_nr_running),
		.src_active = cpu_active(src),
		.dst_active = cpu_active(dst),
		.src_misfit = READ_ONCE(src_rq->misfit_task),
		.root_overutilized = READ_ONCE(rd->overutilized),
	};
	trace_ems_balance_initiate(src, dst, target, sd->level, idle, group_type,
				  group_running, READ_ONCE(sd->nr_balance_failed),
				  reason, outcome, &sample);
}

void ems_observe_balance_stop(int src, int dst, enum ems_balance_stop outcome,
			      pid_t pid)
{
	trace_ems_balance_stop(src, dst, outcome, pid);
}
