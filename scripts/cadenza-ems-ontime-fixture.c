// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t u64;
#include "native-policy.h"

#define SCHED_IDLE 5
#define PF_EXITING 1
static const int fair_sched_class;
struct task_struct;
struct sched_entity {
	u64 ems_ontime_started, sum_exec_runtime;
	unsigned int ems_ontime_epoch;
	struct task_struct *task;
	struct sched_entity *next;
};
struct task_struct {
	struct sched_entity se;
	const int *sched_class;
	unsigned int policy, flags, util;
	bool queued, disabled, boost;
	struct sched_entity *first;
};
struct rq { struct task_struct *curr; };
#define task_on_rq_queued(p) ((p)->queued)
#define ems_task_runnable_group(group, range, p) ((p)->util)
struct ems_model;
struct ems_group;
struct ems_state_range;
#define EMS_ONTIME_PROMOTE 2
#define ems_ontime_action(model, group, range, p, active) ((p)->disabled ? 0 : EMS_ONTIME_PROMOTE)
#define schedtune_prefer_perf(p) ((p)->boost)
#define global_boost() false
#define task_cfs_rq(p) (p)
#define __pick_first_entity(p) ((p)->first)
#define __pick_next_entity(se) ((se)->next)
#define task_of(se) ((se)->task)
#define entity_is_task(se) (task_of(se) != NULL)
#include "ontime-pick.inc"

static struct task_struct resident(unsigned int util)
{
	return (struct task_struct) {
		.sched_class = &fair_sched_class, .queued = true, .util = util,
		.se = { .ems_ontime_started = 1, .sum_exec_runtime = 8192,
			.ems_ontime_epoch = 3 },
	};
}

int main(void)
{
	struct task_struct current = resident(30), next = resident(50);
	struct task_struct beyond = resident(100);
	struct sched_entity groups[5] = {};
	struct rq rq = { .curr = &current };
	int i;

	current.first = &next.se;
	next.se.task = &next;
	assert(ems_ontime_pick_task(&rq, NULL, NULL, NULL, 3, 8192) == &next);
	assert(!ems_ontime_pick_task(&rq, NULL, NULL, NULL, 4, 8192));
	next.disabled = true;
	next.boost = true;
	assert(ems_ontime_pick_task(&rq, NULL, NULL, NULL, 3, 8192) == &current);
	next.disabled = false;
	current.boost = true;
	assert(ems_ontime_pick_task(&rq, NULL, NULL, NULL, 3, 8192) == &current);
	current.boost = false;
	next.boost = false;
	next.flags = PF_EXITING;
	assert(ems_ontime_pick_task(&rq, NULL, NULL, NULL, 3, 8192) == &current);
	next.flags = 0;
	next.util = 30;
	assert(ems_ontime_pick_task(&rq, NULL, NULL, NULL, 3, 8192) == &current);

	current.first = groups;
	for (i = 0; i < 4; i++)
		groups[i].next = &groups[i + 1];
	groups[4].next = &beyond.se;
	beyond.se.task = &beyond;
	assert(ems_ontime_pick_task(&rq, NULL, NULL, NULL, 3, 8192) == &current);
	puts("PASS: timed Ontime exact-task selection and bounded queued scan");
}
