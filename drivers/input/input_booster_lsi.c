// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung SM-N975F input_booster_lsi.c adapted for Exynos 9810.
 * Two CPU clusters, Cadenza's dedicated EMS touch source and Exynos
 * cpuidle UCC. The ordered booster queue owns these requests.
 */
#include <linux/input/input_booster.h>
#include <linux/pm_qos.h>
#include <linux/exynos-ucc.h>
#include <linux/exynos_sched_boost.h>
#include <linux/mali_exynos_if.h>

static struct pm_qos_request cluster1_qos;
static struct pm_qos_request cluster0_qos;
static struct pm_qos_request mif_qos;
static struct pm_qos_request int_qos;
static struct ucc_req ucc_req = {
	.name = "input",
};

static struct pm_qos_request * const requests[] = {
	[IB_CLUSTER1] = &cluster1_qos,
	[IB_CLUSTER0] = &cluster0_qos,
	[IB_MIF] = &mif_qos,
	[IB_INT] = &int_qos,
};

void ib_set_booster(const int *values)
{
	static int applied[MAX_RES_COUNT];
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(requests); i++) {
		if (applied[i] != values[i]) {
			pm_qos_update_request(requests[i], values[i]);
			applied[i] = values[i];
		}
	}

	if (values[IB_HMPBOOST] != applied[IB_HMPBOOST]) {
		set_kernel_prefer_perf(KERNEL_PERF_TOUCH,
				       !!values[IB_HMPBOOST]);
		if (values[IB_HMPBOOST])
			gpex_pm_mark_busy();
		applied[IB_HMPBOOST] = values[IB_HMPBOOST];
	}

	if (values[IB_UCC] && !ucc_req.active)
		ucc_add_request(&ucc_req, values[IB_UCC]);
	else if (!values[IB_UCC] && ucc_req.active)
		ucc_remove_request(&ucc_req);
}

void input_booster_init_vendor(void)
{
	pm_qos_add_request(&cluster1_qos, PM_QOS_CLUSTER1_FREQ_MIN,
			   PM_QOS_CLUSTER1_FREQ_MIN_DEFAULT_VALUE);
	pm_qos_add_request(&cluster0_qos, PM_QOS_CLUSTER0_FREQ_MIN,
			   PM_QOS_CLUSTER0_FREQ_MIN_DEFAULT_VALUE);
	pm_qos_add_request(&mif_qos, PM_QOS_BUS_THROUGHPUT,
			   PM_QOS_BUS_THROUGHPUT_DEFAULT_VALUE);
	pm_qos_add_request(&int_qos, PM_QOS_DEVICE_THROUGHPUT,
			   PM_QOS_DEVICE_THROUGHPUT_DEFAULT_VALUE);
}

void input_booster_exit_vendor(void)
{
	int zero[MAX_RES_COUNT] = { };

	ib_set_booster(zero);
	pm_qos_remove_request(&cluster1_qos);
	pm_qos_remove_request(&cluster0_qos);
	pm_qos_remove_request(&mif_qos);
	pm_qos_remove_request(&int_qos);
}
