/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_UTIL_H
#define _SCHED_EMS_UTIL_H

#include "energy.h"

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

/* cpu_capacity is already reduced for RT/DL. Scale its remaining fraction
 * to the fresh ceiling, then compare it with CFS demand alone.
 */
static inline unsigned int ems_fair_capacity(struct rq *rq, unsigned int ceiling)
{
	unsigned long orig = READ_ONCE(rq->cpu_capacity_orig);
	unsigned long fair = READ_ONCE(rq->cpu_capacity);

	return ems_scale_fair_capacity(orig, fair, ceiling);
}

#ifdef CONFIG_SCHED_EMS_USS_SSE
#include "pelt.h"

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
		return ems_uss_util(ems_read_class_util(&p->se.avg.ems_running), group->class_max);
#endif
	return legacy;
}

static inline unsigned int ems_task_runnable_group(const struct ems_group *group,
						   struct task_struct *p)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group))
		return ems_uss_util(ems_read_class_util(&p->se.avg.ems_runnable), group->class_max);
#endif
	return ems_task_runnable(p);
}

static inline unsigned int ems_task_capacity(const struct ems_group *group,
					      struct task_struct *p,
					      unsigned int capacity)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group) && READ_ONCE(p->se.ems_class) == EMS_SSE)
		return div_u64((u64)capacity * group->class_max[EMS_SSE],
			       group->class_max[EMS_USS]);
#endif
	return capacity;
}

/* RT is still a generic USS-equivalent demand. Translate the legacy scale once. */
static inline unsigned long ems_rt_util_group(const struct ems_group *group, struct rq *rq)
{
	unsigned long rt = READ_ONCE(rq->rt.avg.util_avg);

	if (ems_group_calibrated(group))
		rt = div_u64((u64)rt * ems_max_capacity(group), ems_legacy_capacity(group));
	return rt;
}

static inline unsigned long ems_cfs_util(const struct ems_group *group, int cpu,
					 struct task_struct *p,
				 unsigned int task_util, bool accounted,
				 unsigned int original)
{
	unsigned long fair;

#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group)) {
		struct ems_class_util task;
		const struct ems_class_util *attached = NULL;

		if (accounted && cpu == task_cpu(p)) {
			task = ems_read_class_util(&p->se.avg.ems_running);
			attached = &task;
		}
		return min(ems_uss_util(ems_cfs_class_util(cpu, attached), group->class_max),
			   original);
	}
#endif
	fair = READ_ONCE(cpu_rq(cpu)->cfs.avg.util_avg);

	if (accounted && cpu == task_cpu(p))
		fair = ems_remove_util(fair, task_util);
	return min_t(unsigned long, fair, original);
}

#endif
