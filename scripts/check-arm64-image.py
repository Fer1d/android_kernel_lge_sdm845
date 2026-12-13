#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Check the STB_EM arm64 link and the image actually packaged with DTBs."""

from collections import Counter
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import zlib


# The final __modver section includes alignment padding after its stop symbol.
TABLES = {
    '.builtin_fw': ('__start_builtin_fw', '__end_builtin_fw'),
    '__tracepoints_ptrs': ('__start___tracepoints_ptrs', '__stop___tracepoints_ptrs'),
    '__modver': ('__start___modver', '__stop___modver'),
}


def sections(path):
    # llvm-readelf -SW: [Nr] Name Type Address Off Size ES Flg ...
    text = subprocess.check_output(['llvm-readelf', '-SW', path], text=True)
    for line in text.splitlines():
        fields = line.partition(']')[2].split()
        if len(fields) >= 10 and 'A' in fields[6]:
            yield fields[0], int(fields[2], 16), int(fields[4], 16), fields[6]


def fdt_size(data, pos, label):
    # This tree's dtc emits v17 with the reservation map before the root.
    if len(data) - pos < 40:
        raise ValueError(f'{label}: truncated FDT header at {pos}')
    magic, size, tree, strings, reserve, version, compat, _, names, nodes = \
        struct.unpack_from('>10I', data, pos)
    if magic != 0xd00dfeed or version != 17 or compat > version:
        raise ValueError(f'{label}: invalid FDT header at {pos}')
    if not 40 <= size <= len(data) - pos:
        raise ValueError(f'{label}: invalid totalsize {size} at {pos}')
    if (reserve % 8 or tree % 4 or not 40 <= reserve <= tree - 16
            or nodes < 16 or nodes % 4 or tree + nodes > strings
            or strings + names > size):
        raise ValueError(f'{label}: invalid FDT block bounds at {pos}')
    return size


def check_trees(boot, appended):
    # Compare multisets: legacy find order varies between filesystems.
    dts = boot / 'dts'
    bases = ['sdm845.dtb', 'sdm845-v2.dtb', 'sdm845-v2.1.dtb']
    blobs = []
    pos = 0
    while pos < len(appended):
        size = fdt_size(appended, pos, 'Image.gz-dtb')
        blobs.append(appended[pos:pos + size])
        pos += size
    if len(blobs) != len(bases):
        raise ValueError(f'Image.gz-dtb: expected {len(bases)} DTBs, got {len(blobs)}')
    if appended != (boot / 'dtb.img').read_bytes():
        raise ValueError('Image.gz-dtb: appended DTBs differ from dtb.img')
    if Counter(blobs) != Counter((dts / 'qcom' / name).read_bytes() for name in bases):
        raise ValueError('dtb.img: does not match SDM845 DTB list')

    src = Path(__file__).resolve().parents[1] / 'arch/arm64/boot/dts/lge'
    board = src / 'sdm845-judy/sdm845-judyln_lao_com'
    overlays = [dts / 'lge' / p.with_suffix('.dtbo').name for p in board.glob('*.dts')]
    data = (boot / 'dtbo.img').read_bytes()
    # scripts/mkdtboimg.py create: uncompressed v0 table, contiguous payloads.
    header = (0xd7b7ab1e, len(data), 32, 32, len(overlays), 32, 4096, 0)
    pos = 32 + 32 * len(overlays)
    if not overlays or len(data) < pos or struct.unpack_from('>8I', data) != header:
        raise ValueError('dtbo.img: invalid table header or overlay count')
    entries = []
    for i in range(len(overlays)):
        size, offset = struct.unpack_from('>II', data, 32 + 32 * i)
        if offset != pos or size != fdt_size(data, pos, 'dtbo.img'):
            raise ValueError(f'dtbo.img: invalid entry {i}')
        entries.append(data[pos:pos + size])
        pos += size
    if pos != len(data) or Counter(entries) != Counter(p.read_bytes() for p in overlays):
        raise ValueError('dtbo.img: does not match JUDYLN_LAO_COM overlay list')
    print(f'CHECK DT: {len(blobs)} DTBs ({len(appended)} bytes), {len(entries)} DTBOs')


def check(out):
    errors = []
    inputs = {name: size for name, _, size, _ in sections(out / 'vmlinux.o')
              if name in TABLES}
    final = list(sections(out / 'vmlinux'))
    orphans = [name for name, *_ in final
               if re.match(r'^\.(data|bss)\.\.compoundliteral(\.|$)', name)]
    if orphans:
        errors.append(f'{len(orphans)} orphan sections, e.g. {orphans[0]}')

    with (out / 'System.map').open() as stream:
        symbols = {name: int(addr, 16) for addr, _, name in map(str.split, stream)}
    for name, (start, stop) in TABLES.items():
        span = symbols[stop] - symbols[start]
        print(f'CHECK {name}: {span} bytes (input {inputs.get(name)})')
        if span <= 0 or span != inputs.get(name):
            errors.append(f'{name}: missing or mismatched symbol span')

    config = (out / '.config').read_text()
    pages, = re.findall(r'^CONFIG_ARM64_(\d+)K_PAGES=y$', config, re.M)
    page = int(pages) * 1024
    rtic, = (s for s in final if s[0] == '.bss_rtic')
    _, addr, size, flags = rtic
    end = addr + size
    states = {symbols['ss_initialized'], symbols['selinux_enforcing']}
    print(f'CHECK .bss_rtic: {addr:#x}..{end:#x} {flags}, page={page}')
    if ('W' not in flags or 'X' in flags or addr % page or size % page
            or not symbols['_sdata'] <= addr < end <= symbols['_edata']
            or len(states) != 2 or any(p % page or not addr <= p < end for p in states)
            or any(n != '.bss_rtic' and length and a < end and a + length > addr
                   for n, a, length, _ in final)):
        errors.append('.bss_rtic not on private writable data pages')

    generated = out / 'include/generated'
    headers = (generated / 'utsrelease.h').read_text() + (generated / 'compile.h').read_text()
    macros = dict(re.findall(r'^#define (\w+) "(.*)"$', headers, re.M))
    version = os.getenv('KBUILD_BUILD_VERSION') or (out / '.version').read_text().strip()
    banner = ('Linux version {UTS_RELEASE} ({LINUX_COMPILE_BY}@{LINUX_COMPILE_HOST}) '
              '({LINUX_COMPILER}) {UTS_VERSION}\n\0').format(**macros).encode()
    boot = out / 'arch/arm64/boot'
    image = (boot / 'Image').read_bytes()
    offset = symbols['linux_banner'] - symbols['_text']
    if not macros['UTS_VERSION'].startswith(f'#{version} ') or not image.startswith(banner, offset):
        errors.append(f'Image linux_banner differs from generated headers or build #{version}')
    print('CHECK expected version:', macros['UTS_RELEASE'], macros['UTS_VERSION'])
    gzip = zlib.decompressobj(16 + zlib.MAX_WBITS)
    if gzip.decompress((boot / 'Image.gz-dtb').read_bytes()) != image or not gzip.eof:
        errors.append('Image.gz-dtb: invalid kernel payload')
    else:
        check_trees(boot, gzip.unused_data)
    return errors


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(f'Usage: {sys.argv[0]} OUTPUT_DIR')
    try:
        failures = check(Path(sys.argv[1]))
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError, zlib.error) as exc:
        sys.exit(f'ERROR: cannot verify image: {exc}')
    if failures:
        sys.exit('\n'.join('ERROR: ' + message for message in failures))
