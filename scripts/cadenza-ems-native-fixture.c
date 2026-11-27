// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdbool.h>
#include <limits.h>
#include <stdio.h>

#define min(a, b) ((a) < (b) ? (a) : (b))
#include "util.inc"
#include "native-policy.h"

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
	assert(!ems_lbt_allows(false, false, false, false, false, false));
	assert(ems_lbt_allows(true, false, false, false, false, false));
	assert(ems_lbt_allows(false, true, false, false, false, false));
	assert(ems_lbt_allows(false, false, true, false, false, false));
	assert(ems_lbt_allows(false, false, false, true, false, false));
	assert(ems_lbt_allows(false, false, false, false, true, false));
	assert(ems_lbt_allows(false, false, false, false, false, true));

	puts("PASS: native EMS single PELT signal, fit, Ontime and contention escape");
}
