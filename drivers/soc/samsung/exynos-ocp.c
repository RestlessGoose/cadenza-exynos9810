/*
 * Copyright (c) 2017 Samsung Electronics Co., Ltd.
 *		http://www.samsung.com/
 *
 * EXYNOS - OCP(Over Current Protection) support
 * Auther : LEE DAEYEONG (daeyeong.lee@samsung.com)
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/sort.h>
#include <linux/cpumask.h>
#include <linux/regmap.h>
#include <linux/interrupt.h>
#include <linux/of_irq.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/platform_device.h>
#include <linux/mfd/syscon.h>
#include <linux/io.h>
#include <linux/irq_work.h>
#include <linux/mfd/samsung/s2mps18-private.h>
#include <trace/events/power.h>
#include <linux/exynos-ss.h>
#include <linux/exynos-cpufreq.h>
#include <asm/cputype.h>

#include "../../../kernel/sched/sched.h"

/* OCP_THROTTLE_CONTROL */
#define OCPTHROTTCTL			"S3_0_C15_C12_7"	/* 0x3F0C7000 */
#define TEW_MASK			(0x1)
#define TEW_SHIFT			(2)
#define TRW_MASK			(0x1f)
#define TRW_SHIFT			(3)
#define BPC_MASK			(0x1f)
#define BPC_SHIFT			(16)
#define TCRST_MASK			(0x7)
#define TCRST_SHIFT			(21)
#define OCPBPCHIT_MASK			(0x1)
#define OCPBPCHIT_SHIFT			(26)
#define OCPTHROTTERRA_MASK		(0x1)
#define OCPTHROTTERRA_SHIFT		(27)

/* OCP_THROTTLE_COUNTER_ALL */
#define OCPTHROTTCNTA			"S3_0_C15_C14_4"	/* 0x3F0E4000 */
#define TDCEN_MASK			(0x1)
#define TDCEN_SHIFT			(0)
#define TDT_MASK			(0xfff)
#define TDT_SHIFT			(20)

/* OCP_INTEGRATION_T_INDEP_BOTTOM_POWER_THRESHOLD */
#define OCPTIDEPBOTTHRESH		"S3_0_C15_C15_1"	/* 0x3F0F1000 */
#define BPT_MASK			(0xffffff)
#define BPT_SHIFT			(0)

/* GCU_CONTROL_REGISTER */
#define GCUCTL				"S3_1_C15_C11_0"	/* 0x3F1B0000 */
#define OCPBPCEN_MASK			(0x1)
#define OCPBPCEN_SHIFT			(25)
#define OCPTHROTTERRAEN_MASK		(0x1)
#define OCPTHROTTERRAEN_SHIFT		(24)

/* OCP_INTEGRATION_CONTROL */
#define OCPINTCTL			"S3_0_C15_C12_5"	/* 0x3F0C5000 */
#define IRP_MASK			(0x3f)
#define IRP_SHIFT			(4)

struct ocp_stats {
	unsigned int		max_state;
	int			last_index;
	unsigned long long	last_time;
	unsigned long long	total_trans;
	unsigned int		*freq_table;
	unsigned long long	*time_in_state;
};

struct exynos_ocp_data {
	bool			ready;
	bool			enabled;
	bool			flag;
	atomic_t		event_pending;
	struct mutex		lock;
	raw_spinlock_t		cpu_lock;
	struct notifier_block	policy_nb;
	struct notifier_block	transition_nb;
	struct notifier_block	hotplug_nb;
	unsigned long		release_at;

	int			irq;
	struct work_struct	work;
	struct delayed_work 	delayed_work;
	struct irq_work		irq_work;


	struct ocp_stats	*stats;

	struct cpumask		cpus;
	struct cpumask		online;

	unsigned int		clipped_freq;
	unsigned int		max_freq;
	unsigned int		max_freq_wo_ocp;
	unsigned int		min_freq;
	unsigned int		cur_freq;
	unsigned int		down_step;

	unsigned int		release_mode;
	unsigned int		release_threshold;
	unsigned int		release_duration;
};

/****************************************************************/
/*			HELPER FUNCTION				*/
/****************************************************************/

#define SYS_READ(reg, val)	asm volatile("mrs %0, " reg : "=r" (val) :: "memory")
#define SYS_WRITE(reg, val)	asm volatile("msr " reg ", %0" :: "r" (val) : "memory")
static int ocp_freq_index(const struct ocp_stats *stats, unsigned int freq)
{
	unsigned int i;

	for (i = 0; i < stats->max_state; i++)
		if (stats->freq_table[i] <= freq)
			return i;

	return -ERANGE;
}

static void update_ocp_stats(struct exynos_ocp_data *data)
{
	struct ocp_stats *stats = data->stats;
	unsigned long long now = get_jiffies_64();

	if (data->enabled && stats->last_index >= 0 &&
	    stats->last_index < stats->max_state)
		stats->time_in_state[stats->last_index] += now - stats->last_time;
	stats->last_time = now;
}

static unsigned int ocp_step_limit(const struct ocp_stats *stats,
				   unsigned int current_limit, unsigned int step)
{
	int index = ocp_freq_index(stats, current_limit);

	if (index < 0)
		return 0;
	return stats->freq_table[index + min(step, stats->max_state - 1 - index)];
}

static unsigned int ocp_irp(unsigned int freq, unsigned int minimum)
{
	u64 ratio = minimum ? div_u64(2ULL * freq, minimum) : 0;

	return ratio > 2 ? min_t(u64, ratio - 2, IRP_MASK) : 0;
}

static int ocp_apply_limit(struct exynos_ocp_data *data, unsigned int cpu,
			   unsigned int limit)
{
	struct ocp_stats *stats = data->stats;
	unsigned int previous = data->clipped_freq;
	int index = ocp_freq_index(stats, limit);
	int ret;

	if (index < 0)
		return index;

	update_ocp_stats(data);
	WRITE_ONCE(data->clipped_freq, stats->freq_table[index]);

	exynos_ss_printk("OCP_enter:%ukHz\n", data->clipped_freq);
	trace_ocp_max_limit(data->clipped_freq, 1);
	ret = cpufreq_update_policy(cpu);
	exynos_ss_printk("OCP_exit:%ukHz\n", data->clipped_freq);
	trace_ocp_max_limit(data->clipped_freq, 0);
	if (ret && data->clipped_freq > previous) {
		WRITE_ONCE(data->clipped_freq, previous);
	} else {
		if (index != stats->last_index)
			stats->total_trans++;
		stats->last_index = index;
	}

	return ret;
}

#define CURRENT_METER_MODE	0
#define CPU_UTIL_MODE		1

static bool is_bpc_condition(struct exynos_ocp_data *data)
{
	unsigned long util = 0, capacity = 0;
	unsigned int sibling, current_ua;

	if (data->release_mode == CURRENT_METER_MODE)
		return !s2mps18_ocp_read_current(&current_ua) &&
			current_ua < data->release_threshold;

	for_each_cpu_and(sibling, cpu_online_mask, &data->cpus) {
		util += cpu_util(sibling);
		capacity += capacity_orig_of(sibling);
	}
	return 100 * (u64)util < (u64)capacity * data->release_threshold;
}

static int control_ocp_operation(struct exynos_ocp_data *data, bool enable)
{
	unsigned int cpu;
	int ret = 0;

	get_online_cpus();
	mutex_lock(&data->lock);
	if (!data->ready) {
		ret = -ENODEV;
		goto unlock;
	}
	if (data->enabled == enable)
		goto unlock;
	cpu = cpumask_first_and(&data->cpus, cpu_online_mask);
	if (cpu >= nr_cpu_ids) {
		ret = -ENODEV;
		goto unlock;
	}

	if (enable) {
		ret = s2mps18_ocp_set_warning(true);
		if (ret)
			goto unlock;
		update_ocp_stats(data);
		WRITE_ONCE(data->enabled, true);
		ret = ocp_apply_limit(data, cpu, data->max_freq);
	} else {
		ret = ocp_apply_limit(data, cpu, data->max_freq_wo_ocp);
		if (ret)
			goto unlock;
		if (!exynos_cpufreq_check_hardware_max(cpu, data->clipped_freq)) {
			ret = -EBUSY;
			goto unlock;
		}
		ret = s2mps18_ocp_set_warning(false);
		if (ret)
			goto unlock;
		WRITE_ONCE(data->enabled, false);
		WRITE_ONCE(data->flag, false);
		cancel_delayed_work(&data->delayed_work);
	}
unlock:
	mutex_unlock(&data->lock);
	put_online_cpus();
	return ret;
}

/****************************************************************/
/*			OCP INTERRUPT HANDLER			*/
/****************************************************************/

static void control_ocp_interrupt(int enable)
{
	enum ess_ocp_path path = enable ? ESS_OCP_REARM : ESS_OCP_ACK;
	u64 val;

	exynos_ss_ocp_mark(path, ESS_OCP_GCUCTL_READ);
	SYS_READ(GCUCTL, val);

	if (enable)
		val |= (OCPTHROTTERRAEN_MASK << OCPTHROTTERRAEN_SHIFT);
	else
		val &= ~((u64)OCPTHROTTERRAEN_MASK << OCPTHROTTERRAEN_SHIFT);

	exynos_ss_ocp_mark(path, ESS_OCP_GCUCTL_WRITE);
	SYS_WRITE(GCUCTL, val);
}

static int check_ocp_interrupt(void)
{
	u64 val;

	exynos_ss_ocp_mark(ESS_OCP_ACK, ESS_OCP_STATUS_READ);
	SYS_READ(OCPTHROTTCTL, val);
	val = (val >> OCPTHROTTERRA_SHIFT) & OCPTHROTTERRA_MASK;

	return val;
}

static void clear_ocp_interrupt(void)
{
	u64 val;

	exynos_ss_ocp_mark(ESS_OCP_ACK, ESS_OCP_CLEAR_READ);
	SYS_READ(OCPTHROTTCTL, val);
	val &= ~((u64)OCPTHROTTERRA_MASK << OCPTHROTTERRA_SHIFT);
	exynos_ss_ocp_mark(ESS_OCP_ACK, ESS_OCP_CLEAR_WRITE);
	SYS_WRITE(OCPTHROTTCTL, val);
}

static void ocp_ack_event(void *arg)
{
	bool *pending = arg;

	exynos_ss_ocp_mark(ESS_OCP_ACK, ESS_OCP_ENTRY);
	if (read_cpuid_implementor() != ARM_CPU_IMP_SEC) {
		exynos_ss_ocp_mark(ESS_OCP_ACK, ESS_OCP_SKIPPED);
		return;
	}

	control_ocp_interrupt(0);
	*pending = check_ocp_interrupt();
	if (*pending)
		clear_ocp_interrupt();
	exynos_ss_ocp_mark(ESS_OCP_ACK, *pending ? ESS_OCP_PENDING : ESS_OCP_DONE);
}

static void ocp_rearm_event(void *unused)
{
	exynos_ss_ocp_mark(ESS_OCP_REARM, ESS_OCP_ENTRY);
	if (read_cpuid_implementor() != ARM_CPU_IMP_SEC) {
		exynos_ss_ocp_mark(ESS_OCP_REARM, ESS_OCP_SKIPPED);
		return;
	}
	control_ocp_interrupt(1);
	exynos_ss_ocp_mark(ESS_OCP_REARM, ESS_OCP_DONE);
}

static void ocp_schedule_release(struct exynos_ocp_data *data)
{
	unsigned long delay = msecs_to_jiffies(data->release_duration);

	data->release_at = jiffies + delay;
	mod_delayed_work(system_wq, &data->delayed_work, delay);
}

static void exynos_ocp_work(struct work_struct *work)
{
	struct exynos_ocp_data *data = container_of(work, struct exynos_ocp_data, work);
	unsigned int cpu, limit;
	bool pending = false, handled;

	get_online_cpus();
	mutex_lock(&data->lock);
	if (!data->ready)
		goto unlock;
	cpu = cpumask_first_and(&data->cpus, cpu_online_mask);
	if (cpu >= nr_cpu_ids)
		goto unlock;
	handled = atomic_xchg(&data->event_pending, 0);
	if (handled) {
		if (smp_call_function_single(cpu, ocp_ack_event, &pending, 1)) {
			atomic_set(&data->event_pending, 1);
			goto unlock;
		}
	}
	if (pending && data->enabled) {
		WRITE_ONCE(data->flag, true);
		limit = ocp_step_limit(data->stats, data->clipped_freq, data->down_step);
		if (limit)
			ocp_apply_limit(data, cpu, limit);
	}
	if (handled)
		smp_call_function_single(cpu, ocp_rearm_event, NULL, 1);
	if (data->flag)
		ocp_schedule_release(data);
unlock:
	mutex_unlock(&data->lock);
	put_online_cpus();
}

static void exynos_ocp_work_release(struct work_struct *work)
{
	struct exynos_ocp_data *data = container_of(to_delayed_work(work),
						   struct exynos_ocp_data, delayed_work);
	unsigned long now;
	unsigned int cpu;

	get_online_cpus();
	mutex_lock(&data->lock);
	if (!data->ready || !data->enabled || !data->flag)
		goto unlock;
	if (atomic_read(&data->event_pending))
		goto unlock;
	now = jiffies;
	if (time_before(now, data->release_at)) {
		mod_delayed_work(system_wq, &data->delayed_work, data->release_at - now);
		goto unlock;
	}
	cpu = cpumask_first_and(&data->cpus, cpu_online_mask);
	if (cpu >= nr_cpu_ids)
		goto unlock;
	if (!exynos_cpufreq_check_hardware_max(cpu, data->clipped_freq))
		ocp_apply_limit(data, cpu, data->clipped_freq);
	else if (is_bpc_condition(data) &&
		 !ocp_apply_limit(data, cpu, data->max_freq))
		WRITE_ONCE(data->flag, false);
	if (data->flag)
		ocp_schedule_release(data);
unlock:
	mutex_unlock(&data->lock);
	put_online_cpus();
}

static irqreturn_t exynos_ocp_irq_handler(int irq, void *id)
{
	struct exynos_ocp_data *data = id;

	exynos_ss_ocp_mark(ESS_OCP_IRQ, ESS_OCP_ENTRY);
	if (READ_ONCE(data->ready)) {
		atomic_set(&data->event_pending, 1);
		schedule_work(&data->work);
		exynos_ss_ocp_mark(ESS_OCP_IRQ, ESS_OCP_DONE);
	} else {
		exynos_ss_ocp_mark(ESS_OCP_IRQ, ESS_OCP_SKIPPED);
	}
	return IRQ_HANDLED;
}

static int exynos_ocp_policy_callback(struct notifier_block *nb,
				      unsigned long event, void *info)
{
	struct exynos_ocp_data *data = container_of(nb, struct exynos_ocp_data, policy_nb);
	struct cpufreq_policy *policy = info;

	if (event != CPUFREQ_ADJUST || !READ_ONCE(data->ready) ||
	    !cpumask_test_cpu(policy->cpu, &data->cpus))
		return NOTIFY_DONE;

	cpufreq_verify_within_limits(policy, 0, READ_ONCE(data->clipped_freq));
	return NOTIFY_OK;
}

static void exynos_ocp_irq_work(struct irq_work *work)
{
	struct exynos_ocp_data *data = container_of(work, struct exynos_ocp_data, irq_work);
	enum ess_ocp_stage stage = ESS_OCP_SKIPPED;
	unsigned long flags;
	u64 val;

	exynos_ss_ocp_mark(ESS_OCP_IRP, ESS_OCP_ENTRY);
	raw_spin_lock_irqsave(&data->cpu_lock, flags);
	exynos_ss_ocp_mark(ESS_OCP_IRP, ESS_OCP_LOCKED);
	if (data->ready && cpumask_test_cpu(smp_processor_id(), &data->online) &&
	    read_cpuid_implementor() == ARM_CPU_IMP_SEC) {
		exynos_ss_ocp_mark(ESS_OCP_IRP, ESS_OCP_INTCTL_READ);
		SYS_READ(OCPINTCTL, val);
		val &= ~((u64)IRP_MASK << IRP_SHIFT);
		val |= ocp_irp(data->cur_freq, data->min_freq) << IRP_SHIFT;
		exynos_ss_ocp_mark(ESS_OCP_IRP, ESS_OCP_IRP_WRITE);
		SYS_WRITE(OCPINTCTL, val);
		exynos_ss_ocp_mark(ESS_OCP_IRP, ESS_OCP_IRP_WRITTEN);
		stage = ESS_OCP_DONE;
	}
	raw_spin_unlock_irqrestore(&data->cpu_lock, flags);
	exynos_ss_ocp_mark(ESS_OCP_IRP, stage);
}

/* CPU_DOWN_PREPARE removes the target before the hotplug IRQ-work drain. */
static void ocp_queue_irp(struct exynos_ocp_data *data)
{
	unsigned int cpu = cpumask_first(&data->online);

	if (data->ready && cpu < nr_cpu_ids)
		irq_work_queue_on(&data->irq_work, cpu);
}

static int exynos_ocp_cpufreq_callback(struct notifier_block *nb,
				       unsigned long event, void *info)
{
	struct exynos_ocp_data *data =
		container_of(nb, struct exynos_ocp_data, transition_nb);
	struct cpufreq_freqs *freq = info;
	unsigned long flags;

	if (event != CPUFREQ_PRECHANGE || !cpumask_test_cpu(freq->cpu, &data->cpus))
		return NOTIFY_DONE;

	raw_spin_lock_irqsave(&data->cpu_lock, flags);
	data->cur_freq = freq->new;
	ocp_queue_irp(data);
	raw_spin_unlock_irqrestore(&data->cpu_lock, flags);
	return NOTIFY_OK;
}

static int exynos_ocp_hotplug(struct notifier_block *nb, unsigned long event, void *info)
{
	struct exynos_ocp_data *data = container_of(nb, struct exynos_ocp_data, hotplug_nb);
	unsigned int cpu = (unsigned long)info;
	unsigned long flags;
	bool resume_event = false;

	if (!cpumask_test_cpu(cpu, &data->cpus))
		return NOTIFY_OK;

	raw_spin_lock_irqsave(&data->cpu_lock, flags);
	switch (event & ~CPU_TASKS_FROZEN) {
	case CPU_DOWN_PREPARE:
		cpumask_clear_cpu(cpu, &data->online);
		break;
	case CPU_DEAD:
		/* An IRP queued on the outgoing CPU has drained by now. */
		ocp_queue_irp(data);
		break;
	case CPU_DOWN_FAILED:
	case CPU_ONLINE:
		cpumask_set_cpu(cpu, &data->online);
		ocp_queue_irp(data);
		resume_event = data->ready &&
			(READ_ONCE(data->flag) || atomic_read(&data->event_pending));
		break;
	}
	raw_spin_unlock_irqrestore(&data->cpu_lock, flags);
	if (resume_event)
		schedule_work(&data->work);
	return NOTIFY_OK;
}

/****************************************************************/
/*			SYSFS INTERFACE				*/
/****************************************************************/

static ssize_t
ocp_enable_show(struct device *dev, struct device_attribute *devattr,
		       char *buf)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	return snprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(data->enabled));
}

static ssize_t
ocp_enable_store(struct device *dev, struct device_attribute *devattr,
			const char *buf, size_t count)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	unsigned int input;
	int ret;

	if (kstrtouint(buf, 10, &input) || input > 1)
		return -EINVAL;

	ret = control_ocp_operation(data, input);
	return ret ? ret : count;
}

static ssize_t
ocp_flag_show(struct device *dev, struct device_attribute *devattr,
		char *buf)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	return snprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(data->flag));
}

static ssize_t
down_step_show(struct device *dev, struct device_attribute *devattr,
		       char *buf)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	return snprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(data->down_step));
}

static ssize_t
down_step_store(struct device *dev, struct device_attribute *devattr,
			const char *buf, size_t count)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || !val)
		return -EINVAL;
	mutex_lock(&data->lock);
	data->down_step = val;
	mutex_unlock(&data->lock);

	return count;
}

static ssize_t
release_mode_show(struct device *dev, struct device_attribute *devattr,
		       char *buf)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	switch (data->release_mode) {
		case CURRENT_METER_MODE :
			return snprintf(buf, PAGE_SIZE, "CURRENT METER MODE (%d)\n", CURRENT_METER_MODE);
		case CPU_UTIL_MODE :
			return snprintf(buf, PAGE_SIZE, "CPU UTIL MODE (%d)\n", CPU_UTIL_MODE);
		default :
			return snprintf(buf, PAGE_SIZE, "error (%x)\n", data->release_mode);
	}
}

static ssize_t
release_threshold_show(struct device *dev, struct device_attribute *devattr,
		       char *buf)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	return snprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(data->release_threshold));
}

static ssize_t
release_threshold_store(struct device *dev, struct device_attribute *devattr,
			const char *buf, size_t count)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	mutex_lock(&data->lock);
	data->release_threshold = val;
	mutex_unlock(&data->lock);

	return count;
}

static ssize_t
release_duration_show(struct device *dev, struct device_attribute *devattr,
		       char *buf)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	return snprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(data->release_duration));
}

static ssize_t
release_duration_store(struct device *dev, struct device_attribute *devattr,
			const char *buf, size_t count)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || !val)
		return -EINVAL;
	mutex_lock(&data->lock);
	data->release_duration = val;
	mutex_unlock(&data->lock);

	return count;
}

static ssize_t
clipped_freq_show(struct device *dev, struct device_attribute *devattr,
		       char *buf)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	return sprintf(buf, "%d\n", READ_ONCE(data->clipped_freq));
}

static ssize_t
total_trans_show(struct device *dev, struct device_attribute *devattr,
		       char *buf)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	ssize_t len;

	mutex_lock(&data->lock);
	len = sprintf(buf, "%llu\n", data->stats->total_trans);
	mutex_unlock(&data->lock);
	return len;
}

static ssize_t
time_in_state_show(struct device *dev, struct device_attribute *devattr,
		       char *buf)
{
	struct exynos_ocp_data *data = dev_get_drvdata(dev);
	struct ocp_stats *stats = data->stats;
	ssize_t len = 0;
	int i;

	mutex_lock(&data->lock);
	update_ocp_stats(data);

	for (i = 0; i < stats->max_state && len < PAGE_SIZE - 1; i++) {
		len += scnprintf(buf + len, PAGE_SIZE - len, "%u %llu\n", stats->freq_table[i],
			(unsigned long long)jiffies_64_to_clock_t(stats->time_in_state[i]));
	}
	mutex_unlock(&data->lock);

	return len;
}

static DEVICE_ATTR(enabled, 0644, ocp_enable_show, ocp_enable_store);
static DEVICE_ATTR(ocp_flag, 0444, ocp_flag_show, NULL);
static DEVICE_ATTR(down_step, 0644, down_step_show, down_step_store);
static DEVICE_ATTR(release_mode, 0444, release_mode_show, NULL);
static DEVICE_ATTR(release_threshold, 0644, release_threshold_show, release_threshold_store);
static DEVICE_ATTR(release_duration, 0644, release_duration_show, release_duration_store);
static DEVICE_ATTR(clipped_freq, 0444, clipped_freq_show, NULL);
static DEVICE_ATTR(total_trans, 0444, total_trans_show, NULL);
static DEVICE_ATTR(time_in_state, 0444, time_in_state_show, NULL);

static struct attribute *exynos_ocp_attrs[] = {
	&dev_attr_enabled.attr,
	&dev_attr_ocp_flag.attr,
	&dev_attr_down_step.attr,
	&dev_attr_release_mode.attr,
	&dev_attr_release_threshold.attr,
	&dev_attr_release_duration.attr,
	&dev_attr_clipped_freq.attr,
	&dev_attr_total_trans.attr,
	&dev_attr_time_in_state.attr,
	NULL,
};

static struct attribute_group exynos_ocp_attr_group = {
	.name = "ocp",
	.attrs = exynos_ocp_attrs,
};

/****************************************************************/
/*		INITIALIZE EXYNOS OCP DRIVER			*/
/****************************************************************/

static int ocp_dt_parsing(struct exynos_ocp_data *data, struct device_node *dn)
{
	const char *buf;

	if (of_property_read_u32(dn, "down-step", &data->down_step) ||
	    of_property_read_u32(dn, "max-freq-wo-ocp", &data->max_freq_wo_ocp) ||
	    of_property_read_u32(dn, "release-mode", &data->release_mode) ||
	    of_property_read_u32(dn, "release-threshold", &data->release_threshold) ||
	    of_property_read_u32(dn, "release-duration", &data->release_duration) ||
	    of_property_read_string(dn, "sibling-cpus", &buf) ||
	    cpulist_parse(buf, &data->cpus) || cpumask_empty(&data->cpus) ||
	    !cpumask_subset(&data->cpus, cpu_possible_mask) ||
	    cpumask_intersects(&data->cpus, cpu_coregroup_mask(0)) ||
	    data->release_mode > CPU_UTIL_MODE || !data->release_duration ||
	    !data->down_step)
		return -EINVAL;

	return 0;
}

static int ocp_freq_desc(const void *a, const void *b)
{
	unsigned int lhs = *(const unsigned int *)a, rhs = *(const unsigned int *)b;

	return (lhs < rhs) - (lhs > rhs);
}

static int ocp_stats_create_table(struct device *dev, struct exynos_ocp_data *data,
				  struct cpufreq_policy *policy)
{
	struct ocp_stats *stats;
	struct cpufreq_frequency_table *pos;
	unsigned int i = 0, count = 0;

	if (!policy->freq_table || !policy->cpuinfo.min_freq)
		return -EPROBE_DEFER;

	cpufreq_for_each_valid_entry(pos, policy->freq_table)
		count++;
	if (!count)
		return -EINVAL;

	stats = devm_kzalloc(dev, sizeof(*stats), GFP_KERNEL);
	if (!stats)
		return -ENOMEM;
	stats->freq_table = devm_kcalloc(dev, count, sizeof(*stats->freq_table), GFP_KERNEL);
	stats->time_in_state = devm_kcalloc(dev, count, sizeof(*stats->time_in_state), GFP_KERNEL);
	if (!stats->freq_table || !stats->time_in_state)
		return -ENOMEM;

	cpufreq_for_each_valid_entry(pos, policy->freq_table)
		stats->freq_table[i++] = pos->frequency;
	sort(stats->freq_table, count, sizeof(*stats->freq_table), ocp_freq_desc, NULL);
	stats->max_state = 1;
	for (i = 1; i < count; i++) {
		if (stats->freq_table[i] != stats->freq_table[stats->max_state - 1])
			stats->freq_table[stats->max_state++] = stats->freq_table[i];
	}
	stats->last_index = ocp_freq_index(stats, policy->user_policy.max);
	if (stats->last_index < 0 || ocp_freq_index(stats, data->max_freq_wo_ocp) < 0)
		return -EINVAL;

	data->min_freq = max(policy->cpuinfo.min_freq, policy->user_policy.min);
	data->max_freq = stats->freq_table[stats->last_index];
	data->clipped_freq = data->max_freq;
	data->cur_freq = policy->cur;
	stats->last_time = get_jiffies_64();
	data->stats = stats;
	return 0;
}

static void ocp_set_ready(struct exynos_ocp_data *data, bool ready)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&data->cpu_lock, flags);
	WRITE_ONCE(data->ready, ready);
	raw_spin_unlock_irqrestore(&data->cpu_lock, flags);
}

static void ocp_cancel_work(struct exynos_ocp_data *data)
{
	irq_work_sync(&data->irq_work);
	cancel_work_sync(&data->work);
	cancel_delayed_work_sync(&data->delayed_work);
}

static int exynos_ocp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exynos_ocp_data *data;
	struct cpufreq_policy *policy;
	unsigned int cpu;
	int ret;

	if (!s2mps18_ocp_ready())
		return -EPROBE_DEFER;
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	ret = ocp_dt_parsing(data, dev->of_node);
	if (ret)
		return ret;
	get_online_cpus();
	cpu = cpumask_first_and(&data->cpus, cpu_online_mask);
	policy = cpu < nr_cpu_ids ? cpufreq_cpu_get(cpu) : NULL;
	if (!policy) {
		put_online_cpus();
		return -EPROBE_DEFER;
	}
	down_read(&policy->rwsem);
	ret = cpumask_subset(&data->cpus, policy->related_cpus) ?
		ocp_stats_create_table(dev, data, policy) : -EINVAL;
	up_read(&policy->rwsem);
	cpufreq_cpu_put(policy);
	put_online_cpus();
	if (ret)
		return ret;

	data->irq = of_irq_get(dev->of_node, 0);
	if (data->irq <= 0)
		return data->irq ?: -EINVAL;

	mutex_init(&data->lock);
	raw_spin_lock_init(&data->cpu_lock);
	atomic_set(&data->event_pending, 0);
	INIT_WORK(&data->work, exynos_ocp_work);
	INIT_DELAYED_WORK(&data->delayed_work, exynos_ocp_work_release);
	init_irq_work(&data->irq_work, exynos_ocp_irq_work);
	data->enabled = true;
	data->policy_nb.notifier_call = exynos_ocp_policy_callback;
	data->transition_nb.notifier_call = exynos_ocp_cpufreq_callback;
	data->hotplug_nb.notifier_call = exynos_ocp_hotplug;
	platform_set_drvdata(pdev, data);

	cpu_notifier_register_begin();
	cpumask_and(&data->online, &data->cpus, cpu_online_mask);
	ret = __register_hotcpu_notifier(&data->hotplug_nb);
	cpu_notifier_register_done();
	if (ret)
		goto clear_drvdata;
	ret = cpufreq_register_notifier(&data->policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		goto unregister_hotplug;
	ret = cpufreq_register_notifier(&data->transition_nb, CPUFREQ_TRANSITION_NOTIFIER);
	if (ret)
		goto unregister_policy;

	ocp_set_ready(data, true);
	ret = devm_request_irq(dev, data->irq, exynos_ocp_irq_handler,
			       IRQF_TRIGGER_RISING, dev_name(dev), data);
	if (ret)
		goto stop;
	ret = sysfs_create_group(&dev->kobj, &exynos_ocp_attr_group);
	if (ret)
		goto free_irq;

	dev_info(dev, "Complete OCP Handler initialization\n");
	return 0;

free_irq:
	ocp_set_ready(data, false);
	devm_free_irq(dev, data->irq, data);
	goto unregister_transition;
stop:
	ocp_set_ready(data, false);
unregister_transition:
	cpufreq_unregister_notifier(&data->transition_nb, CPUFREQ_TRANSITION_NOTIFIER);
unregister_policy:
	cpufreq_unregister_notifier(&data->policy_nb, CPUFREQ_POLICY_NOTIFIER);
unregister_hotplug:
	unregister_hotcpu_notifier(&data->hotplug_nb);
	ocp_cancel_work(data);
clear_drvdata:
	platform_set_drvdata(pdev, NULL);
	return ret;
}

static int exynos_ocp_remove(struct platform_device *pdev)
{
	struct exynos_ocp_data *data = platform_get_drvdata(pdev);

	sysfs_remove_group(&pdev->dev.kobj, &exynos_ocp_attr_group);
	ocp_set_ready(data, false);
	devm_free_irq(&pdev->dev, data->irq, data);
	cpufreq_unregister_notifier(&data->transition_nb, CPUFREQ_TRANSITION_NOTIFIER);
	cpufreq_unregister_notifier(&data->policy_nb, CPUFREQ_POLICY_NOTIFIER);
	unregister_hotcpu_notifier(&data->hotplug_nb);
	ocp_cancel_work(data);
	platform_set_drvdata(pdev, NULL);
	return 0;
}

static const struct of_device_id of_exynos_ocp_match[] = {
	{ .compatible = "samsung,exynos-ocp", },
	{ },
};

static const struct platform_device_id exynos_ocp_ids[] = {
	{ "exynos-ocp", },
	{ }
};

static struct platform_driver exynos_ocp_driver = {
	.driver = {
		.name = "exynos-ocp",
		.owner = THIS_MODULE,
		.of_match_table = of_exynos_ocp_match,
	},
	.probe		= exynos_ocp_probe,
	.remove		= exynos_ocp_remove,
	.id_table	= exynos_ocp_ids,
};

int __init exynos_ocp_init(void)
{
	return platform_driver_register(&exynos_ocp_driver);
}
late_initcall(exynos_ocp_init);
