#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0

"""Check a JOPP-instrumented Clang vmlinux against the GCC reference."""

import argparse
from collections import Counter, defaultdict
import mmap
import re
import subprocess

from common import skip_blr

SECTION = re.compile(
    r"\s*\[\s*(\d+)\]\s+(\S+)\s+PROGBITS\s+"
    r"([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)\s+[0-9a-f]+\s+(\S+)"
)
LABEL = re.compile(r"^[0-9a-f]+ <([^>]+)>:$")
INSN = re.compile(r"^\s*([0-9a-f]+):\s+[0-9a-f]{8}\s+(\S+)(?:\s+(.*))?$")
TARGET = re.compile(r"(?:^|,\s*)([0-9a-f]+)(?:\s+<[^>]+>)?$")
SPRINGBOARD = re.compile(r"<jopp_springboard_blr_(x\d+)>")
ERRATUM_STUB = re.compile(r"e843419@[0-9a-f]+_[0-9a-f]+_[0-9a-f]+")
SAFE_CALL_REGISTERS = re.compile(r"x(?:[0-9]|1[0-5]|19|2[0-9])")

# The GCC and Clang builds allocate different registers in these existing C
# exclusions. Keep exact register comparison for assembly and all other sites.
COMPILER_REGISTER_EXCLUSIONS = {
    "start_kernel",
    "fimc_is_itf_sensor_mode_wrap",
    "fimc_is_lib_vra_os_funcs",
    "fimc_is_load_ddk_bin",
    "fimc_is_load_rta_bin",
    "sensor_module_init",
}


def entries(image, magic):
    sections = {}
    for line in subprocess.check_output(["readelf", "-SW", image], text=True).splitlines():
        match = SECTION.match(line)
        if match and "X" in match[6]:
            sections[match[1]] = (match[2], *(int(match[i], 16) for i in (3, 4, 5)))

    unmarked = Counter()
    marked = set()
    erratum_stubs = {}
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
            if (section == ".text" and fields[2:6] == ["8", "FUNC", "LOCAL", "DEFAULT"]
                    and ERRATUM_STUB.fullmatch(name) and 4 <= index <= size - 8
                    and index % 4 == 0):
                erratum_stubs[section, address] = name
            elif 4 <= index < size and elf[offset + index - 4:offset + index] == magic:
                marked.add((address, name))
            else:
                unmarked[section, name] += 1
    if not any(name == "start_kernel" for _, name in marked):
        raise ValueError(f"{image}: missing JOPP marker before start_kernel")
    return marked, unmarked, erratum_stubs


def verify_erratum_stubs(stubs, instructions, incoming):
    """Check that each linker stub replays a move from one direct branch site."""
    for section, address in stubs:
        entry = section, address
        previous = instructions.get((section, address - 4), ("", ""))
        access = instructions.get(entry, ("", ""))
        exit_branch = instructions.get((section, address + 4), ("", ""))
        callers = incoming[entry]
        if (previous[0] not in ("b", "ret")
                or access[0] not in ("ldr", "strb") or "[" not in access[1]
                or exit_branch[0] != "b" or incoming[section, address + 4]
                or len(callers) != 1):
            raise ValueError(f"invalid erratum stub {stubs[entry]} at {address:#x}")
        caller_section, caller_address, caller_opcode = callers[0]
        target = TARGET.search(exit_branch[1])
        if (caller_section != section or caller_opcode != "b" or not target
                or int(target[1], 16) != caller_address + 4):
            raise ValueError(f"invalid return path for erratum stub {stubs[entry]} at {address:#x}")


def branches(image, objdump, stubs):
    residual = Counter()
    stub_addresses = {address + offset for _, address in stubs for offset in (0, 4)}
    stub_slots = {(section, address + offset) for section, address in stubs
                  for offset in (-4, 0, 4)}
    instructions = {}
    incoming = defaultdict(list)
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
            elif insn := INSN.match(line):
                address, opcode, operand = insn.groups()
                address = int(address, 16)
                operand = (operand or "").split("//", 1)[0].rstrip()
                if (section, address) in stub_slots:
                    instructions[section, address] = opcode, operand
                if stub_addresses and (opcode in ("b", "bl", "cbz", "cbnz", "tbz", "tbnz")
                                       or opcode.startswith("b.")):
                    if (target := TARGET.search(operand)) and int(target[1], 16) in stub_addresses:
                        incoming[".text", int(target[1], 16)].append((section, address, opcode))
                if opcode in ("br", "blr"):
                    register = operand.split()[0]
                    if (opcode == "blr" and function in COMPILER_REGISTER_EXCLUSIONS
                            and function in skip_blr and SAFE_CALL_REGISTERS.fullmatch(register)):
                        register = "non-reserved"
                    residual[section, function, opcode, register] += 1
                elif opcode == "bl" and (springboard := SPRINGBOARD.search(operand)):
                    guarded += 1
                    if springboard[1] in ("x16", "x17"):
                        residual[section, function, "springboard", springboard[1]] += 1
        if command.wait():
            raise ValueError(f"{image}: GNU objdump failed")
    if not guarded:
        raise ValueError(f"{image}: no calls to JOPP springboards")
    verify_erratum_stubs(stubs, instructions, incoming)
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
        ref_marked, ref_unmarked, ref_stubs = entries(args.reference, magic)
        marked, unmarked, stubs = entries(args.vmlinux, magic)
        _, ref_residual = branches(args.reference, args.objdump, ref_stubs)
        guarded, residual = branches(args.vmlinux, args.objdump, stubs)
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
          f"(GCC: {len(ref_marked)}), {guarded} springboard calls, "
          f"{len(stubs)} verified erratum stubs")


if __name__ == "__main__":
    main()
