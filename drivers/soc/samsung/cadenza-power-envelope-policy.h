/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __CADENZA_POWER_ENVELOPE_POLICY_H
#define __CADENZA_POWER_ENVELOPE_POLICY_H

#define CADENZA_PE_MAX_CPUS 4
#define PE_OCP_LIMIT 2106000U
#define PE_SAMPLE_MS 100
#define PE_RECOVERY_US 1000000U

struct pe_recovery {
	unsigned long long start, end, idle[CADENZA_PE_MAX_CPUS];
	unsigned int low_us;
};

/*
 * Require a full second (ten nominal windows) below a quarter of one
 * core across the entire cluster. A migrating load cannot dilute its
 * busy time across idle siblings. Never credit a long observation gap.
 */
static inline bool pe_low_load(struct pe_recovery *r,
			       unsigned long long start, unsigned long long now,
			       const unsigned long long *idle, unsigned int nr)
{
	/* Bound busy time from above and credit only fully observed time. */
	unsigned long long elapsed = now - r->start, busy = 0;
	unsigned long long credit = start - r->end;
	bool valid = nr && nr <= CADENZA_PE_MAX_CPUS;
	bool low = r->end && credit && credit <= elapsed &&
		   elapsed <= 2 * PE_SAMPLE_MS * 1000;
	unsigned int i;

	for (i = 0; valid && i < nr; i++) {
		unsigned long long delta = idle[i] - r->idle[i];

		if (idle[i] == ~0ULL)
			valid = false;
		if (delta > elapsed)
			low = false;
		if (low)
			busy += elapsed - delta;
		r->idle[i] = idle[i];
	}
	r->start = start;
	r->end = valid ? now : 0;
	if (!valid || !low || busy * 4 > credit)
		r->low_us = 0;
	else
		r->low_us += credit;
	return r->low_us >= PE_RECOVERY_US;
}

static inline bool cadenza_pe_limits_valid(const unsigned int *limits)
{
	return limits[0] && limits[1] >= limits[2] && limits[2] >= limits[3] &&
	       limits[3] >= limits[4] && limits[4] && limits[0] == limits[4];
}

static inline unsigned int cadenza_pe_limit(const unsigned int *limits,
					   unsigned int count,
					   unsigned int safe_limit, bool conservative)
{
	if (conservative || !count || count > CADENZA_PE_MAX_CPUS)
		return safe_limit;
	return limits[count];
}

static inline bool cadenza_pe_rate_safe(unsigned long rate, unsigned int ceiling)
{
	return rate && rate <= ceiling;
}

#endif
