#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise LITTLE override admission and threshold programming from source."""

import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
tmu = (ROOT / "drivers/thermal/samsung/exynos_tmu.c").read_text()
of_thermal = (ROOT / "drivers/thermal/of-thermal.c").read_text()


def extract(source, signature):
    start = source.index(signature)
    end = source.index("\n}", source.index("\n{", start))
    return source[start:end + 2]


registers = (
    "EXYNOS_TMU_REG_TRIMINFO7_0", "EXYNOS_TMU_REG_TRIMINFO15_8",
    "EXYNOS_TMU_REG_TRIMINFO", "EXYNOS_TMU_CALIB_SEL_SHIFT", "EXYNOS_TMU_CALIB_SEL_MASK",
    "EXYNOS_TMU_TEMP_MASK", "EXYNOS_TMU_TRIMINFO_85_P0_SHIFT", "EXYNOS_TMU_REG_THD_TEMP0",
    "EXYNOS_TMU_REG_THD_TEMP1", "EXYNOS_TMU_REG_THD_TEMP8", "TOTAL_SENSORS",
)
definitions = tmu.replace(chr(92) + "\n", " ")
constants = "\n".join(
    re.search(r"^#define\s+" + name + r"\b[^\n]*", definitions, re.M)[0] for name in registers
)
parse = tmu[tmu.index("#define PARAM_NAME_LENGTH"):]
parse = parse.split("#ifdef CONFIG_MALI_DEBUG_KERNEL_SYSFS\nstruct exynos_tmu_data", 1)[0]
getters = "\n\n".join(
    extract(of_thermal, sig) for sig in (
        "int of_thermal_get_ntrips(", "static int of_thermal_get_trip_type(",
        "static int of_thermal_get_trip_temp(", "static int of_thermal_get_trip_hyst(",
    )
)
source = (HERE / "little.c.in").read_text()
source = source.replace("@CONSTANTS@", constants).replace("@PARSE@", parse).replace("@GETTERS@", getters)
source = source.replace("@PROGRAM@", extract(tmu, "static int exynos9810_tmu_initialize("))
with tempfile.TemporaryDirectory(prefix="cadenza-little-") as work:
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
