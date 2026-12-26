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

#include <linux/errno.h>
#include <linux/of.h>

#include <gpex_ifpo.h>
#include <gpex_utils.h>
#include <gpex_clock.h>
#include <gpexbe_devicetree.h>
#include <gpexbe_pm.h>
#include <gpexwa_platform_boost.h>

struct ifpo_info {
	ifpo_mode mode;
	ifpo_status status;
};

static struct ifpo_info ifpo;

static ssize_t show_ifpo_enabled(char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", gpex_ifpo_get_mode());
}
CREATE_SYSFS_DEVICE_READ_FUNCTION(show_ifpo_enabled);

static ssize_t set_ifpo_enabled(const char *buf, size_t count)
{
	bool enable;

	if (!sysfs_streq(buf, "0") && !sysfs_streq(buf, "1"))
		return -EINVAL;
	enable = buf[0] == '1';

	/* Only gate future idle entries. Never touch a suspended domain. */
	gpex_clock_mutex_lock();
	WRITE_ONCE(ifpo.mode, enable ? IFPO_ENABLED : IFPO_DISABLED);
	gpex_clock_mutex_unlock();
	return count;
}
CREATE_SYSFS_DEVICE_WRITE_FUNCTION(set_ifpo_enabled);

int gpex_ifpo_power_down(void)
{
	int ret = 0;

	if (gpexwa_platform_boost_skip_ifpo_power_down())
		return 0;

	gpex_clock_mutex_lock();

	if (!ifpo.mode) {
		gpex_clock_mutex_unlock();
		return 0;
	}

	/* inter frame power off */
	ret = gpexbe_pm_pd_control_down();

	if (!ret) {
		gpex_clock_idle_locked();
		ifpo.status = IFPO_POWER_DOWN;
	}

	gpex_clock_mutex_unlock();

	return ret;
}

int gpex_ifpo_power_up(void)
{
	int ret = 0;

	gpex_clock_mutex_lock();

	/* A disable while down still owes a wake, including before RTPM off. */
	if (!ifpo.mode && ifpo.status != IFPO_POWER_DOWN) {
		gpex_clock_mutex_unlock();
		return 0;
	}

	/* inter frame power on */
	ret = gpexbe_pm_pd_control_up();

	if (!ret)
		ifpo.status = IFPO_POWER_UP;

	gpex_clock_mutex_unlock();

	return ret;
}

/* return non-zero value when power off for now */
ifpo_status gpex_ifpo_get_status(void)
{
	return ifpo.status;
}

ifpo_mode gpex_ifpo_get_mode(void)
{
	return READ_ONCE(ifpo.mode);
}

int gpex_ifpo_init(void)
{
	gpu_dt *dt = gpexbe_devicetree_get_gpu_dt();

	ifpo.mode = gpexbe_devicetree_get_int(gpu_inter_frame_pm) ?
		IFPO_ENABLED : IFPO_DISABLED;
	ifpo.status = IFPO_POWER_UP;
	/* A qualified device may boot with IFPO disabled. */
	if (ifpo.mode || of_property_read_bool(dt->dev->of_node,
					       "cadenza,ifpo-supported"))
		GPEX_UTILS_SYSFS_DEVICE_FILE_ADD(ifpo_enabled, show_ifpo_enabled,
						set_ifpo_enabled);

	return 0;
}

void gpex_ifpo_term(void)
{
	if (ifpo.status == IFPO_POWER_DOWN)
		gpex_ifpo_power_up();
	ifpo.mode = IFPO_DISABLED;
}
