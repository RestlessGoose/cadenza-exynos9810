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
#include <linux/slab.h>

#include <gpex_dvfs.h>
#include <gpex_utils.h>
#include <gpex_clock.h>
#include <gpex_pm.h>
#include <gpex_qos.h>

#include <gpexbe_pm.h>
#include <gpexbe_devicetree.h>
#include <gpexbe_utilization.h>

#include "gpu_dvfs_governor.h"
#include "gpex_dvfs_internal.h"

static struct dvfs_info dvfs;

static int gpu_dvfs_handler_init(void);
static int gpu_dvfs_handler_deinit(void);

static int gpex_dvfs_context_init(struct device **dev)
{
	int i;
	const char *of_string;
	gpu_dt *dt = gpexbe_devicetree_get_gpu_dt();
	dvfs.kbdev = container_of(dev, struct kbase_device, dev);
	dvfs.table_size = dt->gpu_dvfs_table_size.row;
	dvfs.table = kcalloc(dvfs.table_size, sizeof(*dvfs.table), GFP_KERNEL);
	if (!dvfs.table)
		return -ENOMEM;

	for (i = 0; i < dvfs.table_size; i++) {
		dvfs.table[i].clock = dt->gpu_dvfs_table[i].clock;
		dvfs.table[i].voltage = 0; // get it from gpex_clock
		dvfs.table[i].min_threshold = dt->gpu_dvfs_table[i].min_threshold;
		dvfs.table[i].max_threshold = dt->gpu_dvfs_table[i].max_threshold;
		dvfs.table[i].down_staycount = dt->gpu_dvfs_table[i].down_staycount;
	}

	of_string = gpexbe_devicetree_get_str(governor);

	if (!of_string) {
		dvfs.governor_type = G3D_DVFS_GOVERNOR_DEFAULT;
	} else if (!strncmp("interactive", of_string, strlen("interactive"))) {
		dvfs.governor_type = G3D_DVFS_GOVERNOR_INTERACTIVE;
		dvfs.interactive.highspeed_clock =
			gpexbe_devicetree_get_int(interactive_info.highspeed_clock);
		dvfs.interactive.highspeed_load =
			gpexbe_devicetree_get_int(interactive_info.highspeed_load);
		dvfs.interactive.highspeed_delay =
			gpexbe_devicetree_get_int(interactive_info.highspeed_delay);
	} else if (!strncmp("joint", of_string, strlen("joint"))) {
		dvfs.governor_type = G3D_DVFS_GOVERNOR_JOINT;
	} else if (!strncmp("static", of_string, strlen("static"))) {
		dvfs.governor_type = G3D_DVFS_GOVERNOR_STATIC;
	} else if (!strncmp("booster", of_string, strlen("booster"))) {
		dvfs.governor_type = G3D_DVFS_GOVERNOR_BOOSTER;
	} else if (!strncmp("dynamic", of_string, strlen("dynamic"))) {
		dvfs.governor_type = G3D_DVFS_GOVERNOR_DYNAMIC;
	} else {
		dvfs.governor_type = G3D_DVFS_GOVERNOR_DEFAULT;
	}

	for (i = 0; i < G3D_MAX_GOVERNOR_NUM; i++) {
		gpu_dvfs_update_start_clk(i, gpex_clock_get_boot_clock());
	}

	dvfs.gpu_dvfs_config_clock = gpexbe_devicetree_get_int(gpu_dvfs_bl_config_clock);
	dvfs.polling_speed = gpexbe_devicetree_get_int(gpu_dvfs_polling_time);
	return 0;
}

static int kbase_platform_dvfs_event(u32 utilisation)
{
	/* TODO: find out why this is needed and add back if necessary */
#if 0
	char *env[2] = {"FEATURE=GPUI", NULL};
	if(platform->fault_count >= 5 && platform->bigdata_uevent_is_sent == false)
	{
		platform->bigdata_uevent_is_sent = true;
		kobject_uevent_env(&kbdev->dev->kobj, KOBJ_CHANGE, env);
	}
#endif

	mutex_lock(&dvfs.handler_lock);
	if (gpex_pm_get_status(true)) {
		int util = gpexbe_utilization_calc_utilization();

		/* Empty intervals are not idle votes. Keep the last valid report. */
		if (util >= 0 && util <= 100) {
			int requested;

			gpexbe_utilization_calculate_compute_ratio();
			WRITE_ONCE(dvfs.env_data.utilization, util);
			requested = gpu_dvfs_decide_next_freq(util);
			if (util > 0 && unlikely(gpex_qos_is_mif_relaxed()))
				gpex_qos_restore_active_mif();
			trace_gpex_sample(util, requested);
			gpex_clock_set(requested);
			gpex_qos_note_dvfs_sample(util, requested);
		}
	}
	mutex_unlock(&dvfs.handler_lock);

	GPU_LOG(MALI_EXYNOS_DEBUG, "dvfs hanlder is called\n");

	return 0;
}

static void dvfs_callback(struct work_struct *data)
{
	unsigned long flags;

	//KBASE_DEBUG_ASSERT(data != NULL);

	kbase_platform_dvfs_event(0);

	spin_lock_irqsave(&dvfs.spinlock, flags);

	if (dvfs.timer_active)
		queue_delayed_work_on(0, dvfs.dvfs_wq, &dvfs.dvfs_work,
				      msecs_to_jiffies(gpex_dvfs_get_polling_speed()));

	spin_unlock_irqrestore(&dvfs.spinlock, flags);
}

static void gpu_dvfs_timer_control(bool timer_state)
{
	unsigned long flags;

	lockdep_assert_held(&dvfs.timer_lock);
	if (dvfs.timer_active == timer_state)
		return;

	if (timer_state) {
		if (!gpex_pm_get_power_status())
			return;
		gpexbe_utilization_rebase();
		WRITE_ONCE(dvfs.env_data.utilization, 0);
	}

	spin_lock_irqsave(&dvfs.spinlock, flags);
	dvfs.timer_active = timer_state;
	if (timer_state) {
		dvfs.down_requirement = dvfs.table[dvfs.step].down_staycount;
		dvfs.interactive.delay_count = 0;
		queue_delayed_work_on(0, dvfs.dvfs_wq, &dvfs.dvfs_work,
				      msecs_to_jiffies(gpex_dvfs_get_polling_speed()));
	}
	spin_unlock_irqrestore(&dvfs.spinlock, flags);

	/* The callback can no longer rearm the timer. */
	if (!timer_state) {
		cancel_delayed_work_sync(&dvfs.dvfs_work);
		/* Do not carry a compute-only vote into wake-time QoS. */
		gpexbe_utilization_invalidate();
		WRITE_ONCE(dvfs.env_data.utilization, 0);
	}
}

void gpex_dvfs_start(void)
{
	mutex_lock(&dvfs.timer_lock);
	if (dvfs.status)
		gpu_dvfs_timer_control(true);
	mutex_unlock(&dvfs.timer_lock);
}

void gpex_dvfs_stop(void)
{
	mutex_lock(&dvfs.timer_lock);
	gpu_dvfs_timer_control(false);
	mutex_unlock(&dvfs.timer_lock);
}
/* TODO */
/* MIN_POLLING_SPEED is dependant to Operating System(kernel timer, HZ) */
/* it is rarely changed from 4 to other values, but it would be better to make it follow kernel env */
int gpex_dvfs_set_polling_speed(int polling_speed)
{
	if ((polling_speed < GPEX_DVFS_MIN_POLLING_SPEED) ||
	    (polling_speed > GPEX_DVFS_MAX_POLLING_SPEED)) {
		GPU_LOG(MALI_EXYNOS_WARNING, "%s: out of range [4~1000] (%d)\n", __func__,
			polling_speed);
		return -ENOENT;
	}

	/* The pending sample keeps its deadline. Apply on the next queue. */
	WRITE_ONCE(dvfs.polling_speed, polling_speed);

	return 0;
}

static int gpu_dvfs_on_off(bool enable, int manual_clock)
{
	int ret = 0;

	mutex_lock(&dvfs.timer_lock);
	if (enable && !dvfs.status) {
		mutex_lock(&dvfs.handler_lock);
		gpu_dvfs_handler_init();
		mutex_unlock(&dvfs.handler_lock);

		gpu_dvfs_timer_control(true);
	} else if (!enable && (dvfs.status || manual_clock)) {
		gpu_dvfs_timer_control(false);

		mutex_lock(&dvfs.handler_lock);
		gpu_dvfs_handler_deinit();
		ret = gpex_clock_set(manual_clock ?: dvfs.gpu_dvfs_config_clock);
		mutex_unlock(&dvfs.handler_lock);
	}
	mutex_unlock(&dvfs.timer_lock);

	return ret;
}

int gpex_dvfs_set_manual_clock(int clk)
{
	return gpu_dvfs_on_off(false, clk);
}

int gpex_dvfs_enable(void)
{
	return gpu_dvfs_on_off(true, 0);
}

int gpex_dvfs_disable(void)
{
	return gpu_dvfs_on_off(false, 0);
}

static int gpu_dvfs_handler_init(void)
{
	if (!dvfs.status)
		dvfs.status = true;

	gpex_clock_set(dvfs.table[dvfs.step].clock);

	GPU_LOG(MALI_EXYNOS_INFO, "dvfs handler initialized\n");
	return 0;
}

static int gpu_dvfs_handler_deinit(void)
{
	if (dvfs.status)
		dvfs.status = false;

	GPU_LOG(MALI_EXYNOS_INFO, "dvfs handler de-initialized\n");
	return 0;
}

static int gpu_pm_metrics_init(void)
{
	INIT_DELAYED_WORK(&dvfs.dvfs_work, dvfs_callback);
	dvfs.dvfs_wq = create_workqueue("g3d_dvfs");
	return dvfs.dvfs_wq ? 0 : -ENOMEM;
}

static void gpu_pm_metrics_term(void)
{
	gpex_dvfs_stop();
	destroy_workqueue(dvfs.dvfs_wq);
	dvfs.dvfs_wq = NULL;
}

int gpex_dvfs_init(struct device **dev)
{
	int ret;

	spin_lock_init(&dvfs.spinlock);
	mutex_init(&dvfs.handler_lock);
	mutex_init(&dvfs.timer_lock);

	ret = gpex_dvfs_context_init(dev);
	if (ret)
		return ret;

	ret = gpu_pm_metrics_init();
	if (ret) {
		kfree(dvfs.table);
		dvfs.table = NULL;
		return ret;
	}

	gpu_dvfs_governor_init(&dvfs);
	gpu_dvfs_handler_init();

	gpex_dvfs_sysfs_init(&dvfs);

	gpex_dvfs_external_init(&dvfs);

	gpex_utils_get_exynos_context()->dvfs = &dvfs;

	return 0;
}

void gpex_dvfs_term(void)
{
	/* DVFS stuff */
	gpu_pm_metrics_term();
	gpu_dvfs_handler_deinit();
	kfree(dvfs.table);
	dvfs.table = NULL;
	dvfs.kbdev = NULL;
}

int gpex_dvfs_get_status(void)
{
	return dvfs.status;
}

int gpex_dvfs_get_governor_type(void)
{
	return dvfs.governor_type;
}

int gpex_dvfs_get_utilization(void)
{
	return READ_ONCE(dvfs.env_data.utilization);
}

int gpex_dvfs_get_polling_speed(void)
{
	return READ_ONCE(dvfs.polling_speed);
}

void gpex_dvfs_spin_lock(unsigned long *flags)
{
	spin_lock_irqsave(&dvfs.spinlock, *flags);
}

void gpex_dvfs_spin_unlock(unsigned long *flags)
{
	spin_unlock_irqrestore(&dvfs.spinlock, *flags);
}
