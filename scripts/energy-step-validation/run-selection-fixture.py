#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise Energy Step selection and model arithmetic with native source."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
ems = here.parents[1] / "kernel/sched/ems"


def without_includes(path):
    return "\n".join(
        line for line in path.read_text().splitlines() if not line.startswith("#include ")
    )


source = (here / "selection.c.in").read_text()
for name in ("part.h", "class.h", "energy_step.h", "energy_step_select.c", "energy_step_model.c"):
    source = source.replace(f"@{name}@", without_includes(ems / name))
governor = (ems / "energy_step.c").read_text()
parse = governor[governor.index("static int esg_parse_calibration("):
                 governor.index("static void esg_set_calibration(")]
source = source.replace("@PARSE_CALIBRATION@", parse)
with tempfile.TemporaryDirectory(prefix="cadenza-selection-") as work:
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
