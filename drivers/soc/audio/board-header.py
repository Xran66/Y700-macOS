#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the audio drivers' shared board description."""
from pathlib import Path
import sys
import tomllib

board = tomllib.loads(Path(sys.argv[1]).read_text())
lines = ['// SPDX-License-Identifier: BSD-2-Clause-Patent', '#pragma once']
for key, value in board['adsp'].items():
    lines.append(f'#define ERHAI_ADSP_{key.upper()} {value:#x}ULL')
audio = board['audio']
iface = audio.get('interface', 'tdm')
amp = audio.get('amp', 'aw88261')
lines.append(f'#define ERHAI_AUDIO_INTERFACE_MI2S_SD1 {1 if iface == "mi2s_sd1" else 0}U')
lines.append(f'#define ERHAI_AUDIO_AMP_AW88461 {1 if amp == "aw88461" else 0}U')
for key in ('tlmm', 'smmu', 'smmu_size', 'tdm_slots', 'sample_rate', 'slot_width'):
    lines.append(f'#define ERHAI_AUDIO_{key.upper()} {audio[key]:#x}U')
def array(key, values):
    vals = list(values) if values else [0]
    lines.append(f'static const unsigned {key}[] = {{' + ', '.join(hex(v) for v in vals) + '};')
mix = audio.get('speaker_mix', [])
lines.append(f'#define ERHAI_AUDIO_HAS_SPEAKER_MIX {1 if mix else 0}U')
array('erhai_speaker_mix', mix)
default_route = [[0, 1, 0, 1], [1, 1, 0, 0], [1, 0, 1, 0], [0, 0, 1, 1]]
array('erhai_speaker_route', [v for row in audio.get('speaker_route', default_route) for v in row])
array('erhai_tdm_pins', audio['tdm_pins'])
array('erhai_i2c_pins', [p for pair in audio['i2c_pins'] for p in pair])
array('erhai_amp_channels', [n for group in audio['amp_channels'] for n in group])
array('erhai_smartpa_addrs', audio.get('smartpa_addresses', [0x34, 0x35, 0x36]))
streams = []
for sid, mask in audio['pcm_stream_groups']:
    subset = mask
    while True:
        streams.append(sid | subset)
        if subset == 0:
            break
        subset = (subset - 1) & mask
array('erhai_audio_sids', sorted(set(streams)))
Path(sys.argv[2]).write_text('\n'.join(lines)+'\n')
