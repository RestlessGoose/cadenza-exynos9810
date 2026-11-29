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

static inline unsigned int ems_calibrated_capacity(unsigned int freq,
						    unsigned int index)
{
	return div64_u64((u64)freq * index * SCHED_CAPACITY_SCALE,
			 EMS_CAPACITY_DENOMINATOR);
}

#endif
