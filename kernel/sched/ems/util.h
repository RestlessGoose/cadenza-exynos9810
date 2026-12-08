/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_UTIL_H
#define _SCHED_EMS_UTIL_H

#include "energy.h"
#include <linux/pm_qos.h>
#include <linux/exynos_sched_boost.h>
#include <soc/samsung/cadenza-power-envelope.h>
#include "native-policy.h"
#include "../tune.h"
#include "../util_est.h"

/*
 * Keep one CFS accounting owner. This is the single-signal counterpart of
 * N975F OSRC 4.14.113 ems/multi_load.c: ml_task_util(), ml_cpu_util_wake().
 * Wake readers subtract the attached task only from its accounting rq.
 * Generic CFS still owns PELT ageing and migration of the actual entity.
 */
static inline unsigned long ems_remove_util(unsigned long total, unsigned long task)
{
	return total - min(total, task);
}

static inline unsigned int ems_task_util(struct task_struct *p)
{
	return min_t(unsigned long, READ_ONCE(p->se.avg.util_avg),
		     SCHED_CAPACITY_SCALE);
}

static inline unsigned int ems_wake_task_util(struct task_struct *p)
{
	return max(ems_task_util(p), task_util_est(p));
}

/*
 * Separate from running demand. Includes eligible CFS waiting time,
 * with the same clock, decay and frequency/capacity scaling as CFS.
 */
static inline unsigned int ems_task_runnable(struct task_struct *p)
{
	return min_t(unsigned int, READ_ONCE(p->se.avg.ems_runnable_avg),
		     SCHED_CAPACITY_SCALE);
}

static inline bool ems_cpu_throttled(struct task_struct *p, int cpu)
{
#ifdef CONFIG_CFS_BANDWIDTH
	return READ_ONCE(task_group(p)->cfs_rq[cpu]->throttle_count);
#else
	return false;
#endif
}

static inline bool ems_cpu_eligible(struct task_struct *p, struct sched_domain *sd,
			     const struct root_domain *rd, int cpu)
{
	return cpumask_test_cpu(cpu, tsk_cpus_allowed(p)) &&
	       cpumask_test_cpu(cpu, sched_domain_span(sd)) &&
	       READ_ONCE(cpu_rq(cpu)->rd) == rd &&
	       !ems_cpu_throttled(p, cpu);
}

struct ems_cpu_limits {
	struct ems_limit_sample sample;
	struct ems_state_range range;
};

static inline u64 ems_limit_policy(const struct ems_limit_sample *sample)
{
	return ((u64)sample->policy_max << 32) | sample->policy_min;
}

static inline void ems_sample_limits(const struct ems_group *group, int cpu,
				     struct ems_limit_sample *sample)
{
	u64 policy = ems_policy_range(cpu);

	*sample = (struct ems_limit_sample) {
		.cpu = cpu,
		.policy_min = (u32)policy,
		.policy_max = policy >> 32,
		.qos_min = pm_qos_request(group->qos_min_class),
		.qos_max = pm_qos_request(group->qos_max_class),
		.electrical_max = cadenza_pe_ceiling(cpu),
	};
}

static inline bool ems_limit_sample_valid(const struct ems_group *group, int cpu,
					  const struct ems_limit_sample *sample)
{
	return cpu_online(cpu) && ems_limit_policy(sample) == ems_policy_range(cpu) &&
	       sample->qos_min == pm_qos_request(group->qos_min_class) &&
	       sample->qos_max == pm_qos_request(group->qos_max_class) &&
	       sample->electrical_max == cadenza_pe_ceiling(cpu);
}

static inline bool ems_cpu_limits_valid(const struct ems_group *group, int cpu,
					const struct ems_cpu_limits *limits)
{
	return ems_limit_sample_valid(group, cpu, &limits->sample);
}

static inline bool ems_read_cpu_limits(const struct ems_group *group, int cpu,
				       struct ems_cpu_limits *limits)
{
	ems_sample_limits(group, cpu, &limits->sample);
	return ems_group_range(group, &limits->sample, &limits->range) == EMS_LIMIT_OK &&
	       ems_cpu_limits_valid(group, cpu, limits);
}

static inline bool ems_sample_range(const struct ems_group *group, int cpu,
				    struct ems_state_range *range)
{
	struct ems_cpu_limits limits;

	if (!ems_read_cpu_limits(group, cpu, &limits))
		return false;
	*range = limits.range;
	return true;
}

#ifdef CONFIG_SCHED_EMS_USS_SSE
#include "pelt.h"

static inline unsigned int ems_opp_uss_util(const struct ems_group *group,
					    const struct ems_state_range *range,
					    struct ems_class_util util)
{
	const unsigned int *cap = group->opps[range->last].class_capacity;

	return ems_uss_util_ceil(util, cap);
}


static inline struct ems_class_util ems_read_class_util(const struct ems_pelt_avg *avg)
{
	u64 pair = READ_ONCE(avg->avg);

	return (struct ems_class_util) { .value = {
		[EMS_USS] = ems_pelt_uss(pair), [EMS_SSE] = ems_pelt_sse(pair),
	} };
}

static inline struct ems_class_util
ems_cfs_class_util(int cpu, const struct ems_class_util *attached)
{
	struct ems_class_util util = ems_read_class_util(&cpu_rq(cpu)->cfs.avg.ems_running);

	if (attached) {
		util.value[EMS_USS] = ems_remove_util(util.value[EMS_USS], attached->value[EMS_USS]);
		util.value[EMS_SSE] = ems_remove_util(util.value[EMS_SSE], attached->value[EMS_SSE]);
	}
	return util;
}
/* Compare total work in reference USS units and keep one coherent class mix. */
static inline struct ems_class_util
ems_class_demand_max(const struct ems_group *group, struct ems_class_util measured,
		     struct ems_class_util estimated)
{
	const unsigned int *cap = group->class_max;
	u64 actual = (u64)measured.value[EMS_USS] * cap[EMS_SSE] +
		     (u64)measured.value[EMS_SSE] * cap[EMS_USS];
	u64 prediction = (u64)estimated.value[EMS_USS] * cap[EMS_SSE] +
			 (u64)estimated.value[EMS_SSE] * cap[EMS_USS];

	return prediction > actual ? estimated : measured;
}

static inline struct ems_class_util
ems_task_class_demand(const struct ems_group *group, struct task_struct *p)
{
	struct ems_class_util measured = ems_read_class_util(&p->se.avg.ems_running);
	struct ems_class_util estimated = {};

	if (!sched_feat(UTIL_EST) || !ems_group_calibrated(group))
		return measured;
	estimated.value[READ_ONCE(p->se.ems_class)] =
		task_util_est_value(READ_ONCE(p->se.class_util_est));
	return ems_class_demand_max(group, measured, estimated);
}

static inline struct ems_class_util
ems_cfs_class_demand(const struct ems_group *group, int cpu, struct task_struct *p)
{
	struct ems_class_util actual, attached, estimated;
	const struct ems_class_util *remove = NULL;
	u64 pair;

	if (p) {
		attached = ems_read_class_util(&p->se.avg.ems_running);
		remove = &attached;
	}
	actual = ems_cfs_class_util(cpu, remove);
	if (!sched_feat(UTIL_EST))
		return actual;

	pair = READ_ONCE(cpu_rq(cpu)->cfs.class_util_est);
	estimated = (struct ems_class_util) { .value = {
		[EMS_USS] = ems_pelt_uss(pair), [EMS_SSE] = ems_pelt_sse(pair),
	} };
	if (p) {
		unsigned int class = READ_ONCE(p->se.ems_class);

		estimated.value[class] = ems_remove_util(estimated.value[class],
					      READ_ONCE(p->se.util_est_enqueued) >> 16);
	}
	return ems_class_demand_max(group, actual, estimated);
}
#endif

static inline unsigned int ems_task_runnable_group(const struct ems_group *group,
						   const struct ems_state_range *range,
						   struct task_struct *p)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group)) {
		struct ems_class_util util = ems_read_class_util(&p->se.avg.ems_runnable);

		return range ? ems_opp_uss_util(group, range, util) :
			       ems_uss_util_ceil(util, group->class_max);
	}
#endif
	return ems_task_runnable(p);
}

static inline unsigned int ems_task_class(const struct ems_group *group,
					  const struct task_struct *p)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group))
		return READ_ONCE(p->se.ems_class);
#endif
	return EMS_USS;
}

static inline unsigned int ems_service_demand(const struct ems_group *group,
					      struct task_struct *p, unsigned int legacy)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group)) {
		struct ems_class_util util = ems_task_class_demand(group, p);

		if (ems_task_class(group, p) == EMS_SSE)
			return util.value[EMS_SSE] +
			       DIV_ROUND_UP_ULL((u64)util.value[EMS_USS] * group->class_max[EMS_SSE],
						group->class_max[EMS_USS]);
		return ems_uss_util_ceil(util, group->class_max);
	}
#endif
	return legacy;
}

/* Express a USS capacity or reservation budget in the task's class units. */
static inline unsigned int ems_capacity_for_class(const struct ems_group *group,
						  const struct ems_opp *opp,
						  enum ems_exec_class class,
						  unsigned int capacity)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (class == EMS_SSE && ems_group_calibrated(group)) {
		const unsigned int *caps = opp ? opp->class_capacity : group->class_max;

		return div_u64((u64)capacity * caps[EMS_SSE], caps[EMS_USS]);
	}
#endif
	return capacity;
}

static inline unsigned int ems_task_capacity(const struct ems_group *group,
					      struct task_struct *p,
					      const struct ems_state_range *range,
					      unsigned int capacity)
{
	return ems_capacity_for_class(group, range ? &group->opps[range->last] : NULL,
				      ems_task_class(group, p), capacity);
}

static inline unsigned int ems_legacy_demand(const struct ems_group *group,
					     unsigned long util)
{
	unsigned int legacy = ems_legacy_capacity(group);

	return ems_convert_demand(util, legacy, ems_max_capacity(group));
}

struct ems_cpu_budget {
	unsigned int rt, dl, fair;
};

/*
 * ARM64's generic RT PELT combines applied/policy-max frequency scaling
 * with policy-max/reference CPU scaling. Convert its reference demand once.
 * DL avg_bw is Q20 system bandwidth. Account both against the reachable OPP
 * without reusing the already reduced generic rq capacity.
 */
static inline struct ems_cpu_budget
ems_cpu_budget(const struct ems_group *group, struct rq *rq,
	       const struct ems_state_range *range, unsigned long remove_rt)
{
	unsigned long rt = READ_ONCE(rq->rt.avg.util_avg);
	s64 bw = READ_ONCE(rq->dl.avg_bw);
	struct ems_cpu_budget budget = {
		.rt = ems_legacy_demand(group, ems_remove_util(rt, remove_rt)),
		.dl = ems_legacy_demand(group, ems_dl_util(bw)),
	};

	budget.fair = ems_available_capacity(range->ceiling, budget.rt, budget.dl);
	return budget;
}

enum ems_ontime_action {
	EMS_ONTIME_NONE,
	EMS_ONTIME_LOCAL,
	EMS_ONTIME_PROMOTE,
};

static inline enum ems_ontime_action
ems_ontime_action(const struct ems_model *model, const struct ems_group *group,
		  const struct ems_state_range *range, struct task_struct *p, bool active)
{
	unsigned int runnable, class, reference;

	if (!schedtune_ontime_enabled(p) || group->ontime.mode == EMS_ONTIME_DISABLED)
		return EMS_ONTIME_NONE;
	if (active && (global_boost() || schedtune_prefer_perf(p) > 0))
		return EMS_ONTIME_PROMOTE;
	if (group->ontime.mode == EMS_ONTIME_DEFAULT)
		return ems_ontime_promote(ems_task_runnable_group(group, range, p),
					  range->ceiling, model->ontime_up_pct) ?
			EMS_ONTIME_PROMOTE : EMS_ONTIME_NONE;

	class = ems_task_class(group, p);
	runnable = ems_task_runnable_group(group, NULL, p);
	/* Both sides are in reference USS units. The ratio is ABI-specific. */
	reference = ems_max_capacity(group);
	if (ems_ontime_boundary(runnable, reference, group->ontime.upper[class]))
		return EMS_ONTIME_PROMOTE;
	if (ems_ontime_boundary(runnable, reference, group->ontime.lower[class]))
		return EMS_ONTIME_LOCAL;
	return EMS_ONTIME_NONE;
}

static inline unsigned int ems_reachable_task_util(const struct ems_group *group,
						   const struct ems_state_range *range,
						   struct task_struct *p, unsigned int legacy)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group))
		return ems_opp_uss_util(group, range, ems_read_class_util(&p->se.avg.ems_running));
#endif
	return legacy;
}

static inline unsigned long ems_cfs_util(const struct ems_group *group, int cpu,
					 struct task_struct *p,
				 unsigned int task_util, bool accounted,
				 const struct ems_state_range *range)
{
	unsigned long fair;

#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group)) {
		struct ems_class_util task, util;
		const struct ems_class_util *attached = NULL;

		if (accounted && cpu == task_cpu(p)) {
			task = ems_read_class_util(&p->se.avg.ems_running);
			attached = &task;
		}
		util = ems_cfs_class_util(cpu, attached);
		return min(range ? ems_opp_uss_util(group, range, util) :
				   ems_uss_util(util, group->class_max),
			   ems_max_capacity(group));
	}
#endif
	fair = READ_ONCE(cpu_rq(cpu)->cfs.avg.util_avg);

	if (accounted && cpu == task_cpu(p))
		fair = ems_remove_util(fair, task_util);
	return min_t(unsigned long, fair, ems_max_capacity(group));
}

static inline unsigned long
ems_wake_cfs_util(const struct ems_group *group, int cpu, struct task_struct *attached,
		  const struct ems_state_range *range)
{
	unsigned long measured;

#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group))
		return min(ems_opp_uss_util(group, range,
					   ems_cfs_class_demand(group, cpu, attached)),
			   ems_max_capacity(group));
#endif
	measured = READ_ONCE(cpu_rq(cpu)->cfs.avg.util_avg);
	if (attached)
		measured = ems_remove_util(measured, ems_task_util(attached));
	return min_t(unsigned long, max(measured, cfs_util_est(cpu_rq(cpu), attached)),
		     ems_max_capacity(group));
}

static inline unsigned int
ems_reachable_wake_util(const struct ems_group *group, const struct ems_state_range *range,
		       struct task_struct *p)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group))
		return ems_opp_uss_util(group, range, ems_task_class_demand(group, p));
#endif
	return ems_wake_task_util(p);
}

#endif
