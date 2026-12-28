/*
 * Copyright (c) 2012 Samsung Electronics Co., Ltd.
 *		http://www.samsung.com
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/errno.h>
#include <linux/module.h>
#include <linux/devfreq.h>
#include <linux/math64.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>

#include <linux/time.h>
#include <linux/timer.h>
#include <linux/kthread.h>
#include <linux/pm_opp.h>

#ifdef CONFIG_EXYNOS_DVFS_MANAGER
#include <soc/samsung/exynos-dm.h>
#endif

#include "governor.h"

static void interactive_post(struct devfreq_simple_interactive_data *data)
{
	atomic_set(&data->pending, 1);
	wake_up(&data->wait);
}

static int devfreq_simple_interactive_notifier(struct notifier_block *nb, unsigned long val,
						void *v)
{
	struct devfreq *df = container_of(nb, struct devfreq_notifier_block, nb)->df;
	struct devfreq_simple_interactive_data *data = df->data;

#ifdef CONFIG_EXYNOS_DVFS_MANAGER
	/* Never recurse into the policy lock from a transition observer. */
	if (exynos_dm_in_devfreq_scaler()) {
		interactive_post(data);
		return NOTIFY_OK;
	}
#endif
	/* Keep new floors and thermal ceilings synchronous. */
	mutex_lock(&df->lock);
	if (data->running && !data->suspend_depth)
		update_devfreq(df);
	mutex_unlock(&df->lock);

	return NOTIFY_OK;
}

#ifdef CONFIG_EXYNOS_WD_DVFS
#define NEXTBUF(x, b)	if (++(x) > &(b)[SIMPLE_LOAD_MAX - 1]) (x) = (b)
#define POSTBUF(x, b)	((x) = ((--(x) < (b)) ?				\
			&(b)[SIMPLE_LOAD_MAX - 1] : (x)))
static unsigned long update_load(struct devfreq_dev_status *stat,
				struct devfreq_simple_interactive_data *data)
{
	struct devfreq_simple_load *ptr;
	unsigned int targetload;
	unsigned int freq;
	int i;
	if (!stat->total_time)
		return stat->current_frequency;
	for (i = 0; i < data->ntarget_load - 1 &&
	     stat->current_frequency >= data->target_load[i + 1]; i += 2);
	targetload = data->target_load[i];

	/* if frequency is changed then reset the load */
	if (!stat->current_frequency ||
	    stat->current_frequency != data->prev_freq) {
		data->rear = data->front;
		data->front->delta = 0;
		data->total = 0;
		data->busy = 0;
		if (data->max_load >= targetload)
			data->max_load = targetload;
		else
			data->max_load = 0;

		data->max_spent = 0;
		data->min_load = targetload;
	}
	ptr = data->front;
	ptr->delta += stat->delta_time;
	data->max_spent += stat->delta_time;
	data->total += stat->total_time;
	data->busy += stat->busy_time;
	/* if too short time, then not counting */
	if (ptr->delta > data->min_sample_time * NSEC_PER_MSEC) {
		NEXTBUF(data->front, data->buffer);
		data->front->delta = 0;
		if (data->front == data->rear)
			NEXTBUF(data->rear, data->buffer);
		ptr->load = data->total ?
			data->busy * 100 / data->total : 0;
		data->busy = 0;
		data->total = 0;
		/* if ptr load is higher than pervious or too small load */
		if (data->max_load <= ptr->load) {
			data->min_load = ptr->load;
			data->max_spent = 0;
			data->max_load = ptr->load;
			goto out;
		} else if (ptr->load < data->min_load) {
			data->min_load = ptr->load;
			if (ptr->load < data->tolerance) {
				data->max_load = ptr->load;
				data->max_spent = 0;
				return 0;
			}
		}
	}
	/* a new max load */
	if (data->max_spent > data->hold_sample_time * NSEC_PER_MSEC) {
		unsigned long long spent = 0;
		/* if not valid data, then skip */
		if (data->front == ptr) {
			spent += ptr->delta;
			POSTBUF(ptr, data->buffer);
		}
		data->max_load = ptr->load;
		data->max_spent = spent;
		/* if there is downtrend, then reflect current load */
		if (ptr->load > data->min_load + data->tolerance) {
			data->min_load = ptr->load;
			spent += ptr->delta;
			POSTBUF(ptr, data->buffer);
			for (; spent < data->hold_sample_time *
			     NSEC_PER_MSEC && ptr != data->rear;
			     POSTBUF(ptr, data->buffer)) {
				if (data->max_load < ptr->load) {
					data->max_load = ptr->load;
					data->max_spent = spent;
				} else if (data->min_load > ptr->load) {
					data->min_load = ptr->load;
				}
				spent += ptr->delta;
			}
		} else {
			data->min_load = ptr->load;
		}
	}
out:
	/* a few measurement */
	if (data->max_load == targetload || data->total)
		freq = stat->current_frequency;
	else
		freq = data->max_load * stat->current_frequency / targetload;

	if (data->max_load > data->go_hispeed_load && data->hispeed_freq > freq)
		freq = data->hispeed_freq;

	return freq;
}
#endif

static int devfreq_simple_interactive_func(struct devfreq *df,
					unsigned long *freq)
{
#ifdef CONFIG_EXYNOS_WD_DVFS
	struct devfreq_dev_status *stat;
	int err;
#endif
	struct devfreq_simple_interactive_data *data = df->data;
	unsigned long pm_qos_min = 0;
	unsigned long pm_qos_max = INT_MAX;
	unsigned long previous;
	u64 changed;
	unsigned int delay;
	int i;
	struct dev_pm_opp *limit_opp;

	if (!data) {
		pr_err("%s: failed to find governor data\n", __func__);
		return -ENODATA;
	}

	if (!data->running || (data->suspend_depth && !data->pm_update))
		return -EAGAIN;

	if (!df->disabled_pm_qos) {
		pm_qos_min = pm_qos_request(data->pm_qos_class);
		if (data->pm_qos_class_max) {
			pm_qos_max = pm_qos_request(data->pm_qos_class_max);
			rcu_read_lock();
			limit_opp = devfreq_recommended_opp(df->dev.parent, &pm_qos_max,
					DEVFREQ_FLAG_LEAST_UPPER_BOUND);
			rcu_read_unlock();
			if (IS_ERR(limit_opp)) {
				pr_err("%s: failed to limit by max frequency\n", __func__);
				return PTR_ERR(limit_opp);
			}
		}
	}

	*freq = pm_qos_min;

#ifdef CONFIG_EXYNOS_WD_DVFS
	stat = &df->last_status;

	if (!data->suspend_depth && df->profile->get_dev_status) {
		err = devfreq_update_stats(df);
		if (err)
			return err;
		*freq = max(*freq, update_load(stat, data));
	}
#endif
	mutex_lock(&df->stats_lock);
	previous = df->previous_freq;
	changed = df->last_transition;
	mutex_unlock(&df->stats_lock);
	data->prev_freq = previous;

	if (!data->suspend_depth && data->use_delay_time && data->ndelay_time > 0 &&
	    pm_qos_max >= previous && *freq < previous) {
		for (i = 0; i < data->ndelay_time - 1 &&
		     *freq >= data->delay_time[i + 1]; i += 2)
			;

		delay = roundup((unsigned int)data->delay_time[i], DELAY_TIME_RANGE);
		delay = msecs_to_jiffies(delay);
		if (get_jiffies_64() - changed < delay) {
			*freq = previous;
			mod_timer(&data->freq_timer, (unsigned long)changed + delay);
			goto out;
		}
	}
	del_timer(&data->freq_timer);
out:
	*freq = min(pm_qos_max, *freq);
#ifdef CONFIG_EXYNOS_WD_DVFS
	if (!data->suspend_depth && df->profile->get_dev_status) {
		unsigned long expires = jiffies;
		mod_timer_pinned(&data->sample_timer, expires +
			msecs_to_jiffies(data->min_sample_time * 2));
		if (*freq > df->min_freq) {
			/* timer is bound to cpu0 */
			mod_timer_pinned(&data->freq_slack_timer, expires +
					 msecs_to_jiffies(data->hold_sample_time));
		} else if (timer_pending(&data->freq_slack_timer)) {
			del_timer(&data->freq_slack_timer);
		}
	}
#endif

	return 0;
}

static int devfreq_change_freq_task(void *arg)
{
	struct devfreq *df = arg;
	struct devfreq_simple_interactive_data *data = df->data;

	for (;;) {
		wait_event_interruptible(data->wait,
				kthread_should_stop() || atomic_read(&data->pending));
		if (kthread_should_stop())
			break;

		mutex_lock(&df->lock);
		/* Consume before evaluating. An expiry during the transaction
		 * stays pending for the next pass. Coalescing is safe because
		 * every pass reads the current aggregate and deadline.
		 */
		if (atomic_xchg(&data->pending, 0) && data->running &&
		    !data->suspend_depth)
			update_devfreq(df);
		mutex_unlock(&df->lock);
	}
	return 0;
}

static void simple_interactive_timer(unsigned long arg)
{
	struct devfreq_simple_interactive_data *data = (void *)arg;

	interactive_post(data);
}

#ifdef CONFIG_EXYNOS_WD_DVFS
static void simple_interactive_nop_timer(unsigned long arg)
{
}
#endif

static void interactive_drain(struct devfreq_simple_interactive_data *data)
{
	del_timer_sync(&data->freq_timer);
#ifdef CONFIG_EXYNOS_WD_DVFS
	del_timer_sync(&data->sample_timer);
	del_timer_sync(&data->freq_slack_timer);
#endif
	atomic_set(&data->pending, 0);
}

static void interactive_stop_worker(struct devfreq_simple_interactive_data *data)
{
	interactive_drain(data);
	kthread_stop(data->change_freq_task);
	data->change_freq_task = NULL;
}

static int devfreq_simple_interactive_register_notifier(struct devfreq *df)
{
	struct devfreq_simple_interactive_data *data = df->data;
	struct task_struct *task;
	int ret;

	if (!data)
		return -EINVAL;

	init_waitqueue_head(&data->wait);
	atomic_set(&data->pending, 0);
	setup_timer(&data->freq_timer, simple_interactive_timer, (unsigned long)data);
#ifdef CONFIG_EXYNOS_WD_DVFS
	setup_deferrable_timer(&data->sample_timer, simple_interactive_timer,
			       (unsigned long)data);
	setup_timer(&data->freq_slack_timer, simple_interactive_nop_timer, 0);
#endif
	task = kthread_create(devfreq_change_freq_task, df, "simpleinteractive");
	if (IS_ERR(task))
		return PTR_ERR(task);

	data->change_freq_task = task;
#ifndef CONFIG_EXYNOS_WD_DVFS
	kthread_bind(task, BOUND_CPU_NUM);
#endif
	wake_up_process(task);

	data->nb.df = df;
	data->nb.nb.notifier_call = devfreq_simple_interactive_notifier;
	data->nb_max.df = df;
	data->nb_max.nb.notifier_call = devfreq_simple_interactive_notifier;
	ret = pm_qos_add_notifier(data->pm_qos_class, &data->nb.nb);
	if (ret)
		goto stop;
	if (data->pm_qos_class_max) {
		ret = pm_qos_add_notifier(data->pm_qos_class_max, &data->nb_max.nb);
		if (ret)
			goto remove_min;
	}

	mutex_lock(&df->lock);
	data->prev_freq = READ_ONCE(df->previous_freq);
	data->suspend_depth = 0;
	data->running = true;
	mutex_unlock(&df->lock);
	return 0;

remove_min:
	pm_qos_remove_notifier(data->pm_qos_class, &data->nb.nb);
stop:
	interactive_stop_worker(data);
	return ret;
}

static int devfreq_simple_interactive_unregister_notifier(struct devfreq *df)
{
	struct devfreq_simple_interactive_data *data = df->data;

	mutex_lock(&df->lock);
	if (!data || !data->running) {
		mutex_unlock(&df->lock);
		return 0;
	}
	data->running = false;
	mutex_unlock(&df->lock);

	/* Blocking notifiers and the worker can both be waiting for df->lock. */
	if (data->pm_qos_class_max)
		pm_qos_remove_notifier(data->pm_qos_class_max, &data->nb_max.nb);
	pm_qos_remove_notifier(data->pm_qos_class, &data->nb.nb);
	interactive_stop_worker(data);
	return 0;
}

static int devfreq_simple_interactive_handler(struct devfreq *devfreq,
				unsigned int event, void *data)
{
	struct devfreq_simple_interactive_data *gov = devfreq->data;
	int ret = 0;

	switch (event) {
	case DEVFREQ_GOV_START:
		return devfreq_simple_interactive_register_notifier(devfreq);
	case DEVFREQ_GOV_STOP:
		return devfreq_simple_interactive_unregister_notifier(devfreq);
	case DEVFREQ_GOV_SUSPEND:
	case DEVFREQ_GOV_RESUME:
		mutex_lock(&devfreq->lock);
		if (!gov || !gov->running) {
			ret = -ENODEV;
		} else if (event == DEVFREQ_GOV_SUSPEND) {
			gov->suspend_depth++;
			/* Timer callbacks never acquire the policy lock. */
			interactive_drain(gov);
		} else {
			if (gov->suspend_depth && !--gov->suspend_depth)
				ret = update_devfreq(devfreq);
		}
		mutex_unlock(&devfreq->lock);
		break;
	case DEVFREQ_GOV_INTERVAL:
		/* This governor has no periodic polling worker. */
		return -EOPNOTSUPP;
	}
	return ret;
}

static struct devfreq_governor devfreq_simple_interactive = {
	.name = "interactive",
	.get_target_freq = devfreq_simple_interactive_func,
	.event_handler = devfreq_simple_interactive_handler,
};

static int __init devfreq_simple_interactive_init(void)
{
	return devfreq_add_governor(&devfreq_simple_interactive);
}
subsys_initcall(devfreq_simple_interactive_init);

static void __exit devfreq_simple_interactive_exit(void)
{
	int ret;

	ret = devfreq_remove_governor(&devfreq_simple_interactive);
	if (ret)
		pr_err("%s: failed remove governor %d\n", __func__, ret);

	return;
}
module_exit(devfreq_simple_interactive_exit);
MODULE_LICENSE("GPL");
