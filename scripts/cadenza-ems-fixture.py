#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the EMS arithmetic and the seven Note9 limit combinations on a host."""

import csv
from collections import defaultdict
from fractions import Fraction
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
EMS = ROOT / "kernel/sched/ems"


def note9_tables():
    dts = ROOT / "arch/arm64/boot/dts/exynos/exynos9810.dts"
    for name, cells in re.findall(
        r"(core-core[01]|cluster-core[01])\s*\{\s*busy-cost-data = <([^>]+)>",
        dts.read_text(),
    ):
        values = [int(cell, 0) for cell in cells.split()]
        rows = ", ".join(f"{{ {cap}, {cost} }}" for cap, cost in zip(values[::2], values[1::2]))
        yield f"static const struct capacity_state {name.replace('-', '_')}[] = {{ {rows} }};"


TEST = r"""
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

struct fixture {
	unsigned int group, qos_min, qos_max, first, last;
};

static void check_limits(void)
{
	struct ems_opp a55[] = { { .freq = 455000 }, { .freq = 1690000 }, { .freq = 1794000 } };
	struct ems_opp low_m3 = { .freq = 598000 };
	struct ems_opp low_a55[] = { { .freq = 208000 }, { .freq = 299000 } };
	struct ems_opp high_a55[] = { { .freq = 1950000 }, { .freq = 2002000 } };
	struct ems_opp m3[] = { { .freq = 650000 }, { .freq = 1690000 }, { .freq = 1794000 },
			      { .freq = 1924000 }, { .freq = 2106000 }, { .freq = 2314000 },
			      { .freq = 2496000 }, { .freq = 2704000 } };
	struct ems_group groups[] = {
		{ .core = { COUNT(core_core1), core_core1 }, .shared = { COUNT(cluster_core1), cluster_core1 },
		  .opps = a55, .nr_opps = COUNT(a55), .ref_freq = 2002000, .dm_ready = true },
		{ .core = { COUNT(core_core0), core_core0 }, .shared = { COUNT(cluster_core0), cluster_core0 },
		  .opps = m3, .nr_opps = COUNT(m3), .ref_freq = 2704000, .dm_ready = true },
	};
	const struct fixture cases[] = {
		{ 1, 1924000, 1924000, 2, 2 },
		{ 1, 1690000, 1690000, 1, 1 },
		{ 1, 1690000, 2704000, 1, 2 },
		{ 1, 1794000, 1924000, 2, 2 },
		{ 1, 1794000, 2704000, 2, 2 },
		{ 1, 1690000, 1924000, 1, 2 },
		{ 0, 1950000, 1794000, 2, 2 },
	};
	struct ems_limit_sample limits = { .policy_min = 650000, .policy_max = 1794000,
		.electrical_max = ~0U };
	struct ems_state_range range;
	unsigned int i, j;

	for (i = 0; i < COUNT(a55); i++)
		ems_map_opp(&groups[0], &a55[i]);
	for (i = 0; i < COUNT(m3); i++)
		ems_map_opp(&groups[1], &m3[i]);
	assert(m3[1].capacity == 640 && m3[1].core_power == 1475 && m3[1].shared_power == 471);
	assert(m3[2].capacity == 679 && m3[2].core_power == 1768 && m3[2].shared_power == 569);
	assert(m3[3].capacity == 728 && m3[4].capacity == 797 && m3[5].capacity == 876 &&
	       m3[6].capacity == 945 && m3[7].capacity == 1024);
	assert(a55[2].capacity == 198 && a55[2].core_power == 250 && a55[2].shared_power == 58);
	ems_map_opp(&groups[1], &low_m3);
	assert(low_m3.capacity == 226 && low_m3.core_power && low_m3.shared_power);
	ems_map_opp(&groups[0], &low_a55[0]);
	ems_map_opp(&groups[0], &low_a55[1]);
	assert(low_a55[0].capacity == 22 && low_a55[0].core_power == 10 && low_a55[0].shared_power == 1);
	assert(low_a55[1].capacity == 33 && low_a55[1].core_power == 14 && low_a55[1].shared_power == 1);
	ems_map_opp(&groups[0], &high_a55[0]);
	ems_map_opp(&groups[0], &high_a55[1]);
	assert(high_a55[0].capacity == 215 && high_a55[0].core_power == 318 && high_a55[0].shared_power == 74);
	assert(high_a55[1].capacity == 221 && high_a55[1].core_power == 348 && high_a55[1].shared_power == 81);

	limits.policy_max = 1924000;
	limits.qos_min = 650000;
	limits.qos_max = 2704000;
	assert(ems_group_range(&groups[1], &limits, &range) == EMS_LIMIT_OK);
	assert(range.ceiling == 728);
	limits.qos_max = 1794000;
	assert(ems_group_range(&groups[1], &limits, &range) == EMS_LIMIT_OK);
	assert(range.ceiling == 679);
	limits.qos_max = 2704000;
	for (i = 4; i < COUNT(m3); i++) {
		limits.policy_max = m3[i].freq;
		assert(ems_group_range(&groups[1], &limits, &range) == EMS_LIMIT_OK);
		assert(range.last == i && range.ceiling == m3[i].capacity);
	}
	limits.policy_max = 2106000;
	limits.qos_max = 1980000;
	assert(ems_group_range(&groups[1], &limits, &range) == EMS_LIMIT_OK);
	assert(range.ceiling == 728);
	limits.policy_max = 1794000;

	for (i = 0; i < COUNT(cases); i++) {
		const struct fixture *f = &cases[i];
		const struct ems_group *g = &groups[f->group];
		struct ems_state_range candidate_range;
		struct ems_group_load base = { .active = 4 }, load;
		unsigned int peak;

		limits.policy_min = f->group ? 650000 : 455000;
		limits.qos_min = f->qos_min;
		limits.qos_max = f->qos_max;
		assert(ems_group_range(g, &limits, &range) == EMS_LIMIT_OK);
		assert(range.first == f->first && range.last == f->last);
		assert(range.ceiling == g->opps[f->last].capacity);

		/* Starting a search at the base state preserves every added-load result. */
		for (peak = 0; peak <= range.ceiling; peak++) {
			base.peak = peak;
			candidate_range = range;
			candidate_range.first = ems_energy_state(g, &range, &base);
			for (j = peak; j <= range.ceiling; j++) {
				load = base;
				load.peak = j;
				assert(ems_energy_state(g, &range, &load) ==
				       ems_energy_state(g, &candidate_range, &load));
			}
		}
	}

	limits.policy_min = 650000;
	limits.qos_min = limits.qos_max = 1750000;
	assert(ems_group_range(&groups[1], &limits, &range) == EMS_LIMIT_OK);
	assert(range.first == range.last && m3[range.last].freq < 1750000);
	limits.qos_min = limits.qos_max = 1924000;
	groups[1].dm_ready = false;
	assert(ems_group_range(&groups[1], &limits, &range) == EMS_LIMIT_CONFLICT);
	groups[1].dm_ready = true;
	limits.qos_min = limits.qos_max = 600000;
	assert(ems_group_range(&groups[1], &limits, &range) == EMS_LIMIT_NO_OPP);
	limits.qos_min = limits.qos_max = 650000;
	m3[0].capacity = 0;
	assert(ems_group_range(&groups[1], &limits, &range) == EMS_LIMIT_UNMODELED_OPP);

	/* A truncated Linux table must retain the pre-filter normalization. */
	{
		const struct cpufreq_cpuinfo info = {
			.max_freq = 2314000, .capacity_ref_freq = 2704000,
		};
		struct ems_opp restricted[] = {
			{ .freq = 1794000 }, { .freq = 1924000 }, { .freq = 2002000 },
			{ .freq = 2106000 }, { .freq = 2314000 },
		};
		struct ems_group *group = &groups[1];

		group->opps = restricted;
		group->nr_opps = COUNT(restricted);
		group->ref_freq = cpufreq_capacity_ref_freq(&info);
		for (i = 0; i < COUNT(restricted); i++)
			ems_map_opp(group, &restricted[i]);
		assert(restricted[2].capacity == 758 && restricted[3].capacity == 797 &&
		       restricted[4].capacity == 876);
		limits.policy_min = 1794000;
		limits.policy_max = 2002000;
		limits.qos_min = 1794000;
		limits.qos_max = info.max_freq;
		assert(ems_group_range(group, &limits, &range) == EMS_LIMIT_OK);
		assert(range.ceiling == 758);
		limits.qos_max = 1980000;
		assert(ems_group_range(group, &limits, &range) == EMS_LIMIT_OK);
		assert(range.ceiling == 728);
	}
}

int main(void)
{
	check_limits();
	puts("PASS: seven Note9 limits, interpolation, conservative declines, and exact OPP search");
}
"""

SHIMS = {
    "cpumask.h": "typedef struct cpumask { unsigned long bits; } cpumask_t;\n",
    "sched.h": """#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint64_t u64;
typedef uint8_t u8;
typedef uint32_t u32;
typedef int32_t s32;
typedef int64_t s64;
#define SCHED_CAPACITY_SCALE 1024
#define NR_CPUS 8
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min3(a, b, c) min(min(a, b), c)
struct capacity_state { unsigned long cap, power; };
struct idle_state { unsigned long power; };
""",
    "math64.h": """#define div_u64(a, b) ((a) / (b))
#define div64_ul(a, b) ((a) / (b))
#define div64_u64(a, b) ((a) / (b))
#define DIV_ROUND_UP_ULL(a, b) (((a) + (b) - 1) / (b))
""",
    "sched_ems.h": (ROOT / "include/linux/sched_ems.h").read_text().split(
        "#ifdef CONFIG_SCHED_EMS_USS_SSE", 1)[0].replace(
        "#include <linux/types.h>", "") + "#endif\n",
    "pm_qos.h": "#define PM_QOS_CLUSTER1_FREQ_MAX 10\n",
    "errno.h": "#define ENOENT 2\n#define ERANGE 34\n",
}


def run_capacity_fixture(cc, tmp, binary):
    util = (EMS / "util.h").read_text()
    debug = (EMS / "debug.c").read_text()
    helpers = (
        util[util.index("static inline unsigned long ems_remove_util("):
             util.index("static inline unsigned int ems_task_util(")]
        + util[util.index("struct ems_cpu_limits {"):util.index("static inline bool ems_sample_range(")]
        + util[util.index("static inline unsigned int ems_capacity_for_class("):
               util.index("static inline unsigned int ems_task_capacity(")]
        + util[util.index("static inline unsigned int ems_legacy_demand("):
               util.index("enum ems_ontime_action {")]
        + debug[debug.index("static void ems_show_capacity("):debug.index("static int ems_model_show(")]
    )
    (tmp / "capacity.inc").write_text(helpers)
    subprocess.run(
        cc + ["-std=gnu11", "-O2", "-DCONFIG_SCHED_EMS_USS_SSE", "-I", tmp, "-I", EMS,
              ROOT / "scripts/cadenza-ems-capacity-fixture.c", EMS / "energy.c", "-o", binary],
        check=True,
    )
    subprocess.run([binary], check=True)


def run_placement_fixture(cc, tmp, binary, migration=False):
    def without_includes(path):
        return "\n".join(line for line in path.read_text().splitlines()
                         if not line.startswith("#include "))

    native = (EMS / "native.c").read_text()
    energy = native[native.index("static int ems_native_energy("):
                    native.index("static int ems_native_ontime_wake(")]
    select = native[native.index("static int ems_native_select("):
                    native.index("int ems_native_wakeup(")]
    source = (ROOT / "scripts/cadenza-ems-placement-fixture.c.in").read_text()
    source = source.replace("@PLACEMENT_HEADER@", without_includes(EMS / "placement.h"))
    source = source.replace("@PLACEMENT@", without_includes(EMS / "placement.c"))
    trace = (ROOT / "include/trace/events/ems_native.h").read_text()
    reasons = trace[trace.index("#define EMS_WAKE_GLOBAL_ACTIVE"):trace.index("TRACE_DEFINE_ENUM")]
    source = source.replace("@NATIVE@", reasons + energy + select)
    fair = (EMS.parent / "fair.c").read_text()
    target = fair[fair.index("static enum ems_misfit_result ems_misfit_target("):
                  fair.index("/* The scan is advisory.")]
    header = (EMS / "native.h").read_text()
    enum = header[header.index("enum ems_misfit_result {"):
                  header.index("#if defined(CONFIG_SCHED_EMS)")]
    account = fair[fair.index("static inline void ems_account_detached("):]
    account = account[:account.index("\n}\n") + 3]
    source = source.replace("@MIGRATION@", enum + account + native[native.index(
        "enum ems_misfit_result ems_native_misfit("):] + target)
    path = tmp / "placement-fixture.c"
    path.write_text(source)
    subprocess.run(
        cc + (["-DEMS_MIGRATION_FIXTURE"] if migration else [])
        + ["-std=gnu11", "-O2", "-DCONFIG_SCHED_EMS_USS_SSE", "-I", tmp, "-I", EMS,
           path, EMS / "energy.c", "-o", binary],
        check=True,
    )
    subprocess.run([binary], check=True)


def main():
    with tempfile.TemporaryDirectory(prefix="cadenza-ems-") as path:
        tmp = Path(path)
        (tmp / "linux").mkdir()
        for name, content in SHIMS.items():
            (tmp / "linux" / name).write_text(content)
        if sys.argv[1:] in (["--placement"], ["--migration"]):
            run_placement_fixture(shlex.split(os.environ.get("CC", "cc")), tmp,
                                  tmp / "fixture", migration=sys.argv[1:] == ["--migration"])
            return
        source = tmp / "fixture.c"
        cpufreq = (ROOT / "include/linux/cpufreq.h").read_text()
        info = cpufreq[cpufreq.index("struct cpufreq_cpuinfo {"):
                      cpufreq.index("struct cpufreq_user_policy {")]
        reference = cpufreq[cpufreq.index("static inline unsigned int cpufreq_capacity_ref_freq"):
                           cpufreq.index("struct cpufreq_policy {")]
        source.write_text(
            '#include <assert.h>\n#include <stdio.h>\n#include "energy.h"\n'
            + info + reference + "\n".join(note9_tables()) + "\n" + TEST
        )
        binary = tmp / "fixture"
        cc = shlex.split(os.environ.get("CC", "cc"))
        subprocess.run(
            cc + ["-std=gnu11", "-O2", "-I", tmp, "-I", EMS, source,
                  EMS / "opp.c", EMS / "energy.c", "-o", binary],
            check=True,
        )
        subprocess.run([binary], check=True)
        run_capacity_fixture(cc, tmp, binary)
        if sys.argv[1:] == ["--capacity"]:
            return

        text = (EMS / "migration.c").read_text()
        types = text[text.index("enum ems_balance_reason {"):text.index("#define CREATE_TRACE_POINTS")]
        predicates = text[text.index("static bool ems_balance_eligible("):
                          text.index("static const struct ems_group *ems_balance_group(")]
        (tmp / "balance.inc").write_text(types + predicates)
        subprocess.run(
            cc + ["-std=gnu11", "-O2", "-I", tmp, "-I", EMS,
                  ROOT / "scripts/cadenza-ems-balance-fixture.c", "-o", binary],
            check=True,
        )
        subprocess.run([binary], check=True)

        fair = (EMS.parent / "fair.c").read_text()
        start = fair.index("static struct task_struct *detach_one_task(")
        stopper_pick = fair[start:fair.index("static const unsigned int sched_nr_migrate_break", start)]
        assert stopper_pick.index("if (!can_migrate_task(p, env))") < stopper_pick.index(
            "detach_active_task(p, env)")
        detach = fair.split("static void detach_active_task", 1)[1].split("\n}\n", 1)[0]
        assert detach.index("ems_observe_active_balance(") < detach.index("detach_task(p, env)")
        assert "throttled_lb_pair(task_group(p), env->src_cpu, env->dst_cpu)" in fair

        reasons = (EMS.parent / "sched.h").read_text()
        reasons = reasons[reasons.index("enum active_balance_reason {"):].split("};", 1)[0] + "};"
        generic = fair[fair.index("static bool balance_cpu_overutilized("):]
        (tmp / "initiation.inc").write_text(
            reasons + "\n" + generic.split("\n}\n", 2)[0] + "\n}\n" + generic.split("\n}\n", 2)[1] + "\n}\n"
        )
        subprocess.run(
            cc + ["-std=gnu11", "-O2", "-I", tmp,
                  "-I", EMS, ROOT / "scripts/cadenza-ems-initiation-fixture.c", "-o", binary],
            check=True,
        )
        subprocess.run([binary], check=True)


        queue = fair[fair.index("reason = need_active_balance(&env);"):]
        queue = queue.split("/* We've kicked active balancing", 1)[0]
        assert queue.index("tsk_cpus_allowed(busiest->curr)") < queue.index(
            "busiest->active_balance = 1") < queue.index("stop_one_cpu_nowait(")
        assert queue.index("if (!queued)") < queue.index("busiest->active_balance = 0;")
        stop = fair.split("static int active_load_balance_cpu_stop(void *data)\n{", 1)[1]
        stop = stop.split("\n}\n", 1)[0]
        assert stop.index("p = detach_one_task(&env);") < stop.index(
            "observe_balance_stop(") < stop.index("busiest_rq->active_balance = 0;")
        assert stop.index("busiest_rq->ems_balance_epoch == ems_native_epoch()") < stop.index(
            "can_migrate_task(ontime, &env)") < stop.index("detach_active_task(p, &env)")
        assert stop.index("busiest_rq->ems_ontime_task = NULL;") < stop.index(
            "raw_spin_unlock(&busiest_rq->lock)") < stop.index("put_task_struct(ontime)")
        timed = fair.split("static void ems_ontime_balance(struct rq *rq)\n{", 1)[1]
        timed = timed.split("\n}\n", 1)[0]
        assert timed.index("get_task_struct(p)") < timed.index("rq->active_balance = 1;") < timed.index(
            "stop_one_cpu_nowait(") < timed.index("rq->active_balance = 0;") < timed.index("put_task_struct(p)")


        start = fair.index("static bool ems_ontime_resident(")
        end = fair.index("static void ems_ontime_balance(", start)
        (tmp / "ontime-pick.inc").write_text(fair[start:end])
        subprocess.run(
            cc + ["-std=gnu11", "-O2", "-I", tmp, "-I", EMS,
                  ROOT / "scripts/cadenza-ems-ontime-fixture.c", "-o", binary],
            check=True,
        )
        subprocess.run([binary], check=True)

        pressure = (EMS / "pressure.c").read_text()
        start = pressure.index("static struct sched_domain_shared *ems_pressure_shared(")
        end = pressure.index("void ems_pressure_values(")
        (tmp / "pressure.inc").write_text(pressure[start:end])
        subprocess.run(
            cc + ["-std=gnu11", "-O2", "-I", tmp,
                  ROOT / "scripts/cadenza-ems-pressure-fixture.c", "-o", binary],
            check=True,
        )
        subprocess.run([binary], check=True)

        pelt = (ROOT / "kernel/sched/pelt.h").read_text()
        accounting_start = fair.index("static inline void ems_accumulate_runnable(")
        accounting_end = fair.index("\n}\n", accounting_start) + 3
        accounting = fair[accounting_start:accounting_end]
        (tmp / "accounting.inc").write_text(
            pelt[pelt.index("#define LOAD_AVG_PERIOD"):pelt.index("/* Round phase conversions")]
            + accounting
        )
        subprocess.run(
            cc + ["-std=gnu11", "-O2", "-I", tmp,
                  ROOT / "scripts/cadenza-ems-accounting-fixture.c", "-o", binary],
            check=True,
        )
        subprocess.run([binary], check=True)

        split_start = fair.index("static inline void ems_pelt_publish(")
        split_end = fair.index("\n#endif", split_start)
        update_end = fair.index("/*\n * Signed add", split_end)
        clock_start = fair.index("static inline u64 cfs_rq_clock_task(struct cfs_rq *cfs_rq)\n{")
        clock_end = fair.index("\n}", clock_start) + 2
        drain_start = fair.index("static bool drain_cfs_pelt_removal(")
        drain_end = fair.index("\n}\n", drain_start) + 3
        (tmp / "sched-pelt.inc").write_text(pelt)
        (tmp / "class-accounting.inc").write_text(
            "#define cap_scale(v, s) ((v)*(s) >> SCHED_CAPACITY_SHIFT)\n"
            + accounting
            + fair[split_start:split_end]
            + fair[split_end + len("\n#endif"):update_end]
            + fair[clock_start:clock_end] + "\n"
            + fair[drain_start:drain_end]
        )
        # Accounting helpers execute on the host. Check how the kernel lifecycle
        # wires them to the existing CFS migration, exit, and hierarchy hooks.
        assert fair.index("update_load_avg(se, UPDATE_TG);", fair.index("void sched_ems_exec(")) < fair.index(
            "WRITE_ONCE(p->se.ems_class, class);")
        assert "ems_pelt_attach(&rq_avg->ems_running, &sa->ems_running, to);" in fair
        assert "pelt_queue_removed(&cfs_rq_of(se)->removed, &se->avg, true);" in fair
        assert "drain_cfs_pelt_removal(cfs_rq, now)" in fair
        assert "ems_propagate_class(cfs_rq, se);" in fair
        dispatch = fair[fair.index("/* The native dispatcher owns wakes;"):]
        assert dispatch.index("sd_flag == SD_BALANCE_WAKE") < dispatch.index(
            "sync_entity_load_avg(&p->se);") < dispatch.index("ems_native_wakeup(")
        switch = fair[fair.index("The unchanged ancestors still have an open running"):]
        assert switch.index("prev->se.ems_class != p->se.ems_class") < switch.index(
            "update_load_avg(pse, UPDATE_TG);") < switch.index("return p;")
        with (ROOT / "Documentation/cadenza/ems-uss-sse-calibration.csv").open() as data:
            model_rows = defaultdict(list)
            for row in csv.DictReader(data):
                model_rows[row["cluster"]].append(row)
        class_source = (EMS / "class.c").read_text()
        (tmp / "class-model.inc").write_text(class_source[
            class_source.index("#define EMS_CALIBRATION_GROUPS"):
            class_source.index("static bool __init ems_read_calibration_group")])
        soc = (ROOT / "arch/arm64/boot/dts/exynos/exynos9810.dts").read_text()
        dt = soc.split("calibration {", 1)[1]

        def cells(text, name):
            return tuple(map(int, re.search(rf"\b{name} = <([0-9 ]+)>;", text)[1].split()))

        norm, = cells(dt, "normalization-khz")
        index, = cells(dt, "normalization-index")
        assert (norm, index) == (2704000, 10000)
        config = [f".norm_freq = {norm}, .norm_index = {index}, .status = EMS_SPLIT_READY,",
                  ".groups = {"]
        for group, cluster in enumerate(("A55", "M3")):
            text = dt.split(f"coregroup{group} {{", 1)[1].split("};", 1)[0]
            low, high = map(int, re.search(r'cpus = "(\d+)-(\d+)";', text).groups())
            ref, = cells(text, "reference-khz")
            indices = cells(text, "capacity-indices")
            table = text.split("opp-aggregates =", 1)[1]
            values = [tuple(map(int, match)) for match in
                      re.findall(r"<(\d+) (\d+) (\d+)>", table)]
            rows = model_rows[cluster]
            archived_values = values
            if cluster == "A55":
                v455 = (662500, 656250, 650000, 643750, 637500, 631250, 625000, 618750,
                        612500, 606250, 600000, 593750, 587500, 581250, 581250, 581250)
                vlow = (612500, 606250, 600000, 593750, 587500) + (581250,) * 11
                voltage_ratio = sum(Fraction(low, high) ** 2 for low, high in zip(vlow, v455)) / len(v455)
                anchor, anchor_uss, anchor_sse = values[2]
                assert [row[0] for row in values[:3]] == [208000, 299000, 455000]
                for rate, uss, sse in values[:2]:
                    scale = Fraction(rate, anchor) * voltage_ratio
                    assert (uss, sse) == tuple(int(cost * scale + Fraction(1, 2))
                                               for cost in (anchor_uss, anchor_sse))
                v1794 = (1093750, 1087500, 1081250, 1068750, 1056250, 1050000, 1037500, 1025000,
                         1012500, 1006250, 993750, 981250, 975000, 962500, 950000, 943750)
                upper_volts = {
                    1950000: (1181250, 1175000, 1168750, 1156250, 1143750, 1125000, 1112500, 1100000,
                              1087500, 1081250, 1075000, 1062500, 1050000, 1050000, 1037500, 1031250),
                    2002000: (1218750, 1212500, 1200000, 1187500, 1175000, 1156250, 1143750, 1131250,
                              1125000, 1118750, 1106250, 1106250, 1093750, 1087500, 1081250, 1068750)
                }
                anchor, anchor_uss, anchor_sse = values[-3]
                assert [row[0] for row in values[-3:]] == [1794000, *upper_volts]
                archived_values = values[2:-2]
                assert ref == values[-1][0] == cells(soc, "cadenza,capacity-ref-khz")[0]
                for rate, uss, sse in values[-2:]:
                    ratio = sum(Fraction(uv, ref_uv) ** 2
                                for uv, ref_uv in zip(upper_volts[rate], v1794)) / len(v1794)
                    scale = Fraction(rate, anchor) * ratio
                    assert (uss, sse) == tuple(int(cost * scale + Fraction(1, 2))
                                               for cost in (anchor_uss, anchor_sse))
            if cluster == "M3":
                rate, uss, sse = values[0]
                anchor, anchor_uss, anchor_sse = values[1]
                assert (rate, anchor) == (598000, 650000)
                assert (uss, sse) == tuple(
                    (cost * rate + anchor // 2) // anchor
                    for cost in (anchor_uss, anchor_sse))
                archived_values = values[1:]
            assert len(rows) == len(archived_values)
            assert ref == values[-1][0]
            for (freq, uss, sse), row in zip(archived_values, rows):
                assert freq == int(row["frequency_khz"])
                for cls, cost, speed in zip(("uss", "sse"), (uss, sse), indices):
                    assert speed == int(row[f"mips_index_{cls}"])
                    assert cost == int(row[f"power_{cls}_candidate_uw"])
                    assert freq * speed * 1024 // (norm * index) == int(row[f"capacity_{cls}_fit"])
            mask = sum(1 << cpu for cpu in range(low, high + 1))
            config.append(f"{{ .cpus.bits = {mask}, .ref_freq = {ref},"
                          f" .index = {{ {indices[0]}, {indices[1]} }},"
                          f" .count = {len(values)}, .rows = {{")
            config.extend(f"{{ {freq}, {{ {uss}, {sse} }} }}," for freq, uss, sse in values)
            config.append("} },")
        (tmp / "class-dt.inc").write_text(
            "static const struct ems_calibration fixture_calibration = {\n" +
            "\n".join(config) + "\n} };\n")
        subprocess.run(
            cc + ["-std=gnu11", "-O2", "-DCONFIG_SCHED_EMS_USS_SSE", "-I", tmp, "-I", EMS,
                  ROOT / "scripts/cadenza-ems-class-fixture.c", EMS / "energy.c", "-o", binary],
            check=True,
        )
        subprocess.run([binary], check=True)

        util = (EMS / "util.h").read_text()
        util = util[util.index("static inline unsigned long ems_remove_util("):].split("\n}\n", 1)[0]
        (tmp / "util.inc").write_text(util + "\n}\n")
        mode = (EMS / "native.h").read_text()
        mode = mode[mode.index("static inline bool ems_native_enabled("):]
        fair_dispatch = fair[fair.index("\nselect_task_rq_fair("):]
        fair_dispatch = fair_dispatch[fair_dispatch.index("\tif (ems_native_enabled()) {"):]
        (tmp / "native-dispatch.inc").write_text(
            mode.split("\n}\n", 1)[0] + "\n}\n"
            + "static int dispatch(struct task_struct *p, int prev_cpu, int sd_flag, bool sync)\n{\n"
            + fair_dispatch.split("\n\trcu_read_lock();", 1)[0] + "\n\treturn -1;\n}\n"
        )
        band = (EMS / "band.c").read_text()
        (tmp / "band-stage.inc").write_text(
            band[band.index("const struct ems_band_stage *ems_band_stage("):]
        )
        subprocess.run(
            cc + ["-std=gnu11", "-O2", "-I", tmp, "-I", EMS, "-iquote", EMS.parent,
                  ROOT / "scripts/cadenza-ems-native-fixture.c", "-o", binary],
            check=True,
        )
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
