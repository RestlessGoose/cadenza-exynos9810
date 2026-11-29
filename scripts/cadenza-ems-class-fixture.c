// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include "energy.h"

#define U32_MAX UINT32_MAX
#define LOAD_AVG_MAX 47742
#define LOAD_AVG_PERIOD 32
#define WRITE_ONCE(x, v) ((x) = (v))
#define unlikely(x) (x)
#define min(a, b) ((a) < (b) ? (a) : (b))
#define mul_u64_u32_shr(v, n, shift) ((u64)(((__uint128_t)(v) * (n)) >> (shift)))

struct ems_pelt_avg {
	u32 sum[EMS_CLASS_COUNT], avg[EMS_CLASS_COUNT];
};

#include "class-accounting.inc"

static unsigned int fixture_class_capacity[8][EMS_CLASS_COUNT];

#define per_cpu(var, cpu) fixture_class_capacity[cpu]
#define cpumask_weight(ptr) __builtin_popcount((ptr)->bits)
#define for_each_cpu(cpu, ptr) for ((cpu) = 0; (cpu) < 8; (cpu)++) if ((ptr)->bits & (1UL << (cpu)))
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define READ_ONCE(x) (x)
#define ENODEV 19
#define EINVAL 22
#define ENODATA 61
#define pr_info(...) do {} while (0)
#include "class-model.inc"


static void check_history(void)
{
	struct ems_pelt_avg task = {}, leaf = {}, dest = {}, runnable = {};
	u32 prev;

	/* A newly forked task receives its parent's class, with empty history.
	 * Wait time contributes to runnable PELT without contributing to running.
	 */
	ems_pelt_update(&task, EMS_SSE, 0, 1, 50000 * 500);
	ems_pelt_update(&runnable, EMS_SSE, 0, 1, 50000 * 512);
	assert(!task.sum[EMS_USS]);
	assert(runnable.avg[EMS_SSE] > task.avg[EMS_SSE]);

	/* Close the SSE window at exec, then accrue new work in USS only. */
	prev = task.sum[EMS_SSE];
	ems_pelt_update(&task, EMS_USS, 0, 32, 50000 * 300);
	assert(task.avg[EMS_USS] && task.avg[EMS_SSE]);
	assert(task.sum[EMS_SSE] == decay_load(prev, 32));

	/* Migration removes exactly the old buckets and attaches both at the
	 * destination. The first sample on the new cluster uses its own scale.
	 */
	ems_pelt_attach(&leaf, &task);
	ems_pelt_sub(&leaf, EMS_USS, task.sum[EMS_USS]);
	ems_pelt_sub(&leaf, EMS_SSE, task.sum[EMS_SSE]);
	ems_pelt_attach(&dest, &task);
	assert(!leaf.avg[EMS_USS] && !leaf.avg[EMS_SSE]);
	assert(dest.sum[EMS_USS] == task.sum[EMS_USS] && dest.sum[EMS_SSE] == task.sum[EMS_SSE]);

	/* Sleeping/throttled updates contribute no work, and exit is saturating. */
	prev = task.sum[EMS_USS];
	ems_pelt_update(&task, -1, 1000, 32, 1000);
	assert(task.sum[EMS_USS] == decay_load(prev, 32));
	ems_pelt_sub(&dest, EMS_USS, U32_MAX);
	ems_pelt_sub(&dest, EMS_SSE, U32_MAX);
	assert(!dest.sum[EMS_USS] && !dest.sum[EMS_SSE]);

	leaf.sum[EMS_USS] = U32_MAX;
	ems_pelt_attach(&leaf, &task);
	assert(leaf.sum[EMS_USS] == U32_MAX);
}

static void check_energy(void)
{
	struct ems_opp opps[] = {
		{ .freq = 650000, .capacity = 246, .class_capacity = { 246, 238 },
		  .class_core_power = { 100000, 90000 }, .class_shared_power = 40000 },
		{ .freq = 2002000, .capacity = 758, .class_capacity = { 758, 733 },
		  .class_core_power = { 810000, 790000 }, .class_shared_power = 120000 },
		{ .freq = 2704000, .capacity = 1024, .class_capacity = { 1024, 990 },
		  .class_core_power = { 2400000, 2300000 }, .class_shared_power = 250000 },
	};
	struct ems_group group = { .opps = opps, .nr_opps = 3, .ref_freq = 2704000,
				   .calibrated = true };
	struct ems_state_range range;
	struct ems_group_load load = { .active = 1 };
	u64 mixed;

	assert(ems_calibrated_capacity(1794000, EMS_A55_USS_INDEX) == 373);
	assert(ems_calibrated_capacity(2002000, EMS_M3_USS_INDEX) == 758);
	assert(ems_calibrated_capacity(2704000, EMS_M3_SSE_INDEX) == 990);
	assert(!ems_energy_range(&group, 650000, 2002000, &range));
	assert(range.ceiling == 758 && range.last == 1);
	assert(!ems_group_energy(&group, 0, &load));

	load.classes[0].value[EMS_USS] = 246;
	assert(ems_energy_state(&group, &range, &load) == 0);
	assert(ems_group_energy(&group, 0, &load) == 1024 * 140000ULL);
	load.classes[0] = (struct ems_class_util) { .value = { 0, 238 } };
	assert(ems_energy_state(&group, &range, &load) == 0);
	assert(ems_group_energy(&group, 0, &load) == 1024 * 130000ULL);

	load.classes[0] = (struct ems_class_util) { .value = { 123, 119 } };
	assert(ems_uss_util(load.classes[0], opps[0].class_capacity) == 246);
	mixed = 512ULL * (140000 + 130000);
	assert(ems_group_energy(&group, 0, &load) == mixed);
	load.classes[0].value[EMS_SSE]++;
	assert(ems_energy_state(&group, &range, &load) == 1);
	assert(ems_group_energy(&group, 0, &load) < mixed + 512ULL * 10000);

	/* Two full cores, one shared charge. This score does not fit in u32. */
	load.active = 2;
	load.classes[0] = (struct ems_class_util) { .value = { 1024, 0 } };
	load.classes[1] = (struct ems_class_util) { .value = { 0, 990 } };
	assert(ems_energy_state(&group, &range, &load) == 1);
	assert(ems_group_energy(&group, 2, &load) == 1024ULL * (2400000 + 2300000 + 250000));
	assert(ems_group_energy(&group, 2, &load) > U32_MAX);
}

static void check_model(void)
{
	struct ems_model *model = calloc(1, sizeof(*model) + 2 * sizeof(*model->groups));
	struct capacity_state a55_legacy[] = { { 198, 250 } };
	struct capacity_state m3_legacy[] = { { 1024, 500 } };
	struct ems_opp a55 = { .freq = 1794000, .capacity = 198, .core_power = 250,
			       .shared_power = 58 };
	struct ems_opp m3 = { .freq = 2002000, .capacity = 758, .core_power = 1900,
			      .shared_power = 700 };
	unsigned int cpu;

	assert(model);
	model->nr_groups = 2;
	model->groups[0] = (struct ems_group) {
		.possible_cpus = { .bits = 0xf }, .ref_freq = 1794000,
		.core = { .nr_cap_states = 1, .cap_states = a55_legacy },
		.nr_opps = 1, .opps = &a55,
	};
	model->groups[1] = (struct ems_group) {
		.possible_cpus = { .bits = 0xf0 }, .ref_freq = 2704000,
		.core = { .nr_cap_states = 1, .cap_states = m3_legacy },
		.nr_opps = 1, .opps = &m3,
	};
	for (cpu = 0; cpu < 8; cpu++) {
		fixture_class_capacity[cpu][EMS_USS] = cpu < 4 ? 373 : 1024;
		fixture_class_capacity[cpu][EMS_SSE] = cpu < 4 ? 374 : 990;
	}

	/* Unmeasured OPP in either group prevents partial publication. */
	m3.freq++;
	ems_calibrate_model(model);
	assert(!ems_group_calibrated(&model->groups[0]));
	assert(!ems_group_calibrated(&model->groups[1]));
	assert(model->split_status == EMS_SPLIT_MISSING_OPP);
	assert(model->split_failed_group == 1);
	assert(model->groups[1].split_failed_khz == m3.freq);
	assert(model->groups[0].calibrated_opps == 1);
	assert(model->groups[1].calibrated_opps == 0);
	m3.freq--;
	ems_calibrate_model(model);
	assert(ems_group_calibrated(&model->groups[0]));
	assert(ems_group_calibrated(&model->groups[1]));
	assert(model->split_status == EMS_SPLIT_READY);
	assert(model->groups[1].calibrated_opps == 1);
	assert(model->groups[1].split_failed_khz == 0);
	assert(m3.class_capacity[EMS_SSE] == 733);
	assert(a55.class_core_power[EMS_USS] + a55.class_shared_power == 135790);
	assert(a55.class_core_power[EMS_SSE] + a55.class_shared_power == 124761);
	assert(m3.class_core_power[EMS_USS] + m3.class_shared_power == 937696);
	assert(m3.class_core_power[EMS_SSE] + m3.class_shared_power == 921164);
	free(model);
}

int main(void)
{
	check_history();
	check_energy();
	check_model();
	puts("PASS: split PELT history, migration, saturation, shared power and capped OPP scoring");
}
