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

#include <linux/math64.h>
#include <mali_kbase.h>
#include <backend/gpu/mali_kbase_pm_internal.h>
#include <gpexbe_utilization.h>
#include <gpex_gts.h>

/* Mali pm metrics uses 256ns as a unit */
#define KBASE_PM_TIME_SHIFT 8

struct _util_info {
	struct kbase_device *kbdev;
	struct kbasep_pm_metrics last_metrics;
	int pure_compute_time_rate;
	atomic_t time_compute_jobs;
	atomic_t time_vertex_jobs;
	atomic_t time_fragment_jobs;
	atomic_t cnt_compute_jobs;
	atomic_t cnt_fragment_jobs;
	atomic_t cnt_vertex_jobs;
	int cur_utilization;
};

static struct _util_info util_info;

static inline void atomic_add_shifted(u64 val, atomic_t *res)
{
	atomic_add(val >> KBASE_PM_TIME_SHIFT, res);
}

static inline void update_compute_job_load(u64 ns_elapsed)
{
	atomic_add_shifted(ns_elapsed, &util_info.time_compute_jobs);
}

static inline void update_fragment_job_load(u64 ns_elapsed)
{
	atomic_add_shifted(ns_elapsed, &util_info.time_fragment_jobs);
}

static inline void update_vertex_job_load(u64 ns_elapsed)
{
	atomic_add_shifted(ns_elapsed, &util_info.time_vertex_jobs);
}

static inline void increment_compute_job_cnt(void)
{
	atomic_inc(&util_info.cnt_compute_jobs);
}

static inline void increment_fragment_job_cnt(void)
{
	atomic_inc(&util_info.cnt_fragment_jobs);
}

static inline void increment_vertex_job_cnt(void)
{
	atomic_inc(&util_info.cnt_vertex_jobs);
}

static inline bool is_pure_compute_job(struct kbase_jd_atom *katom)
{
	return katom->core_req & BASE_JD_REQ_ONLY_COMPUTE;
}

static inline bool is_fragment_job(struct kbase_jd_atom *katom)
{
	return katom->core_req & BASE_JD_REQ_FS;
}

static inline bool is_compute_job(struct kbase_jd_atom *katom)
{
	/* Includes vertex shader, geometry shader and actual compute shader job */
	return katom->core_req & BASE_JD_REQ_CS;
}

/* Precondition: katom and end_timestamp are not NULL */
void gpexbe_utilization_update_job_load(struct kbase_jd_atom *katom, ktime_t *end_timestamp)
{
	s64 ns_spent = ktime_to_ns(ktime_sub(*end_timestamp,
					     katom->start_timestamp));

	if (ns_spent < 0)
		return;

	if (is_pure_compute_job(katom)) {
		update_compute_job_load(ns_spent);
		increment_compute_job_cnt();
	} else if (is_fragment_job(katom)) {
		update_fragment_job_load(ns_spent);
		increment_fragment_job_cnt();
	} else if (is_compute_job(katom)) {
		update_vertex_job_load(ns_spent);
		increment_vertex_job_cnt();
	}
}

int gpexbe_utilization_get_compute_job_time(void)
{
	return atomic_read(&util_info.time_compute_jobs);
}

int gpexbe_utilization_get_vertex_job_time(void)
{
	return atomic_read(&util_info.time_vertex_jobs);
}

int gpexbe_utilization_get_fragment_job_time(void)
{
	return atomic_read(&util_info.time_fragment_jobs);
}

int gpexbe_utilization_get_compute_job_cnt(void)
{
	return atomic_xchg(&util_info.cnt_compute_jobs, 0);
}

int gpexbe_utilization_get_vertex_job_cnt(void)
{
	return atomic_xchg(&util_info.cnt_vertex_jobs, 0);
}

int gpexbe_utilization_get_fragment_job_cnt(void)
{
	return atomic_xchg(&util_info.cnt_fragment_jobs, 0);
}

int gpexbe_utilization_get_utilization(void)
{
	return READ_ONCE(util_info.cur_utilization);
}

int gpexbe_utilization_get_pure_compute_time_rate(void)
{
	return READ_ONCE(util_info.pure_compute_time_rate);
}

void gpexbe_utilization_calculate_compute_ratio(void)
{
	u64 compute = (u32)atomic_xchg(&util_info.time_compute_jobs, 0);
	u64 vertex = (u32)atomic_xchg(&util_info.time_vertex_jobs, 0);
	u64 fragment = (u32)atomic_xchg(&util_info.time_fragment_jobs, 0);
	u64 total = compute + vertex + fragment;

	WRITE_ONCE(util_info.pure_compute_time_rate,
		   total ? div64_u64(100 * compute, total) : 0);
}

/* Called with polling stopped. Preserve other consumers' cumulative data. */
void gpexbe_utilization_rebase(void)
{
#if defined(CONFIG_MALI_EXYNOS_DVFS) && !MALI_USE_CSF
	struct kbase_device *kbdev = util_info.kbdev;
	struct kbasep_pm_metrics unused;
	unsigned long flags;

	kbase_pm_get_dvfs_metrics(kbdev, &util_info.last_metrics, &unused);
	if (smp_load_acquire(&kbdev->pm.backend.metrics.exynos_ready)) {
		spin_lock_irqsave(&kbdev->pm.backend.metrics.lock, flags);
		gpex_gts_clear();
		spin_unlock_irqrestore(&kbdev->pm.backend.metrics.lock, flags);
	}
#endif
	atomic_xchg(&util_info.time_compute_jobs, 0);
	atomic_xchg(&util_info.time_vertex_jobs, 0);
	atomic_xchg(&util_info.time_fragment_jobs, 0);
	atomic_xchg(&util_info.cnt_compute_jobs, 0);
	atomic_xchg(&util_info.cnt_vertex_jobs, 0);
	atomic_xchg(&util_info.cnt_fragment_jobs, 0);
	gpexbe_utilization_invalidate();
}

void gpexbe_utilization_invalidate(void)
{
	WRITE_ONCE(util_info.pure_compute_time_rate, 0);
	WRITE_ONCE(util_info.cur_utilization, -1);
}

int gpexbe_utilization_calc_utilization(void)
{
	int utilization = -1;
#if defined(CONFIG_MALI_EXYNOS_DVFS) && !MALI_USE_CSF
	struct kbase_device *kbdev = util_info.kbdev;
	struct kbasep_pm_metrics diff;
	unsigned long flags;
	u64 total;
	int jobslot;

	/* handler_lock serializes this consumer. JM owns the RAW timestamp. */
	kbase_pm_get_dvfs_metrics(kbdev, &util_info.last_metrics, &diff);
	total = (u64)diff.time_busy + diff.time_idle;
	if (total) {
		utilization = div64_u64(100ULL * diff.time_busy, total);
		spin_lock_irqsave(&kbdev->pm.backend.metrics.lock, flags);
		jobslot = gpex_gts_consume_jobslot_util();
		spin_unlock_irqrestore(&kbdev->pm.backend.metrics.lock, flags);
		gpex_gts_update_gpu_data(jobslot);
	}
#endif
	WRITE_ONCE(util_info.cur_utilization, utilization);
	return utilization;
}

int gpexbe_utilization_init(struct device **dev)
{
	memset(&util_info.last_metrics, 0, sizeof(util_info.last_metrics));
	util_info.cur_utilization = -1;
	util_info.kbdev = container_of(dev, struct kbase_device, dev);

	atomic_set(&util_info.time_compute_jobs, 0);
	atomic_set(&util_info.time_vertex_jobs, 0);
	atomic_set(&util_info.time_fragment_jobs, 0);
	atomic_set(&util_info.cnt_compute_jobs, 0);
	atomic_set(&util_info.cnt_fragment_jobs, 0);
	atomic_set(&util_info.cnt_vertex_jobs, 0);

	util_info.pure_compute_time_rate = 0;

	return 0;
}

void gpexbe_utilization_term(void)
{
	util_info.kbdev = NULL;

	atomic_set(&util_info.time_compute_jobs, 0);
	atomic_set(&util_info.time_vertex_jobs, 0);
	atomic_set(&util_info.time_fragment_jobs, 0);
	atomic_set(&util_info.cnt_compute_jobs, 0);
	atomic_set(&util_info.cnt_fragment_jobs, 0);
	atomic_set(&util_info.cnt_vertex_jobs, 0);

	util_info.pure_compute_time_rate = 0;
}
