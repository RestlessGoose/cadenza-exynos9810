/* linux/drivers/devfreq/exynos/exynos9810_bus_mif.c
 *
 * Copyright (c) 2015 Samsung Electronics Co., Ltd.
 *		http://www.samsung.com
 *
 * Samsung EXYNOS9810 SoC MIF devfreq driver
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published
 * by the Free Software Foundation, either version 2 of the License,
 * or (at your option) any later version.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/list.h>
#include <linux/clk.h>
#include <linux/workqueue.h>

#include <soc/samsung/exynos-devfreq.h>
#include <soc/samsung/bts.h>
#include <linux/apm-exynos.h>
#include <soc/samsung/asv-exynos.h>
#include <linux/mcu_ipc.h>
#include <linux/mfd/samsung/core.h>
#include <soc/samsung/cal-if.h>
#include "../governor.h"

#include <soc/samsung/exynos-dm.h>
#include <soc/samsung/ect_parser.h>
#include "../../soc/samsung/acpm/acpm.h"
#include "../../soc/samsung/acpm/acpm_ipc.h"
#include "exynos_ppmu.h"

#define INT	0

static int exynos9810_mif_find_minlock(const struct ect_minlock_domain *domain,
				      u32 freq, u32 *constraint)
{
	int i;

	for (i = 0; i < domain->num_of_level; i++) {
		if (domain->level[i].main_frequencies == freq) {
			*constraint = domain->level[i].sub_frequencies;
			return 0;
		}
	}

	return -EINVAL;
}

static int exynos9810_mif_upload_table(struct exynos_devfreq_data *data,
				      const struct exynos_dm_freq *table,
				      unsigned int count, bool finalize)
{
	unsigned int i, channel, size;
	unsigned int cmd[4];
	struct ipc_config config = {
		.cmd = cmd,
		.response = true,
		.indirection = false,
	};
	int ret;

	ret = acpm_ipc_request_channel(data->dev->of_node, NULL, &channel, &size);
	if (ret) {
		dev_err(data->dev, "Failed to look up MIF ACPM channel: %d\n", ret);
		return ret;
	}
	if (size != sizeof(cmd)) {
		dev_err(data->dev, "Unexpected MIF ACPM command size: %u\n", size);
		return -EINVAL;
	}

	for (i = 0; i < count; i++) {
		cmd[0] = i;
		cmd[1] = table[i].master_freq;
		cmd[2] = DATA_INIT;
		cmd[3] = table[i].constraint_freq;
		ret = acpm_ipc_send_data(channel, &config);
		if (ret) {
			dev_err(data->dev, "MIF ACPM row %u (%u kHz) failed: %d\n",
				i, table[i].master_freq, ret);
			return ret;
		}
	}

	if (finalize) {
		cmd[0] = count;
		cmd[1] = data->devfreq_profile.initial_freq;
		cmd[2] = DATA_INIT;
		cmd[3] = SET_CONST;
		ret = acpm_ipc_send_data(channel, &config);
		if (ret)
			dev_err(data->dev, "Failed to finalize MIF ACPM table: %d\n", ret);
	}

	return ret;
}

static int exynos9810_mif_init_constraints(struct exynos_devfreq_data *data,
					   u32 cal_min, u32 cal_max)
{
	struct ect_minlock_domain *domain;
	struct exynos_dm_constraint *constraint = NULL;
	struct exynos_dm_freq *table;
	unsigned int fw_count = 0, ap_count = 0;
	int i, ret;

	domain = ect_minlock_get_domain(ect_get_block(BLOCK_MINLOCK), "dvfs_mif");
	if (!domain)
		dev_info(data->dev, "No MIF MINLOCK domain in ECT\n");

	if (IS_ENABLED(CONFIG_EXYNOS_DVFS_MANAGER) && domain) {
		constraint = devm_kzalloc(data->dev, sizeof(*constraint), GFP_KERNEL);
		if (!constraint)
			return -ENOMEM;

		constraint->freq_table = devm_kcalloc(data->dev, data->max_state,
						     sizeof(*table), GFP_KERNEL);
		if (!constraint->freq_table)
			return -ENOMEM;
	}

	table = kcalloc(data->max_state, sizeof(*table), GFP_KERNEL);
	if (!table)
		return -ENOMEM;

	/*
	 * FVP uses the full CAL range. DM uses only the subset admitted by
	 * the AP policy. Validate all firmware rows before writing any.
	 */
	for (i = 0; i < data->max_state; i++) {
		u32 freq = data->opp_list[i].freq;
		struct exynos_dm_freq *row;

		if (freq < cal_min || freq > cal_max)
			continue;

		row = &table[fw_count++];
		row->master_freq = freq;
		if (constraint) {
			ret = exynos9810_mif_find_minlock(domain, freq,
							  &row->constraint_freq);
			if (ret) {
				dev_err(data->dev, "No INT MINLOCK row for MIF %u kHz\n", freq);
				goto out;
			}
		}

		if (freq < data->min_freq || freq > data->max_freq)
			continue;

		if (constraint)
			constraint->freq_table[ap_count] = *row;
		ap_count++;
	}

	if (!ap_count) {
		dev_err(data->dev, "No MIF OPP in the CAL and AP ranges\n");
		ret = -EINVAL;
		goto out;
	}

	ret = exynos9810_mif_upload_table(data, table, fw_count, domain != NULL);
	if (ret)
		goto out;

#ifdef CONFIG_EXYNOS_DVFS_MANAGER
	if (constraint) {
		constraint->guidance = true;
		constraint->constraint_type = CONSTRAINT_MIN;
		constraint->constraint_dm_type = DM_INT;
		constraint->table_length = ap_count;
		data->constraint[INT] = constraint;
	}
#endif
out:
	kfree(table);
	return ret;
}

static int exynos9810_devfreq_mif_cmu_dump(struct exynos_devfreq_data *data)
{
	mutex_lock(&data->devfreq->lock);
	cal_vclk_dbg_info(data->dfs_id);
	mutex_unlock(&data->devfreq->lock);

	return 0;
}

static int exynos9810_devfreq_mif_resume(struct exynos_devfreq_data *data)
{
#ifndef CONFIG_EXYNOS_DVFS_MANAGER
	if (pm_qos_request_active(&data->default_pm_qos_max))
		pm_qos_update_request(&data->default_pm_qos_max, data->max_freq);
#endif

	return 0;
}

static int exynos9810_devfreq_mif_suspend(struct exynos_devfreq_data *data)
{
#ifndef CONFIG_EXYNOS_DVFS_MANAGER
	if (pm_qos_request_active(&data->default_pm_qos_max))
		pm_qos_update_request(&data->default_pm_qos_max,
				data->devfreq_profile.suspend_freq);
#endif

	return 0;
}

static int exynos9810_devfreq_mif_reboot(struct exynos_devfreq_data *data)
{
	if (pm_qos_request_active(&data->default_pm_qos_max))
		pm_qos_update_request(&data->default_pm_qos_max,
				data->reboot_freq);

	return 0;
}

static int exynos9810_devfreq_mif_get_freq(struct device *dev, u32 *cur_freq,
		struct clk *clk, struct exynos_devfreq_data *data)
{
	*cur_freq = (u32)cal_dfs_get_rate(data->dfs_id);
	if (*cur_freq == 0) {
		dev_err(dev, "failed get frequency from CAL\n");
		return -EINVAL;
	}

	return 0;
}

static int exynos9810_devfreq_mif_set_freq(struct device *dev, u32 new_freq,
		struct clk *clk, struct exynos_devfreq_data *data)
{
	if (cal_dfs_set_rate(data->dfs_id, (unsigned long)new_freq)) {
		dev_err(dev, "failed set frequency to CAL (%uKhz)\n",
				new_freq);
		return -EINVAL;
	}
	return 0;
}

static int exynos9810_devfreq_mif_init_freq_table(struct exynos_devfreq_data *data)
{
	u32 max_freq, min_freq, cur_freq;
	unsigned long tmp_max, tmp_min;
	struct dev_pm_opp *target_opp;
	u32 flags = 0;
	int i, ret;

	ret = cal_clk_enable(data->dfs_id);
	if (ret) {
		dev_err(data->dev, "failed to enable MIF\n");
		return -EINVAL;
	}

	max_freq = (u32)cal_dfs_get_max_freq(data->dfs_id);
	if (!max_freq) {
		dev_err(data->dev, "failed get max frequency\n");
		return -EINVAL;
	}

	dev_info(data->dev, "max_freq: %uKhz, get_max_freq: %uKhz\n",
			data->max_freq, max_freq);

	if (max_freq < data->max_freq) {
		rcu_read_lock();
		flags |= DEVFREQ_FLAG_LEAST_UPPER_BOUND;
		tmp_max = (unsigned long)max_freq;
		target_opp = devfreq_recommended_opp(data->dev, &tmp_max, flags);
		if (IS_ERR(target_opp)) {
			rcu_read_unlock();
			dev_err(data->dev, "not found valid OPP for max_freq\n");
			return PTR_ERR(target_opp);
		}

		data->max_freq = (u32)dev_pm_opp_get_freq(target_opp);
		rcu_read_unlock();
	}

	/* min ferquency must be equal or under max frequency */
	if (data->min_freq > data->max_freq)
		data->min_freq = data->max_freq;

	min_freq = (u32)cal_dfs_get_min_freq(data->dfs_id);
	if (!min_freq) {
		dev_err(data->dev, "failed get min frequency\n");
		return -EINVAL;
	}

	dev_info(data->dev, "min_freq: %uKhz, get_min_freq: %uKhz\n",
			data->min_freq, min_freq);

	if (min_freq > data->min_freq) {
		rcu_read_lock();
		flags &= ~DEVFREQ_FLAG_LEAST_UPPER_BOUND;
		tmp_min = (unsigned long)min_freq;
		target_opp = devfreq_recommended_opp(data->dev, &tmp_min, flags);
		if (IS_ERR(target_opp)) {
			rcu_read_unlock();
			dev_err(data->dev, "not found valid OPP for min_freq\n");
			return PTR_ERR(target_opp);
		}

		data->min_freq = (u32)dev_pm_opp_get_freq(target_opp);
		rcu_read_unlock();
	}

	dev_info(data->dev, "min_freq: %uKhz, max_freq: %uKhz\n",
			data->min_freq, data->max_freq);

	cur_freq = (u32)clk_get_rate(data->clk);
	dev_info(data->dev, "current frequency: %uKhz\n", cur_freq);

	for (i = 0; i < data->max_state; i++) {
		if (data->opp_list[i].freq > data->max_freq ||
		    data->opp_list[i].freq < data->min_freq) {
			ret = dev_pm_opp_disable(data->dev, data->opp_list[i].freq);
			if (ret)
				return ret;
		}
	}

	data->devfreq_profile.initial_freq = cal_dfs_get_boot_freq(data->dfs_id);
	data->devfreq_profile.suspend_freq = cal_dfs_get_resume_freq(data->dfs_id);

	return exynos9810_mif_init_constraints(data, min_freq, max_freq);
}

static int exynos9810_devfreq_mif_um_register(struct exynos_devfreq_data *data)
{
#ifdef CONFIG_EXYNOS_WD_DVFS
	int i;
	if (data->use_get_dev) {
		for (i = 0; i < data->um_data.um_count; i++)
			exynos_init_ppmu(data->um_data.va_base[i],
					 data->um_data.mask_v[i],
					 data->um_data.mask_a[i]);
		for (i = 0; i < data->um_data.um_count; i++)
			exynos_start_ppmu(data->um_data.va_base[i]);
	}
#endif
	return 0;
}

static int exynos9810_devfreq_mif_um_unregister(struct exynos_devfreq_data *data)
{
#ifdef CONFIG_EXYNOS_WD_DVFS
	int i;
	if (data->use_get_dev) {
		for (i = 0; i < data->um_data.um_count; i++)
			exynos_exit_ppmu(data->um_data.va_base[i]);
	}
#endif
	return 0;
}

static int exynos9810_devfreq_mif_get_status(struct exynos_devfreq_data *data)
{
#ifdef CONFIG_EXYNOS_WD_DVFS
	int i;
	struct ppmu_data ppmu = { 0, };
	u64 max = 0;

	for (i = 0; i < data->um_data.um_count; i++)
		exynos_reset_ppmu(data->um_data.va_base[i],
				  data->um_data.channel[i]);

	for (i = 0; i < data->um_data.um_count; i++) {
		exynos_read_ppmu(&ppmu, data->um_data.va_base[i],
				 data->um_data.channel[i]);
		if (!i)
			data->um_data.val_ccnt = ppmu.ccnt;
		if (max < ppmu.pmcnt0)
			max = ppmu.pmcnt0;
		if (max < ppmu.pmcnt1)
			max = ppmu.pmcnt1;
	}
	data->um_data.val_pmcnt = max;
#endif
	return 0;
}

static int exynos9810_devfreq_mif_set_freq_prepare(struct exynos_devfreq_data *data)
{
	if (data->new_freq < data->old_freq)
		bts_update_scen(BS_MIF_CHANGE, data->new_freq);
	return 0;
}

static int exynos9810_devfreq_mif_set_freq_post(struct exynos_devfreq_data *data)
{
	if (data->new_freq > data->old_freq)
		bts_update_scen(BS_MIF_CHANGE, data->new_freq);
	return 0;
}

static int __init exynos9810_devfreq_mif_init_prepare(struct exynos_devfreq_data *data)
{
	data->ops.um_register = exynos9810_devfreq_mif_um_register;
	data->ops.um_unregister = exynos9810_devfreq_mif_um_unregister;
	data->ops.get_dev_status = exynos9810_devfreq_mif_get_status;
	data->ops.get_freq = exynos9810_devfreq_mif_get_freq;
	data->ops.set_freq = exynos9810_devfreq_mif_set_freq;
	data->ops.init_freq_table = exynos9810_devfreq_mif_init_freq_table;
	data->ops.suspend = exynos9810_devfreq_mif_suspend;
	data->ops.reboot = exynos9810_devfreq_mif_reboot;
	data->ops.resume = exynos9810_devfreq_mif_resume;
	data->ops.cmu_dump = exynos9810_devfreq_mif_cmu_dump;
	data->ops.set_freq_prepare = exynos9810_devfreq_mif_set_freq_prepare;
	data->ops.set_freq_post = exynos9810_devfreq_mif_set_freq_post;

	return 0;
}

static int __init exynos9810_devfreq_mif_initcall(void)
{
	if (register_exynos_devfreq_init_prepare(DEVFREQ_MIF,
				exynos9810_devfreq_mif_init_prepare))
		return -EINVAL;

	return 0;
}
fs_initcall(exynos9810_devfreq_mif_initcall);
