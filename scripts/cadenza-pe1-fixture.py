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
        section((root / "include/soc/samsung/cadenza-power-envelope.h").read_text(),
                "enum cadenza_pe_source", "#ifdef CONFIG_CADENZA_POWER_ENVELOPE")
        + section(provider, "static struct pe_recovery", "static void pe_reconcile")
        + section(provider, "static void pe_kick", "#ifndef CONFIG_EXYNOS_OCP")
        + section(provider, "enum pe_admission {", "static const char * const pe_admission_name")
        + section(provider, "static unsigned int pe_nominal_limit", "void cadenza_pe_update_capacity")
        + section(provider, "static void pe_track", "void __init cadenza_pe_start")
        + section(provider, "static void pe_restore", "static struct notifier_block pe_cpu_nb")
        + section(provider, "static int pe_pm(", "static struct notifier_block pe_pm_nb")
        + section(provider, "static bool pe_has_opp", "int __init cadenza_pe_init")
        + section(cpufreq, "static inline void cpufreq_verify_within_limits",
                  "static inline void\ncpufreq_verify_within_cpu_limits")
        + section(cpufreq, "static inline void\ncpufreq_verify_within_cpu_limits",
                  "#ifdef CONFIG_CPU_FREQ")
        + section(freq_table, "int cpufreq_frequency_table_verify(",
                  "EXPORT_SYMBOL_GPL(cpufreq_frequency_table_verify);")
        + section(acme, "static unsigned int\nexynos_cpufreq_opp_floor",
                  "unsigned int exynos_cpufreq_effective_max")
        + section(acme, "static int exynos_cpufreq_verify(",
                  "static int __exynos_cpufreq_target")
        + section(acme, "static bool exynos_cpufreq_rate_valid",
                  "static int exynos_cpufreq_extra_opp_index")
    )
    source = (root / "arch/arm64/boot/dts/samsung/exynos9810-crownlte_eur_open_26.dts").read_text()
    domain = re.search(r"\bdomain@1 \{([^}]*cadenza,protected-m3-ceilings-khz[^}]+)", source)[1]
    values = [int(re.search(rf"\b{key} = <(\w+)>;", domain)[1], 0)
              for key in ("max-freq", "policy-max")]
    revision = int(re.search(r"model_info-hw_rev = <(\w+)>;", source)[1], 0)
    crown_v06 = int(bool(re.search(r'compatible = "Samsung, Crown rev0\.6"', source)))
    ceilings = [int(x, 0) for x in re.search(
        r"cadenza,protected-m3-ceilings-khz = <([^>]+)>;", domain)[1].split()]
    assert revision == 26 and len(ceilings) == 4
    supported = (values[0], values[1], revision, crown_v06, *ceilings)
    # A synthetic earlier board still checks unsupported-board behavior.
    boards = [(1794000, 1794000, 25, 0, 0, 0, 0, 0), supported]
    (scratch / "boards.inc").write_text(
        "static const unsigned int board_caps[][8] = { " +
        ", ".join("{ " + ", ".join(map(str, row)) + " }" for row in boards) + " };\n"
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
