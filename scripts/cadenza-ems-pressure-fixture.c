// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t u64;
struct sched_domain_shared { u64 ems_pressure_events, ems_pressure_scanned; };
struct sched_domain { unsigned int flags; struct sched_domain_shared *shared; };

#define SD_OVERLAP 1
#define atomic64_read_acquire(ptr) (*(ptr))
#define atomic64_read(ptr) (*(ptr))
#define atomic64_inc_return(ptr) (++*(ptr))
#define atomic64_set_release(ptr, val) (*(ptr) = (val))

#include "pressure.inc"

int main(void)
{
	struct sched_domain_shared shared = {}, rebuilt = {};
	struct sched_domain local = { .shared = &shared };
	struct sched_domain sibling = { .shared = &shared };
	struct sched_domain overlap = { .flags = SD_OVERLAP, .shared = &shared };
	struct sched_domain fresh = { .shared = &rebuilt };
	u64 before_busy, before_clear;

	assert(!ems_domain_busy(NULL));
	assert(!ems_domain_busy(&local));
	before_busy = ems_pressure_snapshot(&local);
	ems_pressure_scan(&sibling, before_busy, true, false);
	assert(ems_domain_busy(&local) && ems_domain_busy(&sibling));
	assert(!ems_domain_busy(&overlap) && !ems_domain_busy(&fresh));

	ems_pressure_scan(&local, before_busy, false, true);
	assert(ems_domain_busy(&local)); /* A positive event raced the quiet scan. */
	before_clear = ems_pressure_snapshot(&local);
	ems_pressure_scan(&local, before_clear, false, false);
	assert(ems_domain_busy(&local)); /* Partial results cannot clear it. */
	ems_pressure_scan(&local, before_clear, false, true);
	assert(!ems_domain_busy(&sibling));

	ems_pressure_scan(&local, before_busy, false, true);
	assert(ems_domain_busy(&sibling)); /* An older ack is conservative. */
	ems_pressure_scan(&sibling, before_clear, false, true);
	assert(!ems_domain_busy(&local));
	puts("PASS: shared LBT pressure, concurrent publication, partial scans and rebuild");
}
