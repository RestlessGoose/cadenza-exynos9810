#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the backend and Energy Step resolver with deterministic kernel stubs."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
sched = here.parents[1] / "kernel/sched"


def without_includes(path):
    return "\n".join(
        line for line in path.read_text().splitlines() if not line.startswith("#include ")
    )


source = (here / "deferred.c.in").read_text()
source = source.replace("@HEADER@", without_includes(sched / "cpufreq_deferred.h"))
source = source.replace("@BACKEND@", without_includes(sched / "cpufreq_deferred.c"))
ems = sched / "ems"
integration = (here / "integration.c.in").read_text()
for name in ("part.h", "energy_step.h", "energy_step_select.c"):
    integration = integration.replace(f"@{name}@", without_includes(ems / name))
governor = without_includes(ems / "energy_step.c")
decisions = governor.split("static struct esg_cpu *esg_local_sample(", 1)[0]
lifecycle = governor[governor.index("static int esg_start("):].split(
    "static void esg_exit(", 1
)[0]
limits = governor[governor.index("static void esg_limits("):].split(
    "\nstatic struct cpufreq_governor", 1
)[0]
energy = without_includes(ems / "energy.h")
scale = energy[energy.index("static inline unsigned int ems_capacity_at_frequency("):
               energy.index("static inline unsigned int ems_convert_demand(")]
integration = integration.replace("@GOVERNOR@", scale + decisions + lifecycle + limits)
calibration = governor[governor.index("enum esg_cluster {"):
                  governor.index("static ssize_t esg_calibration_read(")]
calibration += governor[governor.index("static ssize_t esg_calibration_write("):
                   governor.index("static const struct file_operations esg_calibration_fops")]
calibration += governor[governor.index("static void esg_bind_calibration_files("):
                   governor.index("#else\nstatic inline void esg_bind_calibration_files(")]
integration = integration.replace("@CALIBRATION_CONTROLS@", calibration)
source = source.replace("@INTEGRATION@", integration)
with tempfile.TemporaryDirectory(prefix="cadenza-deferred-") as work:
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
