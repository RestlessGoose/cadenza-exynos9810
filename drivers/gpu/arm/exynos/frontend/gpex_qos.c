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
#include <linux/version.h>
#include <linux/device.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/slab.h>

#include <gpexbe_devicetree.h>
#include <gpex_utils.h>
#include <gpex_debug.h>
#include <gpex_qos.h>
#include <gpex_clock.h>
#include <gpex_pm.h>
#include <gpex_tsg.h>
#include <gpexbe_qos.h>
#include <gpexbe_bts.h>
#include <gpex_clboost.h>
#include <gpex_gts.h>
#include <gpexbe_llc_coherency.h>

#include <gpexwa_peak_notify.h>

#define HCM_MODE_A (1 << 0)
#define HCM_MODE_B (1 << 1)
#define HCM_MODE_C (1 << 2)
#define GPEX_QOS_IDLE_RELAX_POLLS 3

struct _qos_info {
	bool is_pm_qos_init;
	int mo_min_clock;
	unsigned int is_set_bts; // Check the pair of bts scenario.
	bool gpu_bts_support;
	spinlock_t bts_spinlock;
	struct mutex qos_lock;
	bool mif_min_valid;
	int mif_min_val;
	bool little_min_valid;
	int little_min_val;
	atomic_t mif_relaxed;
	bool idle_mif_relax_enable;
	u32 idle_zero_polls;
	int saved_mif_min_val;
	u64 idle_mif_relax_count;
	struct dentry *debugfs_dir;

	int cpu_cluster_count; // is this worth keeping after init?

	int qos_table_size;
	int clqos_table_size;

	/* HCM Stuff */
	int gpu_heavy_compute_cpu0_min_clock;
	int gpu_heavy_compute_vk_cpu0_min_clock;
};

struct _qos_table {
	int gpu_clock;
	int mem_freq;
	int cpu_little_min_freq;
	int cpu_middle_min_freq;
	int cpu_big_max_freq;
	int llc_ways;
};

struct _clqos_table {
	int gpu_clock;
	int mif_min;
	int little_min;
	int middle_min;
	int big_max;
};

static struct _qos_info qos_info;
static struct _qos_table *qos_table;
static struct _clqos_table *clqos_table;

static int gpex_qos_get_table_idx(int clock)
{
	int idx;

	for (idx = 0; idx < qos_info.qos_table_size; idx++) {
		if (qos_table[idx].gpu_clock == clock)
			return idx;
	}

	return -EINVAL;
}

int gpex_qos_set(gpex_qos_flag flags, int val)
{
	mutex_lock(&qos_info.qos_lock);
	if (!qos_info.is_pm_qos_init) {
		mutex_unlock(&qos_info.qos_lock);
		GPU_LOG(MALI_EXYNOS_ERROR, "%s: PM QOS ERROR : pm_qos not initialized\n", __func__);
		return -ENOENT;
	}

	if (flags == (QOS_MIF | QOS_MIN) &&
	    qos_info.mif_min_valid && qos_info.mif_min_val == val) {
		mutex_unlock(&qos_info.qos_lock);
		return 0;
	}

	if (flags == (QOS_LITTLE | QOS_MIN) &&
	    qos_info.little_min_valid && qos_info.little_min_val == val) {
		mutex_unlock(&qos_info.qos_lock);
		return 0;
	}

	trace_gpex_qos(flags, val, 0);
	gpexbe_qos_request_update((mali_pmqos_flags)flags, val);

	if ((flags & (QOS_MIF | QOS_MIN)) == (QOS_MIF | QOS_MIN)) {
		qos_info.mif_min_val = val;
		qos_info.mif_min_valid = true;
		if (val > 0) {
			atomic_set(&qos_info.mif_relaxed, 0);
			qos_info.idle_zero_polls = 0;
		}
	}
	if ((flags & (QOS_LITTLE | QOS_MIN)) == (QOS_LITTLE | QOS_MIN)) {
		qos_info.little_min_val = val;
		qos_info.little_min_valid = true;
	}

	mutex_unlock(&qos_info.qos_lock);

	/* TODO: record PMQOS state somewhere */

	return 0;
}

int gpex_qos_unset(gpex_qos_flag flags)
{
	gpex_qos_flag pass = flags;

	mutex_lock(&qos_info.qos_lock);
	if (!qos_info.is_pm_qos_init) {
		mutex_unlock(&qos_info.qos_lock);
		GPU_LOG(MALI_EXYNOS_ERROR, "%s: PM QOS ERROR : pm_qos not initialized\n", __func__);
		return -ENOENT;
	}

	if ((flags & (QOS_MIF | QOS_MIN)) == (QOS_MIF | QOS_MIN)) {
		atomic_set(&qos_info.mif_relaxed, 0);
		qos_info.idle_zero_polls = 0;
		qos_info.saved_mif_min_val = 0;
		if (qos_info.mif_min_valid && qos_info.mif_min_val == 0)
			pass &= ~QOS_MIF;
	}

	if ((flags & (QOS_LITTLE | QOS_MIN)) == (QOS_LITTLE | QOS_MIN) &&
	    qos_info.little_min_valid && qos_info.little_min_val == 0)
		pass &= ~QOS_LITTLE;

	if (pass & (QOS_MIF | QOS_LITTLE | QOS_MIDDLE | QOS_BIG)) {
		trace_gpex_qos(pass, 0, 1);
		gpexbe_qos_request_unset((mali_pmqos_flags)pass);

		if ((pass & (QOS_MIF | QOS_MIN)) == (QOS_MIF | QOS_MIN)) {
			qos_info.mif_min_val = 0;
			qos_info.mif_min_valid = true;
		}
		if ((pass & (QOS_LITTLE | QOS_MIN)) == (QOS_LITTLE | QOS_MIN)) {
			qos_info.little_min_val = 0;
			qos_info.little_min_valid = true;
		}
	}

	mutex_unlock(&qos_info.qos_lock);

	/* TODO: record PMQOS state somewhere */

	return 0;
}

static int idle_mif_relax_get(void *unused, u64 *value)
{
	mutex_lock(&qos_info.qos_lock);
	*value = qos_info.idle_mif_relax_enable ? 1 : 0;
	mutex_unlock(&qos_info.qos_lock);
	return 0;
}

static int idle_mif_relax_set(void *unused, u64 value)
{
	if (value > 1)
		return -EINVAL;

	mutex_lock(&qos_info.qos_lock);
	qos_info.idle_mif_relax_enable = !!value;
	if (!value)
		qos_info.idle_zero_polls = 0;
	mutex_unlock(&qos_info.qos_lock);

	if (!value)
		gpex_qos_restore_active_mif();

	return 0;
}

DEFINE_SIMPLE_ATTRIBUTE(idle_mif_relax_fops, idle_mif_relax_get,
			idle_mif_relax_set, "%llu\n");

static int idle_mif_relax_count_get(void *unused, u64 *value)
{
	mutex_lock(&qos_info.qos_lock);
	*value = qos_info.idle_mif_relax_count;
	mutex_unlock(&qos_info.qos_lock);
	return 0;
}

DEFINE_SIMPLE_ATTRIBUTE(idle_mif_relax_count_fops, idle_mif_relax_count_get,
			NULL, "%llu\n");

bool gpex_qos_is_mif_relaxed(void)
{
	return atomic_read(&qos_info.mif_relaxed) != 0;
}

void gpex_qos_restore_active_mif(void)
{
	int restore_mif;

	mutex_lock(&qos_info.qos_lock);
	if (!qos_info.is_pm_qos_init || !atomic_read(&qos_info.mif_relaxed)) {
		mutex_unlock(&qos_info.qos_lock);
		return;
	}

	qos_info.idle_zero_polls = 0;
	atomic_set(&qos_info.mif_relaxed, 0);

	if (!gpex_pm_get_power_status()) {
		qos_info.saved_mif_min_val = 0;
		mutex_unlock(&qos_info.qos_lock);
		return;
	}

	restore_mif = qos_info.saved_mif_min_val;
	if (restore_mif <= 0) {
		int idx = gpex_qos_get_table_idx(gpex_clock_get_cur_clock());

		if (idx >= 0)
			restore_mif = qos_table[idx].mem_freq;
	}

	if (restore_mif > 0 &&
	    (!qos_info.mif_min_valid || qos_info.mif_min_val != restore_mif)) {
		trace_gpex_qos(QOS_MIF | QOS_MIN, restore_mif, 0);
		gpexbe_qos_request_update(PMQOS_MIF | PMQOS_MIN, restore_mif);
		qos_info.mif_min_val = restore_mif;
		qos_info.mif_min_valid = true;
	}
	mutex_unlock(&qos_info.qos_lock);
}

void gpex_qos_note_dvfs_sample(int util, int clock)
{
	if (!READ_ONCE(qos_info.idle_mif_relax_enable)) {
		if (unlikely(atomic_read(&qos_info.mif_relaxed)))
			gpex_qos_restore_active_mif();
		return;
	}

	if (util > 0 || clock != gpex_clock_get_min_clock()) {
		if (unlikely(atomic_read(&qos_info.mif_relaxed))) {
			gpex_qos_restore_active_mif();
		} else if (READ_ONCE(qos_info.idle_zero_polls)) {
			mutex_lock(&qos_info.qos_lock);
			qos_info.idle_zero_polls = 0;
			mutex_unlock(&qos_info.qos_lock);
		}
		return;
	}

	mutex_lock(&qos_info.qos_lock);
	if (!qos_info.is_pm_qos_init || !qos_info.idle_mif_relax_enable ||
	    !gpex_pm_get_power_status() || gpex_clboost_check_activation_condition() ||
	    gpex_tsg_get_pmqos()) {
		qos_info.idle_zero_polls = 0;
		mutex_unlock(&qos_info.qos_lock);
		return;
	}

	if (atomic_read(&qos_info.mif_relaxed)) {
		qos_info.idle_mif_relax_count++;
		mutex_unlock(&qos_info.qos_lock);
		return;
	}

	if (++qos_info.idle_zero_polls < GPEX_QOS_IDLE_RELAX_POLLS) {
		mutex_unlock(&qos_info.qos_lock);
		return;
	}

	if (qos_info.mif_min_valid && qos_info.mif_min_val > 0) {
		qos_info.saved_mif_min_val = qos_info.mif_min_val;
		trace_gpex_qos(QOS_MIF | QOS_MIN, 0, 0);
		gpexbe_qos_request_update(PMQOS_MIF | PMQOS_MIN, 0);
		qos_info.mif_min_val = 0;
		qos_info.mif_min_valid = true;
		qos_info.idle_mif_relax_count++;
		atomic_set(&qos_info.mif_relaxed, 1);
	}
	mutex_unlock(&qos_info.qos_lock);
}

int gpex_qos_init(void)
{
	int i = 0;
	gpu_dt *dt = gpexbe_devicetree_get_gpu_dt();

	/* TODO: check dependent backends are initializaed */

	spin_lock_init(&qos_info.bts_spinlock);
	mutex_init(&qos_info.qos_lock);
	qos_info.mif_min_valid = false;
	qos_info.little_min_valid = false;
	atomic_set(&qos_info.mif_relaxed, 0);
	qos_info.idle_mif_relax_enable = false;
	qos_info.idle_zero_polls = 0;
	qos_info.saved_mif_min_val = 0;
	qos_info.idle_mif_relax_count = 0;

	qos_info.gpu_bts_support = (bool)gpexbe_devicetree_get_int(gpu_bts_support);
	qos_info.mo_min_clock = gpexbe_devicetree_get_int(gpu_mo_min_clock);

	qos_info.qos_table_size = dt->gpu_dvfs_table_size.row;
	qos_table = kcalloc(qos_info.qos_table_size, sizeof(*qos_table), GFP_KERNEL);
	if (!qos_table)
		return -ENOMEM;

	for (i = 0; i < qos_info.qos_table_size; i++) {
		qos_table[i].gpu_clock = dt->gpu_dvfs_table[i].clock;
		qos_table[i].mem_freq = dt->gpu_dvfs_table[i].mem_freq;
		qos_table[i].cpu_little_min_freq = dt->gpu_dvfs_table[i].cpu_little_min_freq;
		qos_table[i].cpu_middle_min_freq = dt->gpu_dvfs_table[i].cpu_middle_min_freq;
		qos_table[i].cpu_big_max_freq = dt->gpu_dvfs_table[i].cpu_big_max_freq;
		qos_table[i].llc_ways = dt->gpu_dvfs_table[i].llc_ways;
	}

#if 0
	if (gpex_qos_get_table_idx(qos_info.mo_min_clock) < 0) {
		/* TODO: print error msg */
		BUG();
		return -1;
	}
#endif

	qos_info.clqos_table_size = dt->gpu_cl_pmqos_table_size.row;
	clqos_table = kcalloc(qos_info.clqos_table_size, sizeof(*clqos_table), GFP_KERNEL);
	if (!clqos_table) {
		kfree(qos_table);
		qos_table = NULL;
		return -ENOMEM;
	}

	for (i = 0; i < qos_info.clqos_table_size; i++) {
		clqos_table[i].gpu_clock = dt->gpu_cl_pmqos_table[i].clock;
		clqos_table[i].mif_min = dt->gpu_cl_pmqos_table[i].mif_min;
		clqos_table[i].little_min = dt->gpu_cl_pmqos_table[i].little_min;
		clqos_table[i].middle_min = dt->gpu_cl_pmqos_table[i].middle_min;
		clqos_table[i].big_max = dt->gpu_cl_pmqos_table[i].big_max;
	}

	qos_info.gpu_heavy_compute_cpu0_min_clock =
		gpexbe_devicetree_get_int(gpu_heavy_compute_cpu0_min_clock);
	qos_info.gpu_heavy_compute_vk_cpu0_min_clock =
		gpexbe_devicetree_get_int(gpu_heavy_compute_vk_cpu0_min_clock);

	/* Request to set QOS of other IPs */
	gpexbe_qos_request_add(PMQOS_MIF | PMQOS_LITTLE | PMQOS_MIDDLE | PMQOS_BIG | PMQOS_MIN |
			       PMQOS_MAX);

	qos_info.is_pm_qos_init = true;

	qos_info.debugfs_dir = debugfs_create_dir("gpex_qos", NULL);
	if (!IS_ERR_OR_NULL(qos_info.debugfs_dir)) {
		debugfs_create_file("idle_mif_relax", 0644,
				    qos_info.debugfs_dir, NULL,
				    &idle_mif_relax_fops);
		debugfs_create_file("idle_mif_relax_count", 0444,
				    qos_info.debugfs_dir, NULL,
				    &idle_mif_relax_count_fops);
	} else {
		qos_info.debugfs_dir = NULL;
	}

	gpex_utils_get_exynos_context()->qos_info = &qos_info;
	gpex_utils_get_exynos_context()->qos_table = qos_table;
	gpex_utils_get_exynos_context()->clqos_table = clqos_table;

	return 0;
}

void gpex_qos_term(void)
{
	struct dentry *dir;

	mutex_lock(&qos_info.qos_lock);
	dir = qos_info.debugfs_dir;
	qos_info.debugfs_dir = NULL;
	qos_info.is_pm_qos_init = false;
	qos_info.mif_min_valid = false;
	qos_info.little_min_valid = false;
	atomic_set(&qos_info.mif_relaxed, 0);
	qos_info.idle_mif_relax_enable = false;
	qos_info.idle_zero_polls = 0;
	qos_info.saved_mif_min_val = 0;
	gpexbe_qos_request_remove(PMQOS_MIF | PMQOS_LITTLE | PMQOS_MIDDLE | PMQOS_BIG | PMQOS_MIN |
				  PMQOS_MAX);
	kfree(qos_table);
	kfree(clqos_table);
	qos_table = NULL;
	clqos_table = NULL;
	mutex_unlock(&qos_info.qos_lock);

	debugfs_remove_recursive(dir);
}

int gpex_qos_set_bts_mo(int clock)
{
	int ret = 0;
	unsigned long flags;

	if (!qos_info.gpu_bts_support) {
		if (qos_info.is_set_bts) {
			/* TODO: print error */
			return -1;
		}
		return 0;
	}

	spin_lock_irqsave(&qos_info.bts_spinlock, flags);

	if (clock >= qos_info.mo_min_clock && !qos_info.is_set_bts) {
		gpex_debug_new_record(HIST_BTS);

		ret = gpexbe_bts_set_bts_mo(1);
		gpex_debug_record(HIST_BTS, qos_info.is_set_bts, 1, ret);

		if (ret) {
			GPU_LOG(MALI_EXYNOS_WARNING, "BTS MO could not be set to gpu performance");
			gpex_debug_incr_error_cnt(HIST_BTS);
		} else
			qos_info.is_set_bts = 1;

	} else if ((clock == 0 || clock < qos_info.mo_min_clock) && qos_info.is_set_bts) {
		gpex_debug_new_record(HIST_BTS);

		ret = gpexbe_bts_set_bts_mo(0);
		gpex_debug_record(HIST_BTS, qos_info.is_set_bts, 0, ret);

		if (ret) {
			GPU_LOG(MALI_EXYNOS_WARNING, "BTS MO could not be unset from gpu performance");
			gpex_debug_incr_error_cnt(HIST_BTS);
		} else
			qos_info.is_set_bts = 0;
	}

	spin_unlock_irqrestore(&qos_info.bts_spinlock, flags);

	return ret;
}

int gpex_qos_set_from_clock(int gpu_clock)
{
	int idx = 0;

	if (gpu_clock == 0) {
		gpex_qos_unset(QOS_MIF | QOS_LITTLE | QOS_MIDDLE | QOS_MIN);
		gpex_qos_set_bts_mo(gpu_clock);
		gpexbe_llc_coherency_set_ways(0);

		return 0;
	}

	idx = gpex_qos_get_table_idx(gpu_clock);

	if (idx < 0) {
		/* TODO: print error msg */
		return -EINVAL;
	}

	if (gpex_clboost_check_activation_condition()) {
		gpex_qos_set(QOS_MIF | QOS_MIN, clqos_table[idx].mif_min);
		gpex_qos_set(QOS_LITTLE | QOS_MIN, clqos_table[idx].little_min);
		gpex_qos_set(QOS_MIDDLE | QOS_MIN, clqos_table[idx].middle_min);
		gpex_qos_set(QOS_BIG | QOS_MAX, INT_MAX);
		/* TODO: revamp the qos interface so default max min can be set without knowing the clock */
		//gpex_qos_set(QOS_BIG | QOS_MAX, BIG_MAX);
	} else {
		if (gpex_tsg_get_pmqos() == true) {
			gpex_qos_set(QOS_MIF | QOS_MIN, 0);
			gpex_qos_set(QOS_LITTLE | QOS_MIN, 0);
			gpex_qos_set(QOS_MIDDLE | QOS_MIN, 0);
			gpex_qos_set(QOS_BIG | QOS_MAX, INT_MAX);
		} else {
			if (atomic_read(&qos_info.mif_relaxed) &&
			    gpu_clock == gpex_clock_get_min_clock()) {
				/* Stay relaxed across repeated idle min-OPP polls. */
				gpex_qos_set(QOS_MIF | QOS_MIN, 0);
			} else {
				gpex_qos_set(QOS_MIF | QOS_MIN, qos_table[idx].mem_freq);
			}

			if (!(gpex_gts_get_hcm_mode() & (HCM_MODE_A | HCM_MODE_C))) {
				gpex_qos_set(QOS_LITTLE | QOS_MIN,
					     qos_table[idx].cpu_little_min_freq);
			} else if (gpex_gts_get_hcm_mode() & HCM_MODE_A) {
				gpex_qos_set(QOS_LITTLE | QOS_MIN,
					     qos_info.gpu_heavy_compute_cpu0_min_clock);
				//pr_info("HCM: mode A QOS");
			} else if (gpex_gts_get_hcm_mode() & HCM_MODE_C) {
				gpex_qos_set(QOS_LITTLE | QOS_MIN,
					     qos_info.gpu_heavy_compute_vk_cpu0_min_clock);
				//pr_info("HCM: mode B QOS");
			}

			gpex_qos_set(QOS_MIDDLE | QOS_MIN, qos_table[idx].cpu_middle_min_freq);
			gpex_qos_set(QOS_BIG | QOS_MAX, qos_table[idx].cpu_big_max_freq);
		}

		gpexwa_peak_notify_update();
	}

	gpex_qos_set_bts_mo(gpu_clock);
	gpexbe_llc_coherency_set_ways(qos_table[idx].llc_ways);

	return 0;
}
