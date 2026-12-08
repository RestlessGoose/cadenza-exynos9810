/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_EMS_PART_H
#define _SCHED_EMS_PART_H

struct rq;

#ifdef CONFIG_SCHED_EMS_PART
#define PART_HISTORY_SIZE	10
#define PART_PERIOD_NS		(8ULL * NSEC_PER_MSEC)
#define PART_BOOST_NS		(16ULL * NSEC_PER_MSEC)

struct ems_part_snapshot {
	u64 generation, epoch, stamp;
	unsigned int completed;
	unsigned int history[PART_HISTORY_SIZE]; /* newest first */
	bool valid, running;
};

struct ems_part {
	u64 generation, epoch;
	u64 period_start;
	u64 updated;
	u64 active_ns;
	u64 boost_start;
	unsigned int recent, average, maximum, estimate, deviation;
	unsigned int history[PART_HISTORY_SIZE];
	unsigned int last;
	bool initialized, running, boosted, offline;
};

void ems_part_start(struct rq *rq);
void ems_part_stop(struct rq *rq);
void ems_part_restart(struct rq *rq);
void ems_part_transition(struct rq *rq, bool running);
void ems_part_fork(struct rq *rq);
bool ems_part_sample(struct rq *rq, u64 now, struct ems_part_snapshot *sample,
		     unsigned int depth,
		     unsigned long *util, unsigned long *max);
bool ems_part_apply(struct rq *rq, unsigned long *util, unsigned long *max);
#else
static inline void ems_part_start(struct rq *rq) {}
static inline void ems_part_stop(struct rq *rq) {}
static inline void ems_part_restart(struct rq *rq) {}
static inline void ems_part_transition(struct rq *rq, bool running) {}
static inline void ems_part_fork(struct rq *rq) {}
static inline bool ems_part_apply(struct rq *rq, unsigned long *util,
				  unsigned long *max) { return false; }
#endif
#endif
