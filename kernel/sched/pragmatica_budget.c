// SPDX-License-Identifier: GPL-2.0
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sort.h>

#include "cpufreq_pragmatica.h"
#include "pragmatica_budget.h"

struct budget_opp {
	unsigned int khz;
	u64 uw;
};

struct budget_profile {
	u64 floor, extra;
	unsigned int count;
	bool present, managed, valid;
};

static DEFINE_PER_CPU(struct budget_profile, budget_profiles);
static struct budget_opp *rows;
static unsigned int rows_size;
static u64 sustainable_uw;
static unsigned long budget_next;
static unsigned int budget_generation;
static bool budget_initialized;
static unsigned int soc_pressure, chassis_pressure;

static unsigned int budget_pressure(unsigned int headroom, unsigned int full)
{
	return (full - min(headroom, full)) * PRAGMATICA_HEADROOM_SCALE / full;
}

static unsigned int budget_hysteresis(unsigned int old, unsigned int headroom,
				      unsigned int full_pct, unsigned int recovery_pct)
{
	unsigned int full = DIV_ROUND_UP(PRAGMATICA_HEADROOM_SCALE * full_pct, 100);
	unsigned int margin = PRAGMATICA_HEADROOM_SCALE * recovery_pct / 100;
	unsigned int pressure = budget_pressure(headroom, full);

	if (pressure >= old)
		return pressure;
	return min(old, budget_pressure(headroom - min(headroom, margin), full));
}

static u64 budget_opp_power(const struct pragmatica_opp *opp, unsigned int cpus)
{
	return (u64)max(opp->core[PRAGMATICA_NATIVE], opp->core[PRAGMATICA_COMPAT]) *
	       cpus + opp->shared;
}

static int budget_opp_cmp(const void *a, const void *b)
{
	unsigned int x = ((const struct budget_opp *)a)->khz;
	unsigned int y = ((const struct budget_opp *)b)->khz;

	return (x > y) - (x < y);
}

static struct budget_profile budget_read_policy(struct cpufreq_policy *policy, bool collect)
{
	struct budget_profile profile = {
		.present = true,
		.managed = pragmatica_budget_active(policy),
	};
	const struct cpufreq_frequency_table *entry;
	unsigned int lower, upper, cpu, cpus = 0, first = UINT_MAX;
	const struct cpumask *mask = policy->related_cpus;
	struct pragmatica_domain domain;
	bool have_model, boost = cpufreq_boost_enabled();
	u64 highest_power = 0;

	if (!policy->freq_table)
		return profile;
	for_each_cpu_and(cpu, mask, cpu_online_mask)
		cpus++;
	have_model = cpus && pragmatica_read_domain(policy, &domain) && domain.power_uw;
	cpufreq_driver_get_freq_limits(policy, &lower, &upper);
	if (!profile.managed) {
		/* Reserve the uncontrolled policy's full possible load. */
		upper = max3(upper, READ_ONCE(policy->max), READ_ONCE(policy->cur));
		lower = 0;
		boost = true;
	}
	profile.valid = have_model;
	cpufreq_for_each_valid_entry(entry, policy->freq_table) {
		struct pragmatica_opp opp;
		unsigned int khz = entry->frequency;
		u64 power = 0;

		if (khz < lower || khz > upper ||
		    ((entry->flags & CPUFREQ_BOOST_FREQ) && !boost))
			continue;
		if (have_model && pragmatica_read_opp(&domain, khz, &opp))
			power = budget_opp_power(&opp, cpus);
		if (!power || power > U32_MAX)
			profile.valid = false;
		if (khz < first) {
			first = khz;
			profile.floor = power;
		}
		highest_power = max(highest_power, power);
		if (collect && profile.count < rows_size)
			rows[profile.count] = (struct budget_opp) { khz, power };
		profile.count++;
	}
	profile.valid &= profile.count != 0;
	if (profile.managed)
		profile.extra = highest_power - profile.floor;
	else
		profile.floor = highest_power;
	return profile;
}

static unsigned int budget_sort_opps(unsigned int count)
{
	unsigned int i, unique = 0;

	sort(rows, count, sizeof(*rows), budget_opp_cmp, NULL);
	for (i = 0; i < count; i++) {
		struct budget_opp opp = rows[i];

		/* Keep the power bound monotonic across estimates and duplicate rates. */
		if (unique) {
			opp.uw = max(opp.uw, rows[unique - 1].uw);
			if (opp.khz == rows[unique - 1].khz) {
				rows[unique - 1] = opp;
				continue;
			}
		}
		rows[unique++] = opp;
	}
	return unique;
}

static unsigned int budget_sustainable(const struct budget_opp *opps, unsigned int count,
				      u64 power)
{
	unsigned int i;

	for (i = 1; i < count; i++)
		if (opps[i].uw > power)
			break;
	return i - 1;
}

static u64 budget_reduce_power(u64 power, u64 floor, unsigned int pressure)
{
	return power - div_u64((power - floor) * pressure, PRAGMATICA_HEADROOM_SCALE);
}

static unsigned int budget_turbo(const struct budget_opp *opps, unsigned int base,
				 unsigned int highest, unsigned int soc,
				 unsigned int chassis)
{
	unsigned int first, last, overlap, slow, cap = highest;
	u64 top, power;

	if (base == highest || min(soc, chassis) == PRAGMATICA_HEADROOM_SCALE)
		return base;
	first = base + 1;
	last = highest - 1;
	top = opps[highest].uw;
	/* Shared pressure grows gently until both reservoirs are nearly full. */
	overlap = soc * chassis / PRAGMATICA_HEADROOM_SCALE;
	overlap = overlap * overlap / PRAGMATICA_HEADROOM_SCALE;
	slow = chassis * chassis / PRAGMATICA_HEADROOM_SCALE;
	power = min(budget_reduce_power(top, opps[last].uw, soc),
		    budget_reduce_power(top, opps[first].uw, slow));
	power = budget_reduce_power(power, opps[base].uw, overlap);
	if (soc == PRAGMATICA_HEADROOM_SCALE)
		cap = last;
	if (chassis == PRAGMATICA_HEADROOM_SCALE)
		cap = min(cap, first);
	return budget_sustainable(opps, cap + 1, power);
}

static bool budget_idle(struct cpufreq_policy *policy)
{
	unsigned int cpu;

	for_each_cpu_and(cpu, policy->related_cpus, cpu_online_mask)
		if (!idle_cpu(cpu))
			return false;
	return true;
}

void pragmatica_budget_update(const struct pragmatica_budget_sample *sample)
{
	u64 floors = 0, extra = 0, spare;
	unsigned int cpu, largest = 0;
	bool covered = true;

	if (sample->ready) {
		soc_pressure = budget_hysteresis(soc_pressure, sample->soc_headroom,
					     sample->full_pct, sample->recovery_pct);
		chassis_pressure = budget_hysteresis(chassis_pressure, sample->chassis_headroom,
						 sample->full_pct, sample->recovery_pct);
		if (!budget_initialized || budget_generation != sample->generation ||
		    time_after_eq(jiffies, budget_next)) {
			sustainable_uw = min_t(u64, sample->available_uw, U32_MAX);
			budget_next = jiffies + msecs_to_jiffies(sample->period_ms);
			budget_generation = sample->generation;
			budget_initialized = true;
		}
	} else {
		soc_pressure = chassis_pressure = PRAGMATICA_HEADROOM_SCALE;
		sustainable_uw = min(sustainable_uw, sample->steady_uw);
	}

	get_online_cpus();
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);
		struct budget_profile *profile = &per_cpu(budget_profiles, cpu);

		*profile = (struct budget_profile) {};
		if (!policy) {
			covered = false;
			continue;
		}
		down_read(&policy->rwsem);
		if (cpu == cpumask_first_and(policy->related_cpus, cpu_online_mask))
			*profile = budget_read_policy(policy, false);
		up_read(&policy->rwsem);
		cpufreq_cpu_put(policy);

		if (!profile->present)
			continue;
		if (!profile->valid) {
			covered = false;
			continue;
		}
		floors += profile->floor;
		extra += profile->extra;
		if (profile->managed)
			largest = max(largest, profile->count);
	}

	if (largest > rows_size) {
		struct budget_opp *new = krealloc(rows, array_size(largest, sizeof(*rows)),
						 GFP_KERNEL);

		if (new) {
			rows = new;
			rows_size = largest;
		}
	}
	spare = sustainable_uw - min(sustainable_uw, floors);
	spare = min(spare, extra);

	for_each_online_cpu(cpu) {
		const struct budget_profile *old = &per_cpu(budget_profiles, cpu);
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);
		struct budget_profile profile;
		unsigned int base, cap;
		bool modeled, idle;
		u64 power;

		if (!policy)
			continue;
		down_read(&policy->rwsem);
		if (cpu != cpumask_first_and(policy->related_cpus, cpu_online_mask) ||
		    !pragmatica_budget_active(policy))
			goto put;
		profile = budget_read_policy(policy, true);
		modeled = sample->power_covered && budget_initialized && covered &&
			  old->managed && profile.valid && profile.floor == old->floor &&
			  profile.extra == old->extra && profile.count && profile.count <= rows_size;
		if (!modeled) {
			pragmatica_budget_apply(policy, 0, 0, sample->epoch, false);
			goto put;
		}

		profile.count = budget_sort_opps(profile.count);
		power = profile.floor;
		if (extra)
			power += div64_u64(spare * profile.extra, extra);
		base = budget_sustainable(rows, profile.count, power);
		cap = base;
		if (sample->ready && budget_initialized)
			cap = budget_turbo(rows, base, profile.count - 1, soc_pressure,
					   chassis_pressure);
		idle = budget_idle(policy);
		pragmatica_budget_apply(policy, rows[base].khz,
					sample->ready && !soc_pressure && !chassis_pressure ?
					UINT_MAX : rows[cap].khz, sample->epoch, idle);
put:
		up_read(&policy->rwsem);
		cpufreq_cpu_put(policy);
	}
	put_online_cpus();
}
