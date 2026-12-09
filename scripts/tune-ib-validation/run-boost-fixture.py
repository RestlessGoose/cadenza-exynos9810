#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run UFC stores and EMS wake attribution with deterministic kernel stubs."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1]


def section(path, start, end):
    source = (root / path).read_text()
    start = source.index(start)
    return source[start:source.index(end, start)]


replacements = {
    "@SOURCES@": section("include/linux/exynos_sched_boost.h",
                         "enum kernel_perf_source", "#if defined(CONFIG_CGROUP_SCHEDTUNE) &&"),
    "@REASON_FLAGS@": section("include/trace/events/ems_native.h",
                              "#define EMS_WAKE_GLOBAL_ACTIVE", "TRACE_DEFINE_ENUM"),
    "@UFC@": section("drivers/cpufreq/exynos-ufc.c",
                     "static DEFINE_MUTEX(ufc_min_lock)", "static ssize_t show_cpufreq_max_limit"),
    "@PREFER_PERF@": section("kernel/sched/tune.c", "static int kernel_prefer_perf_count(",
                             "int schedtune_need_group_balance"),
    "@NATIVE@": section("kernel/sched/ems/native.c", "static int ems_native_select(",
                        "/* A negative destination"),
}

source = (here / "boost.c.in").read_text()
for marker, implementation in replacements.items():
    source = source.replace(marker, implementation)

with tempfile.TemporaryDirectory(prefix="cadenza-tune-ib-") as work:
    path = Path(work) / "fixture.c"
    binary = path.with_suffix("")
    path.write_text(source)
    subprocess.run(
        [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O1", "-g",
         "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
         "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
         str(path), "-o", str(binary)],
        check=True, timeout=60,
    )
    subprocess.run([str(binary)], check=True, timeout=15)
