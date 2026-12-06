#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Extract current PERF-I functions and test them with host-side stubs."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1]
specs = [('BTS', 'drivers/bts/bts-exynos9810.c', 'void bts_update_bw('), ('SUM', 'drivers/video/fbdev/exynos/dpu_9810/bts.c', 'static void dpu_bts_sum_all_decon_bw('), ('UPDATE', 'drivers/video/fbdev/exynos/dpu_9810/bts.c', 'void dpu_bts_update_bw('), ('RELEASE', 'drivers/video/fbdev/exynos/dpu_9810/bts.c', 'void dpu_bts_release_bw('), ('MINLOCK', 'drivers/devfreq/exynos/exynos9810_bus_int.c', 'static int exynos9810_int_constraint_parse(')]
text = (here / "fixtures.c.in").read_text()
for name, path, signature in specs:
    source = (root / path).read_text()
    start = source.index(signature)
    end = source.index("\n}", start) + 2
    marker = "@" + name + "@"
    assert text.count(marker) == 1, marker
    text = text.replace(marker, source[start:end])
cc = shlex.split(os.environ.get("CC", "cc"))
with tempfile.TemporaryDirectory(prefix="cadenza-perf-i-") as work:
    source = Path(work) / "fixture.c"
    binary = Path(work) / "fixture"
    source.write_text(text)
    subprocess.run([*cc, "-std=gnu11", "-O1", "-g", "-fno-omit-frame-pointer",
                    "-fno-pie", "-no-pie", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", str(source), "-o", str(binary)],
                   check=True, timeout=60)
    subprocess.run([str(binary)], check=True, timeout=15)
