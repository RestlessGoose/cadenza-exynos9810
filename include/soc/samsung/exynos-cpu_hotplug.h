/*
 * Copyright (c) 2015 Samsung Electronics Co., Ltd.
 *		http://www.samsung.com/
 *
 * EXYNOS - CPU Hotplug support
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#ifndef __EXYNOS_CPU_HOTPLUG_H
#define __EXYNOS_CPU_HOTPLUG_H __FILE__

#define FAST_HP		0xFA57

void exynos_cpu_hotplug_cpufreq_ready(void);

#define UPDATE_ONLINE_CPU (1)
static BLOCKING_NOTIFIER_HEAD(exynos_cpuhotplug_notifier_list);
int exynos_cpuhotplug_register_notifier(struct notifier_block *nb, unsigned int list);
int exynos_cpuhotplug_unregister_notifier(struct notifier_block *nb, unsigned int list);

#endif /* __EXYNOS_CPU_HOTPLUG_H */
