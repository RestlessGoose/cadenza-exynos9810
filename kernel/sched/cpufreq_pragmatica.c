// SPDX-License-Identifier: GPL-2.0
#include <linux/cpufreq.h>
#include <linux/slab.h>
#include <linux/overflow.h>
#include <linux/sort.h>

#include "sched.h"
#include "cpufreq_pragmatica.h"

struct pragmatica_freq_table {
	const struct cpufreq_frequency_table *source;
	unsigned int nr_all, nr_normal;
	unsigned int rates[];
};

extern unsigned int sched_rt_remove_ratio_for_freq;

static const struct pragmatica_provider *pragmatica_provider(void)
{
#ifdef CONFIG_SCHED_EMS
	return &pragmatica_ems_provider;
#else
	return NULL;
#endif
}

bool pragmatica_read_domain(const struct cpufreq_policy *policy,
			   struct pragmatica_domain *domain)
{
	const struct pragmatica_provider *provider = pragmatica_provider();

	*domain = (struct pragmatica_domain) {
		.cpus = policy->related_cpus,
		.reference_khz = cpufreq_capacity_ref_freq(&policy->cpuinfo),
		.nr_classes = 1,
		.reference_capacity = { arch_scale_cpu_capacity(NULL, policy->cpu) },
	};
	return provider && provider->domain(domain);
}

bool pragmatica_read_opp(const struct pragmatica_domain *domain, unsigned int khz,
			struct pragmatica_opp *opp)
{
	const struct pragmatica_provider *provider = pragmatica_provider();

	return provider && domain->provider_data && provider->opp(domain, khz, opp);
}

bool pragmatica_read_activity(unsigned int cpu, struct pragmatica_activity *activity)
{
	if (cpu >= nr_cpu_ids || !cpu_online(cpu))
		return false;

	/* Sample scheduler idle accounting independently of demand and boosts. */
	activity->idle_us = get_cpu_idle_time(cpu, &activity->wall_us, 0);
	return activity->idle_us <= activity->wall_us;
}

void pragmatica_read_demand(struct rq *rq, unsigned long *util, unsigned long *capacity,
			    struct pragmatica_workload *workload)
{
	const struct pragmatica_provider *provider = pragmatica_provider();
	int cpu = cpu_of(rq);
	unsigned long rt = READ_ONCE(rq->rt.avg.util_avg);
	unsigned long orig = capacity_orig_of(cpu);
	unsigned int rt_ratio = READ_ONCE(sched_rt_remove_ratio_for_freq);
	unsigned long fair = READ_ONCE(rq->cfs.avg.util_avg);

	lockdep_assert_held(&rq->lock);
	if (workload)
		*workload = (struct pragmatica_workload) {
			.fair = { fair }, .nr_classes = 1, .rt = rt,
		};
	if (provider)
		fair = provider->fair_util(rq, fair, workload);

	*capacity = arch_scale_cpu_capacity(NULL, cpu);
	*util = boost_cpu_util(cpu, min_t(u64, (u64)fair + rt, orig));
	if (rt_ratio)
		*util -= min_t(u64, *util, div_u64((u64)rt * rt_ratio, 100));
	*util = min(*util, *capacity);
	ems_part_apply(rq, util, capacity);
}

void pragmatica_add_demand(struct pragmatica_demand *demand, unsigned long util,
			   unsigned long capacity, bool deadline)
{
	demand->deadline |= deadline;
	if (!capacity)
		return;
	util = deadline ? capacity : min(util, capacity);
	if (!demand->peak_capacity ||
	    (u64)util * demand->peak_capacity > (u64)demand->peak_util * capacity) {
		demand->peak_util = util;
		demand->peak_capacity = capacity;
	}

	demand->total += div64_ul((u64)util * SCHED_CAPACITY_SCALE, capacity);
}

static int freq_cmp(const void *a, const void *b)
{
	unsigned int x = *(const unsigned int *)a, y = *(const unsigned int *)b;

	return (x > y) - (x < y);
}

struct pragmatica_freq_table *pragmatica_prepare_freqs(struct cpufreq_policy *policy)
{
	const struct cpufreq_frequency_table *entry;
	struct pragmatica_freq_table *table;
	unsigned int all = 0, normal = 0, i = 0, j = 0;

	if (!policy->freq_table)
		return NULL;
	cpufreq_for_each_valid_entry(entry, policy->freq_table) {
		all++;
		if (!(entry->flags & CPUFREQ_BOOST_FREQ))
			normal++;
	}
	if (!all)
		return NULL;

	table = kmalloc(struct_size(table, rates, (size_t)all + normal), GFP_KERNEL);
	if (!table)
		return NULL;

	table->source = policy->freq_table;
	table->nr_all = all;
	table->nr_normal = normal;
	cpufreq_for_each_valid_entry(entry, table->source) {
		table->rates[i++] = entry->frequency;
		if (!(entry->flags & CPUFREQ_BOOST_FREQ))
			table->rates[all + j++] = entry->frequency;
	}
	sort(table->rates, all, sizeof(*table->rates), freq_cmp, NULL);
	sort(table->rates + all, normal, sizeof(*table->rates), freq_cmp, NULL);
	return table;
}

static unsigned int pragmatica_find_rate(const unsigned int *rates,
					unsigned int count, unsigned int target,
					unsigned int upper)
{
	unsigned int lo = 0, hi = count;

	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;

		if (rates[mid] < target)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < count && rates[lo] <= upper)
		return rates[lo];
	return lo ? rates[lo - 1] : 0;
}

unsigned int pragmatica_resolve_freq(struct cpufreq_policy *policy,
				     const struct pragmatica_freq_table *table,
				     unsigned int target)
{
	const struct cpufreq_frequency_table *entry;
	unsigned int lower, upper, pick = UINT_MAX, floor = 0;
	bool boost = cpufreq_boost_enabled();

	cpufreq_driver_get_freq_limits(policy, &lower, &upper);
	if (!upper)
		return 0;
	target = clamp(target, lower, upper);
	if (!policy->freq_table) {
		unsigned int freq = cpufreq_driver_resolve_freq(policy, target);

		return freq <= upper ? freq : 0;
	}
	if (table && table->source == policy->freq_table) {
		const unsigned int *rates = table->rates + (boost ? 0 : table->nr_all);
		unsigned int count = boost ? table->nr_all : table->nr_normal;

		return pragmatica_find_rate(rates, count, target, upper);
	}

	cpufreq_for_each_valid_entry(entry, policy->freq_table) {
		unsigned int freq = entry->frequency;

		if (freq > upper ||
		    ((entry->flags & CPUFREQ_BOOST_FREQ) && !boost))
			continue;
		if (freq >= target)
			pick = min(pick, freq);
		else
			floor = max(floor, freq);
	}

	return pick == UINT_MAX ? floor : pick;
}
