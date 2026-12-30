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

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/string.h>
#include <soc/samsung/cal-if.h>

#include <gpexbe_devicetree.h>

#include <gpexbe_clock.h>
#include <gpex_utils.h>
#include <gpex_debug.h>

#define GPEX_OC_CARRIER_FREQ	598000U
#define GPEX_OC_STEP_UV		6250U
#define GPEX_OC_VOLT_MIN_UV	450000U
#define GPEX_OC_VOLT_MAX_UV	950000U

static const unsigned int gpex_oc_whitelist[] = { 682500U, 650000U, 611000U };

struct _clock_backend_info {
	int boot_clock;
	int max_clock_limit;
};

struct _clock_oc_state {
	bool enabled;
	unsigned int carrier_freq;
	unsigned int saved_carrier_volt;
	unsigned int active_carrier_volt;
	unsigned int freqs[ARRAY_SIZE(gpex_oc_whitelist)];
	unsigned int volts[ARRAY_SIZE(gpex_oc_whitelist)];
	unsigned int active_rate;
};

static struct _clock_backend_info pm_info;
static struct _clock_oc_state oc_state;
static unsigned int cal_id;

static int gpexbe_clock_find_oc_idx(unsigned int rate)
{
	int i;

	if (!oc_state.enabled)
		return -1;

	for (i = 0; i < ARRAY_SIZE(oc_state.freqs); i++) {
		if (oc_state.freqs[i] == rate)
			return i;
	}

	return -1;
}

static void gpexbe_clock_oc_init(void)
{
	struct dvfs_rate_volt rate_volt[48];
	unsigned int top_f[3] = { 0 };
	unsigned int top_v[3] = { 0 };
	int level_num, i, j, found = 0;
	unsigned int df, dv;

	memset(&oc_state, 0, sizeof(oc_state));

	if (pm_info.max_clock_limit != GPEX_OC_CARRIER_FREQ)
		return;

	level_num = cal_dfs_get_lv_num(cal_id);
	if (level_num <= 0 || level_num > ARRAY_SIZE(rate_volt))
		return;

	if (cal_dfs_get_rate_asv_table(cal_id, rate_volt) < level_num)
		return;

	for (i = 0; i < level_num && found < 3; i++) {
		unsigned int f = (unsigned int)rate_volt[i].rate;
		unsigned int v = rate_volt[i].volt;

		if (!f || !v)
			continue;
		if (!found || f < top_f[found - 1]) {
			top_f[found] = f;
			top_v[found] = v;
			found++;
		}
	}

	if (found < 3 || top_f[0] != GPEX_OC_CARRIER_FREQ ||
	    top_v[0] < GPEX_OC_VOLT_MIN_UV || top_v[0] > GPEX_OC_VOLT_MAX_UV)
		return;

	df = top_f[0] - top_f[2];
	dv = (top_v[0] > top_v[2]) ? (top_v[0] - top_v[2]) : 0;

	for (j = 0; j < ARRAY_SIZE(gpex_oc_whitelist); j++) {
		unsigned int extra = (unsigned int)div_u64(
			(u64)dv * (gpex_oc_whitelist[j] - top_f[0]), df);
		unsigned int v = roundup(top_v[0] + extra, GPEX_OC_STEP_UV);

		v = clamp_t(unsigned int, v, GPEX_OC_VOLT_MIN_UV, GPEX_OC_VOLT_MAX_UV);
		oc_state.freqs[j] = gpex_oc_whitelist[j];
		oc_state.volts[j] = v;
	}

	oc_state.carrier_freq = top_f[0];
	oc_state.saved_carrier_volt = top_v[0];
	oc_state.active_carrier_volt = top_v[0];
	oc_state.enabled = true;
}

static int gpexbe_clock_patch_carrier(unsigned int volt)
{
	int applied;

	if (oc_state.active_carrier_volt == volt)
		return 0;

	applied = fvmap_patch(cal_id, oc_state.carrier_freq, volt);
	if (applied < 0)
		return applied;

	oc_state.active_carrier_volt = (unsigned int)applied;
	return 0;
}

bool gpexbe_clock_is_oc_freq(unsigned int rate)
{
	return gpexbe_clock_find_oc_idx(rate) >= 0;
}

int gpexbe_clock_get_oc_voltage(unsigned int rate, unsigned int *volt)
{
	int idx = gpexbe_clock_find_oc_idx(rate);

	if (idx < 0 || !volt)
		return -ENOENT;

	*volt = oc_state.volts[idx];
	return 0;
}

int gpexbe_clock_get_oc_max_freq(void)
{
	if (oc_state.enabled)
		return (int)oc_state.freqs[0];

	return pm_info.max_clock_limit;
}

int gpexbe_clock_get_level_num(void)
{
	return cal_dfs_get_lv_num(cal_id);
}

int gpexbe_clock_get_rate_asv_table(struct freq_volt *fv_array, int level_num)
{
	int i;
	int ret;
	struct dvfs_rate_volt rate_volt[48];

	if (level_num <= 0 || level_num > ARRAY_SIZE(rate_volt))
		return -EINVAL;

	ret = cal_dfs_get_rate_asv_table(cal_id, rate_volt);
	if (ret < level_num)
		return -EINVAL;

	for (i = 0; i < level_num; i++) {
		fv_array[i].freq = rate_volt[i].rate;
		fv_array[i].volt = rate_volt[i].volt;
	}

	return ret;
}

int gpexbe_clock_set_opp_voltage(unsigned int rate, unsigned int volt)
{
	unsigned int rounded;
	int oc_idx, applied;

	if (!cal_id)
		return -ENODEV;

	if (volt < GPEX_OC_VOLT_MIN_UV || volt > GPEX_OC_VOLT_MAX_UV)
		return -ERANGE;

	rounded = clamp_t(unsigned int, roundup(volt, GPEX_OC_STEP_UV),
			  GPEX_OC_VOLT_MIN_UV, GPEX_OC_VOLT_MAX_UV);

	oc_idx = gpexbe_clock_find_oc_idx(rate);
	if (oc_idx >= 0) {
		if (oc_state.active_rate == rate &&
		    oc_state.active_carrier_volt != rounded) {
			applied = fvmap_patch(cal_id, oc_state.carrier_freq, rounded);
			if (applied < 0)
				return applied;
			oc_state.active_carrier_volt = (unsigned int)applied;
			rounded = (unsigned int)applied;
		}
		oc_state.volts[oc_idx] = rounded;
		return (int)rounded;
	}

	if (oc_state.enabled && rate == oc_state.carrier_freq) {
		if (oc_state.active_rate != 0) {
			oc_state.saved_carrier_volt = rounded;
			return (int)rounded;
		}
		applied = fvmap_patch(cal_id, rate, rounded);
		if (applied > 0) {
			oc_state.saved_carrier_volt = (unsigned int)applied;
			oc_state.active_carrier_volt = (unsigned int)applied;
		}
		return applied;
	}

	return fvmap_patch(cal_id, rate, volt);
}

int gpexbe_clock_get_boot_freq(void)
{
	return pm_info.boot_clock;
}

int gpexbe_clock_get_max_freq(void)
{
	return pm_info.max_clock_limit;
}

static int gpexbe_clock_apply_oc_rate(int clk, int oc_idx)
{
	unsigned int target = (unsigned int)clk;
	unsigned int oc_volt = oc_state.volts[oc_idx];
	bool stepping_down_oc = oc_state.active_rate > target;
	int ret;

	if (stepping_down_oc) {
		ret = cal_g3d_set_pll_rate(target);
		if (ret)
			goto rollback;

		ret = gpexbe_clock_patch_carrier(oc_volt);
		if (ret)
			goto rollback;

		ret = cal_dfs_set_rate(cal_id, oc_state.carrier_freq);
		if (ret)
			goto rollback;

		if (cal_g3d_get_pll_rate() != target) {
			ret = cal_g3d_set_pll_rate(target);
			if (ret)
				goto rollback;
		}

		oc_state.active_rate = target;
		return 0;
	}

	ret = gpexbe_clock_patch_carrier(oc_volt);
	if (ret)
		return ret;

	ret = cal_dfs_set_rate(cal_id, oc_state.carrier_freq);
	if (ret) {
		if (!oc_state.active_rate)
			gpexbe_clock_patch_carrier(oc_state.saved_carrier_volt);
		return ret;
	}

	if (oc_state.active_rate != target || cal_g3d_get_pll_rate() != target) {
		ret = cal_g3d_set_pll_rate(target);
		if (ret)
			goto rollback;
	}

	oc_state.active_rate = target;
	return 0;

rollback:
	cal_g3d_set_pll_rate(oc_state.carrier_freq);
	gpexbe_clock_patch_carrier(oc_state.saved_carrier_volt);
	oc_state.active_rate = 0;
	cal_dfs_set_rate(cal_id, oc_state.carrier_freq);
	return ret;
}

int gpexbe_clock_set_rate(int clk)
{
	int oc_idx;
	int ret = 0;

	gpex_debug_new_record(HIST_CLOCK);
	gpex_debug_record_prev_data(HIST_CLOCK, gpexbe_clock_get_rate());

	oc_idx = gpexbe_clock_find_oc_idx((unsigned int)clk);
	if (oc_idx >= 0) {
		ret = gpexbe_clock_apply_oc_rate(clk, oc_idx);
	} else if (oc_state.active_rate != 0) {
		ret = cal_g3d_set_pll_rate(oc_state.carrier_freq);
		if (ret)
			pr_warn_ratelimited("GPU OC exit PLL restore failed: %d\n", ret);
		gpexbe_clock_patch_carrier(oc_state.saved_carrier_volt);
		oc_state.active_rate = 0;
		ret = cal_dfs_set_rate(cal_id, clk);
	} else {
		ret = cal_dfs_set_rate(cal_id, clk);
	}

	gpex_debug_record_time(HIST_CLOCK);
	gpex_debug_record_code(HIST_CLOCK, ret);
	gpex_debug_record_new_data(HIST_CLOCK, clk);

	if (ret)
		gpex_debug_incr_error_cnt(HIST_CLOCK);

	return ret;
}

int gpexbe_clock_exit_oc_locked(void)
{
	if (!oc_state.enabled || !oc_state.active_rate)
		return 0;

	return gpexbe_clock_set_rate((int)oc_state.carrier_freq);
}

int gpexbe_clock_get_rate(void)
{
	if (oc_state.active_rate != 0)
		return (int)cal_g3d_get_pll_rate();

	return cal_dfs_get_rate(cal_id);
}

int gpexbe_clock_init(void)
{
	cal_id = gpexbe_devicetree_get_int(g3d_cmu_cal_id);

	if (!cal_id) {
		/* TODO: print error cal id not found */
		return -1;
	}

	pm_info.boot_clock = cal_dfs_get_boot_freq(cal_id);
	pm_info.max_clock_limit = (int)cal_dfs_get_max_freq(cal_id);
	gpexbe_clock_oc_init();

	gpex_utils_get_exynos_context()->pm_info = &pm_info;

	return 0;
}

void gpexbe_clock_term(void)
{
	cal_id = 0;
	pm_info.boot_clock = 0;
	pm_info.max_clock_limit = 0;
	memset(&oc_state, 0, sizeof(oc_state));
}
