#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pre-flash hard gate & binary diff verifier for Lenovo Legion Y700 Gen 4 (TB322FC / elden).

Zero external dependencies (Python 3.11+ stdlib only).
Checks:
  1. BOOT.BIN / kernelcollection binary scan:
     - ZERO banned hardware-hazard modules (ErhaiPump, ErhaiPenCharger, ErhaiKeyboard; and ErhaiAudio/ErhaiAudioOutput unless built with verified elden AW88461 guards)
     - Required profile modules present
     - Required boot-args present (watchdog guard >= 180s, RTC offset 0xb0, builtin=1 for touch, USB cold-steps != bit 1)
     - Lenovo-signed gen80000_zap.mbn SHA-256 & cert marker present (and OPLUS zap absent)
     - Optional elden touch firmware & 6-file WCN7851 Wi-Fi firmware SHA-256 present (and OPLUS amss20.bin absent)
  2. boot_a image AVB Green Lock invariant check:
     - Exact 96 MiB (100,663,296 bytes)
     - AVBf footer + AVB0 header
     - rollback_index == 0, flags == 0, rollback_location == 0
     - Public key SHA-1 matches AOSP testkey_rsa4096.pem (2597c218...)
  3. qdl XML partition safety check:
     - Every <program> has file_sector_offset
     - ZERO writes overlapping protected LUN0 sda1..sda15 (6..5,972,391)
     - Every <program> matches an explicitly whitelisted target partition LBA/count
  4. Binary Diff against a baseline BOOT.BIN (e.g., KNOWN_GOOD)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
import tomllib
import xml.etree.ElementTree as ET
from pathlib import Path

_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CONFIG = _ROOT / "config/elden_config.toml" if (_ROOT / "config/elden_config.toml").is_file() else _ROOT / "elden_config.toml"
DRIVER_RE = re.compile(rb"org\.erhai\.driver\.[A-Za-z0-9_]+")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def extract_boot_args(data: bytes) -> str | None:
    idx = data.find(b"-v sheng-smp=")
    if idx < 0:
        idx = data.find(b"sheng-smp=")
    if idx < 0:
        return None
    end = data.find(b"\x00", idx)
    if end < 0:
        end = min(len(data), idx + 2048)
    head = data[idx:end].decode("ascii", errors="replace").strip()

    # boot-build-kc.py splits boot-args > 896 B into CommandLine + ADT /chosen/erhai-boot-args
    # ADT property encoding: 32-byte NUL-padded name + uint32le length + value bytes.
    adt_key = b"erhai-boot-args".ljust(32, b"\x00")
    kidx = data.find(adt_key)
    if kidx >= 0 and kidx + 36 <= len(data):
        (val_len,) = struct.unpack_from("<I", data, kidx + 32)
        if 0 < val_len <= 4096 and kidx + 36 + val_len <= len(data):
            tail = data[kidx + 36 : kidx + 36 + val_len].rstrip(b"\x00").decode("ascii", errors="replace").strip()
            if tail:
                return f"{head} {tail}"
    return head


def inspect_boot_bin(path: Path) -> dict:
    data = path.read_bytes()
    drivers = sorted(set(m.decode("ascii") for m in DRIVER_RE.findall(data)))
    boot_args_str = extract_boot_args(data)
    boot_args_tokens = boot_args_str.split() if boot_args_str else []
    return {
        "path": str(path),
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "drivers": drivers,
        "boot_args": boot_args_str,
        "boot_args_tokens": boot_args_tokens,
        "raw": data,
    }


def check_boot_bin(path: Path, cfg: dict, profile_name: str, strict_caution: bool = False) -> tuple[list[str], list[str], dict]:
    errors: list[str] = []
    warnings: list[str] = []

    if not path.is_file():
        return [f"BOOT.BIN not found: {path}"], warnings, {}

    profiles = cfg.get("profiles", {})
    if profile_name not in profiles:
        return [f"Unknown profile '{profile_name}'. Available: {sorted(profiles.keys())}"], warnings, {}

    prof = profiles[profile_name]
    info = inspect_boot_bin(path)
    data = info["raw"]
    drivers_set = set(info["drivers"])

    # 1. Banned modules — absolute hard fail (plus audio opt-in ban on non-AW88461 profiles)
    banned = list(cfg["modules"]["banned_bundle_ids"])
    if not prof.get("require_elden_aw88461", False):
        banned.extend(cfg["modules"].get("audio_opt_in_bundle_ids", ["org.erhai.driver.ErhaiAudio", "org.erhai.driver.ErhaiAudioOutput"]))
    leaked = [b for b in banned if b in drivers_set or b.encode("ascii") in data]
    if leaked:
        errors.append(f"BANNED module(s) leaked into {path.name}: {leaked}")

    # 2. Caution modules — transparent warning (or fail if --strict-caution)
    caution = [c for c in cfg["modules"].get("caution_bundle_ids", []) if c in drivers_set]
    if caution:
        msg = f"Caution board module(s) present in {path.name}: {caution}"
        if strict_caution:
            errors.append(msg)
        else:
            warnings.append(msg)

    # 3. Required profile modules
    req_mods = prof.get("required_bundle_ids", [])
    missing_mods = [m for m in req_mods if m not in drivers_set]
    if missing_mods:
        errors.append(f"Required module(s) missing for profile '{profile_name}': {missing_mods}")

    # 4. Boot-args checks
    if not info["boot_args"]:
        errors.append(f"Could not locate boot-args string in {path.name}")
    else:
        tokens = set(info["boot_args_tokens"])
        req_args = list(cfg["modules"].get("required_boot_args", [])) + list(prof.get("extra_boot_args", []))
        missing_args = [a for a in req_args if a not in tokens]
        if missing_args:
            errors.append(f"Required boot-arg(s) missing for profile '{profile_name}': {missing_args}")

        # Hard invariant: ErhaiTouch requires native-gop-display-builtin=1 (0 breaks direct touch routing)
        if "org.erhai.driver.ErhaiTouch" in req_mods and "native-gop-display-builtin=0" in tokens:
            errors.append("FORBIDDEN: native-gop-display-builtin=0 breaks ErhaiTouch direct-touch routing; must be 1")

        # Hard invariant: native-gop-display-rotate and erhai-touch-fixed-rotate must stay in lockstep (0 or 90)
        disp_rot_vals = [t.split("=", 1)[1] for t in tokens if t.startswith("native-gop-display-rotate=")]
        touch_rot_vals = [t.split("=", 1)[1] for t in tokens if t.startswith("erhai-touch-fixed-rotate=")]
        disp_rot = disp_rot_vals[0] if disp_rot_vals else "0"
        touch_rot = touch_rot_vals[0] if touch_rot_vals else "0"
        if disp_rot not in ("0", "90"):
            errors.append(f"FORBIDDEN: unsupported native-gop-display-rotate={disp_rot} (only 0 or 90 supported)")
        if touch_rot not in ("0", "90"):
            errors.append(f"FORBIDDEN: unsupported erhai-touch-fixed-rotate={touch_rot} (only 0 or 90 supported)")
        if "org.erhai.driver.ErhaiTouch" in req_mods and disp_rot != touch_rot:
            errors.append(
                f"FORBIDDEN: native-gop-display-rotate={disp_rot} and erhai-touch-fixed-rotate={touch_rot} "
                f"must be paired in lockstep when ErhaiTouch is enabled (unpaired 90-deg causes display/touch mismatch)"
            )

        # Hard invariant: erhai-boot-guard must be present and >= 180s (warn if < 300s)
        guard_vals = [int(t.split("=", 1)[1], 0) for t in tokens if t.startswith("erhai-boot-guard=") and t.split("=", 1)[1].isdigit()]
        if not guard_vals:
            errors.append("Required boot-arg 'erhai-boot-guard=<seconds>' missing (32s hardware watchdog hazard!)")
        elif guard_vals[0] < 180:
            errors.append(f"erhai-boot-guard={guard_vals[0]} is too short (< 180s)")
        elif guard_vals[0] < 300:
            warnings.append(f"erhai-boot-guard={guard_vals[0]} < 300s (may trip on slow post-power-cut APFS fsck)")

        # Hard invariant: if sm8750-usb=2 is active on elden, forbid kStepRepeater (bit 1 = erhai PMIC @fd00)
        if "sm8750-usb=2" in tokens:
            step_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("sm8750-usb-cold-steps=")]
            if not step_toks:
                errors.append("sm8750-usb=2 without sm8750-usb-cold-steps defaults to touching PMIC repeater @fd00; set 0x15!")
            else:
                try:
                    step_val = int(step_toks[0], 0)
                    if step_val & 0x02:
                        errors.append(
                            f"FORBIDDEN: sm8750-usb-cold-steps={step_toks[0]} has bit 1 (kStepRepeater @fd00) set; "
                            f"elden uses external NXP PTN3222 @4f (use 0x15)"
                        )
                    if not (step_val & 0x01):
                        warnings.append(
                            f"sm8750-usb-cold-steps={step_toks[0]} omits bit 0 (kStepRails); "
                            f"USB may fail to enumerate on cold boot (recommended 0x15)"
                        )
                except ValueError:
                    errors.append(f"Unparseable sm8750-usb-cold-steps={step_toks[0]}")

        # Hard invariant (Stage 4 Batch 9A / Pitfall #34): portrait rotate=0 profile must use
        # right-handed sm8750-sensors-axes=a-x+y-z (a+x-y-z inverts auto-rotation by 180 deg).
        if disp_rot == "0" and "sm8750-sensors-axes=a+x-y-z" in tokens:
            errors.append(
                "FORBIDDEN: sm8750-sensors-axes=a+x-y-z inverts portrait (rotate=0) auto-rotation by 180 deg; "
                "use right-handed sm8750-sensors-axes=a-x+y-z"
            )

        # Hard invariant (Stage 4 N3): never mix native-gop-display-flip=1 (DPU zero-copy) with
        # native-gop-display-rotate=90 unless hardware inline DPU rotation is verified.
        if "native-gop-display-flip=1" in tokens and "native-gop-display-rotate=90" in tokens:
            errors.append(
                "FORBIDDEN: native-gop-display-flip=1 combined with native-gop-display-rotate=90 "
                "(DPU scanout lacks verified 90-deg inline rotation; would display garbled unrotated frames)"
            )

        # Hard invariant (Stage 4 N5): elden has no WCD9390-USBSS; block erhai-port-events != 0
        # UNLESS DP-0 read-only FSA4480 observer (elden-dp=1 + EldenDpFsa4480: marker) is active.
        pe_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("erhai-port-events=")]
        dp_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("elden-dp=")]
        if dp_toks:
            if dp_toks[0] not in ("0", "1"):
                errors.append(
                    f"DP-0 READ-ONLY REDLINE: unsupported elden-dp={dp_toks[0]} (only 0 or 1 read-only allowed)"
                )
            elif dp_toks[0] == "1" and b"EldenDpFsa4480:" not in data:
                errors.append(
                    f"DP-0 READ-ONLY REDLINE: elden-dp=1 requires 'EldenDpFsa4480:' marker in {path.name} "
                    f"(rebuild Sm8750Dp with ERHAI_BOARD=elden)"
                )
        if pe_toks and pe_toks[0] != "0":
            dp0_ok = (pe_toks[0] == "1") and bool(dp_toks) and (dp_toks[0] == "1") and (b"EldenDpFsa4480:" in data)
            if not dp0_ok:
                errors.append(
                    f"FORBIDDEN: erhai-port-events={pe_toks[0]} (elden has no WCD9390-USBSS; "
                    f"requires elden-dp=1 + EldenDpFsa4480: marker or keep erhai-port-events=0)"
                )

        # Hard invariant (Stage 4 N4): block sm8750-video >= 3 (firmware load) unless Lenovo vpu35 pin exists.
        vid_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("sm8750-video=")]
        if vid_toks:
            try:
                vid_lvl = int(vid_toks[0], 0)
                if vid_lvl >= 3 and "vpu35_mbn_sha256" not in cfg.get("firmware", {}):
                    errors.append(
                        f"FORBIDDEN: sm8750-video={vid_lvl} loads VPU firmware without a pinned Lenovo "
                        f"firmware.vpu35_mbn_sha256 in elden_config.toml (risk of OnePlus vpu35_4v.mbn leak!)"
                    )
            except ValueError:
                errors.append(f"Unparseable sm8750-video={vid_toks[0]}")

        # Hard invariant (Stage 4 Batch 4B / Pitfall #26): when sm8750-sleep=1 is enabled without
        # Sm8750Dpu cold panel/DSI/MDSS restore (org.erhai.driver.Sm8750Dpu + sm8750-dpu>=2 +
        # sm8750-dpu-cold>=3), ss3 (state>=3) collapses CXSD/DDR and gpu-suspend-rails=0 drops
        # CX/MX, killing UEFI video-mode GOP scanout (permanent black wake).
        # Also block nonexistent hall-lid (bit 1) / pogo-kbd (bit 4) wake bits when lid/kbd are disabled.
        sleep_on = any(t == "sm8750-sleep=1" for t in tokens)
        dpu_lvl_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("sm8750-dpu=")]
        dpu_cold_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("sm8750-dpu-cold=")]
        try:
            dpu_lvl = int(dpu_lvl_toks[0], 0) if dpu_lvl_toks else 0
        except ValueError:
            dpu_lvl = 0
        try:
            dpu_cold = int(dpu_cold_toks[0], 0) if dpu_cold_toks else 0
        except ValueError:
            dpu_cold = 0
        dpu_cold_ready = (
            "org.erhai.driver.Sm8750Dpu" in drivers_set
            and dpu_lvl >= 2
            and dpu_cold >= 3
        )
        if sleep_on:
            state_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("sm8750-sleep-state=")]
            if state_toks and not dpu_cold_ready:
                try:
                    st_val = int(state_toks[0], 0)
                    if st_val >= 3:
                        errors.append(
                            f"FORBIDDEN: sm8750-sleep-state={st_val} (ss3 CXSD/DDR collapse) without "
                            f"Sm8750Dpu cold restore (sm8750-dpu>=2 + sm8750-dpu-cold>=3) kills live UEFI GOP "
                            f"scanout on elden (use state=2 or enable verified Sm8750Dpu cold path)"
                        )
                except ValueError:
                    errors.append(f"Unparseable sm8750-sleep-state={state_toks[0]}")

            if "sm8750-gpu-suspend=1" in tokens and not dpu_cold_ready:
                rail_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("sm8750-gpu-suspend-rails=")]
                try:
                    rail_val = int(rail_toks[0], 0) if rail_toks else 0
                    if rail_val == 0:
                        errors.append(
                            "FORBIDDEN: sm8750-gpu-suspend=1 with sm8750-gpu-suspend-rails=0 (default) "
                            "without Sm8750Dpu cold restore (sm8750-dpu>=2 + sm8750-dpu-cold>=3) drops CX/MX "
                            "needed by live GOP scanout (pass sm8750-gpu-suspend-rails=0x140)"
                        )
                except ValueError:
                    errors.append(f"Unparseable sm8750-gpu-suspend-rails={rail_toks[0]}")

            wake_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("sm8750-sleep-wake=")]
            if wake_toks:
                try:
                    wake_mask = int(wake_toks[0], 0)
                    if (wake_mask & 0x02) and "sm8750-policy-lid=0" in tokens:
                        errors.append(
                            f"FORBIDDEN: sm8750-sleep-wake={wake_toks[0]} arms lid wake (bit 1) on elden "
                            f"with sm8750-policy-lid=0 (use 0x1 power key)"
                        )
                    if (wake_mask & 0x10) and "sm8750-policy-kbd=0" in tokens:
                        errors.append(
                            f"FORBIDDEN: sm8750-sleep-wake={wake_toks[0]} arms pogo-kbd wake (bit 4) on elden "
                            f"with sm8750-policy-kbd=0 (use 0x1 power key)"
                        )
                except ValueError:
                    errors.append(f"Unparseable sm8750-sleep-wake={wake_toks[0]}")

        # Hard invariant (Perf P2/P3 / Pitfall #43): sm8750-gpu-llcc=1 (SCID 9/11) must keep
        # sm8750-llcc-island-live=1 (SCID 12 s2idle protection, P-NEG-1), sm8750-gpu-cohtest=1
        # (proves SMMU IO coherence for GPU-writable shared buffers), and sm8750-power-delay>=20
        # when sm8750-power is active (ordering fence so GPU programs LLCC before ADSP auth).
        llcc_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("sm8750-gpu-llcc=")]
        if llcc_toks:
            try:
                llcc_val = int(llcc_toks[0], 0)
            except ValueError:
                llcc_val = 0
                errors.append(f"Unparseable sm8750-gpu-llcc={llcc_toks[0]}")
            if llcc_val != 0:
                if "sm8750-llcc-island-live=1" not in tokens:
                    errors.append(
                        "FORBIDDEN: sm8750-gpu-llcc=1 requires sm8750-llcc-island-live=1 "
                        "(protects LLCC ISLAND1 SCID 12 across s2idle state=3, P-NEG-1)"
                    )
                if "sm8750-gpu-cohtest=1" not in tokens:
                    errors.append(
                        "FORBIDDEN: sm8750-gpu-llcc=1 requires sm8750-gpu-cohtest=1 "
                        "(must prove SMMU IO coherence for GPU-writable shared buffers)"
                    )
                pwr_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("sm8750-power=")]
                pwr_on = any(v != "0" for v in pwr_toks)
                if pwr_on:
                    pdelay_toks = [t.split("=", 1)[1] for t in tokens if t.startswith("sm8750-power-delay=")]
                    if not pdelay_toks:
                        errors.append(
                            "FORBIDDEN: sm8750-gpu-llcc=1 with sm8750-power active requires "
                            "sm8750-power-delay>=20 (LLCC-before-ADSP ordering fence)"
                        )
                    else:
                        try:
                            if int(pdelay_toks[0], 0) < 20:
                                errors.append(
                                    f"FORBIDDEN: sm8750-power-delay={pdelay_toks[0]} < 20 with "
                                    f"sm8750-gpu-llcc=1 (risks ADSP auth racing GPU LLCC setup)"
                                )
                        except ValueError:
                            errors.append(f"Unparseable sm8750-power-delay={pdelay_toks[0]}")

    # 5. Firmware digest checks
    fw = cfg["firmware"]
    if prof.get("require_lenovo_zap", False):
        lenovo_zap = bytes.fromhex(fw["zap_mbn_sha256"])
        oplus_zap = bytes.fromhex(fw["oplus_zap_sha256_banned"])
        cert_marker = fw["zap_cert_marker"].encode("ascii")
        if lenovo_zap not in data:
            errors.append(f"Lenovo gen80000_zap.mbn SHA-256 ({fw['zap_mbn_sha256'][:12]}...) NOT found in {path.name}")
        if oplus_zap in data:
            errors.append(f"BANNED OPLUS gen80000_zap.mbn SHA-256 ({fw['oplus_zap_sha256_banned'][:12]}...) still present!")
        if cert_marker not in data:
            errors.append(f"Lenovo ZAP certificate marker '{fw['zap_cert_marker']}' NOT found in {path.name}")

    if prof.get("require_touch_fw", False):
        touch_sha = bytes.fromhex(fw["touch_fw_sha256"])
        touch_name = fw["touch_fw_name"].encode("ascii")
        if touch_sha not in data:
            errors.append(f"Lenovo touch firmware SHA-256 ({fw['touch_fw_sha256'][:12]}...) NOT found in {path.name}")
        if touch_name not in data:
            errors.append(f"Lenovo touch firmware filename '{fw['touch_fw_name']}' NOT found in {path.name}")

    if prof.get("require_lenovo_wifi", False):
        wifi_checks = [
            ("amss20.bin", "wifi_amss_sha256"),
            ("phy_ucode20.elf", "wifi_phy_ucode_sha256"),
            ("aux_ucode20.elf", "wifi_aux_ucode_sha256"),
            ("bdwlan.elf", "wifi_bdwlan_sha256"),
            ("regdb.bin", "wifi_regdb_sha256"),
            ("qdss_trace_config_v2.cfg", "wifi_qdss_sha256"),
        ]
        for fname, key in wifi_checks:
            if key in fw and bytes.fromhex(fw[key]) not in data:
                errors.append(f"Lenovo Wi-Fi {fname} SHA-256 ({fw[key][:12]}...) NOT found in {path.name}")
        banned_amss_hex = fw.get("oplus_amss_sha256_banned", "f89a5348a4076d4db062eb335ac97b5fb028397bd3d21c96a837fb138503d84e")
        if bytes.fromhex(banned_amss_hex) in data:
            errors.append(f"BANNED OnePlus Wi-Fi amss20.bin SHA-256 still present in {path.name}!")

    # Stage 4 N4 binary pin check: require Lenovo vpu35 digest & path and forbid OnePlus vpu35_4v.mbn
    vid_lvl_loaded = False
    boot_args_str = info.get("boot_args") or ""
    for t in boot_args_str.split():
        if t.startswith("sm8750-video="):
            try:
                if int(t.split("=", 1)[1], 0) >= 3:
                    vid_lvl_loaded = True
            except ValueError:
                pass
    if prof.get("require_lenovo_video", False) or vid_lvl_loaded:
        vpu_hex = fw.get("vpu35_mbn_sha256")
        if not vpu_hex:
            errors.append("Lenovo VPU firmware pin (firmware.vpu35_mbn_sha256) missing in elden_config.toml")
        else:
            if bytes.fromhex(vpu_hex) not in data:
                errors.append(f"Lenovo vpu35_4v.mbn SHA-256 ({vpu_hex[:12]}...) NOT found in {path.name} (did you rebuild Sm8750Video with ERHAI_BOARD=elden?)")
        vpu_name = fw.get("vpu35_mbn_name", "Sm8750Video-elden/vpu35_4v.mbn").encode("ascii")
        if vpu_name not in data:
            errors.append(f"Lenovo VPU firmware path '{vpu_name.decode()}' NOT found in {path.name}")
        banned_vpu_hex = fw.get("oplus_vpu35_sha256_banned", "4fbe0a9709449bbb714a20acad9503b5e4e8feff51e0b76988370d1e753f9c65")
        if bytes.fromhex(banned_vpu_hex) in data:
            errors.append(f"BANNED OnePlus vpu35_4v.mbn SHA-256 ({banned_vpu_hex[:12]}...) still present in {path.name}!")

    # Stage 4 Batch 6 binary safety gate: dual AW88461 audio must carry Lenovo ACF pin & zero AW88261
    if prof.get("require_elden_aw88461", False):
        if b"EldenAw88461:" not in data:
            errors.append(f"AUDIO SAFETY REDLINE: 'EldenAw88461:' marker NOT found in {path.name} (refusing unadapted ErhaiAudio)")
        if b"all six AW88261" in data or b"ErhaiAudio: amp probe bus" in data:
            errors.append(f"AUDIO SAFETY REDLINE: BANNED OnePlus AW88261 strings leaked into {path.name}!")
        acf_hex = fw.get("aw88461_acf_sha256")
        if not acf_hex:
            errors.append("Lenovo AW88461 ACF pin (firmware.aw88461_acf_sha256) missing in elden_config.toml")
        elif bytes.fromhex(acf_hex) not in data:
            errors.append(f"Lenovo AW88461 ACF SHA-256 ({acf_hex[:12]}...) NOT found in {path.name}")
        banned_acf_hex = fw.get("oplus_aw88261_acf_sha256_banned", "97ae5a34df87637eb7b68e92dbfedf1930253a1843c0140389d9fb0ae09d1ac7")
        if bytes.fromhex(banned_acf_hex) in data:
            errors.append(f"BANNED OnePlus aw88261_acf.bin SHA-256 ({banned_acf_hex[:12]}...) still present in {path.name}!")
        if info["boot_args"]:
            tokens = set(info["boot_args_tokens"])
            amode_vals = [t.split("=", 1)[1] for t in tokens if t.startswith("elden-audio=")]
            if not amode_vals or amode_vals[0] not in ("1", "2"):
                errors.append(f"AUDIO SAFETY REDLINE: require_elden_aw88461 profile must set elden-audio=1 or 2 (got {amode_vals})")
            atten_vals = [t.split("=", 1)[1] for t in tokens if t.startswith("elden-audio-atten=")]
            if atten_vals:
                try:
                    atten_n = int(atten_vals[0], 0)
                    if atten_n < 107:
                        errors.append(
                            f"AUDIO SAFETY REDLINE: elden-audio-atten={atten_n} < 107 (~-9 dB anti-burnout floor)!"
                        )
                except ValueError:
                    errors.append(f"Unparseable elden-audio-atten={atten_vals[0]}")

    # Track aw88461_speakers_dmic capture gate: elden-audio-mic=1 enables WCD9395 AMIC1+AMIC4
    # (BOB1+L15B, GPIO 101 reset retry; no VA-DMIC, no OnePlus ldoi2) and requires EldenAw88461.
    if info["boot_args"]:
        mic_vals = [t.split("=", 1)[1] for t in info["boot_args_tokens"] if t.startswith("elden-audio-mic=")]
        if mic_vals:
            if mic_vals[0] not in ("0", "1"):
                errors.append(f"AUDIO MIC REDLINE: unsupported elden-audio-mic={mic_vals[0]} (must be 0 or 1)")
            elif mic_vals[0] == "1":
                if "org.erhai.driver.ErhaiAudio" not in drivers_set:
                    errors.append(f"AUDIO MIC REDLINE: elden-audio-mic=1 requires org.erhai.driver.ErhaiAudio in {path.name}")
                if b"EldenAw88461:" not in data:
                    errors.append(
                        f"AUDIO MIC REDLINE: elden-audio-mic=1 requires 'EldenAw88461:' marker in {path.name} "
                        f"(rebuild ErhaiAudio with ERHAI_BOARD=elden)"
                    )

    # Track pd_pps_battery_limit binary safety gate: elden-charge-ctrl=1 requires clean-room
    # EldenChargeLimit marker (0x31 prop=10 only, 13000000 uA restore, zero ErhaiPump).
    if info["boot_args"]:
        cc_vals = [t.split("=", 1)[1] for t in info["boot_args_tokens"] if t.startswith("elden-charge-ctrl=")]
        if cc_vals:
            if cc_vals[0] not in ("0", "1"):
                errors.append(f"CHARGE LIMIT REDLINE: unsupported elden-charge-ctrl={cc_vals[0]} (must be 0 or 1)")
            elif cc_vals[0] == "1" and b"EldenChargeLimit:" not in data:
                errors.append(
                    f"CHARGE LIMIT REDLINE: elden-charge-ctrl=1 requires 'EldenChargeLimit:' marker in {path.name} "
                    f"(rebuild ErhaiPower with EldenChargeLimit.h)"
                )

    # Track haptics_aw86937 binary safety gate: elden-haptics=1 requires clean-room EldenHaptics
    # dual AW86937 (0x5A/0x5B, chip ID 0x9370, 7.0V boost cap, single-shot SRAM) marker.
    if info["boot_args"]:
        hap_vals = [t.split("=", 1)[1] for t in info["boot_args_tokens"] if t.startswith("elden-haptics=")]
        if hap_vals:
            if hap_vals[0] not in ("0", "1"):
                errors.append(f"HAPTICS REDLINE: unsupported elden-haptics={hap_vals[0]} (must be 0 or 1)")
            elif hap_vals[0] == "1" and b"EldenHaptics:" not in data:
                errors.append(
                    f"HAPTICS REDLINE: elden-haptics=1 requires 'EldenHaptics:' marker in {path.name} "
                    f"(rebuild ErhaiButtons with EldenHaptics.h)"
                )

    # Track active_stylus_ap501u binary safety gate: elden-pen=1 requires clean-room EldenPen
    # AP501U SPI HID marker (19040x30400, 4095 pressure, zero ColorOS 0x7f writes, zero ErhaiPenCharger).
    if info["boot_args"]:
        pen_vals = [t.split("=", 1)[1] for t in info["boot_args_tokens"] if t.startswith("elden-pen=")]
        if pen_vals:
            if pen_vals[0] not in ("0", "1"):
                errors.append(f"STYLUS REDLINE: unsupported elden-pen={pen_vals[0]} (must be 0 or 1)")
            elif pen_vals[0] == "1" and b"EldenPen:" not in data:
                errors.append(
                    f"STYLUS REDLINE: elden-pen=1 requires 'EldenPen:' marker in {path.name} "
                    f"(rebuild ErhaiTouch with EldenPen.h)"
                )

    # Track camera_front_gc08a8 Phase C0 binary safety gate: elden-cam-probe=1 requires read-only
    # WL2868C @0x2f probe marker on shared i2c10 (zero writes, zero s2idle rail leak).
    if info["boot_args"]:
        cam_vals = [t.split("=", 1)[1] for t in info["boot_args_tokens"] if t.startswith("elden-cam-probe=")]
        if cam_vals:
            if cam_vals[0] not in ("0", "1"):
                errors.append(f"CAMERA C0 REDLINE: unsupported elden-cam-probe={cam_vals[0]} (must be 0 or 1)")
            elif cam_vals[0] == "1" and b"EldenCameraC0:" not in data:
                errors.append(
                    f"CAMERA C0 REDLINE: elden-cam-probe=1 requires 'EldenCameraC0:' marker in {path.name} "
                    f"(rebuild ErhaiBacklight with WL2868C RO probe)"
                )

    # Track camera_front_gc08a8 Phase C1-C3 binary safety gate (Pitfall #33):
    # - Never allow unadapted OnePlus SmartSens (SC820CS/SC1300CS) inside Sm8750Camera/kernelcollection on elden.
    # - Scope SmartSens marker scan to the Mach-O MH_FILESET kernelcollection payload (excluding appended
    #   project.img APFS NOTICE/LICENSE prose); synthetic buffers without MH_FILESET scan the full buffer.
    # - elden-cam must be 0 or 1; 1 requires Sm8750Camera + EldenCameraGC08A8: marker.
    def _kernel_payload_slice(blob: bytes) -> bytes:
        pos = blob.find(b"\xcf\xfa\xed\xfe", 0, min(len(blob), 65536))
        while pos >= 0 and pos + 32 <= len(blob):
            _magic, _cpu, _sub, ftype, ncmds, _scmds, _fl, _r = struct.unpack_from("<IIIIIIII", blob, pos)
            if ftype == 12:  # MH_FILESET
                end = 0
                off = pos + 32
                for _ in range(ncmds):
                    if off + 8 > len(blob):
                        break
                    cmd, csz = struct.unpack_from("<II", blob, off)
                    if csz < 8:
                        break
                    if cmd == 0x19 and off + 56 <= len(blob):  # LC_SEGMENT_64
                        foff, fsz = struct.unpack_from("<QQ", blob, off + 40)
                        end = max(end, foff + fsz)
                    off += csz
                if end > 0 and pos + end <= len(blob):
                    return blob[: pos + end]
            pos = blob.find(b"\xcf\xfa\xed\xfe", pos + 4, min(len(blob), 65536))
        return blob

    has_sm8750_cam = "org.erhai.driver.Sm8750Camera" in info["drivers"]
    if has_sm8750_cam:
        kc_blob = _kernel_payload_slice(data)
        if b"EldenCameraGC08A8:" not in kc_blob:
            errors.append(
                f"CAMERA REDLINE: org.erhai.driver.Sm8750Camera in {path.name} missing 'EldenCameraGC08A8:' marker "
                f"(refusing unadapted OnePlus SmartSens/RPMh camera driver)"
            )
        for bad_cam_tok in (b"SC820CS", b"sc820cs", b"SC1300CS", b"sc1300cs", b"SmartSens"):
            if bad_cam_tok in kc_blob:
                errors.append(
                    f"CAMERA REDLINE: BANNED OnePlus camera sensor marker {bad_cam_tok.decode('ascii')!r} "
                    f"leaked into {path.name} kernelcollection alongside Sm8750Camera!"
                )
    if info["boot_args"]:
        ecam_vals = [t.split("=", 1)[1] for t in info["boot_args_tokens"] if t.startswith("elden-cam=")]
        if ecam_vals:
            if ecam_vals[0] not in ("0", "1"):
                errors.append(f"CAMERA REDLINE: unsupported elden-cam={ecam_vals[0]} (must be 0 or 1; rear/dual unverified)")
            elif ecam_vals[0] == "1":
                if not has_sm8750_cam:
                    errors.append(f"CAMERA REDLINE: elden-cam=1 requires org.erhai.driver.Sm8750Camera in {path.name}")
                if b"EldenCameraGC08A8:" not in data:
                    errors.append(f"CAMERA REDLINE: elden-cam=1 requires 'EldenCameraGC08A8:' marker in {path.name}")
        ecam_c2_vals = [t.split("=", 1)[1] for t in info["boot_args_tokens"] if t.startswith("elden-cam-c2=")]
        if ecam_c2_vals:
            if ecam_c2_vals[0] not in ("0", "1"):
                errors.append(f"CAMERA C2 REDLINE: unsupported elden-cam-c2={ecam_c2_vals[0]} (must be 0 or 1)")
            elif ecam_c2_vals[0] == "1":
                if not ecam_vals or ecam_vals[0] != "1":
                    errors.append(f"CAMERA C2 REDLINE: elden-cam-c2=1 requires elden-cam=1 in {path.name}")
                if not has_sm8750_cam:
                    errors.append(f"CAMERA C2 REDLINE: elden-cam-c2=1 requires org.erhai.driver.Sm8750Camera in {path.name}")
                if b"EldenCamC2:" not in data:
                    errors.append(f"CAMERA C2 REDLINE: elden-cam-c2=1 requires 'EldenCamC2:' marker in {path.name}")

    # TB322FC rear torch gate: require ERHAI_BOARD_ELDEN=1 (0x09 2-ch / 500 mA cap) marker whenever Sm8750Torch is enabled.
    has_sm8750_torch = "org.erhai.driver.Sm8750Torch" in info["drivers"]
    if has_sm8750_torch and b"EldenTorch:" not in data:
        errors.append(
            f"TORCH REDLINE: org.erhai.driver.Sm8750Torch in {path.name} missing 'EldenTorch:' marker "
            f"(rebuild Sm8750Torch with ERHAI_BOARD=elden for TB322FC 0x09 2-ch / 500 mA cap)"
        )
    if info["boot_args"]:
        torch_vals = [t.split("=", 1)[1] for t in info["boot_args_tokens"] if t.startswith("sm8750-torch=")]
        if torch_vals:
            if torch_vals[0] not in ("0", "1", "2"):
                errors.append(f"TORCH REDLINE: unsupported sm8750-torch={torch_vals[0]} (must be 0, 1, or 2)")
            elif torch_vals[0] in ("1", "2"):
                if not has_sm8750_torch:
                    errors.append(f"TORCH REDLINE: sm8750-torch={torch_vals[0]} requires org.erhai.driver.Sm8750Torch in {path.name}")
                if b"EldenTorch:" not in data:
                    errors.append(f"TORCH REDLINE: sm8750-torch={torch_vals[0]} requires 'EldenTorch:' marker in {path.name}")

        sdhc_vals = [t.split("=", 1)[1] for t in info["boot_args_tokens"] if t.startswith("elden-sdhc=")]
        if sdhc_vals:
            if sdhc_vals[0] not in ("0", "1", "2"):
                errors.append(f"SDHC REDLINE: unsupported elden-sdhc={sdhc_vals[0]} (must be 0, 1=RO, or 2=RW)")
            elif sdhc_vals[0] in ("1", "2") and b"EldenSdhc:" not in data:
                errors.append(
                    f"SDHC REDLINE: elden-sdhc={sdhc_vals[0]} requires 'EldenSdhc:' marker in {path.name} "
                    f"(rebuild NativeRamBlock with EldenSdhc.h)"
                )

    summary = {k: v for k, v in info.items() if k != "raw"}
    summary["caution_drivers"] = caution
    return errors, warnings, summary


def check_boot_a_avb(path: Path, cfg: dict) -> tuple[list[str], dict]:
    errors: list[str] = []
    if not path.is_file():
        return [f"boot_a image not found: {path}"], {}

    avb = cfg["avb_redlines"]
    data = path.read_bytes()
    size = len(data)
    if size != avb["boot_partition_bytes"]:
        errors.append(f"boot_a size mismatch: got {size}, expected {avb['boot_partition_bytes']} (96 MiB)")

    if size < 1024:
        return errors + ["boot_a image too small to contain AVB footer"], {}

    footer = data[-64:]
    magic = footer[:4]
    if magic != b"AVBf":
        return errors + [f"Missing AVB footer magic (got {magic!r}, expected b'AVBf')"], {}

    _, _, orig_sz, vb_off, vb_sz = struct.unpack(">IIQQQ", footer[4:36])
    if vb_off + vb_sz > size or vb_sz < 256:
        return errors + [f"Invalid VBMeta bounds: offset={vb_off}, size={vb_sz}"], {}

    vb = data[vb_off : vb_off + vb_sz]
    if vb[:4] != b"AVB0":
        return errors + [f"Invalid VBMeta magic: {vb[:4]!r}"], {}

    auth_sz, _aux_sz, _algo = struct.unpack(">QQI", vb[12:32])
    pk_off, pk_sz = struct.unpack(">QQ", vb[64:80])
    rb_idx, flags, rb_loc = struct.unpack(">QII", vb[112:128])
    aux_start = 256 + auth_sz
    pubkey = vb[aux_start + pk_off : aux_start + pk_off + pk_sz]
    pk_sha1 = hashlib.sha1(pubkey).hexdigest()

    if rb_idx != avb["required_rollback_index"]:
        errors.append(f"GREEN LOCK REDLINE VIOLATION: rollback_index={rb_idx} (MUST be {avb['required_rollback_index']})")
    if flags != avb["required_flags"]:
        errors.append(f"GREEN LOCK REDLINE VIOLATION: flags={flags} (MUST be {avb['required_flags']})")
    if rb_loc != avb["required_rollback_location"]:
        errors.append(f"GREEN LOCK REDLINE VIOLATION: rollback_location={rb_loc} (MUST be {avb['required_rollback_location']})")
    if pk_sha1 != avb["required_pubkey_sha1"]:
        errors.append(f"GREEN LOCK REDLINE VIOLATION: pubkey SHA-1={pk_sha1} (MUST be {avb['required_pubkey_sha1']})")

    meta = {
        "path": str(path),
        "size": size,
        "sha256": hashlib.sha256(data).hexdigest(),
        "original_image_size": orig_sz,
        "rollback_index": rb_idx,
        "flags": flags,
        "rollback_location": rb_loc,
        "pubkey_sha1": pk_sha1,
    }
    return errors, meta


def check_qdl_xml(xml_path: Path, cfg: dict, allow_boot_a: bool = False) -> tuple[list[str], list[dict]]:
    errors: list[str] = []
    programs: list[dict] = []
    if not xml_path.is_file():
        return [f"qdl XML not found: {xml_path}"], programs

    try:
        tree = ET.parse(xml_path)
    except ET.ParseError as e:
        return [f"XML parse error in {xml_path}: {e}"], programs

    part_cfg = cfg["partitions"]
    prot_s = part_cfg["lun0_protected_start"]
    prot_e = part_cfg["lun0_protected_end_inclusive"]
    allowed = part_cfg["allowed_targets"]

    root = tree.getroot()
    for idx, elem in enumerate(root.findall("program"), 1):
        attrib = elem.attrib
        label = attrib.get("label", "")
        lun = int(attrib.get("physical_partition_number", "-1"))
        start = int(attrib.get("start_sector", "-1"))
        count = int(attrib.get("num_partition_sectors", "0"))
        sec_sz = int(attrib.get("SECTOR_SIZE_IN_BYTES", "0"))
        fso = attrib.get("file_sector_offset")
        filename = attrib.get("filename", "")
        end_incl = start + count - 1

        entry = {
            "index": idx,
            "label": label,
            "lun": lun,
            "start_sector": start,
            "num_sectors": count,
            "filename": filename,
        }
        programs.append(entry)

        if sec_sz != part_cfg["sector_size"]:
            errors.append(f"XML <program #{idx} {label}>: SECTOR_SIZE_IN_BYTES={sec_sz}, expected {part_cfg['sector_size']}")
        if fso is None:
            errors.append(f"XML <program #{idx} {label}>: missing required attribute file_sector_offset (qdl v2.9.1 rejects it)")

        if lun == 0 and count > 0 and not (end_incl < prot_s or start > prot_e):
            errors.append(
                f"REDLINE VIOLATION: XML <program #{idx} {label}> writes LUN0 [{start}..{end_incl}], "
                f"overlapping protected sda1..sda15 [{prot_s}..{prot_e}]!"
            )

        if label not in allowed:
            errors.append(f"XML <program #{idx}> target label '{label}' is NOT in allowed_targets {sorted(allowed.keys())}")
            continue
        if label == "boot_a" and not allow_boot_a:
            errors.append(f"XML <program #{idx}> writes 'boot_a' without --allow-boot-a flag!")

        spec = allowed[label]
        if lun != spec["lun"] or start != spec["start_sector"] or count != spec["num_sectors"]:
            errors.append(
                f"XML <program #{idx} {label}> mismatch: got LUN{lun} {start}+{count}, "
                f"expected LUN{spec['lun']} {spec['start_sector']}+{spec['num_sectors']}"
            )

    if not programs:
        errors.append(f"XML {xml_path} contains no <program> elements")
    return errors, programs


def _fat32_read_cluster_chain(f, fat_off: int, data_off: int, clus_sz: int, start_clus: int, max_bytes: int | None = None) -> bytes:
    out = bytearray()
    clus = start_clus & 0x0FFFFFFF
    seen: set[int] = set()
    while 2 <= clus < 0x0FFFFFF8:
        if clus in seen:
            raise ValueError(f"FAT32 cluster loop at cluster {clus}")
        seen.add(clus)
        f.seek(data_off + (clus - 2) * clus_sz)
        chunk = f.read(clus_sz)
        if not chunk:
            break
        if max_bytes is not None:
            rem = max_bytes - len(out)
            if rem <= 0:
                break
            out.extend(chunk[:rem])
            if len(out) >= max_bytes:
                break
        else:
            out.extend(chunk)
        f.seek(fat_off + clus * 4)
        nxt_raw = f.read(4)
        if len(nxt_raw) < 4:
            break
        clus = struct.unpack("<I", nxt_raw)[0] & 0x0FFFFFFF
    return bytes(out)


def _fat32_find_entry(dir_bytes: bytes, short_name_83: bytes) -> tuple[int, int] | None:
    for off in range(0, len(dir_bytes), 32):
        ent = dir_bytes[off : off + 32]
        if len(ent) < 32 or ent[0] == 0x00:
            break
        if ent[0] == 0xE5 or ent[11] == 0x0F:
            continue
        if ent[:11] == short_name_83:
            hi = struct.unpack("<H", ent[20:22])[0]
            lo = struct.unpack("<H", ent[26:28])[0]
            sz = struct.unpack("<I", ent[28:32])[0]
            return (hi << 16) | lo, sz
    return None


def check_esp_fat_boot_bin(esp_fat: Path, expected_boot_bin: Path, expected_sha256: str) -> tuple[list[str], dict]:
    """Verify esp.fat ::/EFI/DARWIN/BOOT.BIN matches the gated BOOT.BIN byte-for-byte (pure Python FAT32)."""
    errors: list[str] = []
    if not esp_fat.is_file():
        return [f"ESP FAT image not found: {esp_fat}"], {}
    try:
        with esp_fat.open("rb") as f:
            bpb = f.read(512)
            if len(bpb) < 512 or bpb[510:512] != b"\x55\xaa":
                return [f"Invalid FAT boot sector signature in {esp_fat}"], {}
            bps, spc, rsvd, nfats = struct.unpack("<HBHB", bpb[11:17])
            fat_sz16 = struct.unpack("<H", bpb[22:24])[0]
            fat_sz32 = struct.unpack("<I", bpb[36:40])[0]
            root_clus = struct.unpack("<I", bpb[44:48])[0]
            if bps == 0 or spc == 0 or nfats == 0 or fat_sz16 != 0 or fat_sz32 == 0 or root_clus < 2:
                return [f"Unsupported or non-FAT32 BPB in {esp_fat}"], {}
            fat_off = rsvd * bps
            data_off = (rsvd + nfats * fat_sz32) * bps
            clus_sz = spc * bps

            clus = root_clus
            for part in (b"EFI        ", b"DARWIN     "):
                dir_data = _fat32_read_cluster_chain(f, fat_off, data_off, clus_sz, clus)
                found = _fat32_find_entry(dir_data, part)
                if not found:
                    return [f"ESP FAT {esp_fat} missing directory /{part.decode().strip()}"], {}
                clus, _ = found

            darwin_dir = _fat32_read_cluster_chain(f, fat_off, data_off, clus_sz, clus)
            boot_ent = _fat32_find_entry(darwin_dir, b"BOOT    BIN")
            if not boot_ent:
                return [f"ESP FAT {esp_fat} missing ::/EFI/DARWIN/BOOT.BIN"], {}
            boot_clus, boot_sz = boot_ent

            # Stream-hash ::/EFI/DARWIN/BOOT.BIN without holding 167 MiB twice in RAM
            h = hashlib.sha256()
            remaining = boot_sz
            cur = boot_clus & 0x0FFFFFFF
            seen: set[int] = set()
            while remaining > 0 and 2 <= cur < 0x0FFFFFF8:
                if cur in seen:
                    return [f"FAT32 cluster loop in ::/EFI/DARWIN/BOOT.BIN at cluster {cur}"], {}
                seen.add(cur)
                f.seek(data_off + (cur - 2) * clus_sz)
                take = min(clus_sz, remaining)
                chunk = f.read(take)
                if len(chunk) < take:
                    return [f"Truncated FAT32 image {esp_fat} while reading ::/EFI/DARWIN/BOOT.BIN"], {}
                h.update(chunk)
                remaining -= take
                if remaining <= 0:
                    break
                f.seek(fat_off + cur * 4)
                nxt_raw = f.read(4)
                if len(nxt_raw) < 4:
                    break
                cur = struct.unpack("<I", nxt_raw)[0] & 0x0FFFFFFF
            if remaining != 0:
                return [f"FAT32 cluster chain ended early ({remaining} B unread) for ::/EFI/DARWIN/BOOT.BIN"], {}
            emb_sha = h.hexdigest()
    except OSError as e:
        return [f"Failed reading ESP FAT {esp_fat}: {e}"], {}

    exp_sz = expected_boot_bin.stat().st_size if expected_boot_bin.is_file() else -1
    if boot_sz != exp_sz or emb_sha != expected_sha256:
        errors.append(
            f"STALE ESP FAT MISMATCH: {esp_fat}::/EFI/DARWIN/BOOT.BIN "
            f"(size={boot_sz}, sha256={emb_sha[:12]}...) != gated BOOT.BIN "
            f"(size={exp_sz}, sha256={expected_sha256[:12]}...)! Re-run stage_esp.sh before flashing."
        )
    return errors, {
        "path": str(esp_fat),
        "embedded_size": boot_sz,
        "embedded_sha256": emb_sha,
        "matches_boot_bin": len(errors) == 0,
    }


def diff_boot_bins(cur_info: dict, base_path: Path) -> dict:
    base_info = inspect_boot_bin(base_path)
    cur_mods = set(cur_info["drivers"])
    base_mods = set(base_info["drivers"])
    cur_args = set(cur_info["boot_args_tokens"])
    base_args = set(base_info["boot_args_tokens"])
    return {
        "baseline_path": str(base_path),
        "baseline_sha256": base_info["sha256"],
        "size_delta_bytes": cur_info["size"] - base_info["size"],
        "added_drivers": sorted(cur_mods - base_mods),
        "removed_drivers": sorted(base_mods - cur_mods),
        "added_boot_args": sorted(cur_args - base_args),
        "removed_boot_args": sorted(base_args - cur_args),
    }


def load_elden_patch_text(patch_or_dir: Path) -> str:
    """Load unified diff text from either a monolithic .patch file or a subsystem series directory."""
    if patch_or_dir.is_file():
        return patch_or_dir.read_text(encoding="utf-8", errors="replace")
    if not patch_or_dir.is_dir():
        raise FileNotFoundError(f"Patch path not found: {patch_or_dir}")
    series_file = patch_or_dir / "series"
    if not series_file.is_file():
        raise FileNotFoundError(f"Missing series manifest in patch dir: {series_file}")
    series = [
        line.strip()
        for line in series_file.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    ]
    disk = sorted(p.name for p in patch_or_dir.glob("*.patch"))
    if sorted(series) != disk:
        raise ValueError(f"Patch series mismatch in {patch_or_dir}: series={sorted(series)} vs disk={disk}")
    parts: list[str] = []
    for name in series:
        p = patch_or_dir / name
        txt = p.read_text(encoding="utf-8", errors="replace")
        if not txt.strip():
            raise ValueError(f"Empty subsystem patch: {p}")
        parts.append(txt if txt.endswith("\n") else txt + "\n")
    return "".join(parts)


def _extract_patch_section(patch_text: str, rel_path: str) -> str | None:
    marker = f"diff --git a/{rel_path} b/{rel_path}\n"
    idx = patch_text.find(marker)
    if idx < 0:
        return None
    nxt = patch_text.find("\ndiff --git ", idx + len(marker))
    return patch_text[idx:] if nxt < 0 else patch_text[idx:nxt]


def check_thermal_board_source(text: str) -> list[str]:
    """Validate 8.8-inch elden passive thermal trips (block 13.2-inch erhai 118C/88C defaults)."""
    errors: list[str] = []
    # Strip removed diff lines so unified diffs check only active/added thresholds.
    active = "\n".join(
        l[1:] if l.startswith("+") and not l.startswith("+++") else l
        for l in text.splitlines()
        if not (l.startswith("-") and not l.startswith("---"))
    )
    limits = [
        ("cpuPassive", 95000, "8.8-inch elden trips HW thermal reset ~110-115C; keep cpuPassive <= 95C (rec 85C)"),
        ("gpuPassive", 95000, "keep gpuPassive <= 95C (rec 85C)"),
        ("xoPassive0", 65000, "keep xoPassive0 <= 65C (rec 52C)"),
        ("xoPassive1", 70000, "keep xoPassive1 <= 70C (rec 56C)"),
    ]
    found_any = False
    for name, max_mc, hint in limits:
        m = re.search(rf"\b{name}\s*\{{\s*(\d+)\s*,\s*(\d+)\s*\}}", active)
        if m:
            found_any = True
            val = int(m.group(1))
            if val > max_mc:
                errors.append(f"THERMAL REDLINE: {name}={val} mC exceeds {max_mc} mC ({hint})")
    if not found_any:
        errors.append("THERMAL CHECK: could not locate cpuPassive/gpuPassive/xoPassive trips")
    return errors


def check_compose_band_zero_alloc(text: str) -> list[str]:
    """Catch per-frame >32 KB IOMalloc(lineBytes * 16 / lineAlloc) inside NativeGopDisplay::composeBand()."""
    errors: list[str] = []
    active = "\n".join(
        l[1:] if l.startswith("+") and not l.startswith("+++") else l
        for l in text.splitlines()
        if not (l.startswith("-") and not l.startswith("---"))
    )
    bad_patterns = (
        (r"IOMalloc\s*\(\s*lineAlloc\s*\)", "per-frame IOMalloc(lineAlloc) (~194 KB) causes kernel_map contention & TLB shootdowns"),
        (r"IOMalloc\s*\([^)]*lineBytes\s*\*\s*16", "per-frame IOMalloc(lineBytes * 16) (~194 KB) causes kernel_map contention & TLB shootdowns"),
    )
    for pat, msg in bad_patterns:
        if re.search(pat, active):
            errors.append(f"DISPLAY ALLOC REDLINE: {msg}; pre-allocate per-worker buffer at init")
    return errors


def check_bt_vsc_and_ibs_patch(patch_text: str) -> list[str]:
    """Verify WCN7861 Bluetooth patch keeps all 6 _BCM_ByteStreamEventParser VSCs and live capturePeri=true."""
    errors: list[str] = []
    shim = _extract_patch_section(patch_text, "drivers/soc/bluetooth/ErhaiBtHciShim.h")
    bt_cpp = _extract_patch_section(patch_text, "drivers/soc/bluetooth/Sm8750Bluetooth.cpp")
    if shim is not None:
        required_vscs = ("0xfce2", "0xfc4d", "0xfd1b", "0xfd21", "0xfe07", "0xfe64")
        missing = [op for op in required_vscs if op not in shim.lower()]
        if missing:
            errors.append(f"BT VSC REDLINE: ErhaiBtHciShim.h missing _BCM_ByteStreamEventParser VSC(s): {missing}")
    if bt_cpp is not None:
        if "capturePeri = true" not in bt_cpp:
            errors.append("BT IBS REDLINE: Sm8750Bluetooth.cpp missing live H4 'capturePeri = true' for WCN7861 IBS 0xfd->0xfc")
    return errors


def check_aw99706_patch(patch_text: str) -> list[str]:
    """Verify AW99706 backlight patch enforces register whitelist, zero-slider clamp, and clear-on-read inspect."""
    errors: list[str] = []
    bl_cpp = _extract_patch_section(patch_text, "drivers/board/erhai/backlight/Backlight.cpp")
    bl_hdr = _extract_patch_section(patch_text, "drivers/board/erhai/backlight/BacklightLogic.h")
    if bl_cpp is not None:
        if "aw99706WritableReg(" not in bl_cpp:
            errors.append("BACKLIGHT REDLINE: Backlight.cpp missing aw99706WritableReg() register whitelist guard")
        if "kPanel[kMinLevel].code" not in bl_cpp:
            errors.append("BACKLIGHT REDLINE: Backlight.cpp missing awake minimum clamp (kPanel[kMinLevel].code)")
    if bl_hdr is not None:
        if "inspectAw99706(" not in bl_hdr:
            errors.append("BACKLIGHT REDLINE: BacklightLogic.h missing inspectAw99706() clear-on-read safety inspect")
    return errors


def check_wifi_link_cookie_patch(text: str) -> list[str]:
    """Catch WCN7861 paged link-descriptor cookie OOB deref in WifiDp.h (Pitfall #22).

    When idle link descriptors use paged cookies `(((i/32)+0x400)<<9)|(i&31)`,
    raw `cookieOf(...)` is >= 0x80000; multiplying by kDpLinkDescBytes (128) jumps
    +64 MiB past dp.linkVa and triggers an immediate Kernel data abort.
    """
    errors: list[str] = []
    active = "\n".join(
        l[1:] if l.startswith("+") and not l.startswith("+++") else l
        for l in text.splitlines()
        if not (l.startswith("-") and not l.startswith("---"))
    )
    uses_paged = "0x400u" in active or "decodeLinkCookie(" in active
    if not uses_paged:
        return errors
    bad_patterns = (
        (r"dp\.linkVa\s*\+\s*uint64_t\s*\(\s*cookieOf\s*\(", "raw cookieOf() used to index dp.linkVa (+64 MiB OOB panic in countOwnedLinkChain)"),
        (r"const\s+uint32_t\s+index\s*=\s*cookieOf\s*\(\s*e\s*\)\s*;", "raw cookieOf(e) used as link index (breaks isOwnedLinkDesc/reoExc)"),
        (r"const\s+uint32_t\s+index\s*=\s*curHi\s*>>\s*12\s*;", "raw curHi >> 12 used as link index (+64 MiB OOB panic in errDst chain walk)"),
    )
    for pat, msg in bad_patterns:
        if re.search(pat, active):
            errors.append(f"WIFI LINK COOKIE REDLINE: {msg}; decode via decodeLinkCookie()")
    if "decodeLinkCookie(" not in active:
        errors.append("WIFI LINK COOKIE REDLINE: paged 0x400u link cookies active without unified decodeLinkCookie() helper")
    return errors


def check_compose_band_strict_zero_alloc(text: str) -> list[str]:
    """Stage 4 N2 guard: catch ANY per-frame IOMalloc() inside NativeGopDisplay::composeBand()
    (including 24 KB scratchBytes and 12 KB overlayScratch, not just 194 KB lineAlloc)."""
    errors = check_compose_band_zero_alloc(text)
    active = "\n".join(
        l[1:] if l.startswith("+") and not l.startswith("+++") else l
        for l in text.splitlines()
        if not (l.startswith("-") and not l.startswith("---"))
    )
    m = re.search(r"void\s+NativeGopDisplay::composeBand\s*\([^)]*\)\s*\{([\s\S]*?)^\}", active, re.M)
    body = m.group(1) if m else active
    strict_patterns = (
        (r"IOMalloc\s*\(\s*scratchBytes\s*\)", "per-frame IOMalloc(scratchBytes) (24 KB) in composeBand(); pre-allocate per-worker buffer"),
        (r"overlayScratch\s*=\s*static_cast<[^>]+>\s*\(\s*IOMalloc\s*\(", "per-frame IOMalloc(overlayScratch) (12 KB) in composeBand(); pre-allocate per-worker buffer"),
    )
    for pat, msg in strict_patterns:
        if re.search(pat, body):
            errors.append(f"DISPLAY STRICT ALLOC REDLINE: {msg}")
    return errors


def check_aw99706_apply_clear_on_read(text: str) -> list[str]:
    """Stage 4 N1 guard: verify applyAw99706() performs a single clear-on-read re-read on
    0x12/0x13/0x10 before failing with -5, while STILL aborting with -5 (0 writes) on persistent faults."""
    errors: list[str] = []
    active = "\n".join(
        l[1:] if l.startswith("+") and not l.startswith("+++") else l
        for l in text.splitlines()
        if not (l.startswith("-") and not l.startswith("---"))
    )
    m = re.search(r"applyAw99706\s*\([^)]*\)\s*\{([\s\S]*?)^\}", active, re.M)
    if not m:
        return ["AW99706 APPLY CHECK: applyAw99706() body not found"]
    body = m.group(1)
    read_0x12_count = len(re.findall(r"io\.read\s*\(\s*0x12u\b", body))
    if read_0x12_count < 2:
        errors.append("AW99706 WAKE REDLINE: applyAw99706() must re-read 0x12/0x13/0x10 once to clear benign wake latches")
    if "s.lastError = -5" not in body:
        errors.append("AW99706 SAFETY REDLINE: applyAw99706() must STILL abort with lastError = -5 on persistent non-zero faults")
    # Ensure persistent fault check appears BEFORE any io.write(...)
    idx_err5 = body.find("s.lastError = -5")
    idx_write = body.find("io.write(")
    if idx_err5 != -1 and idx_write != -1 and idx_err5 > idx_write:
        errors.append("AW99706 SAFETY REDLINE: fault abort (-5) must execute BEFORE any io.write()")
    return errors


def check_virtual_kbd_hid_patch(patch_text: str) -> list[str]:
    """Verify kernel Virtual HID keyboard (EldenVirtualKbdHID 0x1af4:0x4b42 + EldenKbdCtrlHID 0x1af4:0x4b43)
    remains intact so userland EldenKeyboard works with zero TCC and inside Secure Event Input."""
    errors: list[str] = []
    hdr = _extract_patch_section(patch_text, "drivers/board/erhai/touch/VirtualKbdHid.h")
    if not hdr:
        return ["VIRTUAL KBD HID REDLINE: missing drivers/board/erhai/touch/VirtualKbdHid.h in source patch"]
    for tok in (
        "kKbdProductId   = 0x4b42u",
        "kCtrlProductId  = 0x4b43u",
        "kInjectReportId    = 0x07u",
    ):
        if tok not in hdr:
            errors.append(f"VIRTUAL KBD HID REDLINE: VirtualKbdHid.h missing {tok}")
    nt = _extract_patch_section(patch_text, "drivers/board/erhai/touch/Nt36536.cpp")
    for cls in ("EldenVirtualKbdHID", "EldenKbdCtrlHID"):
        if cls not in nt:
            errors.append(f"VIRTUAL KBD HID REDLINE: Nt36536.cpp missing {cls} service registration")
    return errors


def check_wls_rx_whitelist_patch(patch_text: str) -> list[str]:
    """Verify short-edge WLS (0x34) RX whitelist & Lenovo battery identity in ErhaiPower/BatteryWire.h,
    preventing the 1,968-timeout storm (BatteryTimeouts > 0) while preserving ELDEN_POWER_READONLY."""
    errors: list[str] = []
    bw = _extract_patch_section(patch_text, "drivers/soc/power/BatteryWire.h")
    if not bw:
        errors.append("POWER WLS REDLINE: missing drivers/soc/power/BatteryWire.h in source patch")
    elif "PBM_OP_WLS_GET" not in bw:
        errors.append("POWER WLS REDLINE: BatteryWire.h missing PBM_OP_WLS_GET (0x34) RX whitelist (causes BatteryTimeouts storm)")
    ps = _extract_patch_section(patch_text, "drivers/soc/power/PowerSource.cpp")
    if not ps or "lenovo-battmgr" not in ps:
        errors.append("POWER IDENTITY REDLINE: PowerSource.cpp missing Lenovo 'lenovo-battmgr' battery identity")
    return errors


def check_policy_sleep_transition_guard(patch_text: str) -> list[str]:
    """Verify Sm8750Policy/Policy.h wakes display on Screen::off with sm8750-sleep=0 AND cancels
    in-flight display sleep transitions (kSleepTransitionMs) instead of double-sleeping."""
    errors: list[str] = []
    pol = _extract_patch_section(patch_text, "drivers/common/policy/Sm8750Policy/Policy.h")
    if not pol:
        return ["POLICY GUARD: missing drivers/common/policy/Sm8750Policy/Policy.h in source patch"]
    idx_off = pol.find("if (in.screen == Screen::off)")
    idx_sleep_added = pol.find("+    if (!in.sleepOn")
    if idx_off == -1:
        errors.append("POLICY GUARD: Policy.h missing Screen::off wake check")
    if "kSleepTransitionMs" not in pol:
        errors.append("POLICY GUARD: Policy.h missing kSleepTransitionMs pending-sleep cancellation guard")
    if idx_off != -1 and idx_sleep_added != -1 and idx_off > idx_sleep_added:
        errors.append("POLICY GUARD: Screen::off check must precede !in.sleepOn")
    return errors


def check_aw88461_audio_patch(patch_text: str) -> list[str]:
    """Verify dual AW88461 + Secondary MI2S SD1 audio patch enforces anti-burnout attenuation >= 107,
    sticky fault detection (0x080a), soft-reset recovery (0x55aa), and I2S Sink 0x0700100A / PRM 0x102."""
    errors: list[str] = []
    logic = _extract_patch_section(patch_text, "drivers/soc/audio/Aw88461Logic.h")
    if not logic:
        errors.append("AUDIO PATCH REDLINE: missing drivers/soc/audio/Aw88461Logic.h in source patch")
    else:
        for tok in (
            "kChipId        = 0x2308u",
            "kSoftResetVal  = 0x55aau",
            "kSysstFaults     = 0x080au",
            "kMinHardwareAtten     = 107u",
            "clampAttenuation(",
        ):
            if tok not in logic:
                errors.append(f"AUDIO PATCH REDLINE: Aw88461Logic.h missing {tok}")
    ar_h = _extract_patch_section(patch_text, "drivers/soc/audio/Sm8750Audio/Sm8750AudioReach.h")
    if not ar_h or "0x0700100Au" not in ar_h or "0x102u" not in ar_h:
        errors.append("AUDIO PATCH REDLINE: Sm8750AudioReach.h missing I2S Sink 0x0700100A or PRM clock 0x102")
    ar_c = _extract_patch_section(patch_text, "drivers/soc/audio/Sm8750Audio/Sm8750AudioReach.c")
    if not ar_c or "0x08001019u" not in ar_c:
        errors.append("AUDIO PATCH REDLINE: Sm8750AudioReach.c missing PARAM_I2S_INTF 0x08001019")
    return errors


def check_elden_charge_limit_patch(patch_text: str) -> list[str]:
    """Verify Lenovo TB322FC BATTMGR charge-limit & bypass patch enforces 0x31 prop=10 only,
    13000000 uA forced restore on stop/poweroff/restart/transport-reset, 45C/42C thermal hold,
    real PE_parse_boot_argn('elden-charge-ctrl') parsing (not comments), and keeps ELDEN_POWER_READONLY."""
    errors: list[str] = []
    hdr = _extract_patch_section(patch_text, "drivers/soc/power/EldenChargeLimit.h")
    if not hdr:
        errors.append("CHARGE LIMIT PATCH REDLINE: missing drivers/soc/power/EldenChargeLimit.h in source patch")
    else:
        for tok in (
            "kEldenFccStockUA = 13000000u",
            "kEldenFccHoldUA = 0u",
            "PBM_OP_BATTERY_SET",
            "PbmPropChargeControlLimit",
            "onTransportReset(",
            "kEldenEmergencySocCenti = 1000u",
            "kEldenOverTempHoldCentiC",
            "kEldenOverTempResumeCentiC",
            "evaluateThermalHold(",
        ):
            if tok not in hdr:
                errors.append(f"CHARGE LIMIT PATCH REDLINE: EldenChargeLimit.h missing {tok}")
    ep = _extract_patch_section(patch_text, "drivers/soc/power/ErhaiPower.cpp")
    if not ep:
        errors.append("CHARGE LIMIT PATCH REDLINE: missing drivers/soc/power/ErhaiPower.cpp in source patch")
    else:
        # Strip diff deletions and C/C++ comments so a comment mentioning 'elden-charge-ctrl'
        # can never satisfy the boot-arg parsing check (Pitfall from #60 c117949d).
        ep_active = "\n".join(
            l[1:] if l.startswith("+") and not l.startswith("+++") else l
            for l in ep.splitlines()
            if not (l.startswith("-") and not l.startswith("---"))
        )
        ep_code = re.sub(r"/\*[\s\S]*?\*/", "", ep_active)
        ep_code = re.sub(r"//[^\n]*", "", ep_code)
        for tok in (
            "ELDEN_POWER_READONLY",
            "eldenForceRestoreSync(",
            "kIOMessageSystemWillPowerOff",
            "kIOMessageSystemWillRestart",
        ):
            if tok not in ep_code:
                errors.append(f"CHARGE LIMIT PATCH REDLINE: ErhaiPower.cpp missing {tok}")
        if not re.search(r'PE_parse_boot_argn\s*\(\s*"elden-charge-ctrl"', ep_code):
            errors.append(
                'CHARGE LIMIT PATCH REDLINE: ErhaiPower.cpp missing active PE_parse_boot_argn("elden-charge-ctrl", ...) '
                '(comment-only mention does not enable charge control!)'
            )
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description="Hard pre-flash safety gate for Lenovo Legion Y700 Gen 4 (elden) macOS 27.3")
    ap.add_argument("--config", type=Path, default=DEFAULT_CONFIG, help="Path to elden_config.toml")
    ap.add_argument("--boot-bin", type=Path, help="Path to BOOT.BIN (or kernelcollection) to verify")
    ap.add_argument("--profile", default="gpu_touch_wifi_usb_s4b6b_dpuflip", help="Profile name in elden_config.toml")
    ap.add_argument("--diff-against", type=Path, help="Optional baseline BOOT.BIN for module/boot-arg diff")
    ap.add_argument("--boot-a", type=Path, help="Optional boot_a image to verify AVB Green Lock invariants")
    ap.add_argument("--esp-fat", type=Path, help="Optional esp.fat image to verify ::/EFI/DARWIN/BOOT.BIN matches --boot-bin byte-for-byte")
    ap.add_argument("--xml", type=Path, help="Optional qdl XML to verify partition whitelist & protected LBA redline")
    ap.add_argument("--allow-boot-a", action="store_true", help="Allow XML to target boot_a (requires explicit opt-in)")
    ap.add_argument("--strict-caution", action="store_true", help="Treat caution modules as hard failures")
    ap.add_argument("--json", action="store_true", dest="as_json", help="Print machine-readable JSON summary")
    args = ap.parse_args()

    if not any((args.boot_bin, args.boot_a, args.xml)):
        ap.error("Provide at least one of --boot-bin, --boot-a, or --xml")

    with args.config.open("rb") as f:
        cfg = tomllib.load(f)

    all_errors: list[str] = []
    all_warnings: list[str] = []
    report: dict = {"profile": args.profile, "checks": {}}

    if args.boot_bin:
        errs, warns, info = check_boot_bin(args.boot_bin, cfg, args.profile, strict_caution=args.strict_caution)
        all_errors.extend(errs)
        all_warnings.extend(warns)
        report["checks"]["boot_bin"] = info
        if args.diff_against and info:
            if args.diff_against.is_file():
                report["checks"]["diff"] = diff_boot_bins(info, args.diff_against)
            else:
                all_warnings.append(f"Baseline for diff not found: {args.diff_against}")
        if args.esp_fat and info:
            ef_errs, ef_meta = check_esp_fat_boot_bin(args.esp_fat, args.boot_bin, info["sha256"])
            all_errors.extend(ef_errs)
            report["checks"]["esp_fat"] = ef_meta
    elif args.esp_fat:
        all_errors.append("--esp-fat requires --boot-bin to compare SHA-256 against")

    if args.boot_a:
        errs, meta = check_boot_a_avb(args.boot_a, cfg)
        all_errors.extend(errs)
        report["checks"]["boot_a"] = meta

    if args.xml:
        errs, progs = check_qdl_xml(args.xml, cfg, allow_boot_a=args.allow_boot_a)
        all_errors.extend(errs)
        report["checks"]["xml"] = {"path": str(args.xml), "programs": progs}

    report["warnings"] = all_warnings
    report["errors"] = all_errors
    report["passed"] = len(all_errors) == 0

    if args.as_json:
        print(json.dumps(report, indent=2, ensure_ascii=False))
    else:
        print(f"=== ELDEN PRE-FLASH GATE (profile={args.profile}) ===")
        if "boot_bin" in report["checks"] and report["checks"]["boot_bin"]:
            bi = report["checks"]["boot_bin"]
            print(f"[BOOT.BIN] {bi['path']}")
            print(f"  Size   : {bi['size']:,} B | SHA-256: {bi['sha256']}")
            print(f"  Drivers: {len(bi['drivers'])} org.erhai.driver.* bundles")
            print(f"  Args   : {bi['boot_args']}")
        if "diff" in report["checks"]:
            d = report["checks"]["diff"]
            print(f"[DIFF vs {Path(d['baseline_path']).name}] size_delta={d['size_delta_bytes']:+,} B")
            print(f"  +drivers: {d['added_drivers']}")
            print(f"  -drivers: {d['removed_drivers']}")
            print(f"  +args   : {d['added_boot_args']}")
            print(f"  -args   : {d['removed_boot_args']}")
        if "esp_fat" in report["checks"] and report["checks"]["esp_fat"]:
            ef = report["checks"]["esp_fat"]
            status = "MATCHES BOOT.BIN ✅" if ef["matches_boot_bin"] else "MISMATCH ❌"
            print(f"[esp.fat] {ef['path']} ::/EFI/DARWIN/BOOT.BIN ({ef['embedded_size']:,} B, {ef['embedded_sha256'][:12]}...) — {status}")
        if "boot_a" in report["checks"] and report["checks"]["boot_a"]:
            ba = report["checks"]["boot_a"]
            print(f"[boot_a] {ba['path']} | rb={ba['rollback_index']} flags={ba['flags']} loc={ba['rollback_location']} pk={ba['pubkey_sha1'][:12]}...")
        if "xml" in report["checks"]:
            progs = report["checks"]["xml"]["programs"]
            print(f"[qdl XML] {args.xml} ({len(progs)} <program> entries): " +
                  ", ".join(f"{p['label']}(LUN{p['lun']}:{p['start_sector']}+{p['num_sectors']})" for p in progs))
        for w in all_warnings:
            print(f"  [WARN] {w}")
        for e in all_errors:
            print(f"  [FAIL] {e}")
        print("RESULT:", "PASS ✅" if report["passed"] else "FAIL ❌ (FLASH BLOCKED)")

    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
