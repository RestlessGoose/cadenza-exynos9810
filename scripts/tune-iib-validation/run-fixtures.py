#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Build focused host ASan/UBSan fixtures from the current driver sources."""

import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
ARGOS = "drivers/staging/samsung/sec_argos.c"
DHD = "drivers/net/wireless/bcmdhd_101_16/dhd_pcie_linux.c"
SSP = "drivers/sensorhub/brcm/ssp_sensorhub.c"
TMU = "drivers/thermal/samsung/exynos_acpm_tmu.c"


def extract(path, start, end):
    source = (ROOT / path).read_text()
    pos = source.index(start)
    return source[pos:source.index(end, pos)]


def run(name, sections):
    source = (HERE / (name + ".c.in")).read_text()
    for marker, text in sections.items():
        source = source.replace(f"@{marker}@", text)
    with tempfile.TemporaryDirectory(prefix="cadenza-tune-iib-") as work:
        code = Path(work) / "fixture.c"
        exe = code.with_suffix("")
        code.write_text(source)
        subprocess.run(
            [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O1", "-g",
             "-fno-pie", "-no-pie", "-fno-omit-frame-pointer",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             str(code), "-o", str(exe)], check=True, timeout=60,
        )
        subprocess.run([str(exe)], check=True, timeout=15)


if sys.argv[1:] not in ([], ["argos"], ["pm"]):
    sys.exit("usage: run-fixtures.py [argos|pm]")

if len(sys.argv) == 1 or sys.argv[1:] == ["argos"]:
    run("argos", {
        "ARGOS_LAYOUT": extract(ARGOS, "#define TYPE_SHIFT", "static struct argos_platform_data *argos_pdata")
                        .replace("static DEFINE_SPINLOCK(argos_irq_lock);\n"
                                 "static DEFINE_SPINLOCK(argos_task_lock);\n", ""),
        "QOS_HELPERS": extract(ARGOS, "static inline void UPDATE_PM_QOS", "static int argos_find_index"),
        "AFFINITY": extract(ARGOS, "static int argos_task_affinity_apply", "#ifdef CONFIG_SCHED_EMS\nstatic void argos_ems_boost"),
        "BOOST": extract(ARGOS, "static struct gb_qos_request gb_req", "#endif\n\n#define ARGOS_NAME")
                 + extract(ARGOS, "#ifdef CONFIG_SCHED_EMS\nstatic void argos_ems_boost", "static void argos_freq_unlock"),
        "FREQ": extract(ARGOS, "static void argos_freq_unlock", "void argos_block_enable"),
        "NOTIFY": extract(ARGOS, "static int argos_pm_qos_notify", "#ifdef CONFIG_OF\nstatic int argos_parse_dt"),
    })
if len(sys.argv) == 1 or sys.argv[1:] == ["pm"]:
    run("pm", {
        "OOB": extract(DHD, "void dhdpcie_oob_intr_set(", "#if defined(DHD_USE_SPIN_LOCK_BH)")
               + extract(DHD, "int dhdpcie_oob_intr_register(", "#endif /* BCMPCIE_OOB_HOST_WAKE */"),
        "DHD_PM": extract(DHD, "static void dhdpcie_pm_complete(struct device *dev)\n{", "\n#else"),
        "SSP_LOG": extract(SSP, "void ssp_sensorhub_log(", "static int ssp_sensorhub_send_cmd"),
        "TMU_LAYOUT": extract(TMU.replace(".c", ".h"), "struct tmu_ipc_request {", "bool exynos_acpm_tmu_is_test_mode"),
        "TMU_CHECKS": extract(TMU, "#define acpm_ipc_latency_check()", "/*\n * TMU_IPC_INIT"),
        "TMU_RESUME": extract(TMU, "int exynos_acpm_tmu_set_resume(", "int exynos_acpm_tmu_ipc_dump"),
    })
