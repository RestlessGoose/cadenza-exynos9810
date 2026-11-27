/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __CADENZA_POWER_ENVELOPE_H
#define __CADENZA_POWER_ENVELOPE_H

#include <linux/types.h>

struct cpumask;

#ifdef CONFIG_CADENZA_POWER_ENVELOPE
int cadenza_pe_init(const struct cpumask *cpus, unsigned int cal_id,
		    unsigned int board_max);
unsigned int cadenza_pe_ceiling(unsigned int cpu);
int cadenza_pe_validate_boot(unsigned int cpu);
int cadenza_pe_validate_scale(unsigned int cpu, unsigned int target);
void cadenza_pe_uncertain_cpu(unsigned int cpu);
void cadenza_pe_allow_boost(bool enable);
bool cadenza_pe_has_boost(void);
unsigned int cadenza_pe_quad_limit(void);
void cadenza_pe_update_capacity(unsigned int cpu);
#else
static inline int cadenza_pe_validate_boot(unsigned int cpu) { return 0; }
static inline unsigned int cadenza_pe_ceiling(unsigned int cpu) { return ~0U; }
static inline int cadenza_pe_validate_scale(unsigned int cpu, unsigned int target) { return 0; }
static inline void cadenza_pe_uncertain_cpu(unsigned int cpu) { }
static inline void cadenza_pe_update_capacity(unsigned int cpu) { }
#endif

#endif
