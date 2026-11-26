// SPDX-License-Identifier: GPL-2.0
/* Host-side checks for the real observer's read-only predicates. */
#include <assert.h>
#include <limits.h>
#include <stdio.h>

#include "energy.h"

struct rq {
	int cpu;
	const void *rd;
};

struct sched_domain {
	cpumask_t span;
};

struct task_struct {
	bool queued, running;
	int cpu;
	cpumask_t allowed;
};

static cpumask_t active = { 0xff }, online = { 0xff };

#define READ_ONCE(x) (x)
#define cpu_of(rq) ((rq)->cpu)
#define task_cpu(p) ((p)->cpu)
#define task_on_rq_queued(p) ((p)->queued)
#define task_running(rq, p) ((p)->running)
#define tsk_cpus_allowed(p) (&(p)->allowed)
#define sched_domain_span(sd) (&(sd)->span)
#define cpumask_test_cpu(cpu, mask) ((mask)->bits & (1UL << (cpu)))
#define cpu_active(cpu) cpumask_test_cpu(cpu, &active)
#define cpu_online(cpu) cpumask_test_cpu(cpu, &online)

#include "balance.inc"

int main(void)
{
	struct sched_domain sd = { .span = { 0xff } };
	struct rq src = { 2, &sd }, dst = { 3, &sd };
	struct task_struct task = { true, false, 2, { 0xff } };
	struct ems_balance_sample sample = {
		.ceiling = 198, .fair_capacity = 198, .task_util = 60,
	};
	unsigned int original = 1024;

	/* Same-cluster idle and busy destinations. */
	assert(ems_balance_eligible(&sd, &task, &src, &dst));
	assert(ems_balance_fit(&sample) == EMS_BALANCE_FITS);
	sample.dst_cfs = 140;
	assert(ems_balance_fit(&sample) == EMS_BALANCE_NO_FIT);

	/* Cross-cluster target with an inactive group leader and a live sibling. */
	dst.cpu = 5;
	active.bits &= ~(1UL << 4);
	assert(ems_balance_eligible(&sd, &task, &src, &dst));
	sample.task_util = 300;
	sample.dst_cfs = 370;
	sample.ceiling = 679; /* CAL-backed 1794 MHz row */
	sample.fair_capacity = ems_scale_fair_capacity(original, original, 679);
	assert(ems_balance_fit(&sample) == EMS_BALANCE_FITS);
	sample.dst_rt = 9;
	assert(ems_balance_fit(&sample) == EMS_BALANCE_NO_FIT);
	sample.dst_rt = 0;
	sample.ceiling = 640; /* CAL-backed 1690 MHz row */
	sample.fair_capacity = ems_scale_fair_capacity(original, original, 640);
	assert(ems_balance_fit(&sample) == EMS_BALANCE_NO_FIT);
	sample.ceiling = 679;
	sample.fair_capacity = ems_scale_fair_capacity(original, 960, 679);
	assert(sample.fair_capacity == 636);
	assert(ems_balance_fit(&sample) == EMS_BALANCE_NO_FIT);

	/* A root-domain overutilization observation cannot change fit by itself. */
	sample.dst_cfs = 100;
	sample.overutilized = true;
	assert(ems_balance_fit(&sample) == EMS_BALANCE_FITS);
	sample.dst_cfs = ULONG_MAX;
	assert(ems_balance_fit(&sample) == EMS_BALANCE_NO_FIT);
	sample.dst_cfs = 0;
	sample.task_util = 0;
	assert(ems_balance_fit(&sample) == EMS_BALANCE_UNKNOWN_UTIL);
	sample.fair_capacity = ems_scale_fair_capacity(0, 0, 679);
	assert(ems_balance_fit(&sample) == EMS_BALANCE_NO_CAPACITY);

	task.allowed.bits &= ~(1UL << 5);
	assert(!ems_balance_eligible(&sd, &task, &src, &dst));
	task.allowed.bits = 0xff;
	active.bits &= ~(1UL << 5);
	assert(!ems_balance_eligible(&sd, &task, &src, &dst));
	active.bits = 0xff;
	online.bits &= ~(1UL << 5);
	assert(!ems_balance_eligible(&sd, &task, &src, &dst));
	online.bits = 0xff;
	task.running = true;
	assert(!ems_balance_eligible(&sd, &task, &src, &dst));
	task.running = false;
	task.queued = false;
	assert(!ems_balance_eligible(&sd, &task, &src, &dst));
	task.queued = true;
	task.cpu = 6;
	assert(!ems_balance_eligible(&sd, &task, &src, &dst));
	task.cpu = 2;
	sd.span.bits &= ~(1UL << 5);
	assert(!ems_balance_eligible(&sd, &task, &src, &dst));
	sd.span.bits = 0xff;
	dst.rd = &dst;
	assert(!ems_balance_eligible(&sd, &task, &src, &dst));

	puts("PASS: EMS active-balance shadow coverage, capacity, and stale destinations");
}
