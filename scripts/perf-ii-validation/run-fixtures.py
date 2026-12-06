#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Extract PERF-II kernel functions and exercise their host-visible contracts."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1]
mif = "drivers/devfreq/exynos/exynos9810_bus_mif.c"
dm = "drivers/soc/samsung/exynos-dm.c"
specs = {
    "LOOKUP": (mif, "static int exynos9810_mif_find_minlock("),
    "UPLOAD": (mif, "static int exynos9810_mif_upload_table("),
    "TABLE": (mif, "static int exynos9810_mif_init_constraints("),
    "RATE": (mif, "static int exynos9810_devfreq_mif_set_freq("),
    "OPPS": ("drivers/devfreq/exynos/exynos-devfreq.c",
             "static int exynos_init_freq_table("),
    "BTS": ("drivers/bts/bts-exynos9810.c", "static void exynos_bts_mif_update("),
    "INVALIDATE": (dm, "void exynos_dm_invalidate_acpm_policy("),
    "SYNC": (dm, "static void exynos_dm_sync_acpm_max("),
    "POLICY": (dm, "static int __policy_update_call_to_DM("),
}

text = (here / "fixtures.c.in").read_text()
for name, (path, signature) in specs.items():
    source = (root / path).read_text()
    start = source.index(signature)
    end = source.index("\n}", start) + 2
    marker = "@" + name + "@"
    if text.count(marker) != 1:
        raise ValueError(f"Expected one marker {marker}")
    text = text.replace(marker, source[start:end])

cc = shlex.split(os.environ.get("CC", "cc"))
with tempfile.TemporaryDirectory(prefix="cadenza-perf-ii-") as work:
    source = Path(work) / "fixture.c"
    binary = Path(work) / "fixture"
    source.write_text(text)
    subprocess.run(
        [*cc, "-std=gnu11", "-O1", "-g", "-fno-omit-frame-pointer",
         "-fno-pie", "-no-pie", "-fsanitize=address,undefined",
         "-fno-sanitize-recover=all", str(source), "-o", str(binary)],
        check=True, timeout=60,
    )
    subprocess.run([str(binary)], check=True, timeout=15)
