// SPDX-License-Identifier: GPL-2.0
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/hrtimer.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include <soc/samsung/cadenza-power-envelope.h>

#include "../sched.h"
#include "util.h"

#define CL1_SAMPLE_NS	(10 * NSEC_PER_MSEC)
#define CL1_STALE_NS	(3 * CL1_SAMPLE_NS)
#define CL1_QUIET_NS	(4 * CL1_SAMPLE_NS)
#define CL1_ENTER_PCT	25
#define CL1_EXIT_PCT	15

enum cl1_tier {
	CL1_SINGLE,
	CL1_DUAL_OR_TRIPLE,
	CL1_QUAD,
	CL1_TIERS,
};

struct cl1_history {
	u64 last_sample, quiet_since;
	enum cl1_tier tier, quiet_tier;
};

enum cl1_event {
	CL1_SAMPLE,
	CL1_ENVELOPE,
	CL1_QOS,
};

static const struct ems_group *cl1_group;
static unsigned int cl1_limits[CL1_TIERS];
static struct pm_qos_request cl1_request;
static struct hrtimer cl1_timer;
static cpumask_t cl1_busy;
static struct cl1_history cl1_history = { .tier = CL1_QUAD };
static DEFINE_MUTEX(cl1_lock);
static unsigned long cl1_events;
static bool cl1_enabled, cl1_sampling, cl1_suspended, cl1_voting;
static bool cl1_refresh_policy;

static bool cl1_util_busy(struct ems_class_util util, const unsigned int *cap,
			  bool busy)
{
	u64 scaled = 100 * ((u64)util.value[EMS_USS] * cap[EMS_SSE] +
			    (u64)util.value[EMS_SSE] * cap[EMS_USS]);
	u64 full = (u64)cap[EMS_USS] * cap[EMS_SSE];

	return busy ? scaled > CL1_EXIT_PCT * full : scaled >= CL1_ENTER_PCT * full;
}

static enum cl1_tier cl1_next_tier(struct cl1_history *history, int sample, u64 now)
{
	if (sample < 0)
		sample = CL1_QUAD;
	history->last_sample = now;

	if (sample >= history->tier) {
		history->quiet_since = 0;
		return sample;
	}
	if (!history->quiet_since || sample != history->quiet_tier) {
		history->quiet_tier = sample;
		history->quiet_since = now;
	} else if (now - history->quiet_since >= CL1_QUIET_NS) {
		history->quiet_since = 0;
		return sample;
	}
	return history->tier;
}

static enum cl1_tier cl1_count_tier(unsigned int count)
{
	if (count >= 4)
		return CL1_QUAD;
	return count >= 2 ? CL1_DUAL_OR_TRIPLE : CL1_SINGLE;
}

static bool cl1_sampling_useful(unsigned int cpu, enum cl1_tier reachable)
{
	unsigned int ceiling = cadenza_pe_ceiling(cpu);

	return ceiling > cl1_limits[reachable];
}

static int cl1_sample(const struct cpumask *online)
{
	struct cpumask busy;
	int cpu;

	cpumask_clear(&busy);
	for_each_cpu(cpu, online) {
		struct rq *rq = cpu_rq(cpu);
		u64 stamp = READ_ONCE(rq->cfs.avg.last_update_time);
		u64 pelt_clock = READ_ONCE(rq->clock_task_mult);
		u64 rq_time = __rq_clock_broken(rq);
		struct ems_class_util util = ems_cfs_class_util(cpu, NULL);

		if (READ_ONCE(rq->rt.rt_nr_running) || READ_ONCE(rq->dl.dl_nr_running)) {
			cpumask_set_cpu(cpu, &busy);
			continue;
		}

		/* Allow for 2x PELT and idle CPUs that stop publishing. */
		if (!stamp || cpu_clock(cpu) - rq_time > CL1_STALE_NS ||
		    pelt_clock - stamp > 2 * CL1_STALE_NS) {
			if (!idle_cpu(cpu))
				return -EAGAIN;
			continue;
		}

		if (cl1_util_busy(util, cl1_group->class_max,
				  cpumask_test_cpu(cpu, &cl1_busy)))
			cpumask_set_cpu(cpu, &busy);
	}

	cpumask_copy(&cl1_busy, &busy);
	return cl1_count_tier(cpumask_weight(&busy));
}

static void cl1_vote(enum cl1_tier tier)
{
	if (cl1_voting && tier == cl1_history.tier)
		return;
	pm_qos_update_request(&cl1_request, cl1_limits[tier]);
	cl1_history.tier = tier;
	cl1_voting = true;
}

static void cl1_reset(void)
{
	cl1_history.last_sample = 0;
	cl1_history.quiet_since = 0;
	cpumask_copy(&cl1_busy, &cl1_group->possible_cpus);
}

static void cl1_park(void)
{
	if (cl1_sampling) {
		hrtimer_cancel(&cl1_timer);
		clear_bit(CL1_SAMPLE, &cl1_events);
		cl1_sampling = false;
	}
	cl1_reset();
}

static bool cl1_uses_schedutil(unsigned int cpu)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);
	bool schedutil;

	if (!policy)
		return false;
	down_read(&policy->rwsem);
	schedutil = policy->governor && !strcmp(policy->governor->name, "schedutil");
	up_read(&policy->rwsem);
	cpufreq_cpu_put(policy);
	return schedutil;
}

static void cl1_sample_at(const struct cpumask *online, u64 now)
{
	int sample = -EAGAIN;

	if (!cl1_history.last_sample || now - cl1_history.last_sample <= CL1_STALE_NS)
		sample = cl1_sample(online);
	if (sample < 0)
		cpumask_copy(&cl1_busy, &cl1_group->possible_cpus);
	cl1_vote(cl1_next_tier(&cl1_history, sample, now));
}

static void cl1_update_work(struct work_struct *work)
{
	unsigned long events = xchg(&cl1_events, 0);
	struct cpumask online;
	enum cl1_tier reachable;
	unsigned int cpu;

	mutex_lock(&cl1_lock);
	if (!cl1_enabled || cl1_suspended)
		goto unlock;

	get_online_cpus();
	cpumask_and(&online, &cl1_group->possible_cpus, cpu_online_mask);
	cpu = cpumask_first(&online);
	reachable = cl1_count_tier(cpumask_weight(&online));

	if (cpu >= nr_cpu_ids || !cl1_uses_schedutil(cpu)) {
		cl1_park();
		if (cl1_voting) {
			pm_qos_update_request(&cl1_request, PM_QOS_DEFAULT_VALUE);
			cl1_voting = false;
		}
	} else if (!cpumask_subset(&online, cpu_active_mask)) {
		cl1_park();
		cl1_vote(CL1_QUAD);
	} else if (!cl1_sampling_useful(cpu, reachable)) {
		cl1_park();
		cl1_vote(reachable);
	} else if (!cl1_sampling || (events & BIT(CL1_ENVELOPE))) {
		cl1_reset();
		cl1_vote(CL1_QUAD);
		if (!cl1_sampling) {
			cl1_sampling = true;
			hrtimer_start(&cl1_timer, ns_to_ktime(CL1_SAMPLE_NS), HRTIMER_MODE_REL);
		}
	} else if (events & BIT(CL1_SAMPLE)) {
		cl1_sample_at(&online, ktime_get_ns());
	}

	/* Refresh even on relaxation, where the ACME notifier needn't scale. */
	if (events & BIT(CL1_QOS))
		cl1_refresh_policy = true;
	if (cl1_refresh_policy && (events & (BIT(CL1_QOS) | BIT(CL1_ENVELOPE))) &&
	    cpu < nr_cpu_ids && cpu_active(cpu))
		cl1_refresh_policy = cpufreq_update_policy(cpu) != 0;
	put_online_cpus();
unlock:
	mutex_unlock(&cl1_lock);
}
static DECLARE_WORK(cl1_work, cl1_update_work);

static void cl1_queue(enum cl1_event event)
{
	set_bit(event, &cl1_events);
	queue_work(system_unbound_wq, &cl1_work);
}

void ems_cl1_budget_governor_changed(unsigned int cpu)
{
	if (smp_load_acquire(&cl1_enabled) && cpumask_test_cpu(cpu, &cl1_group->possible_cpus))
		cl1_queue(CL1_ENVELOPE);
}

static enum hrtimer_restart cl1_tick(struct hrtimer *timer)
{
	cl1_queue(CL1_SAMPLE);
	hrtimer_forward_now(timer, ns_to_ktime(CL1_SAMPLE_NS));
	return HRTIMER_RESTART;
}

static int cl1_topology_event(struct notifier_block *nb, unsigned long action,
			      void *data)
{
#ifndef CONFIG_CADENZA_POWER_ENVELOPE
	if ((action & ~CPU_TASKS_FROZEN) != CPU_ONLINE &&
	    (action & ~CPU_TASKS_FROZEN) != CPU_DEAD)
		return NOTIFY_OK;
	if (!cpumask_test_cpu((unsigned long)data, &cl1_group->possible_cpus))
		return NOTIFY_OK;
#endif
	cl1_queue(CL1_ENVELOPE);
	return NOTIFY_OK;
}
static struct notifier_block cl1_topology_nb = { .notifier_call = cl1_topology_event };

static int cl1_register_topology_notifier(void)
{
#ifdef CONFIG_CADENZA_POWER_ENVELOPE
	return cadenza_pe_register_notifier(&cl1_topology_nb);
#else
	return register_hotcpu_notifier(&cl1_topology_nb);
#endif
}

static void cl1_unregister_topology_notifier(void)
{
#ifdef CONFIG_CADENZA_POWER_ENVELOPE
	cadenza_pe_unregister_notifier(&cl1_topology_nb);
#else
	unregister_hotcpu_notifier(&cl1_topology_nb);
#endif
}

static int cl1_qos_event(struct notifier_block *nb, unsigned long action, void *data)
{
	cl1_queue(CL1_QOS);
	return NOTIFY_OK;
}
static struct notifier_block cl1_qos_nb = {
	.notifier_call = cl1_qos_event,
	.priority = INT_MAX,
};

static int cl1_pm_event(struct notifier_block *nb, unsigned long action, void *data)
{
	mutex_lock(&cl1_lock);
	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		cl1_suspended = true;
		cl1_park();
		if (cl1_voting)
			cl1_vote(CL1_QUAD);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		cl1_suspended = false;
		cl1_queue(CL1_QOS);
		break;
	}
	mutex_unlock(&cl1_lock);
	return NOTIFY_OK;
}
static struct notifier_block cl1_pm_nb = {
	.notifier_call = cl1_pm_event,
	.priority = INT_MAX,
};

static bool cl1_read_limits(const struct ems_group *group)
{
	const char *prop = "cadenza,workload-max-khz";
	struct device_node *node;
	unsigned int i, opp, qos;
	bool valid = false;

	for_each_node_by_type(node, "cpufreq-domain") {
		if (of_property_read_u32(node, "pm_qos-max-class", &qos) ||
		    qos != group->qos_max_class || !of_find_property(node, prop, NULL))
			continue;
		valid = of_property_count_u32_elems(node, prop) == CL1_TIERS &&
			!of_property_read_u32_array(node, prop, cl1_limits, CL1_TIERS);
		of_node_put(node);
		break;
	}
	if (!node)
		return false;
	if (!valid || cl1_limits[CL1_SINGLE] < cl1_limits[CL1_DUAL_OR_TRIPLE] ||
	    cl1_limits[CL1_DUAL_OR_TRIPLE] < cl1_limits[CL1_QUAD])
		goto invalid;
	for (i = 0; i < CL1_TIERS; i++) {
		for (opp = 0; opp < group->nr_opps; opp++)
			if (cl1_limits[i] == group->opps[opp].freq)
				break;
		if (opp == group->nr_opps)
			goto invalid;
	}
	return true;

invalid:
	pr_warn("EMS: invalid CL1 workload budget tiers\n");
	return false;
}

void ems_cl1_budget_start(const struct ems_model *model)
{
	const struct ems_group *group;
	unsigned int i;
	int ret;

	for (i = 0; i < model->nr_groups; i++)
		if (model->groups[i].qos_max_class == PM_QOS_CLUSTER1_FREQ_MAX)
			break;
	if (i == model->nr_groups)
		return;
	group = &model->groups[i];
	if (!ems_group_calibrated(group) || !cl1_read_limits(group))
		return;

	cl1_group = group;
	cpumask_copy(&cl1_busy, &group->possible_cpus);
	hrtimer_init(&cl1_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	cl1_timer.function = cl1_tick;
	lock_system_sleep();
	mutex_lock(&cl1_lock);
	/* Queue before ACME can stop the chain on a failed transition. */
	ret = pm_qos_add_notifier(PM_QOS_CLUSTER1_FREQ_MAX, &cl1_qos_nb);
	if (ret)
		goto unlock;
	ret = cl1_register_topology_notifier();
	if (ret)
		goto remove_qos;
	ret = register_pm_notifier(&cl1_pm_nb);
	if (ret)
		goto remove_topology;
	pm_qos_add_request(&cl1_request, PM_QOS_CLUSTER1_FREQ_MAX, PM_QOS_DEFAULT_VALUE);
	smp_store_release(&cl1_enabled, true);
	cl1_queue(CL1_QOS);
	goto unlock;

remove_topology:
	cl1_unregister_topology_notifier();
remove_qos:
	pm_qos_remove_notifier(PM_QOS_CLUSTER1_FREQ_MAX, &cl1_qos_nb);
unlock:
	mutex_unlock(&cl1_lock);
	unlock_system_sleep();
	if (ret)
		pr_warn("EMS: CL1 workload budget unavailable: %d\n", ret);
}
