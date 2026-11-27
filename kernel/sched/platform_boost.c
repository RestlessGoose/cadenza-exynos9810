// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos platform boost registry, from Samsung eHMP in the Cadenza N960F
 * OSRC import. Shared by the legacy and native dispatchers; driver callers
 * and the legacy sysfs ABI retain their original names.
 */
#include <linux/init.h>

#include "sched.h"
#include <linux/ehmp.h>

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

#ifdef CONFIG_SCHED_EHMP
ssize_t sched_show_global_boost(char *buf)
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
