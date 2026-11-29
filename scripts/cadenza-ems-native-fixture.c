// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>

#define min(a, b) ((a) < (b) ? (a) : (b))
#include "util.inc"
typedef uint64_t u64;
#include "native-policy.h"
#include "energy.h"

struct sched_entity { struct { u64 last_update_time; } avg; };
typedef u64 atomic64_t;
struct signal_struct { atomic64_t ems_band_stage; };
struct task_struct { struct sched_entity se; struct signal_struct *signal; };
struct root_domain { bool overutilized; };
struct rq { struct root_domain *rd; };
static struct root_domain root_state;
static struct rq rq;
static bool native_on, model_ready;
static bool walt_disabled;
static unsigned int sysctl_sched_use_walt_cpu_util, sysctl_sched_use_walt_task_util;
static unsigned int native_calls;
static unsigned int sync_calls;
static int native_cpu;

#define CONFIG_SCHED_EMS 1
#define SCHED_FEAT(name, enabled) enum { default_##name = enabled };
#include "features.h"
#undef SCHED_FEAT

#define CONFIG_SCHED_WALT 1
#define SD_BALANCE_WAKE 1
#define READ_ONCE(x) (x)
#define sched_feat(x) (native_on)
#define EMS_NATIVE 1

const struct ems_model *ems_model_get(void)
{
	static const struct ems_model model;

	return model_ready ? &model : NULL;
}
static bool energy_aware(void) { return true; }
static struct rq *cpu_rq(int cpu) { return &rq; }
static int select_energy_cpu_brute(struct task_struct *p, int cpu, bool sync) { return cpu; }
static void sync_entity_load_avg(struct sched_entity *se)
{
	se->avg.last_update_time++;
	sync_calls++;
}

static int ems_native_wakeup(struct task_struct *p, int cpu, bool sync)
{
	assert(p->se.avg.last_update_time == 1 + sync_calls);
	native_calls++;
	return native_cpu;
}
#include "native-dispatch.inc"

static u64 clock_ns;
static unsigned int available;
static u64 race_value;

static u64 ktime_get_ns(void) { return clock_ns; }
static u64 atomic64_read(const atomic64_t *v) { return *v; }
static u64 atomic64_cmpxchg(atomic64_t *v, u64 old, u64 new)
{
	u64 observed;

	if (race_value) {
		*v = race_value;
		race_value = 0;
	}
	observed = *v;
	if (old == observed)
		*v = new;
	return observed;
}

bool ems_band_stage_available(const struct ems_band_stage *stage)
{
	return stage->cpus.bits & available;
}

#include "band-stage.inc"

static void check_band_lifetime(void)
{
	const struct ems_band_stage stages[] = { { .cpus.bits = 1 }, { .cpus.bits = 2 } };
	const struct ems_model model = { .nr_band_stages = 2, .band_stages = stages };
	struct signal_struct shared = {}, child = {};
	struct task_struct thread_a = { .signal = &shared }, thread_b = { .signal = &shared };
	struct task_struct fork = { .signal = &child };

	clock_ns = EMS_BAND_UPDATE_NS;
	available = 3;
	assert(ems_band_stage(&model, &thread_a) == &stages[0]);
	available = 2;
	assert(ems_band_stage(&model, &thread_b) == &stages[0]);
	assert(ems_band_stage(&model, &fork) == &stages[1]);
	clock_ns += EMS_BAND_UPDATE_NS;
	assert(ems_band_stage(&model, &thread_b) == &stages[1]);
	clock_ns += EMS_BAND_UPDATE_NS;
	available = 0;
	assert(!ems_band_stage(&model, &thread_a));
	available = 3;
	assert(!ems_band_stage(&model, &thread_b));
	clock_ns += EMS_BAND_UPDATE_NS;
	race_value = clock_ns | 2;
	assert(ems_band_stage(&model, &thread_a) == &stages[1]);
	assert(ems_band_stage(&model, &thread_b) == &stages[1]);
}

static void check_policy_owner(void)
{
	struct task_struct task = { .se.avg.last_update_time = 1 };

	rq.rd = &root_state;
	native_on = default_EMS_NATIVE;
	assert(native_on);
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == 0);
	assert(!native_calls); /* No published model. */
	assert(!sync_calls);
	model_ready = true;
	native_cpu = 4;
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == 4);
	assert(dispatch(&task, 0, 2, 0) == -1);
	assert(sync_calls == 1);
	native_cpu = -1;
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == -1);
	sysctl_sched_use_walt_task_util = 1;
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == 0);
	sysctl_sched_use_walt_task_util = 0;
	native_on = false;
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == 0);
	assert(native_calls == 2);
	assert(sync_calls == native_calls);
}

int main(void)
{
	/* An attached task is removed once before adding it to the same rq. */
	assert(ems_remove_util(160UL, 72UL) + 72 == 160);
	assert(ems_remove_util(160UL, 0UL) == 160);
	assert(ems_remove_util(10UL, 30UL) == 0);
	assert(ems_remove_util(0UL, ULONG_MAX) == 0);

	assert(ems_native_fit(80, 60, ems_available_capacity(198, 20, 0)));
	assert(!ems_native_fit(80, 60, ems_available_capacity(198, 59, 0)));
	assert(!ems_native_fit(80, 60, ems_available_capacity(198, 20, 38)));
	assert(!ems_native_fit(1, ULONG_MAX, 640));
	assert(ems_native_fit(50, 100, ems_available_capacity(198, 20, 10)));
	assert(!ems_native_fit(68, 100, ems_available_capacity(198, 20, 10)));
	assert(!ems_available_capacity(198, UINT32_MAX, UINT32_MAX));
	assert(ems_convert_demand(20, 198, 198) == 20);
	assert(ems_convert_demand(20, 198, 373) == 38);
	assert(ems_convert_demand(ULONG_MAX, 198, 373) == 373);
	assert(ems_dl_util(0) == 0 && ems_dl_util(-1) == 0);
	assert(ems_dl_util(10 * 1024) == 10 && ems_dl_util(10 * 1024 + 1) == 11);
	assert(ems_rt_victim_eligible(30, 60, 100, 60, 10, 198));
	assert(!ems_rt_victim_eligible(60, 60, 100, 60, 10, 198));
	assert(!ems_rt_victim_eligible(70, 60, 100, 60, 10, 198));
	assert(!ems_rt_victim_eligible(30, 100, 100, 60, 10, 198));
	assert(!ems_rt_victim_eligible(30, 60, 100, 60, ULONG_MAX, 198));
	assert(ems_rt_lighter(80, 198, 320, 679));
	assert(!ems_rt_lighter(90, 198, 45, 99));

	assert(ems_band_has_room(70, 100, 70));
	assert(ems_band_has_room(0, 100, 0));
	assert(!ems_band_has_room(1, 100, 0));
	assert(!ems_band_has_room(71, 100, 70));
	assert(!ems_band_has_room(0, 0, 70));
	assert(!ems_band_has_room(260, 200, 95));
	assert(ems_band_has_room(260, 400, 70)); /* Aggregate stage. */
	assert(!ems_ontime_mature(0, 20000, 8192));
	assert(!ems_ontime_mature(1, 8191, 8192));
	assert(ems_ontime_mature(1, 8192, 8192));
	assert(ems_ontime_mature(1001, 9192, 8192));
	assert(!ems_ontime_promote(0, 198, 80));
	assert(!ems_ontime_promote(158, 198, 80));
	assert(ems_ontime_promote(159, 198, 80));
	assert(ems_ontime_promote(520, 640, 80));
	assert(!ems_ontime_promote(520, 679, 80));
	assert(!ems_ontime_promote(1024, 0, 80));
	assert(ems_ontime_boundary(111, 373, 29));
	assert(!ems_ontime_boundary(111, 373, 30));
	assert(!ems_ontime_boundary(1024, 373, -1));
	assert(ems_ontime_covered(99, 200, 50));
	assert(!ems_ontime_covered(100, 200, 50));

	assert(ems_ontime_allow_demote_between(90, 90, 198, 80, 1, 300, 640));
	assert(!ems_ontime_allow_demote_between(159, 159, 198, 80, 1, 700, 640));
	assert(ems_ontime_allow_demote_between(159, 159, 198, 80, 2, 700, 640));
	assert(!ems_ontime_allow_demote_between(400, 400, 198, 80, 2, 700, 640));
	assert(ems_ontime_allow_demote_between(0, 0, 198, 80, 1, 700, 640));
	assert(!ems_ontime_allow_demote_between(400, 400, 0, 80, 2, 700, 640));
	assert(ems_ontime_allow_demote_between(150, 200, 198, 80, 2, 400, 0));

	assert(!ems_lbt_pressure(69, 198, 198, true));
	assert(ems_lbt_pressure(70, 198, 198, true));
	assert(!ems_lbt_pressure(158, 198, 198, false));
	assert(ems_lbt_pressure(159, 198, 198, false));
	assert(ems_lbt_pressure(140, 198, 150, false)); /* Reservation. */
	assert(ems_lbt_pressure(0, 0, 0, false)); /* Unknown: defer. */
	assert(!ems_lbt_configured_pressure(69, 198, 198, true, 0));
	assert(ems_lbt_configured_pressure(69, 198, 198, true, 34));
	assert(!ems_lbt_configured_pressure(69, 198, 198, true, 35));
	assert(ems_lbt_configured_pressure(76, 198, 150, false, 50 << 8));
	assert(!ems_lbt_configured_pressure(75, 198, 150, false, 50 << 8));
	assert(ems_lbt_configured_pressure(0, 0, 0, false, 50 << 8));
	assert(ems_lbt_ratio_pressure(1, 500, 0));
	assert(!ems_lbt_ratio_pressure(100, 400, 25));
	assert(ems_lbt_ratio_pressure(101, 400, 25));
	assert(ems_frt_below_ratio(59, 200, 30));
	assert(!ems_frt_below_ratio(60, 200, 30));
	assert(ems_frt_domain_tier(true, true) > ems_frt_domain_tier(false, false));
	assert(ems_frt_domain_tier(true, false) > ems_frt_domain_tier(true, true));
	assert(!ems_lbt_allows(false, false, false, false, false, false));
	assert(ems_lbt_allows(true, false, false, false, false, false));
	assert(ems_lbt_allows(false, true, false, false, false, false));
	assert(ems_lbt_allows(false, false, true, false, false, false));
	assert(ems_lbt_allows(false, false, false, true, false, false));
	assert(ems_lbt_allows(false, false, false, false, true, false));
	assert(ems_lbt_allows(false, false, false, false, false, true));

	check_policy_owner();
	check_band_lifetime();
	puts("PASS: native EMS fit, Ontime, LBT/FRT thresholds and shared band lifetime");
}
