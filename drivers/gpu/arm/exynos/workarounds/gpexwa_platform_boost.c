// SPDX-License-Identifier: GPL-2.0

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

/* Implements */
#include <gpexwa_platform_boost.h>

/* Shared Exynos scheduler boost provider. */
#include <sched.h>
#include <linux/exynos_sched_boost.h>
static struct gb_qos_request gb_req = {
		.name = "ehmp_boost",
};

#include <gpexbe_qos.h>
#include <gpexbe_devicetree.h>

#define QOS_TIMEOUT (100000)

/* Uses */
struct platform_boost_info {
	struct mutex gpu_sched_hmp_lock;
	bool ctx_need_qos;
	int lock_clock;
} platform_boost_info;

void gpexwa_platform_boost_set(void)
{
	mutex_lock(&platform_boost_info.gpu_sched_hmp_lock);
	if (!platform_boost_info.ctx_need_qos) {
		platform_boost_info.ctx_need_qos = true;
		gb_qos_update_request(&gb_req, 100);
	}
	mutex_unlock(&platform_boost_info.gpu_sched_hmp_lock);

	gpexbe_qos_request_update_timeout(PMQOS_MIDDLE | PMQOS_MIN, platform_boost_info.lock_clock, QOS_TIMEOUT);
}

void gpexwa_platform_boost_unset(void)
{
	mutex_lock(&platform_boost_info.gpu_sched_hmp_lock);
	if (platform_boost_info.ctx_need_qos) {
		platform_boost_info.ctx_need_qos = false;
		gb_qos_update_request(&gb_req, 0);
	}
	mutex_unlock(&platform_boost_info.gpu_sched_hmp_lock);
}

bool gpexwa_platform_boost_skip_ifpo_power_down(void)
{
	return platform_boost_info.ctx_need_qos;
}

int gpexwa_platform_boost_init(void)
{
	mutex_init(&platform_boost_info.gpu_sched_hmp_lock);
	platform_boost_info.ctx_need_qos = false;

	platform_boost_info.lock_clock = gpexbe_devicetree_get_int(gpu_boost_egl_min_lock);

	return 0;
}

void gpexwa_platform_boost_term(void)
{
	gpexwa_platform_boost_unset();
}
