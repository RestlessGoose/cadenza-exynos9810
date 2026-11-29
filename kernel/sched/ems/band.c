// SPDX-License-Identifier: GPL-2.0
/*
 * Ordered process-band stages from N975F Android 12 OSRC Linux 4.14.113,
 * kernel/sched/ems/band.c. The wakeup policy consumes CPU pressure, not
 * the donor's separately logged sum of thread utilization estimates.
 */
#include <linux/of.h>
#include <linux/ktime.h>
#include <linux/slab.h>

#include "../sched.h"
#include "model.h"
#include "native-policy.h"
#include "pressure.h"

#define EMS_MAX_BAND_STAGES 8

void ems_read_band_stages(struct ems_model *model)
{
	struct device_node *node, *child;
	struct ems_band_stage *stages;
	unsigned int count, i = 0;

	node = of_find_node_by_path("/cpus/ems/band");
	if (!node)
		return;
	if (!of_device_is_available(node))
		goto put_node;
	count = of_get_available_child_count(node);
	if (!count)
		goto put_node;
	if (count > EMS_MAX_BAND_STAGES)
		goto invalid;

	stages = kcalloc(count, sizeof(*stages), GFP_KERNEL);
	if (!stages)
		goto invalid;
	for_each_available_child_of_node(node, child) {
		const char *list;
		u32 crowd, type;

		if (i >= count || of_property_read_string(child, "stage", &list) ||
		    of_property_read_u32(child, "crowd", &crowd) ||
		    of_property_read_u32(child, "type", &type) ||
		    crowd > 100 || (type != 1 && type != 2) ||
		    cpulist_parse(list, &stages[i].cpus) ||
		    cpumask_empty(&stages[i].cpus) ||
		    !cpumask_subset(&stages[i].cpus, cpu_possible_mask))
			goto free_stages;
		stages[i].crowd = crowd;
		stages[i++].aggregate = type == 2;
	}
	model->band_stages = stages;
	model->nr_band_stages = i;
	goto put_node;

free_stages:
	of_node_put(child);
	kfree(stages);
invalid:
	pr_warn("EMS: ignoring unavailable or invalid band stages\n");
put_node:
	of_node_put(node);
}

bool ems_band_stage_available(const struct ems_band_stage *stage)
{
	unsigned long util_sum = 0, cap_sum = 0;
	int cpu;

	for_each_cpu_and(cpu, &stage->cpus, cpu_active_mask) {
		unsigned long util, orig, cap;

		if (!cpu_active(cpu) || !cpu_online(cpu))
			continue;
		ems_pressure_values(cpu, &util, &orig, &cap);
		if (!cap)
			return false;
		if (!stage->aggregate && !ems_band_has_room(util, cap, stage->crowd))
			return false;
		util_sum += util;
		cap_sum += cap;
	}

	return cap_sum && (!stage->aggregate ||
			   ems_band_has_room(util_sum, cap_sum, stage->crowd));
}

/*
 * SchedTune determines live membership; signal_struct is the shared process
 * state. Fork allocates a zeroed signal for new processes, CLONE_THREAD
 * shares it, and exec/exit need no task lists or separately managed refs.
 * Concurrent refreshers publish one timestamp/stage pair.
 */
const struct ems_band_stage *ems_band_stage(const struct ems_model *model,
					   struct task_struct *p)
{
	atomic64_t *slot = &p->signal->ems_band_stage;
	u64 old = atomic64_read(slot), now = ktime_get_ns();
	unsigned int stage = old & EMS_BAND_STAGE_MASK;
	u64 stamp = old & ~EMS_BAND_STAGE_MASK;

	if (!old || now - stamp >= EMS_BAND_UPDATE_NS) {
		u64 observed;

		for (stage = 0; stage < model->nr_band_stages; stage++)
			if (ems_band_stage_available(&model->band_stages[stage]))
				break;
		/* Zero is a cached no-stage decision; valid stages are one-based. */
		stage = stage < model->nr_band_stages ? stage + 1 : 0;
		observed = atomic64_cmpxchg(slot, old, (now & ~EMS_BAND_STAGE_MASK) | stage);
		if (observed != old)
			stage = observed & EMS_BAND_STAGE_MASK;
	}

	return stage && stage <= model->nr_band_stages ? &model->band_stages[stage - 1] : NULL;
}
