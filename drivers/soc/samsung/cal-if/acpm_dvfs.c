#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/kfifo.h>
#include <linux/workqueue.h>

#include <soc/samsung/acpm_ipc_ctrl.h>
#include <soc/samsung/tmu.h>

#include "acpm_dvfs.h"
#include "cmucal.h"

#ifndef CONFIG_ARM_EXYNOS_DEVFREQ
#define PM_QOS_BUS_THROUGHPUT (11)
#endif

static struct acpm_dvfs acpm_dvfs;
static struct acpm_dvfs acpm_noti_mif;
static struct pm_qos_request mif_request_from_acpm;
static DEFINE_SPINLOCK(mif_lock);
static DEFINE_MUTEX(mif_owner_lock);
static DECLARE_KFIFO(mif_votes, u32, 64);
static struct work_struct mif_work;
static bool mif_suspended;
static bool mif_pending;
static u32 mif_latest;
static u32 mif_peak;

int exynos_acpm_set_rate(unsigned int id, unsigned long rate)
{
	struct ipc_config config;
	unsigned int cmd[4];
	unsigned long long before, after, latency;
	int ret;

	config.cmd = cmd;
	config.response = true;
	config.indirection = false;
	config.cmd[0] = id;
	config.cmd[1] = (unsigned int)rate;
	config.cmd[2] = FREQ_REQ;
	config.cmd[3] = 0;

	before = sched_clock();
	ret = acpm_ipc_send_dvfs(acpm_dvfs.ch_num, &config, NULL);
	after = sched_clock();
	latency = after - before;
	if (ret)
		pr_err("%s:[%d] latency = %llu ret = %d",
			__func__, id, latency, ret);

	return ret;
}

unsigned long exynos_acpm_get_rate(unsigned int id)
{
	struct ipc_config config;
	unsigned int cmd[4];
	unsigned long long before, after, latency;
	int ret;

	config.cmd = cmd;
	config.response = true;
	config.indirection = false;
	config.cmd[0] = id;
	config.cmd[1] = 0;
	config.cmd[2] = FREQ_GET;
	config.cmd[3] = 0;

	before = sched_clock();
	ret = acpm_ipc_send_dvfs(acpm_dvfs.ch_num, &config, NULL);
	after = sched_clock();
	latency = after - before;
	if (ret)
		pr_err("%s:[%d] latency = %llu ret = %d", __func__,
			id, latency, ret);

	return ret ? 0 : config.cmd[1];
}

char margin_list[MAX_MARGIN_ID][10] = {"MIF", "INT", "BIG", "LIT", "G3D",
		"INTCAM", "CAM", "DISP", "G3DM",
		"CP", "FSYS0", "AUD", "IVA", "SCORE"};

int exynos_acpm_set_volt_margin(unsigned int id, int volt)
{
	struct ipc_config config;
	unsigned int cmd[4];
	unsigned long long before, after, latency;
	int ret;
	struct vclk *vclk;

	config.cmd = cmd;
	config.response = true;
	config.indirection = false;
	config.cmd[0] = id;
	config.cmd[1] = volt;
	config.cmd[2] = MARGIN_REQ;
	config.cmd[3] = 0;

	before = sched_clock();
	ret = acpm_ipc_send_dvfs(acpm_dvfs.ch_num, &config, NULL);
	after = sched_clock();
	latency = after - before;
	if (ret)
		pr_err("%s:[%d] latency = %llu ret = %d",
			__func__, id, latency, ret);

	vclk = cmucal_get_node(id);
	pr_auto(ASL5, "%s: [%s] +margin %d uV\n", __func__, margin_list[vclk->margin_id], volt);

	return ret;
}

#ifndef CONFIG_EXYNOS_ACPM_THERMAL
int exynos_acpm_set_cold_temp(unsigned int id, bool is_cold_temp)
{
	struct ipc_config config;
	unsigned int cmd[4];
	unsigned long long before, after, latency;
	int ret;

	config.cmd = cmd;
	config.response = true;
	config.indirection = false;
	config.cmd[0] = id;
	config.cmd[1] = is_cold_temp;
	config.cmd[2] = COLDTEMP_REQ;
	config.cmd[3] = 0;

	before = sched_clock();
	ret = acpm_ipc_send_dvfs(acpm_dvfs.ch_num, &config, NULL);
	after = sched_clock();
	latency = after - before;
	if (ret)
		pr_err("%s:[%d] latency = %llu ret = %d",
			__func__, id, latency, ret);

	return ret;
}
#endif

/* The QoS notifier may take the DEVFREQ and DM mutexes and send IPC.
 * Preserve ordered raises and releases without holding any IPC lock.
 */
static void acpm_mif_work(struct work_struct *work)
{
	unsigned long flags;
	u32 vote;

	for (;;) {
		spin_lock_irqsave(&mif_lock, flags);
		if (!kfifo_get(&mif_votes, &vote)) {
			if (mif_suspended || !mif_pending) {
				spin_unlock_irqrestore(&mif_lock, flags);
				break;
			}
			/* Preserve a transient raise before the final release. */
			vote = max(mif_peak, mif_latest);
			mif_peak = 0;
			mif_pending = vote != mif_latest;
		}
		spin_unlock_irqrestore(&mif_lock, flags);
		pm_qos_update_request(&mif_request_from_acpm, vote);
	}
}

static void acpm_noti_mif_callback(unsigned int *cmd, unsigned int size)
{
	unsigned long flags;
	u32 vote;

	if (!cmd || size != acpm_noti_mif.size || size < 2 * sizeof(*cmd) ||
	    !IS_ALIGNED(size, sizeof(*cmd)))
		return;
	vote = cmd[1];
	if (vote == (u32)PM_QOS_DEFAULT_VALUE)
		vote = PM_QOS_BUS_THROUGHPUT_DEFAULT_VALUE;
	if (vote > INT_MAX)
		return;

	spin_lock_irqsave(&mif_lock, flags);
	/* During sleep retain the latest level, including a zero release.
	 * On overflow keep the final level behind all already queued votes.
	 */
	if (mif_suspended || mif_pending || !kfifo_put(&mif_votes, vote)) {
		if (!mif_suspended)
			mif_peak = max(mif_peak, vote);
		mif_latest = vote;
		mif_pending = true;
	}
	if (!mif_suspended)
		schedule_work(&mif_work);
	spin_unlock_irqrestore(&mif_lock, flags);
}

static int acpm_mif_suspend(struct device *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&mif_lock, flags);
	mif_suspended = true;
	mif_peak = 0;
	spin_unlock_irqrestore(&mif_lock, flags);
	flush_work(&mif_work);
	return 0;
}

static int acpm_mif_resume(struct device *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&mif_lock, flags);
	mif_suspended = false;
	if (mif_pending)
		schedule_work(&mif_work);
	spin_unlock_irqrestore(&mif_lock, flags);
	flush_work(&mif_work);
	return 0;
}

static const struct dev_pm_ops acpm_mif_pm = {
	.suspend = acpm_mif_suspend,
	.resume = acpm_mif_resume,
};

#ifndef CONFIG_EXYNOS_ACPM_THERMAL
static int acpm_cpu_tmu_notifier(struct notifier_block *nb, unsigned long event, void *v)
{
	unsigned int *is_cold_temp = v;
	int i;
	int ret = NOTIFY_OK;

	if (event != TMU_COLD)
		return ret;

	if (!acpm_dvfs.cpu_coldtemp)
		return ret;

	for (i = 0; i < acpm_dvfs.cpu_len; i++)
		exynos_acpm_set_cold_temp(GET_IDX(acpm_dvfs.cpu_coldtemp[i]),
					*is_cold_temp);

	return NOTIFY_OK;
}
#endif

#ifndef CONFIG_EXYNOS_ACPM_THERMAL
static int acpm_gpu_tmu_notifier(struct notifier_block *nb, unsigned long event, void *v)
{
	unsigned int *is_cold_temp = v;
	int i;
	int ret = NOTIFY_OK;

	if (event != GPU_COLD && event != GPU_NORMAL)
		return ret;

	if (!acpm_dvfs.gpu_coldtemp)
		return ret;

	for (i = 0; i < acpm_dvfs.gpu_len; i++)
		exynos_acpm_set_cold_temp(GET_IDX(acpm_dvfs.gpu_coldtemp[i]),
					*is_cold_temp);

	return ret;
}
#endif

#ifndef CONFIG_EXYNOS_ACPM_THERMAL
static void acpm_dvfs_get_cpu_cold_temp_list(struct device *dev)
{
	struct device_node *node = dev->of_node;
	unsigned int proplen;

	proplen = of_property_count_u32_elems(node, "cpu_cold_temp_list");

	if (!proplen)
		return;

	acpm_dvfs.cpu_coldtemp = kcalloc(proplen, sizeof(u32), GFP_KERNEL);

	if (!acpm_dvfs.cpu_coldtemp) {
		pr_err("acpm_dvfs memory allocation fail\n");
		return;
	}

	of_property_read_u32_array(node, "cpu_cold_temp_list",
					acpm_dvfs.cpu_coldtemp, proplen);

	acpm_dvfs.cpu_len = proplen;

	acpm_dvfs.cpu_tmu_notifier.notifier_call = acpm_cpu_tmu_notifier;
	if (exynos_tmu_add_notifier(&acpm_dvfs.cpu_tmu_notifier))
		dev_err(dev, "failed register cpu tmu notifier\n");

}
#endif

#ifndef CONFIG_EXYNOS_ACPM_THERMAL
static void acpm_dvfs_get_gpu_cold_temp_list(struct device *dev)
{
	struct device_node *node = dev->of_node;
	int proplen;

	proplen = of_property_count_u32_elems(node, "gpu_cold_temp_list");

	if (!proplen)
		return;

	acpm_dvfs.gpu_coldtemp = kcalloc(proplen, sizeof(u32), GFP_KERNEL);
	if (!acpm_dvfs.gpu_coldtemp) {
		pr_err("acpm_dvfs memory allocation fail\n");
		return;
	}

	of_property_read_u32_array(node, "gpu_cold_temp_list",
					acpm_dvfs.gpu_coldtemp, proplen);

	acpm_dvfs.gpu_len = proplen;

	acpm_dvfs.gpu_tmu_notifier.notifier_call = acpm_gpu_tmu_notifier;
	if (exynos_gpu_add_notifier(&acpm_dvfs.gpu_tmu_notifier))
		dev_err(dev, "failed register gpu tmu notifier\n");
}
#endif

static int acpm_dvfs_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int ret = 0;

	mutex_lock(&mif_owner_lock);
	if (acpm_noti_mif.dev) {
		ret = -EBUSY;
		goto out;
	}

	INIT_WORK(&mif_work, acpm_mif_work);
	INIT_KFIFO(mif_votes);
	mif_suspended = false;
	mif_pending = false;
	mif_peak = 0;
	pm_qos_add_request(&mif_request_from_acpm, PM_QOS_BUS_THROUGHPUT, 0);
	acpm_noti_mif.dev = dev->of_node;
	/* request_channel writes size before publishing the callback. */
	ret = acpm_ipc_request_channel(dev->of_node, acpm_noti_mif_callback,
				       &acpm_noti_mif.ch_num, &acpm_noti_mif.size);
	if (ret)
		goto remove_vote;
	if (acpm_noti_mif.size < 2 * sizeof(u32) ||
	    !IS_ALIGNED(acpm_noti_mif.size, sizeof(u32))) {
		ret = -EINVAL;
		acpm_ipc_release_channel(dev->of_node, acpm_noti_mif.ch_num);
		goto remove_vote;
	}

#ifndef CONFIG_EXYNOS_ACPM_THERMAL
	acpm_dvfs_get_cpu_cold_temp_list(dev);
	acpm_dvfs_get_gpu_cold_temp_list(dev);
#endif

	goto out;

remove_vote:
	cancel_work_sync(&mif_work);
	pm_qos_remove_request(&mif_request_from_acpm);
	acpm_noti_mif.dev = NULL;
out:
	mutex_unlock(&mif_owner_lock);
	return ret;
}

static int acpm_dvfs_remove(struct platform_device *pdev)
{
	mutex_lock(&mif_owner_lock);
	acpm_ipc_release_channel(acpm_noti_mif.dev, acpm_noti_mif.ch_num);
	cancel_work_sync(&mif_work);
	pm_qos_remove_request(&mif_request_from_acpm);
	acpm_noti_mif.dev = NULL;
	mutex_unlock(&mif_owner_lock);
	return 0;
}

static const struct of_device_id acpm_dvfs_match[] = {
	{ .compatible = "samsung,exynos-acpm-dvfs" },
	{},
};

static struct platform_driver samsung_acpm_dvfs_driver = {
	.probe	= acpm_dvfs_probe,
	.remove	= acpm_dvfs_remove,
	.driver	= {
		.name = "exynos-acpm-dvfs",
		.pm = &acpm_mif_pm,
		.owner	= THIS_MODULE,
		.of_match_table	= acpm_dvfs_match,
	},
};

static int __init exynos_acpm_dvfs_init(void)
{
	int ret;

	/* The 9810 clock node omits the property. Early FVMap users and
	 * the original CAL transport both use channel zero in that case.
	 */
	if (acpm_dvfs.dev && of_device_is_compatible(acpm_dvfs.dev, "samsung,exynos9810-clock") &&
	    !of_find_property(acpm_dvfs.dev, "acpm-ipc-channel", NULL)) {
		acpm_dvfs.ch_num = 0;
	} else {
		ret = acpm_ipc_request_channel(acpm_dvfs.dev, NULL,
					       &acpm_dvfs.ch_num, &acpm_dvfs.size);
		if (ret || acpm_dvfs.size != 4 * sizeof(u32)) {
			acpm_dvfs.ch_num = UINT_MAX;
			pr_err("ACPM DVFS channel setup failed: %d\n", ret ?: -EINVAL);
			return ret ?: -EINVAL;
		}
	}

	return platform_driver_register(&samsung_acpm_dvfs_driver);
}
fs_initcall(exynos_acpm_dvfs_init);

void __init exynos_acpm_set_device(void *dev)
{
	acpm_dvfs.dev = dev;
}
