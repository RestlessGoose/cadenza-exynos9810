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

struct task_struct { int unused; };
struct root_domain { bool overutilized; };
struct rq { struct root_domain *rd; };
static struct root_domain root_state;
static struct rq rq;
static bool native_on, ehmp_on, model_ready;
static bool walt_disabled;
static unsigned int sysctl_sched_use_walt_cpu_util, sysctl_sched_use_walt_task_util;
static unsigned int native_calls, legacy_calls;
static int native_cpu;

#define CONFIG_SCHED_EMS 1
#define SCHED_FEAT(name, enabled) enum { default_##name = enabled };
#include "features.h"
#undef SCHED_FEAT

#define CONFIG_SCHED_WALT 1
#define SD_BALANCE_WAKE 1
#define READ_ONCE(x) (x)
#define sched_feat(x) ((x) == 1 ? native_on : ehmp_on)
#define EMS_NATIVE 1
#define EXYNOS_HMP 2

static bool ems_model_get(void) { return model_ready; }
static bool energy_aware(void) { return true; }
static struct rq *cpu_rq(int cpu) { return &rq; }
static int select_energy_cpu_brute(struct task_struct *p, int cpu, bool sync) { return cpu; }
static int ems_native_wakeup(struct task_struct *p, int cpu, bool sync)
{
	native_calls++;
	return native_cpu;
}
static int exynos_select_cpu(struct task_struct *p, int cpu, bool sync, int flags)
{
	legacy_calls++;
	return 5;
}

#include "native-dispatch.inc"

static void check_policy_owner(void)
{
	struct task_struct task;

	rq.rd = &root_state;
	native_on = default_EMS_NATIVE;
	ehmp_on = default_EXYNOS_HMP;
#ifdef CONFIG_SCHED_EHMP
	assert(!native_on && ehmp_on);
#else
	assert(native_on && !ehmp_on);
#endif
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == (ehmp_on ? 5 : 0));
	model_ready = true;
	native_cpu = 4;
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == (ehmp_on ? 5 : 4));
	native_on = true;
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == 4);
	assert(dispatch(&task, 0, 2, 0) == -1); /* Fork/exec use generic. */
	native_cpu = -1;
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == -1);
	sysctl_sched_use_walt_task_util = 1;
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == (ehmp_on ? 5 : 0));
	sysctl_sched_use_walt_task_util = 0;
	native_on = false;
	assert(dispatch(&task, 0, SD_BALANCE_WAKE, 0) == (ehmp_on ? 5 : 0));
	assert(legacy_calls == (ehmp_on ? 4 : 0));
}

int main(void)
{
	/* An attached task is removed once before adding it to the same rq. */
	assert(ems_remove_util(160UL, 72UL) + 72 == 160);
	assert(ems_remove_util(160UL, 0UL) == 160);
	assert(ems_remove_util(10UL, 30UL) == 0);
	assert(ems_remove_util(0UL, ULONG_MAX) == 0);

	assert(ems_native_fit(80, 60, 20, 198, 198));
	assert(!ems_native_fit(80, 60, 59, 198, 198)); /* RT ceiling */
	assert(!ems_native_fit(80, 60, 0, 140, 198)); /* DL/fair reservation */
	assert(!ems_native_fit(1, ULONG_MAX, 0, 640, 679));
	assert(!ems_native_fit(1, 0, ULONG_MAX, 640, 679));
	assert(ems_rt_fits(50, 100, 20, 10, 198));
	assert(!ems_rt_fits(68, 100, 20, 10, 198));
	assert(!ems_rt_fits(1, 0, 0, ULONG_MAX, 198));
	assert(!ems_rt_fits(1, ULONG_MAX, 0, 0, 198));
	assert(!ems_rt_fits(1, 0, ULONG_MAX, 0, 198));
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

	assert(ems_ontime_allow_demote(90, 198, 80, 1, 300, 640));
	assert(!ems_ontime_allow_demote(159, 198, 80, 1, 700, 640));
	assert(ems_ontime_allow_demote(159, 198, 80, 2, 700, 640));
	assert(!ems_ontime_allow_demote(400, 198, 80, 2, 700, 640));
	assert(ems_ontime_allow_demote(0, 198, 80, 1, 700, 640));
	assert(ems_ontime_allow_demote(400, 0, 80, 2, 700, 640));
	assert(ems_ontime_allow_demote(400, 198, 80, 2, 700, 0));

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
	assert(!ems_lbt_allows(false, false, false, false, false, false));
	assert(ems_lbt_allows(true, false, false, false, false, false));
	assert(ems_lbt_allows(false, true, false, false, false, false));
	assert(ems_lbt_allows(false, false, true, false, false, false));
	assert(ems_lbt_allows(false, false, false, true, false, false));
	assert(ems_lbt_allows(false, false, false, false, true, false));
	assert(ems_lbt_allows(false, false, false, false, false, true));

	check_policy_owner();
	puts("PASS: native EMS single PELT signal, fit, Ontime and contention escape");
}
