#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the in-tree Pragmatica functions on a deterministic host clock."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1]

def read(path):
    return (root / path).read_text()

def declaration(source, signature, end="\n}"):
    start = source.index(signature)
    return source[start:source.index(end, start) + len(end)]

turbo = read("kernel/sched/pragmatica_turbo.c")
header = read("kernel/sched/pragmatica_turbo.h")
sched = read("kernel/sched/cpufreq_schedutil.c")
deferred = read("kernel/sched/cpufreq_deferred.c")
deferred_header = read("kernel/sched/cpufreq_deferred.h")
config = read("kernel/sched/pragmatica_config.c")
selection = read("kernel/sched/cpufreq_pragmatica.c")
core = read("drivers/cpufreq/cpufreq.c")
model = read("arch/arm64/boot/dts/exynos/exynos9810.dts")
board = read("arch/arm64/boot/dts/samsung/exynos9810-crownlte_eur_open_26.dts")
reference = re.search(r"cadenza,pragmatica-turbo-reference-khz = <(\d+)>", board)[1]
cluster = model[model.index("/* M3 598 MHz is estimated"):].split(";", 1)[0]
rows = re.findall(r"<(\d+) (\d+) (\d+)>", cluster)
if not rows or not any(freq == reference for freq, *_ in rows):
    raise ValueError("M3 reference is missing from the EMS calibration")

def functions(source, signatures):
    return "\n\n".join(declaration(source, signature) for signature in signatures)

parts = {
    "STATE": "\n".join([
        declaration(header, "struct pragmatica_turbo_params {", "\n};"),
        declaration(header, "struct pragmatica_turbo {", "\n};"),
        declaration(deferred_header, "struct cpufreq_deferred {", "\n};"),
        declaration(deferred_header, "struct cpufreq_deferred_attempt {", "\n};"),
        next(line for line in deferred.splitlines() if line.startswith("#define CPUFREQ_DEFERRED_MAX_FAILURE_SHIFT ")),
    ]),
    "MODEL": "\n".join(f"\t{{ {freq}, {native}, {compat} }}," for freq, native, compat in rows),
    "REFERENCE": reference,
    "DT": declaration(config, "static void pragmatica_turbo_read_dt("),
    "TURBO": turbo[turbo.index("/* Model one active core"):],
    "RESOLVE": functions(selection, [
        "static unsigned int pragmatica_find_rate(",
        "static unsigned int pragmatica_round_freq(",
        "static void pragmatica_freq_limits(",
        "unsigned int pragmatica_resolve_freq(",
    ]),
    "DEFERRED": functions(deferred, [
        "void cpufreq_deferred_arm(",
        "bool cpufreq_deferred_timer_due(",
        "void cpufreq_deferred_schedule_next(",
        "struct cpufreq_deferred_attempt cpufreq_deferred_begin(",
        "int cpufreq_deferred_apply(",
        "bool cpufreq_deferred_complete(",
    ]),
    "SCHED": functions(sched, [
        "static unsigned int pragmatica_policy_ceiling(",
        "static unsigned int pragmatica_demand_freq(",
        "static unsigned int pragmatica_ceiling(",
        "static unsigned int pragmatica_target(",
        "static bool pragmatica_pending(",
        "static void pragmatica_arm(",
        "static enum hrtimer_restart pragmatica_timer(",
        "void pragmatica_turbo_transition(",
        "void pragmatica_resume_updates(",
        "static void pragmatica_work(",
    ]),
    "TRANSITION": declaration(core, "void cpufreq_freq_transition_end("),
}
source = (here / "fixtures.c.in").read_text()
for name, content in parts.items():
    marker = f"@{name}@"
    if source.count(marker) != 1:
        raise ValueError(f"Expected one marker {marker}")
    source = source.replace(marker, content)

cc = shlex.split(os.environ.get("CC", "cc"))
with tempfile.TemporaryDirectory(prefix="cadenza-perf-iii-") as work:
    path = Path(work) / "fixture.c"
    binary = Path(work) / "fixture"
    path.write_text(source)
    subprocess.run(
        [*cc, "-std=gnu11", "-O1", "-g", "-fno-omit-frame-pointer",
         "-fno-pie", "-no-pie", "-fsanitize=address,undefined",
         "-fno-sanitize-recover=all", str(path), "-o", str(binary)],
        check=True, timeout=60,
    )
    subprocess.run([str(binary)], check=True, timeout=15)
