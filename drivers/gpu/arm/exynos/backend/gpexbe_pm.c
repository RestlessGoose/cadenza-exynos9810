/* SPDX-License-Identifier: GPL-2.0 */

/*
 * (C) COPYRIGHT 2021 Samsung Electronics Inc. All rights reserved.
 *
 * This program is free software and is provided to you under the terms of the
 * GNU General Public License version 2 as published by the Free Software
 * Foundation, and any use by you of this program is subject to the terms
 * of such GNU licence.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, you can access it online at
 * http://www.gnu.org/licenses/gpl-2.0.html.
 */

#include <trace/events/gpex.h>
#include <linux/errno.h>

/* TODO: separate cal-if and pmu-if dependent stuff */
#include <soc/samsung/cal-if.h>
#include <soc/samsung/exynos-pd.h>
#include <linux/of.h>
#include <linux/of_platform.h>

#if IS_ENABLED(CONFIG_EXYNOS_PMU)
#include <soc/samsung/exynos-pmu.h>
#endif
#if IS_ENABLED(CONFIG_EXYNOS_PMU_IF)
#include <soc/samsung/exynos-pmu-if.h>
#endif

#include <gpex_utils.h>
#include <gpexbe_devicetree.h>

#include <gpexbe_pm.h>

static struct exynos_pm_domain *exynos_pm_domain;
static struct platform_device *domain_pdev;
static unsigned int gpu_pmu_status_reg_offset;
static unsigned int gpu_pmu_status_local_pwr_mask;

int gpexbe_pm_get_status(void)
{
	int ret = 0;
	unsigned int val = 0xf;

	exynos_pmu_read(gpu_pmu_status_reg_offset, &val);

	ret = ((val & gpu_pmu_status_local_pwr_mask) == gpu_pmu_status_local_pwr_mask) ? 1 : 0;

	return ret;
}
struct exynos_pm_domain *gpexbe_pm_get_exynos_pm_domain(void)
{
	return exynos_pm_domain;
}

void gpexbe_pm_access_lock(void)
{
	//DEBUG_ASSERT(exynos_pm_domain)
	mutex_lock(&exynos_pm_domain->access_lock);
}

void gpexbe_pm_access_unlock(void)
{
	//DEBUG_ASSERT(exynos_pm_domain)
	mutex_unlock(&exynos_pm_domain->access_lock);
}

static int gpexbe_pm_pd_control(int target_status)
{
	int status;

	gpexbe_pm_access_lock();

	status = cal_pd_status(exynos_pm_domain->cal_pdid);
	if (status == target_status) {
		gpexbe_pm_access_unlock();
		GPU_LOG(MALI_EXYNOS_DEBUG,
			"%s: status checking : Already gpu inter frame power %d\n", __func__,
			target_status);
		return 0;
	}

	trace_gpex_ifpo(target_status, -EINPROGRESS);
	if (cal_pd_control(exynos_pm_domain->cal_pdid, target_status) != 0) {
		trace_gpex_ifpo(target_status, -EIO);
		gpexbe_pm_access_unlock();
		GPU_LOG(MALI_EXYNOS_ERROR, "%s: failed to gpu inter frame power %d\n", __func__,
			target_status);
		return -1;
	}

	status = cal_pd_status(exynos_pm_domain->cal_pdid);
	trace_gpex_ifpo(target_status, status == target_status ? 0 : -EIO);
	if (status != target_status) {
		gpexbe_pm_access_unlock();
		GPU_LOG(MALI_EXYNOS_ERROR, "%s: status error : gpu inter frame power %d\n",
			__func__, target_status);
		return -1;
	}

	gpexbe_pm_access_unlock();
	GPU_LOG_DETAILED(MALI_EXYNOS_DEBUG, LSI_IFPM_POWER_ON, 0u, 0u,
			 "gpu inter frame power on\n");

	return 0;
}

int gpexbe_pm_pd_control_up(void)
{
	return gpexbe_pm_pd_control(1);
}

int gpexbe_pm_pd_control_down(void)
{
	return gpexbe_pm_pd_control(0);
}

int gpexbe_pm_init(void)
{
	struct device *dev = gpexbe_devicetree_get_gpu_dt()->dev;
	struct device_node *np;
	struct platform_device *pdev;
	struct exynos_pm_domain *pd;

	/* Use the same provider as the Samsung genpd attachment path. */
	np = of_parse_phandle(dev->of_node, "samsung,power-domain", 0);
	if (!np)
		return -EINVAL;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -EPROBE_DEFER;

	pd = platform_get_drvdata(pdev);
	if (!pd) {
		put_device(&pdev->dev);
		return -EPROBE_DEFER;
	}
	exynos_pm_domain = pd;
	domain_pdev = pdev;

	gpu_pmu_status_reg_offset = gpexbe_devicetree_get_int(gpu_pmu_status_reg_offset);
	gpu_pmu_status_local_pwr_mask = gpexbe_devicetree_get_int(gpu_pmu_status_local_pwr_mask);

	return 0;
}

void gpexbe_pm_term(void)
{
	exynos_pm_domain = NULL;
	put_device(&domain_pdev->dev);
	domain_pdev = NULL;
}
