// SPDX-License-Identifier: GPL-2.0
#include "../sched.h"
#include "../cpufreq_pragmatica.h"
#include "util.h"
#include "native.h"

static bool ems_pragmatica_domain(struct pragmatica_domain *domain)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_group *group;

	if (!model || !ems_native_enabled() || cpumask_empty(domain->cpus))
		return false;
	group = ems_group_for_cpu(model, cpumask_first(domain->cpus));
	if (!group || !cpumask_equal(domain->cpus, &group->possible_cpus) ||
	    domain->reference_khz != group->ref_freq)
		return false;

	domain->provider_data = group;
	domain->legacy_capacity = ems_legacy_capacity(group);
	domain->reference_capacity[PRAGMATICA_NATIVE] = domain->legacy_capacity;
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group)) {
		domain->nr_classes = PRAGMATICA_NR_CLASSES;
		domain->power_uw = true;
		domain->reference_capacity[PRAGMATICA_NATIVE] = group->class_max[EMS_USS];
		domain->reference_capacity[PRAGMATICA_COMPAT] = group->class_max[EMS_SSE];
	}
#endif
	return true;
}

static bool ems_pragmatica_opp(const struct pragmatica_domain *domain, unsigned int khz,
			      struct pragmatica_opp *opp)
{
	const struct ems_group *group = domain->provider_data;
	unsigned int lo = 0, hi = group->nr_opps;
	const struct ems_opp *row;

	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;

		if (group->opps[mid].freq < khz)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo == group->nr_opps || group->opps[lo].freq != khz)
		return false;

	row = &group->opps[lo];
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (domain->nr_classes == PRAGMATICA_NR_CLASSES) {
		if (!row->class_capacity[EMS_USS] || !row->class_capacity[EMS_SSE])
			return false;

		*opp = (struct pragmatica_opp) {
			.capacity = { row->class_capacity[EMS_USS], row->class_capacity[EMS_SSE] },
			.core = { row->class_core_power[EMS_USS], row->class_core_power[EMS_SSE] },
			.shared = row->class_shared_power,
		};
		return true;
	}
#endif
	if (!row->capacity)
		return false;

	*opp = (struct pragmatica_opp) {
		.capacity = { row->capacity },
		.core = { row->core_power },
		.shared = row->shared_power,
	};
	return true;
}

static unsigned long ems_pragmatica_fair_util(struct rq *rq,
					     unsigned long generic,
					     struct pragmatica_workload *workload)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_group *group;
	int cpu = cpu_of(rq);

	if (!model || !ems_native_enabled())
		return generic;
	group = ems_group_for_cpu(model, cpu);
	if (workload)
		workload->provider_data = group;
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group)) {
		struct ems_class_util classes = ems_cfs_class_demand(group, cpu, NULL);
		unsigned int reference = ems_max_capacity(group);
		unsigned int util = min(ems_uss_util(classes, group->class_max), reference);

		if (workload) {
			workload->nr_classes = PRAGMATICA_NR_CLASSES;
			workload->fair[PRAGMATICA_NATIVE] = classes.value[EMS_USS];
			workload->fair[PRAGMATICA_COMPAT] = classes.value[EMS_SSE];
		}
		return div_u64((u64)util * ems_legacy_capacity(group), reference);
	}
#endif
	return generic;
}

const struct pragmatica_provider pragmatica_ems_provider = {
	.domain = ems_pragmatica_domain,
	.opp = ems_pragmatica_opp,
	.fair_util = ems_pragmatica_fair_util,
};
