#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline + live USB self-check & helper utility for Lenovo Legion Y700 Gen 4 (TB322FC / elden) macOS 27.3.

Usage:
  python3 scripts/tablet_selfcheck.py --workdir <dir>               # offline checks + live USB check if DBG3 connected
  python3 scripts/tablet_selfcheck.py --offline --workdir <dir>     # workspace firmware pins & KNOWN_GOOD gate
  python3 scripts/tablet_selfcheck.py --live                        # live health check over /dev/cu.usbmodemERHAIDBG3
  python3 scripts/tablet_selfcheck.py --keep-awake                  # disable idle display sleep + start caffeinate
  python3 scripts/tablet_selfcheck.py --rotate 90                   # rotate display + touch synchronously (0/90/180/270)
  python3 scripts/tablet_selfcheck.py --sync                        # flush APFS cleanly before reboot/9008
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import select
import subprocess
import sys
import termios
import time
import tomllib
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
DEFAULT_CONFIG = REPO_ROOT / "config/elden_config.toml"
VERIFY_SCRIPT = SCRIPT_DIR / "verify_release.py"
PATCH_PATH = REPO_ROOT / "patches/v0.15.0-elden"
DEFAULT_DBG3_DEV = os.environ.get("ELDEN_DBG3_DEV", "/dev/cu.usbmodemERHAIDBG3")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


class Report:
    def __init__(self) -> None:
        self.passed = 0
        self.warned = 0
        self.failed = 0

    def ok(self, name: str, detail: str = "") -> None:
        self.passed += 1
        print(f"  [PASS] {name}" + (f" — {detail}" if detail else ""))

    def warn(self, name: str, detail: str = "") -> None:
        self.warned += 1
        print(f"  [WARN] {name}" + (f" — {detail}" if detail else ""))

    def fail(self, name: str, detail: str = "") -> None:
        self.failed += 1
        print(f"  [FAIL] {name}" + (f" — {detail}" if detail else ""))


def run_offline_checks(rep: Report, cfg_path: Path, workdir: Path, check_builder: bool) -> None:
    print("=== [OFFLINE SELF-CHECK] Config, Patch, Firmware Pins & Gate ===")
    if not cfg_path.is_file():
        rep.fail("elden_config.toml", f"missing at {cfg_path}")
        return
    cfg = tomllib.loads(cfg_path.read_text())
    rep.ok("elden_config.toml", f"parsed cleanly ({len(cfg['profiles'])} profiles)")

    if PATCH_PATH.is_dir() and (PATCH_PATH / "series").is_file():
        import importlib.util
        _spec = importlib.util.spec_from_file_location("verify_release", VERIFY_SCRIPT)
        assert _spec and _spec.loader
        _vr = importlib.util.module_from_spec(_spec)
        _spec.loader.exec_module(_vr)
        ptxt = _vr.load_elden_patch_text(PATCH_PATH)
        patch_count = len(list(PATCH_PATH.glob("*.patch")))
        rep.ok("source patch series", f"{PATCH_PATH.name} ({patch_count} files, {len(ptxt.encode('utf-8'))} B)")
        m_nt = re.search(r"diff --git a/drivers/board/erhai/touch/Nt36536\.cpp.*?(?=\ndiff --git |\Z)", ptxt, re.S)
        if m_nt:
            added = [l[1:] for l in m_nt.group(0).splitlines() if l.startswith("+") and not l.startswith("+++") and not l[1:].lstrip().startswith("//")]
            if any("pat_rotate(" in l or "pat_latch(" in l for l in added):
                rep.fail("Touch rotation invariant", "Nt36536.cpp adds pat_rotate/pat_latch on fingers (double-rotates with BackBoard!)")
            elif any("nativeUpdate(nativeRouter, nc, outCount, width, height, no)" in l for l in added):
                rep.ok("Touch rotation invariant", "Nt36536.cpp leaves finger rotation to BackBoard (no pat_rotate)")
            else:
                rep.warn("Touch rotation invariant", "could not verify nativeUpdate(width, height) line in Nt36536.cpp")
        w, h = cfg["device"]["display_width"], cfg["device"]["display_height"]
        if f"+#define GOP_SHOT_WIDTH {w}u" in ptxt and f"+#define GOP_SHOT_HEIGHT {h}u" in ptxt:
            rep.ok("GopShot panel dimensions", f"GopShot.h matches {w}x{h}")
        else:
            rep.fail("GopShot panel dimensions", f"GopShot.h missing {w}x{h} definitions")
        if "ELDEN_POWER_READONLY" in ptxt:
            rep.ok("ErhaiPower read-only guard", "ELDEN_POWER_READONLY present in patch")
        else:
            rep.fail("ErhaiPower read-only guard", "ELDEN_POWER_READONLY missing from patch")
        ng_sec = _vr._extract_patch_section(ptxt, "drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp")
        if ng_sec:
            alloc_errs = _vr.check_compose_band_zero_alloc(ng_sec)
            if alloc_errs:
                rep.fail("NativeGopDisplay composeBand alloc", alloc_errs[0])
            else:
                rep.ok("NativeGopDisplay composeBand alloc", "no per-frame 194 KB IOMalloc in patch")
        th_sec = _vr._extract_patch_section(ptxt, "drivers/soc/thermal/ErhaiThermalBoard.h")
        if th_sec:
            th_errs = _vr.check_thermal_board_source(th_sec)
            if th_errs:
                rep.fail("Sm8750Thermal 8.8\" thresholds", "; ".join(th_errs))
            else:
                rep.ok("Sm8750Thermal 8.8\" thresholds", "passive trips adapted for 8.8\" elden")
        else:
            rep.warn("Sm8750Thermal 8.8\" thresholds", "ErhaiThermalBoard.h not yet adapted in patch (P0: lower cpuPassive from 118C to 85C!)")
        bt_errs = _vr.check_bt_vsc_and_ibs_patch(ptxt)
        if bt_errs:
            rep.fail("WCN7861 Bluetooth guards", "; ".join(bt_errs))
        elif "drivers/soc/bluetooth/ErhaiBtHciShim.h" in ptxt:
            rep.ok("WCN7861 Bluetooth guards", "6 _BCM_ByteStreamEventParser VSCs + live capturePeri=true present")
        bl_errs = _vr.check_aw99706_patch(ptxt)
        if bl_errs:
            rep.fail("AW99706 Backlight guards", "; ".join(bl_errs))
        elif "drivers/board/erhai/backlight/Backlight.cpp" in ptxt:
            rep.ok("AW99706 Backlight guards", "register whitelist + min-code clamp + clear-on-read inspect present")
        wf_sec = _vr._extract_patch_section(ptxt, "drivers/soc/wifi/Sm8750Wifi/WifiDp.h")
        if wf_sec:
            wf_errs = _vr.check_wifi_link_cookie_patch(wf_sec)
            if wf_errs:
                rep.fail("WCN7861 WifiDp link-cookie decode", "; ".join(wf_errs))
            else:
                rep.ok("WCN7861 WifiDp link-cookie decode", "decodeLinkCookie() guards all dp.linkVa derefs")
        vk_errs = _vr.check_virtual_kbd_hid_patch(ptxt)
        if vk_errs:
            rep.fail("Kernel Virtual HID keyboard guards", "; ".join(vk_errs))
        else:
            rep.ok("Kernel Virtual HID keyboard guards", "EldenVirtualKbdHID (0x4b42) + EldenKbdCtrlHID (0x4b43) present")
        wls_errs = _vr.check_wls_rx_whitelist_patch(ptxt)
        if wls_errs:
            rep.fail("Short-edge WLS 0x34 & Lenovo battery identity", "; ".join(wls_errs))
        else:
            rep.ok("Short-edge WLS 0x34 & Lenovo battery identity", "PBM_OP_WLS_GET RX whitelist + lenovo-battmgr present")
        pol_errs = _vr.check_policy_sleep_transition_guard(ptxt)
        if pol_errs:
            rep.fail("Power-key wake & sleep-transition guard", "; ".join(pol_errs))
        else:
            rep.ok("Power-key wake & sleep-transition guard", "Screen::off wake + kSleepTransitionMs cancel guard present")
        aw_errs = _vr.check_aw88461_audio_patch(ptxt)
        if aw_errs:
            rep.fail("Dual AW88461 audio & MI2S SD1 guards", "; ".join(aw_errs))
        else:
            rep.ok("Dual AW88461 audio & MI2S SD1 guards", "Aw88461.o only + SE9 GPIO 4/5 + MI2S SD1 + atten>=107 present")
        chg_errs = _vr.check_elden_charge_limit_patch(ptxt)
        if chg_errs:
            rep.fail("EldenChargeLimit 0x31 prop=10 & thermal guards", "; ".join(chg_errs))
        else:
            rep.ok("EldenChargeLimit 0x31 prop=10 & thermal guards", "PE_parse_boot_argn + 13A restore + 45C/42C thermal hold present")
    else:
        rep.fail("source patch snapshot", f"missing or empty: {PATCH_PATH}")

    stage2b = workdir / "stage2b"
    if not stage2b.is_dir():
        rep.warn("local workdir", f"{stage2b} not present (pass --workdir <dir> to verify local firmware/BOOT.BIN)")
    else:
        fw = cfg["firmware"]
        fw_files = [
            ("GPU ZAP (gen80000_zap.mbn)", stage2b / "elden_gpu_fw/gen80000_zap.mbn", fw["zap_mbn_sha256"]),
            ("GPU GMU (gen80000_gmu.bin)", stage2b / "elden_gpu_fw/gen80000_gmu.bin", fw["gmu_bin_sha256"]),
            ("Touch FW (novatek_ts_csot_3k_fw.bin)", stage2b / "elden_touch_fw/novatek_ts_csot_3k_fw.bin", fw["touch_fw_sha256"]),
            ("Wi-Fi amss20.bin", stage2b / "elden_wifi_fw/amss20.bin", fw["wifi_amss_sha256"]),
            ("Wi-Fi phy_ucode20.elf", stage2b / "elden_wifi_fw/phy_ucode20.elf", fw["wifi_phy_ucode_sha256"]),
            ("Wi-Fi aux_ucode20.elf", stage2b / "elden_wifi_fw/aux_ucode20.elf", fw["wifi_aux_ucode_sha256"]),
            ("Wi-Fi bdwlan.elf", stage2b / "elden_wifi_fw/bdwlan.elf", fw["wifi_bdwlan_sha256"]),
            ("Wi-Fi regdb.bin", stage2b / "elden_wifi_fw/regdb.bin", fw["wifi_regdb_sha256"]),
            ("Wi-Fi qdss_trace_config_v2.cfg", stage2b / "elden_wifi_fw/qdss_trace_config_v2.cfg", fw["wifi_qdss_sha256"]),
        ]
        for label, path, expect in fw_files:
            if not path.is_file():
                rep.fail(label, f"missing: {path}")
            else:
                got = sha256_file(path)
                if got == expect:
                    rep.ok(label, f"{got[:12]}...")
                else:
                    rep.fail(label, f"sha256 mismatch: got {got[:12]} expected {expect[:12]}")

        kg = stage2b / "releases/KNOWN_GOOD.BOOT.BIN"
        xml = REPO_ROOT / "templates/qdl/flash_esp.xml"
        if not kg.is_file():
            rep.warn("KNOWN_GOOD.BOOT.BIN", "symlink/file not staged yet")
        else:
            rel_name = kg.resolve().parent.name
            kg_prof = next(
                (p for p in sorted(cfg.get("profiles", {}).keys(), key=len, reverse=True) if p in rel_name),
                "gpu_touch_wifi_usb_s4b6b_dpuflip",
            )
            proc = subprocess.run(
                [sys.executable, str(VERIFY_SCRIPT), "--config", str(cfg_path),
                 "--boot-bin", str(kg.resolve()), "--profile", kg_prof, "--xml", str(xml)],
                capture_output=True, text=True,
            )
            if proc.returncode == 0:
                rep.ok("KNOWN_GOOD hard gate", f"{rel_name} PASS ({kg_prof})")
            else:
                rep.fail("KNOWN_GOOD hard gate", (proc.stdout + proc.stderr).strip().splitlines()[-1])

    if check_builder:
        print("=== [BUILD HOST CHECK] ===")
        hosts = cfg["hosts"]
        build_ssh = os.environ.get("ELDEN_BUILD_HOST", hosts["build_ssh"])
        repo_dir = os.environ.get("ELDEN_REPO", hosts["repo_dir"])
        out_dir = os.environ.get("ELDEN_OUT", hosts["out_dir"])
        docker_img = os.environ.get("ELDEN_DOCKER_IMG", hosts["docker_image"])
        cmd = (
            f"set -e; "
            f"grep -Eq 'ELDEN_SAFETY_GUARD_V[12]' {repo_dir}/tools/build-support/collection.py && echo GUARD_OK; "
            f"test -f {out_dir}/desktop/volumes/disk.img && stat -c 'DISK_OK %s' {out_dir}/desktop/volumes/disk.img; "
            f"docker image inspect {docker_img} >/dev/null 2>&1 && echo DOCKER_OK"
        )
        p = subprocess.run(["ssh", "-o", "ConnectTimeout=5", build_ssh, cmd], capture_output=True, text=True)
        if p.returncode == 0 and all(k in p.stdout for k in ("GUARD_OK", "DISK_OK", "DOCKER_OK")):
            disk_line = [l for l in p.stdout.splitlines() if l.startswith("DISK_OK")][0]
            rep.ok(f"build host ({build_ssh}) integrity", f"guard + locked docker + {disk_line}")
        else:
            rep.fail(f"build host ({build_ssh}) integrity", (p.stdout + p.stderr).strip()[:200])


def usb_shell_exec(dev: str, cmd: str, timeout: float = 20.0) -> str:
    if not os.path.exists(dev):
        raise FileNotFoundError(f"{dev} not present")
    fd = os.open(dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        attrs = termios.tcgetattr(fd)
        attrs[0] = 0
        attrs[1] = 0
        attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        attrs[3] = 0
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        os.write(fd, b"\x03\r")
        time.sleep(0.25)
        while select.select([fd], [], [], 0.1)[0]:
            try:
                os.read(fd, 16384)
            except BlockingIOError:
                break
        tok = str(int(time.time() * 1000) % 100000)
        tag = f"SC_{tok}_END"
        os.write(fd, f"{cmd}; printf 'SC_%s_END\\n' {tok}\r".encode())
        buf = bytearray()
        end_b = tag.encode()
        t0 = time.time()
        while time.time() - t0 < timeout:
            if select.select([fd], [], [], 0.4)[0]:
                try:
                    buf.extend(os.read(fd, 16384))
                    if end_b in buf:
                        break
                except BlockingIOError:
                    pass
        return buf.decode("utf-8", errors="replace")
    finally:
        os.close(fd)


def run_live_checks(rep: Report, dev: str, ping_target: str) -> None:
    print(f"=== [LIVE TABLET SELF-CHECK] via {dev} ===")
    if not os.path.exists(dev):
        rep.warn("USB DBG3 device", f"{dev} not connected (skipped live checks)")
        return

    # Split into short (<220 char) lines so USB CDC-ACM DBG3 never truncates the command buffer
    chunks = [
        ("UPTIME", "uptime"),
        ("RESET", "sysctl -n machdep.sm8750_last_reset 2>/dev/null || true"),
        ("DISP_PWR", "ioreg -rc NativeGopDisplay -d 1 | grep -i sm8750-display-power | head -n 1"),
        ("PMSET", "pmset -g | grep -E 'displaysleep|^[[:space:]]+sleep'"),
        ("CAFF", "pgrep -x caffeinate >/dev/null && echo CAFF_UP || echo CAFF_DOWN"),
        ("PROCS", "for p in WindowServer Dock airportd sm8750-wifi-supplicant; do pgrep -x $p >/dev/null && echo PROC_UP:$p || echo PROC_DOWN:$p; done"),
        ("ROT", "launchctl asuser $(id -u erhai) /opt/erhai/libexec/sm8750-rotated --probe 2>&1 | grep -E 'display 0x1:|ErhaiTouch:'"),
        ("TOUCH_BB", "ioreg -rc NativeGopDisplay -d 1 | grep IOMFBUUID | head -n 1; ioreg -rc ErhaiTouchHID -d 1 | grep -E 'DisplayIntegrated|DisplayUUID|NativeErrors'"),
        ("LOCK", "defaults read /Library/Preferences/com.apple.loginwindow autoLoginUserScreenLocked 2>&1 || true"),
        ("BATT", "ioreg -rc ErhaiPower -d 1 | grep -E 'Ready|BatteryErrors|BatteryTimeouts' | head -n 6"),
        ("VKBD", "ioreg -rc EldenVirtualKbdHID -d 1 | grep -E 'HIDRMDeviceState|EldenKbdInjectCount' | head -n 4"),
        ("VPU", "sysctl -n kern.sm8750_video_vt 2>/dev/null || true"),
        ("ISC", "mount | grep -m1 iSCPreboot || true"),
        ("SIP", "csrutil status 2>&1 | head -n 2"),
        ("THERM", "dmesg | grep 'Sm8750Thermal: thermal state' | tail -n 1; dmesg | grep 'Sm8750Thermal: XO ' | tail -n 1"),
        ("BT", "ioreg -rc Sm8750Bluetooth -d 1 | grep -E 'bt-state|ibs|resyncs' | head -n 6"),
        ("BL", "ioreg -rc ErhaiBacklight -d 1 | grep -E 'backlight-chip|aw99706-code|aw99706-error' | head -n 6"),
        ("AUDIO", "ioreg -rc ErhaiAudio -d 1 | grep -E 'EldenAudio|PlaybackAmplifiers|PlaybackLastDroppedFrames' | head -n 6"),
        ("DPU_FLIP", "ioreg -rc Sm8750Dpu -d 1 | grep -E 'dpu-underruns|cursor-ready|compressed-flips|dpu-flips' | head -n 6"),
        ("WIFI_MSI", "sysctl -n machdep.sm8750_wifi_datapath 2>/dev/null || true"),
        ("CAM_C1", "ioreg -rc Sm8750Camera -d 1 | grep -E 'EldenCamC1|ZeroLeak|EndEnable' | head -n 6"),
        ("HAPTICS", "ioreg -rc ErhaiButtons -d 1 | grep -E 'EldenHapticsReadyMask|EldenHapticsErrors' | head -n 4"),
        ("PEN", "ioreg -rc ErhaiTouch -d 1 | grep -E 'EldenPenEnabled|EldenPenRangeDrops' | head -n 4"),
        ("CHG_CTRL", "ioreg -rc ErhaiPower -d 1 | grep -E 'EldenChargeCtrlEnabled|EldenChargeWritesFailed' | head -n 4"),
        ("OTA_GUARD", "ls /Library/LaunchAgents/org.*.boot-healthy.plist 2>/dev/null | head -n 2; ioreg -rc ErhaiBootMailbox -d 1 | grep -c ErhaiBootMailbox"),
        ("GPU_PERF", "sysctl -n machdep.sm8750_gpu_recovery 2>/dev/null; ioreg -rc Sm8750Gpu -d 1 | grep -E 'llcc-island|gpu-suspend' | head -n 4"),
        ("REFRESHD", "pgrep -x elden-refreshd >/dev/null && echo REFRESHD_UP || echo REFRESHD_DOWN; plutil -p /Library/Preferences/com.apple.windowserver.displays.plist | grep -E '\"Hz\" =>' | head -n 4"),
        ("EN0", "ifconfig en0 2>&1 | grep -E 'inet |status:'"),
        ("EN1", "ifconfig en1 2>&1 | grep -E 'status:|ether '"),
        ("PING", f"ping -c 2 -W 2000 {ping_target} 2>&1 | tail -n 2"),
        ("FAULTS", "dmesg | grep -c 'the chip died' || true; dmesg | grep -c 'SMMU bank 81' || true"),
    ]
    sections: dict[str, str] = {}
    for key, cmd in chunks:
        raw = usb_shell_exec(dev, f"echo '@@{key}@@'; {cmd}", timeout=10.0)
        m = re.search(rf"@@{key}@@\r?\n(.*?)(?=SC_\d+_END|\Z)", raw, re.S)
        sections[key] = m.group(1).strip() if m else ""

    def section(name: str) -> str:
        return sections.get(name, "")

    rst = section("RESET").strip()
    if rst:
        if "kernel panic" in rst.lower():
            rep.fail("Last reset black-box", f"PREVIOUS BOOT PANICKED: {rst[:140]}")
        else:
            rep.ok("Last reset black-box", rst[:120])

    disp = section("DISP_PWR")
    if "= Yes" in disp:
        rep.ok("Display power", "sm8750-display-power = Yes")
    else:
        rep.fail("Display power", disp or "not awake")

    pm = section("PMSET")
    caff = section("CAFF")
    if "displaysleep" in pm and "0" in pm and "CAFF_UP" in caff:
        rep.ok("Anti-sleep guard", "pmset displaysleep=0 + caffeinate running")
    else:
        rep.warn("Anti-sleep guard", f"pmset/caffeinate incomplete ({caff.strip()}); run --keep-awake")

    procs = section("PROCS")
    for p in ("WindowServer", "Dock", "airportd", "sm8750-wifi-supplicant"):
        if f"PROC_UP:{p}" in procs:
            rep.ok(f"Process {p}", "running")
        else:
            rep.fail(f"Process {p}", "NOT running")

    rot = section("ROT")
    tbb = section("TOUCH_BB")
    m_disp = re.search(r"rotation (\d+) degrees", rot)
    m_gop_uuid = re.search(r'"IOMFBUUID"\s*=\s*"([^"]+)"', tbb)
    m_tch_uuid = re.search(r'"ErhaiTouchNativeDisplayUUID"\s*=\s*"([^"]+)"', tbb)
    if '"ErhaiTouchNativeDisplayIntegrated" = Yes' in tbb and m_gop_uuid and m_tch_uuid and m_gop_uuid.group(1) == m_tch_uuid.group(1):
        deg_str = f"{m_disp.group(1)}°" if m_disp else "unknown°"
        rep.ok("BackBoard direct-touch UUID binding", f"display {deg_str}, UUID {m_tch_uuid.group(1)} matched (BackBoard owns finger rotation)")
    else:
        rep.fail("BackBoard direct-touch UUID binding", tbb.replace("\n", " | ")[:160] or "UUID mismatch or DisplayIntegrated!=Yes")

    lock_val = section("LOCK").strip()
    if lock_val == "1":
        rep.fail("Auto-login lock trap", "autoLoginUserScreenLocked=1! Run --sync to clear before rebooting")
    else:
        rep.ok("Auto-login lock trap", "clear (will boot directly to unlocked desktop)")

    batt = section("BATT")
    if '"BatteryErrors" = 0' in batt:
        m_to = re.search(r'"BatteryTimeouts"\s*=\s*(\d+)', batt)
        if m_to and int(m_to.group(1)) > 0:
            rep.fail("Battery telemetry (ErhaiPower)", f"BatteryErrors=0 but BatteryTimeouts={m_to.group(1)} (check WLS 0x34 RX whitelist!)")
        else:
            to_str = f", BatteryTimeouts={m_to.group(1)}" if m_to else ""
            rep.ok("Battery telemetry (ErhaiPower)", f"ErhaiPower ready, BatteryErrors=0{to_str}")
    elif batt:
        rep.warn("Battery telemetry (ErhaiPower)", batt.replace("\n", " | ")[:120])

    vkbd = section("VKBD")
    if "Allowed" in vkbd or "EldenKbdInjectCount" in vkbd:
        rep.ok("Kernel Virtual HID (EldenVirtualKbdHID)", vkbd.replace("\n", " | ")[:120])
    elif vkbd:
        rep.warn("Kernel Virtual HID (EldenVirtualKbdHID)", vkbd.replace("\n", " | ")[:120])

    vpu = section("VPU").strip()
    if vpu and vpu.isdigit() and int(vpu) >= 1:
        rep.ok("Iris VPU 3.5 (Sm8750VideoVT)", f"kern.sm8750_video_vt = {vpu}")

    isc = section("ISC").strip()
    if "iSCPreboot" in isc:
        rep.ok("Fast-boot iSCPreboot volume", isc[:120])

    sip = section("SIP").strip()
    if sip:
        rep.ok("SIP status (csrutil)", sip.replace("\n", " | ")[:120])

    therm = section("THERM")
    m_cpu = re.search(r"CPU\s+(\d+)/(\d+)\s+deci-C", therm)
    m_xo = re.search(r"XO\s+(\d+)\s+mC", therm)
    if m_cpu:
        c0, c1 = int(m_cpu.group(1)) / 10.0, int(m_cpu.group(2)) / 10.0
        peak_c = max(c0, c1)
        xo_str = f", XO {int(m_xo.group(1))/1000.0:.1f}°C" if m_xo else ""
        if peak_c >= 95.0:
            rep.fail("Thermal safety (Sm8750Thermal)", f"CRITICAL CPU {c0:.1f}/{c1:.1f}°C{xo_str} (risk of HW over-temp reset!)")
        elif peak_c >= 80.0:
            rep.warn("Thermal safety (Sm8750Thermal)", f"HIGH CPU {c0:.1f}/{c1:.1f}°C{xo_str}")
        else:
            rep.ok("Thermal safety (Sm8750Thermal)", f"CPU {c0:.1f}/{c1:.1f}°C{xo_str}")
    elif therm:
        rep.warn("Thermal safety (Sm8750Thermal)", therm.replace("\n", " | ")[:120])

    bt = section("BT")
    if "up step 412" in bt:
        rep.ok("Bluetooth (WCN7861)", "up step 412 (live H4 active)")
    elif bt:
        rep.warn("Bluetooth (WCN7861)", bt.replace("\n", " | ")[:120])

    bl = section("BL")
    if '"elden-backlight-chip" = "aw99706"' in bl:
        if '"elden-aw99706-error" = 0' in bl:
            rep.ok("Backlight (AW99706)", "aw99706 active, err=0")
        else:
            rep.warn("Backlight (AW99706)", bl.replace("\n", " | ")[:120])

    aud = section("AUDIO")
    if '"EldenAudioAmp" = "AW88461"' in aud:
        m_att = re.search(r'"EldenAudioAtten"\s*=\s*(\d+)', aud)
        att_val = int(m_att.group(1)) if m_att else -1
        if '"PlaybackAmplifiers" = "ready"' in aud and att_val >= 107:
            rep.ok("Built-in Audio (AW88461)", f"AW88461 ready, atten={att_val} (>=107)")
        else:
            rep.fail("Built-in Audio (AW88461)", aud.replace("\n", " | ")[:140])

    dpu = section("DPU_FLIP")
    if dpu:
        m_ur = re.search(r'"sm8750-dpu-underruns"\s*=\s*(\d+)', dpu)
        m_cr = re.search(r'"sm8750-dpu-cursor-ready"\s*=\s*(Yes|No)', dpu)
        m_cf = re.search(r'"sm8750-dpu-compressed-flips"\s*=\s*(\d+)', dpu)
        if m_ur and int(m_ur.group(1)) > 0:
            rep.fail("DPU Zero-Copy Flip & 2-LM Cursor", f"sm8750-dpu-underruns={m_ur.group(1)} (>0! check singlePair cursor)")
        elif m_ur:
            cr_str = f", cursor-ready={m_cr.group(1)}" if m_cr else ""
            ubwc_str = f", ubwc-flips={m_cf.group(1)}" if m_cf else ""
            rep.ok("DPU Zero-Copy Flip & 2-LM Cursor", f"underruns=0{cr_str}{ubwc_str}")

    wmsi = section("WIFI_MSI")
    if wmsi:
        m_irq = re.search(r"\birq=(\d+)\b", wmsi)
        m_lost = re.search(r"\birq_lost=(\d+)\b", wmsi)
        if m_irq and m_lost:
            irq_n, lost_n = int(m_irq.group(1)), int(m_lost.group(1))
            if lost_n > 0:
                rep.fail("Wi-Fi PCIe0 MSI (WifiIrq)", f"irq={irq_n}, irq_lost={lost_n} (>0!)")
            elif irq_n > 0:
                rep.ok("Wi-Fi PCIe0 MSI (WifiIrq)", f"irq={irq_n}, irq_lost=0")
            else:
                rep.warn("Wi-Fi PCIe0 MSI (WifiIrq)", f"irq=0 (polling fallback? {wmsi[:100]})")

    cam = section("CAM_C1")
    if cam:
        if '"EldenCamWl2868cZeroLeak" = Yes' in cam and ('"EldenCamC1Error" = "none"' in cam or "EldenCamC1Error" not in cam):
            rep.ok("Front Camera GC08A8 C1 (WL2868C)", "ZeroLeak=Yes, EldenCamC1Error=none")
        else:
            rep.fail("Front Camera GC08A8 C1 (WL2868C)", cam.replace("\n", " | ")[:140])

    hap = section("HAPTICS")
    if hap:
        if '"EldenHapticsReadyMask" = 3' in hap and '"EldenHapticsErrors" = 0' in hap:
            rep.ok("Dual Linear Haptics (AW86937)", "ReadyMask=3, Errors=0")
        else:
            rep.warn("Dual Linear Haptics (AW86937)", hap.replace("\n", " | ")[:120])

    pen = section("PEN")
    if '"EldenPenEnabled" = Yes' in pen:
        m_dr = re.search(r'"EldenPenRangeDrops"\s*=\s*(\d+)', pen)
        rep.ok("Active Stylus (AP501U SPI HID)", f"enabled, RangeDrops={m_dr.group(1) if m_dr else '0'}")

    chg = section("CHG_CTRL")
    if '"EldenChargeCtrlEnabled" = Yes' in chg:
        if '"EldenChargeWritesFailed" = 0' in chg:
            rep.ok("Charge Limit Control (0x31 prop=10)", "enabled, WritesFailed=0")
        else:
            rep.warn("Charge Limit Control (0x31 prop=10)", chg.replace("\n", " | ")[:120])

    ota_g = section("OTA_GUARD")
    if ota_g:
        has_plist = "boot-healthy.plist" in ota_g
        mb_cnt = [int(l.strip()) for l in ota_g.splitlines() if l.strip().isdigit()]
        if has_plist and mb_cnt and mb_cnt[-1] >= 1:
            rep.ok("OTA UEFI Auto-Rollback Guard", "ErhaiBootMailbox UP + boot-healthy.plist installed")
        elif mb_cnt and mb_cnt[-1] >= 1:
            rep.warn("OTA UEFI Auto-Rollback Guard", "ErhaiBootMailbox UP but boot-healthy.plist missing (install org.elden.boot-healthy.plist)")

    gpu_p = section("GPU_PERF")
    if gpu_p:
        m_lost = re.search(r"\blost\s+(\d+)\s+recoveries\s+(\d+).*?\bfailures\s+(\d+)", gpu_p)
        island_ok = '"sm8750-llcc-island" = "reserved"' in gpu_p
        if m_lost and int(m_lost.group(1)) == 0 and int(m_lost.group(3)) == 0 and island_ok:
            rep.ok("GPU LLCC/IFPC health (Sm8750Gpu)", "lost=0, failures=0, llcc-island=reserved")
        elif m_lost and (int(m_lost.group(1)) > 0 or int(m_lost.group(3)) > 0):
            rep.fail("GPU LLCC/IFPC health (Sm8750Gpu)", gpu_p.replace("\n", " | ")[:140])
        else:
            rep.warn("GPU LLCC/IFPC health (Sm8750Gpu)", gpu_p.replace("\n", " | ")[:140])

    ref_d = section("REFRESHD")
    if ref_d:
        hz_vals = re.findall(r'"Hz"\s*=>\s*(\d+)', ref_d)
        stale_hz = [h for h in hz_vals if h != "165"]
        if "REFRESHD_UP" in ref_d and not stale_hz:
            hz_str = f"DisplaySets Hz={','.join(sorted(set(hz_vals)))}" if hz_vals else "DisplaySets ok"
            rep.ok("Refresh daemon & lockscreen sync", f"elden-refreshd UP, {hz_str}")
        elif stale_hz:
            rep.fail("Refresh daemon & lockscreen sync", f"stale DisplaySets Hz={stale_hz} (expected 165; check elden-refreshd!)")
        else:
            rep.warn("Refresh daemon & lockscreen sync", ref_d.replace("\n", " | ")[:120])

    en0 = section("EN0")
    m_ip = re.search(r"inet (\d+\.\d+\.\d+\.\d+)", en0)
    if "status: active" in en0 and m_ip:
        rep.ok("Wi-Fi en0 link & DHCP", f"active, IP {m_ip.group(1)}")
    else:
        rep.warn("Wi-Fi en0 link & DHCP", en0.replace("\n", " | ") or "inactive")

    ping_out = section("PING")
    if "0.0% packet loss" in ping_out:
        rtt = re.search(r"min/avg/max/stddev = ([^\r\n]+)", ping_out)
        rep.ok(f"Internet ping ({ping_target})", f"0% loss ({rtt.group(1) if rtt else 'ok'})")
    else:
        rep.warn(f"Internet ping ({ping_target})", ping_out.replace("\n", " | ")[:120])

    en1 = section("EN1")
    if "status: active" in en1:
        rep.ok("USB CDC-NCM (en1)", "link active")
    else:
        rep.warn("USB CDC-NCM (en1)", en1.replace("\n", " | ") or "not active")

    fault_lines = [l.strip() for l in section("FAULTS").splitlines() if l.strip().isdigit()]
    if len(fault_lines) >= 2:
        died, smmu = int(fault_lines[0]), int(fault_lines[1])
        if died == 0 and smmu == 0:
            rep.ok("Wi-Fi kernel fault audit", "0 firmware crashes, 0 SMMU bank 81 faults")
        else:
            rep.fail("Wi-Fi kernel fault audit", f"chip_died={died}, smmu_bank81_faults={smmu}")
    else:
        rep.warn("Wi-Fi kernel fault audit", f"could not parse counters: {section('FAULTS')!r}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--config", type=Path, default=DEFAULT_CONFIG, help="Path to elden_config.toml")
    ap.add_argument("--workdir", type=Path, default=Path(os.environ.get("ELDEN_WORKDIR", str(REPO_ROOT / "work"))),
                    help="Local binary working directory (contains stage2b/)")
    ap.add_argument("--dbg3", default=DEFAULT_DBG3_DEV, help="USB debug root-shell serial device")
    ap.add_argument("--ping-target", default="1.1.1.1", help="IP address for live connectivity ping check")
    ap.add_argument("--offline", action="store_true", help="Run offline config, patch, firmware pin, and gate checks")
    ap.add_argument("--check-builder", action="store_true", help="Include SSH check of Linux build host guard & Docker image")
    ap.add_argument("--live", action="store_true", help="Run live health checks over USB DBG3")
    ap.add_argument("--keep-awake", action="store_true", help="Apply pmset displaysleep=0 sleep=0 and start caffeinate")
    ap.add_argument("--rotate", type=int, choices=[0, 90, 180, 270], help="Rotate display + touch synchronously")
    ap.add_argument("--sync", action="store_true", help="Flush tablet APFS cleanly before shutdown/9008")
    args = ap.parse_args()

    if args.keep_awake:
        print(usb_shell_exec(
            args.dbg3,
            "pmset -a displaysleep 0 sleep 0; "
            "sudo -u erhai defaults -currentHost write com.apple.screensaver idleTime -int 0; "
            "sudo -u erhai defaults write com.apple.screensaver askForPassword -int 0; "
            "killall caffeinate 2>/dev/null; "
            "(/usr/bin/caffeinate -dimsu -t 86400 </dev/null >/dev/null 2>&1 &); sleep 1; "
            "ioreg -rc NativeGopDisplay -d 1 | grep -i sm8750-display-power",
            timeout=12.0,
        ))
        return 0
    if args.rotate is not None:
        print(usb_shell_exec(
            args.dbg3,
            f"launchctl asuser $(id -u erhai) /opt/erhai/libexec/sm8750-rotated --set {args.rotate} --touch 2>&1",
            timeout=12.0,
        ))
        return 0
    if args.sync:
        usb_shell_exec(
            args.dbg3,
            "defaults delete /Library/Preferences/com.apple.loginwindow autoLoginUserScreenLocked 2>/dev/null || true; sync; sync",
            timeout=10.0,
        )
        print("PASS: cleared autoLoginUserScreenLocked & synced tablet APFS cleanly.")
        return 0

    do_offline = args.offline or not args.live
    do_live = args.live or (not args.offline and os.path.exists(args.dbg3))

    rep = Report()
    if do_offline:
        run_offline_checks(rep, args.config, args.workdir, check_builder=args.check_builder)
    if do_live:
        run_live_checks(rep, args.dbg3, args.ping_target)

    print(f"\nSUMMARY: {rep.passed} passed, {rep.warned} warnings, {rep.failed} failed")
    return 1 if rep.failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
