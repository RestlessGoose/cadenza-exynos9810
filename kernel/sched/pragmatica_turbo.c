// SPDX-License-Identifier: GPL-2.0
#include <linux/cpufreq.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/timekeeping.h>

#include "pragmatica_turbo.h"

/* Model one active core of the costlier class plus cluster shared power. */
static u32 turbo_power(const struct pragmatica_turbo *turbo, u32 khz)
{
	struct pragmatica_opp opp;
	u64 power;

	if (!pragmatica_read_opp(&turbo->domain, khz, &opp))
		return 0;
	power = (u64)max(opp.core[PRAGMATICA_NATIVE],
			 opp.core[PRAGMATICA_COMPAT]) + opp.shared;
	return power <= U32_MAX ? power : 0;
}

static void turbo_prepare(struct pragmatica_turbo *turbo,
			  struct cpufreq_policy *policy, u32 reference)
{
	const struct cpufreq_frequency_table *entry;
	u32 peak = UINT_MAX;
	bool have_reference = false;

	if (turbo->checked || !policy->freq_table ||
	    !pragmatica_read_domain(policy, &turbo->domain))
		return;

	turbo->checked = true;
	if (!turbo->domain.power_uw)
		return;

	turbo->reference_uw = turbo_power(turbo, reference);
	if (!turbo->reference_uw)
		return;

	cpufreq_for_each_valid_entry(entry, policy->freq_table) {
		u32 khz = entry->frequency;

		if (khz == reference)
			have_reference = true;
		/* Reserve OPPs costing twice the reference for peak demand. */
		if (khz > reference &&
		    turbo_power(turbo, khz) >= 2ULL * turbo->reference_uw)
			peak = min(peak, khz);
	}
	if (!have_reference)
		turbo->reference_uw = 0;
	turbo->peak_ceiling = peak == UINT_MAX ? 0 : peak - 1;
}

static u64 turbo_time(u64 credit, u32 power)
{
	return div_u64(credit + power - 1, power);
}

static u64 turbo_rearm_credit(const struct pragmatica_turbo *turbo)
{
	return turbo->capacity * 3 / 4;
}

void pragmatica_turbo_account(struct pragmatica_turbo *turbo, u64 now)
{
	u64 elapsed, room;

	if (!turbo->stamp || now <= turbo->stamp)
		return;
	elapsed = now - turbo->stamp;
	turbo->stamp = now;
	if (turbo->spend_uw) {
		if (elapsed < turbo_time(turbo->credit, turbo->spend_uw)) {
			turbo->credit -= elapsed * turbo->spend_uw;
			return;
		}
		turbo->credit = 0;
		turbo->expired |= !turbo->locked;
		turbo->locked = true;
		turbo->deadline = 0;
		return;
	}

	room = turbo->capacity - turbo->credit;
	if (elapsed >= turbo_time(room, turbo->recharge_uw))
		turbo->credit = turbo->capacity;
	else
		turbo->credit += elapsed * turbo->recharge_uw;
	if (turbo->locked && turbo->credit >= turbo_rearm_credit(turbo)) {
		turbo->locked = false;
		turbo->rearm_at = 0;
	}
}

static void turbo_set_opp(struct pragmatica_turbo *turbo, u32 khz, u64 now)
{
	u32 power = turbo_power(turbo, khz);
	bool was_spending = turbo->spend_uw;

	turbo->applied = khz;
	/* An unmodeled applied OPP must not mint turbo credit. */
	if (!power) {
		turbo->credit = 0;
		turbo->expired |= !turbo->locked;
		turbo->locked = true;
		power = U32_MAX;
	}
	turbo->spend_uw = power - min(power, turbo->reference_uw);
	turbo->deadline = 0;
	turbo->rearm_at = 0;
	if (turbo->spend_uw) {
		if (!turbo->locked)
			turbo->deadline = now +
				turbo_time(turbo->credit, turbo->spend_uw);
		else if (!was_spending)
			turbo->expired = true;
	} else if (turbo->locked) {
		u64 threshold = turbo_rearm_credit(turbo);

		if (turbo->credit >= threshold)
			turbo->locked = false;
		else
			turbo->rearm_at = now +
				turbo_time(threshold - turbo->credit,
					   turbo->recharge_uw);
	}
}

void pragmatica_turbo_applied(struct pragmatica_turbo *turbo, u32 khz, u64 now)
{
	if (!turbo->stamp || turbo->applied == khz)
		return;
	pragmatica_turbo_account(turbo, now);
	turbo_set_opp(turbo, khz, now);
}

static void turbo_profile(struct pragmatica_turbo *turbo,
			  const struct pragmatica_turbo_params *params,
			  unsigned int profile, u32 khz, u64 now)
{
	u64 capacity = (u64)params->capacity_uj * NSEC_PER_SEC;
	pragmatica_turbo_account(turbo, now);
	turbo->credit = turbo->capacity ? min(turbo->credit, capacity) :
					  capacity;
	turbo->capacity = capacity;
	turbo->recharge_uw = params->recharge_mw * 1000;
	turbo->profile = profile;
	turbo->stamp = now;
	turbo_set_opp(turbo, khz, now);
}

unsigned int pragmatica_turbo_limit(struct pragmatica_turbo *turbo,
			struct cpufreq_policy *policy,
			const struct pragmatica_turbo_params *params,
			unsigned int profile,
			const struct pragmatica_demand *demand)
{
	u64 boundary;

	if (!params->reference_khz)
		return 0;

	turbo_prepare(turbo, policy, params->reference_khz);
	if (!turbo->reference_uw)
		return 0;

	if (!turbo->stamp || turbo->profile != profile) {
		/* CPUFreq may publish provisional notifications on a failure. */
		u32 khz = turbo->stamp ? turbo->applied : READ_ONCE(policy->cur);

		turbo_profile(turbo, params, profile, khz, ktime_get_ns());
	} else {
		boundary = turbo->locked ? turbo->rearm_at : turbo->deadline;
		if (boundary) {
			u64 now = ktime_get_ns();

			if (now >= boundary)
				pragmatica_turbo_account(turbo, now);
		}
	}

	if (turbo->locked)
		return params->reference_khz;
	if (!demand->deadline && demand->peak_util * 100ULL <
				 demand->peak_capacity * (u64)params->peak_pct)
		return turbo->peak_ceiling;
	return 0;
}

void pragmatica_turbo_stop(struct pragmatica_turbo *turbo, u64 now)
{
	pragmatica_turbo_account(turbo, now);
	/* Keep the credit but do not charge or refill while stopped. */
	turbo->stamp = 0;
	turbo->deadline = 0;
	turbo->rearm_at = 0;
	turbo->spend_uw = 0;
	turbo->expired = false;
}
