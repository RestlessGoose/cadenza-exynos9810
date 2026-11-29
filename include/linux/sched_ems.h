/* SPDX-License-Identifier: GPL-2.0 */
#if !defined(__ASSEMBLY__) && !defined(_LINUX_SCHED_EMS_H)
#define _LINUX_SCHED_EMS_H

#include <linux/types.h>

enum ems_exec_class {
	EMS_USS,
	EMS_SSE,
	EMS_CLASS_COUNT,
};

#ifdef CONFIG_SCHED_EMS_USS_SSE
#include <linux/percpu.h>

struct device_node;

DECLARE_PER_CPU(unsigned long, ems_freq_scale);
DECLARE_PER_CPU(unsigned int, ems_cpu_class_capacity[EMS_CLASS_COUNT]);

void ems_init_cpu_class(unsigned int cpu, const struct device_node *node);
void sched_ems_exec(bool compat);
#else
static inline void sched_ems_exec(bool compat) {}
#endif
#endif
