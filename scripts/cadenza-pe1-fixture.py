#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the PE1 notifier and transition checks with simulated ACME and CPUHP."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "drivers/soc/samsung/cadenza-power-envelope.c").read_text()


def section(first, last):
    start = source.index(first)
    return source[start:source.index(last, start)]


with tempfile.TemporaryDirectory(prefix="cadenza-pe1-fixture-") as directory:
    scratch = Path(directory)
    (scratch / "provider.inc").write_text(
        section("unsigned int cadenza_pe_ceiling", "void cadenza_pe_update_capacity")
        + section("static void pe_track", "static struct notifier_block pe_cpu_nb")
        + section("static int pe_pm(", "static struct notifier_block pe_pm_nb")
    )
    exe = scratch / "pe1"
    subprocess.run(
        shlex.split(os.environ.get("CC", "cc"))
        + ["-std=gnu11", "-O2", "-I", scratch, "-I", root / "drivers/soc/samsung",
           root / "scripts/cadenza-pe1-fixture.c", "-o", exe],
        check=True,
    )
    subprocess.run([exe], check=True)
