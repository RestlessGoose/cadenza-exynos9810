/*
 * Copyright (c) 2017 Samsung Electronics Co., Ltd
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#ifndef _LINUX_EXYNOS_SCHED_BOOST_H
#define _LINUX_EXYNOS_SCHED_BOOST_H

#include <linux/plist.h>

#ifdef CONFIG_CGROUP_SCHEDTUNE
enum stune_group {
	STUNE_ROOT,
	STUNE_FOREGROUND,
	STUNE_BACKGROUND,
	STUNE_TOPAPP,
	STUNE_GROUP_COUNT,
};
#endif

struct gb_qos_request {
	struct plist_node node;
	char *name;
	bool active;
};

#if defined(CONFIG_SCHED_EHMP) || defined(CONFIG_SCHED_EMS)
struct kobj_attribute;
extern struct kobj_attribute exynos_global_boost_attr, exynos_ensure_perf_attr;
unsigned long global_boost(void);
int find_second_max_cap(void);
void gb_qos_update_request(struct gb_qos_request *req, u32 new_value);
#else
static inline unsigned long global_boost(void) { return 0; }
static inline int find_second_max_cap(void) { return -EINVAL; }
static inline void gb_qos_update_request(struct gb_qos_request *req, u32 new_value) { }
#endif

#if defined(CONFIG_CGROUP_SCHEDTUNE) && (defined(CONFIG_SCHED_EHMP) || defined(CONFIG_SCHED_EMS))
int kernel_prefer_perf(int grp_idx);
extern struct kobj_attribute exynos_kernel_prefer_perf_attr;
void request_kernel_prefer_perf(int grp_idx, int enable);
#else
static inline void request_kernel_prefer_perf(int grp_idx, int enable) { }
#endif

#endif /* _LINUX_EXYNOS_SCHED_BOOST_H */
