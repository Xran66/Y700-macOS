#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify locally extracted Lenovo TB322FC stock firmware files against pinned SHA-256 digests.

Users must extract these firmware blobs from their own tablet's vendor_a and modem_a partitions.
This repository NEVER distributes proprietary Lenovo/Qualcomm firmware binaries.
"""
from __future__ import annotations

import argparse
import hashlib
import sys
import tomllib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CONFIG = REPO_ROOT / "config/elden_config.toml"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--config", type=Path, default=DEFAULT_CONFIG, help="Path to elden_config.toml")
    ap.add_argument("--fw-root", type=Path, required=True,
                    help="Directory containing elden_gpu_fw/, elden_touch_fw/, elden_wifi_fw/ (and optional elden_video_fw/, elden_audio_fw/)")
    ap.add_argument("--require-video", action="store_true",
                    help="Fail if elden_video_fw/vpu35_4v.mbn is missing (required for sm8750-video>=3)")
    ap.add_argument("--require-audio", action="store_true",
                    help="Fail if elden_audio_fw/aw882xx_acf.bin is missing (required for dual AW88461 speaker profiles)")
    args = ap.parse_args()

    cfg = tomllib.loads(args.config.read_text())
    fw = cfg["firmware"]
    expected = [
        ("elden_gpu_fw/gen80000_zap.mbn", fw["zap_mbn_sha256"], None),
        ("elden_gpu_fw/gen80000_gmu.bin", fw["gmu_bin_sha256"], None),
        ("elden_gpu_fw/gen80000_sqe.fw", fw["sqe_fw_sha256"], fw.get("sqe_fw_lenovo_stock_sha256")),
        ("elden_gpu_fw/gen80000_aqe.fw", fw["aqe_fw_sha256"], fw.get("aqe_fw_lenovo_stock_sha256")),
        ("elden_touch_fw/novatek_ts_csot_3k_fw.bin", fw["touch_fw_sha256"], None),
        ("elden_wifi_fw/amss20.bin", fw["wifi_amss_sha256"], None),
        ("elden_wifi_fw/phy_ucode20.elf", fw["wifi_phy_ucode_sha256"], None),
        ("elden_wifi_fw/aux_ucode20.elf", fw["wifi_aux_ucode_sha256"], None),
        ("elden_wifi_fw/bdwlan.elf", fw["wifi_bdwlan_sha256"], None),
        ("elden_wifi_fw/regdb.bin", fw["wifi_regdb_sha256"], None),
        ("elden_wifi_fw/qdss_trace_config_v2.cfg", fw["wifi_qdss_sha256"], None),
    ]
    vpu_rel = "elden_video_fw/vpu35_4v.mbn"
    if "vpu35_mbn_sha256" in fw and (args.require_video or (args.fw_root / vpu_rel).is_file()):
        expected.append((vpu_rel, fw["vpu35_mbn_sha256"], None))
    aud_rel = "elden_audio_fw/aw882xx_acf.bin"
    if "aw88461_acf_sha256" in fw and (args.require_audio or (args.fw_root / aud_rel).is_file()):
        expected.append((aud_rel, fw["aw88461_acf_sha256"], None))

    failed = 0
    for rel, want, alt_ref in expected:
        p = args.fw_root / rel
        if not p.is_file():
            print(f"[MISSING] {rel}")
            failed += 1
            continue
        got = sha256_file(p)
        if got == want:
            print(f"[PASS]    {rel} ({got[:16]}...)")
        elif alt_ref and got == alt_ref:
            print(f"[PASS*]   {rel} ({got[:16]}... — raw Lenovo vendor_a dump; keep upstream StockFirmware.h copy unless you also update StockFirmware.h)")
        else:
            print(f"[FAIL]    {rel}: got {got[:16]}... expected {want[:16]}...")
            failed += 1

    print(f"\nChecked {len(expected)} firmware pins: {len(expected) - failed} passed, {failed} failed.")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
