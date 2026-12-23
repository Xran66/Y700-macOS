#!/usr/bin/env python3
"""Build & run the production A830 PM4 emitter smoke test and decode with cffdump.

The production emitter sources in `cpp/pm4-a740/src` are compiled a second time with
`-DNM_PM4_TARGET_A830=1` (A8XX register headers, namespace `nm::pm4_gen8`, C ABI
`nm_pm4_a830_*`).  The test emits a compute + buffer-blit CommandBatch through the
production `nm_pm4_a830_emit_batch` path, writes a Mesa `.rd` stream and checks that
pinned Mesa `cffdump` decodes it with zero malformed/unknown packets and the expected
Gen8 tokens (`chip_id 0x44050000`, A8XX static init, bindless invalidate, 0x8e7 counter).
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
PM4_A740_DIR = REPO_ROOT / "cpp/pm4-a740"
PM4_A830_DIR = REPO_ROOT / "cpp/pm4-a830"
DEFAULT_CFFDUMP = REPO_ROOT / "build/mesa-host-85fda3b36405/build/src/freedreno/decode/cffdump"

SOURCES = [
    "src/ib_writer.cpp",
    "src/descriptors_a740.cpp",
    "src/ubwc_a740.cpp",
    "src/gmem_a740.cpp",
    "src/sysmem_3d.cpp",
    "src/emitter.cpp",
]

FORBIDDEN = [
    re.compile(r"\bcould not\b", re.IGNORECASE),
    re.compile(r"\bmalformed\b", re.IGNORECASE),
    re.compile(r"\bunhandled\b", re.IGNORECASE),
    re.compile(r"\btruncat", re.IGNORECASE),
    re.compile(r"\?\?\?"),
    re.compile(r"\bunknown opcode\b", re.IGNORECASE),
    re.compile(r"\bunknown pkt\b", re.IGNORECASE),
    re.compile(r"\binvalid pkt\b", re.IGNORECASE),
]

REQUIRED_TOKENS = [
    "chip_id: 0x44050000",
    "GRAS_BIN_FOVEAT_XY_FDM[0].OFFSET",
    "GRAS_BIN_FOVEAT_XY_FDM[0x5].OFFSET",
    "RB_RESOLVE_CNTL_5",
    "SP_CS_BINDLESS_INVALIDATE: 0x1",
    "SP_GFX_BINDLESS_INVALIDATE: 0x1",
    "SP_CS_CNTL_0: { THREADSIZE = THREAD128",
    "opcode: CP_EXEC_CS (33)",
    "opcode: CP_MEM_WRITE",
    "REG = 0x8e7",
    "CP_ALWAYS_ON_COUNTER",
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cxx", default=os.environ.get("CXX", "clang++"))
    ap.add_argument("--cffdump", default=str(DEFAULT_CFFDUMP))
    args = ap.parse_args()

    cffdump = Path(args.cffdump)
    if not cffdump.is_file():
        raise SystemExit(f"Missing cffdump at {cffdump} (run tools/build_mesa_host.py first)")

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        bin_path = td_path / "pm4_a830_prod_test"
        rd_path = td_path / "a830_prod.rd"
        cmd = [
            args.cxx,
            "-std=c++20",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Wno-missing-field-initializers",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-omit-frame-pointer",
            "-DNM_PM4_TARGET_A830=1",
            f"-I{REPO_ROOT / 'schema/include'}",
            f"-I{PM4_A740_DIR / 'include'}",
            f"-I{PM4_A830_DIR / 'include'}",
            f"-I{PM4_A740_DIR / 'third_party/mesa-registers/generated'}",
            *(str(PM4_A740_DIR / s) for s in SOURCES),
            str(PM4_A830_DIR / "tests/pm4_a830_prod_test.cpp"),
            "-o",
            str(bin_path),
        ]
        print("+", " ".join(cmd), flush=True)
        subprocess.run(cmd, check=True, cwd=REPO_ROOT)
        subprocess.run([str(bin_path), str(rd_path)], check=True, cwd=REPO_ROOT)

        proc = subprocess.run(
            [str(cffdump), "--no-color", str(rd_path)],
            capture_output=True,
            text=True,
            check=True,
        )
        if proc.stderr.strip():
            raise SystemExit(f"cffdump stderr non-empty:\n{proc.stderr}")
        out = proc.stdout
        for pat in FORBIDDEN:
            m = pat.search(out)
            if m:
                raise SystemExit(f"Forbidden cffdump pattern {pat.pattern!r}: {m.group(0)!r}")
        missing = [tok for tok in REQUIRED_TOKENS if tok not in out]
        if missing:
            raise SystemExit("Missing expected A830 production emitter tokens:\n  " + "\n  ".join(missing))
        print(f"PASS: production A830 emitter .rd decoded cleanly by cffdump ({len(REQUIRED_TOKENS)} tokens)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
