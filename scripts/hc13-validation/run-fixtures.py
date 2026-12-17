#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the current ACME and PM QoS code with deterministic host stubs."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
acme = (ROOT / "drivers/cpufreq/exynos-acme.c").read_text()
qos = (ROOT / "kernel/power/qos.c").read_text()


def extract(source, signature, last=False):
    start = source.rindex(signature) if last else source.index(signature)
    end = source.index("\n}", source.index("\n{", start))
    return source[start:end + 2]


acme_functions = [
    "static bool static_governor(",
    "static unsigned int index_to_freq(",
    "static unsigned int apply_pm_qos(",
    "static unsigned int\nexynos_cpufreq_opp_floor(",
    "static unsigned int\nexynos_cpufreq_qos_max(",
    "static unsigned int\nexynos_cpufreq_limit_target(",
    "unsigned int exynos_cpufreq_effective_max(",
    "static int exynos_cpufreq_verify(",
    "static unsigned int exynos_cpufreq_ap_max(",
    "static int __exynos_cpufreq_target(",
    "static int exynos_cpufreq_target(",
    "bool exynos_cpufreq_check_hardware_max(",
    "static int update_freq(",
    "static int need_update_freq(",
    "int exynos_cpufreq_enforce_envelope(",
    "static int exynos_cpufreq_pm_qos_callback(",
    "static int exynos_cpufreq_policy_callback(",
    "static __init void set_boot_qos(",
]
qos_functions = [
    "static void pm_qos_work_fn(",
    "void pm_qos_update_request_param(",
    "void pm_qos_update_request_timeout(",
]
source = (HERE / "acme.c.in").read_text()
source = source.replace("@QOS@", "\n\n".join(extract(qos, sig) for sig in qos_functions))
source = source.replace("@ACME@", "\n\n".join(extract(acme, sig, last=True) for sig in acme_functions))
with tempfile.TemporaryDirectory(prefix="cadenza-hc13-") as work:
    code = Path(work) / "fixture.c"
    binary = code.with_suffix("")
    code.write_text(source)
    subprocess.run(
        [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O1", "-g",
         "-fno-pie", "-no-pie", "-fno-omit-frame-pointer",
         "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
         str(code), "-o", str(binary)], check=True, timeout=60,
    )
    subprocess.run([str(binary)], check=True, timeout=15)
