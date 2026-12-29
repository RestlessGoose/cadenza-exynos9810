/*
 * argos.c
 *
 * Copyright (c) 2012 Samsung Electronics Co., Ltd
 *              http://www.samsung.com
 *
 *  This program is free software; you can redistribute  it and/or modify it
 *  under  the terms of  the GNU General  Public License as published by the
 *  Free Software Foundation;  either version 2 of the  License, or (at your
 *  option) any later version.
 *
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/pm_qos.h>
#include <linux/reboot.h>
#include <linux/of.h>
#include <linux/gfp.h>
#include <linux/platform_device.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/cpumask.h>
#include <linux/interrupt.h>
#include <linux/sec_argos.h>
#include <linux/ologk.h>

#if defined(CONFIG_SCHED_EMS)
#include <linux/exynos_sched_boost.h>
static struct gb_qos_request gb_req = {
	.name = "argos_ehmp_boost",
};
static DEFINE_SPINLOCK(argos_boost_lock);
static unsigned int argos_boost_users;
#endif

#define ARGOS_NAME "argos"
#define TYPE_SHIFT 4
#define TYPE_MASK_BIT ((1 << TYPE_SHIFT) - 1)

static DEFINE_SPINLOCK(argos_irq_lock);
static DEFINE_SPINLOCK(argos_task_lock);

enum {
	THRESHOLD,
	CPU_MIN_FREQ,
	CPU_MAX_FREQ,
	KFC_MIN_FREQ,
	KFC_MAX_FREQ,
	MIFFREQ,
	INTFREQ,
	TASK_AFFINITY_EN,
	IRQ_AFFINITY_EN,
	HMP_BOOST_EN,
	ITEM_MAX,
};

struct boost_table {
	unsigned int items[ITEM_MAX];
};

struct argos_task_affinity {
	struct task_struct *p;
	struct cpumask *affinity_cpu_mask;
	struct cpumask *default_cpu_mask;
	struct list_head entry;
};

struct argos_irq_affinity {
	unsigned int irq;
	struct cpumask *affinity_cpu_mask;
	struct cpumask *default_cpu_mask;
	struct list_head entry;
};

struct argos_pm_qos {
	struct pm_qos_request cpu_min_qos_req;
	struct pm_qos_request cpu_max_qos_req;
	struct pm_qos_request kfc_min_qos_req;
	struct pm_qos_request kfc_max_qos_req;
	struct pm_qos_request mif_qos_req;
	struct pm_qos_request int_qos_req;
	struct pm_qos_request hotplug_min_qos_req;
};

struct argos {
	const char *desc;
	struct platform_device *pdev;
	struct boost_table *tables;
	int ntables;
	int prev_level;
	struct argos_pm_qos *qos;
	struct list_head task_affinity_list;
	bool task_hotplug_disable;
	struct list_head irq_affinity_list;
	bool irq_hotplug_disable;
	bool hmpboost_enable;
	bool argos_block;
	struct blocking_notifier_head argos_notifier;
	/* One callback owns the votes. Others only publish pending state. */
	bool reset;
	bool applying;
	bool pending;
	unsigned long pending_speed;
	struct mutex level_mutex;
};

struct argos_platform_data {
	struct argos *devices;
	int ndevice;
	struct notifier_block pm_qos_nfb;
};

/*
 * Serialises instance publication and withdrawal against the exported
 * entry points below. Both sides take this before touching the notifier
 * chain, so the order is consistent.
 *
 * Constraint: a notifier callback must never call back into these exported
 * entry points. argos_pm_qos_notify() invokes consumer callbacks under
 * the PM QoS chain read lock. Re-entry would take this lock while
 * the chain read side is held, and deadlock against remove(). No current
 * consumer does this; keep it that way.
 */
static DEFINE_MUTEX(argos_pdata_lock);
/* Block requests may originate inside a consumer. Pin the provider without
 * taking the registration mutex, which removal holds across chain drainage.
 */
static DEFINE_MUTEX(argos_block_lock);
static struct argos_platform_data *argos_pdata;

static inline void UPDATE_PM_QOS(struct pm_qos_request *req, int class_id, int arg)
{
	if (arg) {
		if (pm_qos_request_active(req))
			pm_qos_update_request(req, arg);
		else
			pm_qos_add_request(req, class_id, arg);
	}
}

static inline void REMOVE_PM_QOS(struct pm_qos_request *req)
{
	if (pm_qos_request_active(req))
		pm_qos_remove_request(req);
}

static int argos_find_index(const char *label)
{
	int i;
	int dev_num = -1;

	if (!argos_pdata) {
		pr_err("%s argos not initialized\n", __func__);
		return -1;
	}

	for (i = 0; i < argos_pdata->ndevice; i++)
		if (strcmp(argos_pdata->devices[i].desc, label) == 0)
			dev_num = i;
	return dev_num;
}

int sec_argos_register_notifier(struct notifier_block *n, char *label)
{
	struct blocking_notifier_head *cnotifier;
	struct argos_platform_data *pdata;
	int dev_num, ret;

	mutex_lock(&argos_pdata_lock);

	pdata = argos_pdata;
	if (!pdata) {
		mutex_unlock(&argos_pdata_lock);
		pr_err("%s: argos not initialized\n", __func__);
		return -ENODEV;
	}

	dev_num = argos_find_index(label);
	if (dev_num < 0) {
		mutex_unlock(&argos_pdata_lock);
		pr_err("%s: No match found for label: %d", __func__, dev_num);
		return -ENODEV;
	}

	cnotifier = &pdata->devices[dev_num].argos_notifier;

	pr_info("%s: %pf(dev_num:%d)\n", __func__, n->notifier_call, dev_num);

	ret = blocking_notifier_chain_register(cnotifier, n);

	mutex_unlock(&argos_pdata_lock);

	return ret;
}
EXPORT_SYMBOL(sec_argos_register_notifier);

int sec_argos_unregister_notifier(struct notifier_block *n, char *label)
{
	struct blocking_notifier_head *cnotifier;
	struct argos_platform_data *pdata;
	int dev_num, ret;

	mutex_lock(&argos_pdata_lock);

	pdata = argos_pdata;
	if (!pdata) {
		mutex_unlock(&argos_pdata_lock);
		pr_err("%s: argos not initialized\n", __func__);
		return -ENODEV;
	}

	dev_num = argos_find_index(label);
	if (dev_num < 0) {
		mutex_unlock(&argos_pdata_lock);
		pr_err("%s: No match found for label: %d", __func__, dev_num);
		return -ENODEV;
	}

	cnotifier = &pdata->devices[dev_num].argos_notifier;

	pr_info("%s: %pf(dev_num:%d)\n", __func__, n->notifier_call, dev_num);

	ret = blocking_notifier_chain_unregister(cnotifier, n);

	mutex_unlock(&argos_pdata_lock);

	return ret;
}
EXPORT_SYMBOL(sec_argos_unregister_notifier);

static int argos_task_affinity_setup(struct task_struct *p, int dev_num,
				     struct cpumask *affinity_cpu_mask,
				     struct cpumask *default_cpu_mask)
{
	struct argos_task_affinity *this;
	struct list_head *head;

	if (!argos_pdata) {
		pr_err("%s argos not initialized\n", __func__);
		return -ENXIO;
	}

	if (dev_num < 0 || dev_num >= argos_pdata->ndevice) {
		pr_err("%s dev_num:%d should be dev_num:0 ~ %d in boundary\n",
		       __func__, dev_num, argos_pdata->ndevice - 1);
		return -EINVAL;
	}

	head = &argos_pdata->devices[dev_num].task_affinity_list;

	this = kzalloc(sizeof(*this), GFP_ATOMIC);
	if (!this)
		return -ENOMEM;

	this->p = p;
	this->affinity_cpu_mask = affinity_cpu_mask;
	this->default_cpu_mask = default_cpu_mask;

	spin_lock(&argos_task_lock);
	list_add(&this->entry, head);
	spin_unlock(&argos_task_lock);

	return 0;
}

int argos_task_affinity_setup_label(struct task_struct *p, const char *label,
				    struct cpumask *affinity_cpu_mask,
				    struct cpumask *default_cpu_mask)
{
	int dev_num;

	dev_num = argos_find_index(label);

	return argos_task_affinity_setup(p, dev_num, affinity_cpu_mask,
					 default_cpu_mask);
}

static int argos_irq_affinity_setup(unsigned int irq, int dev_num,
				    struct cpumask *affinity_cpu_mask,
				    struct cpumask *default_cpu_mask)
{
	struct argos_irq_affinity *this;
	struct list_head *head;

	if (!argos_pdata) {
		pr_err("%s argos not initialized\n", __func__);
		return -ENXIO;
	}

	if (dev_num < 0 || dev_num >= argos_pdata->ndevice) {
		pr_err("%s dev_num:%d should be dev_num:0 ~ %d in boundary\n",
		       __func__, dev_num, argos_pdata->ndevice - 1);
		return -EINVAL;
	}

	head = &argos_pdata->devices[dev_num].irq_affinity_list;

	this = kzalloc(sizeof(*this), GFP_ATOMIC);
	if (!this)
		return -ENOMEM;

	this->irq = irq;
	this->affinity_cpu_mask = affinity_cpu_mask;
	this->default_cpu_mask = default_cpu_mask;

	spin_lock(&argos_irq_lock);
	list_add(&this->entry, head);
	spin_unlock(&argos_irq_lock);

	return 0;
}

int argos_irq_affinity_setup_label(unsigned int irq, const char *label,
				   struct cpumask *affinity_cpu_mask,
				   struct cpumask *default_cpu_mask)
{
	int dev_num;

	dev_num = argos_find_index(label);

	return argos_irq_affinity_setup(irq, dev_num, affinity_cpu_mask,
			default_cpu_mask);
}

static void argos_free_affinity_lists(struct argos *cnode)
{
	struct argos_task_affinity *task, *task_next;
	struct argos_irq_affinity *irq, *irq_next;

	spin_lock(&argos_task_lock);
	list_for_each_entry_safe(task, task_next, &cnode->task_affinity_list,
				 entry) {
		list_del(&task->entry);
		kfree(task);
	}
	spin_unlock(&argos_task_lock);

	spin_lock(&argos_irq_lock);
	list_for_each_entry_safe(irq, irq_next, &cnode->irq_affinity_list,
				 entry) {
		list_del(&irq->entry);
		kfree(irq);
	}
	spin_unlock(&argos_irq_lock);
}

static int argos_task_affinity_apply(struct argos *cnode, bool enable)
{
	struct argos_task_affinity *this;
	struct list_head *head;
	int result = 0;
	struct cpumask *mask;
	bool *hotplug_disable;
	struct pm_qos_request *hotplug_min_qos_req;

	head = &cnode->task_affinity_list;
	hotplug_disable = &cnode->task_hotplug_disable;
	hotplug_min_qos_req = &cnode->qos->hotplug_min_qos_req;

	if (list_empty(head)) {
		pr_debug("%s: task_affinity_list is empty\n", __func__);
		return result;
	}

	list_for_each_entry(this, head, entry) {
		if (enable) {
			if (!*hotplug_disable) {
				UPDATE_PM_QOS(hotplug_min_qos_req,
					      PM_QOS_CPU_ONLINE_MIN, num_possible_cpus());
				*hotplug_disable = true;
			}
			mask = this->affinity_cpu_mask;
		} else {
			if (*hotplug_disable) {
				*hotplug_disable = false;
				if (!cnode->irq_hotplug_disable)
					REMOVE_PM_QOS(hotplug_min_qos_req);
			}
			mask = this->default_cpu_mask;
		}

		result = set_cpus_allowed_ptr(this->p, mask);

		pr_info("%s: %s affinity %s to cpu_mask:0x%X\n",
			__func__, this->p->comm,
			(enable ? "enable" : "disable"),
			(int)*mask->bits);
	}

	return result;
}

static int argos_irq_affinity_apply(struct argos *cnode, bool enable)
{
	struct argos_irq_affinity *this;
	struct list_head *head;
	int result = 0;
	struct cpumask *mask;
	bool *hotplug_disable;
	struct pm_qos_request *hotplug_min_qos_req;

	head = &cnode->irq_affinity_list;
	hotplug_disable = &cnode->irq_hotplug_disable;
	hotplug_min_qos_req = &cnode->qos->hotplug_min_qos_req;

	if (list_empty(head)) {
		pr_debug("%s: irq_affinity_list is empty\n", __func__);
		return result;
	}

	list_for_each_entry(this, head, entry) {
		if (enable) {
			if (!*hotplug_disable) {
				UPDATE_PM_QOS(hotplug_min_qos_req,
					      PM_QOS_CPU_ONLINE_MIN, num_possible_cpus());
				*hotplug_disable = true;
			}
			mask = this->affinity_cpu_mask;
		} else {
			if (*hotplug_disable) {
				*hotplug_disable = false;
				if (!cnode->task_hotplug_disable)
					REMOVE_PM_QOS(hotplug_min_qos_req);
			}
			mask = this->default_cpu_mask;
		}

		result = irq_set_affinity(this->irq, mask);

		pr_info("%s: irq%d affinity %s to cpu_mask:0x%X\n",
			__func__, this->irq, (enable ? "enable" : "disable"),
			(int)*mask->bits);
	}

	return result;
}

#ifdef CONFIG_SCHED_EMS
static void argos_ems_boost(bool enable)
{
	unsigned long flags;

	spin_lock_irqsave(&argos_boost_lock, flags);
	if (enable) {
		if (++argos_boost_users == 1)
			gb_qos_update_request(&gb_req, 100);
	} else if (--argos_boost_users == 0) {
		gb_qos_update_request(&gb_req, 0);
	}
	spin_unlock_irqrestore(&argos_boost_lock, flags);
}
#endif

static void argos_hmpboost_apply(struct argos *cnode, bool enable)
{
	/* Only the per-type owner or quiesced teardown changes this vote. */
	if (cnode->hmpboost_enable == enable)
		return;

#ifdef CONFIG_SCHED_EMS
	argos_ems_boost(enable);
#elif defined(CONFIG_SCHED_HMP)
	set_hmp_boost(enable);
#endif
	cnode->hmpboost_enable = enable;
	pr_info("%s: hmp boost %s [%s]\n", __func__,
		enable ? "enable" : "disable", cnode->desc);
}

static void argos_freq_unlock(struct argos *cnode)
{
	struct argos_pm_qos *qos = cnode->qos;
	const char *cname;

	cname = cnode->desc;

	REMOVE_PM_QOS(&qos->cpu_min_qos_req);
	REMOVE_PM_QOS(&qos->cpu_max_qos_req);
	REMOVE_PM_QOS(&qos->kfc_min_qos_req);
	REMOVE_PM_QOS(&qos->kfc_max_qos_req);
	REMOVE_PM_QOS(&qos->mif_qos_req);
	REMOVE_PM_QOS(&qos->int_qos_req);

	pr_info("%s name:%s\n", __func__, cname);
}

static void argos_freq_lock(struct argos *cnode, const struct boost_table *t)
{
	unsigned int cpu_min_freq, cpu_max_freq, kfc_min_freq,
			 kfc_max_freq, mif_freq, int_freq;
	struct argos_pm_qos *qos = cnode->qos;
	const char *cname;

	cname = cnode->desc;

	cpu_min_freq = t->items[CPU_MIN_FREQ];
	cpu_max_freq = t->items[CPU_MAX_FREQ];
	kfc_min_freq = t->items[KFC_MIN_FREQ];
	kfc_max_freq = t->items[KFC_MAX_FREQ];
	mif_freq = t->items[MIFFREQ];
	int_freq = t->items[INTFREQ];

	if (cpu_min_freq) {
		UPDATE_PM_QOS(&qos->cpu_min_qos_req,
			      PM_QOS_CLUSTER1_FREQ_MIN, cpu_min_freq);
	} else {
		REMOVE_PM_QOS(&qos->cpu_min_qos_req);
	}

	if (cpu_max_freq) {
		UPDATE_PM_QOS(&qos->cpu_max_qos_req,
			      PM_QOS_CLUSTER1_FREQ_MAX, cpu_max_freq);
	} else {
		REMOVE_PM_QOS(&qos->cpu_max_qos_req);
	}

	if (kfc_min_freq) {
		UPDATE_PM_QOS(&qos->kfc_min_qos_req,
			      PM_QOS_CLUSTER0_FREQ_MIN, kfc_min_freq);
	} else {
		REMOVE_PM_QOS(&qos->kfc_min_qos_req);
	}

	if (kfc_max_freq) {
		UPDATE_PM_QOS(&qos->kfc_max_qos_req,
			      PM_QOS_CLUSTER0_FREQ_MAX, kfc_max_freq);
	} else {
		REMOVE_PM_QOS(&qos->kfc_max_qos_req);
	}

	if (mif_freq) {
		UPDATE_PM_QOS(&qos->mif_qos_req,
			      PM_QOS_BUS_THROUGHPUT, mif_freq);
	} else {
		REMOVE_PM_QOS(&qos->mif_qos_req);
	}

	if (int_freq) {
		UPDATE_PM_QOS(&qos->int_qos_req,
			      PM_QOS_DEVICE_THROUGHPUT, int_freq);
	} else {
		REMOVE_PM_QOS(&qos->int_qos_req);
	}
	pr_info("%s name:%s, CPU_MIN=%d, CPU_MAX=%d , KFC_MIN=%d, KFC_MAX=%d, MIF=%d, INT=%d\n",
		__func__, cname, cpu_min_freq, cpu_max_freq, kfc_min_freq, kfc_max_freq, mif_freq, int_freq);
}

static void argos_reset_level(struct argos *cnode)
{
	argos_freq_unlock(cnode);
	argos_task_affinity_apply(cnode, 0);
	argos_irq_affinity_apply(cnode, 0);
	argos_hmpboost_apply(cnode, 0);
	cnode->prev_level = -1;
}

static void argos_apply_speed(struct argos *cnode, unsigned long speed)
{
	const struct boost_table *table;
	int level;

	for (level = 0; level < cnode->ntables; level++)
		if (speed < cnode->tables[level].items[THRESHOLD])
			break;
	level--;
	if (level == cnode->prev_level)
		return;

	/* Consumers see the old votes on release and the new ones on boost. */
	if (level < 0) {
		blocking_notifier_call_chain(&cnode->argos_notifier, speed, NULL);
		argos_reset_level(cnode);
		return;
	}

	table = &cnode->tables[level];
	argos_freq_lock(cnode, table);
	argos_task_affinity_apply(cnode, table->items[TASK_AFFINITY_EN]);
	argos_irq_affinity_apply(cnode, table->items[IRQ_AFFINITY_EN]);
	argos_hmpboost_apply(cnode, table->items[HMP_BOOST_EN]);
	blocking_notifier_call_chain(&cnode->argos_notifier, speed, NULL);
	cnode->prev_level = level;
}

/*
 * Called with level_mutex held, returns with it released. The owner stays
 * inside the blocking QoS callback until the last publication is consumed.
 * Never hold a state lock over votes or consumer calls, which may re-enter.
 */
static void argos_drain(struct argos *cnode)
{
	unsigned long speed;

	if (cnode->applying) {
		mutex_unlock(&cnode->level_mutex);
		return;
	}
	cnode->applying = true;
	while (cnode->reset || cnode->pending) {
		if (cnode->reset) {
			bool notify = cnode->prev_level >= 0;

			cnode->reset = false;
			mutex_unlock(&cnode->level_mutex);
			if (notify)
				blocking_notifier_call_chain(&cnode->argos_notifier, 0, NULL);
			argos_reset_level(cnode);
			mutex_lock(&cnode->level_mutex);
			continue;
		}
		speed = cnode->pending_speed;
		cnode->pending = false;
		mutex_unlock(&cnode->level_mutex);
		argos_apply_speed(cnode, speed);
		mutex_lock(&cnode->level_mutex);
	}
	cnode->applying = false;
	mutex_unlock(&cnode->level_mutex);
}

void argos_block_enable(char *req_name, bool set)
{
	struct argos *cnode;
	int dev_num;

	mutex_lock(&argos_block_lock);
	dev_num = argos_find_index(req_name);
	if (dev_num >= 0) {
		cnode = &argos_pdata->devices[dev_num];
		mutex_lock(&cnode->level_mutex);
		cnode->argos_block = set;
		if (set) {
			cnode->pending = false;
			cnode->reset = true;
			argos_drain(cnode);
		} else {
			mutex_unlock(&cnode->level_mutex);
		}
	}
	mutex_unlock(&argos_block_lock);
}

static int argos_cpuidle_reboot_notifier(struct notifier_block *this,
					 unsigned long event, void *_cmd)
{
	switch (event) {
	case SYSTEM_POWER_OFF:
	case SYS_RESTART:
		pr_info("%s called\n", __func__);
		pm_qos_remove_notifier(PM_QOS_NETWORK_THROUGHPUT,
				       &argos_pdata->pm_qos_nfb);
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block argos_cpuidle_reboot_nb = {
	.notifier_call = argos_cpuidle_reboot_notifier,
};

static int argos_pm_qos_notify(struct notifier_block *nfb,
			       unsigned long speedtype, void *arg)

{
	struct argos_platform_data *pdata =
		container_of(nfb, struct argos_platform_data, pm_qos_nfb);
	struct argos *cnode;
	unsigned long live;
	int i, type;

	if (speedtype == 0) {
		if (pm_qos_request(PM_QOS_NETWORK_THROUGHPUT) != 0)
			return NOTIFY_OK;
		for (i = 0; i < pdata->ndevice; i++) {
			cnode = &pdata->devices[i];
			mutex_lock(&cnode->level_mutex);
			if (cnode->prev_level >= 0 || cnode->pending) {
				cnode->pending = false;
				cnode->reset = true;
				argos_drain(cnode);
			} else {
				mutex_unlock(&cnode->level_mutex);
			}
		}
		return NOTIFY_OK;
	}

	type = (speedtype & TYPE_MASK_BIT) - 1;

	if (type < 0 || type >= pdata->ndevice)
		return NOTIFY_BAD;

	cnode = &pdata->devices[type];
	if ((speedtype >> TYPE_SHIFT) >= 300)
		perflog(PERFLOG_ARGOS, "name:%s, speed:%ldMbps",
			cnode->desc, speedtype >> TYPE_SHIFT);

	mutex_lock(&cnode->level_mutex);
	if (cnode->argos_block) {
		mutex_unlock(&cnode->level_mutex);
		return NOTIFY_OK;
	}

	/* QoS drops its spinlock before notification. A newer aggregate can
	 * overtake us. Only the same packed type can supersede this event.
	 */
	live = pm_qos_request(PM_QOS_NETWORK_THROUGHPUT);
	if (live == 0) {
		cnode->pending = false;
		cnode->reset = true;
		argos_drain(cnode);
		return NOTIFY_OK;
	}
	if ((live & TYPE_MASK_BIT) == type + 1)
		speedtype = live;
	cnode->pending_speed = speedtype >> TYPE_SHIFT;
	cnode->pending = true;
	argos_drain(cnode);
	return NOTIFY_OK;
}

#ifdef CONFIG_OF
static int argos_parse_dt(struct device *dev)
{
	struct argos_platform_data *pdata = dev->platform_data;
	struct argos *cnode;
	struct device_node *np, *cnp;
	int device_count = 0, num_level = 0;
	int retval = 0, i, j;

	np = dev->of_node;
	pdata->ndevice = of_get_child_count(np);
	if (!pdata->ndevice)
		return -ENODEV;

	pdata->devices = devm_kzalloc(dev, sizeof(struct argos) * pdata->ndevice, GFP_KERNEL);
	if (!pdata->devices)
		return -ENOMEM;

	for_each_child_of_node(np, cnp) {
		cnode = &pdata->devices[device_count];
		cnode->desc = of_get_property(cnp, "net_boost,label", NULL);
		if (of_property_read_u32(cnp, "net_boost,table_size", &num_level)) {
			dev_err(dev, "Failed to get table size: node not exist\n");
			retval = -EINVAL;
			goto err_out;
		}
		cnode->ntables = num_level;

		/* Allocation for freq and time table */
		if (!cnode->tables) {
			cnode->tables = devm_kzalloc(dev,
						     sizeof(struct boost_table) * cnode->ntables, GFP_KERNEL);
			if (!cnode->tables) {
				retval = -ENOMEM;
				goto err_out;
			}
		}

		/* Get and add frequency and time table */
		for (i = 0; i < num_level; i++) {
			for (j = 0; j < ITEM_MAX; j++) {
				retval = of_property_read_u32_index(cnp, "net_boost,table",
								    i * ITEM_MAX + j, &cnode->tables[i].items[j]);
				if (retval) {
					dev_err(dev, "Failed to get property\n");
					retval = -EINVAL;
					goto err_out;
				}
			}
		}

		INIT_LIST_HEAD(&cnode->task_affinity_list);
		INIT_LIST_HEAD(&cnode->irq_affinity_list);
		cnode->task_hotplug_disable = false;
		cnode->irq_hotplug_disable = false;
		cnode->hmpboost_enable = false;
		cnode->argos_block = false;
		cnode->prev_level = -1;
		mutex_init(&cnode->level_mutex);
		cnode->qos = devm_kzalloc(dev, sizeof(struct argos_pm_qos),
					  GFP_KERNEL);
		if (!cnode->qos) {
			retval = -ENOMEM;
			goto err_out;
		}
		BLOCKING_INIT_NOTIFIER_HEAD(&cnode->argos_notifier);

		device_count++;
	}

	return 0;

err_out:
	return retval;
}
#endif

static int argos_probe(struct platform_device *pdev)
{
	int ret = 0;
	struct argos_platform_data *pdata;

	pr_info("%s: Start probe\n", __func__);
	if (pdev->dev.of_node) {
		pdata = devm_kzalloc(&pdev->dev,
				     sizeof(struct argos_platform_data),
				     GFP_KERNEL);

		if (!pdata) {
			dev_err(&pdev->dev, "Failed to allocate platform data\n");
			return -ENOMEM;
		}

		pdev->dev.platform_data = pdata;
		ret = argos_parse_dt(&pdev->dev);
		if (ret) {
			dev_err(&pdev->dev, "Failed to parse dt data\n");
			return ret;
		}
		pr_info("%s: parse dt done\n", __func__);
	} else {
		pdata = pdev->dev.platform_data;
	}

	if (!pdata) {
		dev_err(&pdev->dev, "There are no platform data\n");
		return -EINVAL;
	}

	if (!pdata->ndevice || !pdata->devices) {
		dev_err(&pdev->dev, "There are no devices\n");
		return -EINVAL;
	}

	pdata->pm_qos_nfb.notifier_call = argos_pm_qos_notify;
	pm_qos_add_notifier(PM_QOS_NETWORK_THROUGHPUT, &pdata->pm_qos_nfb);
	register_reboot_notifier(&argos_cpuidle_reboot_nb);

	mutex_lock(&argos_pdata_lock);
	mutex_lock(&argos_block_lock);
	argos_pdata = pdata;
	mutex_unlock(&argos_block_lock);
	mutex_unlock(&argos_pdata_lock);

	platform_set_drvdata(pdev, pdata);

	return 0;
}

static int argos_remove(struct platform_device *pdev)
{
	struct argos_platform_data *pdata = platform_get_drvdata(pdev);
	int i;

	mutex_lock(&argos_pdata_lock);

	if (!pdata || !argos_pdata) {
		mutex_unlock(&argos_pdata_lock);
		return 0;
	}

	/*
	 * Both are blocking notifier chains. Unregistration takes the write side
	 * of the chain rwsem, so it cannot return while a callback is running.
	 * No notification or reboot event can reach this instance afterwards.
	 */
	pm_qos_remove_notifier(PM_QOS_NETWORK_THROUGHPUT, &pdata->pm_qos_nfb);
	unregister_reboot_notifier(&argos_cpuidle_reboot_nb);

	/*
	 * Withdraw the global alias while still holding the lock that exported
	 * entry points take, so no reader can resolve a label against storage
	 * that devres frees once ->remove returns.
	 */
	mutex_lock(&argos_block_lock);
	argos_pdata = NULL;
	mutex_unlock(&argos_block_lock);
	mutex_unlock(&argos_pdata_lock);

	for (i = 0; i < pdata->ndevice; i++) {
		struct argos *cnode = &pdata->devices[i];

		mutex_lock(&cnode->level_mutex);
		argos_hmpboost_apply(cnode, false);
		argos_freq_unlock(cnode);
		REMOVE_PM_QOS(&cnode->qos->hotplug_min_qos_req);
		cnode->prev_level = -1;
		mutex_unlock(&cnode->level_mutex);

		/*
		 * Release the bookkeeping only. Restoring affinity would
		 * dereference a task pointer this driver never takes a
		 * reference on, so it is deliberately not done here.
		 */
		argos_free_affinity_lists(cnode);
	}

	return 0;
}

#ifdef CONFIG_OF
static const struct of_device_id argos_dt_ids[] = {
	{ .compatible = "samsung,argos"},
	{ }
};
#endif

static struct platform_driver argos_driver = {
	.driver = {
		.name = ARGOS_NAME,
		/* Built-in consumers register once at probe. */
		.suppress_bind_attrs = true,
		.owner = THIS_MODULE,
#ifdef CONFIG_OF
		.of_match_table	= of_match_ptr(argos_dt_ids),
#endif
	},
	.probe = argos_probe,
	.remove = argos_remove
};

static int __init argos_init(void)
{
	return platform_driver_register(&argos_driver);
}

static void __exit argos_exit(void)
{
	return platform_driver_unregister(&argos_driver);
}

subsys_initcall(argos_init);
module_exit(argos_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("SAMSUNG Electronics");
MODULE_DESCRIPTION("ARGOS DEVICE");
