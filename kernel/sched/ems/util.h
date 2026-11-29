/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_UTIL_H
#define _SCHED_EMS_UTIL_H

#include "energy.h"
#include <linux/pm_qos.h>
#include <linux/exynos_sched_boost.h>
#include "native-policy.h"
#include "../tune.h"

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
	u64 policy;
	int qos_min, qos_max;
	struct ems_state_range range;
};

static inline bool ems_cpu_limits_valid(const struct ems_group *group, int cpu,
					const struct ems_cpu_limits *limits)
{
	return limits->policy == ems_policy_range(cpu) &&
	       limits->qos_min == pm_qos_request(group->qos_min_class) &&
	       limits->qos_max == pm_qos_request(group->qos_max_class);
}

static inline bool ems_read_cpu_limits(const struct ems_group *group, int cpu,
				       struct ems_cpu_limits *limits)
{
	struct ems_limit_sample sample;

	limits->policy = ems_policy_range(cpu);
	limits->qos_min = pm_qos_request(group->qos_min_class);
	limits->qos_max = pm_qos_request(group->qos_max_class);
	sample = (struct ems_limit_sample) {
		.policy_min = (u32)limits->policy, .policy_max = limits->policy >> 32,
		.qos_min = limits->qos_min, .qos_max = limits->qos_max,
	};

	return ems_group_range(group, &sample, &limits->range) == EMS_LIMIT_OK &&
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
#endif

static inline unsigned int ems_task_util_group(const struct ems_group *group,
					       struct task_struct *p, unsigned int legacy)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group))
		return ems_uss_util_ceil(ems_read_class_util(&p->se.avg.ems_running),
					 group->class_max);
#endif
	return legacy;
}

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
		struct ems_class_util util = ems_read_class_util(&p->se.avg.ems_running);

		if (ems_task_class(group, p) == EMS_SSE)
			return util.value[EMS_SSE] +
			       DIV_ROUND_UP_ULL((u64)util.value[EMS_USS] * group->class_max[EMS_SSE],
						group->class_max[EMS_USS]);
		return ems_uss_util_ceil(util, group->class_max);
	}
#endif
	return legacy;
}

static inline unsigned int ems_task_capacity(const struct ems_group *group,
					      struct task_struct *p,
					      const struct ems_state_range *range,
					      unsigned int capacity)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group) && READ_ONCE(p->se.ems_class) == EMS_SSE) {
		const unsigned int *caps = range ? group->opps[range->last].class_capacity :
						    group->class_max;

		return div_u64((u64)capacity * caps[EMS_SSE], caps[EMS_USS]);
	}
#endif
	return capacity;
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
 * The OPP ceiling and RT PELT are both absolute demand units. DL avg_bw is
 * Q20 system bandwidth, converted to generic Q10 before model conversion.
 * Account each reservation once; cached generic rq capacity is independent.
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

	if (!schedtune_ontime_enabled(p) || (model->ontime_domains && !group->ontime.enabled))
		return EMS_ONTIME_NONE;
	if (active && (global_boost() || schedtune_prefer_perf(p) > 0))
		return EMS_ONTIME_PROMOTE;
	if (!model->ontime_domains)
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

#endif
