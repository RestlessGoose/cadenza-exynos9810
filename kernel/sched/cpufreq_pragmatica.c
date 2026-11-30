// SPDX-License-Identifier: GPL-2.0
#include <linux/cpufreq.h>
#include <linux/kernel.h>

#include "cpufreq_pragmatica.h"

unsigned int pragmatica_resolve_freq(struct cpufreq_policy *policy,
				     unsigned int target)
{
	struct cpufreq_frequency_table *entry;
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
