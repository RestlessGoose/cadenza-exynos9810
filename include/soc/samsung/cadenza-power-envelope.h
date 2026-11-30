/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __CADENZA_POWER_ENVELOPE_H
#define __CADENZA_POWER_ENVELOPE_H

#include <linux/types.h>

struct cpumask;
struct cpufreq_frequency_table;
struct device_node;
struct notifier_block;

#ifdef CONFIG_CADENZA_POWER_ENVELOPE
int cadenza_pe_init(const struct cpumask *cpus, unsigned int cal_id, struct device_node *domain,
		    unsigned int opp_max, int opp_max_status,
		    const struct cpufreq_frequency_table *table);
unsigned int cadenza_pe_ceiling(unsigned int cpu);
/* Ceiling observers run in atomic context. */
int cadenza_pe_register_notifier(struct notifier_block *nb);
int cadenza_pe_unregister_notifier(struct notifier_block *nb);
int cadenza_pe_validate_boot(unsigned int cpu);
int cadenza_pe_validate_scale(unsigned int cpu, unsigned int target);
void cadenza_pe_uncertain_cpu(unsigned int cpu);
void cadenza_pe_update_capacity(unsigned int cpu);
#else
static inline int cadenza_pe_validate_boot(unsigned int cpu) { return 0; }
static inline unsigned int cadenza_pe_ceiling(unsigned int cpu) { return ~0U; }
static inline int cadenza_pe_validate_scale(unsigned int cpu, unsigned int target) { return 0; }
static inline void cadenza_pe_uncertain_cpu(unsigned int cpu) { }
static inline void cadenza_pe_update_capacity(unsigned int cpu) { }
#endif

#endif
