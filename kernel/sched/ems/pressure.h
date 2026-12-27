/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_PRESSURE_H
#define _SCHED_EMS_PRESSURE_H

#if defined(CONFIG_SCHED_EMS)
struct ems_model;
struct ems_group;
struct ems_state_range;

unsigned int ems_pressure_ratios(void);
u64 ems_pressure_snapshot(struct sched_domain *sd);
bool ems_domain_busy(struct sched_domain *sd);
void ems_pressure_scan(struct sched_domain *sd, u64 token, bool busy, bool complete);
void ems_pressure_update_cpu_range(struct rq *rq, const struct ems_model *model,
				   const struct ems_group *group,
				   const struct ems_state_range *range);
void ems_pressure_update_cpu(struct rq *rq);
void ems_pressure_values(int cpu, unsigned long *util, unsigned long *orig,
			  unsigned long *fair);
bool ems_cpu_pressure(int cpu, struct sched_domain *sd, unsigned int ratios);
#else
struct ems_model;
struct ems_group;
struct ems_state_range;

static inline unsigned int ems_pressure_ratios(void) { return 0; }
static inline u64 ems_pressure_snapshot(struct sched_domain *sd) { return 0; }
static inline bool ems_domain_busy(struct sched_domain *sd) { return false; }
static inline void ems_pressure_scan(struct sched_domain *sd, u64 token,
				     bool busy, bool complete) { }
static inline void ems_pressure_update_cpu_range(struct rq *rq,
						 const struct ems_model *model,
						 const struct ems_group *group,
						 const struct ems_state_range *range) { }
static inline void ems_pressure_update_cpu(struct rq *rq) { }
static inline bool ems_cpu_pressure(int cpu, struct sched_domain *sd,
				    unsigned int ratios) { return false; }
#endif

#endif
