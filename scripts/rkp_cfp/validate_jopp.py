#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0

"""Check a JOPP-instrumented Clang vmlinux against the GCC reference."""

import argparse
from collections import Counter
import mmap
import re
import subprocess


SECTION = re.compile(
    r"\s*\[\s*(\d+)\]\s+(\S+)\s+PROGBITS\s+"
    r"([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)\s+[0-9a-f]+\s+(\S+)"
)
LABEL = re.compile(r"^[0-9a-f]+ <([^>]+)>:$")
BRANCH = re.compile(r"^\s*[0-9a-f]+:\s+[0-9a-f]{8}\s+(br|blr|bl)\s+(.+)$")
SPRINGBOARD = re.compile(r"<jopp_springboard_blr_(x\d+)>")


def entries(image, magic):
    sections = {}
    for line in subprocess.check_output(["readelf", "-SW", image], text=True).splitlines():
        match = SECTION.match(line)
        if match and "X" in match[6]:
            sections[match[1]] = (match[2], *(int(match[i], 16) for i in (3, 4, 5)))

    unmarked = Counter()
    marked = set()
    symbols = subprocess.check_output(["readelf", "-sW", image], text=True)
    with open(image, "rb") as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as elf:
        if elf[:6] != b"\x7fELF\x02\x01" or elf[18:20] != b"\xb7\x00":
            raise ValueError(f"{image}: expected little-endian AArch64 ELF")
        for line in symbols.splitlines():
            fields = line.split()
            if len(fields) < 8 or fields[3] != "FUNC" or fields[6] not in sections:
                continue
            section, base, offset, size = sections[fields[6]]
            address = int(fields[1], 16)
            name = fields[7]
            index = address - base
            if 4 <= index < size and elf[offset + index - 4:offset + index] == magic:
                marked.add((address, name))
            else:
                unmarked[section, name] += 1
    if not any(name == "start_kernel" for _, name in marked):
        raise ValueError(f"{image}: missing JOPP marker before start_kernel")
    return marked, unmarked


def branches(image, objdump):
    residual = Counter()
    guarded = 0
    section = function = ""
    with subprocess.Popen([objdump, "-d", image], stdout=subprocess.PIPE,
                          text=True, encoding="ascii", errors="replace") as command:
        for line in command.stdout:
            if line.startswith("Disassembly of section "):
                section = line.split()[-1].rstrip(":")
                function = ""
            elif label := LABEL.match(line):
                function = label[1]
            elif branch := BRANCH.match(line):
                opcode, operand = branch.groups()
                if opcode != "bl":
                    residual[section, function, opcode, operand.split()[0]] += 1
                elif springboard := SPRINGBOARD.search(operand):
                    guarded += 1
                    if springboard[1] in ("x16", "x17"):
                        residual[section, function, "springboard", springboard[1]] += 1
        if command.wait():
            raise ValueError(f"{image}: GNU objdump failed")
    if not guarded:
        raise ValueError(f"{image}: no calls to JOPP springboards")
    return guarded, residual


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", required=True, help="instrumented GCC vmlinux")
    parser.add_argument("--vmlinux", required=True, help="instrumented Clang vmlinux")
    parser.add_argument("--objdump", required=True, help="AArch64 GNU objdump")
    parser.add_argument("--magic", required=True, type=lambda value: int(value, 0))
    args = parser.parse_args()
    magic = args.magic.to_bytes(4, "little")

    try:
        ref_marked, ref_unmarked = entries(args.reference, magic)
        marked, unmarked = entries(args.vmlinux, magic)
        _, ref_residual = branches(args.reference, args.objdump)
        guarded, residual = branches(args.vmlinux, args.objdump)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"JOPP validation: {error}\n")

    new_unmarked = unmarked - ref_unmarked
    new_residual = residual - ref_residual
    if new_unmarked or new_residual:
        for description, findings in (("unmarked entries", new_unmarked),
                                      ("indirect branches or x16/x17 springboard calls", new_residual)):
            if findings:
                print(f"New {description}: {sum(findings.values())}")
                for key, count in sorted(findings.items())[:20]:
                    print(f"  {' '.join(key)} ({count})")
        parser.exit(1, "JOPP validation failed. Review differences before packaging.\n")
    print(f"JOPP comparison passed: {len(marked)} marked function symbols "
          f"(GCC: {len(ref_marked)}), {guarded} springboard calls")


if __name__ == "__main__":
    main()
