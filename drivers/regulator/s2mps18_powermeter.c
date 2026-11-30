/*
 * s2mps18.c
 *
 * Copyright (c) 2015 Samsung Electronics Co., Ltd
 *              http://www.samsung.com
 *
 *  This program is free software; you can redistribute  it and/or modify it
 *  under  the terms of  the GNU General  Public License as published by the
 *  Free Software Foundation;  either version 2 of the  License, or (at your
 *  option) any later version.
 *
 */

#include <linux/err.h>
#include <linux/slab.h>
#include <linux/mfd/samsung/s2mps18.h>
#include <linux/mfd/samsung/s2mps18-private.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>

#define CURRENT_METER		1
#define POWER_METER 		2
#define RAWCURRENT_METER 	3
#define HIGH_ACC_CURRENT_METER	4
#define SYNC_MODE	1
#define ASYNC_MODE	2

#define ADC_CHANNELS		S2MPS18_MAX_ADC_CHANNEL
/* Samsung's high-accuracy CTRL1 setting differs by bit 6. */
#define ADC_CURRENT_12BIT	BIT(6)
#define ADC_BANK_MASK		(ADC_PGEN_MASK | ADC_PTR_MASK)

struct adc_sample {
	u64 timestamp_ns;
	u8 sync_mode;
	u8 current_bits;
	u8 rail[ADC_CHANNELS];
	u16 current_raw[ADC_CHANNELS];
	u16 power_raw[ADC_CHANNELS];
};

static struct adc_info {
	struct i2c_client *i2c;
	struct mutex adc_lock;
	u8 adc_mode;
	u8 adc_sync_mode;
	u8 adc_reg[ADC_CHANNELS];
	u8 adc_ctrl1;
	bool map_valid;
	bool suspended;
	bool resume_enabled;
	bool restore_pending;
	u8 restore_ctrl;
	u8 restore_mask;
	struct adc_sample cache;
} *adc_meter;

static struct device *s2mps18_adc_dev;
static struct class *s2mps18_adc_class;

static const unsigned int current_buck_coeffs[14] = {CURRENT_BS, CURRENT_BT, CURRENT_BS,
	CURRENT_BS, CURRENT_BD, CURRENT_BD, CURRENT_BS, CURRENT_BS, CURRENT_BS, CURRENT_BS,
	CURRENT_BS, CURRENT_BS, CURRENT_BV, CURRENT_BS};

static const unsigned int current_ldo_coeffs[45] = {CURRENT_L450, CURRENT_L450, CURRENT_L450,
	CURRENT_L600, CURRENT_L300, CURRENT_L450, CURRENT_L300, CURRENT_L150, CURRENT_L150,
	CURRENT_L300, CURRENT_L150, CURRENT_L300, CURRENT_L150, CURRENT_L150, CURRENT_L150,
	CURRENT_L150, CURRENT_L150, CURRENT_L150, CURRENT_L150, CURRENT_L150, CURRENT_L150,
	CURRENT_L150, CURRENT_L300, CURRENT_L450, CURRENT_L600, CURRENT_L300, CURRENT_L150,
	CURRENT_L150, CURRENT_L300, CURRENT_L600, CURRENT_L800, CURRENT_L300, CURRENT_L450,
	CURRENT_L600, CURRENT_L150, CURRENT_L300, CURRENT_L300, CURRENT_L150, CURRENT_L300,
	CURRENT_L150, CURRENT_L450, CURRENT_L300, CURRENT_L450, CURRENT_L150, CURRENT_L300};

static const unsigned int power_buck_coeffs[14] = {POWER_CMS, POWER_CMT, POWER_CMS,
	POWER_CMS, POWER_CMD, POWER_CMD, POWER_CMS, POWER_CMS, POWER_CMS, POWER_CMS, POWER_CMS,
	POWER_CMS, POWER_VM, POWER_CMS};

static const unsigned int power_ldo_coeffs[45] = {POWER_N450H, POWER_P450HL, POWER_P450HL,
	POWER_N600HL, POWER_P300HL, POWER_N450DVS, POWER_N300DVS, POWER_N150HL, POWER_P150HL,
	POWER_N300DVS, POWER_N150DVS, POWER_N300H, POWER_P150HL, POWER_P150HL, POWER_N150HL,
	POWER_N150HL, POWER_N150HL, POWER_N150HL, POWER_P150HL, POWER_P150HL, POWER_P150HL,
	POWER_N150HL, POWER_P300HL, POWER_N450H, POWER_N600HL, POWER_P300HL, POWER_P150HL,
	POWER_P150HL, POWER_N300DVS, POWER_N600HL, POWER_P800L, POWER_P300HL, POWER_P450HL,
	POWER_N600HL, POWER_P150HL, POWER_P300HL, POWER_P300HL, POWER_P150HL, POWER_N300H,
	POWER_P150HL, POWER_P450HL, POWER_P300HL, POWER_P450HL, POWER_P150HL, POWER_P300HL};

static const unsigned int current_12bit_buck_coeffs[14] = {HIGH_ACC_CURRENT_BS, HIGH_ACC_CURRENT_BT,
	HIGH_ACC_CURRENT_BS, HIGH_ACC_CURRENT_BS, HIGH_ACC_CURRENT_BD, HIGH_ACC_CURRENT_BD,
	HIGH_ACC_CURRENT_BS, HIGH_ACC_CURRENT_BS, HIGH_ACC_CURRENT_BS, HIGH_ACC_CURRENT_BS,
	HIGH_ACC_CURRENT_BS, HIGH_ACC_CURRENT_BS, HIGH_ACC_CURRENT_BV, HIGH_ACC_CURRENT_BS};

static const unsigned int current_12bit_ldo_coeffs[45] = {HIGH_ACC_CURRENT_L450, HIGH_ACC_CURRENT_L450,
	HIGH_ACC_CURRENT_L450, HIGH_ACC_CURRENT_L600, HIGH_ACC_CURRENT_L300, HIGH_ACC_CURRENT_L450,
	HIGH_ACC_CURRENT_L300, HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L300,
	HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L300, HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L150,
	HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L150,
	HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L150,
	HIGH_ACC_CURRENT_L300, HIGH_ACC_CURRENT_L450, HIGH_ACC_CURRENT_L600, HIGH_ACC_CURRENT_L300,
	HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L300, HIGH_ACC_CURRENT_L600,
	HIGH_ACC_CURRENT_L800, HIGH_ACC_CURRENT_L300, HIGH_ACC_CURRENT_L450, HIGH_ACC_CURRENT_L600,
	HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L300, HIGH_ACC_CURRENT_L300, HIGH_ACC_CURRENT_L150,
	HIGH_ACC_CURRENT_L300, HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L450, HIGH_ACC_CURRENT_L300,
	HIGH_ACC_CURRENT_L450, HIGH_ACC_CURRENT_L150, HIGH_ACC_CURRENT_L300};

static bool adc_valid_rail(unsigned int rail)
{
	return (rail >= S2MPS18_BUCK_START && rail <= S2MPS18_BUCK_END) ||
	       (rail >= S2MPS18_LDO_START && rail <= S2MPS18_LDO_END);
}

static unsigned int adc_current_ua(const struct adc_sample *sample, int ch)
{
	unsigned int rail = sample->rail[ch];
	bool wide = sample->current_bits == 12;
	const unsigned int *coeff;

	if (rail >= S2MPS18_LDO_START) {
		coeff = wide ? current_12bit_ldo_coeffs : current_ldo_coeffs;
		rail -= S2MPS18_LDO_START;
	} else {
		coeff = wide ? current_12bit_buck_coeffs : current_buck_coeffs;
		rail -= S2MPS18_BUCK_START;
	}
	return sample->current_raw[ch] * coeff[rail];
}

static unsigned int adc_power_uw(const struct adc_sample *sample, int ch)
{
	unsigned int rail = sample->rail[ch];
	unsigned int coeff;

	if (rail >= S2MPS18_LDO_START)
		coeff = power_ldo_coeffs[rail - S2MPS18_LDO_START];
	else
		coeff = power_buck_coeffs[rail - S2MPS18_BUCK_START];
	return sample->power_raw[ch] * coeff / 10;
}

/* ACPM can return a positive firmware error code. */
static int adc_read_reg(struct i2c_client *i2c, u8 reg, u8 *val)
{
	int ret = s2mps18_read_reg(i2c, reg, val);

	return ret > 0 ? -EIO : ret;
}

static int adc_write_reg(struct i2c_client *i2c, u8 reg, u8 val)
{
	int ret = s2mps18_write_reg(i2c, reg, val);

	return ret > 0 ? -EIO : ret;
}

static int adc_update_reg(struct i2c_client *i2c, u8 reg, u8 val, u8 mask)
{
	int ret = s2mps18_update_reg(i2c, reg, val, mask);

	return ret > 0 ? -EIO : ret;
}

static int adc_restore_ctrl(void)
{
	int ret;

	if (!adc_meter->restore_pending)
		return 0;

	ret = adc_update_reg(adc_meter->i2c, S2MPS18_REG_ADC_CTRL3,
				adc_meter->restore_ctrl, adc_meter->restore_mask);
	if (!ret)
		adc_meter->restore_pending = false;
	return ret;
}

static int adc_read_byte(u8 bank, u8 ptr, u8 *value)
{
	struct i2c_client *i2c = adc_meter->i2c;
	int ret;

	ret = adc_update_reg(i2c, S2MPS18_REG_ADC_CTRL3,
				bank | ptr, ADC_BANK_MASK);
	if (ret)
		return ret;
	return adc_read_reg(i2c, S2MPS18_REG_ADC_DATA, value);
}

static int adc_read_code(u8 bank, int ch, int bits, u16 *value)
{
	u8 lo, hi = 0;
	int ptr = bits == 8 ? ch : 2 * ch;
	int ret;

	ret = adc_read_byte(bank, ptr, &lo);
	if (ret)
		return ret;
	if (bits != 8) {
		ret = adc_read_byte(bank, ptr + 1, &hi);
		if (ret)
			return ret;
	}
	*value = ((hi << 8) | lo) & (BIT(bits) - 1);
	return 0;
}

/* adc_lock covers the latch, both banks and the channel map. */
static int adc_collect(struct adc_sample *sample, int first, int end, bool power)
{
	struct i2c_client *i2c = adc_meter->i2c;
	u8 ctrl, ctrl1;
	int ch, ret, restore;

	if (adc_meter->suspended)
		return -EAGAIN;
	if (!adc_meter->map_valid)
		return -EIO;
	ret = adc_restore_ctrl();
	if (ret)
		return ret;
	ret = adc_read_reg(i2c, S2MPS18_REG_ADC_CTRL3, &ctrl);
	if (ret)
		return ret;
	if (!(ctrl & ADC_EN_MASK) || (ctrl & ADC_PGEN_MASK) == CHANNELSET_MODE)
		return -ENODATA;
	ret = adc_read_reg(i2c, S2MPS18_REG_ADC_CTRL1, &ctrl1);
	if (ret)
		return ret;

	sample->current_bits = ctrl1 & ADC_CURRENT_12BIT ? 12 : 8;
	sample->sync_mode = adc_meter->adc_sync_mode;
	memcpy(sample->rail, adc_meter->adc_reg, sizeof(sample->rail));
	if (sample->sync_mode == ASYNC_MODE) {
		ret = adc_update_reg(i2c, S2MPS18_REG_ADC_CTRL2,
					ADC_ASYNCRD_MASK, ADC_ASYNCRD_MASK);
		if (ret)
			return ret;
		usleep_range(2000, 2100);
	}
	sample->timestamp_ns = ktime_get_ns();

	adc_meter->restore_ctrl = ctrl;
	adc_meter->restore_mask = ADC_BANK_MASK;
	adc_meter->restore_pending = true;
	for (ch = first; ch < end; ch++) {
		ret = adc_read_code(CURRENT_MODE, ch, sample->current_bits,
				    &sample->current_raw[ch]);
		if (ret)
			goto restore_bank;
	}
	if (power) {
		for (ch = first; ch < end; ch++) {
			ret = adc_read_code(POWER_MODE, ch, 16, &sample->power_raw[ch]);
			if (ret)
				break;
		}
	}

restore_bank:
	restore = adc_restore_ctrl();
	return ret ? ret : restore;
}

#ifdef CONFIG_EXYNOS_OCP
int s2mps18_read_buck2_current(struct i2c_client *i2c, unsigned int *ua)
{
	struct adc_sample sample;
	int ch, ret = -ENODATA;

	if (!adc_meter || adc_meter->i2c != i2c)
		return -ENODEV;

	mutex_lock(&adc_meter->adc_lock);
	for (ch = 0; ch < ADC_CHANNELS; ch++) {
		if (adc_meter->adc_reg[ch] != 2)
			continue;
		ret = adc_collect(&sample, ch, ch + 1, false);
		if (!ret)
			*ua = adc_current_ua(&sample, ch);
		break;
	}
	mutex_unlock(&adc_meter->adc_lock);
	return ret;
}
#endif

#ifdef CONFIG_SEC_PM_DEBUG
void s2mps18_print_adc_val_power(void) { }
#endif

static ssize_t adc_format_all(char *buf, const struct adc_sample *sample,
			      bool power)
{
	int ch, len = 0;

	for (ch = 0; ch < ADC_CHANNELS; ch++)
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 "CH%d[%x]:%u %s (%u)%s", ch, sample->rail[ch],
				 power ? adc_power_uw(sample, ch) : adc_current_ua(sample, ch),
				 power ? "uW" : "uA",
				 power ? sample->power_raw[ch] : sample->current_raw[ch],
				 ch == 3 || ch == ADC_CHANNELS - 1 ? "\n" : ", ");
	return len;
}

static ssize_t adc_cached_show(char *buf, bool power)
{
	ssize_t len;

	mutex_lock(&adc_meter->adc_lock);
	len = adc_meter->map_valid ? adc_format_all(buf, &adc_meter->cache, power) : -EIO;
	mutex_unlock(&adc_meter->adc_lock);
	return len;
}

static ssize_t adc_val_power_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return adc_cached_show(buf, true);
}

static ssize_t adc_val_current_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return adc_cached_show(buf, false);
}

static ssize_t adc_val_all_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct adc_sample sample;
	ssize_t ret;

	mutex_lock(&adc_meter->adc_lock);
	ret = adc_collect(&sample, 0, ADC_CHANNELS, true);
	if (!ret) {
		adc_meter->cache = sample;
		ret = adc_format_all(buf, &sample, adc_meter->adc_mode == POWER_METER);
	}
	mutex_unlock(&adc_meter->adc_lock);
	return ret;
}

static ssize_t snapshot_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct adc_sample sample;
	int ch, len, ret;

	mutex_lock(&adc_meter->adc_lock);
	ret = adc_collect(&sample, 0, ADC_CHANNELS, true);
	mutex_unlock(&adc_meter->adc_lock);
	if (ret)
		return ret;

	len = scnprintf(buf, PAGE_SIZE,
			"monotonic_ns=%llu sync_mode=%u current_bits=%u\n",
			sample.timestamp_ns, sample.sync_mode, sample.current_bits);
	for (ch = 0; ch < ADC_CHANNELS; ch++)
		len += scnprintf(buf + len, PAGE_SIZE - len,
				"ch=%d id=0x%02x current_raw=%u current_ua=%u current_full_scale=%u "
				"power_raw=%u power_uw=%u power_full_scale=%u\n",
				ch, sample.rail[ch], sample.current_raw[ch],
				adc_current_ua(&sample, ch),
				sample.current_raw[ch] == BIT(sample.current_bits) - 1,
				sample.power_raw[ch], adc_power_uw(&sample, ch),
				sample.power_raw[ch] == U16_MAX);
	return len;
}

static int adc_get_ctrl(u8 *ctrl)
{
	int ret;

	mutex_lock(&adc_meter->adc_lock);
	ret = adc_meter->suspended ? -EAGAIN : adc_restore_ctrl();
	if (!ret)
		ret = adc_read_reg(adc_meter->i2c, S2MPS18_REG_ADC_CTRL3, ctrl);
	mutex_unlock(&adc_meter->adc_lock);
	return ret;
}

static ssize_t adc_en_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	u8 ctrl;
	int ret = adc_get_ctrl(&ctrl);

	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "ADC %s (%x)\n",
			 ctrl & ADC_EN_MASK ? "enable" : "disable", ctrl);
}

static ssize_t adc_en_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	int ret;
	u8 val;

	if (kstrtou8(buf, 16, &val))
		return -EINVAL;

	mutex_lock(&adc_meter->adc_lock);
	ret = adc_meter->suspended ? -EAGAIN : adc_restore_ctrl();
	if (!ret)
		ret = adc_update_reg(adc_meter->i2c, S2MPS18_REG_ADC_CTRL3,
				     val == 1 ? ADC_EN_MASK : 0, ADC_EN_MASK);
	mutex_unlock(&adc_meter->adc_lock);
	return ret ? ret : count;
}

static ssize_t adc_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	u8 ctrl;
	int ret = adc_get_ctrl(&ctrl);

	if (ret)
		return ret;
	ctrl &= ADC_PGEN_MASK;
	switch (ctrl) {
	case CURRENT_MODE:
		return scnprintf(buf, PAGE_SIZE, "CURRENT MODE (%d)\n", CURRENT_METER);
	case POWER_MODE:
		return scnprintf(buf, PAGE_SIZE, "POWER MODE (%d)\n", POWER_METER);
	case RAWCURRENT_MODE:
		return scnprintf(buf, PAGE_SIZE, "RAW CURRENT MODE (%x)\n", RAWCURRENT_METER);
	default:
		return scnprintf(buf, PAGE_SIZE, "error (%x)\n", ctrl);
	}
}

static ssize_t adc_mode_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	int ret;
	u8 mode, bank = CURRENT_MODE;

	if (kstrtou8(buf, 16, &mode))
		return -EINVAL;
	if (mode == POWER_METER)
		bank = POWER_MODE;
	else if (mode == RAWCURRENT_METER)
		bank = RAWCURRENT_MODE;

	mutex_lock(&adc_meter->adc_lock);
	ret = adc_meter->suspended ? -EAGAIN : adc_restore_ctrl();
	if (!ret)
		ret = adc_update_reg(adc_meter->i2c, S2MPS18_REG_ADC_CTRL3,
				     ADC_EN_MASK | bank, ADC_EN_MASK | ADC_PGEN_MASK);
	if (!ret && mode >= CURRENT_METER && mode <= RAWCURRENT_METER)
		adc_meter->adc_mode = mode;
	mutex_unlock(&adc_meter->adc_lock);
	return ret ? ret : count;
}

static ssize_t adc_sync_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{

	switch (READ_ONCE(adc_meter->adc_sync_mode)) {
	case SYNC_MODE:
		return snprintf(buf, PAGE_SIZE, "SYNC_MODE (%d)\n", SYNC_MODE);
	case ASYNC_MODE:
		return snprintf(buf, PAGE_SIZE, "ASYNC_MODE (%d)\n", ASYNC_MODE);
	default:
		return snprintf(buf, PAGE_SIZE, "error (%x)\n", adc_meter->adc_sync_mode);
	}
}

static ssize_t adc_sync_mode_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	int ret;
	u8 temp;

	ret = kstrtou8(buf, 16, &temp);
	if (ret)
		return -EINVAL;

	mutex_lock(&adc_meter->adc_lock);
	switch (temp) {
	case SYNC_MODE:
		adc_meter->adc_sync_mode = 1;
		break;
	case ASYNC_MODE:
		adc_meter->adc_sync_mode = 2;
		break;
	default:
		adc_meter->adc_sync_mode = 1;
		break;
	}
	mutex_unlock(&adc_meter->adc_lock);
	return count;
}

static ssize_t adc_val_show(char *buf, int ch)
{
	struct adc_sample sample;
	ssize_t ret;

	mutex_lock(&adc_meter->adc_lock);
	ret = adc_collect(&sample, ch, ch + 1, true);
	if (!ret) {
		struct adc_sample *cache = &adc_meter->cache;
		bool power = adc_meter->adc_mode == POWER_METER;

		if (cache->current_bits != sample.current_bits)
			memset(cache->current_raw, 0, sizeof(cache->current_raw));
		cache->current_bits = sample.current_bits;
		cache->rail[ch] = sample.rail[ch];
		cache->current_raw[ch] = sample.current_raw[ch];
		cache->power_raw[ch] = sample.power_raw[ch];
		ret = scnprintf(buf, PAGE_SIZE, "%u %s\n",
				power ? adc_power_uw(&sample, ch) : adc_current_ua(&sample, ch),
				power ? "uW" : "uA");
	}
	mutex_unlock(&adc_meter->adc_lock);
	return ret;
}

static ssize_t adc_val_0_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return adc_val_show(buf, 0);
}

static ssize_t adc_val_1_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return adc_val_show(buf, 1);
}

static ssize_t adc_val_2_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return adc_val_show(buf, 2);
}

static ssize_t adc_val_3_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return adc_val_show(buf, 3);
}

static ssize_t adc_val_4_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return adc_val_show(buf, 4);
}

static ssize_t adc_val_5_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return adc_val_show(buf, 5);
}

static ssize_t adc_val_6_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return adc_val_show(buf, 6);
}

static ssize_t adc_val_7_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return adc_val_show(buf, 7);
}

static ssize_t adc_reg_0_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "0x%2x\n", adc_meter->adc_reg[0]);
}

static ssize_t adc_reg_1_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "0x%2x\n", adc_meter->adc_reg[1]);
}

static ssize_t adc_reg_2_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "0x%2x\n", adc_meter->adc_reg[2]);
}

static ssize_t adc_reg_3_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "0x%2x\n", adc_meter->adc_reg[3]);
}

static ssize_t adc_reg_4_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "0x%2x\n", adc_meter->adc_reg[4]);
}

static ssize_t adc_reg_5_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "0x%2x\n", adc_meter->adc_reg[5]);
}

static ssize_t adc_reg_6_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "0x%2x\n", adc_meter->adc_reg[6]);
}

static ssize_t adc_reg_7_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "0x%2x\n", adc_meter->adc_reg[7]);
}

static int adc_program_map(const u8 *map, u8 state)
{
	struct i2c_client *i2c = adc_meter->i2c;
	int ch, ret, restore;

	ret = adc_update_reg(i2c, S2MPS18_REG_ADC_CTRL3, CHANNELSET_MODE,
				 ADC_EN_MASK | ADC_BANK_MASK);
	if (ret)
		goto restore_ctrl;
	for (ch = 0; ch < ADC_CHANNELS; ch++) {
		ret = adc_update_reg(i2c, S2MPS18_REG_ADC_CTRL3, ch, ADC_PTR_MASK);
		if (ret)
			break;
		ret = adc_write_reg(i2c, S2MPS18_REG_ADC_DATA, map[ch]);
		if (ret)
			break;
	}

restore_ctrl:
	adc_meter->restore_ctrl = state;
	adc_meter->restore_mask = ADC_EN_MASK | ADC_BANK_MASK;
	adc_meter->restore_pending = true;
	restore = adc_restore_ctrl();
	return ret ? ret : restore;
}

static ssize_t adc_reg_store(const char *buf, size_t count, int ch)
{
	u8 rail, ctrl, map[ADC_CHANNELS];
	int ret;

	if (kstrtou8(buf, 16, &rail) || !adc_valid_rail(rail))
		return -EINVAL;

	mutex_lock(&adc_meter->adc_lock);
	ret = adc_meter->suspended ? -EAGAIN : adc_restore_ctrl();
	if (ret)
		goto unlock;
	ret = adc_read_reg(adc_meter->i2c, S2MPS18_REG_ADC_CTRL3, &ctrl);
	if (ret)
		goto unlock;

	memcpy(map, adc_meter->adc_reg, sizeof(map));
	map[ch] = rail;
	ret = adc_program_map(map, ctrl);
	if (ret) {
		adc_meter->map_valid = !adc_program_map(adc_meter->adc_reg, ctrl);
	} else {
		memcpy(adc_meter->adc_reg, map, sizeof(map));
		adc_meter->map_valid = true;
	}

	/* Cached codes must never be labelled with a previous channel map. */
	memset(&adc_meter->cache, 0, sizeof(adc_meter->cache));
	memcpy(adc_meter->cache.rail, adc_meter->adc_reg, sizeof(map));
	adc_meter->cache.current_bits = 8;
unlock:
	mutex_unlock(&adc_meter->adc_lock);
	return ret ? ret : count;
}

static ssize_t adc_reg_0_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	return adc_reg_store(buf, count, 0);
}

static ssize_t adc_reg_1_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	return adc_reg_store(buf, count, 1);
}

static ssize_t adc_reg_2_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	return adc_reg_store(buf, count, 2);
}

static ssize_t adc_reg_3_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	return adc_reg_store(buf, count, 3);
}

static ssize_t adc_reg_4_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	return adc_reg_store(buf, count, 4);
}

static ssize_t adc_reg_5_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	return adc_reg_store(buf, count, 5);
}

static ssize_t adc_reg_6_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	return adc_reg_store(buf, count, 6);
}

static ssize_t adc_reg_7_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	return adc_reg_store(buf, count, 7);
}

static ssize_t adc_ctrl1_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "0x%2x\n", READ_ONCE(adc_meter->adc_ctrl1));
}

static ssize_t adc_ctrl1_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	int ret, restore;
	u8 val, ctrl;

	if (kstrtou8(buf, 16, &val))
		return -EINVAL;

	mutex_lock(&adc_meter->adc_lock);
	ret = adc_meter->suspended ? -EAGAIN : adc_restore_ctrl();
	if (ret)
		goto unlock;
	ret = adc_read_reg(adc_meter->i2c, S2MPS18_REG_ADC_CTRL3, &ctrl);
	if (ret)
		goto unlock;

	val = (adc_meter->adc_ctrl1 & 0xf0) | (val & SMPNUM_MASK);
	ret = adc_update_reg(adc_meter->i2c, S2MPS18_REG_ADC_CTRL3, 0, ADC_EN_MASK);
	if (!ret) {
		ret = adc_write_reg(adc_meter->i2c, S2MPS18_REG_ADC_CTRL1, val);
		if (!ret)
			adc_meter->adc_ctrl1 = val;
	}
	adc_meter->restore_ctrl = ret ? ctrl : ADC_EN_MASK;
	adc_meter->restore_mask = ADC_EN_MASK;
	adc_meter->restore_pending = true;
	restore = adc_restore_ctrl();
	if (!ret)
		ret = restore;
unlock:
	mutex_unlock(&adc_meter->adc_lock);
	return ret ? ret : count;
}

static DEVICE_ATTR_RO(snapshot);
static DEVICE_ATTR(adc_val_all, 0444, adc_val_all_show, NULL);
static DEVICE_ATTR(power_val_all, 0444, adc_val_power_show, NULL);
static DEVICE_ATTR(current_val_all, 0444, adc_val_current_show, NULL);
static DEVICE_ATTR(adc_en, 0644, adc_en_show, adc_en_store);
static DEVICE_ATTR(adc_mode, 0644, adc_mode_show, adc_mode_store);
static DEVICE_ATTR(adc_sync_mode, 0644, adc_sync_mode_show, adc_sync_mode_store);
static DEVICE_ATTR(adc_val_0, 0444, adc_val_0_show, NULL);
static DEVICE_ATTR(adc_val_1, 0444, adc_val_1_show, NULL);
static DEVICE_ATTR(adc_val_2, 0444, adc_val_2_show, NULL);
static DEVICE_ATTR(adc_val_3, 0444, adc_val_3_show, NULL);
static DEVICE_ATTR(adc_val_4, 0444, adc_val_4_show, NULL);
static DEVICE_ATTR(adc_val_5, 0444, adc_val_5_show, NULL);
static DEVICE_ATTR(adc_val_6, 0444, adc_val_6_show, NULL);
static DEVICE_ATTR(adc_val_7, 0444, adc_val_7_show, NULL);
static DEVICE_ATTR(adc_reg_0, 0644, adc_reg_0_show, adc_reg_0_store);
static DEVICE_ATTR(adc_reg_1, 0644, adc_reg_1_show, adc_reg_1_store);
static DEVICE_ATTR(adc_reg_2, 0644, adc_reg_2_show, adc_reg_2_store);
static DEVICE_ATTR(adc_reg_3, 0644, adc_reg_3_show, adc_reg_3_store);
static DEVICE_ATTR(adc_reg_4, 0644, adc_reg_4_show, adc_reg_4_store);
static DEVICE_ATTR(adc_reg_5, 0644, adc_reg_5_show, adc_reg_5_store);
static DEVICE_ATTR(adc_reg_6, 0644, adc_reg_6_show, adc_reg_6_store);
static DEVICE_ATTR(adc_reg_7, 0644, adc_reg_7_show, adc_reg_7_store);
static DEVICE_ATTR(adc_ctrl1, 0644, adc_ctrl1_show, adc_ctrl1_store);

static struct attribute *adc_attrs[] = {
	&dev_attr_snapshot.attr,
	&dev_attr_adc_en.attr,
	&dev_attr_adc_mode.attr,
	&dev_attr_adc_sync_mode.attr,
	&dev_attr_adc_val_all.attr,
	&dev_attr_power_val_all.attr,
	&dev_attr_current_val_all.attr,
	&dev_attr_adc_val_0.attr, &dev_attr_adc_val_1.attr,
	&dev_attr_adc_val_2.attr, &dev_attr_adc_val_3.attr,
	&dev_attr_adc_val_4.attr, &dev_attr_adc_val_5.attr,
	&dev_attr_adc_val_6.attr, &dev_attr_adc_val_7.attr,
	&dev_attr_adc_reg_0.attr, &dev_attr_adc_reg_1.attr,
	&dev_attr_adc_reg_2.attr, &dev_attr_adc_reg_3.attr,
	&dev_attr_adc_reg_4.attr, &dev_attr_adc_reg_5.attr,
	&dev_attr_adc_reg_6.attr, &dev_attr_adc_reg_7.attr,
	&dev_attr_adc_ctrl1.attr,
	NULL,
};
ATTRIBUTE_GROUPS(adc);

static void adc_parse_map(struct s2mps18_dev *pmic)
{
	static const u8 defaults[ADC_CHANNELS] = { 1, 2, 3, 4, 5, 6, 8, 14 };
	const char *prop = "samsung,adc-channel-map";
	struct device_node *np = pmic->dev->of_node;
	u32 map[ADC_CHANNELS];
	int i, j;

	memcpy(adc_meter->adc_reg, defaults, sizeof(defaults));
	if (!np || !of_find_property(np, prop, NULL))
		return;

	/* An explicit map lists one regulator ID for each of the eight slots. */
	if (of_property_count_u32_elems(np, prop) != ADC_CHANNELS ||
	    of_property_read_u32_array(np, prop, map, ADC_CHANNELS))
		goto invalid;
	for (i = 0; i < ADC_CHANNELS; i++) {
		if (!adc_valid_rail(map[i]))
			goto invalid;
		for (j = 0; j < i; j++)
			if (map[j] == map[i])
				goto invalid;
	}
	for (i = 0; i < ADC_CHANNELS; i++)
		adc_meter->adc_reg[i] = map[i];
	dev_info(pmic->dev, "ADC channel map: %*ph\n", ADC_CHANNELS, adc_meter->adc_reg);
	return;

invalid:
	dev_warn(pmic->dev, "invalid %s, using legacy ADC channels\n", prop);
}

void s2mps18_powermeter_init(struct s2mps18_dev *pmic)
{
	u8 ctrl;
	int ret;

	if (adc_meter)
		return;
	adc_meter = kzalloc(sizeof(*adc_meter), GFP_KERNEL);
	if (!adc_meter)
		return;

	adc_meter->i2c = pmic->pmic;
	adc_meter->adc_mode = pmic->adc_mode;
	adc_meter->adc_sync_mode = pmic->adc_sync_mode;
	mutex_init(&adc_meter->adc_lock);
	adc_parse_map(pmic);
	memcpy(adc_meter->cache.rail, adc_meter->adc_reg, sizeof(adc_meter->adc_reg));
	adc_meter->cache.current_bits = 8;

	switch (adc_meter->adc_mode) {
	case CURRENT_METER:
		adc_meter->adc_ctrl1 = 0xA0;
		ctrl = ADC_EN_MASK | CURRENT_MODE;
		break;
	case POWER_METER:
		adc_meter->adc_ctrl1 = 0xA8;
		ctrl = ADC_EN_MASK | POWER_MODE;
		break;
	case HIGH_ACC_CURRENT_METER:
		adc_meter->adc_ctrl1 = 0xE0;
		ctrl = ADC_EN_MASK | CURRENT_MODE;
		break;
	default:
		adc_meter->adc_ctrl1 = 0xA0;
		ctrl = CURRENT_MODE;
		break;
	}

	/* Preserve the vendor sample count and revision settings. */
	if (adc_meter->adc_sync_mode == ASYNC_MODE)
		adc_meter->adc_ctrl1 = 0xAB;
	if (pmic->pmic_rev == 0x00)
		adc_meter->adc_ctrl1 |= 0x10;
	adc_meter->adc_ctrl1 &= ~BIT(7);

	ret = adc_write_reg(pmic->pmic, S2MPS18_REG_ADC_CTRL1, adc_meter->adc_ctrl1);
	if (ret)
		goto disable;
	ret = adc_program_map(adc_meter->adc_reg, ctrl | (ADC_CHANNELS - 1));
	if (ret)
		goto disable;
	adc_meter->map_valid = true;

	s2mps18_adc_class = class_create(THIS_MODULE, "adc_meter");
	if (IS_ERR(s2mps18_adc_class)) {
		ret = PTR_ERR(s2mps18_adc_class);
		goto disable;
	}
	s2mps18_adc_dev = device_create_with_groups(s2mps18_adc_class, NULL, 0,
						   NULL, adc_groups, "s2mps18_adc");
	if (IS_ERR(s2mps18_adc_dev)) {
		ret = PTR_ERR(s2mps18_adc_dev);
		class_destroy(s2mps18_adc_class);
		goto disable;
	}
	return;

disable:
	adc_update_reg(pmic->pmic, S2MPS18_REG_ADC_CTRL3, 0, ADC_EN_MASK);
	kfree(adc_meter);
	adc_meter = NULL;
	dev_warn(pmic->dev, "failed to initialize ADC telemetry: %d\n", ret);
}

void s2mps18_powermeter_deinit(struct s2mps18_dev *pmic)
{
	if (!adc_meter || adc_meter->i2c != pmic->pmic)
		return;

	device_unregister(s2mps18_adc_dev);
	class_destroy(s2mps18_adc_class);
	adc_update_reg(pmic->pmic, S2MPS18_REG_ADC_CTRL3, 0, ADC_EN_MASK);
	kfree(adc_meter);
	adc_meter = NULL;
}

#ifdef CONFIG_PM
int s2mps18_powermeter_suspend(struct s2mps18_dev *pmic)
{
	u8 ctrl;
	int ret;

	if (!adc_meter || adc_meter->i2c != pmic->pmic)
		return 0;

	mutex_lock(&adc_meter->adc_lock);
	if (adc_meter->suspended) {
		ret = 0;
		goto unlock;
	}
	ret = adc_restore_ctrl();
	if (ret)
		goto unlock;
	ret = adc_read_reg(pmic->pmic, S2MPS18_REG_ADC_CTRL3, &ctrl);
	if (ret)
		goto unlock;
	adc_meter->resume_enabled = ctrl & ADC_EN_MASK;
	if (adc_meter->resume_enabled) {
		ret = adc_update_reg(pmic->pmic, S2MPS18_REG_ADC_CTRL3, 0,
					 ADC_EN_MASK);
		if (ret) {
			adc_meter->restore_ctrl = ctrl;
			adc_meter->restore_mask = ADC_EN_MASK;
			adc_meter->restore_pending = true;
			adc_restore_ctrl();
			goto unlock;
		}
	}
	adc_meter->suspended = true;

unlock:
	mutex_unlock(&adc_meter->adc_lock);
	return ret;
}

int s2mps18_powermeter_resume(struct s2mps18_dev *pmic)
{
	int ret = 0;

	if (!adc_meter || adc_meter->i2c != pmic->pmic)
		return 0;

	mutex_lock(&adc_meter->adc_lock);
	if (adc_meter->suspended && adc_meter->resume_enabled)
		ret = adc_update_reg(pmic->pmic, S2MPS18_REG_ADC_CTRL3,
					 ADC_EN_MASK, ADC_EN_MASK);
	if (!ret)
		adc_meter->suspended = false;
	mutex_unlock(&adc_meter->adc_lock);
	return ret;
}
#endif
