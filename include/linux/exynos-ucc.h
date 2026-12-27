/*
 * Copyright (c) 2019 Samsung Electronics Co., Ltd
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

#ifndef _LINUX_EXYNOS_UCC_H
#define _LINUX_EXYNOS_UCC_H

#include <linux/compiler.h>
#include <linux/cpumask.h>
#include <linux/init.h>
#include <linux/plist.h>

/* Zero-initialize per owner and remove before freeing. */
struct ucc_req {
	struct plist_node node;
	int active;
	char name[20];
};

#ifdef CONFIG_ARM64_EXYNOS_CPUIDLE
extern void __init init_exynos_ucc(void);
extern bool ucc_index_valid(int value);
extern const struct cpumask *exynos_ucc_cstate;

static inline int filter_cstate(int cpu, int index)
{
	const struct cpumask *mask;

	if (index <= 0)
		return index;

	mask = lockless_dereference(exynos_ucc_cstate);
	if (mask && !cpumask_test_cpu(cpu, mask))
		return 0;

	return index;
}
extern void ucc_add_request(struct ucc_req *req, int value);
extern void ucc_update_request(struct ucc_req *req, int value);
extern void ucc_remove_request(struct ucc_req *req);
#else
static inline bool ucc_index_valid(int value) { return false; }
static inline int filter_cstate(int cpu, int index) { return index; }
static inline void ucc_add_request(struct ucc_req *req, int value) { }
static inline void ucc_update_request(struct ucc_req *req, int value) { }
static inline void ucc_remove_request(struct ucc_req *req) { }
#endif

#endif /* _LINUX_EXYNOS_UCC_H */
