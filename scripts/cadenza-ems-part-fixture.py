#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the kernel PART tracker and schedutil demand policy on the host."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PART = ROOT / "kernel/sched/ems"

SHIM = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t u64;
#define CONFIG_SCHED_EMS_PART
#define CONFIG_SCHED_EMS_USS_SSE
#define NSEC_PER_MSEC 1000000ULL
#define SCHED_CAPACITY_SHIFT 10
#define SCHED_CAPACITY_SCALE 1024UL
#define div64_ul(a, b) ((a) / (b))
#define div64_u64(a, b) ((a) / (b))
#define div_u64(a, b) ((a) / (b))
#define READ_ONCE(x) (x)
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(t, a, b) min((t)(a), (t)(b))
#define DEFINE_PER_CPU(type, var) type var[8]
#define DEFINE_MUTEX(var) int var
#define per_cpu(var, cpu) var[cpu]
#define cpu_of(rq) ((rq)->cpu)
#define raw_spin_lock_irqsave(lock, flags) ((flags) = 0)
#define raw_spin_unlock_irqrestore(lock, flags) ((void)(flags))
#define lockdep_assert_held(lock) ((void)(lock))

#include "part.h"

struct rq {
    struct ems_part part;
    unsigned int nr_running, cpu, lock;
    struct { struct { unsigned long util_avg; } avg; } rt;
    struct {
        struct { unsigned long util_avg; } avg;
        unsigned long util_est, class_util_est;
    } cfs;
};

static u64 now;
static u64 ktime_get_ns(void) { return now; }

static u64 div64_u64_rem(u64 n, u64 divisor, u64 *rem)
{
    *rem = n % divisor;
    return n / divisor;
}

static unsigned long int_sqrt(unsigned long value)
{
    unsigned long result = 0;

    while ((result + 1) * (result + 1) <= value)
        result++;
    return result;
}
"""

SPLIT_SHIM = r"""
struct ems_model {};
struct ems_group { unsigned int class_max[2]; };
struct ems_class_util { unsigned int util; };
static struct ems_model fixture_model;
static struct ems_group fixture_group;
static bool native, calibrated;
static struct rq split_rq;
static unsigned long split_demand, governor_capacity;

#define cpu_rq(cpu) (&split_rq)
#define ems_model_get() (&fixture_model)
#define ems_group_for_cpu(model, cpu) (&fixture_group)
#define ems_native_enabled() native
#define ems_group_calibrated(group) calibrated
#define ems_cfs_class_demand(...) ((struct ems_class_util) { split_demand })
#define ems_uss_util(classes, caps) ((classes).util)
#define cfs_util_est(rq, p) ((rq)->cfs.util_est)
#define ems_legacy_capacity(group) 198
#define ems_max_capacity(group) 373
#define capacity_orig_of(cpu) governor_capacity
#define arch_scale_cpu_capacity(sd, cpu) governor_capacity
#define boost_cpu_util(cpu, util) ((util) + 7)
#define boosted_cpu_util(cpu) 19
#define likely(x) (x)
#define sched_feat(x) false

static unsigned int sched_rt_remove_ratio_for_freq;
static int smp_processor_id(void) { return 0; }
static bool use_pelt(void) { return true; }
"""

DT_SHIM = r"""
struct device_node { bool present; int cells; unsigned int value; };
#define of_find_property(node, name, len) ((node)->present)
#define of_property_count_u32_elems(node, name) ((node)->cells)

static int of_property_read_u32(struct device_node *node, const char *name, unsigned int *value)
{
    *value = node->value;
    return 0;
}
"""

TEST = r"""
static void check_dt_ratio(void)
{
    struct device_node node = {};
    unsigned int ratio = 0;

    assert(part_read_ratio(&node, "", &ratio) && ratio == 0);
    node = (struct device_node) { .present = true, .cells = 1, .value = 43 };
    assert(part_read_ratio(&node, "", &ratio) && ratio == 43);
    node.value = 101;
    assert(!part_read_ratio(&node, "", &ratio));
    node.cells = 2;
    node.value = 50;
    assert(!part_read_ratio(&node, "", &ratio));
}

static void check_history(void)
{
    struct rq rq = {};
    struct ems_part *p = &rq.part;
    unsigned int last, i;
    u64 missed = (1ULL << 34) + 7;

    ems_part_start(&rq);
    assert(p->initialized && p->period_start == 0 && !p->running);
    now = PART_PERIOD_NS / 4;
    ems_part_transition(&rq, true);
    rq.nr_running = 1;
    now = 3 * PART_PERIOD_NS / 4;
    ems_part_transition(&rq, false);
    rq.nr_running = 0;
    now = PART_PERIOD_NS;
    part_account(p, now);
    assert(p->history[p->last] == 512 && p->average == 51 && p->maximum == 512);
    assert(p->recent == 0 && p->active_ns == 0);

    now += 2 * PART_PERIOD_NS + PART_PERIOD_NS / 2;
    part_account(p, now);
    assert(p->history[p->last] == 0 && p->maximum == 512);
    now -= 1; /* A backwards sample cannot underflow elapsed time. */
    part_account(p, now);
    assert(p->updated == now + 1 && p->recent == 0);

    /* Exact ring position and retained contents after a very long NO_HZ gap. */
    last = p->last;
    now += missed * PART_PERIOD_NS;
    part_account(p, now);
    assert(p->last == (last + missed % PART_HISTORY_SIZE) % PART_HISTORY_SIZE);
    assert(!p->average && !p->maximum && !p->estimate);
    for (i = 0; i < PART_HISTORY_SIZE; i++)
        assert(p->history[i] == 0);

    now += 1;
    ems_part_transition(&rq, true);
    rq.nr_running = 1;
    now += (PART_HISTORY_SIZE + 1) * PART_PERIOD_NS;
    part_account(p, now);
    assert(p->recent == 512 && p->average == 1024 && p->maximum == 1024);

    ems_part_stop(&rq);
    now += 300 * PART_PERIOD_NS;
    ems_part_fork(&rq);
    ems_part_transition(&rq, true);
    assert(p->offline && !p->initialized && !p->boosted);

    rq.nr_running = 0;
    ems_part_restart(&rq);
    ems_part_start(&rq);
    assert(!p->offline && p->initialized && p->updated == now);
    assert(!p->running && p->average == 0);
}

static void check_policy(void)
{
    struct rq rq = { .nr_running = 1 };
    struct ems_part *p = &rq.part;
    unsigned long u, cap;
    unsigned int i;
    const unsigned int expected[] = { 100, 550, 550, 200, 200, 300 };

    for (i = 0; i < PART_HISTORY_SIZE; i++)
        p->history[i] = i % 2 == 0 ? 100 : 300;
    part_statistics(p);
    assert(p->average == 200 && p->estimate == 200 && p->deviation == 0);
    p->history[0] = 600;
    part_statistics(p);
    assert(p->deviation == 223 && p->estimate == 0);

    p->running = true;
    p->recent = 100;
    p->maximum = 550;
    p->average = 300;
    p->last = 0;
    p->history[0] = 200;
    for (i = 0; i < PART_POLICY_COUNT; i++) {
        u = 0;
        cap = 198;
        part_demand(p, i, 580, 0, &u, &cap);
        assert(u == expected[i] && cap == 1024);
    }

    u = 56; cap = 198; /* ratio 289: retain the original governor pair */
    part_demand(p, PART_RECENT, 440, 0, &u, &cap);
    assert(u == 56 && cap == 198);
    u = 100; cap = 198; /* above the PART ceiling */
    part_demand(p, PART_MAX, 440, 0, &u, &cap);
    assert(u == 100 && cap == 198);
    u = 20; cap = 198;
    part_demand(p, PART_MAX, 440, 0, &u, &cap);
    assert(u == 440 && cap == 1024);
    p->running = false;
    u = 20; cap = 198;
    part_demand(p, PART_MAX, 440, 0, &u, &cap);
    assert(!u && cap == 1024);
    u = 20; cap = 0;
    part_demand(p, PART_MAX, 440, 0, &u, &cap);
    assert(u == 20 && !cap);

    /* Same demand ratio under two different governor capacity scales. */
    u = 380; cap = 1024;
    p->running = true;
    part_demand(p, PART_MAX, 440, 0, &u, &cap);
    assert(u == 440 && cap == 1024);
    u = 190; cap = 512;
    part_demand(p, PART_MAX, 440, 0, &u, &cap);
    assert(u == 440 && cap == 1024);

    ems_part_restart(&rq);
    now = 0;
    ems_part_fork(&rq);
    assert(p->boosted && p->boost_start == 0 && p->initialized);
    part_config[0] = PART_CONFIG(307, 430);
    u = 0; cap = 198;
    now = PART_BOOST_NS;
    ems_part_apply(&rq, &u, &cap);
    assert(u == 430 && p->boosted);
    u = 0; cap = 198;
    now++;
    ems_part_apply(&rq, &u, &cap);
    assert(u == 307 && !p->boosted); /* running floor, no stale fork boost */
    part_config[0] = 0;
    u = 0; cap = 198;
    ems_part_apply(&rq, &u, &cap);
    assert(u == 0 && cap == 198);
}

static void check_split_bridge(void)
{
    native = calibrated = true;
    part_config[0] = PART_CONFIG(440, 430);
    governor_capacity = 100;
    split_rq.rt.avg.util_avg = 14;
    split_demand = 100;
    unsigned long util, cap;

    split_rq.cfs.avg.util_avg = 5;
    sugov_get_util(&util, &cap, now);
    assert(util == 74 && cap == 100); /* floor(100 * 198 / 373) + RT + boost */
    split_demand = 373;
    sugov_get_util(&util, &cap, now);
    assert(util == 100 && cap == 100);
    calibrated = false;
    assert(sugov_fair_demand(&split_rq) == 5);
    calibrated = true;
    native = false;
    assert(sugov_fair_demand(&split_rq) == 5);
    native = true;
    part_config[0] = 0;
    assert(sugov_fair_demand(&split_rq) == 198);
}

static void check_snapshot(void)
{
    struct ems_part_snapshot a, b;
    struct rq rq = { .nr_running = 1 };
    unsigned long util = 0, cap = 1024;

    now = 100 * PART_PERIOD_NS;
    ems_part_sample(&rq, now, &a, 2, &util, &cap);
    assert(a.valid && a.running && !a.generation && !a.completed);
    now += PART_HISTORY_SIZE * PART_PERIOD_NS;
    ems_part_sample(&rq, now, &b, 2, &util, &cap);
    assert(b.generation == PART_HISTORY_SIZE && b.epoch == a.epoch);
    assert(b.completed == PART_HISTORY_SIZE && b.history[0] == 1024 &&
           b.history[1] == 1024 && !b.history[2]);
    ems_part_stop(&rq);
    ems_part_sample(&rq, now, &b, 2, &util, &cap);
    assert(!b.valid);
    ems_part_restart(&rq);
    ems_part_sample(&rq, now, &b, 2, &util, &cap);
    assert(b.valid && !b.generation && b.epoch != a.epoch);
}

int main(void)
{
    check_dt_ratio();
    check_history();
    check_snapshot();
    check_policy();
    check_split_bridge();
    puts("PASS: PART window accounting, idle and hotplug, fork boost and schedutil policies");
}
"""


def main():
    source = (PART / "part.c").read_text()
    tracker = source[source.index("static unsigned int low_patten_count"):
                     source.index("static unsigned int part_package")]
    dt_ratio = source[source.index("static bool part_read_ratio"):
                      source.index("static void part_parse_dt")]
    sugov = (PART.parent / "cpufreq_schedutil.c").read_text()
    demand = sugov[sugov.index("#ifndef CONFIG_SCHED_HMP\nstatic unsigned long sugov_fair_demand"):
                   sugov.index("static void sugov_set_iowait_boost")]
    cc = shlex.split(os.environ.get("CC", "cc"))
    with tempfile.TemporaryDirectory(prefix="cadenza-part-fixture.") as temp:
        path = Path(temp)
        fixture = path / "part.c"
        fixture.write_text(SHIM + tracker + DT_SHIM + dt_ratio + SPLIT_SHIM
                           + demand + TEST)
        binary = path / "part"
        subprocess.run(cc + ["-std=gnu11", "-O2", "-I", PART, fixture, "-o", binary],
                       check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
