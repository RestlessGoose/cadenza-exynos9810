#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/io.h>
#include <linux/debugfs.h>
#include <linux/uaccess.h>
#include <linux/kobject.h>
#include <soc/samsung/cal-if.h>

#include "fvmap.h"
#include "cmucal.h"
#include "vclk.h"
#include "ra.h"

#define FVMAP_SIZE		(SZ_8K)
#define STEP_UV			(6250)

void *fvmap_base;
void __iomem *sram_fvmap_base;

static int init_margin_table[MAX_MARGIN_ID];
static int volt_offset_percent = 0;
#if defined(CONFIG_SAMSUNG_VST_CAL)
static int volt_vst_cal;
int volt_vst_cal_bdata;
EXPORT_SYMBOL(volt_vst_cal_bdata);
#endif
static int percent_margin_table[MAX_MARGIN_ID];

static int __init get_mif_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_MIF] = volt;

	return 0;
}
early_param("mif", get_mif_volt);

static int __init get_int_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_INT] = volt;

	return 0;
}
early_param("int", get_int_volt);

static int __init get_big_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_BIG] = volt;

	return 0;
}
early_param("big", get_big_volt);

static int __init get_lit_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_LIT] = volt;

	return 0;
}
early_param("lit", get_lit_volt);

static int __init get_g3d_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_G3D] = volt;

	return 0;
}
early_param("g3d", get_g3d_volt);

static int __init get_intcam_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_INTCAM] = volt;

	return 0;
}
early_param("intcam", get_intcam_volt);

static int __init get_cam_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_CAM] = volt;

	return 0;
}
early_param("cam", get_cam_volt);

static int __init get_disp_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_DISP] = volt;

	return 0;
}
early_param("disp", get_disp_volt);

static int __init get_g3dm_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_G3DM] = volt;

	return 0;
}
early_param("g3dm", get_g3dm_volt);

static int __init get_cp_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_CP] = volt;

	return 0;
}
early_param("cp", get_cp_volt);

static int __init get_fsys0_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_FSYS0] = volt;

	return 0;
}
early_param("fsys0", get_fsys0_volt);

static int __init get_aud_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_AUD] = volt;

	return 0;
}
early_param("aud", get_aud_volt);

static int __init get_iva_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_IVA] = volt;

	return 0;
}
early_param("iva", get_iva_volt);

static int __init get_score_volt(char *str)
{
	int volt;

	get_option(&str, &volt);
	init_margin_table[MARGIN_SCORE] = volt;

	return 0;
}
early_param("score", get_score_volt);

static int __init get_percent_margin_volt(char *str)
{
	int percent;

	get_option(&str, &percent);
	volt_offset_percent = percent;

	return 0;
}
early_param("volt_offset_percent", get_percent_margin_volt);

#if defined(CONFIG_SAMSUNG_VST_CAL)
static int __init get_vst_margin_volt(char *str)
{
	unsigned int vst_volt;

	get_option(&str, &vst_volt);
	volt_vst_cal = vst_volt;

	return 0;
}
early_param("vst_adjust", get_vst_margin_volt);
#endif

int fvmap_set_raw_voltage_table(unsigned int id, int uV)
{
	const struct fvmap_header __iomem *fvmap_header = sram_fvmap_base;
	struct rate_volt_header __iomem *fv_table;
	int num_of_lv;
	struct vclk *vclk;
	int idx, i;

	/* CPU rows must go through the serialized, verified OPP path. */
	if (!IS_ACPM_VCLK(id) || GET_IDX(id) >= cmucal_get_list_size(ACPM_VCLK_TYPE))
		return -EINVAL;
	vclk = cmucal_get_node(id);
	if (!vclk || vclk->margin_id == MARGIN_LIT ||
	    vclk->margin_id == MARGIN_BIG)
		return -EINVAL;

	idx = GET_IDX(id);

	fv_table = sram_fvmap_base +
		readw_relaxed(&fvmap_header[idx].o_ratevolt);
	num_of_lv = readb_relaxed(&fvmap_header[idx].num_of_lv);

	for (i = 0; i < num_of_lv; i++) {
		u32 volt = readl_relaxed(&fv_table->table[i].volt);

		writel_relaxed(volt + uV, &fv_table->table[i].volt);
	}

	return 0;
}

static bool fvmap_rate_span_valid(unsigned int offset, unsigned int count)
{
	return offset && IS_ALIGNED(offset, sizeof(unsigned int)) &&
		offset < FVMAP_SIZE &&
		count <= (FVMAP_SIZE - offset) / sizeof(struct rate_volt);
}

static const struct rate_volt *fvmap_get_opps(unsigned int id,
					     unsigned int *count)
{
	const struct fvmap_header *header = fvmap_base;
	unsigned int idx = GET_IDX(id);
	unsigned int offset;

	*count = 0;
	if (!header || !IS_ACPM_VCLK(id) ||
	    idx >= cmucal_get_list_size(ACPM_VCLK_TYPE))
		return NULL;

	offset = header[idx].o_ratevolt;
	if (!fvmap_rate_span_valid(offset, header[idx].num_of_lv))
		return NULL;

	*count = header[idx].num_of_lv;
	return fvmap_base + offset;
}

int fvmap_get_voltage_table(unsigned int id, unsigned int *table,
			    unsigned int size)
{
	const struct rate_volt *rows;
	unsigned int count, i;

	rows = fvmap_get_opps(id, &count);
	if (count > size)
		return 0;
	for (i = 0; i < count; i++)
		table[i] = READ_ONCE(rows[i].volt);

	return count;
}

static int fvmap_match_opp(const struct rate_volt *rows, unsigned int count,
			   unsigned int rate, unsigned int *microvolt)
{
	unsigned int i, voltage = 0;

	for (i = 0; i < count; i++) {
		if (rows[i].rate != rate)
			continue;
		if (voltage)
			return -EINVAL;
		voltage = READ_ONCE(rows[i].volt);
		if (!voltage)
			return -EINVAL;
	}

	if (!voltage)
		return -ENODATA;
	*microvolt = voltage;
	return 0;
}

int fvmap_get_opp_voltage(unsigned int id, unsigned int rate,
			  unsigned int *microvolt)
{
	const struct rate_volt *rows;
	unsigned int count;

	rows = fvmap_get_opps(id, &count);
	return fvmap_match_opp(rows, count, rate, microvolt);
}

int fvmap_patch(unsigned int id, unsigned int rate,
		unsigned int volt)
{
	const struct fvmap_header __iomem *header;
	struct rate_volt_header __iomem *sram;
	const struct rate_volt *rows;
	struct rate_volt *ram;
	unsigned int idx = GET_IDX(id);
	unsigned int count, offset, levels, old;
	int match = -1;
	unsigned int i;

	if (!rate || !volt || !sram_fvmap_base)
		return -EINVAL;

	if (volt > INT_MAX - (STEP_UV - 1))
		return -ERANGE;

	volt = roundup(volt, STEP_UV);

	rows = fvmap_get_opps(id, &count);
	if (!rows)
		return -ENODATA;

	header = sram_fvmap_base;
	offset = readw_relaxed(&header[idx].o_ratevolt);
	levels = readb_relaxed(&header[idx].num_of_lv);

	if (!fvmap_rate_span_valid(offset, levels))
		return -EINVAL;

	if (levels != count)
		return -EINVAL;

	sram = sram_fvmap_base + offset;
	ram = fvmap_base +
		((struct fvmap_header *)fvmap_base)[idx].o_ratevolt;

	for (i = 0; i < count; i++) {
		if (rows[i].rate !=
		    readl_relaxed(&sram->table[i].rate))
			return -EINVAL;

		if (rows[i].rate == rate) {
			if (match >= 0)
				return -EINVAL;

			match = i;
		}
	}

	if (match < 0)
		return -ENOENT;

	/* Zero marks an unverified mirror. Never use it as a rollback target. */
	old = READ_ONCE(ram[match].volt);
	if (!old)
		return -EIO;
	if (readl_relaxed(&sram->table[match].volt) != old)
		goto invalidate;

	writel_relaxed(volt, &sram->table[match].volt);
	if (readl_relaxed(&sram->table[match].volt) != volt) {
		writel_relaxed(old, &sram->table[match].volt);
		if (readl_relaxed(&sram->table[match].volt) != old)
			goto invalidate;
		return -EIO;
	}

	WRITE_ONCE(ram[match].volt, volt);

	return volt;

invalidate:
	WRITE_ONCE(ram[match].volt, 0);
	pr_err("FVMAP %#x rate %u: SRAM diverged, invalidating mirror\n", id, rate);
	return -EIO;
}

ssize_t fvmap_print(char *buf, unsigned int id)
{
	const struct rate_volt *rows;
	unsigned int count, i;
	ssize_t len = 0;

	rows = fvmap_get_opps(id, &count);
	if (!rows)
		return -ENODATA;

	for (i = 0; i < count && len < PAGE_SIZE - 1; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 "%u %u\n", rows[i].rate,
				 READ_ONCE(rows[i].volt));

	return len;
}

int fvmap_get_raw_voltage_table(unsigned int id)
{
	const struct fvmap_header __iomem *fvmap_header = sram_fvmap_base;
	const struct rate_volt_header __iomem *fv_table;
	int idx, i;
	int num_of_lv;
	unsigned int table[20];

	idx = GET_IDX(id);

	fv_table = sram_fvmap_base +
		readw_relaxed(&fvmap_header[idx].o_ratevolt);
	num_of_lv = readb_relaxed(&fvmap_header[idx].num_of_lv);

	for (i = 0; i < num_of_lv; i++)
		table[i] = readl_relaxed(&fv_table->table[i].volt);

	for (i = 0; i < num_of_lv; i++)
		printk("dvfs id : %d  %d Khz : %d uv\n", ACPM_VCLK_TYPE | id,
		       readl_relaxed(&fv_table->table[i].rate), table[i]);

	return 0;
}

static void check_percent_margin(struct rate_volt_header __iomem *head,
				 unsigned int num_of_lv)
{
	int org_volt;
	int percent_volt;
	int i;

	if (!volt_offset_percent)
		return;

	for (i = 0; i < num_of_lv; i++) {
		org_volt = readl_relaxed(&head->table[i].volt);
		percent_volt = org_volt * volt_offset_percent / 100;
		writel_relaxed(org_volt + rounddown(percent_volt, STEP_UV),
			       &head->table[i].volt);
	}
}

#if defined(CONFIG_SAMSUNG_VST_CAL)
static void check_vst_margin(void)
{
	int i;
	int bit = 1;
	int tmp = 0;
	int crc = 0;
	int magic = 0;
	int margin = volt_vst_cal;

	/* initialize vst cal bdata before using it */
	volt_vst_cal_bdata = 0;

	if (!volt_vst_cal) {
		pr_info("[svst] no vst cal\n");
		return;
	}

	/* check magic */
	magic = margin & 0xffffffc0;
	if ((magic >> 6) != NAD_CRC_MAGIC) {
		pr_info("[svst] invalid magic = %d\n", magic);
		return;
	}

	/* check crc */
	crc = margin & 0x3;
	margin = margin >> 2;

	for (i = 0; i < 30; i++) {
		if (bit & margin)
			tmp++;
		bit = bit << 1;
	}
	tmp = (tmp % 4);
	if (tmp != 0)
		tmp = 4 - tmp;

	pr_info("[svst] crc = %d, tmp = %d\n", crc, tmp);

	if (crc != tmp) {
		pr_info("[svst] broken crc\n");
		return;
	}

	margin = margin & 0xf;
	volt_vst_cal_bdata = margin;
	pr_info("[svst] result = %d, bdata = %d\n", margin, volt_vst_cal_bdata);

	bit = 1;
	for (i = 0; i < 4; i++) {
		if (bit & margin) {
			if (i == 0) {
				pr_info("[svst] big[%d]\n", NAD_VST_CAL_VOLT);
				init_margin_table[MARGIN_BIG] += NAD_VST_CAL_VOLT;
			} else if (i == 1) {
				pr_info("[svst] lit[%d]\n", NAD_VST_CAL_VOLT);
				init_margin_table[MARGIN_LIT] += NAD_VST_CAL_VOLT;
			} else if (i == 2) {
				pr_info("[svst] g3d[%d]\n", NAD_VST_CAL_VOLT);
				init_margin_table[MARGIN_G3D] += NAD_VST_CAL_VOLT;
			} else {
				pr_info("[svst] mif[%d]\n", NAD_VST_CAL_VOLT);
				init_margin_table[MARGIN_MIF] += NAD_VST_CAL_VOLT;
			}
		}
		bit = bit << 1;
	}
}
#endif
static int get_vclk_id_from_margin_id(int margin_id)
{
	int size = cmucal_get_list_size(ACPM_VCLK_TYPE);
	int i;
	struct vclk *vclk;

	for (i = 0; i < size; i++) {
		vclk = cmucal_get_node(ACPM_VCLK_TYPE | i);

		if (vclk->margin_id == margin_id)
			return i;
	}

	return -EINVAL;
}

#define attr_percent(margin_id, type)								\
static ssize_t show_##type##_percent								\
(struct kobject *kobj, struct kobj_attribute *attr, char *buf)					\
{												\
	return snprintf(buf, PAGE_SIZE, "%d\n", percent_margin_table[margin_id]);		\
}												\
												\
static ssize_t store_##type##_percent								\
(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)		\
{												\
	int input, vclk_id;									\
												\
	if (!sscanf(buf, "%d", &input))								\
		return -EINVAL;									\
												\
	if (input < -100 || input > 100)							\
		return -EINVAL;									\
												\
	vclk_id = get_vclk_id_from_margin_id(margin_id);					\
	if (vclk_id == -EINVAL)									\
		return vclk_id;									\
	percent_margin_table[margin_id] = input;						\
	cal_dfs_set_volt_margin(vclk_id | ACPM_VCLK_TYPE, input);				\
												\
	return count;										\
}												\
												\
static struct kobj_attribute type##_percent =							\
__ATTR(type##_percent, 0600,									\
	show_##type##_percent, store_##type##_percent)

attr_percent(MARGIN_MIF, mif_margin);
attr_percent(MARGIN_INT, int_margin);
attr_percent(MARGIN_BIG, big_margin);
attr_percent(MARGIN_LIT, lit_margin);
attr_percent(MARGIN_G3D, g3d_margin);
attr_percent(MARGIN_INTCAM, intcam_margin);
attr_percent(MARGIN_CAM, cam_margin);
attr_percent(MARGIN_DISP, disp_margin);
attr_percent(MARGIN_CP, cp_margin);
attr_percent(MARGIN_FSYS0, fsys0_margin);
attr_percent(MARGIN_AUD, aud_margin);
attr_percent(MARGIN_IVA, iva_margin);
attr_percent(MARGIN_SCORE, score_margin);

static struct attribute *percent_margin_attrs[] = {
	&mif_margin_percent.attr,
	&int_margin_percent.attr,
	&big_margin_percent.attr,
	&lit_margin_percent.attr,
	&g3d_margin_percent.attr,
	&intcam_margin_percent.attr,
	&cam_margin_percent.attr,
	&disp_margin_percent.attr,
	&cp_margin_percent.attr,
	&fsys0_margin_percent.attr,
	&aud_margin_percent.attr,
	&iva_margin_percent.attr,
	&score_margin_percent.attr,
	NULL,
};

static const struct attribute_group percent_margin_group = {
	.attrs = percent_margin_attrs,
};

static void fvmap_copy_from_sram(void *map_base, void __iomem *sram_base)
{
	struct fvmap_header *fvmap_header = map_base;
	const struct fvmap_header __iomem *header = sram_base;
	struct rate_volt_header __iomem *old;
	struct rate_volt_header *new;
	const struct clocks __iomem *clks;
	const struct pll_header __iomem *plls;
	struct vclk *vclk;
	struct cmucal_clk *clk_node;
	unsigned int paddr_offset, fvaddr_offset;
	int size, margin;
	int i, j;

	size = cmucal_get_list_size(ACPM_VCLK_TYPE);

#if defined(CONFIG_SAMSUNG_VST_CAL)
	check_vst_margin();
#endif

	for (i = 0; i < size; i++) {
		const struct fvmap_header __iomem *src = &header[i];
		struct fvmap_header *dst = &fvmap_header[i];

		/* Read each Device-memory field at its own width. */
		dst->dvfs_type = readb_relaxed(&src->dvfs_type);
		dst->num_of_lv = readb_relaxed(&src->num_of_lv);
		dst->num_of_members = readb_relaxed(&src->num_of_members);
		dst->num_of_pll = readb_relaxed(&src->num_of_pll);
		dst->num_of_mux = readb_relaxed(&src->num_of_mux);
		dst->num_of_div = readb_relaxed(&src->num_of_div);
		dst->gearratio = readw_relaxed(&src->gearratio);
		dst->init_lv = readb_relaxed(&src->init_lv);
		dst->num_of_gate = readb_relaxed(&src->num_of_gate);
		dst->reserved[0] = readb_relaxed(&src->reserved[0]);
		dst->reserved[1] = readb_relaxed(&src->reserved[1]);
		dst->block_addr[0] = readw_relaxed(&src->block_addr[0]);
		dst->block_addr[1] = readw_relaxed(&src->block_addr[1]);
		dst->block_addr[2] = readw_relaxed(&src->block_addr[2]);
		dst->o_members = readw_relaxed(&src->o_members);
		dst->o_ratevolt = readw_relaxed(&src->o_ratevolt);
		dst->o_tables = readw_relaxed(&src->o_tables);

		vclk = cmucal_get_node(ACPM_VCLK_TYPE | i);
		if (vclk == NULL)
			continue;
		pr_info("dvfs_type : %s - id : %x\n",
			vclk->name, dst->dvfs_type);
		pr_info("  num_of_lv      : %d\n", dst->num_of_lv);
		pr_info("  num_of_members : %d\n", dst->num_of_members);

		if (!fvmap_rate_span_valid(dst->o_ratevolt, dst->num_of_lv)) {
			pr_warn("invalid FVMAP rate/voltage span for %s\n", vclk->name);
			continue;
		}

		old = sram_base + dst->o_ratevolt;
		new = map_base + dst->o_ratevolt;

		check_percent_margin(old, dst->num_of_lv);

		margin = init_margin_table[vclk->margin_id];
		if (margin)
			cal_dfs_set_volt_margin(i | ACPM_VCLK_TYPE, margin);

		for (j = 0; j < dst->num_of_lv; j++) {
			new->table[j].rate = readl_relaxed(&old->table[j].rate);
			new->table[j].volt = readl_relaxed(&old->table[j].volt);
			pr_info("  lv : [%7d], volt = %d uV (%d %%) \n",
				new->table[j].rate, new->table[j].volt,
				volt_offset_percent);
		}

		for (j = 0; j < dst->num_of_pll; j++) {
			clks = sram_base + dst->o_members;
			plls = sram_base + readw_relaxed(&clks->addr[j]);
			clk_node = cmucal_get_node(vclk->list[j]);
			if (clk_node == NULL)
				continue;
			paddr_offset = clk_node->paddr & 0xFFFF;
			/* The low halfword is the PLL register offset. */
			fvaddr_offset = readw_relaxed(&plls->addr);
			if (paddr_offset == fvaddr_offset)
				continue;

			clk_node->paddr += fvaddr_offset - paddr_offset;
			clk_node->pll_con0 += fvaddr_offset - paddr_offset;
			if (clk_node->pll_con1)
				clk_node->pll_con1 += (unsigned long long)(fvaddr_offset - paddr_offset);
		}
	}
}

int fvmap_init(void __iomem *sram_base)
{
	void *map_base;
	struct kobject *kobj;

	map_base = kzalloc(FVMAP_SIZE, GFP_KERNEL);
	if (!map_base)
		return -ENOMEM;

	fvmap_base = map_base;
	sram_fvmap_base = sram_base;
	pr_info("%s:fvmap initialize %pK\n", __func__, sram_base);
	fvmap_copy_from_sram(map_base, sram_base);

	/* percent margin for each doamin at runtime */
	kobj = kobject_create_and_add("percent_margin", power_kobj);
	if (!kobj) {
		pr_err("Fail to create percent_margin kobject\n");
		return 0;
	}

	if (sysfs_create_group(kobj, &percent_margin_group)) {
		pr_err("Fail to create percent_margin group\n");
		kobject_put(kobj);
	}

	return 0;
}
