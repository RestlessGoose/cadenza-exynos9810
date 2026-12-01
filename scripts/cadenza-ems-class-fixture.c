// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <arpa/inet.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include "energy.h"
#include "native-policy.h"

#define U32_MAX UINT32_MAX
#define SCHED_CAPACITY_SHIFT 10
#define CONFIG_SMP 1
#define CONFIG_SCHED_EMS 1
#define CONFIG_SCHED_EMS_USS_SSE 1
#define WRITE_ONCE(x, v) ((x) = (v))
#define READ_ONCE(x) (x)
#define likely(x) (x)
#define unlikely(x) (x)
#define min(a, b) ((a) < (b) ? (a) : (b))
#define div_u64(a, b) ((a) / (b))
#define div_u64_rem(a, b, r) (*(r) = (a) % (b), (a) / (b))
#define mul_u64_u32_div(a, b, c) ((u64)((__uint128_t)(a) * (b) / (c)))
#define raw_spin_lock(lock) do {} while (0)
#define raw_spin_unlock(lock) do {} while (0)
#define raw_spin_lock_irqsave(lock, flags) do { (flags) = 0; } while (0)
#define raw_spin_unlock_irqrestore(lock, flags) do { (void)(flags); } while (0)
#define lockdep_assert_held(lock) do {} while (0)
#define set_tg_cfs_propagate(cfs_rq) do {} while (0)
#define mul_u64_u32_shr(v, n, shift) ((u64)(((__uint128_t)(v) * (n)) >> (shift)))
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define trace_sched_contrib_scale_f(...) do {} while (0)

struct ems_pelt_avg {
	u32 sum[EMS_CLASS_COUNT];
	u64 avg;
};

struct sched_avg {
	u64 last_update_time, load_sum;
	u32 util_sum, period_contrib;
	unsigned long load_avg, util_avg;
	u32 ems_runnable_sum, ems_runnable_avg;
	struct ems_pelt_avg ems_running, ems_runnable;
};

struct sched_entity {
	struct sched_avg avg;
	bool task;
	unsigned int ems_class;
};

struct task_struct {
	struct sched_entity se;
	const int *sched_class;
};

struct rq {
	u64 clock_task;
	struct task_struct *curr;
};

struct pelt_removed_sums {
	u64 load_sum, util_sum;
	u64 class_sum[EMS_CLASS_COUNT];
};

struct pelt_removed {
	u64 clock;
	bool pending;
	struct pelt_removed_sums sum;
};

struct cfs_rq {
	struct sched_avg avg;
	struct pelt_removed removed;
	u64 runnable_load_sum;
	unsigned long runnable_load_avg;
	u64 throttled_clock_task, throttled_clock_task_time;
	unsigned int throttle_count;
};

static struct rq fixture_rq;
static int fair_sched_class;
static unsigned int ems_freq_scale[8];
static unsigned int ems_cpu_class_capacity[8][EMS_CLASS_COUNT];

#define per_cpu(var, cpu) var[cpu]
#define cpu_rq(cpu) (&fixture_rq)
#define rq_of(cfs_rq) (&fixture_rq)
#define rq_clock_pelt(rq) ((rq)->clock_task)
#define entity_is_task(se) ((se)->task)
#define arch_scale_freq_capacity(sd, cpu) ems_freq_scale[cpu]
#define arch_scale_cpu_capacity(sd, cpu) ems_cpu_class_capacity[cpu][EMS_USS]

#include "pelt.h"

#include "sched-pelt.inc"
#include "class-accounting.inc"

static unsigned int fixture_class_capacity[8][EMS_CLASS_COUNT];

#undef per_cpu
#define per_cpu(var, cpu) fixture_class_capacity[cpu]
#define cpumask_weight(ptr) __builtin_popcount((ptr)->bits)
#define cpumask_clear(ptr) ((ptr)->bits = 0)
#define cpumask_empty(ptr) (!(ptr)->bits)
#define cpumask_subset(a, b) (!((a)->bits & ~(b)->bits))
#define cpumask_intersects(a, b) ((a)->bits & (b)->bits)
#define cpumask_equal(a, b) ((a)->bits == (b)->bits)
#define cpumask_or(d, a, b) ((d)->bits = (a)->bits | (b)->bits)
#define for_each_cpu(cpu, ptr) for ((cpu) = 0; (cpu) < 8; (cpu)++) if ((ptr)->bits & (1UL << (cpu)))
#define __ro_after_init
typedef u32 __be32;
#define be32_to_cpup(p) ntohl(*(p))
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define ENODEV 19
#define EINVAL 22
#define ENODATA 61
#define pr_info(...) do {} while (0)
#include "class-model.inc"
#include "class-dt.inc"


static void check_history(void)
{
	struct ems_pelt_avg task = {}, leaf = {}, dest = {}, runnable = {};
	struct ems_pelt_avg sibling = {}, child = {};
	struct cfs_rq source = {};
	struct sched_avg leaving = {};
	u64 before;
	u32 prev, divider = pelt_divider(&leaving);

	/* A runnable task can wait without accruing running time. */
	ems_pelt_update(&task, EMS_SSE, 1, 50000 * 500, divider);
	ems_pelt_update(&runnable, EMS_SSE, 1, 50000 * 512, divider);
	assert(!task.sum[EMS_USS]);
	assert(ems_pelt_sse(runnable.avg) > ems_pelt_sse(task.avg));

	/* Close the SSE window at exec, then accrue new work in USS only. */
	prev = task.sum[EMS_SSE];
	ems_pelt_update(&task, EMS_USS, 32, 50000 * 300, divider);
	ems_pelt_update(&runnable, EMS_USS, 32, 50000 * 300, divider);
	assert(ems_pelt_uss(task.avg) && ems_pelt_sse(task.avg));
	assert(ems_pelt_uss(runnable.avg) && ems_pelt_sse(runnable.avg));
	assert(task.sum[EMS_SSE] == decay_load(prev, 32));

	/* A forked child starts with independent, empty history. */
	assert(!child.avg && !child.sum[EMS_USS] && !child.sum[EMS_SSE]);
	ems_pelt_update(&child, EMS_USS, 1, 50000 * 100, divider);
	assert(!ems_pelt_sse(child.avg) && ems_pelt_sse(task.avg));

	/* A cgroup move subtracts and reattaches the whole running vector. */
	ems_pelt_attach(&leaf, &task, divider);
	ems_pelt_sub(&leaf, ems_pelt_pair(task.sum[EMS_USS], task.sum[EMS_SSE]), divider);
	ems_pelt_attach(&dest, &task, divider);
	assert(!leaf.avg);
	assert(dest.sum[EMS_USS] == task.sum[EMS_USS] && dest.sum[EMS_SSE] == task.sum[EMS_SSE]);

	/* Drain each deferred removal without disturbing the other entity. */
	ems_pelt_update(&sibling, EMS_SSE, 1, 50000 * 200, divider);
	ems_pelt_attach(&dest, &sibling, divider);
	source.avg.ems_running = dest;
	leaving.ems_running = task;
	pelt_queue_removed(&source.removed, &leaving, true);
	assert(drain_cfs_pelt_removal(&source, 0));
	assert(source.avg.ems_running.avg == sibling.avg);
	leaving.ems_running = sibling;
	pelt_queue_removed(&source.removed, &leaving, true);
	assert(drain_cfs_pelt_removal(&source, 0));
	dest = source.avg.ems_running;
	assert(!dest.avg);

	/* Saturating addition never carries from USS to SSE. */
	before = ems_pelt_add_pair(ems_pelt_pair(U32_MAX, 4), 1, 3);
	assert(ems_pelt_uss(before) == U32_MAX && ems_pelt_sse(before) == 7);
	ems_pelt_sub(&dest, before, divider);
	assert(!dest.avg);

	/* Wakeup ages both signals. A long sleep leaves no prior demand. */
	prev = task.sum[EMS_USS];
	ems_pelt_update(&task, -1, 32, 1000, divider);
	assert(task.sum[EMS_USS] == decay_load(prev, 32));
	ems_pelt_update(&task, -1, 3000, 0, divider);
	ems_pelt_update(&runnable, -1, 3000, 0, divider);
	assert(!task.avg && !runnable.avg);

	leaf.sum[EMS_USS] = U32_MAX;
	ems_pelt_attach(&leaf, &child, divider);
	assert(leaf.sum[EMS_USS] == U32_MAX);
}

static void check_pelt_lifecycle(void)
{
	const u64 period = 1024 * 1024;
	struct task_struct task = {
		.se = { .task = true, .ems_class = EMS_SSE }, .sched_class = &fair_sched_class,
	};
	struct cfs_rq group = {};
	struct sched_avg *avg = &task.se.avg;
	u32 sse_before;

	fixture_rq.curr = &task;
	ems_cpu_class_capacity[0][EMS_USS] = 400;
	ems_cpu_class_capacity[0][EMS_SSE] = 380;
	ems_freq_scale[0] = 1024;
	__update_load_avg(period, 0, avg, 1, true, NULL);
	__update_load_avg(period, 0, &group.avg, 1, true, &group);
	assert(avg->ems_running.avg == group.avg.ems_running.avg);

	/* The actual CFS clock excludes a throttled interval from both signals. */
	group.throttle_count = 1;
	group.throttled_clock_task = period;
	fixture_rq.clock_task = period * 50;
	sse_before = avg->ems_running.sum[EMS_SSE];
	assert(!__update_load_avg(cfs_rq_clock_task(&group), 0, avg, 1, false, NULL));
	assert(avg->ems_running.sum[EMS_SSE] == sse_before);
	assert(avg->ems_runnable.sum[EMS_SSE] == sse_before);
	group.throttle_count = 0;
	group.throttled_clock_task_time = period * 49;

	/* Pre-exec work stays in SSE; resumed running and waiting accrue in USS. */
	task.se.ems_class = EMS_USS;
	fixture_rq.clock_task = period * 51;
	__update_load_avg(cfs_rq_clock_task(&group), 0, avg, 1, true, NULL);
	__update_load_avg(cfs_rq_clock_task(&group), 0, &group.avg, 1, true, &group);
	assert(avg->ems_running.avg == group.avg.ems_running.avg);
	assert(avg->ems_running.sum[EMS_SSE] == decay_load(sse_before, 1));
	assert(avg->ems_running.sum[EMS_USS]);
	fixture_rq.clock_task = period * 52;
	__update_load_avg(cfs_rq_clock_task(&group), 0, avg, 1, false, NULL);
	assert(ems_pelt_uss(avg->ems_runnable.avg) > ems_pelt_uss(avg->ems_running.avg));

	/* A blocked entity adds no demand when wakeup catches up to its queue. */
	fixture_rq.clock_task = period * 4000;
	__update_load_avg(cfs_rq_clock_task(&group), 0, avg, 0, false, NULL);
	assert(!avg->ems_running.avg && !avg->ems_runnable.avg);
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
	const struct ems_limit_sample limits = {
		.policy_min = 650000, .policy_max = 2002000,
		.qos_min = 650000, .qos_max = 2002000, .electrical_max = ~0U,
	};
	struct ems_state_range range;
	struct ems_group_load load = { .active = 1 };
	u64 mixed;

	assert(ems_calibrated_capacity(1794000, 5496, 2704000ULL * 10000) == 373);
	assert(ems_calibrated_capacity(2002000, 10000, 2704000ULL * 10000) == 758);
	assert(ems_calibrated_capacity(2704000, 9671, 2704000ULL * 10000) == 990);
	assert(ems_group_range(&group, &limits, &range) == EMS_LIMIT_OK);
	assert(range.ceiling == 758 && range.last == 1);
	assert(!ems_group_energy(&group, 0, &load));

	/* Mixed occupancy is measured in the capped row's USS units. */
	load.classes[0] = (struct ems_class_util) { .value = { 100, 117 } };
	assert(ems_uss_util_ceil(load.classes[0], opps[range.last].class_capacity) == 221);
	assert(ems_uss_util_ceil(load.classes[0], opps[2].class_capacity) == 222);
	assert(ems_native_fit(416, 221, ems_available_capacity(range.ceiling, 80, 40)));
	assert(!ems_native_fit(417, 221, ems_available_capacity(range.ceiling, 80, 40)));
	assert(ems_ontime_allow_demote_between(174, 176, 222, 80, 1, 650, 638));
	assert(!ems_ontime_allow_demote_between(174, 176, 219, 80, 1, 650, 638));
	assert(ems_ontime_allow_demote_between(174, 176, 219, 80, 2, 650, 638));

	load.classes[0].value[EMS_SSE] = 0;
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
	struct ems_opp a55_floor[] = {
		{ .freq = 208000, .capacity = 22, .core_power = 10, .shared_power = 1 },
		{ .freq = 299000, .capacity = 33, .core_power = 14, .shared_power = 1 },
	};
	struct ems_opp a55_top[] = {
		{ .freq = 1950000, .capacity = 215, .core_power = 318, .shared_power = 74 },
		{ .freq = 2002000, .capacity = 221, .core_power = 348, .shared_power = 81 },
	};
	unsigned int cpu;

	assert(model);
	model->nr_groups = 2;
	model->groups[0] = (struct ems_group) {
		.possible_cpus = { .bits = 0xf }, .ref_freq = 2002000,
		.core = { .nr_cap_states = 1, .cap_states = a55_legacy },
		.nr_opps = 1, .opps = &a55,
	};
	model->groups[1] = (struct ems_group) {
		.possible_cpus = { .bits = 0xf0 }, .ref_freq = 2704000,
		.core = { .nr_cap_states = 1, .cap_states = m3_legacy },
		.nr_opps = 1, .opps = &m3,
	};
	for (cpu = 0; cpu < 8; cpu++) {
		fixture_class_capacity[cpu][EMS_USS] = cpu < 4 ? 416 : 1024;
		fixture_class_capacity[cpu][EMS_SSE] = cpu < 4 ? 417 : 990;
	}

	ems_calibrate_model(model);
	assert(model->split_status == EMS_SPLIT_DT_MISSING);
	calibration = fixture_calibration;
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
	assert(a55.class_capacity[EMS_USS] == 373 && a55.class_capacity[EMS_SSE] == 374);
	assert(m3.class_core_power[EMS_USS] + m3.class_shared_power == 937696);
	assert(m3.class_core_power[EMS_SSE] + m3.class_shared_power == 921164);

	m3.freq = 598000;
	m3.capacity = 226;
	ems_calibrate_model(model);
	assert(model->split_status == EMS_SPLIT_READY);
	assert(m3.class_capacity[EMS_USS] == 226);
	assert(m3.class_capacity[EMS_SSE] == 219);
	assert(m3.class_core_power[EMS_USS] + m3.class_shared_power == 137275);
	assert(m3.class_core_power[EMS_SSE] + m3.class_shared_power == 124912);

	model->groups[0].opps = a55_floor;
	model->groups[0].nr_opps = 2;
	ems_calibrate_model(model);
	assert(model->split_status == EMS_SPLIT_READY);
	assert(model->groups[0].calibrated_opps == 2);
	assert(a55_floor[0].class_capacity[EMS_USS] == 43 && a55_floor[0].class_capacity[EMS_SSE] == 43);
	assert(a55_floor[1].class_capacity[EMS_USS] == 62 && a55_floor[1].class_capacity[EMS_SSE] == 62);
	assert(a55_floor[0].class_core_power[EMS_USS] + a55_floor[0].class_shared_power == 5655);
	assert(a55_floor[0].class_core_power[EMS_SSE] + a55_floor[0].class_shared_power == 5997);
	assert(a55_floor[1].class_core_power[EMS_USS] + a55_floor[1].class_shared_power == 8129);
	assert(a55_floor[1].class_core_power[EMS_SSE] + a55_floor[1].class_shared_power == 8620);

	/* Either new row can be missing without invalidating the fixed reference. */
	model->groups[0].opps = a55_top;
	model->groups[0].nr_opps = 1;
	ems_calibrate_model(model);
	assert(model->split_status == EMS_SPLIT_READY && model->groups[0].calibrated_opps == 1);
	assert(a55_top[0].class_capacity[EMS_USS] == 405 && a55_top[0].class_capacity[EMS_SSE] == 406);
	model->groups[0].opps = &a55_top[1];
	ems_calibrate_model(model);
	assert(model->split_status == EMS_SPLIT_READY && model->groups[0].calibrated_opps == 1);
	assert(a55_top[1].class_capacity[EMS_USS] == 416 && a55_top[1].class_capacity[EMS_SSE] == 417);
	model->groups[0].opps = a55_top;
	model->groups[0].nr_opps = 2;
	ems_calibrate_model(model);
	assert(model->split_status == EMS_SPLIT_READY && model->groups[0].calibrated_opps == 2);
	assert(a55_top[0].class_core_power[EMS_USS] + a55_top[0].class_shared_power == 172340);
	assert(a55_top[0].class_core_power[EMS_SSE] + a55_top[0].class_shared_power == 158342);
	assert(a55_top[1].class_core_power[EMS_USS] + a55_top[1].class_shared_power == 188738);
	assert(a55_top[1].class_core_power[EMS_SSE] + a55_top[1].class_shared_power == 173408);
	free(model);
}

static void check_calibration(void)
{
	struct ems_calibration data = fixture_calibration;
	cpumask_t possible = { .bits = 0xff };
	struct ems_calibration_group group = {};
	__be32 cells[] = { htonl(2704000), htonl(2664991), htonl(2522351) };

	assert(!ems_decode_calibration_rows(NULL, 0, &group));
	assert(!ems_decode_calibration_rows(cells, -1, &group));
	assert(!ems_decode_calibration_rows(cells, sizeof(cells) - 1, &group));
	assert(!ems_decode_calibration_rows(cells, sizeof(cells) * 33, &group));
	assert(ems_decode_calibration_rows(cells, sizeof(cells), &group));
	assert(group.count == 1 && group.rows[0].freq == 2704000);
	assert(group.rows[0].aggregate[EMS_USS] == 2664991);
	assert(group.rows[0].aggregate[EMS_SSE] == 2522351);

	assert(ems_validate_calibration(&data, &possible));
	data.norm_freq = 0;
	assert(!ems_validate_calibration(&data, &possible));
	data = fixture_calibration;
	data.norm_index++;
	assert(!ems_validate_calibration(&data, &possible));
	data = fixture_calibration;
	data.groups[0].index[EMS_SSE] = 0;
	assert(!ems_validate_calibration(&data, &possible));
	data = fixture_calibration;
	data.groups[1].cpus.bits = 0x78;
	assert(!ems_validate_calibration(&data, &possible));
	data = fixture_calibration;
	data.groups[0].rows[1] = data.groups[0].rows[0];
	assert(!ems_validate_calibration(&data, &possible));
	data = fixture_calibration;
	data.groups[1].rows[0].aggregate[EMS_USS] = 0;
	assert(!ems_validate_calibration(&data, &possible));
	data = fixture_calibration;
	data.groups[1].count--;
	assert(!ems_validate_calibration(&data, &possible));
	data = fixture_calibration;
	data.groups[1].count = EMS_CALIBRATION_MAX_OPPS + 1;
	assert(!ems_validate_calibration(&data, &possible));
}

int main(void)
{
	check_history();
	check_pelt_lifecycle();
	check_energy();
	check_calibration();
	check_model();
	puts("PASS: split PELT history, migration, saturation, shared power and capped OPP scoring");
}
