// SPDX-License-Identifier: GPL-2.0
/*
 * Domain-scoped LBT inspired by N975F 4.14.113
 * kernel/sched/{fair.c,ems/load_balance.c}. Cadenza's masks may be
 * reduced while retrying pinned tasks, so only complete scans clear.
 */
#include "../sched.h"
#include "native-policy.h"
#include "pressure.h"

static struct sched_domain_shared *ems_pressure_shared(struct sched_domain *sd)
{
	return sd && !(sd->flags & SD_OVERLAP) ? sd->shared : NULL;
}

u64 ems_pressure_snapshot(struct sched_domain *sd)
{
	struct sched_domain_shared *shared = ems_pressure_shared(sd);

	return shared ? atomic64_read_acquire(&shared->ems_pressure_events) : 0;
}

bool ems_domain_busy(struct sched_domain *sd)
{
	struct sched_domain_shared *shared = ems_pressure_shared(sd);
	u64 scanned;

	if (!shared)
		return false;

	scanned = atomic64_read_acquire(&shared->ems_pressure_scanned);
	return scanned != atomic64_read(&shared->ems_pressure_events);
}

void ems_pressure_scan(struct sched_domain *sd, u64 token, bool busy, bool complete)
{
	struct sched_domain_shared *shared = ems_pressure_shared(sd);

	if (!shared)
		return;

	if (busy) {
		atomic64_inc_return(&shared->ems_pressure_events);
	} else if (complete) {
		/*
		 * Acknowledge only events observed before sampling the CPUs.
		 * A positive update during the scan remains pending. Concurrent
		 * scans can also leave an older acknowledgement, which
		 * conservatively keeps balancing available until a later scan.
		 */
		atomic64_set_release(&shared->ems_pressure_scanned, token);
	}
}

void ems_pressure_update_cpu(struct rq *rq)
{
	unsigned int cpu = cpu_of(rq);
	unsigned long util = cpu_util(cpu);
	unsigned long orig = capacity_orig_of(cpu), fair = capacity_of(cpu);
	struct sched_domain *sd;

	if (!cpu_active(cpu))
		return;
	rcu_read_lock();
	for_each_domain(cpu, sd) {
		bool local = cpumask_subset(sched_domain_span(sd), cpu_coregroup_mask(cpu));

		if (ems_lbt_pressure(util, orig, fair, local))
			ems_pressure_scan(sd, 0, true, false);
	}
	rcu_read_unlock();
}
