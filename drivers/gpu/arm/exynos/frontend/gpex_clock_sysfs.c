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

#include <gpex_clock.h>
#include <gpex_pm.h>
#include <gpex_dvfs.h>
#include <gpex_utils.h>

#include "gpex_clock_internal.h"

static struct _clock_info *clk_info;

/*************************************
 * sysfs node functions
 *************************************/
GPEX_STATIC ssize_t show_clock(char *buf)
{
	ssize_t len = 0;
	int clock = 0;

	gpex_pm_lock();
	if (gpex_pm_get_status(false))
		clock = gpex_clock_get_clock_slow();
	gpex_pm_unlock();

	len += snprintf(buf + len, PAGE_SIZE - len, "%d", clock);

	return gpex_utils_sysfs_endbuf(buf, len);
}
CREATE_SYSFS_DEVICE_READ_FUNCTION(show_clock)
CREATE_SYSFS_KOBJECT_READ_FUNCTION(show_clock)

GPEX_STATIC ssize_t set_clock(const char *buf, size_t count)
{
	int clk = 0;
	int ret;

	ret = kstrtoint(buf, 0, &clk);
	if (ret) {
		GPU_LOG(MALI_EXYNOS_WARNING, "%s: invalid value\n", __func__);
		return -ENOENT;
	}

	if (clk && gpex_clock_get_table_idx(clk) < 0)
		return -EINVAL;

	ret = clk ? gpex_dvfs_set_manual_clock(clk) : gpex_dvfs_enable();
	if (ret)
		return ret;
	return count;
}
CREATE_SYSFS_DEVICE_WRITE_FUNCTION(set_clock)

GPEX_STATIC int gpu_get_asv_table(char *buf, size_t buf_size)
{
	int i = 0;
	int len = 0;
	int min_clock_idx = 0;

	if (buf == NULL)
		return 0;

	len += snprintf(buf + len, buf_size - len, "GPU, vol\n");

	min_clock_idx = gpex_clock_get_table_idx(clk_info->gpu_min_clock);

	for (i = gpex_clock_get_table_idx(clk_info->gpu_max_clock); i <= min_clock_idx; i++) {
		len += snprintf(buf + len, buf_size - len, "%d, %7d\n", clk_info->table[i].clock,
				clk_info->table[i].voltage);
	}

	return len;
}

GPEX_STATIC ssize_t show_asv_table(char *buf)
{
	ssize_t ret = 0;

	ret += gpu_get_asv_table(buf + ret, (size_t)PAGE_SIZE - ret);

	if (ret < PAGE_SIZE - 1) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "\n");
	} else {
		buf[PAGE_SIZE - 2] = '\n';
		buf[PAGE_SIZE - 1] = '\0';
		ret = PAGE_SIZE - 1;
	}

	return ret;
}
CREATE_SYSFS_DEVICE_READ_FUNCTION(show_asv_table)

GPEX_STATIC ssize_t show_time_in_state(char *buf)
{
	ssize_t ret = 0;
	int i;

	gpex_clock_mutex_lock();
	gpex_clock_account_locked(clk_info->resident_clock);

	for (i = gpex_clock_get_table_idx(clk_info->gpu_min_clock);
	     i >= gpex_clock_get_table_idx(clk_info->gpu_max_clock); i--) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "%d %llu %llu\n",
				clk_info->table[i].clock, clk_info->table[i].time,
				clk_info->table[i].time_busy / 100);
	}
	gpex_clock_mutex_unlock();

	if (ret >= PAGE_SIZE - 1) {
		buf[PAGE_SIZE - 2] = '\n';
		buf[PAGE_SIZE - 1] = '\0';
		ret = PAGE_SIZE - 1;
	}

	return ret;
}
CREATE_SYSFS_DEVICE_READ_FUNCTION(show_time_in_state)

GPEX_STATIC ssize_t reset_time_in_state(const char *buf, size_t count)
{
	gpex_clock_mutex_lock();
	gpex_clock_init_time_in_state();
	gpex_clock_mutex_unlock();

	return count;
}
CREATE_SYSFS_DEVICE_WRITE_FUNCTION(reset_time_in_state)

GPEX_STATIC ssize_t set_max_lock_dvfs(const char *buf, size_t count)
{
	int clock, ret;

	if (kstrtoint(buf, 0, &clock) || clock < 0)
		return -EINVAL;
	ret = gpex_clock_lock_clock(clock ? GPU_CLOCK_MAX_LOCK : GPU_CLOCK_MAX_UNLOCK,
				    SYSFS_LOCK, clock);
	if (ret)
		return ret;
	return count;
}
CREATE_SYSFS_DEVICE_WRITE_FUNCTION(set_max_lock_dvfs)
CREATE_SYSFS_KOBJECT_WRITE_FUNCTION(set_max_lock_dvfs)

GPEX_STATIC ssize_t show_max_lock_dvfs(char *buf)
{
	ssize_t ret = 0;
	unsigned long flags;
	int locked_clock = -1;
	int user_locked_clock = -1;

	gpex_dvfs_spin_lock(&flags);
	locked_clock = clk_info->max_lock;
	user_locked_clock = clk_info->user_max_lock_input;
	gpex_dvfs_spin_unlock(&flags);

	if (locked_clock > 0)
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "%d / %d", locked_clock,
				user_locked_clock);
	else
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "-1");

	if (ret < PAGE_SIZE - 1) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "\n");
	} else {
		buf[PAGE_SIZE - 2] = '\n';
		buf[PAGE_SIZE - 1] = '\0';
		ret = PAGE_SIZE - 1;
	}

	return ret;
}
CREATE_SYSFS_DEVICE_READ_FUNCTION(show_max_lock_dvfs)

GPEX_STATIC ssize_t show_max_lock_dvfs_kobj(char *buf)
{
	ssize_t ret = 0;
	unsigned long flags;
	int locked_clock = -1;

	gpex_dvfs_spin_lock(&flags);
	locked_clock = clk_info->max_lock;
	gpex_dvfs_spin_unlock(&flags);

	if (!locked_clock || locked_clock > clk_info->gpu_max_clock_limit)
		locked_clock = clk_info->gpu_max_clock_limit;
	ret += snprintf(buf + ret, PAGE_SIZE - ret, "%d", locked_clock);

	if (ret < PAGE_SIZE - 1) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "\n");
	} else {
		buf[PAGE_SIZE - 2] = '\n';
		buf[PAGE_SIZE - 1] = '\0';
		ret = PAGE_SIZE - 1;
	}

	return ret;
}
CREATE_SYSFS_KOBJECT_READ_FUNCTION(show_max_lock_dvfs_kobj)

GPEX_STATIC ssize_t set_min_lock_dvfs(const char *buf, size_t count)
{
	int clock, ret;

	if (kstrtoint(buf, 0, &clock) || clock < 0)
		return -EINVAL;
	ret = gpex_clock_lock_clock(clock ? GPU_CLOCK_MIN_LOCK : GPU_CLOCK_MIN_UNLOCK,
				    SYSFS_LOCK, clock);
	if (ret)
		return ret;
	return count;
}
CREATE_SYSFS_DEVICE_WRITE_FUNCTION(set_min_lock_dvfs)
CREATE_SYSFS_KOBJECT_WRITE_FUNCTION(set_min_lock_dvfs)

GPEX_STATIC ssize_t show_min_lock_dvfs(char *buf)
{
	ssize_t ret = 0;
	unsigned long flags;
	int locked_clock = -1;
	int user_locked_clock = -1;

	gpex_dvfs_spin_lock(&flags);
	locked_clock = clk_info->min_lock;
	user_locked_clock = clk_info->user_min_lock_input;
	gpex_dvfs_spin_unlock(&flags);

	if (locked_clock > 0)
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "%d / %d", locked_clock,
				user_locked_clock);
	else
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "-1");

	if (ret < PAGE_SIZE - 1) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "\n");
	} else {
		buf[PAGE_SIZE - 2] = '\n';
		buf[PAGE_SIZE - 1] = '\0';
		ret = PAGE_SIZE - 1;
	}

	return ret;
}
CREATE_SYSFS_DEVICE_READ_FUNCTION(show_min_lock_dvfs)

GPEX_STATIC ssize_t show_min_lock_dvfs_kobj(char *buf)
{
	ssize_t ret = 0;
	unsigned long flags;
	int locked_clock = -1;

	gpex_dvfs_spin_lock(&flags);
	locked_clock = clk_info->min_lock;
	gpex_dvfs_spin_unlock(&flags);

	if (locked_clock > 0)
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "%d", locked_clock);
	else
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "%d", clk_info->gpu_min_clock);

	if (ret < PAGE_SIZE - 1) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "\n");
	} else {
		buf[PAGE_SIZE - 2] = '\n';
		buf[PAGE_SIZE - 1] = '\0';
		ret = PAGE_SIZE - 1;
	}

	return ret;
}
CREATE_SYSFS_KOBJECT_READ_FUNCTION(show_min_lock_dvfs_kobj)

GPEX_STATIC ssize_t set_mm_min_lock_dvfs(const char *buf, size_t count)
{
	int ret, clock;

	if (kstrtoint(buf, 0, &clock) || clock < 0)
		return -EINVAL;
	if (clock) {
		clock = gpex_get_valid_gpu_clock(clock, true);
		if (clock < 0)
			return -EINVAL;
		clock = min(clock, gpex_clock_get_max_clock_limit());
		if (clock == gpex_clock_get_min_clock())
			clock = 0;
	}
	ret = gpex_pm_set_mm_clock(clock);
	if (ret)
		return ret;
	return count;
}
CREATE_SYSFS_KOBJECT_WRITE_FUNCTION(set_mm_min_lock_dvfs)

GPEX_STATIC ssize_t show_mm_min_lock_dvfs(char *buf)
{
	ssize_t ret = 0;
	unsigned long flags;
	int locked_clock = -1;

	gpex_dvfs_spin_lock(&flags);
	locked_clock = clk_info->min_lock;
	gpex_dvfs_spin_unlock(&flags);

	if (locked_clock > 0)
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "%d", locked_clock);
	else
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "%d", gpex_clock_get_min_clock());

	if (ret < PAGE_SIZE - 1) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "\n");
	} else {
		buf[PAGE_SIZE - 2] = '\n';
		buf[PAGE_SIZE - 1] = '\0';
		ret = PAGE_SIZE - 1;
	}

	return ret;
}
CREATE_SYSFS_KOBJECT_READ_FUNCTION(show_mm_min_lock_dvfs)

GPEX_STATIC ssize_t show_max_lock_status(char *buf)
{
	ssize_t ret = 0;
	unsigned long flags;
	int i;
	int max_lock_status[NUMBER_LOCK];

	gpex_dvfs_spin_lock(&flags);
	for (i = 0; i < NUMBER_LOCK; i++)
		max_lock_status[i] = clk_info->user_max_lock[i];
	gpex_dvfs_spin_unlock(&flags);

	for (i = 0; i < NUMBER_LOCK; i++)
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "[%d:%d]", i, max_lock_status[i]);

	if (ret < PAGE_SIZE - 1) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "\n");
	} else {
		buf[PAGE_SIZE - 2] = '\n';
		buf[PAGE_SIZE - 1] = '\0';
		ret = PAGE_SIZE - 1;
	}

	return ret;
}
CREATE_SYSFS_DEVICE_READ_FUNCTION(show_max_lock_status)

GPEX_STATIC ssize_t show_min_lock_status(char *buf)
{
	ssize_t ret = 0;
	unsigned long flags;
	int i;
	int min_lock_status[NUMBER_LOCK];

	gpex_dvfs_spin_lock(&flags);
	for (i = 0; i < NUMBER_LOCK; i++)
		min_lock_status[i] = clk_info->user_min_lock[i];
	gpex_dvfs_spin_unlock(&flags);

	for (i = 0; i < NUMBER_LOCK; i++)
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "[%d:%d]", i, min_lock_status[i]);

	if (ret < PAGE_SIZE - 1) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "\n");
	} else {
		buf[PAGE_SIZE - 2] = '\n';
		buf[PAGE_SIZE - 1] = '\0';
		ret = PAGE_SIZE - 1;
	}

	return ret;
}
CREATE_SYSFS_DEVICE_READ_FUNCTION(show_min_lock_status)

GPEX_STATIC ssize_t show_gpu_freq_table(char *buf)
{
	ssize_t ret = 0;
	int i = 0;

	/* TODO: find a better way to make sure this table is initialized...
	 * May be freq table should be initializesd even if DVFS is disabled?
	 * */
	if (!clk_info->table)
		return ret;

	for (i = gpex_clock_get_table_idx(clk_info->gpu_min_clock);
	     i >= gpex_clock_get_table_idx(clk_info->gpu_max_clock); i--) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "%d ", clk_info->table[i].clock);
	}

	if (ret < PAGE_SIZE - 1) {
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "\n");
	} else {
		buf[PAGE_SIZE - 2] = '\n';
		buf[PAGE_SIZE - 1] = '\0';
		ret = PAGE_SIZE - 1;
	}

	return ret;
}
CREATE_SYSFS_KOBJECT_READ_FUNCTION(show_gpu_freq_table)

GPEX_STATIC ssize_t show_volt(char *buf)
{
	ssize_t len = 0;
	int volt = 0;

	gpex_clock_mutex_lock();
	gpex_pm_lock();
	if (gpex_pm_get_status(false)) {
		int clk = gpex_clock_get_clock_slow();
		int v = gpex_clock_get_voltage(clk);

		if (v > 0)
			volt = v;
	}
	gpex_pm_unlock();
	gpex_clock_mutex_unlock();

	len += scnprintf(buf + len, PAGE_SIZE - len, "%d", volt);

	return gpex_utils_sysfs_endbuf(buf, len);
}
CREATE_SYSFS_DEVICE_READ_FUNCTION(show_volt)
CREATE_SYSFS_KOBJECT_READ_FUNCTION(show_volt)

GPEX_STATIC ssize_t show_volt_table(char *buf)
{
	ssize_t len = 0;
	int i, max_idx, min_idx;

	gpex_clock_mutex_lock();
	max_idx = gpex_clock_get_table_idx(clk_info->gpu_max_clock);
	min_idx = gpex_clock_get_table_idx(clk_info->gpu_min_clock);

	if (max_idx >= 0 && min_idx >= max_idx && min_idx < clk_info->table_size) {
		for (i = max_idx; i <= min_idx; i++) {
			len += scnprintf(buf + len, PAGE_SIZE - len, "%u %u\n",
					 clk_info->table[i].clock,
					 clk_info->table[i].voltage);
		}
	}
	gpex_clock_mutex_unlock();

	return len;
}
CREATE_SYSFS_DEVICE_READ_FUNCTION(show_volt_table)

GPEX_STATIC ssize_t set_volt_table(const char *buf, size_t count)
{
	char input[512];
	char *p, *tok;
	unsigned int vals[GPU_VOLT_MAX_OPPS];
	int tokens = 0;
	int ret;

	if (!count || count >= sizeof(input) || memchr(buf, '\0', count))
		return -EINVAL;

	memcpy(input, buf, count);
	input[count] = '\0';
	p = strim(input);
	if (!*p)
		return -EINVAL;

	while ((tok = strsep(&p, " \t\n\r")) != NULL) {
		if (!*tok)
			continue;
		if (tokens >= GPU_VOLT_MAX_OPPS)
			return -EINVAL;
		if (kstrtouint(tok, 10, &vals[tokens]))
			return -EINVAL;
		tokens++;
	}

	if (tokens == 2)
		ret = gpex_clock_set_voltage(vals[0], vals[1]);
	else
		ret = gpex_clock_set_voltage_table(vals, tokens);

	return ret ? ret : count;
}
CREATE_SYSFS_DEVICE_WRITE_FUNCTION(set_volt_table)

int gpex_clock_sysfs_init(struct _clock_info *_clk_info)
{
	clk_info = _clk_info;

	GPEX_UTILS_SYSFS_DEVICE_FILE_ADD(clock, show_clock, set_clock);
	GPEX_UTILS_SYSFS_DEVICE_FILE_ADD_RO(asv_table, show_asv_table);
	GPEX_UTILS_SYSFS_DEVICE_FILE_ADD(time_in_state, show_time_in_state, reset_time_in_state);
	GPEX_UTILS_SYSFS_DEVICE_FILE_ADD(dvfs_max_lock, show_max_lock_dvfs, set_max_lock_dvfs);
	GPEX_UTILS_SYSFS_DEVICE_FILE_ADD(dvfs_min_lock, show_min_lock_dvfs, set_min_lock_dvfs);
	GPEX_UTILS_SYSFS_DEVICE_FILE_ADD_RO(dvfs_max_lock_status, show_max_lock_status);
	GPEX_UTILS_SYSFS_DEVICE_FILE_ADD_RO(dvfs_min_lock_status, show_min_lock_status);
	GPEX_UTILS_SYSFS_DEVICE_FILE_ADD_RO(volt, show_volt);
	GPEX_UTILS_SYSFS_DEVICE_FILE_ADD(volt_table, show_volt_table, set_volt_table);

	GPEX_UTILS_SYSFS_KOBJECT_FILE_ADD(gpu_max_clock, show_max_lock_dvfs_kobj,
					  set_max_lock_dvfs);
	GPEX_UTILS_SYSFS_KOBJECT_FILE_ADD(gpu_min_clock, show_min_lock_dvfs_kobj,
					  set_min_lock_dvfs);
	GPEX_UTILS_SYSFS_KOBJECT_FILE_ADD(gpu_mm_min_clock, show_mm_min_lock_dvfs,
					  set_mm_min_lock_dvfs);
	GPEX_UTILS_SYSFS_KOBJECT_FILE_ADD_RO(gpu_clock, show_clock);
	GPEX_UTILS_SYSFS_KOBJECT_FILE_ADD_RO(gpu_freq_table, show_gpu_freq_table);
	GPEX_UTILS_SYSFS_KOBJECT_FILE_ADD_RO(gpu_volt, show_volt);

	return 0;
}
