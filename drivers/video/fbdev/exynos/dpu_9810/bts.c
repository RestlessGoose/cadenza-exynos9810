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

#include <linux/overflow.h>
#include "dpp.h"

#define PPC			2U
#define LCD_REFRESH_RATE	63U
#define MULTI_FACTOR		1024ULL
#define BUS_UTIL		75U

/* A controller owns one input stream on each of the three native ports. */
struct dpu_load {
	u32 port[BTS_DPU_MAX];
	u32 read, op;
};

struct dpu_frame_bw {
	struct dpu_load load;
	u32 width, height, fps, clock, op_clock, overlap;
	u32 windows, rotated, compressed;
	bool modern, video;
};

static DEFINE_MUTEX(dpu_bw_lock);
static unsigned int dpu_workload;
static struct dpu_frame_bw frames[MAX_DECON_CNT];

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
			     struct decon_reg_data *regs, struct dpu_frame_bw *f)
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
		if (x <= U16_MAX && y <= U16_MAX)
			f->clock = max(f->clock, dpu_bw_ceil(x * y * f->fps, 1000));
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

static void dpu_estimate(struct decon_device *decon, struct decon_reg_data *regs,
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
		    c->dst.w > DST_IMG_WIDTH_MAX || c->dst.h > DST_IMG_HEIGHT_MAX)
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
		f->load.port[port[i]] = dpu_bw_sum(f->load.port[port[i]], b->bw[i]);
		if (i == IDMA_VGF1 && d->rotation && d->src_w * d->src_h > FHD)
			f->load.op = max_t(u32, f->load.op, 400 * KHZ);
	}

	/* Sum simultaneous fetch envelopes as in DPU30. Retain the 9810
	 * overlap guard without adding either estimate a second time.
	 */
	f->load.read = max(sum, f->overlap);
	b->total_bw = f->load.read;
}

static u32 dpu_ch_bw[MAX_DECON_CNT][BTS_DPU_MAX];

void dpu_bts_calc_bw(struct decon_device *decon, struct decon_reg_data *regs)
{
	struct decon_bts *b = &decon->bts;
	struct dpu_frame_bw *f = &frames[decon->id];
	int i, ch;

	if (!b->enabled)
		return;
	mutex_lock(&dpu_bw_lock);
	dpu_estimate(decon, regs, f, dpu_workload);
	memcpy(dpu_ch_bw[decon->id], f->load.port, sizeof(f->load.port));
	b->peak = 0;
	for (ch = 0; ch < BTS_DPU_MAX; ch++) {
		u32 total = 0;

		for (i = 0; i < MAX_DECON_CNT; i++)
			total = dpu_bw_sum(total, dpu_ch_bw[i][ch]);
		b->peak = max(b->peak, total);
	}
	b->max_disp_freq = max_t(u32, f->load.op,
			(u64)b->peak * 100 / (BUS_WIDTH * BUS_UTIL) + 1);
	mutex_unlock(&dpu_bw_lock);
}

void dpu_bts_update_bw(struct decon_device *decon, struct decon_reg_data *regs,
		u32 is_after)
{
	struct bts_bw bw = { 0, };
	struct displayport_device *displayport;
	bool fixed_disp_qos = false;

	DPU_DEBUG_BTS("%s +\n", __func__);

	if (!decon->bts.enabled)
		return;

	displayport = get_displayport_drvdata();
	if (displayport && READ_ONCE(displayport->state) == DISPLAYPORT_STATE_ON) {
		videoformat cur = READ_ONCE(displayport->cur_video);

		fixed_disp_qos = supported_videos[cur].dv_timings.bt.pixelclock
			>= UHD_60HZ_PIXEL_CLOCK;
	}

	/* update peak & read bandwidth per DPU port */
	bw.peak = decon->bts.peak;
	bw.read = decon->bts.total_bw;
	DPU_DEBUG_BTS("\tpeak = %d, read = %d\n", bw.peak, bw.read);

	if (bw.read == 0)
		bw.peak = 0;

	if (is_after) { /* after DECON h/w configuration */
		if (bw.read < decon->bts.prev_total_bw ||
		    bw.peak < decon->bts.prev_peak)
			bts_update_bw(decon->bts.type, bw);

		decon->bts.prev_total_bw = bw.read;
		decon->bts.prev_peak = bw.peak;
		if (!fixed_disp_qos) {
			if (decon->bts.max_disp_freq <= decon->bts.prev_max_disp_freq)
				pm_qos_update_request(&decon->bts.disp_qos,
					decon->bts.max_disp_freq);
			decon->bts.prev_max_disp_freq = decon->bts.max_disp_freq;
		}
	} else {
		if (bw.read > decon->bts.prev_total_bw ||
		    bw.peak > decon->bts.prev_peak) {
			/* Keep each component sufficient for both frames. */
			bw.read = max(bw.read, decon->bts.prev_total_bw);
			bw.peak = max(bw.peak, decon->bts.prev_peak);
			bts_update_bw(decon->bts.type, bw);
		}

		if (!fixed_disp_qos &&
		    decon->bts.max_disp_freq > decon->bts.prev_max_disp_freq)
			pm_qos_update_request(&decon->bts.disp_qos,
					decon->bts.max_disp_freq);
	}

	DPU_DEBUG_BTS("%s -\n", __func__);
}

void dpu_bts_acquire_bw(struct decon_device *decon)
{
#if defined(CONFIG_DECON_BTS_LEGACY)
	struct displayport_device *displayport;
	u64 pixelclock;

	DPU_DEBUG_BTS("%s +\n", __func__);

	if (!decon->bts.enabled)
		return;

	if (decon->dt.out_type != DECON_OUT_DP)
		return;

	displayport = get_displayport_drvdata();
	if (!displayport)
		return;
	pixelclock = supported_videos[READ_ONCE(displayport->cur_video)].dv_timings.bt.pixelclock;

	if (pixelclock >= UHD_60HZ_PIXEL_CLOCK) {
		if (pm_qos_request_active(&decon->bts.mif_qos))
			pm_qos_update_request(&decon->bts.mif_qos, 1794 * 1000);
		else
			DPU_ERR_BTS("%s mif qos setting error\n", __func__);

		if (pm_qos_request_active(&decon->bts.int_qos))
			pm_qos_update_request(&decon->bts.int_qos, 534 * 1000);
		else
			DPU_ERR_BTS("%s int qos setting error\n", __func__);

		if (pm_qos_request_active(&decon->bts.disp_qos))
			pm_qos_update_request(&decon->bts.disp_qos, 400 * 1000);
		else
			DPU_ERR_BTS("%s int qos setting error\n", __func__);

		if (!decon->bts.scen_updated) {
			decon->bts.scen_updated = 1;
			bts_update_scen(BS_DP_DEFAULT, 1);
		}
	} else if (pixelclock > 148500000) { /* pixelclock < 533000000 ? */
		if (pm_qos_request_active(&decon->bts.mif_qos))
			pm_qos_update_request(&decon->bts.mif_qos, 1352 * 1000);
		else
			DPU_ERR_BTS("%s mif qos setting error\n", __func__);
	} /* pixelclock <= 148500000 ? */

	DPU_DEBUG_BTS("%s: decon%d, pixelclock(%u)\n", __func__, decon->id,
			pixelclock);
#endif
}

void dpu_bts_release_bw(struct decon_device *decon)
{
	struct bts_bw bw = { 0, };
	DPU_DEBUG_BTS("%s +\n", __func__);

	if (!decon->bts.enabled)
		return;

	mutex_lock(&dpu_bw_lock);
	memset(dpu_ch_bw[decon->id], 0, sizeof(dpu_ch_bw[decon->id]));
	mutex_unlock(&dpu_bw_lock);

	bts_update_bw(decon->bts.type, bw);
	decon->bts.prev_total_bw = 0;
	decon->bts.prev_peak = 0;
	decon->bts.prev_max_disp_freq = 0;
	pm_qos_update_request(&decon->bts.disp_qos, 0);

	if (decon->dt.out_type == DECON_OUT_DP) {
#if defined(CONFIG_DECON_BTS_LEGACY)
		if (pm_qos_request_active(&decon->bts.mif_qos))
			pm_qos_update_request(&decon->bts.mif_qos, 0);
		else
			DPU_ERR_BTS("%s mif qos setting error\n", __func__);

		if (pm_qos_request_active(&decon->bts.int_qos))
			pm_qos_update_request(&decon->bts.int_qos, 0);
		else
			DPU_ERR_BTS("%s int qos setting error\n", __func__);

		if (decon->bts.scen_updated) {
			decon->bts.scen_updated = 0;
			bts_update_scen(BS_DP_DEFAULT, 0);
		}
#endif
	}

	DPU_DEBUG_BTS("%s -\n", __func__);
}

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

	decon->bts.enabled = true;

	DPU_INFO_BTS("decon%d bts feature is enabled\n", decon->id);
}

void dpu_bts_deinit(struct decon_device *decon)
{
	if (!decon->bts.enabled)
		return;

	DPU_DEBUG_BTS("%s +\n", __func__);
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
