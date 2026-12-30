// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos 9810 M3 active-core power envelope + single PM-QoS owner.
 * Ported from CrownTrail with Cadenza utilization and suspend-safe locking.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#include "../sched.h"
#include "cl1_power_model.h"

#define PE_FIRST_CPU          4
#define PE_LAST_CPU           7
#define PE_CPUS               4
#define PE_INTERVAL_MS        10
#define PE_DT_COMPAT          "samsung,exynos9810-cl1-envelope"

struct pe_config {
	u32 busy_enter_pct;
	u32 busy_exit_pct;
	u32 single_khz;
	u32 dual_khz;
	u32 triple_khz;
	u32 quad_khz;
	u32 power_budget_mw;
	u32 shared_pct;
};

/* Active-core M3 ceilings: 1c=2314, 2-3c=2106, 4c=2002 MHz. */
static struct pe_config pe_cfg = {
	.busy_enter_pct = 25,
	.busy_exit_pct = 15,
	.single_khz = 2314000,
	.dual_khz = 2106000,
	.triple_khz = 2106000,
	.quad_khz = 2002000,
	.power_budget_mw = 0,
	.shared_pct = 20,
};

static unsigned int turbo_budget_ms = 3000;
module_param(turbo_budget_ms, uint, 0644);

static unsigned int turbo_refill_div = 4;
module_param(turbo_refill_div, uint, 0644);

static unsigned int turbo_resume_ms = 1000;
module_param(turbo_resume_ms, uint, 0644);

/*
 * pe_lock protects pe_suspended, pe_busy, pe_limit_khz, pe_turbo_credits_ms,
 * pe_turbo_last_jiffies, pe_turbo_exhausted, and pe_turbo_refill_rem only.
 */
static DEFINE_MUTEX(pe_lock);
static struct pm_qos_request pe_max_qos_req;
static struct delayed_work pe_work;
static bool pe_busy[PE_CPUS];
static bool pe_suspended;
static unsigned int pe_turbo_credits_ms;
static unsigned long pe_turbo_last_jiffies;
static bool pe_turbo_exhausted;
static unsigned int pe_turbo_refill_rem;
static u32 pe_limit_khz = 2314000;

static void __init pe_read_dts(void)
{
	struct device_node *np;
	u32 value;
	bool has_triple = false;
	bool has_quad = false;

	np = of_find_compatible_node(NULL, NULL, PE_DT_COMPAT);
	if (!np)
		return;

	if (!of_property_read_u32(np, "samsung,busy-enter-pct", &value) &&
	    value >= 1 && value <= 100)
		pe_cfg.busy_enter_pct = value;
	if (!of_property_read_u32(np, "samsung,busy-exit-pct", &value) &&
	    value < 100)
		pe_cfg.busy_exit_pct = value;
	if (pe_cfg.busy_exit_pct >= pe_cfg.busy_enter_pct) {
		pe_cfg.busy_enter_pct = 25;
		pe_cfg.busy_exit_pct = 15;
	}

	if (!of_property_read_u32(np, "samsung,single-max-khz", &value) &&
	    value >= 598000 && value <= 2314000)
		pe_cfg.single_khz = value;
	if (!of_property_read_u32(np, "samsung,dual-max-khz", &value) &&
	    value >= 598000 && value <= 2314000)
		pe_cfg.dual_khz = value;
	if (!of_property_read_u32(np, "samsung,triple-max-khz", &value) &&
	    value >= 598000 && value <= 2314000) {
		pe_cfg.triple_khz = value;
		has_triple = true;
	}
	if (!has_triple)
		pe_cfg.triple_khz = pe_cfg.dual_khz;
	if (!of_property_read_u32(np, "samsung,quad-max-khz", &value) &&
	    value >= 598000 && value <= 2314000) {
		pe_cfg.quad_khz = value;
		has_quad = true;
	}
	if (!has_quad &&
	    !of_property_read_u32(np, "samsung,multi-max-khz", &value) &&
	    value >= 598000 && value <= 2314000)
		pe_cfg.quad_khz = value;

	/* Enforce monotonic ordering so bad DT data cannot relax ceilings. */
	if (pe_cfg.dual_khz > pe_cfg.single_khz)
		pe_cfg.dual_khz = pe_cfg.single_khz;
	if (pe_cfg.triple_khz > pe_cfg.dual_khz)
		pe_cfg.triple_khz = pe_cfg.dual_khz;
	if (pe_cfg.quad_khz > pe_cfg.triple_khz)
		pe_cfg.quad_khz = pe_cfg.triple_khz;

	if (!of_property_read_u32(np, "samsung,electrical-budget-mw", &value) &&
	    value <= 10000)
		pe_cfg.power_budget_mw = value;
	if (!of_property_read_u32(np, "samsung,shared-power-pct", &value) &&
	    value <= 100)
		pe_cfg.shared_pct = value;

	of_node_put(np);
}

static unsigned long pe_cpu_util(int cpu)
{
	struct rq *rq;
	unsigned long cap;
	unsigned long util;

	if (!cpu_online(cpu))
		return 0;

	rq = cpu_rq(cpu);
	if (READ_ONCE(rq->rt.rt_nr_running) || READ_ONCE(rq->dl.dl_nr_running))
		return SCHED_CAPACITY_SCALE;

	cap = capacity_orig_of(cpu);
	if (!cap)
		cap = SCHED_CAPACITY_SCALE;

	util = cpu_util(cpu);
	return min_t(unsigned long,
		     div64_u64((u64)util * SCHED_CAPACITY_SCALE, cap),
		     SCHED_CAPACITY_SCALE);
}

static unsigned int pe_envelope(unsigned long *total_util,
				unsigned long *peak_util)
{
	unsigned int busy_count = 0;
	unsigned long enter = SCHED_CAPACITY_SCALE * pe_cfg.busy_enter_pct / 100;
	unsigned long exit = SCHED_CAPACITY_SCALE * pe_cfg.busy_exit_pct / 100;
	int cpu;

	*total_util = 0;
	*peak_util = 0;
	for (cpu = PE_FIRST_CPU; cpu <= PE_LAST_CPU; cpu++) {
		unsigned long util = pe_cpu_util(cpu);
		int idx = cpu - PE_FIRST_CPU;

		*total_util += util;
		*peak_util = max(*peak_util, util);
		if (!cpu_online(cpu))
			pe_busy[idx] = false;
		else if (pe_busy[idx]) {
			if (util <= exit)
				pe_busy[idx] = false;
		} else if (util >= enter) {
			pe_busy[idx] = true;
		}
		busy_count += pe_busy[idx];
	}

	{
		unsigned long now = jiffies;
		unsigned int dt_ms = jiffies_to_msecs(min_t(unsigned long,
							    now - pe_turbo_last_jiffies,
							    msecs_to_jiffies(60000)));
		unsigned int budget_ms = READ_ONCE(turbo_budget_ms);
		unsigned int refill_div = max(1U, READ_ONCE(turbo_refill_div));
		unsigned int resume_ms = min(READ_ONCE(turbo_resume_ms), budget_ms);

		pe_turbo_last_jiffies = now;
		if (!budget_ms) {
			pe_turbo_credits_ms = 0;
			pe_turbo_refill_rem = 0;
			pe_turbo_exhausted = true;
		} else {
			if (pe_turbo_credits_ms > budget_ms)
				pe_turbo_credits_ms = budget_ms;

			if (busy_count == 1 && !pe_turbo_exhausted) {
				if (dt_ms >= pe_turbo_credits_ms) {
					pe_turbo_credits_ms = 0;
					pe_turbo_refill_rem = 0;
					pe_turbo_exhausted = true;
				} else {
					pe_turbo_credits_ms -= dt_ms;
				}
			} else {
				u64 rem = (u64)pe_turbo_refill_rem + dt_ms;
				u32 rem_mod;
				u64 gain = div_u64_rem(rem, refill_div, &rem_mod);

				pe_turbo_refill_rem = rem_mod;
				if (gain >= budget_ms - pe_turbo_credits_ms) {
					pe_turbo_credits_ms = budget_ms;
					pe_turbo_refill_rem = 0;
				} else {
					pe_turbo_credits_ms += (unsigned int)gain;
				}
				if (pe_turbo_credits_ms >= max(1U, resume_ms))
					pe_turbo_exhausted = false;
			}
		}
	}

	if (busy_count >= 4)
		return pe_cfg.quad_khz;
	if (busy_count == 3)
		return pe_cfg.triple_khz;
	if (busy_count == 2)
		return pe_cfg.dual_khz;
	return pe_turbo_exhausted ? pe_cfg.dual_khz : pe_cfg.single_khz;
}

/* Optional model-based cap. Actual guard is the active-core table above. */
static unsigned int pe_budget_limit(unsigned int max_khz,
				    unsigned long total_util,
				    unsigned long peak_util)
{
	int i;

	if (!pe_cfg.power_budget_mw || !total_util)
		return max_khz;

	for (i = (int)CL1_POWER_POINTS - 1; i >= 0; i--) {
		u32 freq = cl1_power_table[i].freq_khz;

		if (freq > max_khz)
			continue;
		if (cl1_estimated_power_mw(freq, total_util, peak_util,
					   pe_cfg.shared_pct) <=
		    pe_cfg.power_budget_mw)
			return freq;
	}

	return cl1_power_table[0].freq_khz;
}

static void pe_workfn(struct work_struct *work)
{
	unsigned int cap;
	unsigned long sum_util, peak_util;
	bool update = false;

	mutex_lock(&pe_lock);
	if (pe_suspended) {
		mutex_unlock(&pe_lock);
		return;
	}

	cap = pe_envelope(&sum_util, &peak_util);
	cap = pe_budget_limit(cap, sum_util, peak_util);
	if (cap != pe_limit_khz) {
		pe_limit_khz = cap;
		update = true;
	}
	mutex_unlock(&pe_lock);

	/* Never hold pe_lock across PM-QoS / cpufreq notifier chains. */
	if (update)
		pm_qos_update_request(&pe_max_qos_req, cap);

	/* Re-arm after pm_qos_update_request() so updates remain strictly ordered. */
	mutex_lock(&pe_lock);
	if (!pe_suspended)
		queue_delayed_work(system_power_efficient_wq, &pe_work, msecs_to_jiffies(PE_INTERVAL_MS));
	mutex_unlock(&pe_lock);
}

static int pe_pm_notifier(struct notifier_block *nb, unsigned long action,
			  void *data)
{
	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		mutex_lock(&pe_lock);
		pe_suspended = true;
		pe_turbo_last_jiffies = jiffies;
		mutex_unlock(&pe_lock);
		/* Drain outside pe_lock so in-flight pe_workfn cannot deadlock. */
		cancel_delayed_work_sync(&pe_work);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		mutex_lock(&pe_lock);
		pe_suspended = false;
		pe_turbo_last_jiffies = jiffies;
		memset(pe_busy, 0, sizeof(pe_busy));
		queue_delayed_work(system_power_efficient_wq, &pe_work, msecs_to_jiffies(PE_INTERVAL_MS));
		mutex_unlock(&pe_lock);
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block pe_pm_nb = {
	.notifier_call = pe_pm_notifier,
};

static int __init power_envelope_init(void)
{
	unsigned int budget_ms = READ_ONCE(turbo_budget_ms);
	unsigned int refill_div = max(1U, READ_ONCE(turbo_refill_div));
	unsigned int resume_ms = min(READ_ONCE(turbo_resume_ms), budget_ms);

	pe_read_dts();
	pe_turbo_credits_ms = budget_ms;
	pe_turbo_last_jiffies = jiffies;
	pe_turbo_exhausted = !budget_ms;
	pe_turbo_refill_rem = 0;
	pe_limit_khz = pe_turbo_exhausted ? pe_cfg.dual_khz : pe_cfg.single_khz;
	pm_qos_add_request(&pe_max_qos_req, PM_QOS_CLUSTER1_FREQ_MAX,
			   pe_limit_khz);
	INIT_DELAYED_WORK(&pe_work, pe_workfn);
	register_pm_notifier(&pe_pm_nb);
	queue_delayed_work(system_power_efficient_wq, &pe_work, msecs_to_jiffies(PE_INTERVAL_MS));
	pr_info("CL1 envelope: 1c=%u 2c=%u 3c=%u 4c=%u kHz budget=%u ms refill=1/%u resume=%u ms\n",
		pe_cfg.single_khz, pe_cfg.dual_khz, pe_cfg.triple_khz,
		pe_cfg.quad_khz, budget_ms, refill_div, resume_ms);
	return 0;
}
late_initcall(power_envelope_init);
