/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_PRAGMATICA_BUDGET_H
#define _SCHED_PRAGMATICA_BUDGET_H

#include <linux/types.h>

#define PRAGMATICA_HEADROOM_SCALE 1024

struct cpufreq_policy;

struct pragmatica_budget_sample {
	u64 steady_uw;
	unsigned int soc_headroom, chassis_headroom, epoch;
	unsigned int period_ms, full_pct, recovery_pct, generation, profile;
	bool ready, power_covered;
};

/* Q10 busy cores and shared-domain duty over the last modeled interval. */
struct pragmatica_budget_activity {
	unsigned int core, shared;
};

void pragmatica_thermal_activity(unsigned int cpu, unsigned int cpus,
				 struct pragmatica_budget_activity *activity);
void pragmatica_budget_update(const struct pragmatica_budget_sample *sample);
bool pragmatica_budget_active(struct cpufreq_policy *policy);
void pragmatica_budget_apply(struct cpufreq_policy *policy, unsigned int sustainable,
			     unsigned int ceiling, unsigned int epoch,
			     unsigned int profile, bool idle);

#endif
