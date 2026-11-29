#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Execute the Phase XIII-A decision paths with deterministic driver and IRQ shims."""

from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(path, signature):
    source = (ROOT / path).read_text()
    start = re.search(re.escape(signature) + r"[(][^;{}]*[)]\n[{]", source).start()
    return source[start:source.index("\n}\n", start) + 3]


SHIMS = r"""
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

typedef uint64_t u64;
typedef int64_t s64;
#define CONFIG_SCHED_EMS_USS_SSE
#define SCHED_CAPACITY_SHIFT 10
#define SCHED_CAPACITY_SCALE (1UL << SCHED_CAPACITY_SHIFT)
#define SCHED_CPUFREQ_DL 2
#define CPUFREQ_RELATION_L 0
#define CPUFREQ_ENTRY_INVALID (UINT_MAX - 1)
#define TICK_NSEC 4
#define CPUS 8
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, value) ((x) = (value))
#define smp_load_acquire(x) (*(x))
#define smp_store_release(x, value) (*(x) = (value))
#define unlikely(x) (x)
#define likely(x) (x)
#define WARN_ON(x) (x)
#define pr_debug(...) do {} while (0)
#define per_cpu(array, cpu) array[cpu]
#define for_each_cpu(cpu, mask) for (cpu = 0; cpu < CPUS; cpu++) if ((mask) & (1U << cpu))
#define for_each_cpu_and(cpu, a, b) for_each_cpu(cpu, (a) & (b))
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(type, a, b) min((type)(a), (type)(b))
#define mutex_lock(x) ((void)(x))
#define mutex_unlock(x) ((void)(x))
#define wake_up(x) ((void)(x))

struct cpufreq_cpuinfo {
    unsigned int max_freq, reference;
};
struct cpufreq_policy {
    struct cpufreq_cpuinfo cpuinfo;
    unsigned int max, cur, cpu, cpus, related_cpus, transition_wait;
    bool transition_ongoing, fast_switch_enabled;
    void *transition_task;
};
struct cpufreq_freqs { unsigned int old, new; };
struct work_struct { unsigned int unused; };
struct irq_work { unsigned int unused; };
struct sugov_policy {
    struct cpufreq_policy *policy;
    u64 last_freq_update_time;
    s64 min_rate_limit_ns, up_rate_delay_ns, down_rate_delay_ns;
    unsigned int next_freq, cached_raw_freq, work_lock;
    bool work_in_progress, need_freq_update;
    struct work_struct work;
    struct irq_work irq_work;
};
struct sugov_cpu {
    struct sugov_policy *sg_policy;
    unsigned long util, max, iowait_boost;
    unsigned int flags;
    u64 last_update;
};
struct rq { struct { struct { unsigned long util_avg; } avg; } rt; };
struct kobject;
struct kobj_attribute;
struct rate_volt {
    unsigned int rate, volt;
};
#define FVMAP_SIZE 8192
#define IS_ALIGNED(x, a) (!((x) & ((a) - 1)))

static unsigned long freq_scale[CPUS], ems_freq_scale[CPUS], max_freq_scale[CPUS];
static struct sugov_cpu sugov_cpu[CPUS];
static struct rq runqueues[CPUS];
static unsigned int current_cpu, idle_mask, cpu_online_mask;
static unsigned long pelt_stub_util;
static unsigned int sched_rt_remove_ratio_for_freq;
static unsigned long last_util, last_max;
static int target_ret, work_queued, irq_cpu = -1;
static struct irq_work *queued_irq;
static unsigned int fixture_last_target, transition_notifies;
static int cpufreq_domain_count = 2;
static int ensure_perf_qos[2];

static unsigned int cpufreq_capacity_ref_freq(const struct cpufreq_cpuinfo *info)
{
    return info->reference ?: info->max_freq;
}
static void cpufreq_notify_post_transition(struct cpufreq_policy *policy,
                                          struct cpufreq_freqs *freqs, int error)
{
    policy->cur = error ? freqs->old : freqs->new;
    transition_notifies++;
}
static unsigned int cpufreq_driver_fast_switch(struct cpufreq_policy *p, unsigned int freq)
{
    assert(!"unused in the Exynos deferred path");
    return 0;
}
#define trace_cpu_frequency(freq, cpu) do {} while (0)
static int irq_work_queue(struct irq_work *work)
{
    assert(!queued_irq && (cpu_online_mask & (1U << current_cpu)));
    irq_cpu = current_cpu;
    queued_irq = work;
    return 1;
}
static void schedule_work(struct work_struct *work) { work_queued++; }
static int __cpufreq_driver_target(struct cpufreq_policy *policy,
                                   unsigned int freq, unsigned int relation)
{
    fixture_last_target = freq;
    if (!target_ret)
        policy->cur = freq;
    return target_ret;
}

static unsigned int smp_processor_id(void) { return current_cpu; }
static struct rq *cpu_rq(int cpu) { return &runqueues[cpu]; }
static unsigned long arch_scale_cpu_capacity(void *sd, int cpu) { return 198; }
static unsigned long boosted_cpu_util(int cpu) { return pelt_stub_util; }
static bool use_pelt(void) { return true; }
#define ems_part_apply(rq, util, max) do {} while (0)
static bool idle_cpu(int cpu) { return idle_mask & (1U << cpu); }
#define sugov_iowait_boost(cpu, util, max) do {} while (0)
static unsigned int get_next_freq(struct sugov_policy *policy,
                                  unsigned long util, unsigned long max)
{
    last_util = util;
    last_max = max;
    return 715000;
}

static void pm_qos_update_request(int *request, int value) { *request = value; }

#define DM_TYPE_END 3
#define DM_EMPTY 0xff
enum exynos_dm_type { CPU_MASTER, MIF_SLAVE };
enum dvfs_direction { UP, DOWN };
struct exynos_dm_data {
    enum exynos_dm_type dm_type;
    unsigned int target_freq, cur_freq;
    int constraint_checked;
    int (*freq_scaler)(enum exynos_dm_type, unsigned int, unsigned int);
};
static struct { struct exynos_dm_data dm_data[2]; } dm_device;
static typeof(dm_device) *exynos_dm = &dm_device;
static enum exynos_dm_type min_order[] = { 0, CPU_MASTER, MIF_SLAVE, DM_EMPTY };
static enum exynos_dm_type max_order[] = { 0, CPU_MASTER, MIF_SLAVE, DM_EMPTY };
static bool max_flag;
static int fail_domain = -1;
static enum exynos_dm_type calls[4];
static unsigned int call_count;

static int scale_domain(enum exynos_dm_type type, unsigned int freq, unsigned int relation)
{
    calls[call_count++] = type;
    return type == fail_domain ? -EIO : 0;
}
"""

CASES = r"""
static void check_frequency_scale(void)
{
    struct cpufreq_policy policy = {
        .cpuinfo = { .max_freq = 2314000, .reference = 2704000 },
        .cur = 1690000, .max = 2002000, .related_cpus = 0xf0,
    };
    struct cpufreq_freqs freqs = { .old = 1690000, .new = 2002000 };
    unsigned long old_generic, old_ems;
    int cpu;

    scale_freq_capacity(&policy, policy.cur, true);
    old_generic = 1690000UL * 1024 / 2002000;
    old_ems = 1690000UL * 1024 / 2704000;
    policy.transition_ongoing = true;
    cpufreq_freq_transition_end(&policy, &freqs, -EIO);
    assert(transition_notifies == 1 && !policy.transition_ongoing);
    for (cpu = 4; cpu < 8; cpu++) {
        assert(freq_scale[cpu] == old_generic && ems_freq_scale[cpu] == old_ems);
        assert(max_freq_scale[cpu] == 2002000UL * 1024 / 2704000);
    }

    policy.transition_ongoing = true;
    cpufreq_freq_transition_end(&policy, &freqs, 0);
    assert(transition_notifies == 2 && policy.cur == freqs.new);
    assert(freq_scale[4] == 1024 && ems_freq_scale[4] == 2002000UL * 1024 / 2704000);
    assert(freq_scale[2] == 0);
}

static void drain_local_work(struct sugov_policy *sg)
{
    assert(queued_irq == &sg->irq_work);
    queued_irq = NULL;
    sugov_irq_work(&sg->irq_work);
    assert(work_queued == 1);
    work_queued = 0;
    sugov_work(&sg->work);
}

static void check_local_retry(void)
{
    struct cpufreq_policy policy = { .cur = 1690000, .max = 2002000 };
    struct sugov_policy sg = {
        .policy = &policy, .next_freq = 1690000, .cached_raw_freq = 2002000,
        .min_rate_limit_ns = 8, .up_rate_delay_ns = 8, .down_rate_delay_ns = 8,
    };

    /* CPU2 is offline and the update comes from outside the sparse A55 mask. */
    cpu_online_mask = 0x1b;
    current_cpu = 4;
    sugov_update_commit(&sg, 8, 2002000);
    assert(irq_cpu == 4 && sg.work_in_progress);
    assert(!sugov_should_update_freq(&sg, 16));
    target_ret = -EIO;
    drain_local_work(&sg);
    assert(fixture_last_target == 2002000 && !sg.work_in_progress);
    assert(sg.next_freq == 1690000 && sg.cached_raw_freq == UINT_MAX);
    assert(!sugov_should_update_freq(&sg, 15));
    assert(sugov_should_update_freq(&sg, 16));

    current_cpu = 3;
    target_ret = 0;
    sugov_update_commit(&sg, 16, 2002000);
    assert(irq_cpu == 3);
    drain_local_work(&sg);
    assert(policy.cur == 2002000 && sg.next_freq == 2002000);
    sugov_update_commit(&sg, 24, 2002000);
    assert(!queued_irq);
}

static void check_shared_and_rt(void)
{
    struct cpufreq_policy policy = { .related_cpus = 0xf, .cpuinfo.max_freq = 1794000 };
    struct sugov_policy sg = { .policy = &policy, .last_freq_update_time = 11 };
    unsigned long util, max_cap;

    cpu_online_mask = 0xb;
    idle_mask = 1 << 1;
    sugov_cpu[0] = (struct sugov_cpu) { .sg_policy = &sg, .last_update = 30, .util = 40, .max = 198 };
    sugov_cpu[1] = (struct sugov_cpu) { .util = 100, .max = 198, .last_update = 10, .iowait_boost = 1,
                                      .flags = SCHED_CPUFREQ_DL };
    sugov_cpu[2] = (struct sugov_cpu) { .util = 198, .max = 198, .last_update = 30,
                                      .flags = SCHED_CPUFREQ_DL };
    sugov_cpu[3] = (struct sugov_cpu) { .util = 120, .max = 198, .last_update = 10 };
    assert(sugov_next_freq_shared(&sugov_cpu[0], 30) == 715000);
    assert(last_util == 120 && last_max == 198 && sugov_cpu[1].iowait_boost == 0);
    idle_mask |= 1 << 3;
    sugov_next_freq_shared(&sugov_cpu[0], 30);
    assert(last_util == 40);
    sugov_cpu[1].last_update = 32; /* A remote clock sample can be ahead. */
    assert(sugov_next_freq_shared(&sugov_cpu[0], 30) == 1794000);

    current_cpu = 0;
    runqueues[0].rt.avg.util_avg = 80;
    pelt_stub_util = 20;
    sched_rt_remove_ratio_for_freq = 100;
    sugov_get_util(&util, &max_cap, 30);
    assert(util == 0 && max_cap == 198);
    pelt_stub_util = 100;
    sched_rt_remove_ratio_for_freq = 50;
    sugov_get_util(&util, &max_cap, 30);
    assert(util == 60);
}

static void reset_dm(void)
{
    dm_device.dm_data[CPU_MASTER] = (struct exynos_dm_data) {
        .dm_type = CPU_MASTER, .target_freq = 20, .cur_freq = 10,
        .constraint_checked = 1, .freq_scaler = scale_domain,
    };
    dm_device.dm_data[MIF_SLAVE] = (struct exynos_dm_data) {
        .dm_type = MIF_SLAVE, .target_freq = 40, .cur_freq = 30,
        .constraint_checked = 1, .freq_scaler = scale_domain,
    };
    call_count = 0;
}

static void check_dm_and_parser(void)
{
    reset_dm();
    fail_domain = MIF_SLAVE;
    assert(scaling_callback(UP, 0) == -EIO);
    assert(call_count == 1 && calls[0] == MIF_SLAVE);
    assert(dm_device.dm_data[CPU_MASTER].cur_freq == 10);
    assert(dm_device.dm_data[MIF_SLAVE].cur_freq == 30);

    reset_dm();
    fail_domain = CPU_MASTER;
    assert(scaling_callback(DOWN, 0) == -EIO);
    assert(call_count == 1 && calls[0] == CPU_MASTER);
    assert(dm_device.dm_data[CPU_MASTER].cur_freq == 10);
    assert(dm_device.dm_data[MIF_SLAVE].cur_freq == 30);

    reset_dm();
    assert(scaling_callback(UP, 0) == -EIO);
    assert(call_count == 2 && calls[0] == MIF_SLAVE && calls[1] == CPU_MASTER);
    assert(dm_device.dm_data[CPU_MASTER].cur_freq == 10);
    assert(dm_device.dm_data[MIF_SLAVE].cur_freq == 40);

    reset_dm();
    fail_domain = -1;
    assert(scaling_callback(UP, 0) == 0);
    assert(call_count == 2 && calls[0] == MIF_SLAVE && calls[1] == CPU_MASTER);
    assert(dm_device.dm_data[CPU_MASTER].cur_freq == 20);
    assert(dm_device.dm_data[MIF_SLAVE].cur_freq == 40);

    assert(store_ensure_perf(NULL, NULL, "", 0) == -EINVAL);
    assert(store_ensure_perf(NULL, NULL, "1", 1) == -EINVAL);
    assert(store_ensure_perf(NULL, NULL, "0 x", 3) == -EINVAL);
    assert(store_ensure_perf(NULL, NULL, "2 100", 5) == -EINVAL);
    assert(store_ensure_perf(NULL, NULL, "0 -1", 4) == -EINVAL);
    assert(store_ensure_perf(NULL, NULL, "1 100", 5) == 5);
    assert(ensure_perf_qos[0] == 0 && ensure_perf_qos[1] == 100);
}

static void check_extra_low_opp(void)
{
    unsigned long rates[] = { 2314000, 650000, 598000, 546000 };
    struct rate_volt rows[] = { { 650000, 700000 }, { 546000, 640000 },
                               { 598000, 675000 } };
    unsigned int uv = 0;

    assert(exynos_cpufreq_extra_low_index(rates, 4, 598000, 598000, 650000, 2314000) == 2);
    assert(exynos_cpufreq_extra_low_index(rates, 2, 598000, 598000, 650000, 2314000) == -ENODATA);
    assert(exynos_cpufreq_extra_low_index(rates, 4, 0, 598000, 650000, 2314000) == -ERANGE);
    assert(exynos_cpufreq_extra_low_index(rates, 4, 598000, 650000, 650000, 2314000) == -ERANGE);
    assert(exynos_cpufreq_extra_low_index(rates, 4, 598000, 598000, 650000, 546000) == -ERANGE);
    assert(exynos_cpufreq_extra_low_index(rates, 4, 650000, 598000, 650000, 2314000) == -ERANGE);
    rates[3] = 598000;
    assert(exynos_cpufreq_extra_low_index(rates, 4, 598000, 598000, 650000, 2314000) == -EINVAL);

    assert(fvmap_rate_span_valid(256, 3));
    assert(fvmap_rate_span_valid(FVMAP_SIZE - 8, 1));
    assert(!fvmap_rate_span_valid(FVMAP_SIZE - 8, 2));
    assert(!fvmap_rate_span_valid(257, 3));
    assert(!fvmap_rate_span_valid(0, 3));

    assert(fvmap_match_opp(rows, 3, 598000, &uv) == 0 && uv == 675000);
    assert(fvmap_match_opp(rows, 2, 598000, &uv) == -ENODATA && uv == 675000);
    assert(fvmap_match_opp(NULL, 0, 598000, &uv) == -ENODATA);
    rows[2].volt = 0;
    assert(fvmap_match_opp(rows, 3, 598000, &uv) == -EINVAL);
    rows[2].volt = 675000;
    rows[1].rate = 598000;
    assert(fvmap_match_opp(rows, 3, 598000, &uv) == -EINVAL);
}

int main(void)
{
    check_frequency_scale();
    check_local_retry();
    check_shared_and_rt();
    check_dm_and_parser();
    check_extra_low_opp();
    puts("PASS: CPUFreq scale rollback, sparse-mask local work, retry, stale siblings, RT, DM and QoS parser");
    puts("PASS: additional OPP CAL bounds and exact FVMAP matching");
}
"""


def main():
    gov = "kernel/sched/cpufreq_schedutil.c"
    cpufreq = "drivers/cpufreq/cpufreq.c"
    dm = "drivers/soc/samsung/exynos-dm.c"
    teardown = function(gov, "static void sugov_stop")
    order = ["cpufreq_remove_update_util_hook", "synchronize_sched", "irq_work_sync", "cancel_work_sync"]
    assert sorted(order, key=teardown.index) == order
    offline = function(cpufreq, "static int cpufreq_offline")
    assert offline.index("cpufreq_stop_governor") < offline.index("cpumask_clear_cpu")
    smpcfd = function("kernel/smp.c", "int smpcfd_dying_cpu")
    flush = function("kernel/smp.c", "static void flush_smp_call_function_queue")
    assert "flush_smp_call_function_queue(false)" in smpcfd and "irq_work_run()" in flush
    begin = function(cpufreq, "void cpufreq_freq_transition_begin")
    assert "scale_freq_capacity" not in begin
    dm_call = function(dm, "static int __DM_CALL")
    assert dm_call.index("ret = scaling_callback") < dm_call.index("min_order[i] = DM_EMPTY") < dm_call.index("return ret")
    source = SHIMS + "static void\n" + function(cpufreq, "scale_freq_capacity")
    source += function(cpufreq, "void cpufreq_freq_transition_end")
    for signature in ("static bool sugov_should_update_freq", "static bool sugov_up_down_rate_limit",
                      "static void sugov_update_commit", "static void sugov_get_util",
                      "static unsigned int sugov_next_freq_shared", "static void sugov_work",
                      "static void sugov_irq_work"):
        source += function(gov, signature)
    source += function(dm, "static int scale_dm_order") + function(dm, "static int scaling_callback")
    source += function("kernel/sched/platform_boost.c", "static ssize_t store_ensure_perf")
    source += function("drivers/cpufreq/exynos-acme.c", "static int exynos_cpufreq_extra_low_index")
    for signature in ("static bool fvmap_rate_span_valid", "static int fvmap_match_opp"):
        source += function("drivers/soc/samsung/cal-if/fvmap.c", signature)
    with tempfile.TemporaryDirectory(prefix="cadenza-cpufreq-fixture.") as stage:
        path = Path(stage)
        c_path = path / "fixture.c"
        binary = path / "fixture"
        c_path.write_text(source + CASES)
        command = shlex.split(os.environ.get("CC", "cc"))
        subprocess.run(command + ["-std=gnu11", "-O2", "-Werror", c_path, "-o", binary], check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
