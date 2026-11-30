/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_PRAGMATICA_THERMAL_H
#define _SCHED_PRAGMATICA_THERMAL_H

#include <linux/types.h>

struct pragmatica_thermal_state {
	u64 updated_ns, soc_sample_ns;
	u64 soc_uj, chassis_uj;
	u64 soc_headroom_uj, chassis_headroom_uj;
	int soc_mc, chassis_mc;
	int soc_sensor_mc, battery_mc;
	bool soc_fresh, battery_available, power_covered, overflow, ready;
};

void pragmatica_thermal_start(void);
void pragmatica_thermal_stop(void);
void pragmatica_thermal_snapshot(struct pragmatica_thermal_state *state);

#endif
