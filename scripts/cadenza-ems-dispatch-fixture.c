// SPDX-License-Identifier: GPL-2.0
/* Host fixture for the production eHMP dispatcher extracted by the runner. */
#include <assert.h>
#include <stdio.h>

#include "placement.h"

#define CONFIG_SCHED_EMS 1
#define CONFIG_SCHED_DEBUG 1
#define CONFIG_CGROUP_SCHEDTUNE 1
#define SD_BALANCE_WAKE 1
#define SD_BALANCE_FORK 2
#define SD_BALANCE_EXEC 4
#define NOT_ONTIME 1
#define READ_ONCE(x) (x)

struct task_struct { int pid, flags, load; };
struct sched_domain { int id; };
struct boost_trigger { int trigger, boost_val; };
static struct sched_domain domain, rebuilt;
static struct sched_domain *sd_ea = &domain;
static struct { bool overutilized; } root;
static struct { __typeof__(root) *rd; } rq = { &root };
static int sysctl_sched_sync_hint_enable = 1, up_threshold = 20;
static bool ENERGY_AWARE = true, EMS_SHADOW, EMS_ACTIVE;
static int boost;
static bool prefer, trigger, override, invalid, flip_ontime, rebuild;
static bool choice_enabled, shadow_enabled, timing_enabled;
static enum ems_shadow_reason decline;
static int ehmp_target = 3;
static struct {
	int ehmp, ems, ontime, shadow, clocks, active_time, ehmp_time, fallback_time;
	int choices, limits, outcome, reason, raw, candidate, e, target;
} counts;

#define sched_feat(x) (x)
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
#define rcu_dereference(x) (x)
#define per_cpu(x, cpu) (x)
#define cpu_rq(cpu) (&rq)
#define cpu_selected(cpu) ((cpu) >= 0)
#define tsk_cpus_allowed(p) (0)
#define cpumask_test_cpu(cpu, mask) (true)
#define ontime_flag(p) ((p)->flags)
#define ontime_load_avg(p) ((p)->load)

static unsigned long boosted_task_util(struct task_struct *p) { return 10; }
static int schedtune_task_boost(struct task_struct *p) { return boost; }
static int schedtune_prefer_idle(struct task_struct *p) { return prefer; }
static int smp_processor_id(void) { return 2; }
static bool check_boost_trigger(struct task_struct *p, struct boost_trigger *t) { return trigger; }
static int find_boost_target(struct sched_domain *sd, struct task_struct *p,
			     unsigned long u, struct boost_trigger *t) { return 5; }
static int find_prefer_idle_target(struct sched_domain *sd, struct task_struct *p,
				   unsigned long u) { return 6; }

static int select_energy_cpu(struct sched_domain *sd, struct task_struct *p,
			      int prev, int flag, bool boost)
{
	counts.ehmp++;
	return ehmp_target;
}

static int ontime_wakeup(struct task_struct *p, int cpu)
{
	counts.ontime++;
	return override ? 7 : cpu;
}

void ems_select_placement(struct sched_domain *sd, struct task_struct *p,
			  int prev, int ehmp, bool report,
			  struct ems_placement_result *r)
{
	assert(ehmp == -1 && !report);
	counts.ems++;
	r->reason = decline;
	if (!decline) {
		r->raw_cpu = 4;
		r->cpu = 1;
	}
	if (flip_ontime)
		p->load = up_threshold + 1;
	if (rebuild)
		sd_ea = &rebuilt;
}

bool ems_placement_valid(struct sched_domain *sd, struct task_struct *p,
			 int prev, const struct ems_placement_result *r)
{
	return !invalid;
}

void ems_shadow_wakeup(struct sched_domain *sd, struct task_struct *p, int prev, int ehmp)
{
	assert(counts.ontime == 1);
	counts.shadow += shadow_enabled;
}

static bool trace_ems_energy_timing_enabled(void) { return timing_enabled; }
static u64 sched_clock(void) { return ++counts.clocks; }

static void trace_ems_energy_timing(int pid, enum ems_energy_path path, u64 ns)
{
	assert(timing_enabled && ns == 1);
	if (path == EMS_ENERGY_ACTIVE)
		counts.active_time++;
	else if (path == EMS_ENERGY_EHMP_FALLBACK)
		counts.fallback_time++;
	else
		counts.ehmp_time++;
}

static void trace_ems_active_choice(struct task_struct *p, int prev, int ehmp, int target,
				    enum ems_active_outcome outcome,
				    const struct ems_placement_result *r)
{
	if (!choice_enabled)
		return;
	counts.choices++;
	counts.outcome = outcome;
	counts.reason = r->reason;
	counts.raw = r->raw_cpu;
	counts.candidate = r->cpu;
	counts.e = ehmp;
	counts.target = target;
}

static void trace_ems_shadow_limits(int pid, const struct ems_limit_sample *limits)
{
	counts.limits++;
}

#include "dispatcher.inc"

static void run(struct task_struct *p, int sync, int flags, int cpu,
		int ems, int ehmp, int ontime, int shadow)
{
	counts = (__typeof__(counts)){};
	assert(exynos_select_cpu(p, 0, sync, flags) == cpu);
	assert(counts.ems == ems && counts.ehmp == ehmp &&
	       counts.ontime == ontime && counts.shadow == shadow);
}

int main(void)
{
	struct task_struct p = { .flags = NOT_ONTIME, .load = 20 };

	run(&p, 0, SD_BALANCE_WAKE, 3, 0, 1, 1, 0);
	EMS_SHADOW = shadow_enabled = true;
	run(&p, 0, SD_BALANCE_WAKE, 3, 0, 1, 1, 1);
	EMS_ACTIVE = true;
	run(&p, 0, SD_BALANCE_WAKE, 1, 1, 0, 0, 0);
	assert(!counts.choices && !counts.clocks);
	choice_enabled = timing_enabled = true;
	run(&p, 0, SD_BALANCE_WAKE, 1, 1, 0, 0, 0);
	assert(counts.outcome == EMS_ACTIVE_ACCEPTED && counts.choices == 1 &&
	       counts.raw == 4 && counts.candidate == 1 && counts.e == -1 &&
	       counts.target == 1 && counts.clocks == 2 && counts.active_time == 1);
	EMS_ACTIVE = false;
	run(&p, 0, SD_BALANCE_WAKE, 3, 0, 1, 1, 1);
	assert(counts.ehmp_time == 1 && !counts.choices);
	EMS_ACTIVE = true;
	for (decline = EMS_SHADOW_NO_MODEL; decline <= EMS_SHADOW_SNAPSHOT_CHANGED; decline++) {
		run(&p, 0, SD_BALANCE_WAKE, 3, 1, 1, 1, 0);
		assert(counts.outcome == EMS_ACTIVE_DECLINED && counts.candidate == -1 &&
		       counts.reason == decline && counts.e == 3 && counts.target == 3 &&
		       counts.active_time == 1 && counts.fallback_time == 1 &&
		       counts.limits == (decline == EMS_SHADOW_NO_LIMITS));
	}
	decline = EMS_SHADOW_SELECTED;
	invalid = true;
	run(&p, 0, SD_BALANCE_WAKE, 3, 1, 1, 1, 0);
	assert(counts.outcome == EMS_ACTIVE_INVALID && counts.target == 3);
	invalid = false; rebuild = true;
	run(&p, 0, SD_BALANCE_WAKE, 3, 1, 1, 1, 0);
	assert(counts.outcome == EMS_ACTIVE_INVALID);
	rebuild = false; sd_ea = &domain;
	flip_ontime = override = true;
	run(&p, 0, SD_BALANCE_WAKE, 7, 1, 1, 1, 0);
	assert(counts.outcome == EMS_ACTIVE_ONTIME_OVERRIDE && counts.target == 7);
	flip_ontime = false;
	run(&p, 0, SD_BALANCE_WAKE, 7, 0, 1, 1, 0);
	assert(counts.outcome == EMS_ACTIVE_ONTIME_BYPASS && !counts.active_time);
	p.flags = 2; p.load = 0;
	run(&p, 0, SD_BALANCE_WAKE, 7, 0, 1, 1, 0);
	assert(counts.outcome == EMS_ACTIVE_ONTIME_BYPASS);

	p.flags = NOT_ONTIME; override = false;
	run(&p, 0, SD_BALANCE_FORK, 3, 0, 1, 1, 0);
	run(&p, 0, SD_BALANCE_EXEC, 3, 0, 1, 1, 0);
	run(&p, 1, SD_BALANCE_WAKE, 2, 0, 0, 0, 0);
	boost = 10;
	run(&p, 0, SD_BALANCE_WAKE, 3, 0, 1, 1, 0);
	boost = -10;
	run(&p, 0, SD_BALANCE_WAKE, 3, 0, 1, 1, 1);
	boost = 0; trigger = true;
	run(&p, 0, SD_BALANCE_WAKE, 5, 0, 0, 1, 0);
	trigger = false; prefer = true;
	run(&p, 0, SD_BALANCE_WAKE, 6, 0, 0, 1, 0);
	prefer = false; root.overutilized = true;
	run(&p, 0, SD_BALANCE_WAKE, -1, 0, 0, 1, 0);
	root.overutilized = false; sd_ea = NULL;
	run(&p, 0, SD_BALANCE_WAKE, -1, 0, 0, 0, 0);
	sd_ea = &domain; ehmp_target = -1; decline = EMS_SHADOW_NO_MODEL;
	run(&p, 0, SD_BALANCE_WAKE, -1, 1, 1, 1, 0);
	assert(counts.target == -1); /* fair dispatcher still performs its fallback */
	puts("PASS: EMS activation, attribution, timing, ontime ordering, and eHMP fallback");
	return 0;
}
