// SPDX-License-Identifier: GPL-2.0
/* Exercise production capacity lookup, live bounds and reservation accounting. */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <linux/pm_qos.h>

#include "energy.h"

#define READ_ONCE(x) (x)

struct rq {
	struct { struct { unsigned int util_avg; } avg; } rt;
	struct { s64 avg_bw; } dl;
};

struct seq_file { char output[512]; };

static struct rq rq = { .rt.avg.util_avg = 120, .dl.avg_bw = 40 * SCHED_CAPACITY_SCALE };
static bool online = true;
static unsigned int policy_max = 2314000, applied = 2314000, qos_max = 2314000;

static bool cpu_online(int cpu) { return online; }
static struct rq *cpu_rq(int cpu) { return &rq; }
static unsigned int cpufreq_quick_get(int cpu) { return applied; }
static unsigned int cadenza_pe_ceiling(int cpu) { return ~0U; }
u64 ems_policy_range(int cpu) { return ((u64)policy_max << 32) | 598000; }
static int pm_qos_request(unsigned int cls)
{
	return cls == PM_QOS_CLUSTER1_FREQ_MAX ? qos_max : 598000;
}

static void seq_printf(struct seq_file *m, const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	assert(vsnprintf(m->output, sizeof(m->output), fmt, args) < sizeof(m->output));
	va_end(args);
}

#include "capacity.inc"

int main(void)
{
	const struct capacity_state core[] = {{1024, 1}};
	struct ems_opp opps[] = {
		{ .freq = 598000, .capacity = 226, .class_capacity = {226, 175} },
		{ .freq = 1794000, .capacity = 679, .class_capacity = {679, 530} },
		{ .freq = 2314000, .capacity = 876, .class_capacity = {876, 684} },
	};
	struct ems_group group = {
		.core = {1, core}, .nr_opps = 3, .opps = opps, .ref_freq = 2704000,
		.qos_max_class = PM_QOS_CLUSTER1_FREQ_MAX, .calibrated = true,
		.class_max = {1024, 800},
	};
	struct seq_file output;

	/* The model-independent denominator uses the admitted OPP at every start. */
	assert(ems_capacity_at_frequency(1024, 2314000, 2704000) == 876);
	assert(ems_capacity_at_frequency(1024, 1794000, 2704000) == 679);
	assert(ems_capacity_at_frequency(240, 2002000, 2002000) == 240);
	assert(!ems_capacity_at_frequency(1024, 2314000, 0));

	assert(!ems_opp_at_frequency(NULL, applied));
	assert(!ems_opp_at_frequency(&group, 0));
	assert(!ems_opp_at_frequency(&group, 1793000));
	assert(!ems_opp_at_frequency(&group, 2704000));

	ems_show_capacity(&output, &group, 4);
	assert(strstr(output.output, "reference_uss=1024 reference_sse=800"));
	assert(strstr(output.output, "reachable_khz=2314000 reachable_uss=876 reachable_sse=684"));
	assert(strstr(output.output, "available_uss=716 available_sse=559 rt_uss=120 dl_uss=40"));

	/* A lower ceiling takes effect before an in-flight downshift completes. */
	qos_max = 1794000;
	ems_show_capacity(&output, &group, 4);
	assert(strstr(output.output, "reachable_khz=1794000 reachable_uss=679 reachable_sse=530"));
	assert(strstr(output.output, "applied_khz=2314000 delivered_known=1 delivered_uss=876 delivered_sse=684"));
	assert(strstr(output.output, "available_uss=519 available_sse=405 rt_uss=120 dl_uss=40"));

	applied = 1794000;
	ems_show_capacity(&output, &group, 4);
	assert(strstr(output.output, "applied_khz=1794000 delivered_known=1 delivered_uss=679 delivered_sse=530"));
	assert(strstr(output.output, "available_uss=519 available_sse=405"));

	/* A policy cap may change before the clock rises as well. */
	qos_max = 2314000;
	policy_max = 1794000;
	ems_show_capacity(&output, &group, 4);
	assert(strstr(output.output, "reachable_khz=1794000"));
	policy_max = 2314000;
	ems_show_capacity(&output, &group, 4);
	assert(strstr(output.output, "reachable_khz=2314000"));
	assert(strstr(output.output, "applied_khz=1794000"));

	rq.rt.avg.util_avg = 1024;
	applied = 600000;
	ems_show_capacity(&output, &group, 4);
	assert(strstr(output.output, "delivered_known=0"));
	assert(strstr(output.output, "available_uss=0 available_sse=0"));

	group.calibrated = false;
	applied = 1794000;
	ems_show_capacity(&output, &group, 4);
	assert(strstr(output.output, "reference_uss=1024 reference_sse=1024"));
	assert(strstr(output.output, "delivered_uss=679 delivered_sse=679"));

	online = false;
	ems_show_capacity(&output, &group, 4);
	assert(!strcmp(output.output, "  capacity_cpu=4 limits=unavailable\n"));
	puts("PASS: EMS reference, reachable, applied and available capacity across caps and transitions");
}
