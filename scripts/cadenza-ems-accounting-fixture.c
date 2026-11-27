// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t u64;
typedef uint32_t u32;
struct sched_avg { u32 ems_runnable_sum, ems_runnable_avg; };

#define LOAD_AVG_MAX 47742
#define LOAD_AVG_PERIOD 32
#define unlikely(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define mul_u64_u32_shr(v, n, shift) ((u64)((__uint128_t)(v) * (n) >> (shift)))

#include "accounting.inc"

int main(void)
{
	struct sched_avg a = {}, b = {};
	u32 before;

	/* A full-capacity interval and the same interval at half frequency. */
	ems_accumulate_runnable(&a, true, 0, 0, 1024 * 1024);
	ems_accumulate_runnable(&b, true, 0, 0, 512 * 1024);
	assert(a.ems_runnable_sum == 2 * b.ems_runnable_sum);
	assert(a.ems_runnable_avg == 0);

	/* Sleep and migration-ageing add nothing even with a nonzero interval. */
	before = a.ems_runnable_sum;
	ems_accumulate_runnable(&a, false, 1024, 32, 1024);
	assert(a.ems_runnable_sum == decay_load(before, 32));
	assert(a.ems_runnable_avg == a.ems_runnable_sum / LOAD_AVG_MAX);

	/* Waiting accrues unweighted work, unlike a blocked interval. */
	b = a;
	ems_accumulate_runnable(&a, true, 1024, 1, 8000);
	ems_accumulate_runnable(&b, false, 1024, 1, 8000);
	assert(a.ems_runnable_sum > b.ems_runnable_sum);

	ems_accumulate_runnable(&a, false, 0, 2048, 0);
	assert(!a.ems_runnable_sum && !a.ems_runnable_avg);
	puts("PASS: EMS task runnable accounting, frequency scale and blocked decay");
}
