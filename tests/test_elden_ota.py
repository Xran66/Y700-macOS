#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Regression tests for tools/EldenOta (elden-ota.swift) & companion tool build scripts."""
from __future__ import annotations

import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
OTA_SWIFT = REPO_ROOT / "tools/EldenOta/elden-ota.swift"
OTA_BUILD = REPO_ROOT / "tools/EldenOta/build_elden_ota.sh"
HAPTIC_C = REPO_ROOT / "tools/EldenHaptics/elden-haptic.c"
HAPTIC_BUILD = REPO_ROOT / "tools/EldenHaptics/build_elden_haptic.sh"


def _make_sparse_boot_bin(
    path: Path,
    *,
    boot_args_head: str,
    boot_args_adt: str = "",
    markers: tuple[str, ...] = (),
    size: int = 80 * 1024 * 1024,
) -> Path:
    """Create a fast sparse 80 MiB synthetic BOOT.BIN fixture with markers and optional ADT-split boot-args."""
    blob = bytearray()
    blob.extend(boot_args_head.encode("ascii"))
    blob.append(0)
    if boot_args_adt:
        adt_val = boot_args_adt.encode("ascii") + b"\x00"
        blob.extend(b"erhai-boot-args".ljust(32, b"\x00"))
        blob.extend(struct.pack("<I", len(adt_val)))
        blob.extend(adt_val)
    for m in markers:
        blob.extend(b"\x00")
        blob.extend(m.encode("ascii"))
        blob.extend(b"\x00")
    with path.open("wb") as f:
        f.write(blob)
        f.truncate(size)
    return path


class TestEldenOtaStaticInvariants(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.src = OTA_SWIFT.read_text()

    def test_build_scripts_exist_and_pass_bash_syntax(self) -> None:
        for script in (OTA_BUILD, HAPTIC_BUILD):
            self.assertTrue(script.is_file(), f"Missing build script: {script}")
            r = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"bash -n failed for {script}: {r.stderr}")

    def test_atomic_rename_and_zero_delete_before_move(self) -> None:
        self.assertIn("Darwin.rename(src.path, dst.path)", self.src)
        self.assertIn("atomicReplaceFile(from: tmp, to: boot)", self.src)
        self.assertIn('"BOOT.PREV.BIN"', self.src, "Backup filename must match UEFI DarwinLoader DARWIN_PREV_BUNDLE_PATH")
        self.assertIn('"ErhaiBootMailbox"', self.src, "Must clear macos_nvram boot-guard attempts via ErhaiBootMailbox")
        self.assertIn('"clear-attempts"', self.src)
        self.assertNotIn("removeItem(at: boot)", self.src, "Never delete BOOT.BIN before replacing it!")
        self.assertNotIn("moveItem(at: tmp, to: boot)", self.src, "Use POSIX rename(2), not FileManager.moveItem")

        plist = REPO_ROOT / "tools/EldenOta/org.elden.boot-healthy.plist"
        self.assertTrue(plist.is_file(), "Missing org.elden.boot-healthy.plist LaunchAgent template")
        import plistlib
        parsed = plistlib.loads(plist.read_bytes())
        self.assertEqual(parsed.get("Label"), "org.elden.boot-healthy")
        self.assertEqual(parsed.get("ProgramArguments"), ["/usr/local/bin/elden-ota", "clear-attempts"])
        self.assertTrue(parsed.get("RunAtLoad"))

    def test_full_fsync_and_nocache_readback_invariants(self) -> None:
        self.assertIn("O_RDWR", self.src)
        self.assertIn("fcntl(fd, F_FULLFSYNC)", self.src)
        self.assertIn("fcntl(fd, F_NOCACHE, 1)", self.src)
        self.assertGreaterEqual(
            self.src.count("try fullSyncFile(tmp)"),
            2,
            "Both cmdApply and cmdRollback must flush BOOT.BIN.tmp with fullSyncFile()",
        )
        self.assertGreaterEqual(
            self.src.count("sha256Hex(file: tmp, noCache: true)"),
            2,
            "Both cmdApply and cmdRollback must read back BOOT.BIN.tmp with F_NOCACHE",
        )

    def test_lease_renewal_and_explicit_backup_battery_lock_controls(self) -> None:
        self.assertGreaterEqual(
            self.src.count("renewEspRwLease("),
            6,
            "RW lease must be renewed across mount, backup, staging write, rename, and unmount",
        )
        self.assertIn("--allow-no-backup", self.src)
        self.assertIn("--force-battery", self.src)
        self.assertIn("--keep-screen-lock", self.src)
        self.assertIn("pmset -g batt failed", self.src)
        self.assertIn("Could not parse battery percentage", self.src)
        self.assertGreaterEqual(
            self.src.count("try checkBatterySafe("),
            2,
            "Both cmdApply and cmdRollback must enforce checkBatterySafe()",
        )

    def test_verify_release_parity_markers_present(self) -> None:
        for tok in (
            "erhai-boot-args",
            "erhai-boot-guard=",
            "elden-audio-atten=",
            "sm8750-usb-cold-steps=",
            "EldenDpFsa4480:",
            "EldenChargeLimit:",
            "EldenHaptics:",
            "EldenPen:",
            "EldenCameraC0:",
            "EldenCameraGC08A8:",
            "SmartSens",
            "all six AW88261",
            "ErhaiAudio: amp probe bus",
        ):
            self.assertIn(tok, self.src, f"elden-ota.swift missing verify_release parity guard: {tok}")

    def test_kernel_patch_ufs_atomic_and_charge_thermal_invariants(self) -> None:
        import importlib.util
        _spec = importlib.util.spec_from_file_location("verify_release", REPO_ROOT / "scripts/verify_release.py")
        assert _spec and _spec.loader
        _vr = importlib.util.module_from_spec(_spec)
        _spec.loader.exec_module(_vr)
        patch_text = _vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        self.assertNotIn(
            "const_cast<uint64_t *> (&dl)",
            patch_text,
            "NativeUfs::native_ufs_esp_rw_active must pass non-const dl to __atomic_compare_exchange_n",
        )
        self.assertIn("kEldenOverTempHoldCentiC", patch_text)
        self.assertIn("evaluateThermalHold(", patch_text)

    def test_dpu_2lm_singlepair_cursor_and_portrait_axes_invariants(self) -> None:
        import importlib.util
        _spec = importlib.util.spec_from_file_location("verify_release", REPO_ROOT / "scripts/verify_release.py")
        assert _spec and _spec.loader
        _vr = importlib.util.module_from_spec(_spec)
        _spec.loader.exec_module(_vr)
        patch_text = _vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        self.assertIn("singlePair", patch_text, "DpuCursor must support 2-LM source-split singlePair mode")
        self.assertIn("lms[1].opMode", patch_text, "DpuCursor must detect LM1 source-split bit 31 via lms[1].opMode")
        import tomllib
        cfg = tomllib.loads((REPO_ROOT / "config/elden_config.toml").read_text())
        dpu_args = cfg["profiles"]["gpu_touch_wifi_usb_s4b6b_dpuflip"]["extra_boot_args"]
        self.assertIn("sm8750-sensors-axes=a-x+y-z", dpu_args)
        self.assertNotIn("sm8750-sensors-axes=a+x-y-z", dpu_args)

    def test_ota_push_dbg3_reboot_handles_enxio_cleanly(self) -> None:
        """Pitfall #48 guard: ota_push.sh --dbg3 --reboot must catch ENXIO OSError on reboot disconnect without hiding non-reboot errors."""
        src = (REPO_ROOT / "scripts/ota_push.sh").read_text()
        self.assertIn("except OSError as exc:", src)
        self.assertIn('if rflag == "--reboot":', src)
        self.assertIn("sys.exit(0)", src)
        self.assertIn("raise", src)


@unittest.skipUnless(sys.platform == "darwin" and shutil.which("swiftc"), "macOS swiftc required for live binary tests")
class TestEldenOtaVerifyCli(unittest.TestCase):
    _tmpdir: tempfile.TemporaryDirectory[str]
    _bin: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmpdir = tempfile.TemporaryDirectory(prefix="elden-ota-test-")
        out = Path(cls._tmpdir.name)
        r = subprocess.run(
            ["bash", str(OTA_BUILD), "--out", str(out)],
            capture_output=True,
            text=True,
            check=False,
        )
        if r.returncode != 0:
            raise RuntimeError(f"build_elden_ota.sh failed:\n{r.stdout}\n{r.stderr}")
        cls._bin = out / "elden-ota"

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmpdir.cleanup()

    def _run_verify(self, boot_path: Path, *extra: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(self._bin), "verify", str(boot_path), *extra],
            capture_output=True,
            text=True,
        )

    def test_valid_adt_split_image_passes_and_redlines_block(self) -> None:
        base_head = (
            "-v sheng-smp=1 erhai-boot-guard=360 sm8750-usb=2 sm8750-usb-cold-steps=0x15 "
            "native-gop-display-builtin=1 native-gop-display-rotate=0 erhai-touch-fixed-rotate=0 "
            "elden-audio=2 elden-audio-atten=110"
        )
        base_adt = "erhai-port-events=1 elden-dp=1 elden-charge-ctrl=1 elden-haptics=1 elden-pen=1 elden-cam-probe=1"
        base_markers = (
            "org.erhai.driver.ErhaiTouch",
            "org.erhai.driver.ErhaiAudio",
            "EldenAw88461:",
            "EldenDpFsa4480:",
            "EldenChargeLimit:",
            "EldenHaptics:",
            "EldenPen:",
            "EldenCameraC0:",
        )

        with tempfile.TemporaryDirectory(prefix="elden-ota-cases-") as td:
            tdir = Path(td)
            ok_img = _make_sparse_boot_bin(
                tdir / "ok.bin",
                boot_args_head=base_head,
                boot_args_adt=base_adt,
                markers=base_markers,
            )
            r = self._run_verify(ok_img)
            self.assertEqual(r.returncode, 0, f"Expected valid BOOT.BIN to pass: {r.stdout}\n{r.stderr}")
            self.assertIn("PASS:", r.stdout)

            # Symlink to valid BOOT.BIN must also pass (not fail with symlink length)
            sym = tdir / "KNOWN_GOOD.BOOT.BIN"
            sym.symlink_to(ok_img)
            r_sym = self._run_verify(sym)
            self.assertEqual(r_sym.returncode, 0, f"Symlink verification failed: {r_sym.stderr}")

            # Expected SHA mismatch must fail
            r_sha = self._run_verify(ok_img, "--expected-sha256", "0" * 64)
            self.assertNotEqual(r_sha.returncode, 0)
            self.assertIn("SHA-256 mismatch", r_sha.stderr)

            bad_cases = [
                ("low_atten", base_head.replace("elden-audio-atten=110", "elden-audio-atten=50"), base_adt, base_markers, "elden-audio-atten=50 < 107"),
                ("usb_bit1", base_head.replace("sm8750-usb-cold-steps=0x15", "sm8750-usb-cold-steps=0x17"), base_adt, base_markers, "kStepRepeater"),
                ("short_guard", base_head.replace("erhai-boot-guard=360", "erhai-boot-guard=60"), base_adt, base_markers, "too short"),
                ("missing_haptics", base_head, base_adt, tuple(m for m in base_markers if m != "EldenHaptics:"), "EldenHaptics:"),
                ("missing_pen", base_head, base_adt, tuple(m for m in base_markers if m != "EldenPen:"), "EldenPen:"),
                ("missing_charge", base_head, base_adt, tuple(m for m in base_markers if m != "EldenChargeLimit:"), "EldenChargeLimit:"),
                ("missing_cam_c0", base_head, base_adt, tuple(m for m in base_markers if m != "EldenCameraC0:"), "EldenCameraC0:"),
                ("flip_rot90", base_head.replace("native-gop-display-rotate=0 erhai-touch-fixed-rotate=0", "native-gop-display-flip=1 native-gop-display-rotate=90 erhai-touch-fixed-rotate=90"), base_adt, base_markers, "native-gop-display-flip=1"),
                ("banned_aw88261", base_head, base_adt, base_markers + ("all six AW88261",), "all six AW88261"),
                ("smartsens_cam", base_head, base_adt + " elden-cam=1", base_markers + ("org.erhai.driver.Sm8750Camera", "EldenCameraGC08A8:", "SmartSens"), "SmartSens"),
            ]
            for name, head, adt, marks, expected_err in bad_cases:
                with self.subTest(case=name):
                    p = _make_sparse_boot_bin(tdir / f"{name}.bin", boot_args_head=head, boot_args_adt=adt, markers=marks)
                    res = self._run_verify(p)
                    self.assertNotEqual(res.returncode, 0, f"Case {name} should have been blocked!")
                    self.assertIn(expected_err, res.stderr, f"Case {name} stderr={res.stderr!r}")

    def test_mh_fileset_slicing_ignores_project_img_notice_and_blocks_kc_smartsens(self) -> None:
        base_head = (
            "-v sheng-smp=1 erhai-boot-guard=360 sm8750-usb=2 sm8750-usb-cold-steps=0x15 "
            "native-gop-display-builtin=1 native-gop-display-rotate=0 erhai-touch-fixed-rotate=0 "
            "elden-audio=2 elden-audio-atten=110 elden-cam=1"
        )
        base_markers = (
            "org.erhai.driver.ErhaiTouch",
            "org.erhai.driver.ErhaiAudio",
            "EldenAw88461:",
            "org.erhai.driver.Sm8750Camera",
            "EldenCameraGC08A8:",
        )

        def make_mh_boot(path: Path, kc_extra: bytes, trailing_notice: bytes) -> Path:
            # Place a minimal Mach-O 64-bit MH_FILESET header at offset 0x410 covering 0x0..0x20000
            mh_off = 0x410
            kc_size = 0x20000
            buf = bytearray(mh_off + kc_size + 0x4000)
            # mach_header_64: magic, cputype, cpusubtype, filetype=12(MH_FILESET), ncmds=1, sizeofcmds=72, flags=0, reserved=0
            struct.pack_into("<IIIIIIII", buf, mh_off, 0xFEEDFACF, 0x0100000C, 0, 12, 1, 72, 0, 0)
            # LC_SEGMENT_64 (0x19), cmdsize=72, segname[16], vmaddr(Q), vmsize(Q), fileoff(Q)=0, filesize(Q)=kc_size
            struct.pack_into("<II", buf, mh_off + 32, 0x19, 72)
            struct.pack_into("<QQ", buf, mh_off + 32 + 40, 0, kc_size)
            # Write boot-args and required markers inside the MH_FILESET payload
            payload = bytearray(base_head.encode("ascii") + b"\x00")
            for m in base_markers:
                payload.extend(m.encode("ascii") + b"\x00")
            payload.extend(kc_extra)
            buf[mh_off + 0x200 : mh_off + 0x200 + len(payload)] = payload
            # Write trailing NOTICE.md prose AFTER mh_off + kc_size (simulating appended project.img)
            trail_off = mh_off + kc_size + 0x100
            buf[trail_off : trail_off + len(trailing_notice)] = trailing_notice
            with path.open("wb") as f:
                f.write(buf)
                f.truncate(80 * 1024 * 1024)
            return path

        with tempfile.TemporaryDirectory(prefix="elden-ota-mh-") as td:
            tdir = Path(td)
            # Case A: Clean MH_FILESET + trailing project.img NOTICE mentioning sc820cs/SmartSens -> MUST PASS
            ok_mh = make_mh_boot(tdir / "ok_mh.bin", b"", b"Upstream NOTICE.md: sc820cs.c SmartSensTables.h\x00")
            r_ok = self._run_verify(ok_mh)
            self.assertEqual(r_ok.returncode, 0, f"Trailing project.img prose should be ignored: {r_ok.stdout}\n{r_ok.stderr}")

            # Case B: Banned sc820cs leaked INSIDE MH_FILESET -> MUST FAIL
            bad_mh = make_mh_boot(tdir / "bad_mh.bin", b"sc820cs_init\x00", b"")
            r_bad = self._run_verify(bad_mh)
            self.assertNotEqual(r_bad.returncode, 0, "SmartSens inside MH_FILESET must be blocked!")
            self.assertIn("sc820cs", r_bad.stderr)


if __name__ == "__main__":
    unittest.main()
