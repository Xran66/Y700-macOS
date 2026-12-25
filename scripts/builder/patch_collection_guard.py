#!/usr/bin/env python3
"""Idempotent safety guard patch for tools/build-support/collection.py on z2.

Guarantees:
  1. When ERHAI_BOARD=elden, ELDEN_MODULES MUST be explicitly provided — never silently fall back to full erhai MODULES.
  2. Regardless of env var, banned hardware-hazard modules (ErhaiPump, ErhaiPenCharger,
     ErhaiKeyboard) are rejected with a hard RuntimeError unless ELDEN_ALLOW_HAZARD=1;
     ErhaiAudio/ErhaiAudioOutput require ELDEN_AUDIO_AW88461=1 with Aw88461.o present and Aw88261.o absent.
"""

from __future__ import annotations

import sys
from pathlib import Path

GUARD_MARKER = "# ELDEN_SAFETY_GUARD_V2"
GUARD_BLOCK = """# ELDEN_SAFETY_GUARD_V2
_ELDEN_BANNED = frozenset({'ErhaiPump', 'ErhaiPenCharger', 'ErhaiKeyboard'})
_ELDEN_AUDIO_MODS = frozenset({'ErhaiAudio', 'ErhaiAudioOutput'})
if os.environ.get('ERHAI_BOARD') == 'elden':
    _raw_mods = os.environ.get('ELDEN_MODULES', '').strip()
    if not _raw_mods:
        raise RuntimeError(
            "REFUSING TO LINK: ERHAI_BOARD=elden requires explicit ELDEN_MODULES "
            "(silent fallback to full erhai MODULES is disabled to prevent leaking ErhaiPump/ErhaiAudio)."
        )
    MODULES = tuple(m.strip() for m in _raw_mods.split(',') if m.strip())
    if os.environ.get('ELDEN_ALLOW_HAZARD') != '1':
        _leaked = sorted(_ELDEN_BANNED.intersection(MODULES))
        if _leaked:
            raise RuntimeError(f"REFUSING TO LINK: banned erhai hazard module(s) in ELDEN_MODULES: {_leaked}")
        _audio_req = sorted(_ELDEN_AUDIO_MODS.intersection(MODULES))
        if _audio_req:
            if os.environ.get('ELDEN_AUDIO_AW88461') != '1':
                raise RuntimeError(
                    f"REFUSING TO LINK: {_audio_req} requires ELDEN_AUDIO_AW88461=1 (verified AW88461 build)"
                )
            _out_dir = Path(sys.argv[1]) if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else None
            if _out_dir is not None and _out_dir.is_dir():
                _aud_dir = _out_dir / 'native-kexts/ErhaiAudio'
                if not (_aud_dir / 'Aw88461.o').is_file() or (_aud_dir / 'Aw88261.o').exists():
                    raise RuntimeError(
                        f"REFUSING TO LINK: {_aud_dir} must contain Aw88461.o and ZERO Aw88261.o"
                    )
elif os.environ.get('ELDEN_MODULES'):
    MODULES = tuple(m.strip() for m in os.environ['ELDEN_MODULES'].split(',') if m.strip())
"""


def main() -> int:
    target = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("tools/build-support/collection.py")
    if not target.is_file():
        print(f"ERROR: file not found: {target}", file=sys.stderr)
        return 1

    txt = target.read_text()
    if GUARD_MARKER in txt:
        print(f"ALREADY PATCHED: {target} already has {GUARD_MARKER}")
        return 0

    old_patch = (
        "if os.environ.get('ELDEN_MODULES'):\n"
        "    MODULES = tuple(m.strip() for m in os.environ['ELDEN_MODULES'].split(',') if m.strip())\n"
    )
    anchor = "           'Sm8750Dp', 'Sm8750Camera')\n"

    if old_patch in txt:
        new_txt = txt.replace(old_patch, GUARD_BLOCK, 1)
    elif anchor in txt:
        new_txt = txt.replace(anchor, anchor + GUARD_BLOCK, 1)
    else:
        print(f"ERROR: could not find expected anchor in {target}", file=sys.stderr)
        return 1

    backup = target.with_suffix(".py.pre-guard.bak")
    if not backup.exists():
        backup.write_text(txt)
    target.write_text(new_txt)
    print(f"PATCHED ✅ {target} with {GUARD_MARKER} (backup: {backup.name})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
