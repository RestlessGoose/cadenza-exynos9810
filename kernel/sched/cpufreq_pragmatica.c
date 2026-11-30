// SPDX-License-Identifier: GPL-2.0
#include <linux/cpufreq.h>
#include <linux/slab.h>
#include <linux/overflow.h>
#include <linux/sort.h>
#include <linux/tick.h>

#include "sched.h"
#include "cpufreq_pragmatica.h"
#include "util_est.h"

struct pragmatica_freq_table {
	const struct cpufreq_frequency_table *source;
	struct pragmatica_energy *energy;
	unsigned int nr_all, nr_normal;
	unsigned int rates[];
};

#define PRAGMATICA_TIME_SHIFT 12
#define PRAGMATICA_RATIO_SHIFT 16

struct pragmatica_opp_cost {
	u32 time[PRAGMATICA_NR_CLASSES];
	u32 core[PRAGMATICA_NR_CLASSES];
	u32 shared;
};

struct pragmatica_work {
	u16 value[PRAGMATICA_NR_CLASSES];
};

struct pragmatica_energy {
	struct pragmatica_domain domain;
	struct pragmatica_work *work;
	unsigned int nr_cpus;
	u32 legacy_ratio, class_ratio[PRAGMATICA_NR_CLASSES];
	struct pragmatica_opp_cost costs[];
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
	u64 start, idle, iowait;

	if (cpu >= nr_cpu_ids || !cpu_online(cpu))
		return false;

	start = ktime_to_us(ktime_get());
	idle = get_cpu_idle_time_us(cpu, NULL);
	if (idle == U64_MAX) {
		activity->idle_us = get_cpu_idle_time(cpu, &activity->wall_us, 0);
		activity->read_us = 0;
	} else {
		/* NULL keeps remote tick accounting read-only. */
		iowait = get_cpu_iowait_time_us(cpu, NULL);
		activity->wall_us = ktime_to_us(ktime_get());
		activity->read_us = activity->wall_us - start;
		if (check_add_overflow(idle, iowait, &activity->idle_us))
			return false;
	}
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
	unsigned long fair = max(READ_ONCE(rq->cfs.avg.util_avg), cfs_util_est(rq, NULL));
	unsigned long base, part_util, part_cap, forecast = 0, deduction = 0;
	bool fork_boost;

	lockdep_assert_held(&rq->lock);
	if (workload)
		*workload = (struct pragmatica_workload) {
			.fair = { fair }, .nr_classes = 1, .rt = rt,
		};
	if (provider)
		fair = provider->fair_util(rq, fair, workload);

	*capacity = arch_scale_cpu_capacity(NULL, cpu);
	*util = boost_cpu_util(cpu, min_t(u64, (u64)fair + rt, orig));
	if (rt_ratio) {
		deduction = min_t(u64, *util, div_u64((u64)rt * rt_ratio, 100));
		*util -= deduction;
	}
	base = min(*util, *capacity);
	part_util = base;
	part_cap = *capacity;
	fork_boost = ems_part_apply(rq, &part_util, &part_cap);

	if (part_cap && (part_util != base || part_cap != *capacity)) {
		unsigned long delivered = *capacity;

		/* Occupancy describes time at the applied OPP. */
		if (!fork_boost && arch_scale_freq_invariant())
			delivered = DIV_ROUND_UP_ULL((u64)delivered *
				min_t(unsigned long, arch_scale_freq_capacity(NULL, cpu),
				      SCHED_CAPACITY_SCALE), SCHED_CAPACITY_SCALE);
		forecast = DIV_ROUND_UP_ULL((u64)part_util * delivered, part_cap);
	}
	*util = max(base, forecast);
	if (workload) {
		workload->rt -= min(rt, deduction);
		workload->demand = *util;
		workload->burst = forecast > base;
	}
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
	table->energy = NULL;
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

static unsigned int pragmatica_round_freq(struct cpufreq_policy *policy,
					 const struct pragmatica_freq_table *table,
					 unsigned int target, unsigned int upper)
{
	const struct cpufreq_frequency_table *entry;
	unsigned int pick = UINT_MAX, floor = 0;
	bool boost = cpufreq_boost_enabled();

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

static void pragmatica_freq_limits(struct cpufreq_policy *policy,
				  const struct pragmatica_freq_table *table,
				  unsigned int ceiling, unsigned int *lower,
				  unsigned int *upper)
{
	unsigned int floor;

	cpufreq_driver_get_freq_limits(policy, lower, upper);
	if (!ceiling || ceiling >= *upper)
		return;

	/* A driver/QoS floor may require a higher OPP than our own ceiling. */
	floor = pragmatica_round_freq(policy, table, *lower, *upper);
	if (!floor && !policy->freq_table)
		floor = *lower;
	*upper = max(ceiling, floor);
	*lower = min(*lower, *upper);
}

unsigned int pragmatica_resolve_freq(struct cpufreq_policy *policy,
				     const struct pragmatica_freq_table *table,
				     unsigned int target, unsigned int ceiling)
{
	unsigned int lower, upper;

	pragmatica_freq_limits(policy, table, ceiling, &lower, &upper);
	if (!upper)
		return 0;
	return pragmatica_round_freq(policy, table, clamp(target, lower, upper), upper);
}

unsigned int pragmatica_weight_freq(struct cpufreq_policy *policy,
				    const struct pragmatica_freq_table *table,
				    unsigned int demand, unsigned int energy, unsigned int weight)
{
	unsigned int target, freq;

	if (!weight || energy <= demand)
		return demand;
	if (weight == 100)
		return energy;
	target = demand + div_u64((u64)(energy - demand) * weight, 100);
	freq = pragmatica_resolve_freq(policy, table, target, target);
	return freq ?: demand;
}

static u32 pragmatica_ratio_scale(unsigned int ref)
{
	return DIV_ROUND_UP(SCHED_CAPACITY_SCALE << PRAGMATICA_RATIO_SHIFT, ref);
}

void pragmatica_prepare_energy(struct cpufreq_policy *policy,
			      struct pragmatica_freq_table *table)
{
	struct pragmatica_domain domain;
	struct pragmatica_energy *energy;
	unsigned int i, nr_rates;

	if (!table || table->energy || table->source != policy->freq_table ||
	    !pragmatica_read_domain(policy, &domain) || !domain.legacy_capacity ||
	    domain.legacy_capacity > SCHED_CAPACITY_SCALE ||
	    !domain.nr_classes || domain.nr_classes > PRAGMATICA_NR_CLASSES)
		return;

	for (i = 0; i < domain.nr_classes; i++)
		if (!domain.reference_capacity[i] ||
		    domain.reference_capacity[i] > SCHED_CAPACITY_SCALE)
			return;

	nr_rates = table->nr_all + table->nr_normal;
	energy = kzalloc(struct_size(energy, costs, nr_rates), GFP_KERNEL);
	if (!energy)
		return;
	energy->domain = domain;
	energy->legacy_ratio = pragmatica_ratio_scale(domain.legacy_capacity);
	for (i = 0; i < domain.nr_classes; i++)
		energy->class_ratio[i] = pragmatica_ratio_scale(domain.reference_capacity[i]);
	energy->nr_cpus = cpumask_weight(domain.cpus);
	energy->work = kmalloc_array(energy->nr_cpus, sizeof(*energy->work), GFP_KERNEL);
	if (!energy->work) {
		kfree(energy);
		return;
	}

	for (i = 0; i < nr_rates; i++) {
		struct pragmatica_opp_cost *cost = &energy->costs[i];
		struct pragmatica_opp opp;
		unsigned int class;

		if (!pragmatica_read_opp(&domain, table->rates[i], &opp))
			continue;
		for (class = 0; class < domain.nr_classes; class++) {
			unsigned int ref = domain.reference_capacity[class];
			unsigned int cap = opp.capacity[class];

			if (!cap || cap > ref || (!opp.core[class] && !opp.shared))
				break;
			cost->time[class] = DIV_ROUND_UP(ref << PRAGMATICA_TIME_SHIFT, cap);
			cost->core[class] = opp.core[class];
		}
		if (class != domain.nr_classes) {
			cost->time[0] = 0;
			continue;
		}
		cost->shared = opp.shared;
	}
	smp_store_release(&table->energy, energy);
}

void pragmatica_free_freqs(struct pragmatica_freq_table *table)
{
	if (table && table->energy) {
		kfree(table->energy->work);
		kfree(table->energy);
	}
	kfree(table);
}

void pragmatica_begin_load(const struct pragmatica_freq_table *table,
			  struct pragmatica_load *load)
{
	*load = (struct pragmatica_load) {
		.energy = table ? smp_load_acquire(&table->energy) : NULL,
	};
}

static unsigned int pragmatica_work_ratio(unsigned long util, unsigned int ref, u32 scale)
{
	unsigned int bounded = min_t(unsigned long, util, ref);
	unsigned int ratio = (bounded * scale) >> PRAGMATICA_RATIO_SHIFT;

	return ratio + (ratio * ref < bounded * SCHED_CAPACITY_SCALE);
}

void pragmatica_add_work(struct pragmatica_load *load,
			const struct pragmatica_workload *workload)
{
	struct pragmatica_energy *energy = load->energy;
	const struct pragmatica_domain *domain;
	unsigned int demand, compat = 0;

	if (!energy)
		return;
	domain = &energy->domain;
	if (workload->provider_data != domain->provider_data ||
	    workload->nr_classes != domain->nr_classes ||
	    load->count >= energy->nr_cpus) {
		load->energy = NULL;
		return;
	}

	demand = pragmatica_work_ratio(workload->demand, domain->legacy_capacity,
				      energy->legacy_ratio);
	if (!demand)
		return;
	if (domain->nr_classes == PRAGMATICA_NR_CLASSES && workload->fair[PRAGMATICA_COMPAT]) {
		unsigned int native = pragmatica_work_ratio(workload->fair[PRAGMATICA_NATIVE],
							   domain->reference_capacity[PRAGMATICA_NATIVE],
							   energy->class_ratio[PRAGMATICA_NATIVE]);
		unsigned int sse = pragmatica_work_ratio(workload->fair[PRAGMATICA_COMPAT],
							domain->reference_capacity[PRAGMATICA_COMPAT],
							energy->class_ratio[PRAGMATICA_COMPAT]);

		native += pragmatica_work_ratio(workload->rt, domain->legacy_capacity,
					       energy->legacy_ratio);
		compat = demand * sse / (native + sse);
	}

	/* Split the predicted work by observed mix; boosts are already in demand. */
	energy->work[load->count++] = (struct pragmatica_work) {
		.value = { demand - compat, compat },
	};
	load->total[PRAGMATICA_NATIVE] += demand - compat;
	load->total[PRAGMATICA_COMPAT] += compat;
}

static int pragmatica_score(const struct pragmatica_load *load,
			   const struct pragmatica_opp_cost *cost, u64 *score)
{
	u64 time, peak = 0, energy, component;
	unsigned int i, class;

	for (i = 0; i < load->count; i++) {
		const struct pragmatica_work *work = &load->energy->work[i];

		time = (u64)work->value[0] * cost->time[0] +
		       (u64)work->value[1] * cost->time[1];
		if (time > (SCHED_CAPACITY_SCALE << PRAGMATICA_TIME_SHIFT))
			return -ENOSPC;
		peak = max(peak, time);
	}

	/* Keep Q22 duration precision through the energy calculation. */
	energy = peak * cost->shared;
	for (class = 0; class < PRAGMATICA_NR_CLASSES; class++) {
		time = load->total[class] * cost->time[class];
		if (check_mul_overflow(time, (u64)cost->core[class], &component) ||
		    check_add_overflow(energy, component, &energy))
			return -EOVERFLOW;
	}
	*score = energy;
	return 0;
}

unsigned int pragmatica_energy_freq(struct cpufreq_policy *policy,
				   const struct pragmatica_freq_table *table,
				   const struct pragmatica_load *load, unsigned int ceiling,
				   unsigned int floor, unsigned int *fit)
{
	unsigned int lower, upper, first, last, i, best = 0, highest = 0;
	u64 best_score = U64_MAX, score;
	bool demand_fits;

	*fit = 0;
	if (!load->energy || table->source != policy->freq_table ||
	    !arch_scale_freq_invariant())
		return 0;
	pragmatica_freq_limits(policy, table, ceiling, &lower, &upper);
	lower = max(lower, floor);
	if (cpufreq_boost_enabled()) {
		first = 0;
		last = table->nr_all;
	} else {
		first = table->nr_all;
		last = first + table->nr_normal;
	}

	for (i = first; i < last; i++) {
		unsigned int freq = table->rates[i];
		const struct pragmatica_opp_cost *cost = &load->energy->costs[i];
		int ret;

		if (freq > upper)
			break;
		if (freq < lower)
			continue;
		if (!load->count)
			return freq;
		demand_fits = !highest;
		highest = freq;
		if (!cost->time[0])
			return 0;
		ret = pragmatica_score(load, cost, &score);
		if (ret == -ENOSPC)
			continue;
		if (ret)
			return 0;
		if (!*fit)
			*fit = freq;
		/* A fitting demand OPP needs no speculative promotion. */
		if (demand_fits)
			return freq;
		if (!best || score < best_score) {
			best = freq;
			best_score = score;
		}
	}
	if (!best)
		*fit = highest;
	return best ?: highest;
}
