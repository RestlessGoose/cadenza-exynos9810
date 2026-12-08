// SPDX-License-Identifier: GPL-2.0
/*
 * Periodic Active Ratio Tracking, adapted from Samsung N975F Android 12
 * OSRC (Linux 4.14.113), kernel/sched/ems/multi_load.c.
 *
 * Original multi_load.c copyright (C) 2018 Samsung Electronics Co., Ltd.
 */
#include <linux/kobject.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/timekeeping.h>

#include <asm/cputype.h>
#include <asm/smp_plat.h>

#include "../sched.h"

static unsigned int low_patten_count = 3;
static unsigned int low_patten_thres = SCHED_CAPACITY_SCALE;
static unsigned int low_patten_stdev = 200;

static unsigned int part_ratio(u64 active)
{
	return div64_u64(active << SCHED_CAPACITY_SHIFT, PART_PERIOD_NS);
}

static void part_statistics(struct ems_part *part)
{
	unsigned int sum = 0, maximum = 0, pair_sum = 0, count = 0;
	unsigned int mean, variance = 0;
	int i;

	for (i = 0; i < PART_HISTORY_SIZE; i += 2) {
		unsigned int first = part->history[i];
		unsigned int second = part->history[i + 1];
		unsigned int pair = first + second;

		sum += pair;
		maximum = max(maximum, max(first, second));
		if (pair) {
			pair_sum += pair;
			count++;
		}
	}
	part->average = sum / PART_HISTORY_SIZE;
	part->maximum = maximum;
	part->estimate = 0;
	part->deviation = 0;

	if (count <= 1)
		return;
	mean = pair_sum / count;
	for (i = 0; i < PART_HISTORY_SIZE; i += 2) {
		int pair = part->history[i] + part->history[i + 1];
		int diff = pair - (int)mean;

		if (pair)
			variance += diff * diff;
	}
	part->deviation = int_sqrt(variance / (count - 1));
	if (count >= READ_ONCE(low_patten_count) &&
	    mean <= READ_ONCE(low_patten_thres) &&
	    part->deviation <= READ_ONCE(low_patten_stdev))
		part->estimate = mean / 2;
}

static void part_push_history(struct ems_part *part, u64 periods)
{
	unsigned int filled = part->running ? SCHED_CAPACITY_SCALE : 0;

	/*
	 * The first completed period may be partial. When the gap fills more
	 * than the ring, skip overwritten entries but keep the donor's ring
	 * position, including the alignment of adjacent pairs.
	 */
	part->last = (part->last + 1) % PART_HISTORY_SIZE;
	part->history[part->last] = part->recent;
	periods--;
	if (periods > PART_HISTORY_SIZE) {
		u64 skipped;

		div64_u64_rem(periods - PART_HISTORY_SIZE, PART_HISTORY_SIZE,
			      &skipped);
		part->last = (part->last + skipped) % PART_HISTORY_SIZE;
		periods = PART_HISTORY_SIZE;
	}
	while (periods--) {
		part->last = (part->last + 1) % PART_HISTORY_SIZE;
		part->history[part->last] = filled;
	}
	part_statistics(part);
}

static void part_account(struct ems_part *part, u64 now)
{
	u64 periods, remainder;

	if (now < part->updated)
		return;
	if (part->boosted && now - part->boost_start > PART_BOOST_NS)
		part->boosted = false;

	periods = div64_u64_rem(now - part->period_start, PART_PERIOD_NS,
				 &remainder);
	if (part->running) {
		u64 end = part->period_start + PART_PERIOD_NS;

		part->active_ns += min(now, end) - part->updated;
		part->recent = part_ratio(part->active_ns);
	}

	if (periods) {
		part_push_history(part, periods);
		part->generation += periods;
		part->active_ns = part->running ? remainder : 0;
		part->recent = part_ratio(part->active_ns);
		part->period_start = now - remainder;
	}
	part->updated = now;
}

static void part_begin(struct ems_part *part, u64 now, bool running)
{
	part->period_start = now;
	part->updated = now;
	part->running = running;
	part->initialized = true;
}

/* Producers and the local schedutil hook are serialized by rq->lock. */
void ems_part_start(struct rq *rq)
{
	if (!rq->part.initialized && !rq->part.offline)
		part_begin(&rq->part, ktime_get_ns(), rq->nr_running != 0);
}

void ems_part_transition(struct rq *rq, bool running)
{
	struct ems_part *part = &rq->part;
	u64 now;

	if (part->offline)
		return;
	now = ktime_get_ns();
	if (!part->initialized)
		part_begin(part, now, rq->nr_running != 0);

	part_account(part, now);
	part->running = running;
}

void ems_part_fork(struct rq *rq)
{
	struct ems_part *part = &rq->part;

	ems_part_start(rq);
	if (!part->initialized)
		return;
	part->boost_start = ktime_get_ns();
	part->boosted = true;
}

void ems_part_stop(struct rq *rq)
{
	rq->part = (struct ems_part) { .epoch = rq->part.epoch + 1, .offline = true };
}

void ems_part_restart(struct rq *rq)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&rq->lock, flags);
	rq->part = (struct ems_part) { .epoch = rq->part.epoch + 1 };
	raw_spin_unlock_irqrestore(&rq->lock, flags);
}

enum part_policy {
	PART_RECENT,
	PART_MAX,
	PART_MAX_RECENT_MAX,
	PART_LAST,
	PART_MAX_RECENT_LAST,
	PART_MAX_RECENT_AVG,
	PART_POLICY_COUNT,
};

static const char * const part_policies[] = {
	[PART_RECENT] = "RECENT",
	[PART_MAX] = "MAX",
	[PART_MAX_RECENT_MAX] = "MAX_RECENT_MAX",
	[PART_LAST] = "LAST",
	[PART_MAX_RECENT_LAST] = "MAX_RECENT_LAST",
	[PART_MAX_RECENT_AVG] = "MAX_RECENT_AVG",
};

static unsigned int part_policy = PART_MAX_RECENT_LAST;
static unsigned int high_patten_thres = 700;
static unsigned int high_patten_stdev = 200;

/* Publish the limit and boost together, in Q10. Unconfigured CPUs have 0/0. */
static DEFINE_PER_CPU(unsigned int, part_config);
static DEFINE_MUTEX(part_config_lock);

#define PART_LIMIT(v)	((v) & 0xffff)
#define PART_BOOST(v)	((v) >> 16)
#define PART_CONFIG(limit, boost)	((limit) | ((boost) << 16))

static bool part_demand(const struct ems_part *part, unsigned int policy,
			unsigned int limit, unsigned int boost,
			unsigned long *util, unsigned long *max)
{
	unsigned int demand, ratio;

	if (!*max)
		return false;
	ratio = div64_ul((u64)*util * SCHED_CAPACITY_SCALE, *max);
	if (part->boosted && ratio < boost) {
		*util = boost;
		*max = SCHED_CAPACITY_SCALE;
		return true;
	}
	if (ratio > limit)
		return false;
	if (!part->running && (part->average < READ_ONCE(high_patten_thres) ||
			       part->deviation > READ_ONCE(high_patten_stdev))) {
		demand = 0;
		goto apply;
	}

	switch (policy) {
	case PART_RECENT:
		demand = part->recent;
		break;
	case PART_MAX:
		demand = part->maximum;
		break;
	case PART_MAX_RECENT_MAX:
		demand = max(part->recent, part->maximum);
		break;
	case PART_LAST:
		demand = part->history[part->last];
		break;
	case PART_MAX_RECENT_LAST:
		demand = max(part->recent, part->history[part->last]);
		break;
	case PART_MAX_RECENT_AVG:
		demand = max(part->recent, part->average);
		break;
	default:
		return false;
	}
	demand = min(max(demand, part->estimate), limit);
	if (ratio > demand)
		return false;

apply:
	*util = demand;
	*max = SCHED_CAPACITY_SCALE;
	return false;
}

bool ems_part_apply(struct rq *rq, unsigned long *util, unsigned long *max)
{
	struct ems_part *part = &rq->part;
	unsigned int config = READ_ONCE(per_cpu(part_config, cpu_of(rq)));

	if (!config || part->offline)
		return false;

	lockdep_assert_held(&rq->lock);
	ems_part_start(rq);
	/* Expire a fork boost and age NO_HZ history before using either. */
	part_account(part, ktime_get_ns());
	return part_demand(part, READ_ONCE(part_policy),
			   PART_LIMIT(config), PART_BOOST(config), util, max);
}

/* Snapshot and forecast describe the same local runqueue instant. */
bool ems_part_sample(struct rq *rq, u64 now, struct ems_part_snapshot *sample,
		     unsigned int depth,
		     unsigned long *util, unsigned long *max)
{
	struct ems_part *part = &rq->part;
	unsigned int config, i;

	lockdep_assert_held(&rq->lock);
	*sample = (struct ems_part_snapshot) {};
	if (part->offline)
		return false;
	if (!part->initialized)
		part_begin(part, now, rq->nr_running != 0);
	part_account(part, now);
	sample->valid = true;
	sample->running = part->running;
	sample->generation = part->generation;
	sample->epoch = part->epoch;
	sample->stamp = part->updated;
	sample->completed = min_t(u64, part->generation, PART_HISTORY_SIZE);
	for (i = 0; i < min(depth, sample->completed); i++)
		sample->history[i] = part->history[(part->last + PART_HISTORY_SIZE - i) %
						   PART_HISTORY_SIZE];

	config = READ_ONCE(per_cpu(part_config, cpu_of(rq)));
	return config && part_demand(part, READ_ONCE(part_policy),
				     PART_LIMIT(config), PART_BOOST(config), util, max);
}

/*
 * Exynos9810 non-SMT package topology comes from MPIDR Aff1, as in
 * store_cpu_topology(). The logical map covers possible CPUs at boot
 * even when the first sibling never came online.
 */
static unsigned int part_package(int cpu)
{
	return MPIDR_AFFINITY_LEVEL(cpu_logical_map(cpu), 1);
}

static bool part_read_ratio(struct device_node *node, const char *name, unsigned int *ratio)
{
	if (!of_find_property(node, name, NULL))
		return true;
	return of_property_count_u32_elems(node, name) == 1 &&
	       !of_property_read_u32(node, name, ratio) && *ratio <= 100;
}

static void part_parse_dt(void)
{
	struct device_node *node;
	cpumask_t covered;
	unsigned int index = 0;
	int cpu, sibling;

	node = of_find_node_by_path("/cpus/ems/part");
	if (!node)
		return;
	if (!of_device_is_available(node))
		goto put_node;

	cpumask_clear(&covered);
	for_each_possible_cpu(cpu) {
		struct device_node *group;
		unsigned int limit = 0, boost = 0;
		char name[24];

		if (cpumask_test_cpu(cpu, &covered))
			continue;
		snprintf(name, sizeof(name), "coregroup%u", index++);
		group = of_get_child_by_name(node, name);
		if (group && of_device_is_available(group) &&
		    (!part_read_ratio(group, "active-ratio-limit", &limit) ||
		     !part_read_ratio(group, "active-ratio-boost", &boost))) {
			pr_warn("EMS PART: ignoring invalid ratios for %s\n", name);
			limit = boost = 0;
		}
		of_node_put(group);
		limit = limit * SCHED_CAPACITY_SCALE / 100;
		boost = boost * SCHED_CAPACITY_SCALE / 100;
		for_each_possible_cpu(sibling) {
			if (part_package(sibling) != part_package(cpu))
				continue;
			WRITE_ONCE(per_cpu(part_config, sibling),
				   PART_CONFIG(limit, boost));
			cpumask_set_cpu(sibling, &covered);
		}
	}
put_node:
	of_node_put(node);
}

static ssize_t policy_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	unsigned int policy = READ_ONCE(part_policy);

	return scnprintf(buf, PAGE_SIZE, "%u. %s\n", policy, part_policies[policy]);
}

static ssize_t policy_store(struct kobject *kobj, struct kobj_attribute *attr,
			    const char *buf, size_t count)
{
	unsigned int policy;

	if (kstrtouint(buf, 10, &policy) || policy >= PART_POLICY_COUNT)
		return -EINVAL;
	WRITE_ONCE(part_policy, policy);
	return count;
}

static ssize_t policy_list_show(struct kobject *kobj, struct kobj_attribute *attr,
				char *buf)
{
	size_t len = 0;
	unsigned int i;

	for (i = 0; i < PART_POLICY_COUNT; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%u. %s\n",
				 i, part_policies[i]);
	return len;
}

#define PART_TUNABLE(name, max_value)					\
static ssize_t name##_show(struct kobject *kobj,			\
			   struct kobj_attribute *attr, char *buf)	\
{									\
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(name));	\
}									\
static ssize_t name##_store(struct kobject *kobj,			\
			    struct kobj_attribute *attr,			\
			    const char *buf, size_t count)		\
{									\
	unsigned int value;						\
									\
	if (kstrtouint(buf, 10, &value) || value > (max_value))		\
		return -EINVAL;						\
	WRITE_ONCE(name, value);					\
	return count;							\
}									\
static struct kobj_attribute name##_attr = __ATTR_RW(name)

PART_TUNABLE(high_patten_thres, SCHED_CAPACITY_SCALE);
PART_TUNABLE(high_patten_stdev, SCHED_CAPACITY_SCALE);
PART_TUNABLE(low_patten_count, PART_HISTORY_SIZE / 2);
PART_TUNABLE(low_patten_thres, SCHED_CAPACITY_SCALE * 2);
PART_TUNABLE(low_patten_stdev, SCHED_CAPACITY_SCALE);

static ssize_t part_ratio_show(char *buf, bool boost)
{
	int cpu;
	size_t len = 0;

	for_each_possible_cpu(cpu) {
		unsigned int config = READ_ONCE(per_cpu(part_config, cpu));

		len += scnprintf(buf + len, PAGE_SIZE - len, "cpu%d ratio:%3u\n",
				 cpu, boost ? PART_BOOST(config) : PART_LIMIT(config));
	}
	return len;
}

static ssize_t part_ratio_store(const char *buf, size_t count, bool boost)
{
	unsigned int cpu, ratio;
	int sibling;
	char extra;

	if (sscanf(buf, "%u %u %c", &cpu, &ratio, &extra) != 2 ||
	    cpu >= nr_cpu_ids || !cpu_possible(cpu) || ratio > SCHED_CAPACITY_SCALE)
		return -EINVAL;

	mutex_lock(&part_config_lock);
	for_each_possible_cpu(sibling) {
		unsigned int config;

		if (part_package(sibling) != part_package(cpu))
			continue;
		config = READ_ONCE(per_cpu(part_config, sibling));
		WRITE_ONCE(per_cpu(part_config, sibling),
			   boost ? PART_CONFIG(PART_LIMIT(config), ratio) :
				   PART_CONFIG(ratio, PART_BOOST(config)));
	}
	mutex_unlock(&part_config_lock);
	return count;
}

#define PART_RATIO_ATTR(name, boost)					\
static ssize_t name##_show(struct kobject *kobj,			\
			   struct kobj_attribute *attr, char *buf)	\
{									\
	return part_ratio_show(buf, boost);				\
}									\
static ssize_t name##_store(struct kobject *kobj,			\
			    struct kobj_attribute *attr,			\
			    const char *buf, size_t count)		\
{									\
	return part_ratio_store(buf, count, boost);			\
}									\
static struct kobj_attribute name##_attr = __ATTR_RW(name)

PART_RATIO_ATTR(active_ratio_limit, false);
PART_RATIO_ATTR(active_ratio_boost, true);

static ssize_t stats_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	size_t len = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		struct rq *rq = cpu_rq(cpu);
		struct ems_part sample;
		unsigned long flags;
		int i;

		raw_spin_lock_irqsave(&rq->lock, flags);
		sample = rq->part;
		raw_spin_unlock_irqrestore(&rq->lock, flags);
		if (sample.initialized)
			part_account(&sample, ktime_get_ns());

		len += scnprintf(buf + len, PAGE_SIZE - len,
				 "cpu%d initialized=%d offline=%d running=%d boosted=%d ",
				 cpu, sample.initialized, sample.offline || !cpu_online(cpu),
				 sample.running, sample.boosted);
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 "recent=%u avg=%u max=%u estimate=%u stdev=%u last=%u history=",
				 sample.recent, sample.average, sample.maximum,
				 sample.estimate, sample.deviation, sample.last);
		for (i = 0; i < PART_HISTORY_SIZE; i++)
			len += scnprintf(buf + len, PAGE_SIZE - len, "%s%u",
					 i ? "," : "", sample.history[i]);
		len += scnprintf(buf + len, PAGE_SIZE - len, "\n");
	}
	return len;
}

static struct kobj_attribute policy_attr = __ATTR_RW(policy);
static struct kobj_attribute policy_list_attr = __ATTR_RO(policy_list);
static struct kobj_attribute stats_attr = __ATTR_RO(stats);
static struct attribute *part_attrs[] = {
	&policy_attr.attr,
	&policy_list_attr.attr,
	&high_patten_thres_attr.attr,
	&high_patten_stdev_attr.attr,
	&low_patten_count_attr.attr,
	&low_patten_thres_attr.attr,
	&low_patten_stdev_attr.attr,
	&active_ratio_limit_attr.attr,
	&active_ratio_boost_attr.attr,
	&stats_attr.attr,
	NULL,
};

static const struct attribute_group part_attr_group = {
	.name = "part",
	.attrs = part_attrs,
};

static int __init part_init(void)
{
	struct kobject *ems;
	int ret;

	part_parse_dt();
	ems = kobject_create_and_add("ems", kernel_kobj);
	if (!ems)
		return -ENOMEM;
	ret = sysfs_create_group(ems, &part_attr_group);
	if (ret)
		kobject_put(ems);
	return ret;
}
late_initcall(part_init);
