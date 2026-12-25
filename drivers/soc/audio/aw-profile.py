#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decode model profiles from the stock Awinic ACF v1 directory."""
import hashlib
import os
from pathlib import Path
import struct
import sys
import tomllib

repo = Path(__file__).resolve().parents[3]
args = sys.argv[1:]
board = os.environ.get('ERHAI_BOARD', 'erhai')
if '--board' in args:
    i = args.index('--board')
    board = args[i + 1]
    del args[i:i + 2]
out_path = Path(args[0])
pins = tomllib.loads((repo / 'pins/audio.lock.toml').read_text())['file']

if board == 'elden':
    pin = next(p for p in pins if p.get('board') == 'elden' and p['name'] == 'aw882xx_acf.bin')
    data = (repo / 'firmware/vendor/elden/audio' / pin['name']).read_bytes()
    digest_hex = hashlib.sha256(data).hexdigest()
    if digest_hex != pin['sha256']:
        raise ValueError(f'unexpected elden ACF digest: {digest_hex} != {pin["sha256"]}')
    size, count, start, version = struct.unpack_from('<4I', data, 52)
    if int.from_bytes(data[:4], 'little') != 0x0a15f908 or version != 1 or size != count * 64 or start + size > len(data):
        raise ValueError('unsupported elden ACF directory')
    profiles = {}
    for i in range(count):
        entry = start + i * 64
        channel, _, _, prof_mode, kind, length, offset, _ = struct.unpack_from('<4H4I', data, entry + 20)
        if kind != 4 or prof_mode != 0:
            continue
        if data[entry + 4:entry + 12] != b'aw88461\x00':
            raise ValueError('unexpected elden ACF chip identity')
        n, = struct.unpack_from('<I', data, offset + 60)
        if 64 + 4 * n != length or offset + length > len(data) or channel in profiles:
            raise ValueError('invalid elden register payload')
        regs = list(struct.iter_unpack('<2H', data[offset + 64:offset + length]))
        if not regs or regs.pop() != (0xff, 0):
            raise ValueError('missing AW88461 sentinel (0xff, 0)')
        if len(regs) != 74 or any(reg < 3 or reg > 0x6d for reg, _ in regs):
            raise ValueError('elden preset register range violation')
        reg_map = dict(regs)
        if reg_map.get(4) != 0xf240 or reg_map.get(5) != 11:
            raise ValueError(f'unexpected elden SYSCTRL/SYSCTRL2: {reg_map.get(4):#x}/{reg_map.get(5)}')
        profiles[channel] = regs
    if set(profiles) != {0, 1}:
        raise ValueError('incomplete elden stereo Music profiles')
    sha_bytes = ', '.join(f'0x{b:02x}u' for b in bytes.fromhex(digest_hex))
    rows = [', '.join(f'{{0x{r:02x}u, 0x{v:04x}u}}' for r, v in profiles[ch]) for ch in (0, 1)]
    out_path.write_text(
        '// SPDX-License-Identifier: LicenseRef-Lenovo-TB322FC-Stock\n'
        '#pragma once\n'
        '#include "Aw88461Logic.h"\n'
        'static constexpr unsigned char elden_aw88461_acf_sha256[32] = {' + sha_bytes + '};\n'
        'static constexpr elden::aw88461::RegPair elden_aw88461_profile[2][74] = {\n'
        + ''.join('    {' + r + '},\n' for r in rows)
        + '};\n'
    )
    sys.exit(0)

name = 'aw88261_acf.bin'
pin = next(p for p in pins if p.get('board', 'erhai') == 'erhai' and p['name'] == name)
data = (repo / 'firmware/vendor/erhai/audio' / name).read_bytes()
if hashlib.sha256(data).hexdigest() != pin['sha256']:
    raise ValueError('unexpected ACF digest')
size, count, start, version = struct.unpack_from('<4I', data, 52)
if int.from_bytes(data[:4], 'little') != 0x0a15f908 or version != 1 or size != count * 64 or start + size > len(data):
    raise ValueError('unsupported ACF directory')
profiles = {}
for i in range(count):
    channel, _, _, profile, kind, length, offset, _ = struct.unpack_from('<4H4I', data, start + i * 64 + 20)
    if kind != 4 or profile != 0:
        continue
    n, = struct.unpack_from('<I', data, offset + 60)
    if 64 + 4 * n != length or offset + length > len(data) or channel in profiles:
        raise ValueError('invalid register payload')
    regs = list(struct.iter_unpack('<2H', data[offset + 64:offset + length]))
    if any(reg >= 0x70 for reg, _ in regs):
        raise ValueError('preset contains a test/efuse register')
    profiles[channel] = regs
if set(profiles) != set(range(8)) or len(set(map(len, profiles.values()))) != 1:
    raise ValueError('incomplete music profiles')
rows = [', '.join(f'{{0x{r:02x},0x{v:04x}}}' for r, v in profiles[ch]) for ch in range(8)]
out_path.write_text('// SPDX-License-Identifier: LicenseRef-OnePlus-C34-Stock\n'
    'static const struct { unsigned short reg, value; } profile[8][' + str(len(profiles[0])) + '] = {\n'
    + ''.join('    {' + r + '},\n' for r in rows) + '};\n')
