/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_CPUFREQ_PRAGMATICA_H
#define _SCHED_CPUFREQ_PRAGMATICA_H

struct cpufreq_policy;

unsigned int pragmatica_resolve_freq(struct cpufreq_policy *policy,
				     unsigned int target);
bool pragmatica_uses_split_util(int cpu);
unsigned long ems_part_pelt_util(int cpu);

#endif
