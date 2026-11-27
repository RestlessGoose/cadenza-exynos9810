// SPDX-License-Identifier: GPL-2.0
/* Compile the actual fair/eHMP reason-producing predicates on a host. */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

#include <stdint.h>
typedef uint64_t u64;
#include "native-policy.h"
static unsigned int ems_pressure_ratios(void) { return 0; }

enum cpu_idle_type { CPU_IDLE, CPU_NOT_IDLE, CPU_NEWLY_IDLE };

struct sched_group {
	struct sched_group *next;
};

struct sched_domain {
	struct sched_domain *parent;
	struct sched_group *groups;
	unsigned int flags, imbalance_pct, nr_balance_failed, cache_nice_tries;
};

struct rq {
	struct { unsigned int h_nr_running; } cfs;
	unsigned long cpu_capacity, cpu_capacity_orig;
	bool misfit_task;
};

struct lb_env {
	struct sched_domain *sd;
	enum cpu_idle_type idle;
	int src_cpu, dst_cpu;
	struct rq *src_rq;
	bool ems;
	int busiest_group_type;
};

static struct rq rqs[8];
static bool ehmp, boost, pressure[8];
static unsigned long inactive;
#define group_misfit_task 1
#define READ_ONCE(x) (x)
#define cpu_coregroup_mask(cpu) ((cpu) < 4 ? 0x0f : 0xf0)
#define cpumask_test_cpu(cpu, mask) ((mask) & (1U << (cpu)))
#define cpu_active(cpu) (!cpumask_test_cpu((cpu), inactive))
static int boost_reads;

#define SD_ASYM_PACKING 1
#define unlikely(x) (x)
#define sched_feat(x) ehmp
#define lb_sd_parent(sd) ((sd)->parent && (sd)->parent->groups != (sd)->parent->groups->next)

static struct rq *cpu_rq(int cpu) { return &rqs[cpu]; }
static unsigned long capacity_of(int cpu) { return rqs[cpu].cpu_capacity; }
static unsigned long capacity_orig_of(int cpu) { return rqs[cpu].cpu_capacity_orig; }
static unsigned long cpu_util(int cpu) { return pressure[cpu] ? capacity_orig_of(cpu) : 0; }
static bool cpu_overutilized(int cpu) { return pressure[cpu]; }
static unsigned long global_boost(void)
{
	boost_reads++;
	return boost;
}
static bool check_cpu_capacity(struct rq *rq, struct sched_domain *sd)
{
	return rq->cpu_capacity * sd->imbalance_pct < rq->cpu_capacity_orig * 100;
}

#include "initiation.inc"

static bool previous_admission(struct lb_env *env)
{
	struct sched_domain *sd = env->sd;
	int src = env->src_cpu, dst = env->dst_cpu;
	bool idle_single = env->idle != CPU_NOT_IDLE && rqs[src].cfs.h_nr_running == 1;
	unsigned long s = capacity_of(src), d = capacity_of(dst);
	bool parent = lb_sd_parent(sd);

	if (env->idle == CPU_NEWLY_IDLE && (sd->flags & SD_ASYM_PACKING) && src > dst)
		return true;
	if (idle_single && check_cpu_capacity(&rqs[src], sd) && s * sd->imbalance_pct < d * 100)
		return true;
	if (ehmp && idle_single && !parent && s < d && (pressure[src] || boost))
		return true;
	if (rqs[src].cfs.h_nr_running == 1 && pressure[src] && !pressure[dst]) {
		if (ehmp && parent ? s * sd->imbalance_pct < d * 100 : s < d)
			return true;
	}
	return sd->nr_balance_failed > sd->cache_nice_tries + 2;
}

int main(void)
{
	struct sched_group groups[] = { { &groups[1] }, { &groups[0] } };
	struct sched_domain parent = { .groups = groups };
	struct sched_domain sd = { .imbalance_pct = 125, .cache_nice_tries = 1 };
	struct lb_env env = { &sd, CPU_IDLE, 0, 4, &rqs[0] };
	unsigned int bits, caps, failures, nr, idle;
	static const unsigned long capacities[] = { 150, 198, 400, 640, 679 };

	rqs[0] = (struct rq) { { 1 }, 198, 198 };
	rqs[4] = (struct rq) { { 0 }, 679, 679 };
	ehmp = true;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_NONE);
	pressure[0] = true;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_TOP_PRESSURE);
	assert(boost_reads == 1); /* Only the earlier underutilized case read boost. */
	pressure[0] = false;
	boost = true;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_TOP_BOOST);
	sd.parent = &parent;
	pressure[0] = true;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_UPWARD_PRESSURE);
	rqs[4].cpu_capacity = 198; /* Lower reachable capacity removes promotion. */
	assert(need_active_balance(&env) == ACTIVE_BALANCE_NONE);
	env = (struct lb_env) { &sd, CPU_NOT_IDLE, 5, 4, &rqs[5] };
	rqs[5] = (struct rq) { { 1 }, 530, 679 };
	pressure[5] = true;
	rqs[4].cpu_capacity = 679;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_UPWARD_PRESSURE);
	rqs[4].cpu_capacity = 640;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_NONE);
	env = (struct lb_env) { &sd, CPU_IDLE, 0, 2, &rqs[0] };
	rqs[0].cpu_capacity = 150; /* Effective capacity reduced by reservation. */
	rqs[2].cpu_capacity = 198;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_REDUCED_CAPACITY);
	env.idle = CPU_NOT_IDLE;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_UPWARD_PRESSURE);
	pressure[2] = true;
	sd.nr_balance_failed = 3;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_NONE);
	sd.nr_balance_failed++;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_FAILED_PASSIVE);
	env = (struct lb_env) { &sd, CPU_NEWLY_IDLE, 4, 0, &rqs[4] };
	sd.flags = SD_ASYM_PACKING;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_ASYM_PACKING);

	/* Native misfit supplements, and does not replace, the retry escape. */
	env = (struct lb_env) {
		.sd = &sd, .idle = CPU_NOT_IDLE, .src_cpu = 0, .dst_cpu = 4,
		.src_rq = &rqs[0], .ems = true, .busiest_group_type = group_misfit_task,
	};
	sd.flags = sd.nr_balance_failed = 0;
	rqs[0].misfit_task = true;
	rqs[0].cfs.h_nr_running = 2;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_EMS_MISFIT);
	inactive = 1U << 4;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_NONE);
	sd.nr_balance_failed = 4;
	assert(need_active_balance(&env) == ACTIVE_BALANCE_FAILED_PASSIVE);
	inactive = 0;
	env.ems = false;

	/* The winning label must keep the old predicate, including retry escape. */
	for (bits = 0; bits < 128; bits++)
		for (caps = 0; caps < 25; caps++)
			for (failures = 0; failures < 6; failures++)
				for (nr = 0; nr < 3; nr++)
					for (idle = CPU_IDLE; idle <= CPU_NEWLY_IDLE; idle++) {
						ehmp = bits & 1;
						boost = bits & 2;
						sd.parent = bits & 4 ? &parent : NULL;
						sd.flags = bits & 8 ? SD_ASYM_PACKING : 0;
						env.src_cpu = bits & 16 ? 4 : 0;
						env.dst_cpu = 4 - env.src_cpu;
						env.src_rq = &rqs[env.src_cpu];
						pressure[env.src_cpu] = bits & 32;
						pressure[env.dst_cpu] = bits & 64;
						env.idle = idle;
						sd.nr_balance_failed = failures;
						env.src_rq->cfs.h_nr_running = nr;
						env.src_rq->cpu_capacity = capacities[caps / 5];
						env.src_rq->cpu_capacity_orig =
							env.src_rq->cpu_capacity + 40;
						rqs[env.dst_cpu].cpu_capacity = capacities[caps % 5];
						assert((need_active_balance(&env) != ACTIVE_BALANCE_NONE) ==
						       previous_admission(&env));
					}

	puts("PASS: active-balance initiation attribution and legacy admission equivalence");
}
