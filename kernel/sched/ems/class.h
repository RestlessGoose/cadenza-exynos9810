/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_CLASS_H
#define _SCHED_EMS_CLASS_H

#include <linux/sched_ems.h>
#include <linux/math64.h>

#define EMS_M3_REFERENCE_KHZ 2704000
#define EMS_A55_REFERENCE_KHZ 1794000
#define EMS_MIPS_REFERENCE 10000
#define EMS_A55_USS_INDEX 5496
#define EMS_A55_SSE_INDEX 5510
#define EMS_M3_USS_INDEX EMS_MIPS_REFERENCE
#define EMS_M3_SSE_INDEX 9671
#define EMS_CAPACITY_DENOMINATOR ((u64)EMS_M3_REFERENCE_KHZ * EMS_MIPS_REFERENCE)

struct ems_model;

#ifdef CONFIG_SCHED_EMS_USS_SSE
void ems_calibrate_model(struct ems_model *model);
#else
static inline void ems_calibrate_model(struct ems_model *model) {}
#endif

static inline unsigned int ems_calibrated_capacity(unsigned int freq,
						    unsigned int index)
{
	return div64_u64((u64)freq * index * SCHED_CAPACITY_SCALE,
			 EMS_CAPACITY_DENOMINATOR);
}

struct ems_class_util {
	unsigned int value[EMS_CLASS_COUNT];
};

static inline unsigned int ems_uss_util(struct ems_class_util util,
				       const unsigned int *cap)
{
	return util.value[EMS_USS] +
		div_u64((u64)util.value[EMS_SSE] * cap[EMS_USS], cap[EMS_SSE]);
}

/* Fit checks round SSE demand up to the next whole USS unit. */
static inline unsigned int ems_uss_util_ceil(struct ems_class_util util,
					    const unsigned int *cap)
{
	return util.value[EMS_USS] +
	       DIV_ROUND_UP_ULL((u64)util.value[EMS_SSE] * cap[EMS_USS], cap[EMS_SSE]);
}

#endif
