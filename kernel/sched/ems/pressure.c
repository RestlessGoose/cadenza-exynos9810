// SPDX-License-Identifier: GPL-2.0
/*
 * Domain-scoped LBT inspired by N975F 4.14.113
 * kernel/sched/{fair.c,ems/load_balance.c}. Cadenza's masks may be
 * reduced while retrying pinned tasks, so only complete scans clear.
 */
#include <linux/kobject.h>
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

void ems_pressure_values(int cpu, unsigned long *util, unsigned long *orig,
			  unsigned long *fair)
{
	*orig = capacity_orig_of(cpu);
	*fair = capacity_of(cpu);
#ifdef CONFIG_SCHED_EMS_USS_SSE
	{
		const struct ems_model *model = ems_model_get();
		const struct ems_group *group = model ? ems_group_for_cpu(model, cpu) : NULL;

		if (ems_group_calibrated(group)) {
			unsigned int max_cap = ems_max_capacity(group);
			unsigned int legacy = ems_legacy_capacity(group);
			struct ems_class_util classes =
				ems_read_class_util(&cpu_rq(cpu)->cfs.avg.ems_running);

			*orig = div_u64((u64)*orig * max_cap, legacy);
			*fair = div_u64((u64)*fair * max_cap, legacy);
			*util = min_t(unsigned long, ems_uss_util(classes, group->class_max), max_cap);
			return;
		}
	}
#endif
	*util = cpu_util(cpu);
}

bool ems_cpu_pressure(int cpu, bool local, unsigned int ratios)
{
	unsigned long util, orig, fair;

	ems_pressure_values(cpu, &util, &orig, &fair);
	return ems_lbt_configured_pressure(util, orig, fair, local, ratios);
}

void ems_pressure_update_cpu(struct rq *rq)
{
	unsigned int cpu = cpu_of(rq), ratios = ems_pressure_ratios();
	unsigned long util, orig, fair;
	struct sched_domain *sd;

	if (!cpu_active(cpu))
		return;
	ems_pressure_values(cpu, &util, &orig, &fair);
	rcu_read_lock();
	for_each_domain(cpu, sd) {
		bool local = cpumask_subset(sched_domain_span(sd), cpu_coregroup_mask(cpu));

		if (ems_lbt_configured_pressure(util, orig, fair, local, ratios))
			ems_pressure_scan(sd, 0, true, false);
	}
	rcu_read_unlock();
}
