#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the devfreq accounting and sysfs readers with a fake jiffies clock."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
source = (here.parents[1] / "drivers/devfreq/devfreq.c").read_text()
signatures = (
    "static int devfreq_get_freq_level(",
    "static int devfreq_account_locked(",
    "int devfreq_update_status(",
    "static ssize_t trans_stat_show(",
    "static ssize_t time_in_state_show(",
)
functions = []
for signature in signatures:
    start = source.index(signature)
    functions.append(source[start:source.index("\n}", start) + 2])
fixture = (here / "devfreq-stats.c.in").read_text().replace(
    "@DEVFREQ@", "\n\n".join(functions)
)
with tempfile.TemporaryDirectory(prefix="cadenza-perf-iv-fixture-") as work:
    c_file = Path(work) / "fixture.c"
    binary = c_file.with_suffix("")
    c_file.write_text(fixture)
    subprocess.run(
        [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O1", "-g",
         "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
         "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
         str(c_file), "-o", str(binary)],
        check=True, timeout=60,
    )
    subprocess.run([str(binary)], check=True, timeout=10)
