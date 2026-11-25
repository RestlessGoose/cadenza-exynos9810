#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare Samsung FIPS coverage and verify embedded metadata without writing ELF files."""

import argparse
from collections import Counter
import hmac
import os
from pathlib import Path
import re
import struct
import subprocess

from ELF import ELF


GROUPS = {
    "crypto": "crypto",
    "crypto_asm": "arch/arm64/crypto",
    "fmp": "drivers/crypto/fmp",
}
SECTIONS = {"text": ".text", "rodata": ".rodata", "init": ".init.text"}
HMAC_KEY = b"The quick brown fox jumps over the lazy dog"


def require(condition, message):
    if not condition:
        raise ValueError(message)


class Image:
    def __init__(self, path):
        self.path = path
        self.elf = ELF(str(path))
        sections = self.readelf("-SW")
        names = dict(re.findall(r"^\s*\[\s*(\d+)\]\s+(\S+)", sections, re.M))
        self.symbols = []
        self.named = {}
        for line in self.readelf("-sW").splitlines():
            fields = line.split()
            if len(fields) != 8 or fields[6] not in names:
                continue
            _, address, size, kind, _, _, index, name = fields
            if kind in ("SECTION", "FILE") or name.startswith(("$x", "$d")):
                continue
            size = int(size, 16) if size.startswith("0x") else int(size)
            symbol = (int(address, 16), size, kind, name, names[index])
            self.symbols.append(symbol)
            self.named.setdefault(name, []).append(symbol)

    def readelf(self, option):
        return subprocess.check_output(["readelf", option, self.path], text=True,
                                       env={**os.environ, "LC_ALL": "C"})

    def symbol(self, name):
        symbols = self.named.get(name, ())
        require(len(symbols) == 1, f"{self.path}: expected one {name}, found {len(symbols)}")
        return symbols[0]

    def region(self, group, kind):
        section = SECTIONS[kind]
        first = self.symbol(f"first_{group}_{kind}")
        last = self.symbol(f"last_{group}_{kind}")
        start, end = first[0], last[0]
        require(first[4] == last[4] == section and start < end,
                f"{self.path}: misplaced {group} {section} boundaries")
        symbols = Counter((name, symkind, size, address - start)
                          for address, size, symkind, name, symsec in self.symbols
                          if symsec == section and start <= address < end)
        require(all(offset + size <= end - start for _, _, size, offset in symbols),
                f"{self.path}: a symbol crosses the {group} {section} boundary")
        return start, end, symbols

    def read_at(self, address, length):
        with self.path.open("rb") as stream:
            stream.seek(self.elf.vaddr_to_file_offset(address))
            data = stream.read(length)
        require(len(data) == length, f"{self.path}: short read at {address:#x}")
        return data

    def relocations(self, start, end):
        return sorted(addr for addr in self.elf.get_relocs()
                      if addr and start < addr + 8 and addr < end)

    def verify_metadata(self, module):
        group_names = ("crypto", "crypto_asm") if module == "crypto" else ("fmp",)
        ranges = []
        holes = 0
        for group in group_names:
            for kind in SECTIONS:
                start, end, _ = self.region(group, kind)
                cursor = start
                relocs = self.relocations(start, end)
                require(not relocs or (group == module and kind == "rodata"),
                        f"{self.path}: unexpected relocation in {group} {kind}")
                for addr in relocs:
                    require(cursor <= addr and addr + 8 <= end,
                            f"{self.path}: overlapping or out-of-range relocation at {addr:#x}")
                    if cursor < addr:
                        ranges.append((cursor, addr))
                    cursor = addr + 8
                if cursor < end:
                    ranges.append((cursor, end))
                holes += len(relocs)

        ranges.sort()
        require(all(left[1] <= right[0] for left, right in zip(ranges, ranges[1:])),
                f"{self.path}: overlapping {module} measurement ranges")
        marker = self.symbol(f"last_{module}_rodata")
        metadata = {}
        for name in (f"integrity_{module}_addrs", f"{module}_buildtime_address",
                     f"builtime_{module}_hmac"):
            addr, size, _, _, section = self.symbol(name)
            require(section == ".rodata" and addr >= marker[0] + marker[1] and
                    all(end <= addr or addr + size <= start for start, end in ranges),
                    f"{self.path}: misplaced {name}")
            metadata[name] = (addr, self.read_at(addr, size))

        table = metadata[f"integrity_{module}_addrs"][1]
        encoded = b"".join(struct.pack("<QQ", start, end) for start, end in ranges)
        require(len(table) >= len(encoded) + 16 and table == encoded.ljust(len(table), b"\0"),
                f"{self.path}: {module} range table mismatch")
        base, stored_base = metadata[f"{module}_buildtime_address"]
        require(stored_base == struct.pack("<Q", base), f"{self.path}: {module} base mismatch")
        digest = hmac.new(HMAC_KEY, digestmod="sha256")
        for start, end in ranges:
            digest.update(self.read_at(start, end - start))
        require(hmac.compare_digest(digest.digest(), metadata[f"builtime_{module}_hmac"][1]),
                f"{self.path}: {module} HMAC mismatch")
        print(f"{self.path}: {module}: {len(ranges)} ranges, {holes} RELA exclusions, HMAC verified")


def compare(baseline, candidate, natives, exact):
    for group, directory in GROUPS.items():
        native = Image(natives / directory / "fips-native.o") if natives else None
        for kind in SECTIONS:
            old_start, old_end, old = baseline.region(group, kind)
            new_start, new_end, new = candidate.region(group, kind)
            if exact:
                require((old_end - old_start, old) == (new_end - new_start, new),
                        f"{group} {kind}: baseline-relative layout changed")
            else:
                old_names = Counter((name, symkind) for name, symkind, _, _ in old.elements())
                new_names = Counter((name, symkind) for name, symkind, _, _ in new.elements())
                require(not old_names - new_names,
                        f"{group} {kind}: baseline symbols missing: {list((old_names - new_names).elements())}")
            if native:
                start, end, symbols = native.region(group, kind)
                require((end - start, symbols) == (new_end - new_start, new),
                        f"{group} {kind}: final link changed native group layout")
            old_holes = baseline.relocations(old_start, old_end)
            new_holes = candidate.relocations(new_start, new_end)
            require(len(old_holes) == len(new_holes) and
                    (not exact or [x - old_start for x in old_holes] ==
                     [x - new_start for x in new_holes]),
                    f"{group} {kind}: relocation exclusions differ")
            print(f"{group} {kind}: {sum(new.values())} symbols, {new_end - new_start} bytes")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path, help="validated non-LTO vmlinux")
    parser.add_argument("candidate", type=Path, help="post-processed ThinLTO vmlinux")
    parser.add_argument("--native-dir", type=Path, required=True,
                        help="output tree holding the three fips-native.o files")
    parser.add_argument("--exact", action="store_true",
                        help="also require exact baseline-relative sizes and offsets for a saved-object relink")
    args = parser.parse_args()
    try:
        baseline, candidate = Image(args.baseline), Image(args.candidate)
        for image in (baseline, candidate):
            for module in ("crypto", "fmp"):
                image.verify_metadata(module)
        compare(baseline, candidate, args.native_dir, args.exact)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
