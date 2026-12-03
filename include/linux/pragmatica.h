/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PRAGMATICA_H
#define _LINUX_PRAGMATICA_H

struct cpufreq_policy;

#ifdef CONFIG_CPU_FREQ_GOV_PRAGMATICA
void pragmatica_turbo_transition(struct cpufreq_policy *policy,
				 unsigned int khz);
void pragmatica_thermal_transition(struct cpufreq_policy *policy, unsigned int khz);
#endif

#endif
