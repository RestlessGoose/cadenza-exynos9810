 /*
 * Copyright (c) 2016 Samsung Electronics Co., Ltd.
 *		http://www.samsung.com
 *
 * BTS file for Samsung EXYNOS DPU driver
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include "decon.h"

#include <soc/samsung/bts.h>
#include <media/v4l2-subdev.h>

#include <linux/debugfs.h>
#include <linux/overflow.h>
#include "dpp.h"

#define PPC			2U
#define LCD_REFRESH_RATE	63U
#define MULTI_FACTOR		1024ULL
#define BUS_UTIL		75U

/* A controller owns one input stream on each of the three native ports. */
struct dpu_load {
	u32 port[BTS_DPU_MAX];
	u32 read, op, dp;
};

struct dpu_frame_bw {
	struct dpu_load load;
	u32 width, height, fps, clock, op_clock, overlap;
	u32 windows, rotated, scaled, compressed, ppc, plane_sum;
	bool modern, video;
};

static DEFINE_MUTEX(dpu_bw_lock);
static unsigned int dpu_workload = 1;

static u32 dpu_bw_sum(u32 a, u32 b)
{
	return min_t(u64, (u64)a + b, UINT_MAX);
}

static u32 dpu_bw_ceil(u64 n, u64 d)
{
	return n ? min_t(u64, div64_u64(n - 1, d) + 1, UINT_MAX) : 0;
}

/*
 * SM-G998B Android 15 DPU30 dpu_bts_get_resol_clock: calculate the
 * current frame's budget before walking its planes. Keep the native
 * refresh guard and the 48 pixel line allowance from 9810 bts_bw_calc.
 * Command mode has no documented blanking duration on this controller.
 */
static void dpu_frame_timing(struct decon_device *decon,
			     struct decon_reg_data *regs,
			     struct dpu_frame_bw *f)
{
	struct decon_lcd *lcd = decon->lcd_info;
	bool dp = decon->dt.out_type == DECON_OUT_DP;
	u64 pixels, rate;

	f->width = lcd->xres;
	f->height = lcd->yres;
	f->video = decon->dt.psr_mode == DECON_VIDEO_MODE;
	f->fps = dp ? lcd->fps : LCD_REFRESH_RATE;
	if (f->modern && !dp)
		f->fps = max(f->fps, lcd->fps);
#ifdef CONFIG_SUPPORT_DSU
	if (f->modern && decon->dt.out_type == DECON_OUT_DSI &&
	    regs->dsu.needupdate && regs->dsu.mode != DSU_MODE_NONE &&
	    regs->dsu.mode != decon->dsu.mode && lcd->dt_lcd_mres.mres_en) {
		s64 w = (s64)regs->dsu.right - regs->dsu.left;
		s64 h = (s64)regs->dsu.bottom - regs->dsu.top;

		if (w && h && abs(w) <= DST_SIZE_WIDTH_MAX &&
		    abs(h) <= DST_SIZE_HEIGHT_MAX) {
			f->width = abs(w);
			f->height = abs(h);
		}
	}
#endif
	if (!f->width || !f->height || !f->fps ||
	    f->width > DST_SIZE_WIDTH_MAX || f->height > DST_SIZE_HEIGHT_MAX) {
		f->clock = f->op_clock = decon->bts.resol_clk;
		return;
	}

	pixels = (u64)f->width * f->height;
	rate = pixels * f->fps * 11;
	f->clock = min_t(u64, rate / 10000 + 1, UINT_MAX);
	f->op_clock = f->clock;
	if (!f->modern)
		return;

	if (f->video) {
		u64 x = (u64)f->width + lcd->hfp + lcd->hbp + lcd->hsa;
		u64 y = (u64)f->height + lcd->vfp + lcd->vbp + lcd->vsa;

		/* Meet the full raster deadline when it exceeds the guard. */
		if (x <= U16_MAX && y <= U16_MAX) {
			u32 raster = dpu_bw_ceil(x * y * f->fps, 1000);

			f->clock = max(f->clock, raster);
		}
	}
	f->op_clock = max(f->clock, dpu_bw_ceil(rate +
				480ULL * f->height * f->fps, 10000));
}

static u32 dpu_storage_bpp(struct decon_win_config *c, bool modern)
{
	/* P010 stores 4:2:0 samples in 16-bit containers, unlike S10B. */
	if (modern && (c->format == DECON_PIXEL_FORMAT_NV12M_P010 ||
		       c->format == DECON_PIXEL_FORMAT_NV21M_P010))
		return 24;
	return dpu_get_bpp(c->format);
}

/* DPU30's per-plane scaling envelope with the native PPC and DSC limits.
 * Use the source axes after rotation. AFBC has no guaranteed saving.
 */
static u32 dpu_plane_demand(struct dpu_frame_bw *f, struct bts_dpp_info *d,
			    u32 ppc)
{
	u32 sw = d->src_w, sh = d->src_h;
	u32 dw = d->dst.x2 - d->dst.x1, dh = d->dst.y2 - d->dst.y1;
	u64 area, divisor, cycles;

	if (f->modern && d->rotation)
		swap(sw, sh);
	if (f->modern) {
		area = (u64)max(sw, dw) * max(sh, dh);
		divisor = (u64)f->width * dh;
		cycles = dpu_bw_ceil(area * f->op_clock, divisor * ppc);
		f->load.op = max_t(u32, f->load.op, cycles);
		return dpu_bw_ceil(area * f->clock * d->bpp, divisor * 8);
	}

	/* Preserve fixed-point truncation for the control policy. */
	cycles = f->clock;
	if (check_mul_overflow(cycles, MULTI_FACTOR * max(sw, dw) / dw,
			       &cycles) ||
	    check_mul_overflow(cycles, MULTI_FACTOR * max(sh, dh) / dh,
			       &cycles))
		goto saturate;
	cycles /= ppc;
	if (check_mul_overflow(cycles, MULTI_FACTOR * dw / f->width, &cycles))
		goto saturate;
	cycles >>= 30;
	f->load.op = max_t(u32, f->load.op, min_t(u64, cycles, INT_MAX));
	return 0;
saturate:
	f->load.op = INT_MAX;
	return 0;
}

static u32 dpu_active_windows(struct decon_reg_data *regs)
{
	u32 mask = 0;
	int i;

	if (!regs->num_of_window)
		return 0;
	for (i = 0; i < MAX_DECON_WIN; i++)
		if (regs->dpp_config[i].state == DECON_WIN_STATE_BUFFER &&
		    (regs->win_regs[i].wincon & WIN_EN_F(i)))
			mask |= BIT(i);
	return mask;
}

static u32 dpu_active_disp_floor(const struct dpu_frame_bw *f)
{
	u32 layers = hweight32(f->windows);
	u32 port_peak = max3(f->load.port[0], f->load.port[1], f->load.port[2]);
	bool transform = f->scaled || f->rotated;

	if ((layers >= 4 && transform &&
	     (f->load.read >= 3500000 || port_peak >= 2400000)) ||
	    port_peak >= 3600000 || f->load.read >= 5400000)
		return 640 * KHZ;
	if ((layers >= 3 && transform) || layers >= 5 ||
	    port_peak >= 2800000 || f->load.read >= 4200000)
		return 534 * KHZ;
	if (layers >= 3 || transform || port_peak >= 2000000)
		return 400 * KHZ;
	return 0;
}

static void dpu_estimate(struct decon_device *decon,
			 struct decon_reg_data *regs,
			 struct dpu_frame_bw *f, bool modern)
{
	static const u8 port[] = { BTS_DPU1, BTS_DPU2, BTS_DPU1,
				   BTS_DPU2, BTS_DPU0, BTS_DPU0 };
	struct decon_bts *b = &decon->bts;
	struct bts_decon_info *info = &b->bts_info;
	u32 ppc = decon->id != 2 && decon->lcd_info->dsc_cnt == 1 ? 1 : PPC;
	u32 sum = 0;
	int i;

	memset(f, 0, sizeof(*f));
	memset(info, 0, sizeof(*info));
	f->modern = modern;
	f->ppc = ppc;
	dpu_frame_timing(decon, regs, f);
	f->windows = dpu_active_windows(regs);
	info->lcd_w = f->width;
	info->lcd_h = f->height;
	info->vclk = modern ? f->clock : b->resol_clk;
	b->resol_clk = f->clock;

	for (i = 0; i < MAX_DECON_WIN; i++) {
		struct decon_win_config *c = &regs->dpp_config[i];
		unsigned int idx = c->idma_type;
		struct bts_dpp_info *d;

		if (!(f->windows & BIT(i)) || idx >= BTS_DPP_MAX ||
		    !f->width || !c->src.w || !c->src.h ||
		    !c->dst.w || !c->dst.h ||
		    c->src.w > IMG_WIDTH_MAX || c->src.h > IMG_HEIGHT_MAX ||
		    c->dst.w > DST_IMG_WIDTH_MAX ||
		    c->dst.h > DST_IMG_HEIGHT_MAX)
			continue;
		d = &info->dpp[idx];
		if (d->used)
			continue;
		d->used = true;
		d->bpp = dpu_storage_bpp(c, modern);
		d->src_w = c->src.w;
		d->src_h = c->src.h;
		d->dst.x1 = c->dst.x;
		d->dst.x2 = d->dst.x1 + c->dst.w;
		d->dst.y1 = c->dst.y;
		d->dst.y2 = d->dst.y1 + c->dst.h;
		d->rotation = c->dpp_parm.rot > DPP_ROT_180;
		if ((d->rotation ? c->src.h : c->src.w) != c->dst.w ||
		    (d->rotation ? c->src.w : c->src.h) != c->dst.h)
			f->scaled++;
		if (c->compression)
			f->compressed++;
		if (d->rotation)
			f->rotated++;
	}

	f->overlap = bts_calc_bw(b->type, info);
	for (i = 0; i < BTS_DPP_MAX; i++) {
		struct bts_dpp_info *d = &info->dpp[i];
		u32 demand;

		b->bw[i] = 0;
		if (!d->used)
			continue;
		demand = dpu_plane_demand(f, d, ppc);
		sum = dpu_bw_sum(sum, demand);
		b->bw[i] = max(d->bw, demand);
		f->load.port[port[i]] = dpu_bw_sum(f->load.port[port[i]],
						    b->bw[i]);
		if (i == IDMA_VGF1 && d->rotation && d->src_w * d->src_h > FHD)
			f->load.op = max_t(u32, f->load.op, 400 * KHZ);
	}

	/* Sum simultaneous fetch envelopes as in DPU30. Retain the 9810
	 * overlap guard without adding either estimate a second time.
	 */
	f->plane_sum = sum;
	f->load.read = max(sum, f->overlap);
	if (f->modern && f->load.read && decon->state == DECON_STATE_ON) {
		u32 boost = dpu_active_disp_floor(f);

		f->load.op = max_t(u32, f->load.op, boost);
	}
	b->total_bw = f->load.read;
}

/*
 * Each DECON worker serializes its own frames. The mutex protects the
 * published load, including other outputs' contributions to shared ports.
 * No IRQ or DEVFREQ callback takes this mutex.
 */
struct dpu_output {
	struct decon_bts *owner;
	struct dpu_load held, before;
	struct dpu_frame_bw committed, next;
	u32 sent_dp, before_clock;
	bool pending, uncertain;
};

static struct dpu_output outputs[MAX_DECON_CNT];

static u32 dpu_dp_floor(struct decon_device *decon)
{
#if defined(CONFIG_DECON_BTS_LEGACY)
	struct displayport_device *dp;
	u64 clock;
	unsigned int index;

	if (decon->dt.out_type != DECON_OUT_DP)
		return 0;
	dp = get_displayport_drvdata();
	if (!dp)
		return 0;
	index = READ_ONCE(dp->cur_video);
	if (index >= supported_videos_pre_cnt)
		return outputs[decon->id].held.dp;
	clock = supported_videos[index].dv_timings.bt.pixelclock;
	if (clock >= UHD_60HZ_PIXEL_CLOCK)
		return 1794 * KHZ;
	if (clock > 148500000)
		return 1352 * KHZ;
#endif
	return 0;
}

static void dpu_set_dp_floor(struct dpu_output *out)
{
	struct decon_bts *b = out->owner;
	bool uhd = out->held.dp == 1794 * KHZ;

	if (out->sent_dp == out->held.dp)
		return;
	pm_qos_update_request(&b->mif_qos, out->held.dp);
	pm_qos_update_request(&b->int_qos, uhd ? 534 * KHZ : 0);
	if (b->scen_updated != uhd) {
		bts_update_scen(BS_DP_DEFAULT, uhd);
		b->scen_updated = uhd;
	}
	out->sent_dp = out->held.dp;
}

/* A departing controller must also retire its peak from static peers. */
static void dpu_publish(void)
{
	u32 peak = 0, bus;
	int i, ch;

	lockdep_assert_held(&dpu_bw_lock);
	for (ch = 0; ch < BTS_DPU_MAX; ch++) {
		u32 total = 0;

		for (i = 0; i < MAX_DECON_CNT; i++)
			total = dpu_bw_sum(total, outputs[i].held.port[ch]);
		peak = max(peak, total);
	}
	bus = (u64)peak * 100 / (BUS_WIDTH * BUS_UTIL) + 1;

	for (i = 0; i < MAX_DECON_CNT; i++) {
		struct dpu_output *out = &outputs[i];
		struct decon_bts *b = out->owner;
		struct bts_bw bw = { .read = out->held.read };
		u32 disp;

		if (!b)
			continue;
		bw.peak = bw.read ? peak : 0;
		disp = max(out->held.op, bw.read ? bus : 0U);
		if (out->held.dp == 1794 * KHZ)
			disp = max_t(u32, disp, 400 * KHZ);
		disp = min_t(u32, disp, INT_MAX);

		/* Keep DP's dedicated floors separate from DSI composition. */
		if (out->held.dp > out->sent_dp)
			dpu_set_dp_floor(out);
		if (bw.read != b->prev_total_bw || bw.peak != b->prev_peak)
			bts_update_bw(b->type, bw);
		if (disp != b->prev_max_disp_freq)
			pm_qos_update_request(&b->disp_qos, disp);
		if (out->held.dp < out->sent_dp)
			dpu_set_dp_floor(out);

		b->peak = b->prev_peak = bw.peak;
		b->prev_total_bw = bw.read;
		b->max_disp_freq = b->prev_max_disp_freq = disp;
	}
}

void dpu_bts_calc_bw(struct decon_device *decon, struct decon_reg_data *regs)
{
	struct dpu_output *out = &outputs[decon->id];
	struct dpu_frame_bw *f = &out->next;

	mutex_lock(&dpu_bw_lock);
	if (out->owner == &decon->bts) {
		out->before_clock = decon->bts.resol_clk;
		dpu_estimate(decon, regs, f, dpu_workload);
		f->load.dp = dpu_dp_floor(decon);
		out->pending = true;
	}
	mutex_unlock(&dpu_bw_lock);
}

void dpu_bts_update_bw(struct decon_device *decon, struct decon_reg_data *regs,
		       enum dpu_bw_stage stage)
{
	struct dpu_output *out = &outputs[decon->id];
	struct dpu_frame_bw *f = &out->next;
	struct dpu_load *held = &out->held;
	int i;

	mutex_lock(&dpu_bw_lock);
	if (out->owner != &decon->bts || !out->pending)
		goto done;

	switch (stage) {
	case DPU_BW_PREPARE:
		out->before = *held;
		held->read = max(held->read, f->load.read);
		held->op = max(held->op, f->load.op);
		held->dp = max(held->dp, f->load.dp);
		for (i = 0; i < BTS_DPU_MAX; i++)
			held->port[i] = max(held->port[i], f->load.port[i]);
		break;
	case DPU_BW_CANCEL:
		/* Programming never started. Keep the old frame. */
		*held = out->before;
		decon->bts.resol_clk = out->before_clock;
		decon->bts.total_bw = held->read;
		out->pending = false;
		break;
	case DPU_BW_HOLD:
		/* Unknown latch state. Keep both until a good frame or stop. */
		out->uncertain = true;
		out->pending = false;
		break;
	case DPU_BW_COMPLETE:
		/* A failed DPP or duplicate channel can disable a window. */
		if (f->windows != dpu_active_windows(regs)) {
			u32 dp = f->load.dp;

			dpu_estimate(decon, regs, f, f->modern);
			f->load.dp = dp;
		}
		*held = f->load;
		out->committed = *f;
		out->uncertain = false;
		out->pending = false;
		break;
	}
	dpu_publish();
done:
	mutex_unlock(&dpu_bw_lock);
}

void dpu_bts_acquire_bw(struct decon_device *decon)
{
	struct dpu_output *out = &outputs[decon->id];

	if (decon->dt.out_type != DECON_OUT_DP)
		return;
	mutex_lock(&dpu_bw_lock);
	if (out->owner == &decon->bts) {
		out->held.dp = dpu_dp_floor(decon);
		dpu_publish();
	}
	mutex_unlock(&dpu_bw_lock);
}

static void dpu_drop_locked(struct decon_device *decon)
{
	struct dpu_output *out = &outputs[decon->id];

	memset(&out->held, 0, sizeof(out->held));
	memset(&out->committed, 0, sizeof(out->committed));
	out->pending = false;
	out->uncertain = false;
	decon->bts.total_bw = 0;
	dpu_publish();
}

void dpu_bts_release_bw(struct decon_device *decon)
{
	mutex_lock(&dpu_bw_lock);
	if (outputs[decon->id].owner == &decon->bts)
		dpu_drop_locked(decon);
	mutex_unlock(&dpu_bw_lock);
}

/* Latch the policy once at calculation. Never rewrite a live frame. */
static int dpu_policy_get(void *unused, u64 *value)
{
	mutex_lock(&dpu_bw_lock);
	*value = dpu_workload;
	mutex_unlock(&dpu_bw_lock);
	return 0;
}

static int dpu_policy_set(void *unused, u64 value)
{
	if (value > 1)
		return -EINVAL;
	mutex_lock(&dpu_bw_lock);
	dpu_workload = value;
	mutex_unlock(&dpu_bw_lock);
	return 0;
}

DEFINE_SIMPLE_ATTRIBUTE(dpu_policy_fops, dpu_policy_get, dpu_policy_set,
			"%llu\n");

static int dpu_bandwidth_show(struct seq_file *s, void *unused)
{
	int i;

	mutex_lock(&dpu_bw_lock);
	seq_printf(s, "selected=%u bus_util_pct=%u clock_margin_pct=10 line_pixels=48\n",
		   dpu_workload, BUS_UTIL);
	for (i = 0; i < MAX_DECON_CNT; i++) {
		struct dpu_output *out = &outputs[i];
		const struct dpu_frame_bw *f = &out->committed;
		struct decon_bts *b = out->owner;

		if (!b)
			continue;
		seq_printf(s, "decon=%d committed=%u pending=%u uncertain=%u video=%u res=%ux%u budget_fps=%u layers=%u rotated=%u scaled=%u compressed=%u\n",
			   i, f->modern, out->pending, out->uncertain, f->video,
			   f->width, f->height, f->fps, hweight32(f->windows),
			   f->rotated, f->scaled, f->compressed);
		seq_printf(s, "clock_khz=%u op_clock_khz=%u op_khz=%u ppc=%u envelope_KBps=%u overlap_KBps=%u read_KBps=%u ports_KBps=%u,%u,%u\n",
			   f->clock, f->op_clock, f->load.op, f->ppc,
			   f->plane_sum, f->overlap,
			   f->load.read, f->load.port[0], f->load.port[1],
			   f->load.port[2]);
		seq_printf(s, "sent_read_KBps=%u sent_peak_KBps=%u disp_khz=%u dp_mif_khz=%u dp_int_khz=%u\n",
			   b->prev_total_bw, b->prev_peak,
			   b->prev_max_disp_freq, out->sent_dp,
			   b->scen_updated ? 534 * KHZ : 0);
	}
	mutex_unlock(&dpu_bw_lock);
	return 0;
}

static int dpu_bandwidth_open(struct inode *inode, struct file *file)
{
	return single_open(file, dpu_bandwidth_show, NULL);
}

static const struct file_operations dpu_bandwidth_fops = {
	.open = dpu_bandwidth_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

void dpu_bts_init(struct decon_device *decon)
{
	DPU_DEBUG_BTS("%s +\n", __func__);

	decon->bts.enabled = false;

	if (!IS_ENABLED(CONFIG_EXYNOS9810_BTS)) {
		DPU_ERR_BTS("decon%d bts feature is disabled\n", decon->id);
		return;
	}

	if (decon->id == 1)
		decon->bts.type = BTS_BW_DECON1;
	else if (decon->id == 2)
		decon->bts.type = BTS_BW_DECON2;
	else
		decon->bts.type = BTS_BW_DECON0;

	DPU_DEBUG_BTS("BTS_BW_TYPE(%d) -\n", decon->bts.type);

	if (decon->dt.out_type == DECON_OUT_DP) {
		/*
		* Decon2-DP : various resolutions are available
		* therefore, set max resolution clock at init phase to avoid underrun
		*/
		decon->bts.resol_clk = (u32)((u64)4096 * 2160 * 60 * 11
				/ 10 / 1000 + 1);
	} else {
		/*
		 * Resol clock(KHZ) = lcd width x lcd height x 63(refresh rate) x
		 *               1.1(10% margin) /
		 *		1000(for KHZ) + 1(for raising to a unit)
		 */
		decon->bts.resol_clk = (u32)((u64)decon->lcd_info->xres *
				(u64)decon->lcd_info->yres *
				LCD_REFRESH_RATE * 11 / 10 / 1000 + 1);
	}
	DPU_DEBUG_BTS("[Init: D%d] resol clock = %d Khz\n",
		decon->id, decon->bts.resol_clk);

	pm_qos_add_request(&decon->bts.mif_qos, PM_QOS_BUS_THROUGHPUT, 0);
	pm_qos_add_request(&decon->bts.int_qos, PM_QOS_DEVICE_THROUGHPUT, 0);
	pm_qos_add_request(&decon->bts.disp_qos, PM_QOS_DISPLAY_THROUGHPUT, 0);
	decon->bts.scen_updated = 0;

	mutex_lock(&dpu_bw_lock);
	outputs[decon->id].owner = &decon->bts;
	decon->bts.enabled = true;
	mutex_unlock(&dpu_bw_lock);

	if (!decon->id && !IS_ERR_OR_NULL(decon->d.debug_root)) {
		debugfs_create_file("workload", 0600, decon->d.debug_root,
				    NULL, &dpu_policy_fops);
		debugfs_create_file("bandwidth", 0440, decon->d.debug_root,
				    NULL, &dpu_bandwidth_fops);
	}

	DPU_INFO_BTS("decon%d bts feature is enabled\n", decon->id);
}

void dpu_bts_deinit(struct decon_device *decon)
{
	struct dpu_output *out = &outputs[decon->id];

	mutex_lock(&dpu_bw_lock);
	if (out->owner != &decon->bts) {
		mutex_unlock(&dpu_bw_lock);
		return;
	}
	dpu_drop_locked(decon);
	out->owner = NULL;
	decon->bts.enabled = false;
	mutex_unlock(&dpu_bw_lock);

	pm_qos_remove_request(&decon->bts.disp_qos);
	pm_qos_remove_request(&decon->bts.int_qos);
	pm_qos_remove_request(&decon->bts.mif_qos);
	DPU_DEBUG_BTS("%s -\n", __func__);
}

struct decon_bts_ops decon_bts_control = {
	.bts_init		= dpu_bts_init,
	.bts_calc_bw		= dpu_bts_calc_bw,
	.bts_update_bw		= dpu_bts_update_bw,
	.bts_acquire_bw		= dpu_bts_acquire_bw,
	.bts_release_bw		= dpu_bts_release_bw,
	.bts_deinit		= dpu_bts_deinit,
};
