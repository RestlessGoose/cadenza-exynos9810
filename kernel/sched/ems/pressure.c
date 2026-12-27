// SPDX-License-Identifier: GPL-2.0
/*
 * Domain-scoped LBT inspired by N975F 4.14.113
 * kernel/sched/{fair.c,ems/load_balance.c}. Cadenza's masks may be
 * reduced while retrying pinned tasks, so only complete scans clear.
 */
#include <linux/kobject.h>
#include <linux/of.h>
#include <linux/sysfs.h>

#include "../sched.h"
#include "native-policy.h"
#include "pressure.h"
#include "util.h"

static unsigned int pressure_ratios;

unsigned int ems_pressure_ratios(void)
{
	return READ_ONCE(pressure_ratios);
}

static ssize_t ems_lbt_ratios_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	unsigned int ratios = ems_pressure_ratios();

	return scnprintf(buf, PAGE_SIZE, "%u %u\n", ratios & 0xff, ratios >> 8);
}

static ssize_t ems_lbt_ratios_store(struct kobject *kobj,
				    struct kobj_attribute *attr,
				    const char *buf, size_t count)
{
	unsigned int local, cross;
	char extra;

	if (sscanf(buf, "%u %u %c", &local, &cross, &extra) != 2 ||
	    local > 100 || cross > 100)
		return -EINVAL;
	WRITE_ONCE(pressure_ratios, local | (cross << 8));
	return count;
}

static struct kobj_attribute ems_lbt_ratios_attr = __ATTR_RW(ems_lbt_ratios);

static int __init ems_lbt_sysfs_init(void)
{
	return sysfs_create_file(kernel_kobj, &ems_lbt_ratios_attr.attr);
}
late_initcall(ems_lbt_sysfs_init);

static struct sched_domain_shared *ems_pressure_shared(struct sched_domain *sd)
{
	return sd && !(sd->flags & SD_OVERLAP) ? sd->shared : NULL;
}

u64 ems_pressure_snapshot(struct sched_domain *sd)
{
	struct sched_domain_shared *shared = ems_pressure_shared(sd);

	return shared ? atomic64_read_acquire(&shared->ems_pressure_events) : 0;
}

bool ems_domain_busy(struct sched_domain *sd)
{
	struct sched_domain_shared *shared = ems_pressure_shared(sd);
	u64 scanned;

	if (!shared)
		return false;

	scanned = atomic64_read_acquire(&shared->ems_pressure_scanned);
	return scanned != atomic64_read(&shared->ems_pressure_events);
}

void ems_pressure_scan(struct sched_domain *sd, u64 token, bool busy, bool complete)
{
	struct sched_domain_shared *shared = ems_pressure_shared(sd);

	if (!shared)
		return;

	if (busy) {
		atomic64_inc_return(&shared->ems_pressure_events);
	} else if (complete) {
		/*
		 * Acknowledge only events observed before sampling the CPUs.
		 * A positive update during the scan remains pending. Concurrent
		 * scans can also leave an older acknowledgement, which
		 * conservatively keeps balancing available until a later scan.
		 */
		atomic64_set_release(&shared->ems_pressure_scanned, token);
	}
}

static void ems_pressure_values_for(int cpu, const struct ems_group *group,
				    const struct ems_state_range *range,
				    unsigned long *util, unsigned long *orig,
				    unsigned long *fair)
{
	if (!group || !range) {
		*util = *orig = *fair = 0;
		return;
	}

	*orig = range->ceiling;
	*fair = ems_cpu_budget(group, cpu_rq(cpu), range, 0).fair;
	*util = ems_cfs_util(group, cpu, NULL, 0, false, range);
}

void ems_pressure_values(int cpu, unsigned long *util, unsigned long *orig,
			  unsigned long *fair)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_group *group = model ? ems_group_for_cpu(model, cpu) : NULL;
	struct ems_state_range range;
	const struct ems_state_range *sampled =
		group && ems_sample_range(group, cpu, &range) ? &range : NULL;

	ems_pressure_values_for(cpu, group, sampled, util, orig, fair);
}

static bool ems_domain_pressure(const struct ems_model *model, int cpu,
				struct sched_domain *sd, unsigned int ratios,
				unsigned long util, unsigned long orig, unsigned long fair)
{
	bool local = cpumask_subset(sched_domain_span(sd), cpu_coregroup_mask(cpu));
	unsigned int override = local ? ratios & 0xff : ratios >> 8;

	if (!override && model && (unsigned int)sd->level < EMS_LBT_MAX_LEVELS &&
	    model->lbt[sd->level].configured && orig && fair)
		return ems_lbt_ratio_pressure(util, local ? orig : fair,
					      model->lbt[sd->level].ratio[cpu]);

	return ems_lbt_configured_pressure(util, orig, fair, local, ratios);
}

bool ems_cpu_pressure(int cpu, struct sched_domain *sd, unsigned int ratios)
{
	const struct ems_model *model = ems_model_get();
	const struct ems_group *group = model ? ems_group_for_cpu(model, cpu) : NULL;
	struct ems_state_range range;
	const struct ems_state_range *sampled =
		group && ems_sample_range(group, cpu, &range) ? &range : NULL;
	unsigned long util, orig, fair;

	ems_pressure_values_for(cpu, group, sampled, &util, &orig, &fair);
	return ems_domain_pressure(model, cpu, sd, ratios, util, orig, fair);
}

void ems_pressure_update_cpu_range(struct rq *rq, const struct ems_model *model,
				   const struct ems_group *group,
				   const struct ems_state_range *range)
{
	unsigned int cpu = cpu_of(rq), ratios = ems_pressure_ratios();
	unsigned long util, orig, fair;
	struct sched_domain *sd;

	if (!cpu_active(cpu))
		return;
	ems_pressure_values_for(cpu, group, range, &util, &orig, &fair);
	rcu_read_lock();
	for_each_domain(cpu, sd) {
		if (ems_domain_pressure(model, cpu, sd, ratios, util, orig, fair))
			ems_pressure_scan(sd, 0, true, false);
	}
	rcu_read_unlock();
}

void ems_pressure_update_cpu(struct rq *rq)
{
	unsigned int cpu = cpu_of(rq);
	const struct ems_model *model;
	const struct ems_group *group;
	struct ems_state_range range;
	const struct ems_state_range *sampled;

	if (!cpu_active(cpu))
		return;
	model = ems_model_get();
	group = model ? ems_group_for_cpu(model, cpu) : NULL;
	sampled = group && ems_sample_range(group, cpu, &range) ? &range : NULL;
	ems_pressure_update_cpu_range(rq, model, group, sampled);
}

/* Donor load_balance.c:parse_lbt_overutil(), with a validated partition per level. */
void ems_read_lbt(struct ems_model *model)
{
	struct device_node *node = of_find_node_by_path("/cpus/ems/lbt");
	unsigned int level;

	if (!node)
		return;
	for (level = 0; of_device_is_available(node) && level < EMS_LBT_MAX_LEVELS; level++) {
		struct ems_lbt_level *config = &model->lbt[level];
		struct device_node *child;
		cpumask_t covered;
		char name[24];
		int i, count;

		snprintf(name, sizeof(name), "overutil-level%u", level);
		child = of_get_child_by_name(node, name);
		if (!child)
			continue;

		cpumask_clear(&covered);
		count = of_property_count_strings(child, "cpus");
		if (!of_device_is_available(child) || count <= 0 || count > num_possible_cpus() ||
		    count != of_property_count_u32_elems(child, "ratio"))
			goto put_child;
		for (i = 0; i < count; i++) {
			cpumask_t mask;
			const char *cpus;
			u32 ratio;
			int cpu;

			if (of_property_read_string_index(child, "cpus", i, &cpus) ||
			    of_property_read_u32_index(child, "ratio", i, &ratio) || ratio > 100 ||
			    cpulist_parse(cpus, &mask) || cpumask_empty(&mask) ||
			    !cpumask_subset(&mask, cpu_possible_mask) ||
			    cpumask_intersects(&mask, &covered))
				goto put_child;
			for_each_cpu(cpu, &mask)
				config->ratio[cpu] = ratio;
			cpumask_or(&covered, &covered, &mask);
		}
		config->configured = cpumask_equal(&covered, cpu_possible_mask);
put_child:
		of_node_put(child);
	}
	of_node_put(node);
}
