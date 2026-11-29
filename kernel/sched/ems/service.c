// SPDX-License-Identifier: GPL-2.0
/*
 * Ordered service masks from Samsung N975F OSRC 4.14.113,
 * kernel/sched/ems/service.c:build_prefer_cpus(), select_service_cpu().
 * Cadenza classifies work on the fixed EMS reference scale when calibrated.
 */
#include <linux/of.h>
#include <linux/slab.h>

#include "model.h"

#define EMS_MAX_SERVICES 16

static int ems_read_service_masks(struct device_node *np, const char *property,
				  struct ems_service_masks *set, unsigned int max)
{
	int n, i, ret;
	cpumask_t *masks;

	if (!of_find_property(np, property, NULL))
		return 0;
	n = of_property_count_strings(np, property);
	if (n <= 0 || n > max)
		return -EINVAL;

	masks = kcalloc(n, sizeof(*masks), GFP_KERNEL);
	if (!masks)
		return -ENOMEM;
	for (i = 0; i < n; i++) {
		const char *list;

		ret = of_property_read_string_index(np, property, i, &list);
		if (ret || cpulist_parse(list, &masks[i]) || cpumask_empty(&masks[i]) ||
		    !cpumask_subset(&masks[i], cpu_possible_mask)) {
			kfree(masks);
			return -EINVAL;
		}
	}
	set->count = n;
	set->masks = masks;
	return 0;
}

static int ems_read_service(struct device_node *np, struct ems_service *service,
			    unsigned int groups)
{
	u32 preference, light = 0, heavy = SCHED_CAPACITY_SCALE;
	u32 light_s = 0, heavy_s = SCHED_CAPACITY_SCALE;
	int ret;

	if (of_property_read_u32(np, "boost", &preference) ||
	    !preference || preference > INT_MAX)
		return -EINVAL;
	if ((of_find_property(np, "light-task-threshold", NULL) &&
	     of_property_read_u32(np, "light-task-threshold", &light)) ||
	    (of_find_property(np, "heavy-task-threshold", NULL) &&
	     of_property_read_u32(np, "heavy-task-threshold", &heavy)) ||
	    (of_find_property(np, "light-task-threshold-s", NULL) &&
	     of_property_read_u32(np, "light-task-threshold-s", &light_s)) ||
	    (of_find_property(np, "heavy-task-threshold-s", NULL) &&
	     of_property_read_u32(np, "heavy-task-threshold-s", &heavy_s)) ||
	    light > heavy || heavy > SCHED_CAPACITY_SCALE ||
	    light_s > heavy_s || heavy_s > SCHED_CAPACITY_SCALE)
		return -EINVAL;

	service->preference = preference;
	service->light_threshold[EMS_USS] = light;
	service->heavy_threshold[EMS_USS] = heavy;
	service->light_threshold[EMS_SSE] = light_s;
	service->heavy_threshold[EMS_SSE] = heavy_s;
	ret = ems_read_service_masks(np, "prefer-cpus", &service->normal, groups);
	if (ret || !service->normal.count)
		return ret ?: -EINVAL;
	ret = ems_read_service_masks(np, "light-prefer-cpus", &service->light, groups);
	if (ret)
		return ret;
	return ems_read_service_masks(np, "heavy-prefer-cpus", &service->heavy, groups);
}

/* Optional policy. A malformed table never prevents publication of the model. */
void ems_read_services(struct ems_model *model)
{
	struct device_node *np, *child;
	struct ems_service *rules;
	unsigned int count, i = 0, j;
	int ret;

	np = of_find_node_by_path("/cpus/ems/prefer-perf-service");
	if (!np)
		return;
	if (!of_device_is_available(np))
		goto out_node;
	count = of_get_available_child_count(np);
	if (!count)
		goto out_node;
	if (count > EMS_MAX_SERVICES)
		goto invalid;
	rules = kcalloc(count, sizeof(*rules), GFP_KERNEL);
	if (!rules)
		goto invalid;
	for_each_available_child_of_node(np, child) {
		if (i >= count)
			goto free_rules;
		ret = ems_read_service(child, &rules[i], model->nr_groups);
		if (ret)
			goto free_rules;
		for (j = 0; j < i; j++)
			if (rules[j].preference == rules[i].preference)
				goto free_rules;
		i++;
	}
	model->services = rules;
	model->nr_services = i;
	goto out_node;

free_rules:
	of_node_put(child);
	for (j = 0; j <= i && j < count; j++) {
		kfree(rules[j].normal.masks);
		kfree(rules[j].light.masks);
		kfree(rules[j].heavy.masks);
	}
	kfree(rules);
invalid:
	pr_warn("EMS: ignoring unavailable or invalid prefer-perf-service table\n");
out_node:
	of_node_put(np);
}
