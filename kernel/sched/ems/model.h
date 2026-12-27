/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_MODEL_H
#define _SCHED_EMS_MODEL_H

#include <linux/compiler.h>
#include <linux/cpumask.h>
#include <linux/sched.h>
#include "class.h"

struct ems_energy_states {
	unsigned int nr_cap_states;
	const struct capacity_state *cap_states;
	unsigned int nr_idle_states;
	const struct idle_state *idle_states;
};

struct ems_opp {
	unsigned int freq;
	unsigned int capacity;
	u32 core_power;
	u32 shared_power;
#ifdef CONFIG_SCHED_EMS_USS_SSE
	unsigned int class_capacity[EMS_CLASS_COUNT];
	u32 class_core_power[EMS_CLASS_COUNT];
	u32 class_shared_power;
#endif
};

#ifdef CONFIG_SCHED_EMS_USS_SSE
enum ems_split_status {
	EMS_SPLIT_READY,
	EMS_SPLIT_DT_MISSING,
	EMS_SPLIT_DT_INVALID,
	EMS_SPLIT_TOPOLOGY,
	EMS_SPLIT_REFERENCE,
	EMS_SPLIT_CPU_CLASS,
	EMS_SPLIT_MISSING_OPP,
	EMS_SPLIT_UNMAPPED_OPP,
	EMS_SPLIT_LEGACY_COST,
	EMS_SPLIT_CAPACITY,
};
#endif

enum ems_ontime_mode {
	EMS_ONTIME_DEFAULT,
	EMS_ONTIME_DISABLED,
	EMS_ONTIME_OVERRIDE,
};

struct ems_ontime_domain {
	enum ems_ontime_mode mode;
	s32 upper[EMS_CLASS_COUNT], lower[EMS_CLASS_COUNT];
	u32 coverage;
};

struct ems_group {
	cpumask_t possible_cpus;
	struct ems_energy_states core;
	struct ems_energy_states shared;
	struct ems_opp *opps;
	unsigned int nr_opps;
	unsigned int ref_freq;
	unsigned int qos_min_class;
	unsigned int qos_max_class;
	bool dm_ready;
	struct ems_ontime_domain ontime;
	struct {
		bool configured;
		u32 coverage, active;
	} frt;
#ifdef CONFIG_SCHED_EMS_USS_SSE
	bool calibrated;
	unsigned int class_max[EMS_CLASS_COUNT];
	unsigned int calibrated_opps;
	unsigned int split_failed_khz;
#endif
};

struct ems_service_masks {
	unsigned int count;
	const cpumask_t *masks;
};

struct ems_service {
	int preference;
	unsigned int light_threshold[EMS_CLASS_COUNT], heavy_threshold[EMS_CLASS_COUNT];
	struct ems_service_masks normal, light, heavy;
};

struct ems_band_stage {
	cpumask_t cpus;
	unsigned int crowd;
	bool aggregate;
};

#define EMS_LBT_MAX_LEVELS 8

struct ems_lbt_level {
	bool configured;
	u8 ratio[NR_CPUS];
};

struct ems_model {
	unsigned int nr_groups;
	unsigned int ontime_up_pct, ontime_down_pct;
	unsigned int ontime_residency_us;
	bool frt_domains;
	unsigned int nr_services;
	const struct ems_service *services;
	unsigned int nr_band_stages;
	const struct ems_band_stage *band_stages;
	struct ems_lbt_level lbt[EMS_LBT_MAX_LEVELS];
#ifdef CONFIG_SCHED_EMS_USS_SSE
	enum ems_split_status split_status;
	unsigned int split_failed_group;
#endif
	struct ems_group groups[];
};

struct sched_domain;
struct task_struct;

static inline bool ems_group_calibrated(const struct ems_group *group)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	return group && group->calibrated;
#else
	return false;
#endif
}

static inline unsigned int ems_legacy_capacity(const struct ems_group *group)
{
	return group->core.cap_states[group->core.nr_cap_states - 1].cap;
}

/* Original model reference, independent of the admitted or live OPP range. */
static inline unsigned int ems_reference_capacity(const struct ems_group *group,
						  enum ems_exec_class class)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group))
		return group->class_max[class];
#endif
	return ems_legacy_capacity(group);
}

static inline unsigned int ems_max_capacity(const struct ems_group *group)
{
	return ems_reference_capacity(group, EMS_USS);
}

static inline unsigned int ems_opp_class_capacity(const struct ems_group *group,
						  const struct ems_opp *opp,
						  enum ems_exec_class class)
{
#ifdef CONFIG_SCHED_EMS_USS_SSE
	if (ems_group_calibrated(group))
		return opp->class_capacity[class];
#endif
	return opp->capacity;
}

static inline unsigned int ems_opp_capacity(const struct ems_group *group,
					    const struct ems_opp *opp)
{
	return ems_opp_class_capacity(group, opp, EMS_USS);
}

/* The complete model and its boot-time tables live for the kernel lifetime. */
extern const struct ems_model *ems_model_ptr;

static inline const struct ems_model *ems_model_get(void)
{
	return lockless_dereference(ems_model_ptr);
}
const struct ems_group *ems_group_for_cpu(const struct ems_model *model, int cpu);
#ifdef CONFIG_SCHED_EMS_CL1_BUDGET
void ems_cl1_budget_start(const struct ems_model *model);
void ems_cl1_budget_governor_changed(unsigned int cpu);
#else
static inline void ems_cl1_budget_start(const struct ems_model *model) {}
static inline void ems_cl1_budget_governor_changed(unsigned int cpu) {}
#endif
void ems_read_services(struct ems_model *model);
void ems_read_lbt(struct ems_model *model);
void ems_read_band_stages(struct ems_model *model);
bool ems_band_stage_available(const struct ems_band_stage *stage);
const struct ems_band_stage *ems_band_stage(const struct ems_model *model,
					   struct task_struct *p);
void ems_map_opp(const struct ems_group *group, struct ems_opp *opp);
int ems_model_error(void);

/* Lockless, coherent policy min/max in kHz. Zero means unavailable. */
u64 ems_policy_range(int cpu);

/* Sleepable, with get_online_cpus() held. Runtime policy availability only. */
int ems_group_check_policy(const struct cpumask *group);

#endif
