#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for elden_config.toml, verify_release.py safety gates, and repo compliance."""
from __future__ import annotations

import copy
import importlib.util
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
CONFIG_PATH = REPO_ROOT / "config/elden_config.toml"
VERIFY_PATH = REPO_ROOT / "scripts/verify_release.py"

spec = importlib.util.spec_from_file_location("verify_release", VERIFY_PATH)
assert spec and spec.loader
vr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vr)


def build_synthetic_boot_bin(
    cfg: dict,
    profile_name: str = "gpu_touch_wifi_usb_safe",
    *,
    extra_blobs: list[bytes] | None = None,
    boot_args_override: str | None = None,
) -> bytes:
    prof = cfg["profiles"][profile_name]
    fw = cfg["firmware"]
    parts: list[bytes] = [b"\x00" * 64]

    for bid in prof["required_bundle_ids"]:
        parts.append(bid.encode("ascii") + b"\x00")

    if boot_args_override is not None:
        args_str = boot_args_override
    else:
        args = (
            ["-v"]
            + list(cfg["modules"]["required_boot_args"])
            + list(prof.get("extra_boot_args", []))
            + ["erhai-boot-guard=300"]
        )
        args_str = " ".join(args)
    parts.append(args_str.encode("ascii") + b"\x00")

    if prof.get("require_lenovo_zap"):
        parts.append(bytes.fromhex(fw["zap_mbn_sha256"]))
        parts.append(fw["zap_cert_marker"].encode("ascii") + b"\x00")
    if prof.get("require_touch_fw"):
        parts.append(bytes.fromhex(fw["touch_fw_sha256"]))
        parts.append(fw["touch_fw_name"].encode("ascii") + b"\x00")
    if prof.get("require_lenovo_wifi"):
        for k in (
            "wifi_amss_sha256",
            "wifi_phy_ucode_sha256",
            "wifi_aux_ucode_sha256",
            "wifi_bdwlan_sha256",
            "wifi_regdb_sha256",
            "wifi_qdss_sha256",
        ):
            parts.append(bytes.fromhex(fw[k]))
    if prof.get("require_lenovo_video"):
        parts.append(bytes.fromhex(fw["vpu35_mbn_sha256"]))
        parts.append(fw["vpu35_mbn_name"].encode("ascii") + b"\x00")
    if prof.get("require_elden_aw88461"):
        parts.append(b"EldenAw88461: stereo AW88461\x00")
        parts.append(bytes.fromhex(fw["aw88461_acf_sha256"]))
    if "elden-charge-ctrl=1" in args_str.split():
        parts.append(b"EldenChargeLimit: enabled\x00")
    if "elden-dp=1" in args_str.split():
        parts.append(b"EldenDpFsa4480: started\x00")
    if "elden-haptics=1" in args_str.split():
        parts.append(b"EldenHaptics: dual AW86937\x00")
    if "elden-pen=1" in args_str.split():
        parts.append(b"EldenPen: Lenovo AP501U SPI HID\x00")
    if "elden-cam-probe=1" in args_str.split():
        parts.append(b"EldenCameraC0: WL2868C @0x2f\x00")

    for b in extra_blobs or []:
        parts.append(b)
    return b"".join(parts)


class TestEldenSafetyGates(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cfg = tomllib.loads(CONFIG_PATH.read_text())

    def test_profiles_contain_zero_banned_modules(self) -> None:
        banned = set(self.cfg["modules"]["banned_module_names"])
        for pname, prof in self.cfg["profiles"].items():
            overlap = banned.intersection(prof["modules"])
            self.assertEqual(overlap, set(), f"Profile {pname} contains banned modules: {overlap}")

    def test_all_sha256_pins_are_valid_64_hex(self) -> None:
        for section in ("avb_redlines", "firmware"):
            for key, val in self.cfg[section].items():
                if "sha256" in key:
                    self.assertIsInstance(val, str)
                    self.assertEqual(len(val), 64, f"{section}.{key} length {len(val)} != 64")
                    bytes.fromhex(val)

    def test_qdl_xml_templates_pass(self) -> None:
        errs, progs = vr.check_qdl_xml(REPO_ROOT / "templates/qdl/flash_esp.xml", self.cfg, allow_boot_a=False)
        self.assertEqual(errs, [])
        self.assertEqual([p["label"] for p in progs], ["macos_esp", "macos_nvram"])

        # Full template targets boot_a -> blocked without allow_boot_a, passes with allow_boot_a
        errs_blocked, _ = vr.check_qdl_xml(REPO_ROOT / "templates/qdl/flash_stage2b_full.xml", self.cfg, allow_boot_a=False)
        self.assertTrue(any("boot_a" in e for e in errs_blocked))
        errs_ok, _ = vr.check_qdl_xml(REPO_ROOT / "templates/qdl/flash_stage2b_full.xml", self.cfg, allow_boot_a=True)
        self.assertEqual(errs_ok, [])

    def test_qdl_xml_blocks_protected_lun0_overlap(self) -> None:
        bad_xml = (
            '<?xml version="1.0" ?><data>'
            '<program SECTOR_SIZE_IN_BYTES="4096" file_sector_offset="0" filename="x.img" '
            'label="macos_esp" num_partition_sectors="10" physical_partition_number="0" start_sector="100"/>'
            "</data>"
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "bad.xml"
            p.write_text(bad_xml)
            errs, _ = vr.check_qdl_xml(p, self.cfg)
            self.assertTrue(any("REDLINE VIOLATION" in e for e in errs))

    def test_synthetic_boot_bin_passes_gate(self) -> None:
        blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_safe")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, warns, info = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_safe")
            self.assertEqual(errs, [], f"Unexpected errors: {errs}")
            self.assertEqual(warns, [], f"Unexpected warnings: {warns}")
            self.assertGreater(len(info["drivers"]), 5)

    def test_blocks_banned_hardware_hazard_module(self) -> None:
        blob = build_synthetic_boot_bin(
            self.cfg, "gpu_touch_wifi_usb_safe", extra_blobs=[b"org.erhai.driver.ErhaiPump\x00"]
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_safe")
            self.assertTrue(any("BANNED module" in e for e in errs))

    def test_blocks_builtin_zero_with_touch(self) -> None:
        args = (
            "-v sheng-smp=1 pstore-console=0xc2000000 pstore-console-size=0x200000 "
            "native-ufs-root=1 native-gop-display-builtin=0 sm8750-rtc=1 sm8750-rtc-sdam-offset=0xb0 "
            "erhai-boot-guard=300 erhai-boot-guard-exec=WindowServer erhai-reset-to=normal "
            + " ".join(self.cfg["profiles"]["gpu_touch_wifi_usb_safe"]["extra_boot_args"])
        )
        blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_safe", boot_args_override=args)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_safe")
            self.assertTrue(any("native-gop-display-builtin=0" in e for e in errs))

    def test_blocks_usb_repeater_bit1(self) -> None:
        extra = [
            "sm8750-usb-cold-steps=0x17" if t.startswith("sm8750-usb-cold-steps=") else t
            for t in self.cfg["profiles"]["gpu_touch_wifi_usb_safe"]["extra_boot_args"]
        ]
        args = (
            "-v "
            + " ".join(self.cfg["modules"]["required_boot_args"])
            + " "
            + " ".join(extra)
            + " erhai-boot-guard=300"
        )
        blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_safe", boot_args_override=args)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_safe")
            self.assertTrue(any("kStepRepeater" in e for e in errs))

    def test_blocks_leaked_oneplus_firmware(self) -> None:
        oplus_amss = bytes.fromhex(self.cfg["firmware"]["oplus_amss_sha256_banned"])
        blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_safe", extra_blobs=[oplus_amss])
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_safe")
            self.assertTrue(any("BANNED OnePlus Wi-Fi" in e for e in errs))

    def test_repo_contains_no_forbidden_binaries(self) -> None:
        forbidden_exts = {".img", ".sparse", ".dmg", ".bin", ".mbn", ".elf", ".fw", ".fat", ".pem", ".key"}
        for path in REPO_ROOT.rglob("*"):
            if ".git" in path.parts or not path.is_file():
                continue
            # Upstream v0.15.0 (c5dee36) ships its licensed vendor firmware under
            # firmware/vendor/erhai/ (each file paired with a .license).  This
            # gate only owns the elden patch tree; the upstream vendor files are
            # not ours and must not be flagged.
            rel = path.relative_to(REPO_ROOT).as_posix()
            if rel.startswith("firmware/vendor/erhai/") and path.with_name(path.name + ".license").is_file():
                continue
            self.assertNotIn(
                path.suffix.lower(),
                forbidden_exts,
                f"Forbidden binary file present in repository: {path.relative_to(REPO_ROOT)}",
            )

    def test_p3_safe_profile_passes_gate(self) -> None:
        blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_p3_safe")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, info = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_p3_safe")
            self.assertEqual(errs, [], f"Unexpected P3 errors: {errs}")
            self.assertIn("org.erhai.driver.ErhaiPower", info["drivers"])
            self.assertIn("org.erhai.driver.ErhaiButtons", info["drivers"])

    def test_pa_safe_and_pa_land_safe_profiles_pass_gate(self) -> None:
        for pname in ("gpu_touch_wifi_usb_pa_safe", "gpu_touch_wifi_usb_pa_land_safe"):
            blob = build_synthetic_boot_bin(self.cfg, pname)
            with tempfile.TemporaryDirectory() as td:
                p = Path(td) / "BOOT.BIN"
                p.write_bytes(blob)
                errs, _, info = vr.check_boot_bin(p, self.cfg, pname)
                self.assertEqual(errs, [], f"Unexpected errors for {pname}: {errs}")
                self.assertIn("org.erhai.driver.Sm8750Bluetooth", info["drivers"])
                self.assertIn("org.erhai.driver.Backlight", info["drivers"])

    def test_blocks_unpaired_native_display_or_touch_fixed_rotate(self) -> None:
        """Pitfall #15: native-gop-display-rotate=90 and erhai-touch-fixed-rotate=90 must be paired in lockstep."""
        base_args = (
            ["-v"]
            + list(self.cfg["modules"]["required_boot_args"])
            + list(self.cfg["profiles"]["gpu_touch_wifi_usb_pa_safe"]["extra_boot_args"])
            + ["erhai-boot-guard=300"]
        )
        for lone_arg in ("native-gop-display-rotate=90", "erhai-touch-fixed-rotate=90"):
            blob = build_synthetic_boot_bin(
                self.cfg,
                "gpu_touch_wifi_usb_pa_safe",
                boot_args_override=" ".join(base_args + [lone_arg]),
            )
            with tempfile.TemporaryDirectory() as td:
                p = Path(td) / "BOOT.BIN"
                p.write_bytes(blob)
                errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_pa_safe")
                self.assertTrue(
                    any("paired in lockstep" in e for e in errs),
                    f"Expected lockstep error for unpaired {lone_arg}, got: {errs}",
                )

    def test_blocks_unsupported_rotate_boot_arg_values(self) -> None:
        base_args = (
            ["-v"]
            + list(self.cfg["modules"]["required_boot_args"])
            + list(self.cfg["profiles"]["gpu_touch_wifi_usb_pa_safe"]["extra_boot_args"])
            + ["erhai-boot-guard=300", "native-gop-display-rotate=180", "erhai-touch-fixed-rotate=180"]
        )
        blob = build_synthetic_boot_bin(
            self.cfg,
            "gpu_touch_wifi_usb_pa_safe",
            boot_args_override=" ".join(base_args),
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_pa_safe")
            self.assertTrue(any("unsupported native-gop-display-rotate=180" in e for e in errs))
            self.assertTrue(any("unsupported erhai-touch-fixed-rotate=180" in e for e in errs))

    def test_adt_split_boot_args_merging(self) -> None:
        # Simulate boot-build-kc.py splitting boot-args > 896 B into CommandLine + ADT /chosen/erhai-boot-args
        prof = self.cfg["profiles"]["gpu_touch_wifi_usb_p3_safe"]
        all_args = (
            ["-v"]
            + list(self.cfg["modules"]["required_boot_args"])
            + list(prof["extra_boot_args"])
            + ["erhai-boot-guard=300"]
        )
        head_str = " ".join(all_args[:-3])
        tail_str = " ".join(all_args[-3:]) + "\x00"
        adt_prop = (
            b"erhai-boot-args"
            + b"\x00" * (32 - len("erhai-boot-args"))
            + len(tail_str).to_bytes(4, "little")
            + tail_str.encode("ascii")
        )
        blob = build_synthetic_boot_bin(
            self.cfg,
            "gpu_touch_wifi_usb_p3_safe",
            boot_args_override=head_str,
            extra_blobs=[adt_prop],
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, info = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_p3_safe")
            self.assertEqual(errs, [], f"ADT split boot-args failed: {errs}")
            self.assertIn("erhai-boot-guard=300", info["boot_args"])


class TestEldenPatchRegressionInvariants(unittest.TestCase):
    """Static regression tests encoding real-hardware pitfalls so they can never silently recur."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.cfg = tomllib.loads(CONFIG_PATH.read_text())
        cls.patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")

    def _file_section(self, rel_path: str) -> str:
        marker = f"diff --git a/{rel_path} b/{rel_path}\n"
        idx = self.patch_text.find(marker)
        self.assertNotEqual(idx, -1, f"Missing expected patch section for {rel_path}")
        nxt = self.patch_text.find("\ndiff --git ", idx + len(marker))
        return self.patch_text[idx:] if nxt == -1 else self.patch_text[idx:nxt]

    def test_nt36536_never_double_rotates_finger_touch(self) -> None:
        """Pitfall: macOS BackBoard already rotates native direct-touch via displayUUID.
        Calling pat_rotate() in ErhaiTouchHID::processContacts() causes a 180-deg double rotation!"""
        sec = self._file_section("drivers/board/erhai/touch/Nt36536.cpp")
        added_lines = [l[1:] for l in sec.splitlines() if l.startswith("+") and not l.startswith("+++")]
        code_added = [l for l in added_lines if not l.lstrip().startswith("//")]
        for bad in ("pat_rotate(", "pat_latch("):
            offending = [l for l in code_added if bad in l]
            self.assertEqual(
                offending,
                [],
                f"Nt36536.cpp must NOT call {bad} on finger contacts (BackBoard rotates via displayUUID): {offending}",
            )
        self.assertTrue(
            any("nativeUpdate(nativeRouter, nc, outCount, width, height, no)" in l for l in code_added),
            "Nt36536.cpp must pass (width, height) directly to nativeUpdate() for elden portrait panel",
        )

    def test_gop_shot_dimensions_match_elden_panel(self) -> None:
        """Pitfall: Hardcoded OnePlus 3392x2400 dimensions in GopShot.h cause ENXIO ('no readable scanout')."""
        w = self.cfg["device"]["display_width"]
        h = self.cfg["device"]["display_height"]
        sec = self._file_section("userland/gop-shot/GopShot.h")
        self.assertIn(f"+#define GOP_SHOT_WIDTH {w}u", sec)
        self.assertIn(f"+#define GOP_SHOT_HEIGHT {h}u", sec)
        ng = self._file_section("drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp")
        self.assertIn("+    if (result != kIOReturnSuccess)", ng)

    def test_erhai_power_readonly_guards_present(self) -> None:
        """Pitfall: Unmodified ErhaiPower writes OPLUS charger/pump properties and crashes/risks elden PMIC."""
        pwr = self._file_section("drivers/soc/power/ErhaiPower.cpp")
        bat = self._file_section("drivers/soc/power/protocol/BatteryBattmgr.c")
        self.assertIn("ELDEN_POWER_READONLY", pwr)
        self.assertIn("ELDEN_POWER_READONLY", bat)

    def test_policy_screen_off_wakes_with_sleep_disabled(self) -> None:
        """Pitfall: Checking !in.sleepOn before in.screen == Screen::off disables power-key display wake."""
        pol = self._file_section("drivers/common/policy/Sm8750Policy/Policy.h")
        idx_off = pol.find("if (in.screen == Screen::off)")
        idx_sleep_added = pol.find("+    if (!in.sleepOn)")
        self.assertNotEqual(idx_off, -1, "Policy.h hunk missing Screen::off branch")
        self.assertNotEqual(idx_sleep_added, -1, "Policy.h must move !in.sleepOn below Screen::off")
        self.assertLess(idx_off, idx_sleep_added, "Screen::off must precede !in.sleepOn")

    def test_board_toml_adsp_size_and_swapped_buttons(self) -> None:
        """Pitfall: OnePlus ADSP 0x05080000 overflows elden adspslpi_region (0x03a80000); Vol+/Vol- are swapped."""
        bt = self._file_section("boards/erhai/board.toml")
        self.assertIn("+image_size = 0x03a80000", bt)
        self.assertIn("+pon_vol_down_bit = 0x40", bt)
        self.assertIn("+gpio_vol_up_bit = 0x01", bt)

    def test_selfcheck_dbg3_chunks_stay_under_serial_buffer_limit(self) -> None:
        """Pitfall: Single DBG3 lines > ~300 chars get truncated by USB CDC-ACM line buffer."""
        import ast
        src = (REPO_ROOT / "scripts/tablet_selfcheck.py").read_text()
        tree = ast.parse(src)
        found_chunks = False
        seen_keys: set[str] = set()
        for node in ast.walk(tree):
            if isinstance(node, ast.Assign):
                for t in node.targets:
                    if isinstance(t, ast.Name) and t.id == "chunks" and isinstance(node.value, ast.List):
                        found_chunks = True
                        for elt in node.value.elts:
                            if isinstance(elt, ast.Tuple) and len(elt.elts) == 2:
                                key_node, cmd_node = elt.elts
                                if isinstance(key_node, ast.Constant) and isinstance(key_node.value, str):
                                    seen_keys.add(key_node.value)
                                if isinstance(cmd_node, ast.Constant) and isinstance(cmd_node.value, str):
                                    self.assertLess(
                                        len(cmd_node.value),
                                        220,
                                        f"DBG3 chunk too long ({len(cmd_node.value)} chars): {cmd_node.value}",
                                    )
        self.assertTrue(found_chunks, "Expected chunked DBG3 commands in tablet_selfcheck.py")
        for req_key in ("THERM", "BT", "BL", "LOCK", "TOUCH_BB", "RESET", "VKBD", "VPU", "ISC", "SIP"):
            self.assertIn(req_key, seen_keys, f"tablet_selfcheck.py missing live check chunk {req_key}")

    def test_sqe_aqe_pins_match_stock_firmware_header(self) -> None:
        """Catch: elden_config.toml sqe/aqe runtime pins must stay aligned with StockFirmware.h."""
        import re
        sec = self._file_section("drivers/soc/gpu/erhai/StockFirmware.h")
        for fname, key in (("gen80000_sqe.fw", "sqe_fw_sha256"), ("gen80000_aqe.fw", "aqe_fw_sha256")):
            m = re.search(rf'"{fname}",\s*\d+,\s*\{{([^}}]+)\}}', sec)
            self.assertIsNotNone(m, f"Missing {fname} entry in StockFirmware.h hunk")
            hex_str = "".join(f"{int(tok.strip(), 16):02x}" for tok in m.group(1).split(",") if tok.strip())
            self.assertEqual(
                self.cfg["firmware"][key],
                hex_str,
                f"firmware.{key} ({self.cfg['firmware'][key]}) conflicts with StockFirmware.h ({hex_str})",
            )

    def test_esp_fat_gate_matches_and_blocks_stale_boot_bin(self) -> None:
        """Catch: flash_esp.sh must verify esp.fat ::/EFI/DARWIN/BOOT.BIN matches the gated BOOT.BIN."""
        import hashlib, struct

        def make_tiny_fat32(payload: bytes) -> bytes:
            bps = 512
            spc = 1
            rsvd = 1
            nfats = 1
            fat_sz = 1
            # Layout: sector 0 = BPB, sector 1 = FAT, sector 2.. = data (cluster 2=root, 3=EFI, 4=DARWIN, 5..=BOOT.BIN)
            file_clusters = max(1, (len(payload) + bps - 1) // bps)
            total_sectors = rsvd + nfats * fat_sz + 3 + file_clusters
            img = bytearray(total_sectors * bps)
            # BPB
            img[11:17] = struct.pack("<HBHB", bps, spc, rsvd, nfats)
            img[36:40] = struct.pack("<I", fat_sz)
            img[44:48] = struct.pack("<I", 2)  # root cluster = 2
            img[510:512] = b"\x55\xaa"
            # FAT entries
            fat_off = rsvd * bps
            def set_fat(c: int, val: int) -> None:
                img[fat_off + c * 4 : fat_off + c * 4 + 4] = struct.pack("<I", val)
            set_fat(0, 0x0FFFFFF8)
            set_fat(1, 0x0FFFFFFF)
            set_fat(2, 0x0FFFFFFF)
            set_fat(3, 0x0FFFFFFF)
            set_fat(4, 0x0FFFFFFF)
            for i in range(file_clusters):
                c = 5 + i
                set_fat(c, c + 1 if i + 1 < file_clusters else 0x0FFFFFFF)
            # Data area helper
            data_off = (rsvd + nfats * fat_sz) * bps
            def put_dir(clus: int, name83: bytes, attr: int, target_clus: int, size: int) -> None:
                off = data_off + (clus - 2) * bps
                ent = bytearray(32)
                ent[0:11] = name83
                ent[11] = attr
                ent[20:22] = struct.pack("<H", (target_clus >> 16) & 0xFFFF)
                ent[26:28] = struct.pack("<H", target_clus & 0xFFFF)
                ent[28:32] = struct.pack("<I", size)
                img[off : off + 32] = ent
            put_dir(2, b"EFI        ", 0x10, 3, 0)
            put_dir(3, b"DARWIN     ", 0x10, 4, 0)
            put_dir(4, b"BOOT    BIN", 0x20, 5, len(payload))
            img[data_off + (5 - 2) * bps : data_off + (5 - 2) * bps + len(payload)] = payload
            return bytes(img)

        good_payload = b"ELDEN_BOOT_BIN_PAYLOAD_V1" * 40
        stale_payload = b"STALE_BOOT_BIN_PAYLOAD_V0" * 40
        with tempfile.TemporaryDirectory() as td:
            boot_p = Path(td) / "BOOT.BIN"
            esp_p = Path(td) / "esp.fat"
            boot_p.write_bytes(good_payload)
            good_sha = hashlib.sha256(good_payload).hexdigest()

            esp_p.write_bytes(make_tiny_fat32(good_payload))
            errs, meta = vr.check_esp_fat_boot_bin(esp_p, boot_p, good_sha)
            self.assertEqual(errs, [], f"Valid esp.fat failed: {errs}")
            self.assertTrue(meta["matches_boot_bin"])

            esp_p.write_bytes(make_tiny_fat32(stale_payload))
            errs_bad, meta_bad = vr.check_esp_fat_boot_bin(esp_p, boot_p, good_sha)
            self.assertTrue(any("STALE ESP FAT MISMATCH" in e for e in errs_bad))
            self.assertFalse(meta_bad["matches_boot_bin"])

    def test_flash_and_restore_scripts_enforce_esp_fat_and_gpt_support(self) -> None:
        flash_src = (REPO_ROOT / "scripts/flash_esp.sh").read_text()
        self.assertIn("--esp-fat", flash_src, "flash_esp.sh must pass --esp-fat to verify_release.py")
        restore_src = (REPO_ROOT / "scripts/restore_android_boot.sh").read_text()
        self.assertIn("--restore-gpt", restore_src, "restore_android_boot.sh must support --restore-gpt")
        self.assertIn("EFI PART", restore_src, "restore_android_boot.sh must validate EFI PART signature")

    def test_thermal_guard_blocks_erhai_118c_and_accepts_elden_85c(self) -> None:
        """Pitfall #13: 8.8-inch elden inheriting 13.2-inch erhai cpuPassive=118C triggers silent HW over-temp reset."""
        erhai_bad = (
            "constexpr Trip tsensHot{120000, 5000}, cpuPassive{118000, 8000}, gpuPassive{105000, 5000};\n"
            "constexpr Trip xoPassive0{88000, 8000}, xoPassive1{90000, 10000}, xoHot{100000, 0};\n"
        )
        errs_bad = vr.check_thermal_board_source(erhai_bad)
        self.assertTrue(any("cpuPassive=118000" in e for e in errs_bad), f"Must reject 118C cpuPassive: {errs_bad}")
        self.assertTrue(any("xoPassive0=88000" in e for e in errs_bad), f"Must reject 88C xoPassive0: {errs_bad}")

        elden_good_diff = (
            "-constexpr Trip tsensHot{120000, 5000}, cpuPassive{118000, 8000}, gpuPassive{105000, 5000};\n"
            "-constexpr Trip xoPassive0{88000, 8000}, xoPassive1{90000, 10000}, xoHot{100000, 0};\n"
            "+constexpr Trip tsensHot{120000, 5000}, cpuPassive{85000, 5000}, gpuPassive{85000, 5000};\n"
            "+constexpr Trip xoPassive0{52000, 4000}, xoPassive1{56000, 4000}, xoHot{100000, 0};\n"
        )
        self.assertEqual(vr.check_thermal_board_source(elden_good_diff), [])

    def test_compose_band_zero_alloc_guard_blocks_per_frame_194kb_iomalloc(self) -> None:
        """Pitfall #14: Per-frame IOMalloc(lineBytes * 16 / lineAlloc) triggers kernel_map lock & TLB shootdowns."""
        bad_diff = (
            "+    const uint64_t lineAlloc = fRotate90 ? (lineBytes * 16) : lineBytes;\n"
            "+    uint32_t *line = static_cast<uint32_t *>(IOMalloc(lineAlloc));\n"
        )
        errs_bad = vr.check_compose_band_zero_alloc(bad_diff)
        self.assertTrue(any("DISPLAY ALLOC REDLINE" in e for e in errs_bad), f"Must catch per-frame IOMalloc(lineAlloc): {errs_bad}")

        good_diff = (
            "-    const uint64_t lineAlloc = fRotate90 ? (lineBytes * 16) : lineBytes;\n"
            "-    uint32_t *line = static_cast<uint32_t *>(IOMalloc(lineAlloc));\n"
            "+    uint32_t *line = fWorkerRotateScratch[workerIndex];\n"
        )
        self.assertEqual(vr.check_compose_band_zero_alloc(good_diff), [])

    def test_bt_vsc_and_ibs_guard_enforces_all_6_vscs_and_capture_peri(self) -> None:
        """Pitfall #18: WCN7861 needs all 6 _BCM_ByteStreamEventParser VSCs and live capturePeri=true."""
        good_patch = (
            "diff --git a/drivers/soc/bluetooth/ErhaiBtHciShim.h b/drivers/soc/bluetooth/ErhaiBtHciShim.h\n"
            "+    case 0xfce2u:\n+    case 0xfc4du:\n+    case 0xfd1bu:\n"
            "+    case 0xfd21u:\n+    case 0xfe07u:\n+    case 0xfe64u:\n"
            "\ndiff --git a/drivers/soc/bluetooth/Sm8750Bluetooth.cpp b/drivers/soc/bluetooth/Sm8750Bluetooth.cpp\n"
            "+    gB.port.capturePeri = true;\n"
        )
        self.assertEqual(vr.check_bt_vsc_and_ibs_patch(good_patch), [])

        missing_vsc_patch = good_patch.replace("0xfce2u", "0x0000u")
        self.assertTrue(any("0xfce2" in e for e in vr.check_bt_vsc_and_ibs_patch(missing_vsc_patch)))

        missing_ibs_patch = good_patch.replace("capturePeri = true", "capturePeri = false")
        self.assertTrue(any("capturePeri = true" in e for e in vr.check_bt_vsc_and_ibs_patch(missing_ibs_patch)))

    def test_aw99706_backlight_guard_enforces_whitelist_clamp_and_inspect(self) -> None:
        """Pitfall #17: AW99706 must enforce writable register whitelist, awake min clamp, and clear-on-read inspect."""
        good_patch = (
            "diff --git a/drivers/board/erhai/backlight/Backlight.cpp b/drivers/board/erhai/backlight/Backlight.cpp\n"
            "+        if (!erhaibacklight::aw99706WritableReg(reg)) return false;\n"
            "+    else if (value == 0) code = kPanel[kMinLevel].code;\n"
            "\ndiff --git a/drivers/board/erhai/backlight/BacklightLogic.h b/drivers/board/erhai/backlight/BacklightLogic.h\n"
            "+inline bool inspectAw99706(Io &io, Aw99706State &s)\n"
        )
        self.assertEqual(vr.check_aw99706_patch(good_patch), [])

        bad_patch = good_patch.replace("kPanel[kMinLevel].code", "0")
        self.assertTrue(any("minimum clamp" in e for e in vr.check_aw99706_patch(bad_patch)))

    def test_wifi_link_cookie_guard_blocks_raw_cookie_pointer_math(self) -> None:
        """Pitfall #22: WCN7861 paged link cookies (>= 0x80000) must go through decodeLinkCookie(), never raw dp.linkVa + cookie*128."""
        bad_wifi = (
            "+  const uint32_t page = cookie >> 9;\n"
            "+  if (page < 0x400u) return false;\n"
            "   return dp.linkVa + uint64_t(cookieOf(p)) * kDpLinkDescBytes + kDpLinkNextAt;\n"
            "   const uint32_t index = curHi >> 12;\n"
        )
        errs = vr.check_wifi_link_cookie_patch(bad_wifi)
        self.assertTrue(any("countOwnedLinkChain" in e for e in errs), f"Must block raw cookieOf() linkVa math: {errs}")
        self.assertTrue(any("curHi >> 12" in e for e in errs), f"Must block raw curHi >> 12 linkVa math: {errs}")

        good_wifi = (
            "+inline bool decodeLinkCookie(uint32_t cookie, uint32_t linkDescs, uint32_t &indexOut)\n"
            "+  if (page < 0x400u) return false;\n"
            "-  return dp.linkVa + uint64_t(cookieOf(p)) * kDpLinkDescBytes + kDpLinkNextAt;\n"
            "+  if (!decodeLinkCookie(cookieOf(p), dp.linkDescs, index)) return nullptr;\n"
            "+  return dp.linkVa + uint64_t(index) * kDpLinkDescBytes + kDpLinkNextAt;\n"
            "-  const uint32_t index = curHi >> 12;\n"
            "+  if (!decodeLinkCookie(curHi >> 12, dp.linkDescs, index)) break;\n"
        )
        self.assertEqual(vr.check_wifi_link_cookie_patch(good_wifi), [])

    def test_blocks_dpu_flip_combined_with_rotate90_and_wcd9390_port_events(self) -> None:
        """Stage 4 N3 & N5 negative tests: block flip+rotate90 garbled scanout and WCD9390 port-events."""
        req = " ".join(["-v"] + list(self.cfg["modules"]["required_boot_args"]) + list(self.cfg["profiles"]["gpu_touch_safe"]["extra_boot_args"]) + ["erhai-boot-guard=300"])
        # N3: flip=1 + rotate=90 MUST be rejected
        args_bad_flip = req + " native-gop-display-rotate=90 erhai-touch-fixed-rotate=90 native-gop-display-flip=1"
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "bad_flip.bin"
            p.write_bytes(build_synthetic_boot_bin(self.cfg, "gpu_touch_safe", boot_args_override=args_bad_flip))
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_safe")
            self.assertTrue(any("native-gop-display-flip=1" in e for e in errs), f"Must block flip+rotate90: {errs}")

            # N5: erhai-port-events=1 MUST be rejected (no WCD9390 on elden)
            args_bad_pe = req + " erhai-port-events=1"
            p2 = Path(td) / "bad_pe.bin"
            p2.write_bytes(build_synthetic_boot_bin(self.cfg, "gpu_touch_safe", boot_args_override=args_bad_pe))
            errs2, _, _ = vr.check_boot_bin(p2, self.cfg, "gpu_touch_safe")
            self.assertTrue(any("erhai-port-events=1" in e for e in errs2), f"Must block erhai-port-events=1: {errs2}")

    def test_blocks_sm8750_video_firmware_load_without_lenovo_vpu35_pin(self) -> None:
        """Stage 4 N4 negative test: allow read-only sm8750-video=1, block sm8750-video>=3 without vpu35 pin."""
        base = " ".join(["-v"] + list(self.cfg["modules"]["required_boot_args"]) + list(self.cfg["profiles"]["gpu_touch_safe"]["extra_boot_args"]) + ["erhai-boot-guard=300"])
        with tempfile.TemporaryDirectory() as td:
            p_ro = Path(td) / "video_ro.bin"
            p_ro.write_bytes(build_synthetic_boot_bin(self.cfg, "gpu_touch_safe", boot_args_override=base + " sm8750-video=1 sm8750-dpu=1"))
            errs_ro, _, _ = vr.check_boot_bin(p_ro, self.cfg, "gpu_touch_safe")
            self.assertEqual(errs_ro, [], f"Read-only sm8750-video=1 sm8750-dpu=1 must pass: {errs_ro}")

            # Missing pin in config must block sm8750-video>=3
            cfg_no_pin = copy.deepcopy(self.cfg)
            cfg_no_pin["firmware"].pop("vpu35_mbn_sha256", None)
            p_fw = Path(td) / "video_fw.bin"
            p_fw.write_bytes(build_synthetic_boot_bin(cfg_no_pin, "gpu_touch_safe", boot_args_override=base + " sm8750-video=3"))
            errs_fw, _, _ = vr.check_boot_bin(p_fw, cfg_no_pin, "gpu_touch_safe")
            self.assertTrue(any("vpu35_mbn_sha256" in e for e in errs_fw), f"Must block sm8750-video=3 without pin: {errs_fw}")

            # With Lenovo pin configured: leaked OnePlus vpu35 digest must be blocked; Lenovo digest+path passes
            cfg_pin = copy.deepcopy(self.cfg)
            lenovo_vpu = "a4ffc2ce4d35e0a7d3af8a5047a240ea2e00631dc933decc92037df14ecd1d3e"
            oplus_vpu = "4fbe0a9709449bbb714a20acad9503b5e4e8feff51e0b76988370d1e753f9c65"
            cfg_pin["firmware"]["vpu35_mbn_sha256"] = lenovo_vpu
            cfg_pin["firmware"]["vpu35_mbn_name"] = "Sm8750Video-elden/vpu35_4v.mbn"
            cfg_pin["firmware"]["oplus_vpu35_sha256_banned"] = oplus_vpu
            raw_v6 = build_synthetic_boot_bin(cfg_pin, "gpu_touch_safe", boot_args_override=base + " sm8750-video=6 sm8750-video-vt=1")

            p_oplus = Path(td) / "video_oplus.bin"
            p_oplus.write_bytes(raw_v6 + bytes.fromhex(oplus_vpu))
            errs_oplus, _, _ = vr.check_boot_bin(p_oplus, cfg_pin, "gpu_touch_safe")
            self.assertTrue(any("BANNED OnePlus vpu35_4v.mbn" in e for e in errs_oplus), f"Must block OnePlus vpu35: {errs_oplus}")

            p_lenovo = Path(td) / "video_lenovo.bin"
            p_lenovo.write_bytes(raw_v6 + bytes.fromhex(lenovo_vpu) + b"\x00Sm8750Video-elden/vpu35_4v.mbn\x00")
            errs_lenovo, _, _ = vr.check_boot_bin(p_lenovo, cfg_pin, "gpu_touch_safe")
            self.assertEqual(errs_lenovo, [], f"Valid Lenovo vpu35 pin+path must pass: {errs_lenovo}")

    def test_strict_compose_band_zero_alloc_catches_scratch_and_overlay_iomalloc(self) -> None:
        """Stage 4 N2 negative test: catch 24 KB scratchBytes and 12 KB overlayScratch per-frame IOMalloc."""
        bad_src = (
            "void NativeGopDisplay::composeBand(int a) {\n"
            "    uint8_t *scratch = static_cast<uint8_t *>(IOMalloc(scratchBytes));\n"
            "    uint32_t *overlayScratch = static_cast<uint32_t *>(IOMalloc(uint64_t(fVideo.v_width) * 4));\n"
            "}\n"
        )
        errs = vr.check_compose_band_strict_zero_alloc(bad_src)
        self.assertEqual(len(errs), 2, f"Must catch BOTH scratchBytes and overlayScratch IOMalloc: {errs}")

        good_src = (
            "void NativeGopDisplay::composeBand(int a) {\n"
            "    uint8_t *scratch = preallocScratch;\n"
            "    uint32_t *overlayScratch = preallocOverlay;\n"
            "}\n"
        )
        self.assertEqual(vr.check_compose_band_strict_zero_alloc(good_src), [])

    def test_aw99706_apply_clear_on_read_enforces_reread_and_persistent_fault_abort(self) -> None:
        """Stage 4 N1 negative test: require single clear-on-read re-read AND persistent -5 abort before write."""
        old_no_reread = (
            "inline bool applyAw99706(Io &io, unsigned code, bool on, Aw99706State &s) {\n"
            "    if (!io.read(0x12u, open) || !io.read(0x13u, shorted) || !io.read(0x10u, flags)) return false;\n"
            "    if (open || shorted || flags) { s.lastError = -5; return false; }\n"
            "    io.write(0x04u, wantHi);\n"
            "}\n"
        )
        errs_old = vr.check_aw99706_apply_clear_on_read(old_no_reread)
        self.assertTrue(any("re-read 0x12/0x13/0x10 once" in e for e in errs_old), f"Must reject missing re-read: {errs_old}")

        unsafe_swallow = (
            "inline bool applyAw99706(Io &io, unsigned code, bool on, Aw99706State &s) {\n"
            "    io.read(0x12u, open); io.read(0x12u, open);\n"
            "    io.write(0x04u, wantHi);\n"
            "}\n"
        )
        errs_swallow = vr.check_aw99706_apply_clear_on_read(unsafe_swallow)
        self.assertTrue(any("lastError = -5" in e for e in errs_swallow), f"Must reject swallowing persistent faults: {errs_swallow}")

        good_apply = (
            "inline bool applyAw99706(Io &io, unsigned code, bool on, Aw99706State &s) {\n"
            "    if (!io.read(0x12u, open) || !io.read(0x13u, shorted) || !io.read(0x10u, flags)) return false;\n"
            "    if (open || shorted || flags) {\n"
            "        if (!io.read(0x12u, open) || !io.read(0x13u, shorted) || !io.read(0x10u, flags)) return false;\n"
            "        if (open || shorted || flags) { s.failed = true; s.lastError = -5; return false; }\n"
            "    }\n"
            "    io.write(0x04u, wantHi);\n"
            "}\n"
        )
        self.assertEqual(vr.check_aw99706_apply_clear_on_read(good_apply), [])

    def test_patch_contains_no_binary_diff_placeholders(self) -> None:
        """Catch: Binary diff placeholder stanzas ('Binary files ... differ') break plain `git apply`."""
        bad_lines = [
            line
            for line in self.patch_text.splitlines()
            if line.startswith("Binary files ") or line.startswith("GIT binary patch")
        ]
        self.assertEqual(
            bad_lines,
            [],
            f"Source patch must be 100% pure text without binary placeholders: {bad_lines}",
        )

    def test_readme_reflects_current_profile_and_has_no_stale_counts(self) -> None:
        """Catch: Keep README reproduction commands and counts aligned with the latest KNOWN_GOOD."""
        reg = tomllib.loads((REPO_ROOT / "config/pitfall_registry.toml").read_text())
        active_profile = reg["meta"]["active_profile"]
        readme = (REPO_ROOT / "README.md").read_text()
        self.assertIn(f"--profile {active_profile}", readme)
        for stale in ("18 轮试验台账", "12 个真机踩坑复盘", "21 项门禁"):
            self.assertNotIn(stale, readme, f"README.md still contains stale count marker: {stale}")

    def test_quiet_graphics_boot_args_pass_gate_and_pack_script_defaults_quiet(self) -> None:
        """Catch: Desktop profiles must default to graphics console (no -v) to avoid 22.1 MiB WC FB scroll stall."""
        quiet_args = (
            " ".join(self.cfg["modules"]["required_boot_args"])
            + " "
            + " ".join(self.cfg["profiles"]["gpu_touch_wifi_usb_s4b3b_safe"]["extra_boot_args"])
            + " erhai-boot-guard=300"
        )
        self.assertNotIn("-v", quiet_args.split())
        blob = build_synthetic_boot_bin(
            self.cfg, "gpu_touch_wifi_usb_s4b3b_safe", boot_args_override=quiet_args
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, info = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b3b_safe")
            self.assertEqual(errs, [], f"Quiet boot-args must pass verify_release: {errs}")
            self.assertNotIn("-v", info["boot_args_tokens"])

        pack_script = (REPO_ROOT / "scripts/builder/elden-pack-boot.sh").read_text()
        self.assertIn("VERBOSE_BOOT=0", pack_script)
        self.assertIn('prof.get("verbose_boot", prof_name == "minimal_9")', pack_script)

    def test_virtual_kbd_hid_and_wls_rx_whitelist_in_patch(self) -> None:
        """Pitfalls #15/#24: enforce Kernel Virtual HID keyboard, short-edge WLS 0x34 RX whitelist & Policy sleep-cancel guard."""
        self.assertEqual(vr.check_virtual_kbd_hid_patch(self.patch_text), [])
        self.assertEqual(vr.check_wls_rx_whitelist_patch(self.patch_text), [])
        self.assertEqual(vr.check_policy_sleep_transition_guard(self.patch_text), [])

        # Negative assertions: dropping WLS 0x34 or VirtualKbdHid MUST fail loudly
        self.assertTrue(vr.check_wls_rx_whitelist_patch(self.patch_text.replace("PBM_OP_WLS_GET", "PBM_OP_REMOVED")))
        self.assertTrue(vr.check_virtual_kbd_hid_patch(self.patch_text.replace("EldenVirtualKbdHID", "RemovedHID")))

    def test_batch3a_and_3b_patch_invariants_present(self) -> None:
        """Pitfalls #23/#24: enforce 84 FPS WC readback skip, 1ms touch reloadOnWake, dual-port UCSI DrainOther & kStepRepeater guard."""
        ng_sec = self._file_section("drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp")
        self.assertIn("const bool sample = full && (!fFirstLitLogged || thumb);", ng_sec)
        wake_sec = self._file_section("drivers/board/erhai/touch/ErhaiTouchWake.h")
        self.assertIn("if (reloadOnWake) forceReload = true;", wake_sec)
        drv_sec = self._file_section("tools/build-support/drivers.py")
        self.assertIn("os.environ.get('ERHAI_BOARD', 'erhai')", drv_sec)
        bh_sec = self._file_section("drivers/soc/usb/host/board-header.py")
        self.assertIn("repeaterCount", bh_sec)
        dwc_sec = self._file_section("drivers/soc/usb/Sm8750Dwc3/Sm8750Dwc3.cpp")
        self.assertIn("cold::kStepRepeater", dwc_sec)
        cc_sec = self._file_section("drivers/soc/power/Sm8750Power/ChargeContract.h")
        self.assertIn("Sm8750ContractDrainOther", cc_sec)
        ep_sec = self._file_section("drivers/soc/power/ErhaiPower.cpp")
        self.assertIn("erhai-ucsi-observe", ep_sec)

    def test_blocks_s2idle_ss3_or_zero_gpu_rails_without_dpu_panel(self) -> None:
        """Pitfall #26 (Batch 4B): block ss3 CXSD/DDR collapse & rails=0 without Sm8750Dpu cold=3, allow with verified cold=3, and block hall/kbd wake bits."""
        base_prefix = " ".join(self.cfg["modules"]["required_boot_args"]) + " "
        good_blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b4b3_safe")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(good_blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b4b3_safe")
            self.assertEqual(errs, [], f"Valid s4b4b3_safe must pass: {errs}")

            # 2. state=3 (ss3) without Sm8750Dpu cold depth=3 MUST fail
            bad_ss3 = build_synthetic_boot_bin(
                self.cfg,
                "gpu_touch_wifi_usb_s4b4b3_safe",
                boot_args_override=base_prefix
                + " ".join(
                    self.cfg["profiles"]["gpu_touch_wifi_usb_s4b4b3_safe"]["extra_boot_args"]
                ).replace("sm8750-sleep-state=2", "sm8750-sleep-state=3")
                + " erhai-boot-guard=300",
            )
            p.write_bytes(bad_ss3)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b4b3_safe")
            self.assertTrue(any("sm8750-sleep-state=3" in e for e in errs), f"Expected ss3 block, got: {errs}")

            # 3. sm8750-gpu-suspend=1 with missing/zero gpu-suspend-rails without cold depth=3 MUST fail
            bad_rails = build_synthetic_boot_bin(
                self.cfg,
                "gpu_touch_wifi_usb_s4b4b3_safe",
                boot_args_override=base_prefix
                + " ".join(
                    t
                    for t in self.cfg["profiles"]["gpu_touch_wifi_usb_s4b4b3_safe"]["extra_boot_args"]
                    if not t.startswith("sm8750-gpu-suspend-rails=")
                )
                + " erhai-boot-guard=300",
            )
            p.write_bytes(bad_rails)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b4b3_safe")
            self.assertTrue(any("sm8750-gpu-suspend-rails=0" in e for e in errs), f"Expected rails=0 block, got: {errs}")

            # 4. Hall lid wake bit 0x2 with sm8750-policy-lid=0 MUST fail
            bad_wake = build_synthetic_boot_bin(
                self.cfg,
                "gpu_touch_wifi_usb_s4b4b3_safe",
                boot_args_override=base_prefix
                + " ".join(
                    self.cfg["profiles"]["gpu_touch_wifi_usb_s4b4b3_safe"]["extra_boot_args"]
                ).replace("sm8750-sleep-wake=0x1", "sm8750-sleep-wake=0x3")
                + " erhai-boot-guard=300",
            )
            p.write_bytes(bad_wake)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b4b3_safe")
            self.assertTrue(any("lid wake" in e for e in errs), f"Expected lid wake block, got: {errs}")

            # 5. state=3 + rails=0 WITH Sm8750Dpu bundle + sm8750-dpu=2 + sm8750-dpu-cold=3 MUST be allowed by the ss3 guard
            ss3_args = (
                base_prefix
                + " ".join(self.cfg["profiles"]["gpu_touch_wifi_usb_s4b4b3_safe"]["extra_boot_args"])
                .replace("sm8750-sleep-state=2", "sm8750-sleep-state=3")
                .replace("sm8750-gpu-suspend-rails=0x140", "sm8750-gpu-suspend-rails=0")
                .replace("sm8750-dpu=1", "sm8750-dpu=2 sm8750-dpu-cold=3")
                + " erhai-boot-guard=300"
            )
            ok_ss3 = build_synthetic_boot_bin(
                self.cfg,
                "gpu_touch_wifi_usb_s4b4b3_safe",
                extra_blobs=[b"org.erhai.driver.Sm8750Dpu\x00"],
                boot_args_override=ss3_args,
            )
            p.write_bytes(ok_ss3)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b4b3_safe")
            self.assertFalse(
                any("FORBIDDEN:" in e for e in errs),
                f"Expected ss3 + rails=0 allowed with Sm8750Dpu + dpu=2 + dpu-cold=3, got: {errs}",
            )

            # 6. Same args WITHOUT org.erhai.driver.Sm8750Dpu bundle MUST still fail
            no_dpu_ss3 = build_synthetic_boot_bin(
                self.cfg,
                "gpu_touch_wifi_usb_s4b4b3_safe",
                boot_args_override=ss3_args,
            )
            p.write_bytes(no_dpu_ss3)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b4b3_safe")
            self.assertTrue(any("sm8750-sleep-state=3" in e for e in errs), f"Expected ss3 block without Sm8750Dpu bundle, got: {errs}")

    def test_dpu_cold_path_and_touch_cold_wake_reload_invariants(self) -> None:
        """Pitfall #27 (Batch 4B-4): enforce portrait DPU 64 MiB slot_bytes, DpuCold retry, elden panel GPIOs, and ErhaiTouch cold-wake FW auto-reload."""
        board_toml = (REPO_ROOT / "boards/elden/board.toml").read_text()
        self.assertIn('model = "CSOT PP8807HB1-1"', board_toml)
        self.assertIn('vddio = "ldob12"', board_toml)
        self.assertIn("vsp_gpio = 72", board_toml)
        self.assertIn("vsn_gpio = 73", board_toml)
        self.assertIn("reset_gpio = 98", board_toml)

        bh_sec = self._file_section("drivers/soc/display/dpu/board-header.py")
        self.assertIn("needed_bytes = max_render_w * max_render_h * 4", bh_sec)
        self.assertIn("if ph > pw:", bh_sec)

        cold_sec = self._file_section("drivers/soc/display/Sm8750Dpu/DpuCold.h")
        self.assertIn("attempt", cold_sec)

        touch_sec = self._file_section("drivers/board/erhai/touch/Nt36536.cpp")
        self.assertIn("dpuColdEnabled", touch_sec)
        self.assertIn("coldWakeReloadPending", touch_sec)
        self.assertIn("kIOMessageSystemHasPoweredOn", touch_sec)

    def test_night_shift_and_165hz_mode_switch_invariants(self) -> None:
        """Batch 5A/5B: enforce 165 Hz same-pclk mode switch + rollback invariants (4-DSPP Night Shift merged in upstream v0.14.1)."""
        sl_sec = self._file_section("drivers/soc/display/Sm8750Dpu/DpuSlices.cpp")
        self.assertIn("startDisplayFollow()", sl_sec)
        self.assertIn("sm8750-dpu-mode", sl_sec)
        self.assertIn("coldSwitchMode", sl_sec)

        cold_sec = self._file_section("drivers/soc/display/Sm8750Dpu/DpuCold.h")
        self.assertIn("samePixelClock", cold_sec)
        self.assertIn("applyModeTiming", cold_sec)
        self.assertIn("restoreModeTiming", cold_sec)

        gop_sec = self._file_section("drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp")
        self.assertIn("sm8750-dpu-mode", gop_sec)

    def test_batch5g_elden_localization_and_power_readonly_invariants(self) -> None:
        """Pitfall #30 (Batch 5G): enforce 16:10 HiDPI, dual USB-C thermistors, ELDEN_POWER_READONLY in compile.py, and Lenovo identity."""
        board_toml = (REPO_ROOT / "boards/elden/board.toml").read_text()
        self.assertIn("native_active = [3040, 1904]", board_toml)
        self.assertIn("usb1-connector", board_toml)
        self.assertIn("usb2-connector", board_toml)
        self.assertIn("reg = 0x747", board_toml)
        self.assertIn("reg = 0x147", board_toml)

        desk_sec = self._file_section("tools/build-support/desktop.py")
        self.assertIn("os.environ.get('ERHAI_BOARD', 'erhai')", desk_sec)
        self.assertIn("org.erhai.osk.plist", desk_sec)
        self.assertIn("org.erhai.status.plist", desk_sec)

        pwr_compile = self._file_section("drivers/soc/power/compile.py")
        self.assertIn("ELDEN_POWER_READONLY=1", pwr_compile)
        self.assertIn("os.environ.get('ERHAI_BOARD') == 'elden'", pwr_compile)

        gop_sec = self._file_section("drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp")
        self.assertIn('"Lenovo Legion Y700 Gen 4"', gop_sec)
        self.assertIn('"LEN"', gop_sec)

        touch_sec = self._file_section("drivers/board/erhai/touch/Nt36536.cpp")
        self.assertIn('"EldenTouchScreen"', touch_sec)

        pv_sec = self._file_section("drivers/soc/power/PowerValues.h")
        self.assertIn('"ELDEN-BATTERY-INTERNAL"', pv_sec)
        cc_sec = self._file_section("drivers/soc/power/ChargeCell.h")
        self.assertIn("capacityMah = 7600", cc_sec)

        prof = self.cfg["profiles"]["gpu_touch_wifi_usb_s4b5g_elden_clean"]
        self.assertNotIn("Sm8750Camera", prof["modules"])
        self.assertNotIn("Sm8750Torch", prof["modules"])

    def test_sensors_elden_json_lst_and_landscape_mount_matrix_invariants(self) -> None:
        """Pitfall #28: enforce ERHAI_BOARD in sensors_driver(), Lenovo json.lst support, and landscape mount_matrix."""
        board_toml = (REPO_ROOT / "boards/elden/board.toml").read_text()
        self.assertIn("mount_matrix = [[0, -1, 0], [1, 0, 0], [0, 0, -1]]", board_toml)
        drv_sec = self._file_section("tools/build-support/drivers.py")
        self.assertIn("os.environ.get('ERHAI_BOARD', 'erhai')", drv_sec)
        sl_sec = self._file_section("drivers/soc/sensors/Sm8750Sensors/SensorsLoad.c")
        self.assertIn("/vendor/etc/sensors/config/json.lst", sl_sec)

    def test_adaptive_refresh_vsync_sync_and_shared_config_invariants(self) -> None:
        """Pitfall #29: enforce lock-free gDpuActiveHz VSync resync and non-atomic sticky /Users/Shared config write."""
        fc_sec = self._file_section("drivers/soc/display/Sm8750Dpu/Sm8750DpuFlipClient.h")
        self.assertIn("activeHzPtr", fc_sec)
        sl_sec = self._file_section("drivers/soc/display/Sm8750Dpu/DpuSlices.cpp")
        self.assertIn("gDpuActiveHz", sl_sec)
        gop_sec = self._file_section("drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp")
        self.assertIn("fPeriodTracker.reset()", gop_sec)
        status_swift = (REPO_ROOT / "tools/EldenStatus/EldenStatus.swift").read_text()
        self.assertIn("/Users/Shared/elden-refresh.json", status_swift)
        self.assertNotIn('write(to: url, options: .atomic)', status_swift)

    def test_v0150_rebased_patch_invariants_and_zero_binaries(self) -> None:
        """Verify split v0.15.0 subsystem patch series is pure-text, non-overlapping, and preserves all elden invariants."""
        pdir = REPO_ROOT / "patches/v0.15.0-elden"
        self.assertTrue(pdir.is_dir(), "Missing split v0.14.1 subsystem patch dir")
        self.assertFalse(
            (REPO_ROOT / "patches/onepluspad-2pro-macos-v0.15.0-elden.patch").exists(),
            "Legacy monolithic patch should not coexist with split patches/v0.15.0-elden/",
        )
        txt = vr.load_elden_patch_text(pdir)
        self.assertNotIn("Binary files ", txt)
        self.assertNotIn("GIT binary patch", txt)
        import importlib.util
        _sp_spec = importlib.util.spec_from_file_location("split_elden_patch", REPO_ROOT / "scripts/split_elden_patch.py")
        assert _sp_spec and _sp_spec.loader
        _sp = importlib.util.module_from_spec(_sp_spec)
        _sp_spec.loader.exec_module(_sp)
        series, combined = _sp.load_series_diffs(pdir)
        self.assertEqual(len(series), 8, f"Expected 8 subsystem patches, got {series}")
        self.assertGreaterEqual(len(combined), 100, "Subsystem series unexpectedly lost files")
        self.assertEqual(vr.check_bt_vsc_and_ibs_patch(txt), [])
        self.assertEqual(vr.check_aw99706_patch(txt), [])
        self.assertEqual(vr.check_aw88461_audio_patch(txt), [])
        self.assertEqual(vr.check_virtual_kbd_hid_patch(txt), [])
        self.assertEqual(vr.check_wls_rx_whitelist_patch(txt), [])
        self.assertEqual(vr.check_policy_sleep_transition_guard(txt), [])
        self.assertEqual(vr.check_thermal_board_source(vr._extract_patch_section(txt, "drivers/soc/thermal/ErhaiThermalBoard.h")), [])
        self.assertEqual(vr.check_wifi_link_cookie_patch(vr._extract_patch_section(txt, "drivers/soc/wifi/Sm8750Wifi/WifiDp.h")), [])
        ng = vr._extract_patch_section(txt, "drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp")
        self.assertEqual(vr.check_compose_band_zero_alloc(ng), [])
        self.assertEqual(vr.check_compose_band_strict_zero_alloc(ng), [])

    def test_elden_unlock_suite_localization_and_safety(self) -> None:
        """Verify EldenUnlock uses TB322FC 1904x3040 geometry, erhai defaults, zero Goodix HID leaks, and ships 1s AuthDB recovery."""
        u_dir = REPO_ROOT / "tools/EldenUnlock"
        for req in (
            "EldenUnlockCore.h",
            "EldenAudioSpinGuard.h",
            "EldenUnlockSystem.h",
            "elden-unlockd.mm",
            "elden-unlock-ctl.mm",
            "org.elden.unlockd.plist",
            "restore_authdb.sh",
            "build_elden_unlock.sh",
            "Plugin/EldenUnlockBridge.h",
            "Plugin/EldenUnlockMechanism.mm",
            "Plugin/EldenPatternGridView.swift",
            "Plugin/EldenPinPadView.swift",
            "Preview/EldenUnlockPreview.mm",
            "tests/test_elden_unlock_core.cpp",
        ):
            self.assertTrue((u_dir / req).is_file(), f"Missing EldenUnlock file: {req}")
        core = (u_dir / "EldenUnlockCore.h").read_text()
        self.assertIn("kEldenPanelShortPx       = 1904u", core)
        self.assertIn("kEldenPanelLongPx        = 3040u", core)
        self.assertIn('kDefaultUser          = "erhai"', core)
        sys_h = (u_dir / "EldenUnlockSystem.h").read_text()
        self.assertNotIn("0x27c6", sys_h)
        self.assertNotIn("0x9969", sys_h)
        self.assertIn("EldenUnlockPlugin:pin", sys_h)

    def test_aw88461_audio_binary_safety_gates(self) -> None:
        """Pitfall #31: Dual AW88461 source + binary gate: blocks AW88261/atten<107, enforces MI2S SD1 & Lenovo ACF."""
        # 0. Source patch carries clean Aw88461 + MI2S SD1 + ELDEN_SAFETY_GUARD_V2 invariants
        self.assertEqual(vr.check_aw88461_audio_patch(self.patch_text), [])

        # 1. Non-AW88461 profile still strictly bans ErhaiAudio
        leaked_audio = build_synthetic_boot_bin(
            self.cfg, "gpu_touch_wifi_usb_s4b5g_elden_clean", extra_blobs=[b"org.erhai.driver.ErhaiAudio\x00"]
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(leaked_audio)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b5g_elden_clean")
            self.assertTrue(any("BANNED module" in e for e in errs))

        # 2. Clean Stage-2 AW88461 profile passes
        clean = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(clean)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertEqual(errs, [], f"Unexpected AW88461 gate errors: {errs}")

        # 3. AW88461 profile blocks leaked OnePlus AW88261 string
        bad_amp = build_synthetic_boot_bin(
            self.cfg, "gpu_touch_wifi_usb_s4b6b_audio", extra_blobs=[b"all six AW88261 identified\x00"]
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(bad_amp)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("AW88261" in e for e in errs))

        # 4. AW88461 profile blocks dangerous hardware attenuation < 107
        extra = [
            "elden-audio-atten=50" if t.startswith("elden-audio-atten=") else t
            for t in self.cfg["profiles"]["gpu_touch_wifi_usb_s4b6b_audio"]["extra_boot_args"]
        ]
        bad_args = " ".join(self.cfg["modules"]["required_boot_args"] + extra + ["erhai-boot-guard=300"])
        bad_atten = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio", boot_args_override=bad_args)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(bad_atten)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("elden-audio-atten=50 < 107" in e for e in errs))

    def test_powerkey_prelock_defer_and_offconsole_invariants(self) -> None:
        """Pitfall #32: Plan A lock-first power-key defer/ack + OFFCONSOLE sync + mid-sleep screenIsLocked guard."""
        for label, ptext in (
            ("v0.14.1", self.patch_text),
        ):
            for marker in (
                "sm8750_policy_sleep_defer",
                "sm8750_policy_sleep_ack",
                "Kind::deferSleep",
                "ackDeferredSleep",
                "kSleepDeferMaxMs",
                "sm8750-policy-power-sleep-pending",
            ):
                self.assertIn(marker, ptext, f"{label} patch missing Sm8750Policy defer marker: {marker}")

        pk = (REPO_ROOT / "scripts/elden_powerkey_sleep.c").read_text()
        for marker in (
            "machdep.sm8750_policy_sleep_defer",
            "machdep.sm8750_policy_sleep_ack",
            "st->havePowerSeq = true;",
            'ack_matches("OFFCONSOLE"',
            "set_kernel_defer_ms(0);",
        ):
            self.assertIn(marker, pk, f"elden_powerkey_sleep.c missing Plan A guard: {marker}")

        es = (REPO_ROOT / "tools/EldenStatus/EldenStatus.swift").read_text()
        for marker in (
            "OFFCONSOLE ",
            "PRELOCK ",
            "sessionDidResignActiveNotification",
            "willSleepNotification",
            "didWakeNotification",
            "guard !isDisplaySleeping, !prelockInFlight, Self.isSessionOnConsole()",
            "showLockingHud()",
        ):
            self.assertIn(marker, es, f"EldenStatus.swift missing Plan A / Pitfall #32 guard: {marker}")
        # Ensure handleScreenIsUnlocked never calls resetAllStateOnSessionReturn / clears pendingLockAfterSleep
        unlock_idx = es.index("func handleScreenIsUnlocked(")
        unlock_body = es[unlock_idx : unlock_idx + 400]
        self.assertNotIn("pendingLockAfterSleep = false", unlock_body)
        self.assertNotIn("resetAllStateOnSessionReturn", unlock_body)

    def test_elden_charge_limit_gate(self) -> None:
        """Track pd_pps_battery_limit: verify elden-charge-ctrl=1 binary gate & safety invariants."""
        # 1. Valid profile with EldenChargeLimit marker passes
        blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertEqual(errs, [], f"Unexpected charge-limit gate errors: {errs}")

        # 2. Missing EldenChargeLimit marker when elden-charge-ctrl=1 is BLOCKED
        stripped = blob.replace(b"EldenChargeLimit: enabled\x00", b"\x00" * 26)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(stripped)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("EldenChargeLimit:" in e for e in errs), f"Expected missing marker error, got: {errs}")

        # 3. Invalid elden-charge-ctrl=2 is BLOCKED
        extra = [
            "elden-charge-ctrl=2" if t == "elden-charge-ctrl=1" else t
            for t in self.cfg["profiles"]["gpu_touch_wifi_usb_s4b6b_audio"]["extra_boot_args"]
        ]
        bad_args = " ".join(self.cfg["modules"]["required_boot_args"] + extra + ["erhai-boot-guard=300"])
        bad_blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio", boot_args_override=bad_args)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(bad_blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("unsupported elden-charge-ctrl=2" in e for e in errs), f"Expected bad value error, got: {errs}")

    def test_elden_wcd939x_mic_board_contract(self) -> None:
        """Track aw88461_speakers_dmic: verify TB322FC WCD939x AMIC1+AMIC4 board contract (no OnePlus ldoi2/AMIC5)."""
        board = tomllib.loads((REPO_ROOT / "boards/elden/board.toml").read_text())
        cap = board["audio"]["capture"]
        self.assertEqual(cap["reset_pin"], 101)
        self.assertEqual(cap["paths"], [[1, 1, 1, 0], [4, 3, 4, 1]])
        self.assertEqual(cap["micbias_mv"], 2000)
        self.assertIn("bobb1", cap["supply_names"])
        self.assertIn("ldob15", cap["supply_names"])
        self.assertNotIn("ldoi2", cap["supply_names"])

    def test_elden_dp0_fsa4480_gate(self) -> None:
        """Track dp_alt_mode_external_display (DP-0): verify erhai-port-events=1 requires elden-dp=1 + EldenDpFsa4480 marker."""
        blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertEqual(errs, [], f"Unexpected DP-0 gate errors: {errs}")

        # Missing EldenDpFsa4480: marker MUST block both elden-dp=1 and erhai-port-events=1
        stripped = blob.replace(b"EldenDpFsa4480: started\x00", b"\x00" * 24)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(stripped)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("EldenDpFsa4480:" in e for e in errs), f"Expected missing DP-0 marker error, got: {errs}")

        # Unsupported elden-dp=2 (write mode not yet verified) MUST be blocked
        extra = [
            "elden-dp=2" if t == "elden-dp=1" else t
            for t in self.cfg["profiles"]["gpu_touch_wifi_usb_s4b6b_audio"]["extra_boot_args"]
        ]
        bad_args = " ".join(self.cfg["modules"]["required_boot_args"] + extra + ["erhai-boot-guard=300"])
        bad_blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio", boot_args_override=bad_args)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(bad_blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("unsupported elden-dp=2" in e for e in errs), f"Expected unsupported elden-dp error, got: {errs}")

    def test_elden_haptics_aw86937_gate(self) -> None:
        """Track haptics_aw86937: verify elden-haptics=1 requires EldenHaptics marker & rejects invalid values."""
        blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertEqual(errs, [], f"Unexpected haptics gate errors: {errs}")

        stripped = blob.replace(b"EldenHaptics: dual AW86937\x00", b"\x00" * 27)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(stripped)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("EldenHaptics:" in e for e in errs), f"Expected missing EldenHaptics marker error, got: {errs}")

        extra = [
            "elden-haptics=2" if t == "elden-haptics=1" else t
            for t in self.cfg["profiles"]["gpu_touch_wifi_usb_s4b6b_audio"]["extra_boot_args"]
        ]
        bad_args = " ".join(self.cfg["modules"]["required_boot_args"] + extra + ["erhai-boot-guard=300"])
        bad_blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio", boot_args_override=bad_args)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(bad_blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("unsupported elden-haptics=2" in e for e in errs), f"Expected unsupported elden-haptics error, got: {errs}")

    def test_elden_pen_ap501u_gate(self) -> None:
        """Track active_stylus_ap501u: verify elden-pen=1 requires EldenPen marker & rejects invalid values."""
        blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertEqual(errs, [], f"Unexpected pen gate errors: {errs}")

        stripped = blob.replace(b"EldenPen: Lenovo AP501U SPI HID\x00", b"\x00" * 32)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(stripped)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("EldenPen:" in e for e in errs), f"Expected missing EldenPen marker error, got: {errs}")

        extra = [
            "elden-pen=2" if t == "elden-pen=1" else t
            for t in self.cfg["profiles"]["gpu_touch_wifi_usb_s4b6b_audio"]["extra_boot_args"]
        ]
        bad_args = " ".join(self.cfg["modules"]["required_boot_args"] + extra + ["erhai-boot-guard=300"])
        bad_blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio", boot_args_override=bad_args)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(bad_blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("unsupported elden-pen=2" in e for e in errs), f"Expected unsupported elden-pen error, got: {errs}")

    def test_elden_camera_c0_wl2868c_gate(self) -> None:
        """Track camera_front_gc08a8 Phase C0: verify elden-cam-probe=1 requires EldenCameraC0 RO marker."""
        blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertEqual(errs, [], f"Unexpected camera C0 gate errors: {errs}")

        stripped = blob.replace(b"EldenCameraC0: WL2868C @0x2f\x00", b"\x00" * 29)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(stripped)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("EldenCameraC0:" in e for e in errs), f"Expected missing EldenCameraC0 marker error, got: {errs}")

        extra = [
            "elden-cam-probe=2" if t == "elden-cam-probe=1" else t
            for t in self.cfg["profiles"]["gpu_touch_wifi_usb_s4b6b_audio"]["extra_boot_args"]
        ]
        bad_args = " ".join(self.cfg["modules"]["required_boot_args"] + extra + ["erhai-boot-guard=300"])
        bad_blob = build_synthetic_boot_bin(self.cfg, "gpu_touch_wifi_usb_s4b6b_audio", boot_args_override=bad_args)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(bad_blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("unsupported elden-cam-probe=2" in e for e in errs), f"Expected unsupported elden-cam-probe error, got: {errs}")

    def test_elden_camera_gc08a8_board_contract_and_pin_isolation(self) -> None:
        """Pitfall #33 (CAMERA_GC08A8_SPEC.md): verify TB322FC WL2868C + front GC08A8 board contract & zero pin collision."""
        board = tomllib.loads((REPO_ROOT / "boards/elden/board.toml").read_text())
        cam = board["camera"]
        wl = cam["wl2868c"]
        front = cam["front"]

        # Positive hardware truth checks
        self.assertEqual(cam["shared_i2c_owner"], "ErhaiBacklight")
        self.assertEqual(wl["address"], 0x2F)
        self.assertEqual(wl["chip_id_reg"], 0x00)
        self.assertEqual(wl["chip_id"], 0x82)
        self.assertEqual(wl["ldo_enable_reg"], 0x0E)
        self.assertEqual(wl["sys_enable_bit"], 7)
        self.assertEqual(wl["writable_regs"], [0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0E])
        self.assertEqual(wl["front_dovdd"], [7, 0x09, 37, 1800])
        self.assertEqual(wl["front_dvdd"], [2, 0x04, 99, 1200])
        self.assertEqual(wl["front_avdd"], [3, 0x05, 164, 2800])

        self.assertEqual(front["sensor"], "GC08A8")
        self.assertEqual(front["cci_bus"], 1)
        self.assertEqual(front["cci_master"], 1)
        self.assertEqual(front["cci_gpios"], [117, 118])
        self.assertEqual(front["address"], 0x31)
        self.assertEqual(front["chip_id_reg"], 0x03F0)
        self.assertEqual(front["chip_id"], 0x08A8)
        self.assertEqual(front["reset_gpio"], 7)
        self.assertEqual(front["mclk"], 4)
        self.assertEqual(front["mclk_gpio"], 93)
        self.assertEqual(front["mclk_hz"], 19200000)
        self.assertEqual(front["phy"], 4)
        self.assertEqual(front["lanes"], 4)
        self.assertEqual(front["link_hz"], 336000000)
        self.assertEqual(front["bayer"], "RGGB")
        self.assertEqual(front["rotation_deg"], 270)

        # C-NEG-5: Forbidden OnePlus PMIC sensor rails must stay explicitly listed & never used
        for forbidden_rail in ("ldob4", "ldoi1", "ldob11", "ldob16"):
            self.assertIn(forbidden_rail, cam["forbidden_oplus_rails"])

        # C-NEG-6: Zero GPIO overlap with audio, touch SPI, DP FSA4480, haptics, LCD bias/reset, backlight HWEN
        cam_gpios = set(cam["dedicated_gpios"])
        self.assertTrue({front["reset_gpio"], front["mclk_gpio"], *front["cci_gpios"]}.issubset(cam_gpios))
        other_subsystem_gpios = {
            4, 5, 101,                 # AW88461 SE9 I2C + WCD9395 reset
            48, 49, 50, 51, 162,       # NT36536 touch SPI + IRQ
            52, 53,                    # FSA4480 DP-0 I2C
            56, 57, 95, 99, 119, 127,  # Dual AW86937 haptics I2C + IRQ + reset
            72, 73, 98,                # LCD VSP/VSN bias + panel reset
            88,                        # AW99706 backlight HWEN
        }
        self.assertEqual(cam_gpios.intersection(other_subsystem_gpios), set())

    def test_elden_camera_gc08a8_binary_gates_and_counterexamples(self) -> None:
        """Pitfall #33 negative counterexamples C-NEG-1..4, 7, 8: binary safety gates & WL2868C zero-leak invariants."""
        base_args = (
            ["-v"]
            + list(self.cfg["modules"]["required_boot_args"])
            + list(self.cfg["profiles"]["gpu_touch_wifi_usb_s4b6b_audio"]["extra_boot_args"])
            + ["erhai-boot-guard=300"]
        )

        # Positive case: Sm8750Camera + elden-cam=1 + EldenCameraGC08A8: marker (zero SmartSens) PASSES
        ok_blob = build_synthetic_boot_bin(
            self.cfg,
            "gpu_touch_wifi_usb_s4b6b_audio",
            boot_args_override=" ".join(base_args + ["elden-cam=1"]),
            extra_blobs=[b"org.erhai.driver.Sm8750Camera\x00", b"EldenCameraGC08A8: front csiphy4\x00"],
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(ok_blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertEqual(errs, [], f"Valid GC08A8 camera boot bin failed gate: {errs}")

        # C-NEG-1: Linking Sm8750Camera WITHOUT EldenCameraGC08A8: marker MUST BE BLOCKED
        neg1 = build_synthetic_boot_bin(
            self.cfg,
            "gpu_touch_wifi_usb_s4b6b_audio",
            extra_blobs=[b"org.erhai.driver.Sm8750Camera\x00"],
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(neg1)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("EldenCameraGC08A8:" in e for e in errs), f"C-NEG-1 not blocked: {errs}")

        # C-NEG-2: Leaked OnePlus SmartSens / SC820CS / SC1300CS marker alongside Sm8750Camera MUST BE BLOCKED
        for bad_tok in (b"SC820CS\x00", b"sc1300cs\x00", b"SmartSens\x00"):
            neg2 = build_synthetic_boot_bin(
                self.cfg,
                "gpu_touch_wifi_usb_s4b6b_audio",
                boot_args_override=" ".join(base_args + ["elden-cam=1"]),
                extra_blobs=[b"org.erhai.driver.Sm8750Camera\x00", b"EldenCameraGC08A8: front\x00", bad_tok],
            )
            with tempfile.TemporaryDirectory() as td:
                p = Path(td) / "BOOT.BIN"
                p.write_bytes(neg2)
                errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
                self.assertTrue(any("BANNED OnePlus camera sensor marker" in e for e in errs), f"C-NEG-2 ({bad_tok!r}) not blocked: {errs}")

        # C-NEG-3: elden-cam=1 WITHOUT Sm8750Camera driver MUST BE BLOCKED
        neg3 = build_synthetic_boot_bin(
            self.cfg,
            "gpu_touch_wifi_usb_s4b6b_audio",
            boot_args_override=" ".join(base_args + ["elden-cam=1"]),
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(neg3)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("elden-cam=1 requires org.erhai.driver.Sm8750Camera" in e for e in errs), f"C-NEG-3 not blocked: {errs}")

        # C-NEG-4: Unsupported elden-cam=2 (unverified rear/dual-cam) MUST BE BLOCKED
        neg4 = build_synthetic_boot_bin(
            self.cfg,
            "gpu_touch_wifi_usb_s4b6b_audio",
            boot_args_override=" ".join(base_args + ["elden-cam=2"]),
            extra_blobs=[b"org.erhai.driver.Sm8750Camera\x00", b"EldenCameraGC08A8: front\x00"],
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(neg4)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("unsupported elden-cam=2" in e for e in errs), f"C-NEG-4 not blocked: {errs}")

        # C-NEG-7 & C-NEG-8: WL2868C zero-leak & register-allowlist protocol invariants
        board = tomllib.loads((REPO_ROOT / "boards/elden/board.toml").read_text())
        allowed_wregs = set(board["camera"]["wl2868c"]["writable_regs"])

        def wl2868c_idle_valid(ldo_en: int) -> bool:
            return (ldo_en & 0x7F) == 0

        def wl2868c_state_legal(ldo_en: int) -> bool:
            return not ((ldo_en & 0x7F) != 0 and (ldo_en & 0x80) == 0)

        self.assertTrue(wl2868c_idle_valid(0x80))   # Verified live baseline on c7af8daa
        self.assertTrue(wl2868c_idle_valid(0x00))
        self.assertFalse(wl2868c_idle_valid(0xC6))  # C-NEG-7a: front LDO7/2/3 still on at sleep/idle!
        self.assertFalse(wl2868c_state_legal(0x46)) # C-NEG-7b: SYS_ENABLE=0 with LDO bits active!
        self.assertTrue(wl2868c_state_legal(0xC6))  # Active front stream (SYS_ENABLE=1 + LDO7/2/3)
        self.assertNotIn(0x00, allowed_wregs)       # C-NEG-8: Chip ID reg read-only
        self.assertNotIn(0x01, allowed_wregs)       # C-NEG-8: OCP/discharge reg forbidden
        self.assertNotIn(0x02, allowed_wregs)       # C-NEG-8: Discharge reg forbidden
        self.assertIn(0x0E, allowed_wregs)

    def test_dpu_portrait_hidpi_pack_and_axes_redline(self) -> None:
        """Pitfall #34 guard: builder pack script must derive ELDEN_HIDPI_PORTRAIT and verify_release must block rotate=0 + a+x-y-z."""
        pack_sh = (REPO_ROOT / "scripts/builder/elden-pack-boot.sh").read_text()
        self.assertIn("ELDEN_HIDPI_PORTRAIT", pack_sh)
        self.assertIn("native-gop-display-rotate=90", pack_sh)
        self.assertIn('ELDEN_HIDPI_PORTRAIT="$ELDEN_HIDPI_PORTRAIT"', pack_sh)

        base_args = (
            ["-v"]
            + list(self.cfg["modules"]["required_boot_args"])
            + list(self.cfg["profiles"]["gpu_touch_wifi_usb_s4b6b_dpuflip"]["extra_boot_args"])
            + ["erhai-boot-guard=300"]
        )
        inverted_args = [
            "sm8750-sensors-axes=a+x-y-z" if a.startswith("sm8750-sensors-axes=") else a
            for a in base_args
        ]
        bad_blob = build_synthetic_boot_bin(
            self.cfg,
            "gpu_touch_wifi_usb_s4b6b_dpuflip",
            boot_args_override=" ".join(inverted_args),
            extra_blobs=[b"EldenCameraGC08A8: front\x00"],
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(bad_blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_dpuflip")
            self.assertTrue(any("sm8750-sensors-axes=a+x-y-z" in e for e in errs), f"Inverted a+x-y-z not blocked: {errs}")

    def test_charge_limit_comment_only_boot_arg_is_blocked(self) -> None:
        """Pitfall #36 guard: comment-only elden-charge-ctrl mention or missing 45C thermal hold must fail check_elden_charge_limit_patch."""
        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        self.assertEqual(vr.check_elden_charge_limit_patch(patch_text), [])

        # Counterexample 1: comment mentions elden-charge-ctrl, but active PE_parse_boot_argn call is stripped
        broken_parse = patch_text.replace(
            'PE_parse_boot_argn("elden-charge-ctrl"',
            '// removed parse for elden-charge-ctrl',
        )
        errs1 = vr.check_elden_charge_limit_patch(broken_parse)
        self.assertTrue(
            any('PE_parse_boot_argn("elden-charge-ctrl"' in e for e in errs1),
            f"Comment-only elden-charge-ctrl must be rejected: {errs1}",
        )

        # Counterexample 2: thermal hold hysteresis removed from EldenChargeLimit.h
        broken_therm = patch_text.replace("evaluateThermalHold(", "disabledThermalHold(")
        errs2 = vr.check_elden_charge_limit_patch(broken_therm)
        self.assertTrue(
            any("evaluateThermalHold(" in e for e in errs2),
            f"Missing evaluateThermalHold must be rejected: {errs2}",
        )

    def test_elden_wcd9395_mic_binary_gate_and_patch_invariants(self) -> None:
        """Pitfall #37 guard: elden-audio-mic binary gate + GPIO-101 reset retry + raw PCM peak telemetry."""
        base_args = (
            ["-v"]
            + list(self.cfg["modules"]["required_boot_args"])
            + list(self.cfg["profiles"]["gpu_touch_wifi_usb_s4b6b_audio"]["extra_boot_args"])
            + ["erhai-boot-guard=300"]
        )
        bad_mode_args = [
            "elden-audio-mic=2" if a.startswith("elden-audio-mic=") else a
            for a in base_args
        ]
        if "elden-audio-mic=2" not in bad_mode_args:
            bad_mode_args.append("elden-audio-mic=2")
        bad_mode_blob = build_synthetic_boot_bin(
            self.cfg,
            "gpu_touch_wifi_usb_s4b6b_audio",
            boot_args_override=" ".join(bad_mode_args),
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "BOOT.BIN"
            p.write_bytes(bad_mode_blob)
            errs, _, _ = vr.check_boot_bin(p, self.cfg, "gpu_touch_wifi_usb_s4b6b_audio")
            self.assertTrue(any("unsupported elden-audio-mic=2" in e for e in errs), f"elden-audio-mic=2 not blocked: {errs}")

        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        ch_sec = vr._extract_patch_section(patch_text, "drivers/soc/audio-input/CaptureHardware.cpp")
        self.assertIsNotNone(ch_sec, "Patch missing CaptureHardware.cpp")
        self.assertIn("pulseReset", ch_sec or "")
        self.assertGreaterEqual((ch_sec or "").count("pulseReset();"), 2, "CaptureHardware.cpp must retry GPIO-101 reset on latch")

        cp_sec = vr._extract_patch_section(patch_text, "drivers/soc/audio/CapturePipeline.cpp")
        self.assertIsNotNone(cp_sec, "Patch missing CapturePipeline.cpp")
        for tok in ("CaptureRawPeakCh0", "CaptureRawPeakCh1", "CaptureRawNonZeroFrames"):
            self.assertIn(tok, cp_sec or "", f"CapturePipeline.cpp missing TCC-independent raw PCM telemetry {tok}")

    def test_elden_camera_c1_mclk4_and_egpio_invariants(self) -> None:
        """Pitfall #38 guard: lock SM8750 GC08A8 C1 EGPIO_ENABLE, MXC/MMCX votes, HW_CLK_CTRL bit 20 clear, and SLEEP_CLK."""
        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        ec_sec = vr._extract_patch_section(patch_text, "drivers/soc/camera/EldenCamera.cpp")
        self.assertIsNotNone(ec_sec, "Patch missing drivers/soc/camera/EldenCamera.cpp")
        for tok in (
            "sm8750_mm_votes_update",
            "SM8750_MM_MXC",
            "SM8750_MM_MMCX",
            "if (origCfg & (1u << 11)) c |= (1u << 12);",
            "(1u << 20)",
            "kMclkSleep = 0x40f8u",
        ):
            self.assertIn(tok, ec_sec or "", f"EldenCamera.cpp missing Camera C1 hardware contract: {tok}")

    def test_v0141_opd2415_variant_removed_and_profile_module_closure(self) -> None:
        """Pitfall #39 guard: keep opd2415 bdwlan.elf removed in v0.14.1 patch and enforce profile dependency closure."""
        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        erhai_bt = vr._extract_patch_section(patch_text, "boards/erhai/board.toml")
        self.assertIsNotNone(erhai_bt, "Patch must isolate conflicting opd2415 variant in boards/erhai/board.toml")
        self.assertIn('-path = "opd2415/bdwlan.elf"', erhai_bt or "")

        for pname, prof in self.cfg["profiles"].items():
            mods = set(prof.get("modules", []))
            extra = set(prof.get("extra_boot_args", []))
            if "Sm8750Wifi" in mods:
                self.assertIn("Sm8750WifiEthernet", mods, f"Profile '{pname}' has Sm8750Wifi without Sm8750WifiEthernet")
                self.assertIn("SoftwareAES", mods, f"Profile '{pname}' has Sm8750Wifi without SoftwareAES")
            if "native-gop-display-flip=1" in extra:
                self.assertNotIn("native-gop-display-rotate=90", extra, f"Profile '{pname}' mixes flip=1 with rotate=90")
                self.assertNotIn("sm8750-sensors-axes=a+x-y-z", extra, f"Profile '{pname}' uses inverted portrait axes a+x-y-z")

    def test_touch_fasttx_crc_fallback_and_pen_haptics_invariants(self) -> None:
        """Pitfall #40 guard: ErhaiTouch BulkTxSpiOps CRC-32 fallback, EldenPen range/no-0x7f, and AW86937 7.0V/gain caps."""
        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        nt_sec = vr._extract_patch_section(patch_text, "drivers/board/erhai/touch/Nt36536.cpp") or ""
        for tok in (
            "struct BulkTxSpiOps",
            "pollTrimReady(",
            "uploadAndVerifyCrc(true,",
            "uploadAndVerifyCrc(false,",
            "TouchLastReloadFastTx",
        ):
            self.assertIn(tok, nt_sec, f"Nt36536.cpp missing fast-TX CRC fallback invariant: {tok}")

        pen_sec = vr._extract_patch_section(patch_text, "drivers/board/erhai/touch/EldenPen.h") or ""
        for tok in (
            "kSensorW = 19040",
            "kSensorH = 30400",
            "kPressureMax = 4095",
            "kTiltMax = 60",
            "kFrameReadBytes = 80",
        ):
            self.assertIn(tok, pen_sec, f"EldenPen.h missing AP501U invariant: {tok}")

        hap_sec = vr._extract_patch_section(patch_text, "drivers/board/erhai/input/ErhaiButtons/EldenHaptics.h") or ""
        for tok in (
            "kAddrLeft = 0x5au",
            "kAddrRight = 0x5bu",
            "kExpectedChipId = 0x9370u",
            "kBoost7000mV = 0x09u",
            "kMaxGain = 0x60u",
            "bool standby(uint8_t addr)",
        ):
            self.assertIn(tok, hap_sec, f"EldenHaptics.h missing dual AW86937 safety invariant: {tok}")

    def test_elden_torch_and_sdhc_invariants(self) -> None:
        """Verify TB322FC 2-ch 0x09 500mA rear torch & RO-first edge-latched SDCC2 microSD invariants."""
        bt = tomllib.loads((REPO_ROOT / "boards/elden/board.toml").read_text())
        torch_cfg = bt["adt"]["chosen"]["erhai-torch"]["u64"]
        self.assertEqual(torch_cfg["channel-mask"], 0x09, "TB322FC rear_flash must use led-sources <1 4> mask 0x09")
        self.assertEqual(torch_cfg["max-milliamps"], 500, "TB322FC torch hard cap must stay at 500 mA (250 mA/ch)")

        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        fh = vr._extract_patch_section(patch_text, "drivers/soc/torch/FlashHw.h") or ""
        for tok in ("ERHAI_BOARD_ELDEN", "kSm8750ChannelMask = 0x09", "kSm8750Channels = 2", "kFactoryTorchMaxMa = 500"):
            self.assertIn(tok, fh, f"FlashHw.h missing TB322FC torch invariant: {tok}")
        tc = vr._extract_patch_section(patch_text, "drivers/soc/torch/Sm8750Torch.cpp") or ""
        self.assertIn("kSm8750Channels", tc)
        self.assertIn("EldenTorch:", tc)

        sdhc = vr._extract_patch_section(patch_text, "drivers/common/ramblock/EldenSdhc.h") or ""
        for tok in ("allowWriteForMode", "kModeReadOnly", "sm8750_rpmh_write_batch", "ldob9", "ldob8", "EldenSdhc:"):
            self.assertIn(tok, sdhc, f"EldenSdhc.h missing SDCC2 safety invariant: {tok}")
        nrb = vr._extract_patch_section(patch_text, "drivers/common/ramblock/NativeRamBlock.cpp") or ""
        for tok in ("class EldenSdhcDisk", "probeLatched", "elden-sdhc", "kIOReturnNotWritable"):
            self.assertIn(tok, nrb, f"NativeRamBlock.cpp missing EldenSdhcDisk invariant: {tok}")

    def test_elden_camera_c2_invariants(self) -> None:
        """Verify GC08A8 Phase C2 CAMSS/SMMU/zero-SmartSens invariants in modular patches."""
        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        cam_cpp = vr._extract_patch_section(patch_text, "drivers/soc/camera/EldenCamera.cpp") or ""
        cam_c2 = vr._extract_patch_section(patch_text, "drivers/soc/camera/EldenCamssC2.h") or ""
        cam_regs = vr._extract_patch_section(patch_text, "drivers/soc/camera/Gc08a8Regs.h") or ""
        for tok in ("EldenCameraGC08A8:", "EldenCamC2:", "elden-cam-c2", "elden-cam-c2-thumb", "voteCsiphyRailsOn", "ldoi3", "ldog3"):
            self.assertIn(tok, cam_cpp, f"EldenCamera.cpp missing C2 invariant: {tok}")
        for tok in ("kCsiphy4Base", "kCsidLite0Base", "kTfeLite0Base", "0x113acu", "csiphySettle", "quarantineDma", "releaseRoute"):
            self.assertIn(tok, cam_c2, f"EldenCamssC2.h missing C2 invariant: {tok}")
        for tok in ("kGc08a8InitRegs", "kGc08a8Mode3264x2448Regs", "kRaw10FrameBytes"):
            self.assertIn(tok, cam_regs, f"Gc08a8Regs.h missing register table invariant: {tok}")
        for bad in ("SC820CS", "sc820cs", "SC1300CS", "sc1300cs", "SmartSens"):
            self.assertNotIn(bad, cam_cpp, f"EldenCamera.cpp must not reference {bad}")
            self.assertNotIn(bad, cam_c2, f"EldenCamssC2.h must not reference {bad}")
            self.assertNotIn(bad, cam_regs, f"Gc08a8Regs.h must not reference {bad}")

    def test_elden_camera_c3_cmio_invariants(self) -> None:
        """Verify Front GC08A8 + Rear S5KJNS ABI v2 live streaming, ISP highlight recovery & Lenovo CMIO invariants."""
        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        cam_cpp = vr._extract_patch_section(patch_text, "drivers/soc/camera/EldenCamera.cpp") or ""
        cam_c2 = vr._extract_patch_section(patch_text, "drivers/soc/camera/EldenCamssC2.h") or ""
        s5k_h = vr._extract_patch_section(patch_text, "drivers/soc/camera/S5kjns.h") or ""
        s5k_regs = vr._extract_patch_section(patch_text, "drivers/soc/camera/S5kjnsRegs.h") or ""
        isp_h = vr._extract_patch_section(patch_text, "drivers/soc/camera/ErhaiCameraIsp.h") or ""
        wl_h = vr._extract_patch_section(patch_text, "drivers/board/erhai/backlight/EldenWl2868c.h") or ""
        ext_m = vr._extract_patch_section(patch_text, "userland/camera-extension/ErhaiCameraExtension.m") or ""
        ext_build = vr._extract_patch_section(patch_text, "userland/camera-extension/build.py") or ""
        for tok in (
            "Sm8750CameraUserClient",
            "kSm8750CameraRGGB",
            "kSm8750CameraGRBG",
            "org.erhai.camera.client",
            "EldenCamLiveReady",
            "EldenCamLive:",
            "EldenCameraS5KJNS:",
            "kSm8750CameraFront",
            "kSm8750CameraRear",
            "ldof1",
            "gSequenceLock",
        ):
            self.assertIn(tok, cam_cpp, f"EldenCamera.cpp missing dual-cam live ABI v2 invariant: {tok}")
        for tok in ("runLiveC2", "runLiveSensor", "rearSpec", "aeComputeNext", "aeBandLines", "ops.msleep(1u)", "kMaxArenaBytes  = 36u << 20", "kCsiphy3Base"):
            self.assertIn(tok, cam_c2, f"EldenCamssC2.h missing dual-cam live/AE invariant: {tok}")
        for tok in ("kExpectedChipId = 0x38eeu", "kI2cAddr        = 0x56u", "kRaw10Stride    = 5104u", "probeRear"):
            self.assertIn(tok, s5k_h, f"S5kjns.h missing rear sensor invariant: {tok}")
        for tok in ("kS5kjnsResetRegs", "kS5kjnsInitRegs", "kS5kjnsMode4080x3072Regs"):
            self.assertIn(tok, s5k_regs, f"S5kjnsRegs.h missing register table: {tok}")
        self.assertIn("erhaiIspShadePixelCcmFull", isp_h, "ErhaiCameraIsp.h missing highlight-clip recovery")
        self.assertIn("powerOnRear", wl_h, "EldenWl2868c.h missing rear rail sequencer")
        for tok in ("ERHAI_BOARD_ELDEN", "Lenovo Legion Y700 Gen 4", "Legion Y700 Camera", '"Lenovo"'):
            self.assertIn(tok, ext_m, f"ErhaiCameraExtension.m missing dual-cam Lenovo branding: {tok}")
        self.assertIn("ERHAI_BOARD_ELDEN=1", ext_build)
        self.assertIn("Lenovo Legion Y700 Gen 4", ext_build)
        for bad in ("SC820CS", "sc820cs", "SC1300CS", "sc1300cs", "SmartSens"):
            self.assertNotIn(bad, s5k_h)
            self.assertNotIn(bad, s5k_regs)

    def test_board_asmb_sip_parity_with_csrutil_disabled(self) -> None:
        """Pitfall #41 guard: boards/elden/board.toml & 01-board-and-pins.patch must set lp-sip1/2/3 + lp-smb1 for csrutil parity."""
        bt = tomllib.loads((REPO_ROOT / "boards/elden/board.toml").read_text())
        asmb = bt["adt"]["chosen"]["asmb"]
        self.assertEqual(asmb["u64"]["lp-sip0"], 0x6F)
        for key in ("lp-sip1", "lp-sip2", "lp-sip3", "lp-smb1"):
            self.assertEqual(asmb["u32"].get(key), 1, f"boards/elden/board.toml [adt.chosen.asmb.u32] missing {key} = 1")
        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        b_sec = vr._extract_patch_section(patch_text, "boards/elden/board.toml") or ""
        for tok in ("lp-sip0 = 0x6f", "lp-sip1 = 1", "lp-sip2 = 1", "lp-sip3 = 1", "lp-smb1 = 1"):
            self.assertIn(tok, b_sec, f"01-board-and-pins.patch missing asmb SIP parity token: {tok}")

    def test_refreshd_dynamic_lockscreen_display_config_sync_invariants(self) -> None:
        """Pitfall #42 guard: elden-refreshd dynamically mirrors DisplayAnyUserSets to DisplaySets & root ByHost with periodic cfprefsd convergence and zero hardcoded resolutions."""
        src = (REPO_ROOT / "tools/EldenStatus/elden-refreshd.swift").read_text()
        for tok in (
            'kWsDisplayDomain   = "com.apple.windowserver.displays"',
            'gGopService.property("IOMFBUUID" as CFString)',
            'func syncLockscreenDisplayConfigIfNeeded()',
            '"DisplayAnyUserSets" as CFString',
            '"DisplaySets" as CFString',
            "kCFPreferencesAnyUser",
            "kCFPreferencesCurrentUser",
            "kCFPreferencesCurrentHost",
            "CFPreferencesSetValue(",
            "CFPreferencesSynchronize(",
            'entry["UnmirrorInfo"] = targetInfo',
            "lastWsSyncCheck",
            "(now - lastWsSyncCheck) >= 2.0",
        ):
            self.assertIn(tok, src, f"elden-refreshd.swift missing dynamic display-sync invariant: {tok}")
        sync_start = src.index("func panelDisplayUUID()")
        sync_end = src.index("// MARK: - Main Loop")
        sync_block = src[sync_start:sync_end]
        for hardcoded in ("952", "1520", "1904", "3040"):
            self.assertNotIn(hardcoded, sync_block, f"Lockscreen display sync must not hardcode panel dimension {hardcoded}")

    def test_blocks_gpu_llcc_without_island_cohtest_or_power_delay(self) -> None:
        """Pitfall #43 guard: sm8750-gpu-llcc=1 requires llcc-island-live=1, gpu-cohtest=1, and power-delay>=20."""
        base_args = (
            "sheng-smp=1 pstore-console=0xc2000000 pstore-console-size=0x200000 "
            "native-ufs-root=1 native-gop-display-builtin=1 sm8750-rtc=1 "
            "sm8750-rtc-sdam-offset=0xb0 erhai-boot-guard=600 "
            "erhai-boot-guard-exec=WindowServer erhai-reset-to=normal "
            "sm8750-gpu=2 sm8750-gpu-user-vm=1 sm8750-gpu-mem=paged "
            "sm8750-gpu-mem-ws-reserve-mib=1536 sm8750-gpu-idle=1 "
            "sm8750-gpu-llcc=1 sm8750-power=2"
        )
        cfg = tomllib.loads((REPO_ROOT / "config/elden_config.toml").read_text())
        fw = cfg["firmware"]
        req_blobs = (
            b"org.erhai.driver.ARMPlatformStandIn\x00"
            b"org.erhai.driver.NativeUfs\x00"
            b"org.erhai.driver.NativeRamBlock\x00"
            b"org.erhai.driver.NativeGopDisplay\x00"
            b"org.erhai.driver.Sm8750Gpu\x00"
            b"org.erhai.driver.Sm8750Thermal\x00"
            b"org.erhai.driver.ErhaiTouch\x00"
            + bytes.fromhex(fw["zap_mbn_sha256"])
            + fw["zap_cert_marker"].encode("ascii")
            + bytes.fromhex(fw["touch_fw_sha256"])
            + fw["touch_fw_name"].encode("ascii")
        )
        with tempfile.TemporaryDirectory() as td:
            good_p = Path(td) / "good.bin"
            good_args = base_args + " sm8750-llcc-island-live=1 sm8750-gpu-cohtest=1 sm8750-power-delay=20"
            good_p.write_bytes(good_args.encode("ascii") + b"\x00" + req_blobs)
            errs, _, _ = vr.check_boot_bin(good_p, cfg, "gpu_touch_safe")
            self.assertEqual(errs, [], f"Valid GPU LLCC config should pass, got: {errs}")

            for label, bad_tail, expect_substr in (
                ("missing_island", " sm8750-gpu-cohtest=1 sm8750-power-delay=20", "sm8750-llcc-island-live=1"),
                ("missing_cohtest", " sm8750-llcc-island-live=1 sm8750-power-delay=20", "sm8750-gpu-cohtest=1"),
                ("short_power_delay", " sm8750-llcc-island-live=1 sm8750-gpu-cohtest=1 sm8750-power-delay=5", "sm8750-power-delay=5 < 20"),
                ("missing_power_delay", " sm8750-llcc-island-live=1 sm8750-gpu-cohtest=1", "sm8750-power-delay>=20"),
            ):
                bad_p = Path(td) / f"{label}.bin"
                bad_p.write_bytes((base_args + bad_tail).encode("ascii") + b"\x00" + req_blobs)
                errs, _, _ = vr.check_boot_bin(bad_p, cfg, "gpu_touch_safe")
                self.assertTrue(
                    any(expect_substr in e for e in errs),
                    f"Case {label} expected error containing '{expect_substr}', got: {errs}",
                )

    def test_touch_geni_se4_ifdis_fastskip_and_fast_spi_fallback_invariants(self) -> None:
        """Pitfall #44 guard: GENI SE4 must 0ms fast-skip on TZ ifdis=1 and FastSpiOps must preserve dsb nshst + badChecksums fallback."""
        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        gs = vr._extract_patch_section(patch_text, "drivers/board/erhai/touch/GeniSpi.h") or ""
        nt = vr._extract_patch_section(patch_text, "drivers/board/erhai/touch/Nt36536.cpp") or ""
        gt = vr._extract_patch_section(patch_text, "drivers/board/erhai/touch/tests/geni_spi_host.cpp") or ""
        self.assertIn("kIfDisable = 0x064u", gs, "GeniSpi.h missing kIfDisable register offset")
        self.assertIn("kFifoIfDisable", gs, "GeniSpi.h missing kFifoIfDisable bitmask")
        self.assertTrue(gt, "Patch missing geni_spi_host.cpp ASan/UBSan host unit test")
        for tok in (
            "if (proto != kProtoSpi || (ifDis & kFifoIfDisable) || depth < 8u || width != 32u)",
            "if (high) highStart = readCntvct();",
            "self->badChecksums == 0 && highStart && (now - highStart >= self->halfCycleTicks)",
            '__asm__ volatile("dsb nshst" ::: "memory");',
            "geniFallback = true;",
        ):
            self.assertIn(tok, nt, f"Nt36536.cpp missing Pitfall #44 GENI/FastSpiOps safety invariant: {tok}")

    def test_perf_wifi_adapt_isp_neon_and_sdhc_no_1v8_invariants(self) -> None:
        """Pitfall #45 guard: WifiPollAdapt bounds/sysctl, ErhaiCameraIsp NEON highlight recovery (P-NEG-6), and EldenSdhc 3.3V-only (no-1-8-v)."""
        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        wp = vr._extract_patch_section(patch_text, "drivers/soc/wifi/Sm8750Wifi/WifiPollAdapt.h") or ""
        wc = vr._extract_patch_section(patch_text, "drivers/soc/wifi/Sm8750Wifi/Sm8750Wifi.cpp") or ""
        wt = vr._extract_patch_section(patch_text, "drivers/soc/wifi/Sm8750Wifi/tests/poll_adapt_host.cpp") or ""
        isp = vr._extract_patch_section(patch_text, "drivers/soc/camera/ErhaiCameraIsp.h") or ""
        sdhc = vr._extract_patch_section(patch_text, "drivers/common/ramblock/EldenSdhc.h") or ""
        for tok in (
            "kWifiPollBurstUs = 250",
            "kWifiPollIdleUs = 6000",
            "wifiAdaptivePollUs(",
            "if (!enabled) return kWifiPollLegacyUs;",
            "if (blocked) return kWifiPollBurstUs;",
        ):
            self.assertIn(tok, wp, f"WifiPollAdapt.h missing adaptive poll invariant: {tok}")
        self.assertIn('gOidPollAdapt.oid_name = "sm8750_wifi_poll_adapt";', wc)
        self.assertTrue(wt, "Patch missing poll_adapt_host.cpp ASan/UBSan host unit test")
        for tok in ("#include <arm_neon.h>", "erhaiIspShadePixelCcmFull", "ARM NEON 13-tap 5x5 diamond"):
            self.assertIn(tok, isp, f"ErhaiCameraIsp.h missing NEON/highlight-recovery invariant: {tok}")
        for forbidden_1v8 in ("SIGNAL_VOLTAGE_180", "UHS_SDR104", "kHostCtrl2_1v8"):
            self.assertNotIn(forbidden_1v8, sdhc, f"EldenSdhc.h must not switch TB322FC SDCC2 to 1.8V ({forbidden_1v8})")

    def test_v0150_prebuilt_userland_board_guards_and_gop_toml(self) -> None:
        """Pitfall #46 & #47 guards: v0.15.0 boards/elden/gop.toml geometry, pre-pack wcn7860-firmware/sm8750-rotated checks, NativeUfs OTA symbol, and WifiDp WCN7851 order."""
        gop_path = REPO_ROOT / "boards/elden/gop.toml"
        self.assertTrue(gop_path.is_file(), "Missing v0.15.0 boards/elden/gop.toml")
        gop = tomllib.loads(gop_path.read_text())
        u32 = gop["arm-io"]["gop-display"]["u32"]
        u64 = gop["arm-io"]["gop-display"]["u64"]
        self.assertEqual(u32["framebuffer-width"], 1904)
        self.assertEqual(u32["framebuffer-height"], 3040)
        self.assertEqual(u32["framebuffer-stride"], 7616)
        self.assertEqual(u32["panel-width-mm"], 118)
        self.assertEqual(u32["panel-height-mm"], 189)
        self.assertEqual(u64["framebuffer-base"], 0xFC800000)
        self.assertEqual(u64["framebuffer-size"], 0x2B00000)

        fw = self.cfg["firmware"]
        self.assertEqual(fw["wifi_amss_bytes"], 6959168)
        self.assertEqual(fw["oplus_amss_bytes_banned"], 6840384)

        pack_sh = (REPO_ROOT / "scripts/builder/elden-pack-boot.sh").read_text()
        for tok in (
            "boards/elden/gop.toml",
            "wcn7860-firmware",
            "wifi_amss_bytes",
            "oplus_amss_bytes_banned",
            "sm8750-rotated",
            "ErhaiSensorsBoard.h",
        ):
            self.assertIn(tok, pack_sh, f"elden-pack-boot.sh missing Pitfall #46/#47 guard token: {tok}")

        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        gop_sec = vr._extract_patch_section(patch_text, "boards/elden/gop.toml") or ""
        self.assertIn("framebuffer-width = 1904", gop_sec)
        self.assertIn("framebuffer-height = 3040", gop_sec)
        wf_sec = vr._extract_patch_section(patch_text, "drivers/soc/wifi/Sm8750Wifi/WifiDp.h") or ""
        for tok in ("kDpBlockIdle", "kDpBlockTcl", "decodeLinkCookie"):
            self.assertIn(tok, wf_sec, f"v0.15.0 WifiDp.h missing WCN7851 invariant: {tok}")
        ufs_sec = vr._extract_patch_section(patch_text, "drivers/soc/ufs/NativeUfs.cpp") or ""
        self.assertIn("native_ufs_esp_rw_active", ufs_sec, "v0.15.0 NativeUfs.cpp missing OTA lease export")

    def test_dp_alt_mode_dual_display_ubwc_hotplug_and_dock_sleep_invariants(self) -> None:
        """Pitfall #49 & #50 guards: DP Alt-Mode direct-child NativeGopDisplay, FrameTrace null-safety, DMA0 UBWC 5.0 flip on gDpLock, TMDS <=297 MHz filter, mode>=4 hotplug, DisplayFollow, and Sm8750Policy docked kIOPMSleepNow guard."""
        patch_text = vr.load_elden_patch_text(REPO_ROOT / "patches/v0.15.0-elden")
        ngd = vr._extract_patch_section(patch_text, "drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp") or ""
        ft = vr._extract_patch_section(patch_text, "drivers/soc/frametrace/FrameTrace.h") or ""
        dpu = vr._extract_patch_section(patch_text, "drivers/soc/display/Sm8750Dpu/DpuFlip.cpp") or ""
        dp = vr._extract_patch_section(patch_text, "drivers/soc/dp/Sm8750Dp.cpp") or ""
        pol = vr._extract_patch_section(patch_text, "drivers/common/policy/Sm8750Policy/Sm8750Policy.cpp") or ""

        for tok in ("elden-dpout", "spawnDpOutThread", "dpOutFlip", "kSm8750DpuDpOpFlipIosurface"):
            self.assertIn(tok, ngd, f"NativeGopDisplay.cpp missing DP-4 dual-display invariant: {tok}")
        self.assertNotIn("NativeDpOutNub", ngd, "NativeGopDisplay.cpp must attach external display directly under AppleParavirtGPU")
        self.assertIn("ring &&", ft, "FrameTrace.h erhaiTraceOn() must guard against null ring")

        for tok in ("gDpLock", "kSm8750DpuDpOpFlipIosurface", "sm8750-dpu-dpout-info", "kOpModeDecompress"):
            self.assertIn(tok, dpu, f"DpuFlip.cpp missing DP-4 DMA0 UBWC 5.0 flip invariant: {tok}")

        for tok in (
            "EldenDpFsa4480:",
            "elden-dp-mode",
            "297000000u",
            "mode >= 4",
            "m >= 4",
            "Sm8750DisplayFollow.h",
            "onDisplayPower",
        ):
            self.assertIn(tok, dp, f"Sm8750Dp.cpp missing DP hotplug/TMDS/DisplayFollow invariant: {tok}")

        for tok in ("usbHostOrDpDockActive", "sm8750-usbhost-role", "downgraded kIOPMSleepNow"):
            self.assertIn(tok, pol, f"Sm8750Policy.cpp missing Pitfall #50 docked sleep guard: {tok}")

    def test_docs_and_pitfall_registry_gate_passes(self) -> None:
        """Docs-as-Code gate: verify pitfall_registry.toml, executable guard refs, README counts, links & privacy."""
        checker_path = REPO_ROOT / "scripts/check_docs_and_pitfalls.py"
        cspec = importlib.util.spec_from_file_location("check_docs_and_pitfalls", checker_path)
        assert cspec and cspec.loader
        checker = importlib.util.module_from_spec(cspec)
        cspec.loader.exec_module(checker)
        errs, _ = checker.run_checks(REPO_ROOT)
        self.assertEqual(errs, [], f"Docs & pitfall registry gate failed:\n" + "\n".join(errs))


if __name__ == "__main__":
    unittest.main()
