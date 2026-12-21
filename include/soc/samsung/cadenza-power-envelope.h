/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __CADENZA_POWER_ENVELOPE_H
#define __CADENZA_POWER_ENVELOPE_H

#include <linux/types.h>

struct cpumask;
struct cpufreq_frequency_table;
struct device_node;
struct notifier_block;

enum cadenza_pe_source {
	CADENZA_PE_CPU_WARN,
	CADENZA_PE_BUCK2,
	CADENZA_PE_BUCK7,
	CADENZA_PE_SOURCES,
};

#ifdef CONFIG_CADENZA_POWER_ENVELOPE
bool cadenza_pe_supported_board(void);
void cadenza_pe_pmic_ready(bool ready);
void cadenza_pe_ocp(enum cadenza_pe_source source);
int cadenza_pe_init(const struct cpumask *cpus, unsigned int cal_id,
		    struct device_node *domain,
		    const struct cpufreq_frequency_table *table);
void cadenza_pe_start(void);
unsigned int cadenza_pe_ceiling(unsigned int cpu);
/* Ceiling observers run in atomic context. */
int cadenza_pe_register_notifier(struct notifier_block *nb);
int cadenza_pe_unregister_notifier(struct notifier_block *nb);
int cadenza_pe_validate_boot(unsigned int cpu);
int cadenza_pe_validate_scale(unsigned int cpu, unsigned int target);
void cadenza_pe_uncertain_cpu(unsigned int cpu);
void cadenza_pe_update_capacity(unsigned int cpu);
#else
static inline bool cadenza_pe_supported_board(void) { return false; }
static inline void cadenza_pe_pmic_ready(bool ready) { }
static inline void cadenza_pe_ocp(enum cadenza_pe_source source) { }
static inline int cadenza_pe_validate_boot(unsigned int cpu) { return 0; }
static inline unsigned int cadenza_pe_ceiling(unsigned int cpu) { return ~0U; }
static inline int cadenza_pe_validate_scale(unsigned int cpu, unsigned int target) { return 0; }
static inline void cadenza_pe_uncertain_cpu(unsigned int cpu) { }
static inline void cadenza_pe_update_capacity(unsigned int cpu) { }
#endif

#endif
