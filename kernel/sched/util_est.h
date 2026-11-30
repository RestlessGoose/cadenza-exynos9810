/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_UTIL_EST_H
#define _SCHED_UTIL_EST_H

#ifdef CONFIG_SMP
static inline unsigned int task_util_est_value(struct util_est est)
{
	return max(est.last, est.ewma);
}

static inline unsigned int task_util_est(struct task_struct *p)
{
	if (!sched_feat(UTIL_EST))
		return 0;

	return task_util_est_value(READ_ONCE(p->se.util_est));
}

/* If provided, p is serialized by the caller and belongs to rq. */
static inline unsigned long cfs_util_est(struct rq *rq, struct task_struct *p)
{
	unsigned int util, attached;

	if (!sched_feat(UTIL_EST))
		return 0;

	util = READ_ONCE(rq->cfs.util_est);
	attached = p ? READ_ONCE(p->se.util_est_enqueued) & U16_MAX : 0;
	return util - min(util, attached);
}
#else
static inline unsigned long cfs_util_est(struct rq *rq, struct task_struct *p)
{
	return 0;
}
#endif

#endif
