/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_CPUFREQ_PRAGMATICA_H
#define _SCHED_CPUFREQ_PRAGMATICA_H

#include <linux/types.h>

struct cpufreq_policy;
struct cpumask;
struct pragmatica_freq_table;
struct rq;

enum pragmatica_class {
	PRAGMATICA_NATIVE,
	PRAGMATICA_COMPAT,
	PRAGMATICA_NR_CLASSES,
};

struct pragmatica_domain {
	const struct cpumask *cpus;
	unsigned int reference_khz;
	unsigned int nr_classes;
	unsigned int reference_capacity[PRAGMATICA_NR_CLASSES];
	const void *provider_data;
};

struct pragmatica_opp {
	unsigned int capacity[PRAGMATICA_NR_CLASSES];
	/* Relative active costs in one provider's units. */
	u32 core[PRAGMATICA_NR_CLASSES];
	u32 shared;
};

struct pragmatica_workload {
	/* Running PELT history in the provider's class units. */
	unsigned long fair[PRAGMATICA_NR_CLASSES];
	unsigned int nr_classes;
	unsigned long rt;	/* Generic scheduler units */
};

struct pragmatica_provider {
	bool (*domain)(struct pragmatica_domain *domain);
	bool (*opp)(const struct pragmatica_domain *domain, unsigned int khz,
		    struct pragmatica_opp *opp);
	unsigned long (*fair_util)(struct rq *rq, unsigned long generic,
				   struct pragmatica_workload *workload);
};

struct pragmatica_demand {
	unsigned long peak_util, peak_capacity;
	/* Sum of per-CPU demand ratios in Q10. May exceed one CPU. */
	u64 total;
	bool deadline;
};

struct pragmatica_activity {
	u64 wall_us;
	u64 idle_us;
};

#ifdef CONFIG_SCHED_EMS
extern const struct pragmatica_provider pragmatica_ems_provider;
#endif

bool pragmatica_read_domain(const struct cpufreq_policy *policy,
			   struct pragmatica_domain *domain);
bool pragmatica_read_opp(const struct pragmatica_domain *domain, unsigned int khz,
			struct pragmatica_opp *opp);
bool pragmatica_read_activity(unsigned int cpu, struct pragmatica_activity *activity);
void pragmatica_read_demand(struct rq *rq, unsigned long *util, unsigned long *capacity,
			    struct pragmatica_workload *workload);
void pragmatica_add_demand(struct pragmatica_demand *demand, unsigned long util,
			   unsigned long capacity, bool deadline);

struct pragmatica_freq_table *pragmatica_prepare_freqs(struct cpufreq_policy *policy);
unsigned int pragmatica_resolve_freq(struct cpufreq_policy *policy,
				     const struct pragmatica_freq_table *table,
				     unsigned int target);

#endif
