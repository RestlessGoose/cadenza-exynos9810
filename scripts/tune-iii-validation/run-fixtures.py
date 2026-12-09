#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run BBD and system suspend callbacks with deterministic kernel stubs."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def extract(path, *signatures):
    source = (ROOT / path).read_text()
    functions = []
    for signature in signatures:
        start = source.index(signature + "\n{")
        end = source.index("\n}", start)
        functions.append(source[start:end + 2])
    return "\n\n".join(functions)


source = (HERE / "bbd-pm.c.in").read_text()
for marker, code in {
    "BBD": extract("drivers/sensorhub/brcm/bbdpl/bbd.c",
                   "static int bbd_suspend(pm_message_t state)",
                   "static int bbd_resume(void)",
                   "static int bbd_notifier(struct notifier_block *nb, unsigned long event, void *data)"),
    "SUSPEND": extract("kernel/power/suspend.c", "static int suspend_prepare(suspend_state_t state)",
                      "static void suspend_finish(void)", "static int enter_state(suspend_state_t state)"),
    "MSLEEP": extract("kernel/time/timer.c", "void msleep(unsigned int msecs)"),
}.items():
    source = source.replace(f"@{marker}@", code)

with tempfile.TemporaryDirectory(prefix="cadenza-bbd-pm-") as work:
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
