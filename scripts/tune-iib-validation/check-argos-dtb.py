#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Check FloydROM's Argos device-tree discovery on a built crownlte DTB."""

import argparse
from pathlib import Path
import re
import subprocess

LABELS = ("IPC", "CLAT", "UFS", "WIFI", "WIFI TX", "WIFI RX", "P2P", "NAN", "USB")
ROW_COUNTS = (3, 5, 2, 3, 4, 4, 3, 3, 3)


def source(dtc, path):
    return subprocess.check_output(
        [dtc, "-q", "-I", "dtb", "-O", "dts", path], text=True
    )


def check(text):
    parent = re.search(r"^\targos \{\n(.*?)^\t\};", text, re.M | re.S)
    if parent is None or 'compatible = "samsung,argos";' not in parent[1]:
        raise ValueError("missing /argos compatible")
    children = re.findall(r"^\t\t([^\s]+) \{\n(.*?)^\t\t\};", parent[1], re.M | re.S)
    names = [name for name, _ in children]
    expected = [f"boot_device@{i}" for i in range(1, len(LABELS) + 1)]
    if names != expected:
        raise ValueError(f"unexpected /argos children: {names}")
    for (name, props), label, rows in zip(children, LABELS, ROW_COUNTS):
        if f'net_boost,label = "{label}";' not in props or "net_boost,node =" not in props:
            raise ValueError(f"missing label or network node in {name}")
        size = re.search(r"net_boost,table_size = <([^>]+)>;", props)
        table = re.search(r"net_boost,table = <([^>]+)>;", props)
        if not size or not table or int(size[1], 0) != rows or len(table[1].split()) != 10 * rows:
            raise ValueError(f"invalid Argos table shape in {name}")
        if label == "UFS" and (
            'net_boost,sysnode = "/sys/class/scsi_host/host0/transferred_cnt";' not in props
        ):
            raise ValueError(f"missing UFS counter path in {name}")


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("dtb", type=Path)
parser.add_argument("--dtc", default="out/scripts/dtc/dtc")
parser.add_argument("--before", type=Path, help="optional pre-restoration DTB for whole-tree comparison")
args = parser.parse_args()
built = source(args.dtc, args.dtb)
check(built)
if args.before:
    original = source(args.dtc, args.before)
    compat = re.sub(r"^(\t\t)boot_device@([1-9]) \{", r"\1boot-device-\2 {", built, flags=re.M)
    if compat != original:
        raise ValueError("compiled trees differ beyond the Argos child names")
    print("PASS whole-tree comparison: only the nine Argos child names changed")
print("PASS compiled Argos names, order, labels, table sizes and UFS counter path")
