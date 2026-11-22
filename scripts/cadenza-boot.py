#!/usr/bin/env python3
"""Assemble the Cadenza DTBH v2 table and check the legacy Android boot image."""

import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess

PAGE_SIZE = 2048
DTBH_HEADER = struct.Struct('<4sII')
DTBH_ENTRY = struct.Struct('<8I')
CHIP = 0x2652
PLATFORM = 0x50a6
SUBTYPE = 0x217584da
FOOTER = b'SEANDROIDENFORCE'


def require(condition, message):
    if not condition:
        raise ValueError(message)


def align(size, page=PAGE_SIZE):
    return (size + page - 1) // page * page


def dtbh_payload(blob, revision):
    require(DTBH_HEADER.unpack_from(blob) == (b'DTBH', 2, 1),
            'expected one Samsung DTBH v2 entry')
    chip, platform, subtype, first, last, offset, size, delimiter = DTBH_ENTRY.unpack_from(
        blob, DTBH_HEADER.size)
    require((chip, platform, subtype, first, last, delimiter) ==
            (CHIP, PLATFORM, SUBTYPE, *revision, 0x20), 'unexpected Samsung DTBH identifiers')
    require(offset == PAGE_SIZE and offset + size == len(blob), 'invalid DTBH slot bounds')
    magic, total = struct.unpack_from('>II', blob, offset)
    require(magic == 0xd00dfeed and total >= 40 and size == align(total), 'invalid FDT or DTBH size')
    require(not any(blob[DTBH_HEADER.size + DTBH_ENTRY.size:offset]) and
            not any(blob[offset + total:]), 'invalid Samsung DTBH padding')
    return blob[offset:offset + total]


def check_dtb(data, dtc, revision):
    tree = subprocess.run([dtc, '-q', '-I', 'dtb', '-O', 'dts'], input=data,
                          capture_output=True, check=True).stdout.decode()
    for name, expected in [('chip', CHIP), ('hw_rev', revision[0]), ('hw_rev_end', revision[1])]:
        match = re.search(r'^\tmodel_info-' + name + r' = <(0x[0-9a-f]+|[0-9]+)>;$', tree, re.M)
        require(match and int(match[1], 0) == expected, f'invalid model_info-{name} for {revision}')
    for name, expected in [('platform', 'android'), ('subtype', 'samsung')]:
        require(f'\tmodel_info-{name} = "{expected}";' in tree, f'invalid model_info-{name} for {revision}')

    fstab = re.search(r'^\tfirmware \{\s*\n\t\tandroid \{.*?\n\t{3}fstab \{(.*?)\n\t{3}\};',
                      tree, re.M | re.S)
    require(fstab, f'/firmware/android/fstab missing for {revision}')
    for name in ('system', 'vendor', 'odm'):
        node = re.search(r'\n\t{4}' + name + r' \{(.*?)\n\t{4}\};', fstab[1], re.S)
        require(node and re.findall(r'\bfsmgr_flags = "([^"]+)";', node[1]) == ['wait'],
                f'expected {name}/fsmgr_flags = "wait" for {revision}')


def pack_dtbh(args):
    revision = (args.hw_rev_start, args.hw_rev_end)
    dtb = args.dtb.read_bytes()
    require(len(dtb) >= 40 and struct.unpack_from('>II', dtb) == (0xd00dfeed, len(dtb)),
            f'invalid FDT header in {args.dtb}')
    check_dtb(dtb, args.dtc, revision)
    size = align(len(dtb))
    entry = DTBH_ENTRY.pack(CHIP, PLATFORM, SUBTYPE, *revision, PAGE_SIZE, size, 0x20)
    # The zero-filled header page also contains CrownTrail's end-of-table marker.
    table = (DTBH_HEADER.pack(b'DTBH', 2, 1) + entry).ljust(PAGE_SIZE, b'\0')
    table += dtb.ljust(size, b'\0')
    require(dtbh_payload(table, revision) == dtb, 'DTBH does not match the compiled DTB')
    args.output.write_bytes(table)


def validate_boot(args):
    image = args.image.read_bytes()
    header = args.header.read_bytes()
    require(len(header) == PAGE_SIZE and image[:8] == header[:8] == b'ANDROID!',
            'expected legacy Android boot image')
    sizes_and_params = struct.unpack_from('<10I', image, 8)
    kernel, ramdisk, second, page, dtbh = (sizes_and_params[i] for i in (0, 2, 4, 7, 8))
    require(page == PAGE_SIZE and second == 0, 'unexpected Android page size or second stage')
    # The original header must match outside of component sizes and the SHA-1 ID.
    for start, end in [(0, 8), (12, 16), (20, 40), (44, 576), (596, PAGE_SIZE)]:
        require(image[start:end] == header[start:end], 'Android boot header metadata changed')

    offset = page
    digest = hashlib.sha1()
    components = [(kernel, args.kernel), (ramdisk, args.ramdisk), (second, None), (dtbh, args.dtbh)]
    for size, path in components:
        data = image[offset:offset + size]
        expected = path.read_bytes() if path else b''
        require(size == len(expected) and data == expected, f'boot component differs from {path}')
        digest.update(data)
        digest.update(struct.pack('<I', size))
        offset += align(size, page)
    require(image[offset:] == FOOTER, 'Samsung SEANDROIDENFORCE trailer missing or altered')
    require(image[576:596] == digest.digest(), 'Android boot image ID mismatch')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    pack = commands.add_parser('pack-dtbh')
    pack.add_argument('dtb', type=Path)
    pack.add_argument('dtc', type=Path)
    pack.add_argument('hw_rev_start', type=int)
    pack.add_argument('hw_rev_end', type=int)
    pack.add_argument('output', type=Path)
    validate = commands.add_parser('validate-boot')
    for name in ('image', 'header', 'kernel', 'ramdisk', 'dtbh'):
        validate.add_argument(name, type=Path)
    args = parser.parse_args()
    try:
        if args.command == 'pack-dtbh':
            pack_dtbh(args)
        else:
            validate_boot(args)
    except subprocess.CalledProcessError as exc:
        parser.exit(1, f'Cadenza boot image: DTC failed: {exc.stderr.decode().strip()}\n')
    except (OSError, ValueError, struct.error) as exc:
        parser.exit(1, f'Cadenza boot image: {exc}\n')


if __name__ == '__main__':
    main()
