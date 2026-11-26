/*
 * Copyright (c) 2015 Samsung Electronics Co., Ltd.
 *		http://www.samsung.com
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/firmware.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/debugfs.h>
#include <linux/interrupt.h>
#include <linux/slab.h>
#include <linux/exynos-ss.h>
#include <linux/soc/samsung/exynos-soc.h>

#include "acpm.h"
#include "acpm_ipc.h"
#include "../cal-if/fvmap.h"
#include "fw_header/framework.h"

static int ipc_done;
static unsigned long long ipc_time_start;
static unsigned long long ipc_time_end;

static struct acpm_info *exynos_acpm;

static int acpm_send_data(struct device_node *node, unsigned int check_id,
		struct ipc_config *config);

static int handle_dynamic_plugin(struct device_node *node, unsigned int id, unsigned int attach)
{
	struct ipc_config config;
	unsigned int cmd[4] = {0, };
	int ret = 0;

	config.cmd = cmd;
	if (attach)
		config.cmd[0] = (1 << ACPM_IPC_PROTOCOL_DP_A);
	else
		config.cmd[0] = (1 << ACPM_IPC_PROTOCOL_DP_D);

	config.cmd[0] |= id << ACPM_IPC_PROTOCOL_ID;

	config.response = true;
	config.indirection = false;

	ret = acpm_send_data(node, id, &config);

	config.cmd = NULL;

	if (!ret) {
		if (attach)
			pr_info("[ACPM] plugin(id = %d) attach done!\n", id);
		else
			pr_info("[ACPM] plugin(id = %d) detach done!\n", id);
	}

	return ret;
}

static int firmware_update(struct device *dev, u32 offset, const char *fw_name)
{
	const struct firmware *fw_entry;
	int err;

	dev_info(dev, "Loading %s firmware ... ", fw_name);
	err = request_firmware(&fw_entry, fw_name, dev);
	if (err) {
		dev_err(dev, "firmware request FAIL \n");
		return err;
	}

	if (offset >= acpm_sram_size ||
	    fw_entry->size > acpm_sram_size - offset) {
		dev_err(dev, "firmware %s exceeds ACPM SRAM\n", fw_name);
		err = -EFBIG;
	} else {
		memcpy_toio(acpm_srambase + offset, fw_entry->data,
			    fw_entry->size);
		dev_info(dev, "OK \n");
	}

	release_firmware(fw_entry);
	return err;
}

static char *acpm_read_fw_name(u32 offset)
{
	const u8 __iomem *src;
	size_t len, i;
	char *name;

	if (offset >= acpm_sram_size)
		return ERR_PTR(-EINVAL);

	src = acpm_srambase + offset;
	/* Firmware names are byte strings in Device memory. */
	for (len = 0; len < acpm_sram_size - offset; len++) {
		if (!readb_relaxed(src + len))
			break;
	}
	if (len == acpm_sram_size - offset)
		return ERR_PTR(-EINVAL);

	name = kmalloc(len + 1, GFP_KERNEL);
	if (!name)
		return ERR_PTR(-ENOMEM);

	for (i = 0; i < len; i++)
		name[i] = readb_relaxed(src + i);
	name[len] = '\0';

	return name;
}

static int acpm_upload_plugin(struct device *dev, u32 index, u32 base,
			      const char *fw_name, bool *dvfs)
{
	struct device_node *node, *child;
	char name[50];
	u32 plugin_id;

	strlcpy(name, fw_name, sizeof(name));
	*dvfs = !!strstr(fw_name, "dvfs");

	node = of_get_child_by_name(dev->of_node, "dynamic-plugins");
	for_each_child_of_node(node, child) {
		if (of_property_read_u32(child, "plugin-id", &plugin_id) ||
		    plugin_id != index)
			continue;

		if (of_property_read_string(child, "fw-name", &fw_name)) {
			dev_err(dev, "fw name of plugin %u is invalid in DT\n",
				index);
			of_node_put(child);
			of_node_put(node);
			return -EINVAL;
		}

		strlcpy(name, fw_name, sizeof(name));
		*dvfs = !!strstr(fw_name, "dvfs");
	}
	of_node_put(node);

	/* Still request attachment if the upload fails, as before. */
	firmware_update(dev, base, name);
	return 0;
}

static void acpm_plugin_init_fvmap(struct device *dev, u32 base, u32 offset)
{
	if (base >= acpm_sram_size || offset >= acpm_sram_size - base ||
	    !IS_ALIGNED((size_t)base + offset, sizeof(u32))) {
		dev_err(dev, "invalid ACPM FVMAP address\n");
		return;
	}

	fvmap_init(acpm_srambase + base + offset);
}

static int plugins_init(void)
{
	const struct plugin __iomem *plugins, *plugin;
	struct device *dev;
	u32 i, count, offset;
	int ret = 0;

	dev = exynos_acpm->dev;

	offset = readl_relaxed(&acpm_initdata->plugins);
	count = readl_relaxed(&acpm_initdata->num_plugins);
	if (offset > acpm_sram_size || !IS_ALIGNED(offset, sizeof(u32)) ||
	    count > (acpm_sram_size - offset) / sizeof(*plugins)) {
		dev_err(dev, "invalid ACPM plugin table\n");
		return -EINVAL;
	}
	plugins = acpm_srambase + offset;

	for (i = 0; i < count; i++) {
		u32 id, base, name_offset;
		u8 attached, stay;
		char *name;
		bool dvfs;

		plugin = &plugins[i];
		attached = readb_relaxed(&plugin->is_attached);
		stay = readb_relaxed(&plugin->stay_attached);
		if (attached > 1 || stay > 1 || (!attached && !stay))
			continue;

		id = readl_relaxed(&plugin->id);
		if (!stay) {
			ret = handle_dynamic_plugin(dev->of_node, id, stay);
			if (ret < 0)
				dev_err(dev, "plugin detach failed, id:%u, ret:%d\n",
					id, ret);
			continue;
		}

		name_offset = readl_relaxed(&plugin->fw_name);
		if (!name_offset) {
			if (attached)
				continue;
			dev_err(dev, "fw_name missing on plugin %u\n", id);
			return -ENOENT;
		}

		base = readl_relaxed(&plugin->base_addr);
		if (!attached && !base) {
			dev_err(dev, "base_addr missing on plugin %u\n", id);
			return -ENOENT;
		}
		base &= ~1U;

		name = acpm_read_fw_name(name_offset);
		if (IS_ERR(name)) {
			dev_err(dev, "cannot read fw_name for plugin %u: %ld\n",
				id, PTR_ERR(name));
			return PTR_ERR(name);
		}

		if (attached) {
			dvfs = strstr(name, "DVFS") || strstr(name, "dvfs");
			kfree(name);
			if (dvfs && !of_property_read_u32(dev->of_node,
							 "fvmap_offset", &offset))
				acpm_plugin_init_fvmap(dev, base, offset);
			continue;
		}

		ret = acpm_upload_plugin(dev, i, base, name, &dvfs);
		kfree(name);
		if (ret)
			return ret;

		ret = handle_dynamic_plugin(dev->of_node, id, stay);
		if (ret < 0)
			dev_err(dev, "plugin attach failed, id:%u, ret:%d\n",
				id, ret);

		if (dvfs)
			acpm_plugin_init_fvmap(dev, base,
					      readl_relaxed(&plugin->size));
	}

	return ret;
}

static int debug_log_level_get(void *data, unsigned long long *val)
{

	return 0;
}

static int debug_log_level_set(void *data, unsigned long long val)
{
	acpm_fw_log_level((unsigned int)val);

	return 0;
}

static int debug_ipc_loopback_test_get(void *data, unsigned long long *val)
{
	struct ipc_config config;
	int ret = 0;
	unsigned int cmd[4] = {0, };

	config.cmd = cmd;
	config.cmd[0] = (1 << ACPM_IPC_PROTOCOL_TEST);
	config.cmd[0] |= 0x3 << ACPM_IPC_PROTOCOL_ID;

	config.response = true;
	config.indirection = false;

	ret = acpm_send_data(exynos_acpm->dev->of_node, 3, &config);

	if (!ret)
		*val = ipc_time_end - ipc_time_start;
	else
		*val = 0;

	config.cmd = NULL;

	return 0;
}

static int debug_ipc_loopback_test_set(void *data, unsigned long long val)
{

	return 0;
}

DEFINE_SIMPLE_ATTRIBUTE(debug_log_level_fops,
		debug_log_level_get, debug_log_level_set, "%llu\n");
DEFINE_SIMPLE_ATTRIBUTE(debug_ipc_loopback_test_fops,
		debug_ipc_loopback_test_get, debug_ipc_loopback_test_set, "%llu\n");

static void acpm_debugfs_init(struct acpm_info *acpm)
{
	struct dentry *den;

	den = debugfs_create_dir("acpm_framework", NULL);
	debugfs_create_file("ipc_loopback_test", 0644, den, acpm, &debug_ipc_loopback_test_fops);
	debugfs_create_file("log_level", 0644, den, NULL, &debug_log_level_fops);
}

void *memcpy_align_4(void *dest, const void *src, unsigned int n)
{
	unsigned int *dp = dest;
	const unsigned int *sp = src;
	int i;

	if ((n % 4))
		BUG();

	n = n >> 2;

	for (i = 0; i < n; i++)
		*dp++ = *sp++;

	return dest;
}

void acpm_enter_wfi(void)
{
	struct ipc_config config;
	int ret = 0;
	unsigned int cmd[4] = {0, };

	if (exynos_acpm->enter_wfi)
		return;

	config.cmd = cmd;
	config.response = true;
	config.indirection = false;
	config.cmd[0] = 1 << ACPM_IPC_PROTOCOL_STOP;

	ret = acpm_send_data(exynos_acpm->dev->of_node, ACPM_IPC_PROTOCOL_STOP, &config);

	config.cmd = NULL;

	if (ret) {
		pr_err("[ACPM] acpm enter wfi fail!!\n");
	} else {
		pr_err("[ACPM] wfi done\n");
		exynos_acpm->enter_wfi++;
	}
}

void exynos_acpm_timer_clear(void)
{
	writel(exynos_acpm->timer_cnt, exynos_acpm->timer_base + EXYNOS_TIMER_APM_TCVR);
}

void exynos_acpm_reboot(void)
{
	u32 soc_id, revision;

	acpm_ipc_set_waiting_mode(BUSY_WAIT);

	soc_id = exynos_soc_info.product_id;
	revision = exynos_soc_info.revision;

	if (!(soc_id == EXYNOS9810_SOC_ID && revision < EXYNOS_MAIN_REV_1))
		acpm_enter_wfi();
}

static int acpm_send_data(struct device_node *node, unsigned int check_id,
		struct ipc_config *config)
{
	unsigned int channel_num, size;
	int ret = 0;
	int timeout_flag;
	unsigned int id = 0;

	if (!acpm_ipc_request_channel(node, NULL,
				&channel_num, &size)) {
		ipc_done = -1;

		ipc_time_start = sched_clock();
		ret = acpm_ipc_send_data(channel_num, config);

		if (config->cmd[0] & ACPM_IPC_PROTOCOL_DP_CMD) {
			id = config->cmd[0] & ACPM_IPC_PROTOCOL_IDX;
			id = id	>> ACPM_IPC_PROTOCOL_ID;
			ipc_done = id;
		} else if (config->cmd[0] & (1 << ACPM_IPC_PROTOCOL_STOP)) {
			ipc_done = ACPM_IPC_PROTOCOL_STOP;
		} else if (config->cmd[0] & (1 << ACPM_IPC_PROTOCOL_TEST)) {
			id = config->cmd[0] & ACPM_IPC_PROTOCOL_IDX;
			id = id	>> ACPM_IPC_PROTOCOL_ID;
			ipc_done = id;
		} else {
			id = config->cmd[0] & ACPM_IPC_PROTOCOL_IDX;
			id = id	>> ACPM_IPC_PROTOCOL_ID;
			ipc_done = id;
		}

		/* Response interrupt waiting */
		UNTIL_EQUAL(ipc_done, check_id, timeout_flag);

		if (timeout_flag)
			ret = -ETIMEDOUT;

		acpm_ipc_release_channel(node, channel_num);
	} else {
		pr_err("%s ipc request_channel fail, id:%u, size:%u\n",
				__func__, channel_num, size);
		ret = -EBUSY;
	}

	return ret;
}

static int acpm_probe(struct platform_device *pdev)
{
	struct acpm_info *acpm;
	struct device_node *node = pdev->dev.of_node;
	struct resource *res;
	int ret = 0;

	dev_info(&pdev->dev, "acpm probe\n");

	if (!node) {
		dev_err(&pdev->dev, "driver doesnt support"
				"non-dt devices\n");
		return -ENODEV;
	}

	acpm = devm_kzalloc(&pdev->dev,
			sizeof(struct acpm_info), GFP_KERNEL);
	if (IS_ERR(acpm))
		return PTR_ERR(acpm);
	if (!acpm)
		return -ENOMEM;

	acpm->dev = &pdev->dev;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "timer_apm");
	acpm->timer_base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(acpm->timer_base))
		dev_info(&pdev->dev, "could not find timer base addr \n");

		if (of_property_read_u32(node, "peritimer-cnt", &acpm->timer_cnt))
		pr_warn("No matching property: peritiemr_cnt\n");

	exynos_acpm = acpm;

	acpm_debugfs_init(acpm);

	exynos_acpm_timer_clear();
	return ret;
}

static int acpm_remove(struct platform_device *pdev)
{
	return 0;
}

static const struct of_device_id acpm_match[] = {
	{ .compatible = "samsung,exynos-acpm" },
	{},
};

static struct platform_driver samsung_acpm_driver = {
	.probe	= acpm_probe,
	.remove	= acpm_remove,
	.driver	= {
		.name = "exynos-acpm",
		.owner	= THIS_MODULE,
		.of_match_table	= acpm_match,
	},
};

static int __init exynos_acpm_init(void)
{
	return platform_driver_register(&samsung_acpm_driver);
}
arch_initcall_sync(exynos_acpm_init);

static int __init exynos_acpm_binary_update(void)
{
	if (!exynos_acpm || !acpm_initdata)
		return -ENODEV;

	acpm_ipc_set_waiting_mode(BUSY_WAIT);

	return plugins_init();
}
fs_initcall_sync(exynos_acpm_binary_update);
