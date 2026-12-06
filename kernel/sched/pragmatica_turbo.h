/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_PRAGMATICA_TURBO_H
#define _SCHED_PRAGMATICA_TURBO_H

#include "cpufreq_pragmatica.h"

struct pragmatica_turbo_params {
	u32 reference_khz, capacity_uj, recharge_mw, peak_pct;
};

struct pragmatica_turbo {
	struct pragmatica_domain domain;
	/* Credit units are µW·ns, so short updates retain fractional µJ. */
	u64 credit, capacity, stamp, deadline, rearm_at;
	u32 reference_uw, recharge_uw, spend_uw, peak_ceiling;
	u32 applied, profile;
	bool checked, locked, expired;
};

unsigned int pragmatica_turbo_limit(struct pragmatica_turbo *turbo,
			struct cpufreq_policy *policy,
			const struct pragmatica_turbo_params *params,
			unsigned int profile,
			const struct pragmatica_demand *demand);
void pragmatica_turbo_account(struct pragmatica_turbo *turbo, u64 now);
void pragmatica_turbo_applied(struct pragmatica_turbo *turbo, u32 khz, u64 now);
void pragmatica_turbo_stop(struct pragmatica_turbo *turbo, u64 now);

#endif
