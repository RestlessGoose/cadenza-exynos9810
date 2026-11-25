#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Merge split ThinLTO initcalls in archive and translation-unit order."""

import re
import subprocess
import sys


SYMBOL = re.compile(r"(__lto_initcall__(\w+)__([a-zA-Z0-9_]+)__(\d+))(?:\.llvm\.\d+)?$")


def base_section(level):
    if level in ("con", "security"):
        return f".{level}_initcall.init"
    if level.startswith("deferred"):
        return f".deferred_initcall{level[len('deferred'):]}.init"
    return f".initcall{level}.init"


def main(nm, inputs):
    # Archive members are emitted in order. For native partial links, the
    # local symbol table retains the input file order inside the aggregate.
    groups = {}
    seen = set()
    with subprocess.Popen([nm, "-A", "-p", "--defined-only", *inputs],
                          stdout=subprocess.PIPE, text=True) as symbols:
        for line in symbols.stdout:
            match = SYMBOL.search(line)
            if not match:
                continue
            name, level, source, index = match.groups()
            if name in seen:
                raise SystemExit(f"duplicate initcall identifier: {name}")
            seen.add(name)
            member = line.rsplit(": ", 1)[0]
            groups.setdefault(base_section(level), {}).setdefault(
                (member, source), []).append((int(index), name))
        if symbols.wait():
            raise SystemExit(f"{nm} failed while listing initcalls")
    if not seen:
        raise SystemExit("no ThinLTO initcall records")

    print("SECTIONS {")
    for section, sources in groups.items():
        print(f"  {section} : {{")
        for calls in sources.values():
            for _, name in sorted(calls):
                print(f"    *({section}..{name})")
        print("  }")
    print("}")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2:])
