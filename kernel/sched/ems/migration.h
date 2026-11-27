/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_MIGRATION_H
#define _SCHED_EMS_MIGRATION_H

struct sched_domain;
struct task_struct;

enum ems_balance_request {
	EMS_BALANCE_CURRENT_PINNED,
	EMS_BALANCE_PENDING,
	EMS_BALANCE_QUEUED,
	EMS_BALANCE_QUEUE_FAILED,
};

enum ems_balance_stop {
	EMS_BALANCE_STOP_INVALID,
	EMS_BALANCE_STOP_NO_RUNNABLE,
	EMS_BALANCE_STOP_NO_DOMAIN,
	EMS_BALANCE_STOP_NO_CANDIDATE,
	EMS_BALANCE_STOP_DETACHED,
};

struct ems_balance_pressure {
	unsigned int src_util, dst_util;
	unsigned int src_capacity, dst_capacity;
	unsigned int src_orig, dst_orig;
	unsigned int src_cfs_running;
	bool src_active, dst_active, src_misfit, root_overutilized;
};

void ems_observe_active_balance(struct sched_domain *sd, struct task_struct *p,
				int src_cpu, int dst_cpu);
void ems_observe_balance_initiation(struct sched_domain *sd, int src, int dst,
				    int target, enum cpu_idle_type idle,
				    int group_type, unsigned int group_running,
				    enum active_balance_reason reason,
				    enum ems_balance_request outcome);
void ems_observe_balance_stop(int src, int dst, enum ems_balance_stop outcome,
			      pid_t pid);

#endif
