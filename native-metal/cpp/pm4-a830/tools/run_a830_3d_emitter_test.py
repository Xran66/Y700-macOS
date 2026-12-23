#!/usr/bin/env python3
"""Build & run the production A830 PM4 emitter 3D test and decode with cffdump.

Emits a GMEM UBWC pass + a SYSMEM TILE6_3 depth pass through the production
`nm_pm4_a830_emit_batch` path (sources in `cpp/pm4-a740/src` compiled with
`-DNM_PM4_TARGET_A830=1`), writes a Mesa `.rd` stream and validates the Gen8 3D
register encodings against pinned Mesa 85fda3b36405 `cffdump`.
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
    "RB_VIEWPORT_ZCLAMP_MIN[0].REG: 0.000000",
    "RB_VIEWPORT_ZCLAMP_MAX[0].REG: 1.000000",
    "RB_VIEWPORT_ZCLAMP_MIN[0x1].REG: 0.125000",
    "RB_VIEWPORT_ZCLAMP_MAX[0x1].REG: 0.875000",
    "RB_VIEWPORT_ZCLAMP_MIN[0x2].REG: 0.250000",
    "RB_VIEWPORT_ZCLAMP_MAX[0x2].REG: 1.000000",
    "TPL1_BIN_SIZE",
    "TPL1_A2D_BIN_SIZE",
    "SP_BIN_SIZE",
    "RB_MRT_GMEM_DIMENSION",
    "RB_DEPTH_GMEM_DIMENSION",
    "RB_STENCIL_GMEM_DIMENSION",
    "VPC_ATTR_BUF_GMEM_SIZE",
    "VPC_POS_BUF_GMEM_SIZE",
    "VPC_POS_BUF_GMEM_BASE",
    "VPC_BV_POS_BUF_GMEM_BASE",
    "PC_POS_BUF_GMEM_SIZE",
    "PC_BV_POS_BUF_GMEM_SIZE",
    "SP_ALPHA_TEST_CNTL",
    "RB_CCU_CACHE_CNTL",
    "GRAS_SU_CNTL",
    "GRAS_SC_CNTL",
    "RB_CNTL",
    "GRAS_SC_BIN_CNTL",
    "RB_PS_CNTL",
    "PC_VS_INPUT_CNTL: { INSTR_CNT = 2 | SIDEBAND_CNT = 1 }",
    "GRAS_RAST_CNTL: { MODE = POLYMODE6_TRIANGLES }",
    "GRAS_SU_STEREO_CNTL",
    "SP_MRT_BLEND_CNTL[0].REG: { COMPONENT_WRITE_MASK = 0xf }",
    # HW VSC binning pass on A830 (multi-tile 2560x1440 GMEM pass, 4 draws, IB2 enabled)
    "VFD_RENDER_MODE: { RENDER_MODE = BINNING_PASS }",
    "VSC_BIN_SIZE: { BINW = 864 | BINH = 1440 }",
    "VSC_EXPANDED_BIN_CNTL: { NX = 3 | NY = 1 }",
    "VSC_PIPE_CONFIG[0x2].REG: { X = 2 | Y = 0 | W = 1 | H = 1 }",
    "MODE = RM6_BIN_VISIBILITY",
    "event VSC_BINNING_START",
    "event VSC_BINNING_END",
    "RENDER_MODE = BINNING_PASS",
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
        bin_path = td_path / "pm4_a830_3d_test"
        rd_path = td_path / "a830_3d.rd"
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
            str(PM4_A830_DIR / "tests/pm4_a830_3d_test.cpp"),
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
            Path("/tmp/a830_3d_cffdump.txt").write_text(out)
            raise SystemExit("Missing expected A830 3D emitter tokens:\n  " + "\n  ".join(missing) +
                             "\n(full cffdump output saved to /tmp/a830_3d_cffdump.txt)")
        print(f"PASS: production A830 3D emitter .rd decoded cleanly by cffdump ({len(REQUIRED_TOKENS)} tokens)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
