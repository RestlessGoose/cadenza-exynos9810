/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __CADENZA_POWER_ENVELOPE_POLICY_H
#define __CADENZA_POWER_ENVELOPE_POLICY_H

#define CADENZA_PE_MAX_CPUS 4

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
