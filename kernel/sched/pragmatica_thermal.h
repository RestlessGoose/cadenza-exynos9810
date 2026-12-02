/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_PRAGMATICA_THERMAL_H
#define _SCHED_PRAGMATICA_THERMAL_H

#include <linux/types.h>

struct cpufreq_policy;

struct pragmatica_thermal_state {
	u64 updated_ns, soc_sample_ns, battery_sample_ns;
	u64 soc_uj, chassis_uj;
	u64 soc_headroom_uj, chassis_headroom_uj;
	int soc_mc, chassis_mc;
	int soc_sensor_mc, battery_mc;
	bool soc_fresh, battery_available, power_covered, overflow, ready;
};

bool pragmatica_thermal_enabled(void);
bool pragmatica_thermal_paused(void);
unsigned int pragmatica_thermal_epoch(void);
void pragmatica_thermal_watch(struct cpufreq_policy *policy, unsigned int sustainable,
			      unsigned int ceiling);
void pragmatica_thermal_params_changed(void);
void pragmatica_thermal_profile_changed(void);
void pragmatica_thermal_start(void);
void pragmatica_thermal_stop(struct cpufreq_policy *policy);
void pragmatica_thermal_snapshot(struct pragmatica_thermal_state *state);

#endif
