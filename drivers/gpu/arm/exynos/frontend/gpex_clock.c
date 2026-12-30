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

#define CREATE_TRACE_POINTS
#include <trace/events/gpex.h>
#undef CREATE_TRACE_POINTS
#include <linux/slab.h>

#include <gpex_clock.h>
#include <gpex_qos.h>
#include <gpex_pm.h>
#include <gpex_dvfs.h>
#include <gpex_ifpo.h>
#include <gpex_utils.h>
#include <gpexbe_devicetree.h>
#include <gpexbe_clock.h>
#include <gpexbe_utilization.h>
#include <gpexbe_debug.h>

#include "gpex_clock_internal.h"

#define CPU_MAX INT_MAX
#define GPEX_COLD_WAKE_CLOCK 385000

static struct _clock_info clk_info;

int gpex_clock_get_boot_clock(void)
{
	return clk_info.boot_clock;
}
int gpex_clock_get_max_clock(void)
{
	return clk_info.gpu_max_clock;
}
int gpex_clock_get_max_clock_limit(void)
{
	return clk_info.gpu_max_clock_limit;
}
int gpex_clock_get_min_clock(void)
{
	return clk_info.gpu_min_clock;
}
int gpex_clock_get_cur_clock(void)
{
	return READ_ONCE(clk_info.cur_clock);
}
int gpex_clock_get_max_lock(void)
{
	return clk_info.max_lock;
}
bool gpex_clock_has_mm_lock(void)
{
	return READ_ONCE(clk_info.user_min_lock[MM_LOCK]) > 0;
}

int gpex_clock_get_min_lock(void)
{
	return clk_info.min_lock;
}
int gpex_clock_get_clock(int level)
{
	return clk_info.table[level].clock;
}
u64 gpex_clock_get_time_busy(int level)
{
	return clk_info.table[level].time_busy;
}
/*******************************************
 * static helper functions
 ******************************************/
static int gpex_clock_update_config_data_from_dt(void)
{
	int ret = 0;
	struct freq_volt *fv_array;
	dt_clock_item *dt_clock_table = gpexbe_devicetree_get_clock_table();
	int asv_lv_num, cal_max;
	int i, j;

	clk_info.gpu_max_clock = gpexbe_devicetree_get_int(gpu_max_clock);
	clk_info.gpu_min_clock = gpexbe_devicetree_get_int(gpu_min_clock);
	clk_info.boot_clock = gpexbe_devicetree_get_int(gpu_dvfs_start_clock);
	if (!clk_info.boot_clock)
		clk_info.boot_clock = gpexbe_clock_get_boot_freq();
	clk_info.gpu_max_clock_limit = gpexbe_devicetree_get_int(gpu_max_clock_limit);
	cal_max = gpexbe_clock_get_oc_max_freq();
	if (cal_max < clk_info.gpu_min_clock || clk_info.gpu_min_clock <= 0)
		return -EINVAL;
	if (!clk_info.gpu_max_clock_limit || clk_info.gpu_max_clock_limit > cal_max)
		clk_info.gpu_max_clock_limit = cal_max;

	/* TODO: rename the table_size variable to something more sensible like  row_cnt */
	clk_info.table_size = gpexbe_devicetree_get_int(gpu_dvfs_table_size.row);
	clk_info.table = kcalloc(clk_info.table_size, sizeof(gpu_clock_info), GFP_KERNEL);

	if (!clk_info.table)
		return -ENOMEM;

	asv_lv_num = gpexbe_clock_get_level_num();
	if (asv_lv_num <= 0)
		return -EINVAL;
	fv_array = kcalloc(asv_lv_num, sizeof(*fv_array), GFP_KERNEL);

	if (!fv_array)
		return -ENOMEM;

	ret = gpexbe_clock_get_rate_asv_table(fv_array, asv_lv_num);
	if (ret < asv_lv_num) {
		kfree(fv_array);
		return -EINVAL;
	}

	for (i = 0; i < asv_lv_num; i++) {
		int cal_freq = fv_array[i].freq;
		int cal_vol = fv_array[i].volt;

		if (cal_freq <= clk_info.gpu_max_clock && cal_freq >= clk_info.gpu_min_clock) {
			for (j = 0; j < clk_info.table_size; j++) {
				if (cal_freq == dt_clock_table[j].clock) {
					clk_info.table[j].clock = cal_freq;
					clk_info.table[j].voltage = cal_vol;
				}
			}
		}
	}

	kfree(fv_array);

	for (j = 0; j < clk_info.table_size; j++) {
		unsigned int dt_clk = dt_clock_table[j].clock;
		unsigned int oc_volt;

		if (!clk_info.table[j].clock &&
		    dt_clk <= (unsigned int)clk_info.gpu_max_clock &&
		    dt_clk >= (unsigned int)clk_info.gpu_min_clock &&
		    gpexbe_clock_is_oc_freq(dt_clk) &&
		    !gpexbe_clock_get_oc_voltage(dt_clk, &oc_volt)) {
			clk_info.table[j].clock = dt_clk;
			clk_info.table[j].voltage = oc_volt;
		}
	}

	for (j = 0; j < clk_info.table_size; j++)
		if (!clk_info.table[j].clock || !clk_info.table[j].voltage ||
		    (j && clk_info.table[j - 1].clock <= clk_info.table[j].clock))
			return -EINVAL;

	if (gpex_clock_get_table_idx(clk_info.gpu_max_clock) < 0 ||
	    gpex_clock_get_table_idx(clk_info.gpu_min_clock) < 0 ||
	    clk_info.gpu_max_clock_limit < clk_info.gpu_min_clock)
		return -EINVAL;

	/* A firmware ceiling between rows must never be rounded up. */
	clk_info.gpu_max_clock_limit =
		gpex_get_valid_gpu_clock(clk_info.gpu_max_clock_limit, false);

	return 0;
}

int gpex_get_valid_gpu_clock(int clock, bool is_round_up)
{
	int i, min_clock_idx, max_clock_idx;

	/* Zero Value for Unlock*/
	if (clock == 0)
		return 0;

	min_clock_idx = gpex_clock_get_table_idx(gpex_clock_get_min_clock());
	max_clock_idx = gpex_clock_get_table_idx(gpex_clock_get_max_clock());

	if (clock < gpex_clock_get_min_clock())
		return clk_info.table[min_clock_idx].clock;

	if (is_round_up) {
		/* Round Up if min lock sequence */
		/* ex) invalid input 472Mhz -> valid min lock 400Mhz?500Mhz? -> min lock = 500Mhz */
		for (i = min_clock_idx; i >= max_clock_idx; i--)
			if (clock - (int)(clk_info.table[i].clock) <= 0)
				return clk_info.table[i].clock;
	} else {
		/* Round Down if max lock sequence. */
		/* ex) invalid input 472Mhz -> valid max lock 400Mhz?500Mhz? -> max lock = 400Mhz */
		for (i = max_clock_idx; i <= min_clock_idx; i++)
			if (clock - (int)(clk_info.table[i].clock) >= 0)
				return clk_info.table[i].clock;
	}

	return -1;
}

void gpex_clock_account_locked(int next)
{
	u64 now = get_jiffies_64();
	u64 delta = now - clk_info.prev_time_in_state_time;
	int level = gpex_clock_get_table_idx(clk_info.resident_clock);
	int util = gpexbe_utilization_get_utilization();

	lockdep_assert_held(&clk_info.clock_lock);
	if (level >= 0) {
		clk_info.table[level].time += delta;
		if (util >= 0 && util <= 100)
			clk_info.table[level].time_busy += delta * util;
	}
	clk_info.prev_time_in_state_time = now;
	clk_info.resident_clock = next;
}

void gpex_clock_idle_locked(void)
{
	gpex_clock_account_locked(0);
}

void gpex_clock_exit_oc_locked(void)
{
	lockdep_assert_held(&clk_info.clock_lock);

	gpex_pm_lock();
	if (gpex_pm_get_status(false))
		gpexbe_clock_exit_oc_locked();
	gpex_pm_unlock();
}

u64 gpex_clock_get_time_in_state_last_update(void)
{
	return clk_info.prev_time_in_state_time;
}

int gpex_clock_init_time_in_state(void)
{
	int i;
	int max_clk_idx = gpex_clock_get_table_idx(clk_info.gpu_max_clock);
	int min_clk_idx = gpex_clock_get_table_idx(clk_info.gpu_min_clock);

	if (max_clk_idx < 0 || min_clk_idx < max_clk_idx ||
	    gpex_clock_get_table_idx(clk_info.boot_clock) < 0)
		return -EINVAL;

	clk_info.prev_time_in_state_time = get_jiffies_64();
	for (i = max_clk_idx; i <= min_clk_idx; i++) {
		clk_info.table[i].time = 0;
		clk_info.table[i].time_busy = 0;
	}

	return 0;
}

/* clock_lock serializes the constraint snapshot with CAL programming. */
static int gpu_check_target_clock(int clock)
{
	int ceiling = clk_info.gpu_max_clock_limit;

	lockdep_assert_held(&clk_info.clock_lock);
	if (gpex_clock_get_table_idx(clock) < 0)
		return -EINVAL;

	if (clk_info.max_lock)
		ceiling = min(ceiling, clk_info.max_lock);

	/* Maxima, including thermal limits, always win a floor conflict. */
	return min(max(clock, clk_info.min_lock), ceiling);
}

/*******************************************************
 * Interfaced functions
 ******************************************************/
int gpex_clock_init(struct device **dev)
{
	int i, ret;

	mutex_init(&clk_info.clock_lock);
	clk_info.kbdev = container_of(dev, struct kbase_device, dev);
	clk_info.max_lock = 0;
	clk_info.min_lock = 0;

	for (i = 0; i < NUMBER_LOCK; i++) {
		clk_info.user_max_lock[i] = 0;
		clk_info.user_min_lock[i] = 0;
	}

	ret = gpex_clock_update_config_data_from_dt();
	if (ret)
		goto err;
	ret = gpex_clock_init_time_in_state();
	if (ret)
		goto err;
	gpex_clock_sysfs_init(&clk_info);

	gpex_utils_get_exynos_context()->clk_info = &clk_info;

	return 0;

err:
	gpex_clock_term();
	return ret;
}

void gpex_clock_term(void)
{
	kfree(clk_info.table);
	memset(&clk_info, 0, sizeof(clk_info));
}

int gpex_clock_get_table_idx(int clock)
{
	int i;

	if (clock < clk_info.gpu_min_clock)
		return -1;

	for (i = 0; i < clk_info.table_size; i++) {
		if (clk_info.table[i].clock == clock)
			return i;
	}

	return -1;
}

int gpex_clock_get_clock_slow(void)
{
	return gpexbe_clock_get_rate();
}

static int gpex_clock_apply_locked(int requested)
{
	int target = gpu_check_target_clock(requested);
	int before, actual, ret = 0;
	bool raised;

	if (target < 0)
		return target;
	if (!gpex_pm_get_power_status() || gpex_ifpo_get_status() == IFPO_POWER_DOWN)
		return -EHOSTDOWN;

	/* IFPO and runtime suspend can invalidate a cached rate. */
	gpex_pm_lock();
	if (!gpex_pm_get_status(false)) {
		gpex_pm_unlock();
		return -EHOSTDOWN;
	}
	before = gpexbe_clock_get_rate();
	gpex_pm_unlock();

	raised = target > before;
	if (raised)
		gpex_qos_set_from_clock(target);

	actual = before;
	if (target != before) {
		gpex_pm_lock();
		if (!gpex_pm_get_status(false)) {
			gpex_pm_unlock();
			if (raised)
				gpex_qos_set_from_clock(0);
			gpex_clock_idle_locked();
			return -EHOSTDOWN;
		}
		gpexbe_debug_dbg_snapshot_freq_in(before, target);
		ret = gpexbe_clock_set_rate(target);
		actual = gpexbe_clock_get_rate();
		gpexbe_debug_dbg_snapshot_freq_out(before, actual);
		gpex_pm_unlock();
	}

	trace_gpex_clock(requested, target, actual,
			 max(clk_info.gpu_min_clock, clk_info.min_lock),
			 min(clk_info.gpu_max_clock_limit,
			     clk_info.max_lock ?: clk_info.gpu_max_clock_limit), ret);

	/* Report and account the observed row even on a failed IPC. */
	if (gpex_clock_get_table_idx(actual) < 0) {
		if (raised)
			gpex_qos_set_from_clock(0);
		gpex_clock_idle_locked();
	} else {
		if (!raised || actual != target)
			gpex_qos_set_from_clock(actual);
		gpex_clock_account_locked(actual);
		WRITE_ONCE(clk_info.cur_clock, actual);
		gpex_dvfs_set_clock_callback();
	}

	if (ret || actual != target) {
		pr_warn_ratelimited("GPU clock kHz requested=%d target=%d actual=%d CAL=%d\n",
				    requested, target, actual, ret);
		return ret < 0 ? ret : -EIO;
	}
	return 0;
}

static int gpex_clock_reconcile_locked(bool cold_wake)
{
	int requested = clk_info.manual_clock ?: clk_info.cur_clock;

	if (!requested)
		requested = clk_info.boot_clock;

	if (cold_wake && !clk_info.manual_clock && gpex_dvfs_get_status()) {
		int wake_clk = gpex_get_valid_gpu_clock(GPEX_COLD_WAKE_CLOCK, true);

		if (wake_clk > requested)
			requested = wake_clk;
	}

	return gpex_clock_apply_locked(requested);
}

int gpex_clock_set(int clk)
{
	int ret;

	mutex_lock(&clk_info.clock_lock);
	if (gpex_clock_get_table_idx(clk) < 0) {
		ret = -EINVAL;
	} else {
		clk_info.manual_clock = gpex_dvfs_get_status() ? 0 : clk;
		ret = gpex_clock_apply_locked(clk);
		/* An admitted manual request remains pending until power-on. */
		if (ret == -EHOSTDOWN && clk_info.manual_clock)
			ret = 0;
	}
	mutex_unlock(&clk_info.clock_lock);
	return ret;
}

int gpex_clock_resume(bool cold_wake)
{
	int ret;

	mutex_lock(&clk_info.clock_lock);
	ret = gpex_clock_reconcile_locked(cold_wake);
	mutex_unlock(&clk_info.clock_lock);
	return ret;
}

int gpex_clock_prepare_runtime_off(void)
{
	mutex_lock(&clk_info.clock_lock);
	gpex_clock_idle_locked();
	mutex_unlock(&clk_info.clock_lock);
	return 0;
}

int gpex_clock_lock_clock(gpex_clock_lock_cmd_t lock_command, gpex_clock_lock_type_t lock_type,
			  int clock)
{
	bool floor, release;
	int i, value, bound = 0;
	int *slots;
	unsigned long flags;

	if (lock_type < TMU_LOCK || lock_type >= NUMBER_LOCK)
		return -EINVAL;

	switch (lock_command) {
	case GPU_CLOCK_MIN_LOCK:
	case GPU_CLOCK_MIN_UNLOCK:
		floor = true;
		break;
	case GPU_CLOCK_MAX_LOCK:
	case GPU_CLOCK_MAX_UNLOCK:
		floor = false;
		break;
	default:
		return -EINVAL;
	}

	release = lock_command == GPU_CLOCK_MIN_UNLOCK || lock_command == GPU_CLOCK_MAX_UNLOCK;
	value = release ? 0 : gpex_get_valid_gpu_clock(clock, floor);
	if (!release && (clock <= 0 || value <= 0))
		return -EINVAL;

	mutex_lock(&clk_info.clock_lock);
	/* Readers in the governor and sysfs take only the DVFS spinlock. */
	gpex_dvfs_spin_lock(&flags);
	if (lock_type == SYSFS_LOCK) {
		if (floor) {
			clk_info.user_min_lock_input = clock;
			value = min(value, clk_info.gpu_max_clock_limit);
			if (value == clk_info.gpu_min_clock)
				value = 0;
		} else {
			clk_info.user_max_lock_input = clock;
			if (value == clk_info.gpu_max_clock)
				value = 0;
		}
	}
	slots = floor ? clk_info.user_min_lock : clk_info.user_max_lock;
	WRITE_ONCE(slots[lock_type], value);
	for (i = 0; i < NUMBER_LOCK; i++) {
		if (!slots[i])
			continue;
		if (!bound || (floor ? slots[i] > bound : slots[i] < bound))
			bound = slots[i];
	}
	if (floor)
		clk_info.min_lock = bound;
	else
		clk_info.max_lock = bound;
	gpex_dvfs_spin_unlock(&flags);

	trace_gpex_lock(lock_type, lock_command, clock, value,
			clk_info.min_lock, clk_info.max_lock);

	/* Reevaluate both directions, including a floor unmasked by unlock. */
	/* Check live CAL on cap admission even if the cached row fits. */
	if ((!floor && !release) || !clk_info.resident_clock ||
	    gpu_check_target_clock(clk_info.manual_clock ?: clk_info.cur_clock) !=
		    clk_info.cur_clock)
		gpex_clock_reconcile_locked(false);
	mutex_unlock(&clk_info.clock_lock);
	return 0;
}

void gpex_clock_mutex_lock(void)
{
	mutex_lock(&clk_info.clock_lock);
}

void gpex_clock_mutex_unlock(void)
{
	mutex_unlock(&clk_info.clock_lock);
}

static void gpex_clock_refresh_voltage_locked(int rate)
{
	int cur;

	lockdep_assert_held(&clk_info.clock_lock);

	if (!gpex_pm_get_power_status() ||
	    gpex_ifpo_get_status() == IFPO_POWER_DOWN)
		return;

	gpex_pm_lock();
	if (gpex_pm_get_status(false)) {
		cur = gpexbe_clock_get_rate();
		if (cur == rate)
			gpexbe_clock_set_rate(rate);
	}
	gpex_pm_unlock();
}

static int gpex_clock_patch_opp_locked(int idx, unsigned int volt)
{
	int applied;

	lockdep_assert_held(&clk_info.clock_lock);

	applied = gpexbe_clock_set_opp_voltage(clk_info.table[idx].clock, volt);
	if (applied < 0)
		return applied;

	WRITE_ONCE(clk_info.table[idx].voltage, (unsigned int)applied);
	return 0;
}

int gpex_clock_set_voltage(unsigned int rate, unsigned int volt)
{
	int max_idx, min_idx, idx, ret;

	if (volt < GPU_VOLT_MIN_UV || volt > GPU_VOLT_MAX_UV)
		return -ERANGE;

	mutex_lock(&clk_info.clock_lock);
	max_idx = gpex_clock_get_table_idx(clk_info.gpu_max_clock);
	min_idx = gpex_clock_get_table_idx(clk_info.gpu_min_clock);
	idx = gpex_clock_get_table_idx((int)rate);

	if (max_idx < 0 || min_idx < max_idx ||
	    idx < max_idx || idx > min_idx) {
		ret = -EINVAL;
		goto out_unlock;
	}

	ret = gpex_clock_patch_opp_locked(idx, volt);
	if (!ret)
		gpex_clock_refresh_voltage_locked(clk_info.table[idx].clock);

out_unlock:
	mutex_unlock(&clk_info.clock_lock);
	return ret;
}

int gpex_clock_set_voltage_table(const unsigned int *volts, int count)
{
	int max_idx, min_idx, opp_count, i, ret = 0;
	bool cur_modified = false;
	int cur_rate;

	if (!volts || count <= 0 || count > GPU_VOLT_MAX_OPPS)
		return -EINVAL;

	for (i = 0; i < count; i++) {
		if (volts[i] < GPU_VOLT_MIN_UV || volts[i] > GPU_VOLT_MAX_UV)
			return -ERANGE;
	}

	mutex_lock(&clk_info.clock_lock);
	max_idx = gpex_clock_get_table_idx(clk_info.gpu_max_clock);
	min_idx = gpex_clock_get_table_idx(clk_info.gpu_min_clock);
	if (max_idx < 0 || min_idx < max_idx) {
		ret = -EINVAL;
		goto out_unlock;
	}

	opp_count = min_idx - max_idx + 1;
	if (count != opp_count) {
		ret = -EINVAL;
		goto out_unlock;
	}

	cur_rate = READ_ONCE(clk_info.cur_clock);
	for (i = 0; i < opp_count; i++) {
		int idx = max_idx + i;

		ret = gpex_clock_patch_opp_locked(idx, volts[i]);
		if (ret)
			break;
		if ((int)clk_info.table[idx].clock == cur_rate)
			cur_modified = true;
	}

	if (!ret && cur_modified)
		gpex_clock_refresh_voltage_locked(cur_rate);

out_unlock:
	mutex_unlock(&clk_info.clock_lock);
	return ret;
}

int gpex_clock_get_voltage(int clk)
{
	int idx = gpex_clock_get_table_idx(clk);

	if (idx >= 0 && idx < clk_info.table_size)
		return READ_ONCE(clk_info.table[idx].voltage);
	else {
		/* TODO: print error msg */
		return -EINVAL;
	}
}
