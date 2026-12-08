/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/seq_file.h>

#include "../sched.h"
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

static int __init ems_debug_init(void)
{
	struct dentry *dir, *file;

	dir = debugfs_create_dir("ems", NULL);
	if (IS_ERR_OR_NULL(dir))
		return 0;
	file = debugfs_create_file("model", 0444, dir, NULL, &ems_model_fops);
	if (IS_ERR_OR_NULL(file))
		debugfs_remove(dir);
	return 0;
}
late_initcall(ems_debug_init);
