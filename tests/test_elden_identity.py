#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for scripts/elden_identity.py (DRID v2 IDENTITY.BIN format & anti-rotation guards)."""
from __future__ import annotations

import importlib.util
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
ID_SCRIPT = REPO_ROOT / "scripts/elden_identity.py"

spec = importlib.util.spec_from_file_location("elden_identity", ID_SCRIPT)
assert spec and spec.loader
ei = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ei)


class TestEldenIdentity(unittest.TestCase):
    def test_generate_and_roundtrip_drid_v2(self) -> None:
        raw = ei.generate_identity()
        self.assertEqual(len(raw), 64)
        self.assertEqual(raw[:4], b"DRID")
        ver, res = struct.unpack_from("<HH", raw, 4)
        self.assertEqual((ver, res), (2, 0))
        ecid, mac, serial, mlb = ei.unpack_identity(raw)
        self.assertEqual(len(ecid), 8)
        self.assertTrue(any(ecid))
        self.assertEqual(len(mac), 6)
        self.assertEqual(mac[0] & 0x03, 0x02)  # unicast + locally administered
        self.assertNotEqual(mac, ei.PLACEHOLDER_WIFI_MAC)
        self.assertEqual(len(serial), 10)
        self.assertEqual(len(mlb), 17)
        self.assertEqual(ei.pack_identity(ecid, mac, serial, mlb), raw)

    def test_rejects_corrupt_crc_or_placeholder_mac_or_zero_ecid(self) -> None:
        raw = bytearray(ei.generate_identity())
        raw[-1] ^= 0xFF
        with self.assertRaises(ValueError):
            ei.unpack_identity(bytes(raw))

        with self.assertRaises(ValueError):
            ei.pack_identity(bytes(8), bytes.fromhex("021122334455"), "A" * 10, "B" * 17)

        with self.assertRaises(ValueError):
            ei.pack_identity(b"\x01" * 8, ei.PLACEHOLDER_WIFI_MAC, "A" * 10, "B" * 17)

        with self.assertRaises(ValueError):
            ei.pack_identity(b"\x01" * 8, bytes.fromhex("031122334455"), "A" * 10, "B" * 17)  # multicast

    def test_ensure_identity_preserves_existing_store_and_never_rotates(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            store = Path(td) / "IDENTITY.BIN"
            action1, data1 = ei.ensure_identity(store)
            self.assertEqual(action1, "generated")
            self.assertEqual(store.stat().st_mode & 0o777, 0o600)

            action2, data2 = ei.ensure_identity(store)
            self.assertEqual(action2, "verified_store")
            self.assertEqual(data1, data2)

    def test_cli_output_redacts_raw_secrets(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            store = Path(td) / "IDENTITY.BIN"
            proc = subprocess.run(
                [sys.executable, str(ID_SCRIPT), "ensure", "--file", str(store)],
                capture_output=True,
                text=True,
                check=True,
            )
            ecid, mac, serial, mlb = ei.unpack_identity(store.read_bytes())
            self.assertNotIn(serial, proc.stdout)
            self.assertNotIn(mlb, proc.stdout)
            self.assertNotIn(ecid.hex(), proc.stdout)
            self.assertNotIn(mac.hex(), proc.stdout)
            self.assertIn("IDENTITY.BIN OK", proc.stdout)


if __name__ == "__main__":
    unittest.main()
