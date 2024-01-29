/*
 * MAX77705 haptic motor driver
 * S21 port by xxmustafacooTR (b942a242e885).
 * Battery-independent tuning based on Anan Jaser's db69980b5f2f.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#define pr_fmt(fmt) "[VIB] max77705_vib: " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/hrtimer.h>
#include <linux/pwm.h>
#include <linux/platform_device.h>
#include <linux/err.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/clk.h>
#include <linux/i2c.h>
#include <linux/regulator/consumer.h>
#include <linux/mfd/max77705.h>
#include <linux/mfd/max77705-private.h>
#include <linux/gpio.h>
#include <linux/of_gpio.h>
#include <linux/vibrator/sec_vibrator.h>

#define MOTOR_LRA                       (1<<7)
#define MOTOR_EN                        (1<<6)
#define EXT_PWM                         (0<<5)
#define DIVIDER_128                     (1<<1)
#define MRDBTMER_MASK                   (0x7)
#define MREN                            (1 << 3)
#define BIASEN                          (1 << 7)

/* 1s / 128(divider value) * 10(150Hz -> 1500 so multiply 10) = 78125000 ns */
#define FREQ_DIVIDER			78125000

struct max77705_vibrator_drvdata {
	struct max77705_dev *max77705;
	struct sec_vibrator_drvdata sec_vib_ddata;
	struct i2c_client *i2c;
	struct max77705_vibrator_pdata *pdata;
	struct pwm_device *pwm;
	struct regulator *regulator;
	int ratio;
	int max_duty;
	int period;
	int duty;
	bool overdrive;
#if defined(CONFIG_MAX77705_VIB_FOLD_MODEL)
	int event_idx;
#endif
};

static int max77705_vibrator_i2c_enable(struct max77705_vibrator_drvdata *ddata,
		bool en)
{
	int ret = max77705_update_reg(ddata->i2c,
			MAX77705_PMIC_REG_MCONFIG,
			en ? 0xff : 0x0, MOTOR_LRA | MOTOR_EN);
	if (ret)
		pr_err("i2c LRA and EN update error %d\n", ret);

	return ret;
}

static int max77705_vibrator_init_reg(
		struct max77705_vibrator_drvdata *ddata)
{
	int ret = 0;

	ret = max77705_update_reg(ddata->i2c,
			MAX77705_PMIC_REG_MAINCTRL1, 0xff, BIASEN);
	if (ret)
		return ret;

	ret = max77705_update_reg(ddata->i2c,
		MAX77705_PMIC_REG_MCONFIG, 0xff, MOTOR_LRA);
	if (ret)
		return ret;

	ret = max77705_update_reg(ddata->i2c,
		MAX77705_PMIC_REG_MCONFIG, 0xff, DIVIDER_128);
	return ret;
}

static int max77705_vibrator_enable(struct device *dev, bool en)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret = 0;

	ret = max77705_vibrator_i2c_enable(ddata, en);

	return ret;
}

/* HOME supplies the calibrated slot directly, leaving Android tuning intact. */
static int max77705_vib_set_pwm(struct device *dev, u32 duty, u32 period)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int ret;

	ret = pwm_config(ddata->pwm, duty, period);
	if (ret < 0) {
		pwm_disable(ddata->pwm);
		pr_err("failed to config pwm %d\n", ret);
		return ret;
	}
	if (duty != period >> 1) {
		ret = pwm_enable(ddata->pwm);
		if (ret < 0)
			pr_err("failed to enable pwm %d\n", ret);
	} else {
		pwm_disable(ddata->pwm);
	}

	return ret;
}

static int max77705_vib_set_intensity(struct device *dev, int intensity)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	int duty = ddata->period >> 1;

	if (intensity < -(MAX_INTENSITY) || MAX_INTENSITY < intensity) {
		pr_err("%s out of range %d\n", __func__, intensity);
		return -EINVAL;
	}

	if (intensity == MAX_INTENSITY)
		duty = ddata->max_duty;
	else if (intensity == -(MAX_INTENSITY))
		duty = ddata->period - ddata->max_duty;
	else if (intensity != 0)
		duty += (ddata->max_duty - duty) * intensity / MAX_INTENSITY;

	ddata->duty = duty;

	return max77705_vib_set_pwm(dev, duty, ddata->period);
}

#if defined(CONFIG_MAX77705_VIB_FOLD_MODEL)
static int set_fold_model_ratio(struct max77705_vibrator_drvdata *ddata)
{
	int ratio = 0;

	switch (ddata->event_idx) {
	case EVENT_CMD_FOLDER_OPEN:
		ratio = ddata->pdata->fold_open_ratio;
		break;
	case EVENT_CMD_FOLDER_CLOSE:
		ratio = ddata->pdata->fold_close_ratio;
		break;
	case EVENT_CMD_ACCESSIBILITY_BOOST_ON:
	case EVENT_CMD_ACCESSIBILITY_BOOST_OFF:
	case EVENT_CMD_NONE:
	default:
		ratio = ddata->pdata->normal_ratio;
		break;
	}

	return ratio;
}
#endif

static int max77705_vib_set_ratio(struct max77705_vibrator_drvdata *ddata)
{
	/* Battery temperature is not a motor temperature measurement. */
	if (ddata->overdrive && ddata->pdata->overdrive_ratio)
		return ddata->pdata->overdrive_ratio;
#ifdef CONFIG_MAX77705_VIB_FOLD_MODEL
	return set_fold_model_ratio(ddata);
#else
	return ddata->pdata->normal_ratio;
#endif
}

static int max77705_vib_set_frequency(struct device *dev, int num)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);

	ddata->ratio = max77705_vib_set_ratio(ddata);

	if (num >= 0 && num < ddata->pdata->freq_nums) {
		ddata->period = FREQ_DIVIDER / ddata->pdata->freq_array[num];
		ddata->duty = ddata->max_duty =
			(ddata->period * ddata->ratio) / 100;
	} else if (num >= HAPTIC_ENGINE_FREQ_MIN &&
			num <= HAPTIC_ENGINE_FREQ_MAX) {
		ddata->period = FREQ_DIVIDER / num;
		ddata->duty = ddata->max_duty =
			(ddata->period * ddata->ratio) / 100;
	} else {
		pr_err("%s out of range %d\n", __func__, num);
		return -EINVAL;
	}

	return 0;
}

static int max77705_vib_set_overdrive(struct device *dev, bool en)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);

	ddata->overdrive = en;
	return 0;
}

static int max77705_vib_get_motor_type(struct device *dev, char *buf)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);

	return snprintf(buf, VIB_BUFSIZE, "%s\n", ddata->pdata->motor_type);
}

#if defined(CONFIG_MAX77705_VIB_FOLD_MODEL)
static int max77705_vib_set_event_cmd(struct device *dev, int idx)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);

	ddata->event_idx = idx;

	return 0;
}
#endif

#if defined(CONFIG_SEC_VIBRATOR)
static bool max77705_get_calibration(struct device *dev)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	struct max77705_vibrator_pdata *pdata = ddata->pdata;

	return pdata->calibration;
}

static int max77705_get_step_size(struct device *dev, int *step_size)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	struct max77705_vibrator_pdata *pdata = ddata->pdata;

	pr_info("%s step_size=%d\n", __func__, pdata->steps);

	if (pdata->steps == 0)
		return -ENODATA;

	*step_size = pdata->steps;

	return 0;
}


static int max77705_get_intensities(struct device *dev, int *buf)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	struct max77705_vibrator_pdata *pdata = ddata->pdata;
	int i;

	if (pdata->intensities[1] == 0)
		return -ENODATA;

	for (i = 0; i < pdata->steps; i++)
		buf[i] = pdata->intensities[i];

	return 0;
}

static int max77705_set_intensities(struct device *dev, int *buf)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	struct max77705_vibrator_pdata *pdata = ddata->pdata;
	int i;

	for (i = 0; i < pdata->steps; i++)
		pdata->intensities[i] = buf[i];

	return 0;
}

static int max77705_get_haptic_intensities(struct device *dev, int *buf)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	struct max77705_vibrator_pdata *pdata = ddata->pdata;
	int i;

	if (pdata->haptic_intensities[1] == 0)
		return -ENODATA;

	for (i = 0; i < pdata->steps; i++)
		buf[i] = pdata->haptic_intensities[i];

	return 0;
}

static int max77705_set_haptic_intensities(struct device *dev, int *buf)
{
	struct max77705_vibrator_drvdata *ddata = dev_get_drvdata(dev);
	struct max77705_vibrator_pdata *pdata = ddata->pdata;
	int i;

	for (i = 0; i < pdata->steps; i++)
		pdata->haptic_intensities[i] = buf[i];

	return 0;
}
#endif /* if defined(CONFIG_SEC_VIBRATOR) */

static const struct sec_vibrator_ops max77705_multi_freq_vib_ops = {
	.enable = max77705_vibrator_enable,
	.set_intensity = max77705_vib_set_intensity,
	.set_frequency = max77705_vib_set_frequency,
	.set_overdrive = max77705_vib_set_overdrive,
	.set_home_pwm = max77705_vib_set_pwm,
	.get_motor_type = max77705_vib_get_motor_type,
#if defined(CONFIG_MAX77705_VIB_FOLD_MODEL)
	.set_event_cmd = max77705_vib_set_event_cmd,
#endif
#if defined(CONFIG_SEC_VIBRATOR)
	.get_calibration = max77705_get_calibration,
	.get_step_size = max77705_get_step_size,
	.get_intensities = max77705_get_intensities,
	.set_intensities = max77705_set_intensities,
	.get_haptic_intensities = max77705_get_haptic_intensities,
	.set_haptic_intensities = max77705_set_haptic_intensities,
#endif
};

#if defined(CONFIG_SEC_VIBRATOR)
static int of_sec_vibrator_dt(struct device *dev, struct max77705_vibrator_pdata *pdata,
			      struct device_node *np)
{
	int ret = 0;
	int i;
	unsigned int val = 0;
	int *intensities = NULL;

	pr_info("%s\n", __func__);
	pdata->calibration = false;

	/* number of steps */
	ret = of_property_read_u32(np, "samsung,steps", &val);
	if (ret) {
		pr_err("%s out of range(%d)\n", __func__, val);
		return -EINVAL;
	}
	if (val < 2 || val > 6)
		return -EINVAL;
	pdata->steps = (int)val;

	/* allocate memory for intensities */
	pdata->intensities = devm_kcalloc(dev, pdata->steps, sizeof(int), GFP_KERNEL);
	if (!pdata->intensities)
		return -ENOMEM;
	intensities = pdata->intensities;

	/* intensities */
	ret = of_property_read_u32_array(np, "samsung,intensities", intensities, pdata->steps);
	if (ret) {
		pr_err("intensities are not specified\n");
		ret = -EINVAL;
		goto err_getting_int;
	}

	for (i = 0; i < pdata->steps; i++) {
		if ((intensities[i] < 0) || (intensities[i] > MAX_INTENSITY)) {
			pr_err("%s out of range(%d)\n", __func__, intensities[i]);
			ret = -EINVAL;
			goto err_getting_int;
		}
	}
	intensities = NULL;

	/* allocate memory for haptic_intensities */
	pdata->haptic_intensities = devm_kcalloc(dev, pdata->steps, sizeof(int), GFP_KERNEL);
	if (!pdata->haptic_intensities) {
		ret = -ENOMEM;
		goto err_alloc_haptic;
	}
	intensities = pdata->haptic_intensities;

	/* haptic intensities */
	ret = of_property_read_u32_array(np, "samsung,haptic_intensities", intensities, pdata->steps);
	if (ret) {
		pr_err("haptic_intensities are not specified\n");
		ret = -EINVAL;
		goto err_haptic;
	}
	for (i = 0; i < pdata->steps; i++) {
		if ((intensities[i] < 0) || (intensities[i] > MAX_INTENSITY)) {
			pr_err("%s out of range(%d)\n", __func__, intensities[i]);
			ret = -EINVAL;
			goto err_haptic;
		}
	}

	/* update calibration statue */
	pdata->calibration = true;

	return ret;

err_haptic:
err_alloc_haptic:
	pdata->haptic_intensities = NULL;
err_getting_int:
	pdata->intensities = NULL;
	pdata->steps = 0;

	return ret;
}
#endif /* if defined(CONFIG_SEC_VIBRATOR) */

#if defined(CONFIG_OF)
static struct max77705_vibrator_pdata *of_max77705_vibrator_dt(
		struct device *dev, struct sec_vibrator_drvdata *vib)
{
	struct device_node *np;
	struct max77705_vibrator_pdata *pdata;
	u32 temp;
	int ret, i;

	pdata = devm_kzalloc(dev, sizeof(*pdata),
			GFP_KERNEL);
	if (!pdata)
		return NULL;

	np = of_find_node_by_path("/haptic");
	if (!np || !of_device_is_available(np))
		goto err_parsing_dt;

	for (i = 0; i < ARRAY_SIZE(vib->home_period); i++) {
		int slot = HOMEKEY_PRESS_FREQ + i;

		if (of_property_read_u32_index(np, "haptic,period", slot,
					       &vib->home_period[i]) ||
		    of_property_read_u32_index(np, "haptic,duty", slot,
					       &vib->home_duty[i]) ||
		    !vib->home_period[i] ||
		    vib->home_duty[i] <= vib->home_period[i] / 2 ||
		    vib->home_duty[i] > vib->home_period[i])
			goto err_parsing_dt;
	}
	if (of_property_read_u32(np, "haptic,multi_frequency", &temp) ||
	    temp != FREQ_MAX)
		goto err_parsing_dt;
	pdata->freq_nums = temp;
	pdata->freq_array = devm_kcalloc(dev, temp, sizeof(u32), GFP_KERNEL);
	if (!pdata->freq_array ||
	    of_property_read_u32_array(np, "haptic,frequency", pdata->freq_array,
				       pdata->freq_nums))
		goto err_parsing_dt;
	for (i = 0; i < pdata->freq_nums; i++)
		if (pdata->freq_array[i] < HAPTIC_ENGINE_FREQ_MIN ||
		    pdata->freq_array[i] > HAPTIC_ENGINE_FREQ_MAX)
			goto err_parsing_dt;
	pdata->freq = pdata->freq_array[0];

	ret = of_property_read_u32(np,
			"haptic,normal_ratio", &temp);
	if (ret) {
		pr_err("%s: error to get dt node normal_ratio\n", __func__);
		goto err_parsing_dt;
	} else
		pdata->normal_ratio = (int)temp;

	ret = of_property_read_u32(np,
			"haptic,overdrive_ratio", &temp);
	if (ret)
		pr_info("%s: overdrive_ratio isn't used\n", __func__);
	else
		pdata->overdrive_ratio = (int)temp;
	if (pdata->normal_ratio <= 50 || pdata->normal_ratio > 100 ||
	    (pdata->overdrive_ratio && (pdata->overdrive_ratio <= 50 ||
				      pdata->overdrive_ratio > 100)))
		goto err_parsing_dt;

#if defined(CONFIG_MAX77705_VIB_FOLD_MODEL)
	ret = of_property_read_u32(np,
			"haptic,fold_open_ratio", &temp);
	if (ret) {
		pr_err("%s: error to get dt node fold_open_ratio\n", __func__);
		goto err_parsing_dt;
	} else
		pdata->fold_open_ratio = (int)temp;

	ret = of_property_read_u32(np,
			"haptic,fold_close_ratio", &temp);
	if (ret) {
		pr_err("%s: error to get dt node fold_close_ratio\n", __func__);
		goto err_parsing_dt;
	} else
		pdata->fold_close_ratio = (int)temp;
#endif

	if (of_property_read_u32(np, "haptic,pwm_id", &pdata->pwm_id))
		goto err_parsing_dt;

	ret = of_property_read_string(np, "haptic,motor_type",
			&pdata->motor_type);
	if (ret)
		goto err_parsing_dt;

	if (pdata->freq_nums) {
		pr_info("multi frequency: %d\n", pdata->freq_nums);
		for (i = 0; i < pdata->freq_nums; i++)
			pr_info("frequency[%d]: %d.%dHz\n", i,
					pdata->freq_array[i]/10,
					pdata->freq_array[i]%10);
	} else {
		pr_info("frequency: %d.%dHz\n", pdata->freq/10, pdata->freq%10);
	}

#if defined(CONFIG_SEC_VIBRATOR)
	ret = of_sec_vibrator_dt(dev, pdata, np);
	if (ret < 0)
		goto err_parsing_dt;
#endif

	pr_info("normal_ratio: %d\n", pdata->normal_ratio);
	pr_info("overdrive_ratio: %d\n", pdata->overdrive_ratio);
#if defined(CONFIG_MAX77705_VIB_FOLD_MODEL)
	pr_info("fold open ratio: %d\n", pdata->fold_open_ratio);
	pr_info("fold close ratio: %d\n", pdata->fold_close_ratio);
#endif
	pr_info("motor_type: %s\n", pdata->motor_type);
	pr_info("pwm_id = %d\n", pdata->pwm_id);

	of_node_put(np);
	return pdata;

err_parsing_dt:
	of_node_put(np);
	return NULL;
}
#endif

static int max77705_vibrator_probe(struct platform_device *pdev)
{
	struct max77705_dev *max77705 = dev_get_drvdata(pdev->dev.parent);
	struct max77705_vibrator_pdata *pdata;
	struct max77705_vibrator_drvdata *ddata;
	int ret;

	ddata = devm_kzalloc(&pdev->dev, sizeof(*ddata), GFP_KERNEL);
	if (!ddata)
		return -ENOMEM;
	pdata = of_max77705_vibrator_dt(&pdev->dev, &ddata->sec_vib_ddata);
	if (!pdata)
		return -EINVAL;

	platform_set_drvdata(pdev, ddata);
	ddata->max77705 = max77705;
	ddata->i2c = max77705->i2c;
	ddata->pdata = pdata;
	ddata->period = FREQ_DIVIDER / pdata->freq;
	ddata->ratio = pdata->normal_ratio;
	ddata->max_duty = ddata->duty = ddata->period * ddata->ratio / 100;

	ddata->pwm = pwm_request(pdata->pwm_id, "vibrator");
	if (IS_ERR(ddata->pwm))
		return PTR_ERR(ddata->pwm);

	ret = pwm_config(ddata->pwm, ddata->period >> 1, ddata->period);
	if (!ret)
		ret = max77705_vibrator_init_reg(ddata);
	if (!ret)
		ret = max77705_vibrator_i2c_enable(ddata, false);
	if (ret)
		goto free_pwm;

	ddata->sec_vib_ddata.dev = &pdev->dev;
	ddata->sec_vib_ddata.vib_ops = &max77705_multi_freq_vib_ops;
#if defined(CONFIG_MAX77705_VIB_FOLD_MODEL)
	strlcpy(ddata->sec_vib_ddata.event_cmd, "FOLD", MAX_STR_LEN_EVENT_CMD);
#endif
	ret = sec_vibrator_register(&ddata->sec_vib_ddata);
	if (!ret)
		return 0;
free_pwm:
	pwm_disable(ddata->pwm);
	pwm_free(ddata->pwm);
	return ret;
}

static int max77705_vibrator_remove(struct platform_device *pdev)
{
	struct max77705_vibrator_drvdata *ddata
		= platform_get_drvdata(pdev);

	sec_vibrator_unregister(&ddata->sec_vib_ddata);
	max77705_vibrator_i2c_enable(ddata, false);
	pwm_disable(ddata->pwm);
	pwm_free(ddata->pwm);
	return 0;
}

static int max77705_vibrator_suspend(struct platform_device *pdev,
		pm_message_t state)
{
	struct max77705_vibrator_drvdata *ddata
		= platform_get_drvdata(pdev);

	sec_vibrator_suspend(&ddata->sec_vib_ddata);
	return 0;
}

static int max77705_vibrator_resume(struct platform_device *pdev)
{
	struct max77705_vibrator_drvdata *ddata = platform_get_drvdata(pdev);
	int ret = max77705_vibrator_init_reg(ddata);

	if (ret)
		return ret;
	sec_vibrator_resume(&ddata->sec_vib_ddata);
	return 0;
}

static void max77705_vibrator_shutdown(struct platform_device *pdev)
{
	struct max77705_vibrator_drvdata *ddata = platform_get_drvdata(pdev);

	sec_vibrator_suspend(&ddata->sec_vib_ddata);
}

static struct platform_driver max77705_vibrator_driver = {
	.probe		= max77705_vibrator_probe,
	.remove		= max77705_vibrator_remove,
	.suspend	= max77705_vibrator_suspend,
	.resume		= max77705_vibrator_resume,
	.shutdown	= max77705_vibrator_shutdown,
	.driver = {
		.name	= "max77705-haptic", // max77705_vibrator
		.owner	= THIS_MODULE,
	},
};

static int __init max77705_vibrator_init(void)
{
	return platform_driver_register(&max77705_vibrator_driver);
}
module_init(max77705_vibrator_init);

static void __exit max77705_vibrator_exit(void)
{
	platform_driver_unregister(&max77705_vibrator_driver);
}
module_exit(max77705_vibrator_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("max77705 vibrator driver");
