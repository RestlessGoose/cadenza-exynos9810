#include "../pmucal_common.h"
#include "../pmucal_cpu.h"
#include "../pmucal_local.h"
#include "../pmucal_rae.h"
#include "../pmucal_system.h"
#include "../pmucal_powermode.h"

#include "flexpmu_cal_cpu_exynos9810.h"
#include "flexpmu_cal_local_exynos9810.h"
#include "flexpmu_cal_p2vmap_exynos9810.h"
#include "flexpmu_cal_system_exynos9810.h"
#include "flexpmu_cal_powermode_exynos9810.h"
#include "flexpmu_cal_define_exynos9810.h"

#include "../pmucal_cp.h"
#include "pmucal_cp_exynos9810.h"

#include "cmucal-node.c"
#include "cmucal-qch.c"
#include "cmucal-sfr.c"
#include "cmucal-vclk.c"
#include "cmucal-vclklut.c"

#include "clkout_exynos9810.c"
#include "acpm_dvfs_exynos9810.h"
#include "asv_exynos9810.h"

#include "../ra.h"

#if defined(CONFIG_SEC_DEBUG)
#include <soc/samsung/exynos-pm.h>
#endif

void __iomem *cmu_base;

#define PLL_CON0_PLL_MMC	(0x100)
#define PLL_CON1_PLL_MMC	(0x104)
#define PLL_CON2_PLL_MMC	(0x108)
#define PLL_CON3_PLL_MMC	(0x10c)

#define PLL_ENABLE_SHIFT	(31)

#define MANUAL_MODE		(0x2)

#define MFR_MASK		(0xff)
#define MRR_MASK		(0x3f)
#define MFR_SHIFT		(16)
#define MRR_SHIFT		(24)
#define SSCG_EN			(16)

static int cmu_stable_done(void __iomem *cmu,
			unsigned char shift,
			unsigned int done,
			int usec)
{
	unsigned int result;

	do {
		result = get_bit(cmu, shift);

		if (result == done)
			return 0;
		udelay(1);
	} while (--usec > 0);

	return -EVCLKTIMEOUT;
}

int pll_mmc_enable(int enable)
{
	unsigned int reg;
	unsigned int cmu_mode;
	int ret;

	if (!cmu_base) {
		pr_err("%s: cmu_base cmuioremap failed\n", __func__);
		return -1;
	}

	cmu_mode = readl(cmu_base + PLL_CON2_PLL_MMC);
	writel(MANUAL_MODE, cmu_base + PLL_CON2_PLL_MMC);

	reg = readl(cmu_base + PLL_CON0_PLL_MMC);

	if (!enable) {
		reg &= ~(PLL_MUX_SEL);
		writel(reg, cmu_base + PLL_CON0_PLL_MMC);

		ret = cmu_stable_done(cmu_base + PLL_CON0_PLL_MMC, PLL_MUX_BUSY_SHIFT, 0, 100);

		if (ret)
			pr_err("pll mux change time out, \'PLL_MMC\'\n");
	}

	if (enable)
		reg |= 1 << PLL_ENABLE_SHIFT;
	else
		reg &= ~(1 << PLL_ENABLE_SHIFT);

	writel(reg, cmu_base + PLL_CON0_PLL_MMC);

	if (enable) {
		ret = cmu_stable_done(cmu_base + PLL_CON0_PLL_MMC, PLL_STABLE_SHIFT, 1, 100);
		if (ret)
			pr_err("pll time out, \'PLL_MMC\' %d\n", enable);

		reg |= PLL_MUX_SEL;
		writel(reg, cmu_base + PLL_CON0_PLL_MMC);

		ret = cmu_stable_done(cmu_base + PLL_CON0_PLL_MMC, PLL_MUX_BUSY_SHIFT, 0, 100);
		if (ret)
			pr_err("pll mux change time out, \'PLL_MMC\'\n");
	}

	writel(cmu_mode, cmu_base + PLL_CON2_PLL_MMC);

	return ret;
}

int cal_pll_mmc_check(void)
{
       unsigned int reg;
       bool ret = false;

       reg = readl(cmu_base + PLL_CON1_PLL_MMC);

       if (reg & (1 << SSCG_EN))
               ret = true;

       return ret;
}

int cal_pll_mmc_set_ssc(unsigned int mfr, unsigned int mrr, unsigned int ssc_on)
{
	unsigned int reg;
	int ret = 0;

	ret = pll_mmc_enable(0);
	if (ret) {
		pr_err("%s: pll_mmc_disable failed\n", __func__);
		return ret;
	}

	reg = readl(cmu_base + PLL_CON3_PLL_MMC);
	reg &= ~((MFR_MASK << MFR_SHIFT) | (MRR_MASK << MRR_SHIFT));

	if (ssc_on)
		reg |= ((mfr & MFR_MASK) << MFR_SHIFT) | ((mrr & MRR_MASK) << MRR_SHIFT);

	writel(reg, cmu_base + PLL_CON3_PLL_MMC);

	reg = readl(cmu_base + PLL_CON1_PLL_MMC);

	if (ssc_on)
		reg |= 1 << SSCG_EN;
	else
		reg &= ~(1 << SSCG_EN);

	writel(reg, cmu_base + PLL_CON1_PLL_MMC);
	ret = pll_mmc_enable(1);
	if (ret)
		pr_err("%s: pll_mmc_enable failed\n", __func__);

	return ret;
}

static int exynos9810_g3d_find_pll_table(struct cmucal_clk *pll_clk,
					 unsigned long rate_khz,
					 struct cmucal_pll_table *out)
{
	struct cmucal_pll *pll = to_pll_clk(pll_clk);
	unsigned int fin;
	int i, ret;

	for (i = 0; i < pll->rate_count; i++) {
		if (pll->rate_table[i].rate / 1000 == rate_khz) {
			*out = pll->rate_table[i];
			return out->pdiv > 0 ? 0 : -EINVAL;
		}
	}

	if (IS_FIXED_RATE(pll_clk->pid))
		fin = ra_get_value(pll_clk->pid);
	else
		fin = FIN_HZ_26M;

	ret = pll_find_table(pll, out, fin, rate_khz);
	if (ret)
		return ret;

	if (out->rate / 1000 != rate_khz || !out->pdiv)
		return -EINVAL;

	return 0;
}

int cal_g3d_set_pll_rate(unsigned long rate_khz)
{
	struct cmucal_clk *pll_clk;
	struct cmucal_pll *pll;
	struct cmucal_pll_table table;
	unsigned int gate_was_on, sw_mux_was_on, orig_busd_div;
	unsigned int orig_lock, orig_con0, reg, pms_mask;
	int ret = 0;

	pll_clk = cmucal_get_node(PLL_G3D);
	if (!pll_clk || !pll_clk->pll_con0 || !pll_clk->lock)
		return -ENODEV;

	pll = to_pll_clk(pll_clk);
	ret = exynos9810_g3d_find_pll_table(pll_clk, rate_khz, &table);
	if (ret)
		return ret;

	if (ra_get_value(DIV_CLK_G3D_BUSP) < 3) {
		ret = ra_set_value(DIV_CLK_G3D_BUSP, 3);
		if (ret)
			return ret;
	}

	gate_was_on = ra_get_value(GATE_CLKCMU_G3D_SWITCH);
	sw_mux_was_on = ra_get_value(MUX_CLKCMU_G3D_SWITCH_USER);
	orig_busd_div = ra_get_value(DIV_CLK_G3D_BUSD);

	if (!gate_was_on) {
		ret = ra_set_value(GATE_CLKCMU_G3D_SWITCH, 1);
		if (ret)
			return ret;
	}

	if (!sw_mux_was_on) {
		ret = ra_set_value(MUX_CLKCMU_G3D_SWITCH_USER, 1);
		if (ret)
			goto out_restore_gate;
	}

	/* Keep GPU core <= 400 MHz when switching onto 800 MHz CLKCMU_G3D_SWITCH. */
	if (orig_busd_div < 1) {
		ret = ra_set_value(DIV_CLK_G3D_BUSD, 1);
		if (ret)
			goto out_restore_sw_mux;
	}

	ret = ra_set_value(MUX_CLK_G3D_BUSD, 1);
	if (ret)
		goto out_restore_busd_div;

	orig_lock = readl(pll_clk->lock);
	orig_con0 = readl(pll_clk->pll_con0);
	pms_mask = get_mask(pll->m_width, pll->m_shift) |
		   get_mask(pll->p_width, pll->p_shift) |
		   get_mask(pll->s_width, pll->s_shift);

	reg = orig_con0 & ~PLL_MUX_SEL;
	writel(reg, pll_clk->pll_con0);
	ret = cmu_stable_done(pll_clk->pll_con0, PLL_MUX_BUSY_SHIFT, 0, 100);
	if (ret)
		pr_err("%s: PLL_G3D mux bypass timeout\n", __func__);

	reg &= ~(1U << pll_clk->e_shift);
	writel(reg, pll_clk->pll_con0);

	writel(table.pdiv * (pll->lock_time ? pll->lock_time : 150),
	       pll_clk->lock);

	reg = (reg & ~(pms_mask | PLL_MUX_SEL)) |
	      (table.mdiv << pll->m_shift) |
	      (table.pdiv << pll->p_shift) |
	      (table.sdiv << pll->s_shift) |
	      (1U << pll_clk->e_shift);
	writel(reg, pll_clk->pll_con0);

	ret = cmu_stable_done(pll_clk->pll_con0, pll_clk->s_shift, 1, 200);
	if (ret) {
		pr_err("%s: PLL_G3D lock timeout at %lu kHz, restoring\n",
		       __func__, rate_khz);
		reg &= ~(1U << pll_clk->e_shift);
		writel(reg, pll_clk->pll_con0);
		writel(orig_lock, pll_clk->lock);
		writel((orig_con0 & ~PLL_MUX_SEL) | (1U << pll_clk->e_shift),
		       pll_clk->pll_con0);
		if (cmu_stable_done(pll_clk->pll_con0, pll_clk->s_shift, 1, 200))
			pr_err("%s: PLL_G3D restore lock timeout\n", __func__);
		writel(orig_con0, pll_clk->pll_con0);
		cmu_stable_done(pll_clk->pll_con0, PLL_MUX_BUSY_SHIFT, 0, 100);
		ret = -ETIMEDOUT;
		goto out_restore_busd_mux;
	}

	reg |= PLL_MUX_SEL;
	writel(reg, pll_clk->pll_con0);
	ret = cmu_stable_done(pll_clk->pll_con0, PLL_MUX_BUSY_SHIFT, 0, 100);
	if (ret)
		pr_err("%s: PLL_G3D mux restore timeout\n", __func__);

out_restore_busd_mux:
	if (ra_set_value(MUX_CLK_G3D_BUSD, 0))
		pr_err("%s: MUX_CLK_G3D_BUSD restore timeout\n", __func__);
out_restore_busd_div:
	if (orig_busd_div < 1)
		ra_set_value(DIV_CLK_G3D_BUSD, orig_busd_div);
out_restore_sw_mux:
	if (!sw_mux_was_on)
		ra_set_value(MUX_CLKCMU_G3D_SWITCH_USER, 0);
out_restore_gate:
	if (!gate_was_on)
		ra_set_value(GATE_CLKCMU_G3D_SWITCH, 0);

	return ret;
}
EXPORT_SYMBOL_GPL(cal_g3d_set_pll_rate);

unsigned long cal_g3d_get_pll_rate(void)
{
	unsigned int hz = ra_get_value(PLL_G3D);

	return hz ? hz / 1000 : 0;
}
EXPORT_SYMBOL_GPL(cal_g3d_get_pll_rate);

void exynos9810_cal_data_init(void)
{
	pr_info("%s: cal data init\n", __func__);

	/* cpu inform sfr initialize */
	pmucal_sys_powermode[SYS_SICD] = CPU_INFORM_SICD;
	pmucal_sys_powermode[SYS_SLEEP] = CPU_INFORM_SLEEP;
	pmucal_sys_powermode[SYS_SLEEP_USBL2] = CPU_INFORM_SLEEP_USBL2;

	cpu_inform_c2 = CPU_INFORM_C2;
	cpu_inform_cpd = CPU_INFORM_CPD;

	cmu_base = ioremap(0x1a240000, SZ_4K);
	if (!cmu_base)
		pr_err("%s: cmu_base cmuioremap failed\n", __func__);
}

void (*cal_data_init)(void) = exynos9810_cal_data_init;

#if defined(CONFIG_SEC_DEBUG)
int asv_ids_information(enum ids_info id)
{
	int res;

	switch (id) {
	case tg:
		res = asv_get_table_ver();
		break;
	case lg:
		res = asv_get_grp(dvfs_cpucl0);
		break;
	case bg:
		res = asv_get_grp(dvfs_cpucl1);
		break;
	case g3dg:
		res = asv_get_grp(dvfs_g3d);
		break;
	case mifg:
		res = asv_get_grp(dvfs_mif);
		break;
	case bids:
		res = asv_get_ids_info(dvfs_cpucl1);
		break;
	case gids:
		res = asv_get_ids_info(dvfs_g3d);
		break;
	default:
		res = 0;
		break;
	};
	return res;
}
#endif

#if defined(CONFIG_SEC_PM_DEBUG) && defined(CONFIG_DEBUG_FS)
#include <linux/debugfs.h>
#include "../fvmap_asv.h"

#define ASV_SUMMARY_SZ	(dvfs_cp - dvfs_mif + 1)

static int asv_summary_show(struct seq_file *s, void *d)
{
	unsigned int i;
	const char *label[ASV_SUMMARY_SZ] = { "MIF", "INT", "CL0", "CL1", "G3D",
		"INTCAM", "FSYS", "CAM", "DISP", "AUD", "IVA", "SCORE", "CP" };

	seq_printf(s, "Table ver: %d\n", asv_get_table_ver());
	seq_printf(s, "CAL selector: %u\n", asv_table_ver);

	for (i = 0; i < ASV_SUMMARY_SZ ; i++)
		seq_printf(s, "%s: %d\n", label[i], asv_get_grp(dvfs_mif + i));

	return 0;
}

static int asv_summary_open(struct inode *inode, struct file *file)
{
	return single_open(file, asv_summary_show, inode->i_private);
}

const static struct file_operations asv_summary_fops = {
	.open		= asv_summary_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static int __init cal_data_late_init(void)
{
	debugfs_create_file("asv_summary", 0444, NULL, NULL, &asv_summary_fops);

	return 0;
}

late_initcall(cal_data_late_init);
#endif /* CONFIG_SEC_PM_DEBUG && CONFIG_DEBUG_FS */
