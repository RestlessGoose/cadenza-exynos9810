// SPDX-License-Identifier: GPL-2.0
/*
 * Electrical limits from Samsung's Exynos9810 hotplug governor.
 * ACME remains the owner of hardware frequency transitions.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/exynos-cpufreq.h>
#include <linux/of.h>
#include <linux/seq_file.h>
#include <linux/suspend.h>
#include <soc/samsung/cadenza-power-envelope.h>
#include <soc/samsung/cal-if.h>

#include "../../../kernel/sched/sched.h"
#include "cadenza-power-envelope-policy.h"

static struct cpumask pe_cpus, pe_reserved;
static DEFINE_RAW_SPINLOCK(pe_lock);
static unsigned int pe_limits[CADENZA_PE_MAX_CPUS + 1];
static unsigned int pe_board_max, pe_cal_id;
static unsigned int pe_count;
static bool pe_ready, pe_attempted, pe_boost, pe_suspended, pe_uncertain;
static atomic_t pe_rejected = ATOMIC_INIT(0);

static bool pe_big_cpu(unsigned int cpu)
{
	if (smp_load_acquire(&pe_ready))
		return cpumask_test_cpu(cpu, &pe_cpus);
	return !cpumask_test_cpu(cpu, cpu_coregroup_mask(0));
}

unsigned int cadenza_pe_quad_limit(void)
{
	return pe_limits[CADENZA_PE_MAX_CPUS];
}

bool cadenza_pe_has_boost(void)
{
	return smp_load_acquire(&pe_ready) && pe_limits[1] > cadenza_pe_quad_limit();
}

void cadenza_pe_allow_boost(bool enable)
{
	WRITE_ONCE(pe_boost, enable);
}

unsigned int cadenza_pe_ceiling(unsigned int cpu)
{
	unsigned int count, limit;

	if (!pe_big_cpu(cpu))
		return UINT_MAX;
	if (!smp_load_acquire(&pe_ready))
		return 0;

	count = smp_load_acquire(&pe_count);
	limit = cadenza_pe_limit(pe_limits, count, READ_ONCE(pe_boost) && !READ_ONCE(pe_uncertain),
				 READ_ONCE(pe_suspended));
	return min(limit, pe_board_max);
}

int cadenza_pe_validate_boot(unsigned int cpu)
{
	unsigned int limit;

	if (!pe_big_cpu(cpu))
		return 0;

	/* Secondary boot precedes ACME and continues to use firmware's boot OPP. */
	if (system_state == SYSTEM_BOOTING && !READ_ONCE(pe_attempted))
		return 0;

	limit = cadenza_pe_ceiling(cpu);
	if (limit && !READ_ONCE(pe_uncertain) && cpumask_test_cpu(cpu, &pe_reserved) &&
	    cadenza_pe_rate_safe(cal_dfs_get_rate(pe_cal_id), limit))
		return 0;

	atomic_inc(&pe_rejected);
	pr_warn_ratelimited("cadenza-pe: refused CPU%u startup (ceiling %u kHz)\n",
			    cpu, limit);
	return -EBUSY;
}

int cadenza_pe_validate_scale(unsigned int cpu, unsigned int target)
{
	unsigned int limit = cadenza_pe_ceiling(cpu);

	if (target <= limit)
		return 0;

	atomic_inc(&pe_rejected);
	pr_warn_ratelimited("cadenza-pe: rejected CPU%u request %u > %u kHz\n",
			    cpu, target, limit);
	return -ERANGE;
}

void cadenza_pe_uncertain_cpu(unsigned int cpu)
{
	if (!pe_big_cpu(cpu))
		return;

	WRITE_ONCE(pe_uncertain, true);
	atomic_inc(&pe_rejected);
	pr_warn("cadenza-pe: CPU%u power state uncertain, holding quad ceiling\n", cpu);
}

void cadenza_pe_update_capacity(unsigned int cpu)
{
	struct sched_domain *sd;

	if (!smp_load_acquire(&pe_ready) || !cpumask_test_cpu(cpu, &pe_cpus))
		return;

	rcu_read_lock();
	cpu = cpumask_first_and(&pe_cpus, cpu_active_mask);
	if (cpu < nr_cpu_ids) {
		sd = rcu_dereference(per_cpu(sd_ea, cpu));
		if (sd && sd->child)
			update_group_capacity(sd->child, cpu);
	}
	rcu_read_unlock();
}

static int pe_policy(struct notifier_block *nb, unsigned long event, void *data)
{
	struct cpufreq_policy *policy = data;

	if (event == CPUFREQ_ADJUST && cpumask_test_cpu(policy->cpu, &pe_cpus))
		cpufreq_verify_within_limits(policy, 0, cadenza_pe_ceiling(policy->cpu));
	return NOTIFY_OK;
}

static struct notifier_block pe_policy_nb = {
	.notifier_call = pe_policy,
};

/* Fast hotplug can reserve a batch before any secondary starts. */
static void pe_track(int cpu, bool reserve)
{
	struct cpumask count;
	unsigned long flags;

	raw_spin_lock_irqsave(&pe_lock, flags);
	if (cpu >= 0) {
		if (reserve)
			cpumask_set_cpu(cpu, &pe_reserved);
		else
			cpumask_clear_cpu(cpu, &pe_reserved);
	}
	cpumask_and(&count, cpu_online_mask, &pe_cpus);
	cpumask_or(&count, &count, &pe_reserved);
	smp_store_release(&pe_count, cpumask_weight(&count));
	raw_spin_unlock_irqrestore(&pe_lock, flags);
}

static int pe_refresh_policy(unsigned int cpu, bool frozen)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(50);
	int ret;

	if (!frozen) {
		do {
			ret = cpufreq_update_policy(cpu);
			if (!ret)
				break;
			usleep_range(1000, 2000);
		} while (time_before(jiffies, deadline));
		if (ret)
			return ret;
	}

	/* Drain ACME transitions and verify hardware, rather than policy->cur. */
	if (!exynos_cpufreq_check_hardware_max(cpu, cadenza_pe_ceiling(cpu)))
		return -EBUSY;
	cadenza_pe_update_capacity(cpu);
	return 0;
}

static void pe_restore(int released)
{
	unsigned int cpu = cpumask_first_and(&pe_cpus, cpu_online_mask);

	pe_track(released, false);
	if (cpu < nr_cpu_ids && !READ_ONCE(pe_suspended)) {
		int ret = cpufreq_update_policy(cpu);

		if (ret)
			pr_warn_ratelimited("cadenza-pe: policy refresh failed: %d\n", ret);
		else
			cadenza_pe_update_capacity(cpu);
	}
}

static int pe_hotplug(struct notifier_block *nb, unsigned long action, void *data)
{
	unsigned int cpu = (unsigned long)data, online;
	int ret;

	if (!cpumask_test_cpu(cpu, &pe_cpus))
		return NOTIFY_OK;

	switch (action & ~CPU_TASKS_FROZEN) {
	case CPU_UP_PREPARE:
		if (READ_ONCE(pe_uncertain))
			return notifier_from_errno(-EBUSY);
		/* Publish the prospective limit before waiting for ACME. */
		pe_track(cpu, true);
		online = cpumask_first_and(&pe_cpus, cpu_online_mask);
		if (online >= nr_cpu_ids)
			break; /* No policy yet. Validate at the architecture boot hook. */
		ret = pe_refresh_policy(online, READ_ONCE(pe_suspended));
		if (ret) {
			/* A rejecting notifier does not receive CPU_UP_CANCELED. */
			pe_restore(cpu);
			atomic_inc(&pe_rejected);
			pr_warn_ratelimited("cadenza-pe: CPU%u prepare failed: %d\n", cpu, ret);
			return notifier_from_errno(ret);
		}
		break;
	case CPU_ONLINE:
		pe_track(cpu, false);
		break;
	case CPU_DEAD:
	case CPU_UP_CANCELED:
		pe_restore(cpu);
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block pe_cpu_nb = {
	.notifier_call = pe_hotplug,
	.priority = INT_MAX - 1,
};

static int pe_pm(struct notifier_block *nb, unsigned long event, void *data)
{
	unsigned int cpu;
	int ret = 0;

	if (event != PM_SUSPEND_PREPARE && event != PM_POST_SUSPEND)
		return NOTIFY_OK;

	get_online_cpus();
	if (event == PM_SUSPEND_PREPARE) {
		WRITE_ONCE(pe_suspended, true);
		cpu = cpumask_first_and(&pe_cpus, cpu_online_mask);
		if (cpu < nr_cpu_ids)
			ret = pe_refresh_policy(cpu, false);
		if (ret) {
			WRITE_ONCE(pe_suspended, false);
			pe_restore(-1);
			atomic_inc(&pe_rejected);
		}
	} else {
		WRITE_ONCE(pe_suspended, false);
	}
	put_online_cpus();

	return notifier_from_errno(ret);
}

static struct notifier_block pe_pm_nb = {
	.notifier_call = pe_pm,
	.priority = INT_MAX - 1, /* After workload hotplug, before ACME suspend. */
};

int __init cadenza_pe_init(const struct cpumask *cpus, unsigned int cal_id,
			  unsigned int board_max)
{
	static const char * const props[] = { "dual_freq", "triple_freq", "quad_freq" };
	struct device_node *node;
	unsigned long maximum;
	u32 value;
	int i, ret = -EINVAL;

	WRITE_ONCE(pe_attempted, true);
	if (!cpus || !board_max || cpumask_weight(cpus) != CADENZA_PE_MAX_CPUS ||
	    !cpumask_subset(cpus, cpu_possible_mask) ||
	    cpumask_intersects(cpus, cpu_coregroup_mask(0)))
		return -EINVAL;

	node = of_find_node_by_name(NULL, "hotplug_governor");
	if (!node)
		return -ENODEV;
	if (of_property_read_u32(node, "cal-id", &value) || value != cal_id)
		goto put_node;
	maximum = cal_dfs_get_max_freq(cal_id);
	if (!maximum || maximum > INT_MAX)
		goto put_node;
	pe_limits[1] = maximum;
	for (i = 0; i < ARRAY_SIZE(props); i++) {
		if (of_property_read_u32(node, props[i], &value) || !value)
			goto put_node;
		pe_limits[i + 2] = min_t(unsigned long, value, maximum);
	}
	pe_limits[0] = pe_limits[4];
	if (!cadenza_pe_limits_valid(pe_limits))
		goto put_node;

	pe_board_max = board_max;
	pe_cal_id = cal_id;
	cpumask_copy(&pe_cpus, cpus);
	ret = cpufreq_register_notifier(&pe_policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		goto put_node;
	ret = register_pm_notifier(&pe_pm_nb);
	if (ret)
		goto unregister_policy;

	cpu_maps_update_begin();
	pe_track(-1, false);
	ret = __register_cpu_notifier(&pe_cpu_nb);
	if (!ret)
		smp_store_release(&pe_ready, true);
	cpu_maps_update_done();
	if (ret)
		goto unregister_pm;

	pr_info("cadenza-pe: ready, CAL/DT ceilings %u/%u/%u/%u kHz, board max %u kHz\n",
		pe_limits[1], pe_limits[2], pe_limits[3], pe_limits[4], pe_board_max);
	goto put_node;

unregister_pm:
	unregister_pm_notifier(&pe_pm_nb);
unregister_policy:
	cpufreq_unregister_notifier(&pe_policy_nb, CPUFREQ_POLICY_NOTIFIER);
put_node:
	of_node_put(node);
	return ret;
}

#ifdef CONFIG_DEBUG_FS
static int pe_show(struct seq_file *m, void *unused)
{
	unsigned int cpu, online;
	struct cpumask mask;

	if (!smp_load_acquire(&pe_ready)) {
		seq_puts(m, "ready=0\n");
		return 0;
	}

	get_online_cpus();
	cpumask_and(&mask, &pe_cpus, cpu_online_mask);
	cpu = cpumask_first(&pe_cpus);
	online = cpumask_first(&mask);
	seq_printf(m, "ready=1 online=%*pbl online_count=%u protected_count=%u pending=%*pbl suspended=%d boost=%d uncertain=%d rejected=%d\n",
		   cpumask_pr_args(&mask), cpumask_weight(&mask), READ_ONCE(pe_count),
		   cpumask_pr_args(&pe_reserved), READ_ONCE(pe_suspended), READ_ONCE(pe_boost),
		   READ_ONCE(pe_uncertain), atomic_read(&pe_rejected));
	seq_printf(m, "nominal_khz=%u/%u/%u/%u board_max_khz=%u ceiling_khz=%u policy_max_khz=%u\n",
		   pe_limits[1], pe_limits[2], pe_limits[3], pe_limits[4], pe_board_max,
		   cadenza_pe_ceiling(cpu),
		   online < nr_cpu_ids ? cpufreq_quick_get_max(online) : 0);
	put_online_cpus();
	return 0;
}

static int pe_open(struct inode *inode, struct file *file)
{
	return single_open(file, pe_show, NULL);
}

static const struct file_operations pe_fops = {
	.open = pe_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int __init pe_debugfs_init(void)
{
	debugfs_create_file("cadenza_power_envelope", 0444, NULL, NULL, &pe_fops);
	return 0;
}
late_initcall(pe_debugfs_init);
#endif
