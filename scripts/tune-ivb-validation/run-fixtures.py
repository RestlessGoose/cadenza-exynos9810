#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise extracted display driver paths with deterministic hardware stubs."""

import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
VIDEO = HERE.parents[1] / "drivers/video/fbdev/exynos"
DPU = VIDEO / "dpu_9810"


def extract(path, *names):
    source = path.read_text()
    functions = []
    for name in names:
        start = re.search(r"^\w[^;\n]*\b" + name + r"\([^;]*?\)\n\{",
                          source, re.MULTILINE).start()
        end = source.index("\n}", start)
        functions.append(source[start:end + 2])
    return "\n\n".join(functions)


def irq_defines():
    source = (DPU / "regs-dpp.h").read_text()
    names = (r"(?:IDMA|DPP)_(?:IRQ|ALL_IRQ_CLEAR|ALL_IRQ_MASK|IRQ_ENABLE)")
    return "\n".join(re.findall(r"^#define\s+" + names + r"\s+[^\n]+",
                                source, re.MULTILINE))


fixtures = {
    "mdnie": {
        "MDNIE": extract(VIDEO / "panel/mdnie.c", "mdnie_update_scr_white_mode",
                         "panel_set_mdnie", "mdnie_apply", "mdnie_update",
                         "mdnie_parse_rgb", "sensorRGB_store", "whiteRGB_store"),
    },
    "interrupts": {
        "REGS": irq_defines(),
        "DPP_REG": extract(DPU / "dpp_reg.c", "dpp_irq_write_value",
                           "dma_reg_update_irq", "dma_reg_clear_irq",
                           "dma_reg_clear_irq_all", "dpp_reg_update_irq",
                           "dpp_reg_clear_irq", "dpp_reg_set_irq_clear_all",
                           "dpp_reg_set_irqs", "dpp_reg_init", "dpp_reg_deinit"),
        "DPP_DRV": extract(DPU / "dpp_drv.c", "dpp_op_timer_handler",
                           "dpp_set_config", "dpp_stop",
                           "dpp_init_resources"),
        "DP": extract(DPU / "displayport_drv.c", "displayport_enable",
                      "displayport_disable"),
    },
}

with tempfile.TemporaryDirectory(prefix="cadenza-display-") as work:
    for name, sections in fixtures.items():
        source = (HERE / f"{name}.c.in").read_text()
        for marker, code in sections.items():
            source = source.replace(f"@{marker}@", code)
        code = Path(work) / f"{name}.c"
        binary = code.with_suffix("")
        code.write_text(source)
        subprocess.run(
            [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O1", "-g",
             "-fno-pie", "-no-pie", "-fno-omit-frame-pointer",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             str(code), "-o", str(binary)], check=True, timeout=60,
        )
        subprocess.run([str(binary)], check=True, timeout=15)
