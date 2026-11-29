/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/math64.h>
#include <linux/of.h>
#include "../sched.h"
#include "class.h"

DEFINE_PER_CPU(unsigned int, ems_cpu_class_capacity[EMS_CLASS_COUNT]);

void ems_init_cpu_class(unsigned int cpu, const struct device_node *node)
{
	unsigned int ref, uss, sse;

	if (!node)
		return;

	/* CPU type comes from the same topology DT as the legacy energy model. */
	if (of_device_is_compatible(node, "arm,ananke")) {
		ref = EMS_A55_REFERENCE_KHZ;
		uss = EMS_A55_USS_INDEX;
		sse = EMS_A55_SSE_INDEX;
	} else if (of_device_is_compatible(node, "arm,meerkat")) {
		ref = EMS_M3_REFERENCE_KHZ;
		uss = EMS_M3_USS_INDEX;
		sse = EMS_M3_SSE_INDEX;
	} else {
		return;
	}

	WRITE_ONCE(per_cpu(ems_cpu_class_capacity, cpu)[EMS_USS],
		   ems_calibrated_capacity(ref, uss));
	WRITE_ONCE(per_cpu(ems_cpu_class_capacity, cpu)[EMS_SSE],
		   ems_calibrated_capacity(ref, sse));
}
