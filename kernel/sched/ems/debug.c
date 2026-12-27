/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "../sched.h"
#include "demand.h"
#include "native.h"
#include "util.h"

static void ems_show_states(struct seq_file *m, const char *name,
			    const struct ems_energy_states *states)
{
	unsigned int i;

	seq_printf(m, "  %s capacity=%lu-%lu active_states=%u idle_states=%u\n",
		   name, states->cap_states[0].cap,
		   states->cap_states[states->nr_cap_states - 1].cap,
		   states->nr_cap_states, states->nr_idle_states);
	for (i = 0; i < states->nr_cap_states; i++)
		seq_printf(m, "    active[%u] capacity=%lu cost=%lu\n", i,
			   states->cap_states[i].cap, states->cap_states[i].power);
	for (i = 0; i < states->nr_idle_states; i++)
		seq_printf(m, "    idle[%u] cost=%lu\n", i,
			   states->idle_states[i].power);
}

#ifdef CONFIG_SCHED_EMS_USS_SSE
static const char * const ems_split_reasons[] = {
	[EMS_SPLIT_DT_MISSING] = "missing_dt_calibration",
	[EMS_SPLIT_DT_INVALID] = "invalid_dt_calibration",
	[EMS_SPLIT_TOPOLOGY] = "unsupported_topology",
	[EMS_SPLIT_REFERENCE] = "unsupported_reference",
	[EMS_SPLIT_CPU_CLASS] = "cpu_class_mismatch",
	[EMS_SPLIT_MISSING_OPP] = "missing_calibration_opp",
	[EMS_SPLIT_UNMAPPED_OPP] = "unmapped_legacy_opp",
	[EMS_SPLIT_LEGACY_COST] = "invalid_legacy_cost",
	[EMS_SPLIT_CAPACITY] = "invalid_calibrated_capacity",
};

static void ems_show_split(struct seq_file *m, const struct ems_model *model,
			   bool native)
{
	unsigned int failed;

	if (!model) {
		seq_puts(m, "split_active=0 split_fallback=model_unavailable\n");
		return;
	}
	if (model->split_status == EMS_SPLIT_READY) {
		seq_printf(m, "split_active=%d split_fallback=%s\n",
			   native, native ? "none" : "native_disabled");
		return;
	}

	seq_printf(m, "split_active=0 split_fallback=%s",
		   ems_split_reasons[model->split_status]);
	failed = model->split_failed_group;
	if (failed < model->nr_groups) {
		unsigned int freq = model->groups[failed].split_failed_khz;

		seq_printf(m, " failed_group=%u", failed);
		if (freq)
			seq_printf(m, " failed_opp_khz=%u", freq);
	}
	seq_putc(m, '\n');
}
#else
static void ems_show_split(struct seq_file *m, const struct ems_model *model,
			   bool native)
{
	seq_puts(m, "split_active=0 split_fallback=config_disabled\n");
}
#endif

static void ems_show_capacity(struct seq_file *m, const struct ems_group *group, int cpu)
{
	struct ems_cpu_limits limits;
	struct ems_cpu_budget budget;
	const struct ems_opp *reachable, *delivered;
	unsigned int applied;

	if (!ems_read_cpu_limits(group, cpu, &limits))
		goto unavailable;

	/* ACME's target driver exposes the last reported rate through CPUFreq. */
	applied = cpufreq_quick_get(cpu);
	delivered = ems_opp_at_frequency(group, applied);
	reachable = &group->opps[limits.range.last];
	budget = ems_cpu_budget(group, cpu_rq(cpu), &limits.range, 0);
	if (!ems_cpu_limits_valid(group, cpu, &limits))
		goto unavailable;

	seq_printf(m, "  capacity_cpu=%d reference_uss=%u reference_sse=%u"
		   " reachable_khz=%u reachable_uss=%u reachable_sse=%u"
		   " applied_khz=%u delivered_known=%d delivered_uss=%u delivered_sse=%u"
		   " available_uss=%u available_sse=%u rt_uss=%u dl_uss=%u\n",
		   cpu, ems_reference_capacity(group, EMS_USS),
		   ems_reference_capacity(group, EMS_SSE),
		   reachable->freq, limits.range.ceiling,
		   ems_opp_class_capacity(group, reachable, EMS_SSE),
		   applied, !!delivered, delivered ? ems_opp_capacity(group, delivered) : 0,
		   delivered ? ems_opp_class_capacity(group, delivered, EMS_SSE) : 0,
		   budget.fair, ems_capacity_for_class(group, reachable, EMS_SSE, budget.fair),
		   budget.rt, budget.dl);
	return;

unavailable:
	seq_printf(m, "  capacity_cpu=%d limits=unavailable\n", cpu);
}

static int ems_model_show(struct seq_file *m, void *unused)
{
	const struct ems_model *model;
	cpumask_t mask;
	unsigned int i;
	bool native;
	int ret;

	model = ems_model_get();
	native = model && ems_native_enabled();
	seq_printf(m, "native_active=%d\n", native);
	ems_show_split(m, model, native);
	if (!model) {
		seq_printf(m, "model=unavailable error=%d\n", ems_model_error());
		return 0;
	}

	seq_printf(m, "model=ready groups=%u capacity_scale=%lu cost=relative\n",
		   model->nr_groups, (unsigned long)SCHED_CAPACITY_SCALE);
	seq_printf(m, "class_accounting=%s\n",
		   ems_group_calibrated(&model->groups[0]) ? "uss-sse-calibrated" : "legacy");
	seq_printf(m, "ontime_up_pct=%u ontime_down_pct=%u ontime_residency_us=%u\n",
		   model->ontime_up_pct, model->ontime_down_pct,
		   model->ontime_residency_us);
	seq_printf(m, "band_stages=%u\n", model->nr_band_stages);
	seq_printf(m, "prefer_perf_services=%u\n", model->nr_services);
	get_online_cpus();
	for (i = 0; i < model->nr_groups; i++) {
		const struct ems_group *group = &model->groups[i];
		const struct cpumask *cpus = &group->possible_cpus;
		unsigned int j;
		int cpu;

		seq_printf(m, "group=%u possible=%*pbl", i, cpumask_pr_args(cpus));
		cpumask_and(&mask, cpus, cpu_online_mask);
		seq_printf(m, " online=%*pbl", cpumask_pr_args(&mask));
		cpumask_and(&mask, cpus, cpu_active_mask);
		seq_printf(m, " active=%*pbl", cpumask_pr_args(&mask));
		ret = ems_group_check_policy(cpus);
		seq_printf(m, " policy=%s\n", !ret ? "available" :
			   ret == -EAGAIN ? "unavailable" : "mismatch");
		if (!ret)
			for_each_cpu_and(cpu, cpus, cpu_online_mask)
				ems_show_capacity(m, group, cpu);

		ems_show_states(m, "core", &group->core);
		ems_show_states(m, "shared", &group->shared);
		seq_printf(m, "  opps=%u ref_freq=%u dm_ready=%d\n",
			   group->nr_opps, group->ref_freq, group->dm_ready);
#ifdef CONFIG_SCHED_EMS_USS_SSE
		seq_printf(m, "  calibrated_opps=%u/%u uss_max=%u sse_max=%u\n",
			   group->calibrated_opps, group->nr_opps,
			   group->class_max[EMS_USS], group->class_max[EMS_SSE]);
		if (ems_group_calibrated(group)) {
			const struct ems_opp *last = &group->opps[group->nr_opps - 1];

			seq_printf(m, "  uss_enumerated_max=%u sse_enumerated_max=%u\n",
				   last->class_capacity[EMS_USS],
				   last->class_capacity[EMS_SSE]);
		}
#endif
		for (j = 0; j < group->nr_opps; j++) {
			const struct ems_opp *opp = &group->opps[j];

			seq_printf(m, "    opp[%u] khz=%u capacity=%u core_cost=%u shared_cost=%u\n",
				   j, opp->freq, opp->capacity, opp->core_power,
				   opp->shared_power);
#ifdef CONFIG_SCHED_EMS_USS_SSE
			if (ems_group_calibrated(group))
				seq_printf(m, "      uss=%u sse=%u core_proxy_uw=%u/%u shared_proxy_uw=%u\n",
					   opp->class_capacity[EMS_USS], opp->class_capacity[EMS_SSE],
					   opp->class_core_power[EMS_USS], opp->class_core_power[EMS_SSE],
					   opp->class_shared_power);
#endif
		}
	}
	put_online_cpus();
	return 0;
}

static int ems_model_open(struct inode *inode, struct file *file)
{
	return single_open(file, ems_model_show, NULL);
}

static const struct file_operations ems_model_fops = {
	.open = ems_model_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

#ifdef EMS_DEMAND_SHADOW_ENABLED
#define EMS_SHADOW_ERR_TOL	16U
#define EMS_SHADOW_HIST_BUCKETS	5

struct ems_shadow_err {
	u64 count;
	u64 sum_abs_err;
	u64 under_count;
	u64 under_sum;
	u64 over_count;
	u64 over_sum;
};

struct ems_shadow_stats {
	u64 wakes;
	u64 sleeps;
	u64 cold_wakes;
	u64 periodic_wakes;
	u64 sub_ms_sleeps;
	u64 periodic_sleeps;
	u64 heavy_sleeps;
	u64 exec_hist[EMS_SHADOW_HIST_BUCKETS];
	struct ems_shadow_err util_est_sampled;
	struct ems_shadow_err shadow_sampled;
	struct ems_shadow_err util_est_sub_ms;
	struct ems_shadow_err shadow_sub_ms;
};

bool ems_shadow_enabled __read_mostly;
static DEFINE_MUTEX(ems_shadow_lock);
static DEFINE_PER_CPU(struct ems_shadow_stats, ems_shadow_cpu_stats);

static void ems_shadow_acc_err(struct ems_shadow_err *acc,
			       unsigned int pred, unsigned int realized)
{
	int err = (int)pred - (int)realized;
	unsigned int abs_err = err < 0 ? (unsigned int)(-err) : (unsigned int)err;

	acc->count++;
	acc->sum_abs_err += abs_err;
	if (err < -(int)EMS_SHADOW_ERR_TOL) {
		acc->under_count++;
		acc->under_sum += (unsigned int)(-err);
	} else if (err > (int)EMS_SHADOW_ERR_TOL) {
		acc->over_count++;
		acc->over_sum += (unsigned int)err;
	}
}

void ems_shadow_record_wake(bool cold, bool periodic)
{
	struct ems_shadow_stats *s = this_cpu_ptr(&ems_shadow_cpu_stats);

	s->wakes++;
	if (cold)
		s->cold_wakes++;
	if (periodic)
		s->periodic_wakes++;
}

void ems_shadow_record_sleep(bool cold, bool sampled, bool periodic,
			     u32 delta_exec_us, unsigned int realized,
			     unsigned int util_est, unsigned int pred_util)
{
	struct ems_shadow_stats *s = this_cpu_ptr(&ems_shadow_cpu_stats);
	int bucket;

	(void)cold;
	s->sleeps++;
	if (!sampled)
		s->sub_ms_sleeps++;
	if (periodic)
		s->periodic_sleeps++;
	if (delta_exec_us > EMS_DEMAND_HEAVY_US)
		s->heavy_sleeps++;

	if (delta_exec_us < 250U)
		bucket = 0;
	else if (delta_exec_us < 1000U)
		bucket = 1;
	else if (delta_exec_us < 4000U)
		bucket = 2;
	else if (delta_exec_us < 16000U)
		bucket = 3;
	else
		bucket = 4;
	s->exec_hist[bucket]++;

	if (sampled) {
		ems_shadow_acc_err(&s->util_est_sampled, util_est, realized);
		ems_shadow_acc_err(&s->shadow_sampled, pred_util, realized);
	} else {
		ems_shadow_acc_err(&s->util_est_sub_ms, util_est, realized);
		ems_shadow_acc_err(&s->shadow_sub_ms, pred_util, realized);
	}
}

static void ems_shadow_reset_stats(void)
{
	int cpu;

	for_each_possible_cpu(cpu)
		memset(per_cpu_ptr(&ems_shadow_cpu_stats, cpu), 0,
		       sizeof(struct ems_shadow_stats));
}

static void ems_shadow_add_err(struct ems_shadow_err *dst,
			       const struct ems_shadow_err *src)
{
	dst->count += READ_ONCE(src->count);
	dst->sum_abs_err += READ_ONCE(src->sum_abs_err);
	dst->under_count += READ_ONCE(src->under_count);
	dst->under_sum += READ_ONCE(src->under_sum);
	dst->over_count += READ_ONCE(src->over_count);
	dst->over_sum += READ_ONCE(src->over_sum);
}

static void ems_shadow_show_err(struct seq_file *m, const char *label,
				const struct ems_shadow_err *e)
{
	u64 mae = e->count ? div64_u64(e->sum_abs_err, e->count) : 0;

	seq_printf(m, "  %s: count=%llu mae=%llu under=%llu(sum=%llu) over=%llu(sum=%llu)\n",
		   label, e->count, mae,
		   e->under_count, e->under_sum,
		   e->over_count, e->over_sum);
}

static int ems_shadow_stats_show(struct seq_file *m, void *unused)
{
	struct ems_shadow_stats *total;
	int cpu, i;

	total = kzalloc(sizeof(*total), GFP_KERNEL);
	if (!total)
		return -ENOMEM;

	for_each_possible_cpu(cpu) {
		const struct ems_shadow_stats *s = per_cpu_ptr(&ems_shadow_cpu_stats, cpu);

		total->wakes += READ_ONCE(s->wakes);
		total->sleeps += READ_ONCE(s->sleeps);
		total->cold_wakes += READ_ONCE(s->cold_wakes);
		total->periodic_wakes += READ_ONCE(s->periodic_wakes);
		total->sub_ms_sleeps += READ_ONCE(s->sub_ms_sleeps);
		total->periodic_sleeps += READ_ONCE(s->periodic_sleeps);
		total->heavy_sleeps += READ_ONCE(s->heavy_sleeps);
		for (i = 0; i < EMS_SHADOW_HIST_BUCKETS; i++)
			total->exec_hist[i] += READ_ONCE(s->exec_hist[i]);
		ems_shadow_add_err(&total->util_est_sampled, &s->util_est_sampled);
		ems_shadow_add_err(&total->shadow_sampled, &s->shadow_sampled);
		ems_shadow_add_err(&total->util_est_sub_ms, &s->util_est_sub_ms);
		ems_shadow_add_err(&total->shadow_sub_ms, &s->shadow_sub_ms);
	}

	seq_printf(m, "enabled=%d tol=%u\n", READ_ONCE(ems_shadow_enabled),
		   EMS_SHADOW_ERR_TOL);
	seq_printf(m, "wakes=%llu cold=%llu periodic=%llu\n",
		   total->wakes, total->cold_wakes, total->periodic_wakes);
	seq_printf(m, "sleeps=%llu sub_ms=%llu periodic=%llu heavy=%llu\n",
		   total->sleeps, total->sub_ms_sleeps,
		   total->periodic_sleeps, total->heavy_sleeps);
	seq_printf(m, "exec_us_hist: <250=%llu 250-999=%llu 1000-3999=%llu 4000-15999=%llu >=16000=%llu\n",
		   total->exec_hist[0], total->exec_hist[1],
		   total->exec_hist[2], total->exec_hist[3],
		   total->exec_hist[4]);
	seq_puts(m, "accuracy_sampled (PELT period completed; wake-time class_util_est):\n");
	ems_shadow_show_err(m, "util_est", &total->util_est_sampled);
	ems_shadow_show_err(m, "shadow  ", &total->shadow_sampled);
	seq_puts(m, "accuracy_sub_ms (no new PELT period; separate from sampled):\n");
	ems_shadow_show_err(m, "util_est", &total->util_est_sub_ms);
	ems_shadow_show_err(m, "shadow  ", &total->shadow_sub_ms);

	kfree(total);
	return 0;
}

static int ems_shadow_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, ems_shadow_stats_show, NULL);
}

static const struct file_operations ems_shadow_stats_fops = {
	.open = ems_shadow_stats_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static ssize_t ems_shadow_enable_read(struct file *file, char __user *user,
				      size_t count, loff_t *pos)
{
	char buf[3];
	int len;

	len = scnprintf(buf, sizeof(buf), "%d\n", READ_ONCE(ems_shadow_enabled));
	return simple_read_from_buffer(user, count, pos, buf, len);
}

static ssize_t ems_shadow_enable_write(struct file *file, const char __user *user,
				       size_t count, loff_t *pos)
{
	char buf[4];
	unsigned int val;

	if (!count || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, user, count))
		return -EFAULT;
	buf[count] = '\0';
	if (kstrtouint(buf, 10, &val) || val > 2)
		return -EINVAL;

	mutex_lock(&ems_shadow_lock);
	if (val == 0) {
		WRITE_ONCE(ems_shadow_enabled, false);
	} else if (val == 1) {
		if (!ems_shadow_enabled)
			ems_shadow_reset_stats();
		WRITE_ONCE(ems_shadow_enabled, true);
	} else {
		ems_shadow_reset_stats();
	}
	mutex_unlock(&ems_shadow_lock);

	return count;
}

static const struct file_operations ems_shadow_enable_fops = {
	.owner = THIS_MODULE,
	.read = ems_shadow_enable_read,
	.write = ems_shadow_enable_write,
	.llseek = default_llseek,
};

static void __init ems_shadow_debugfs_init(struct dentry *dir)
{
	debugfs_create_file("shadow_enable", 0600, dir, NULL,
			    &ems_shadow_enable_fops);
	debugfs_create_file("shadow_stats", 0444, dir, NULL,
			    &ems_shadow_stats_fops);
}
#else
static inline void ems_shadow_debugfs_init(struct dentry *dir) {}
#endif

static int __init ems_debug_init(void)
{
	struct dentry *dir, *file;

	dir = debugfs_create_dir("ems", NULL);
	if (IS_ERR_OR_NULL(dir))
		return 0;
	file = debugfs_create_file("model", 0444, dir, NULL, &ems_model_fops);
	if (IS_ERR_OR_NULL(file)) {
		debugfs_remove(dir);
		return 0;
	}
	ems_shadow_debugfs_init(dir);
	return 0;
}
late_initcall(ems_debug_init);
