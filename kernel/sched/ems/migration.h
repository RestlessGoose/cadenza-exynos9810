/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_MIGRATION_H
#define _SCHED_EMS_MIGRATION_H

struct sched_domain;
struct task_struct;

void ems_observe_active_balance(struct sched_domain *sd, struct task_struct *p,
				int src_cpu, int dst_cpu);

#endif
