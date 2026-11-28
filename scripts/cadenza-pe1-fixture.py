#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the PE1 notifier and transition checks with simulated ACME and CPUHP."""

import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
provider = (root / "drivers/soc/samsung/cadenza-power-envelope.c").read_text()
backend = (root / "drivers/soc/samsung/exynos-cpu_hotplug.c").read_text()
acme = (root / "drivers/cpufreq/exynos-acme.c").read_text()
freq_table = (root / "drivers/cpufreq/freq_table.c").read_text()
cpufreq = (root / "include/linux/cpufreq.h").read_text()


def section(source, first, last):
    start = source.index(first)
    return source[start:source.index(last, start)]


with tempfile.TemporaryDirectory(prefix="cadenza-pe1-fixture-") as directory:
    scratch = Path(directory)
    (scratch / "provider.inc").write_text(
        section(provider, "enum pe_admission {", "static const char * const pe_admission_name")
        + section(provider, "static unsigned int pe_nominal_limit", "void cadenza_pe_update_capacity")
        + section(provider, "static void pe_track", "static struct notifier_block pe_cpu_nb")
        + section(provider, "static int pe_pm(", "static struct notifier_block pe_pm_nb")
        + section(provider, "static bool pe_has_opp", "int __init cadenza_pe_init")
        + section(cpufreq, "static inline void cpufreq_verify_within_limits",
                  "static inline void\ncpufreq_verify_within_cpu_limits")
        + section(cpufreq, "static inline void\ncpufreq_verify_within_cpu_limits",
                  "#ifdef CONFIG_CPU_FREQ")
        + section(freq_table, "int cpufreq_frequency_table_verify(",
                  "EXPORT_SYMBOL_GPL(cpufreq_frequency_table_verify);")
        + section(acme, "static unsigned int\nexynos_cpufreq_opp_floor",
                  "static int __exynos_cpufreq_target")
        + section(acme, "static bool exynos_cpufreq_rate_valid",
                  "static __init int init_table")
    )
    boards = []
    for rev in (17, 18, 19, 21, 23, 24, 25, 26):
        path = root / f"arch/arm64/boot/dts/exynos/exynos9810-crownlte_eur_open_{rev}.dts"
        source = path.read_text()
        domain = re.search(r'domain@1 \{[^}]*sibling-cpus = "4-7";[^}]*', source)[0]
        values = [int(re.search(rf"\b{key} = <(\w+)>;", domain)[1], 0)
                  for key in ("max-freq", "policy-max")]
        revision = int(re.search(r"model_info-hw_rev = <(\w+)>;", source)[1], 0)
        crown_v06 = bool(re.search(r'compatible = "Samsung, Crown rev0\.6"', source))
        assert revision == rev
        overlay = re.search(r'#include "([^"]+-m3-envelope\.dtsi)"', source)
        limit, ceilings = 0, [0] * 4
        if overlay:
            config = path.with_name(overlay[1]).read_text()
            limit = int(re.search(r"cadenza,opp-max-khz = <(\w+)>;", config)[1], 0)
            ceilings = [int(x, 0) for x in re.search(
                r"cadenza,protected-m3-ceilings-khz = <([^>]+)>;", config)[1].split()]
            assert len(ceilings) == 4
        boards.append("{ %d, %d, %d, %d, %d, %d, %d, %d, %d }" %
                      (*values, revision, crown_v06, limit, *ceilings))
    (scratch / "boards.inc").write_text(
        "static const unsigned int board_caps[][9] = { " +
        ", ".join(boards) + " };\n"
    )
    (scratch / "backend.inc").write_text(
        section(backend, "static struct cpumask create_cpumask", "/*\n * do_cpu_hotplug()")
        + section(backend, "static int do_cpu_hotplug(bool fast_hp)\n{", "static void cpu_hotplug_work")
        + section(backend, "static int exynos_cpu_hotplug_pm_notifier", "static struct notifier_block exynos_cpu_hotplug_nb")
        + section(backend, "void __init exynos_cpu_hotplug_cpufreq_ready", "static void __init cpu_hotplug_sysfs_init")
    )
    target = acme.index("static int exynos_cpufreq_target(",
                        acme.index("static int __exynos_cpufreq_target("))
    (scratch / "acme-target.inc").write_text(
        acme[target:acme.index("static unsigned int exynos_cpufreq_get", target)]
    )
    exe = scratch / "pe1"
    subprocess.run(
        shlex.split(os.environ.get("CC", "cc"))
        + ["-std=gnu11", "-O2", "-I", scratch, "-I", root / "drivers/soc/samsung",
           root / "scripts/cadenza-pe1-fixture.c", "-o", exe],
        check=True,
    )
    subprocess.run([exe], check=True)
