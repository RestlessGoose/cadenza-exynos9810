// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos platform boost registry, from Samsung eHMP in the Cadenza N960F
 * OSRC import. Shared by the legacy and native dispatchers; driver callers
 * and the legacy sysfs ABI retain their original names.
 */
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>

#include "sched.h"
#include <linux/exynos_sched_boost.h>

#ifdef CONFIG_SCHED_EHMP
#include <trace/events/ehmp.h>
#endif

static unsigned long gb_value = 0;
static unsigned long gb_max_value = 0;
static struct plist_head gb_list = PLIST_HEAD_INIT(gb_list);

static DEFINE_SPINLOCK(gb_lock);

static int gb_qos_max_value(void)
{
	return plist_last(&gb_list)->prio;
}

void gb_qos_update_request(struct gb_qos_request *req, u32 new_value)
{
	unsigned long flags;

	if (READ_ONCE(req->node.prio) == new_value)
		return;

	spin_lock_irqsave(&gb_lock, flags);

	if (req->active)
		plist_del(&req->node, &gb_list);
	else
		req->active = 1;

	plist_node_init(&req->node, new_value);
	plist_add(&req->node, &gb_list);

	WRITE_ONCE(gb_value, gb_max_value * gb_qos_max_value() / 100);
#ifdef CONFIG_SCHED_EHMP
	trace_ehmp_global_boost(req->name, new_value);
#endif

	spin_unlock_irqrestore(&gb_lock, flags);
}

/**********************************************************************
 * Global boost                                                       *
 **********************************************************************/
static struct gb_qos_request gb_req_user =
{
	.name = "ehmp_gb_req_user",
};

static ssize_t show_global_boost(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct gb_qos_request *req;
	unsigned long flags;
	int count = 0;

	spin_lock_irqsave(&gb_lock, flags);
	plist_for_each_entry(req, &gb_list, node)
		count += scnprintf(buf + count, PAGE_SIZE - count, "%s : %d\n",
				   req->name, req->node.prio);
	spin_unlock_irqrestore(&gb_lock, flags);
	return count;
}

static ssize_t store_global_boost(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf,
		size_t count)
{
	int input;

	if (kstrtoint(buf, 10, &input) || input < 0)
		return -EINVAL;

	gb_qos_update_request(&gb_req_user, input);

	return count;
}

struct kobj_attribute exynos_global_boost_attr =
__ATTR(global_boost, 0644, show_global_boost, store_global_boost);


/**********************************************************************
 * Ensure performance of cpufreq                                      *
 **********************************************************************/
static int cpufreq_domain_count;

static const int ensure_perf_classes[] = {
	PM_QOS_CLUSTER0_FREQ_MIN,
	PM_QOS_CLUSTER1_FREQ_MIN,
};

static struct pm_qos_request *ensure_perf_qos;

static ssize_t show_ensure_perf(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	int i, ret = 0, domains = smp_load_acquire(&cpufreq_domain_count);

	for (i = 0; i < domains; i++)
		ret += scnprintf(buf + ret, PAGE_SIZE - ret,
			"[domain%d] requested value : %d, class value : %d\n",
			i, pm_qos_read_req_value(ensure_perf_classes[i], &ensure_perf_qos[i]),
			pm_qos_request(ensure_perf_classes[i]));

	return ret;
}

static ssize_t store_ensure_perf(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf,
		size_t count)
{
	int domain, value;

	if (!sscanf(buf, "%d %d", &domain, &value))
		return -EINVAL;

	if (value < 0 || domain < 0 || domain >= smp_load_acquire(&cpufreq_domain_count))
		return -EINVAL;

	pm_qos_update_request(&ensure_perf_qos[domain], value);

	return count;
}

struct kobj_attribute exynos_ensure_perf_attr =
__ATTR(ensure_perf_cpufreq, 0644, show_ensure_perf, store_ensure_perf);

extern int exynos_cpufreq_domain_count(void);
static int init_ensure_perf(void)
{
	int i, count = exynos_cpufreq_domain_count();

	if (count <= 0 || count > ARRAY_SIZE(ensure_perf_classes))
		return -ENODEV;

	ensure_perf_qos = kcalloc(count, sizeof(*ensure_perf_qos), GFP_KERNEL);
	if (!ensure_perf_qos)
		return -ENOMEM;

	for (i = 0; i < count; i++)
		pm_qos_add_request(&ensure_perf_qos[i], ensure_perf_classes[i], 0);
	smp_store_release(&cpufreq_domain_count, count);
	return 0;
}
late_initcall(init_ensure_perf);


#ifdef CONFIG_CGROUP_SCHEDTUNE
static ssize_t show_kernel_prefer_perf(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	int i, len = 0;

	for (i = 0; i < STUNE_GROUP_COUNT; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%d ", kernel_prefer_perf(i));
	return len + scnprintf(buf + len, PAGE_SIZE - len, "\n");
}

struct kobj_attribute exynos_kernel_prefer_perf_attr =
	__ATTR(kernel_prefer_perf, 0444, show_kernel_prefer_perf, NULL);
#endif

#ifndef CONFIG_SCHED_EHMP
static struct attribute *exynos_ems_compat_attrs[] = {
	&exynos_global_boost_attr.attr,
	&exynos_ensure_perf_attr.attr,
#ifdef CONFIG_CGROUP_SCHEDTUNE
	&exynos_kernel_prefer_perf_attr.attr,
#endif
	NULL,
};

static const struct attribute_group exynos_ems_compat_group = {
	.attrs = exynos_ems_compat_attrs,
};

static int __init ems_init_boost_compat(void)
{
	struct kobject *kobj;
	int ret;

	kobj = kobject_create_and_add("ehmp", kernel_kobj);
	if (!kobj)
		return -ENOMEM;
	ret = sysfs_create_group(kobj, &exynos_ems_compat_group);
	if (ret)
		kobject_put(kobj);
	return ret;
}
late_initcall(ems_init_boost_compat);
#endif

#define BOOT_BOOST_DURATION 40000000	/* microseconds */
unsigned long global_boost(void)
{
	u64 now = ktime_to_us(ktime_get());

	if (now < BOOT_BOOST_DURATION)
		return gb_max_value;

	return READ_ONCE(gb_value);
}

int find_second_max_cap(void)
{
	struct sched_domain *sd;
	struct sched_group *sg;
	int max_cap = 0, second_max_cap = 0;

	rcu_read_lock();

	sd = rcu_dereference(per_cpu(sd_ea, 0));
	if (!sd)
		goto unlock;

	sg = sd->groups;
	do {
		int i;

		for_each_cpu(i, sched_group_cpus(sg)) {
			if (max_cap < cpu_rq(i)->cpu_capacity_orig) {
				second_max_cap = max_cap;
				max_cap = cpu_rq(i)->cpu_capacity_orig;
			}
		}
	} while (sg = sg->next, sg != sd->groups);

unlock:
	rcu_read_unlock();

	return second_max_cap;
}

static int __init init_global_boost(void)
{
	gb_max_value = find_second_max_cap() + 1;

	return 0;
}
pure_initcall(init_global_boost);
