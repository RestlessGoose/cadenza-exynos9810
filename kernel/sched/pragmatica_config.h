/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_PRAGMATICA_CONFIG_H
#define _SCHED_PRAGMATICA_CONFIG_H

#include <linux/rwsem.h>
#include <linux/types.h>

#include "pragmatica_turbo.h"

#define PRAGMATICA_MAX_G 20000
#define PRAGMATICA_MAX_CAPACITY 1000000

/* Field, sysfs name, DT name, default, minimum, maximum, required in DT. */
#define PRAGMATICA_PARAMS(X) \
	X(budget_ms, sustainable_update_ms, "sustainable-update-ms", 5000, 1000, 60000, false) \
	X(budget_pct, sustainable_power_pct, "sustainable-power-pct", 100, 1, 100, false) \
	X(sample_ms, thermal_sample_ms, "thermal-sample-ms", 100, 100, 5000, false) \
	X(sensor_age_ms, sensor_max_age_ms, "sensor-max-age-ms", 6000, 500, 30000, false) \
	X(turbo_pct, turbo_full_headroom_pct, "turbo-full-headroom-pct", 38, 1, 100, false) \
	X(recovery_pct, turbo_recovery_pct, "turbo-recovery-pct", 6, 0, 25, false) \
	X(soc_cap, soc_capacity_mj_per_k, "soc-capacity-mj-per-k", 0, 100, PRAGMATICA_MAX_CAPACITY, true) \
	X(chassis_cap, chassis_capacity_mj_per_k, "chassis-capacity-mj-per-k", 45000, 100, PRAGMATICA_MAX_CAPACITY, false) \
	X(soc_g, soc_chassis_mw_per_k, "soc-chassis-mw-per-k", 0, 1, PRAGMATICA_MAX_G, true) \
	X(soc_slope, soc_chassis_slope_mw_per_k2, "soc-chassis-slope-mw-per-k2", 0, 0, PRAGMATICA_MAX_G, false) \
	X(ambient_g, chassis_ambient_mw_per_k, "chassis-ambient-mw-per-k", 0, 1, PRAGMATICA_MAX_G, true) \
	X(ambient_mc, ambient_millicelsius, "ambient-millicelsius", 0, 0, 100000, true) \
	X(soc_limit_mc, soc_limit_millicelsius, "soc-limit-millicelsius", 0, 1000, 150000, true) \
	X(chassis_limit_mc, chassis_limit_millicelsius, "chassis-limit-millicelsius", 0, 1000, 150000, true)

#define PRAGMATICA_FIELD(field, name, dt, def, lo, hi, required) u32 field;
struct pragmatica_params {
	PRAGMATICA_PARAMS(PRAGMATICA_FIELD)
	u32 powersave_budget_pct, powersave_turbo_pct;
};
#undef PRAGMATICA_FIELD

/* Field, sysfs name, CPUFreq domain DT suffix, Optimal and Powersave defaults. */
#define PRAGMATICA_POLICY_PARAMS(X) \
	X(demand_pct, demand_headroom_pct, "demand-headroom-pct", 25, 10) \
	X(high_demand_pct, high_demand_headroom_pct, "high-demand-headroom-pct", 0, 0) \
	X(race_pct, race_to_idle_pct, "race-to-idle-pct", 100, 40) \
	X(energy_weight, energy_weight_pct, "energy-weight-pct", 100, 100)

#define PRAGMATICA_POLICY_FIELD(field, name, dt, optimal, powersave) u32 field;
struct pragmatica_policy_params {
	PRAGMATICA_POLICY_PARAMS(PRAGMATICA_POLICY_FIELD)
	struct pragmatica_turbo_params turbo;
};
#undef PRAGMATICA_POLICY_FIELD

struct cpufreq_policy;
struct device_node;
struct gov_attr_set;
struct list_head;

enum pragmatica_profile {
	PRAGMATICA_OPTIMAL,
	PRAGMATICA_POWERSAVE,
	PRAGMATICA_NR_PROFILES,
};

extern struct rw_semaphore pragmatica_profile_sem;
extern unsigned int pragmatica_profile_seq;

/* The low bit selects the bank; the full value guards deferred work. */
static inline enum pragmatica_profile pragmatica_profile(unsigned int seq)
{
	return seq & 1;
}

extern struct pragmatica_params pragmatica_params;
void pragmatica_profiles_changed(void);
void pragmatica_resume_updates(void);
void pragmatica_params_snapshot(struct pragmatica_params *params, unsigned int *generation);
bool pragmatica_params_read_dt(struct device_node *node);
struct gov_attr_set *pragmatica_attrs_get(struct cpufreq_policy *policy, struct list_head *hook,
					const struct pragmatica_policy_params **params);
void pragmatica_attrs_put(struct gov_attr_set *attrs, struct list_head *hook);

#endif
