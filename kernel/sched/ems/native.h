/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_NATIVE_H
#define _SCHED_EMS_NATIVE_H

#ifdef CONFIG_SCHED_EMS_USS_SSE
#include "class.h"
#endif

enum ems_misfit_result {
	EMS_MISFIT_UNKNOWN,
	EMS_MISFIT_NO,
	EMS_MISFIT_YES,
};

/* CFS detaches a batch before publishing any of it at the destination. */
struct ems_migration_load {
	unsigned int util;
#ifdef CONFIG_SCHED_EMS_USS_SSE
	struct ems_class_util classes;
#endif
};

#if defined(CONFIG_SCHED_EMS)
#include <linux/sched/sysctl.h>
#include "model.h"

static inline bool ems_native_enabled(void)
{
#ifdef CONFIG_SCHED_WALT
	if (!READ_ONCE(walt_disabled) &&
	    (READ_ONCE(sysctl_sched_use_walt_cpu_util) ||
	     READ_ONCE(sysctl_sched_use_walt_task_util)))
		return false;
#endif
	return sched_feat(EMS_NATIVE) && ems_model_get();
}

int ems_native_wakeup(struct task_struct *p, int prev_cpu, bool sync);
unsigned int ems_native_epoch(void);
void ems_native_advance_epoch(void);
int ems_native_ontime_cpu(struct task_struct *p, int src, int dst);
bool ems_native_can_migrate(struct task_struct *p, int src, int dst,
			    bool misfit_push, const struct ems_migration_load *pending);
enum ems_misfit_result ems_native_misfit(struct task_struct *p, int src, int dst);
#else
static inline bool ems_native_enabled(void) { return false; }
static inline unsigned int ems_native_epoch(void) { return 0; }
static inline int ems_native_wakeup(struct task_struct *p, int prev_cpu, bool sync)
{
	return -1;
}
static inline bool ems_native_can_migrate(struct task_struct *p, int src, int dst,
			    bool misfit_push, const struct ems_migration_load *pending)
{
	return true;
}
static inline enum ems_misfit_result ems_native_misfit(struct task_struct *p, int src, int dst)
{
	return EMS_MISFIT_UNKNOWN;
}
#endif

#endif
