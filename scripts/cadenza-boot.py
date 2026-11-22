#!/usr/bin/env python3
"""Assemble and validate Cadenza's Samsung legacy boot payloads."""

import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import zipfile

PAGE_SIZE = 2048
DTBH_HEADER = struct.Struct('<4sII')
DTBH_ENTRY = struct.Struct('<8I')
CHIP = 0x2652
PLATFORM = 0x50a6
SUBTYPE = 0x217584da
FOOTER = b'SEANDROIDENFORCE'
FLOYDROM_STAGE = 'floyd/device/kernel/ramdisk.img'
FLOYDROM_STAGE_SIZE = 1009680
FLOYDROM_STAGE_SHA256 = 'fd76521e973e32da513afd0517cef037c604d8bf88b6c8749bdcf63dfda8366a'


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


def boot_id(components):
    digest = hashlib.sha1()
    for data in components:
        digest.update(data)
        digest.update(struct.pack('<I', len(data)))
    return digest.digest()


def validate_boot_image(image, header, components):
    require(len(header) == PAGE_SIZE and image[:8] == header[:8] == b'ANDROID!',
            'expected legacy Android boot image')
    sizes_and_params = struct.unpack_from('<10I', image, 8)
    kernel, ramdisk, second, page, dtbh = (sizes_and_params[i] for i in (0, 2, 4, 7, 8))
    require(page == PAGE_SIZE and second == 0, 'unexpected Android page size or second stage')
    # The original header must match outside of component sizes and the SHA-1 ID.
    for start, end in [(0, 8), (12, 16), (20, 40), (44, 576), (596, PAGE_SIZE)]:
        require(image[start:end] == header[start:end], 'Android boot header metadata changed')

    offset = page
    for name, size, expected in zip(('kernel', 'ramdisk', 'second stage', 'DTBH'),
                                    (kernel, ramdisk, second, dtbh), components):
        require(size == len(expected) and image[offset:offset + size] == expected,
                f'boot {name} differs from the input')
        offset += align(size, page)
    require(image[offset:] == FOOTER, 'Samsung SEANDROIDENFORCE trailer missing or altered')
    require(image[576:596] == boot_id(components), 'Android boot image ID mismatch')


def validate_boot(args):
    validate_boot_image(args.image.read_bytes(), args.header.read_bytes(),
                        (args.kernel.read_bytes(), args.ramdisk.read_bytes(), b'',
                         args.dtbh.read_bytes()))


def read_floydrom(source):
    with source.open('rb') as stream:
        if stream.read(8) == b'ANDROID!':
            stream.seek(0)
            image = stream.read(FLOYDROM_STAGE_SIZE + 1)
        else:
            with zipfile.ZipFile(stream) as archive:
                try:
                    member = archive.getinfo(FLOYDROM_STAGE)
                except KeyError:
                    raise ValueError(f'Build 22 ZIP is missing {FLOYDROM_STAGE}') from None
                require(member.file_size == FLOYDROM_STAGE_SIZE, 'unexpected staged image size')
                image = archive.read(member)
    require(len(image) == FLOYDROM_STAGE_SIZE and
            hashlib.sha256(image).hexdigest() == FLOYDROM_STAGE_SHA256,
            'expected the original FloydROM Build 22 staged image')

    header = image[:PAGE_SIZE]
    ramdisk_size = struct.unpack_from('<I', header, 16)[0]
    ramdisk = image[PAGE_SIZE:PAGE_SIZE + ramdisk_size]
    # The verified staged container has no kernel or second-stage payload.
    dtbh = image[PAGE_SIZE + align(ramdisk_size):-len(FOOTER)]
    validate_boot_image(image, header, (b'', ramdisk, b'', dtbh))
    dtbh_payload(dtbh, (26, 255))
    return header, ramdisk


def pack_floydrom(args):
    header, ramdisk = read_floydrom(args.source)
    kernel = args.kernel.read_bytes()
    dtbh = args.dtbh.read_bytes()
    require(kernel, 'missing kernel payload')
    dtbh_payload(dtbh, (26, 255))
    components = (kernel, ramdisk, b'', dtbh)

    new_header = bytearray(header)
    struct.pack_into('<I', new_header, 8, len(kernel))
    struct.pack_into('<I', new_header, 40, len(dtbh))
    new_header[576:596] = boot_id(components)
    image = b''.join((new_header, *(data.ljust(align(len(data)), b'\0')
                                    for data in components), FOOTER))
    validate_boot_image(image, header, components)
    with args.output.open('xb') as output:
        output.write(image)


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
    check_floyd = commands.add_parser('check-floydrom')
    check_floyd.add_argument('source', type=Path)
    floyd = commands.add_parser('pack-floydrom')
    for name in ('source', 'kernel', 'dtbh', 'output'):
        floyd.add_argument(name, type=Path)
    args = parser.parse_args()
    try:
        if args.command == 'pack-dtbh':
            pack_dtbh(args)
        elif args.command == 'check-floydrom':
            read_floydrom(args.source)
        elif args.command == 'pack-floydrom':
            pack_floydrom(args)
        else:
            validate_boot(args)
    except subprocess.CalledProcessError as exc:
        parser.exit(1, f'Cadenza boot image: DTC failed: {exc.stderr.decode().strip()}\n')
    except (OSError, ValueError, struct.error, zipfile.BadZipFile, RuntimeError) as exc:
        parser.exit(1, f'Cadenza boot image: {exc}\n')


if __name__ == '__main__':
    main()
