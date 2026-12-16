/*
 * Copyright (c) 2019 Park Bumgyu, Samsung Electronics Co., Ltd <bumgyu.park@samsung.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * UCC(User Cstate Control) driver implementation
 */

#include <linux/cpumask.h>
#include <linux/kobject.h>
#include <linux/of.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/exynos-ucc.h>

/* Masks stay immutable for the lifetime of the idle driver. */
struct ucc_config {
	bool valid;
	struct cpumask cstate;
};

static struct ucc_config *ucc_configs;
static int ucc_config_count;

bool ucc_index_valid(int value)
{
	return value >= 0 && value < smp_load_acquire(&ucc_config_count);
}

/* NULL allows all states. An active empty mask permits only WFI. */
static const struct cpumask *cur_cstate;

int filter_cstate(int cpu, int index)
{
	const struct cpumask *mask = smp_load_acquire(&cur_cstate);

	if (mask && index > 0 && !cpumask_test_cpu(cpu, mask))
		return 0;

	return index;
}

static struct plist_head ucc_req_list = PLIST_HEAD_INIT(ucc_req_list);

static DEFINE_SPINLOCK(ucc_lock);

static int ucc_get_value(void)
{
	if (plist_head_empty(&ucc_req_list))
		return -1;

	return plist_last(&ucc_req_list)->prio;
}

static void update_cur_cstate(void)
{
	int value = ucc_get_value();
	const struct cpumask *mask = value < 0 ? NULL : &ucc_configs[value].cstate;

	smp_store_release(&cur_cstate, mask);
}

enum {
	UCC_REMOVE_REQ,
	UCC_UPDATE_REQ,
	UCC_ADD_REQ,
};

static void ucc_update(struct ucc_req *req, int value, int action)
{
	int prev_value = ucc_get_value();

	switch (action) {
	case UCC_REMOVE_REQ:
		plist_del(&req->node, &ucc_req_list);
		req->active = 0;
		break;
	case UCC_UPDATE_REQ:
		plist_del(&req->node, &ucc_req_list);
		/* fall through */
	case UCC_ADD_REQ:
		plist_node_init(&req->node, value);
		plist_add(&req->node, &ucc_req_list);
		req->active = 1;
		break;
	}

	if (prev_value != ucc_get_value())
		update_cur_cstate();
}

void ucc_add_request(struct ucc_req *req, int value)
{
	unsigned long flags;

	spin_lock_irqsave(&ucc_lock, flags);

	if (req->active || !ucc_index_valid(value)) {
		spin_unlock_irqrestore(&ucc_lock, flags);
		return;
	}

	ucc_update(req, value, UCC_ADD_REQ);

	spin_unlock_irqrestore(&ucc_lock, flags);
}

void ucc_update_request(struct ucc_req *req, int value)
{
	unsigned long flags;

	spin_lock_irqsave(&ucc_lock, flags);
	if (!req->active || !ucc_index_valid(value) || req->node.prio == value) {
		spin_unlock_irqrestore(&ucc_lock, flags);
		return;
	}

	ucc_update(req, value, UCC_UPDATE_REQ);

	spin_unlock_irqrestore(&ucc_lock, flags);
}

void ucc_remove_request(struct ucc_req *req)
{
	unsigned long flags;

	spin_lock_irqsave(&ucc_lock, flags);

	if (!req->active) {
		spin_unlock_irqrestore(&ucc_lock, flags);
		return;
	}

	ucc_update(req, 0, UCC_REMOVE_REQ);

	spin_unlock_irqrestore(&ucc_lock, flags);
}

static ssize_t show_ucc_requests(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	struct ucc_req *req;
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&ucc_lock, flags);
	plist_for_each_entry(req, &ucc_req_list, node) {
		ret += scnprintf(buf + ret, PAGE_SIZE - ret,
				 " request : %d (%.*s)\n", req->node.prio,
				 (int)sizeof(req->name), req->name);
		if (ret == PAGE_SIZE - 1)
			break;
	}
	spin_unlock_irqrestore(&ucc_lock, flags);

	return ret;
}

static struct kobj_attribute ucc_requests =
__ATTR(ucc_requests, 0444, show_ucc_requests, NULL);

void __init init_exynos_ucc(void)
{
	struct device_node *dn, *child;
	struct ucc_config *configs;
	int count;

	dn = of_find_node_by_name(NULL, "cpuidle-ucc");
	if (!dn)
		return;
	if (!of_device_is_available(dn))
		goto out;

	count = of_get_available_child_count(dn);
	if (!count)
		goto out;

	configs = kcalloc(count, sizeof(*configs), GFP_KERNEL);
	if (!configs)
		goto out;

	for_each_available_child_of_node(dn, child) {
		const char *mask;
		u32 index;

		if (of_property_read_u32(child, "index", &index) ||
		    index >= count || configs[index].valid)
			goto invalid;

		/* A missing cstate property specifies the empty mask. */
		if (of_find_property(child, "cstate", NULL) &&
		    (of_property_read_string(child, "cstate", &mask) ||
		     cpulist_parse(mask, &configs[index].cstate)))
			goto invalid;
		configs[index].valid = true;
	}

	ucc_configs = configs;
	smp_store_release(&ucc_config_count, count);
	if (sysfs_create_file(power_kobj, &ucc_requests.attr))
		pr_err("failed to create ucc_requests node\n");
	goto out;

invalid:
	pr_err("Invalid UCC configuration in %s\n", child->full_name);
	of_node_put(child);
	kfree(configs);
out:
	of_node_put(dn);
}
