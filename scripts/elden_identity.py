#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Per-device hardware identity (EFI/DARWIN/IDENTITY.BIN) generator, validator, and ESP guard.

Implements the exact 64-byte version 2 DRID layout parsed by DarwinBundle.c:
  offset  bytes  field
       0      4  magic "DRID"
       4      2  version (LE u16): 2
       6      2  zero
       8      8  ECID (/chosen/unique-chip-id, LE u64, non-zero)
      16      6  Wi-Fi MAC & NVRAM ROM (unicast, locally administered, non-zero)
      22      6  zero
      28     10  serial number (10 uppercase ASCII alphanumeric chars)
      38     17  MLB (17 uppercase ASCII alphanumeric chars)
      55      5  zero
      60      4  CRC-32 (IEEE 802.3, LE u32) of bytes 0..59

Invariant:
  Changing ECID invalidates IOPlatformUUID, Bluetooth link keys, Data Protection
  Keychain, and Apple FairPlay/ADI state. Once generated for a tablet, the file
  MUST be preserved across all ESP updates and NEVER committed to git.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import secrets
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

ESP_IDENTITY_PATH = "::/EFI/DARWIN/IDENTITY.BIN"
MAGIC = b"DRID"
VERSION = 2
IDENTITY_BYTES = 64
SERIAL_LEN = 10
MLB_LEN = 17
ALPHABET = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"
_VALID_ASCII = frozenset(b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ")
PLACEHOLDER_WIFI_MAC = bytes.fromhex("025049414e01")


def _check_ecid_mac(ecid: bytes, mac: bytes) -> None:
    if len(ecid) != 8 or not any(ecid):
        raise ValueError("ECID must be 8 non-zero bytes")
    if len(mac) != 6 or (mac[0] & 1) or not any(mac):
        raise ValueError("Wi-Fi MAC must be a 6-byte unicast non-zero address")
    if mac == PLACEHOLDER_WIFI_MAC:
        raise ValueError("Wi-Fi MAC must not be the shared build placeholder")


def _check_token(value: str | bytes, length: int, label: str) -> bytes:
    raw = value.encode("ascii") if isinstance(value, str) else bytes(value)
    if len(raw) != length or any(b not in _VALID_ASCII for b in raw):
        raise ValueError(f"{label} must be {length} uppercase ASCII alphanumeric chars")
    return raw


def _random_token(length: int) -> str:
    return "".join(secrets.choice(ALPHABET) for _ in range(length))


def pack_identity(ecid: bytes, mac: bytes, serial: str | bytes, mlb: str | bytes) -> bytes:
    """Pack a 64-byte version 2 DRID IDENTITY.BIN record."""
    _check_ecid_mac(ecid, mac)
    serial_bytes = _check_token(serial, SERIAL_LEN, "serial")
    mlb_bytes = _check_token(mlb, MLB_LEN, "MLB")
    body = (
        MAGIC
        + struct.pack("<HH", VERSION, 0)
        + bytes(ecid)
        + bytes(mac)
        + bytes(6)
        + serial_bytes
        + mlb_bytes
        + bytes(5)
    )
    crc = zlib.crc32(body) & 0xFFFFFFFF
    return body + struct.pack("<I", crc)


def unpack_identity(data: bytes) -> tuple[bytes, bytes, str, str]:
    """Validate and unpack (ecid, mac, serial, mlb); raises ValueError if invalid."""
    if len(data) != IDENTITY_BYTES or data[:4] != MAGIC:
        raise ValueError("Not a valid 64-byte DRID identity record")
    ver, reserved = struct.unpack_from("<HH", data, 4)
    if ver != VERSION or reserved != 0 or any(data[22:28]) or any(data[55:60]):
        raise ValueError("Unsupported DRID version or non-zero reserved bytes")
    expected_crc = struct.unpack_from("<I", data, 60)[0]
    actual_crc = zlib.crc32(data[:60]) & 0xFFFFFFFF
    if expected_crc != actual_crc:
        raise ValueError(f"CRC-32 mismatch (got 0x{actual_crc:08x}, expected 0x{expected_crc:08x})")
    ecid = bytes(data[8:16])
    mac = bytes(data[16:22])
    _check_ecid_mac(ecid, mac)
    serial = _check_token(data[28:38], SERIAL_LEN, "serial").decode("ascii")
    mlb = _check_token(data[38:55], MLB_LEN, "MLB").decode("ascii")
    return ecid, mac, serial, mlb


def generate_identity() -> bytes:
    """Generate a fresh per-device DRID v2 identity with locally administered unicast MAC."""
    ecid = bytes(8)
    while not any(ecid):
        ecid = secrets.token_bytes(8)
    while True:
        mac = bytearray(secrets.token_bytes(6))
        mac[0] = (mac[0] | 0x02) & ~0x01
        if any(mac) and bytes(mac) != PLACEHOLDER_WIFI_MAC:
            break
    return pack_identity(ecid, bytes(mac), _random_token(SERIAL_LEN), _random_token(MLB_LEN))


def read_from_esp(esp_fat: Path) -> bytes | None:
    """Extract ::/EFI/DARWIN/IDENTITY.BIN from an ESP FAT image if present."""
    if not shutil.which("mcopy"):
        raise RuntimeError("mcopy (mtools) is required to read ESP FAT images")
    with tempfile.TemporaryDirectory() as td:
        out = Path(td) / "IDENTITY.BIN"
        proc = subprocess.run(
            ["mcopy", "-n", "-i", str(esp_fat), ESP_IDENTITY_PATH, str(out)],
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0 or not out.is_file():
            return None
        return out.read_bytes()


def write_to_esp(esp_fat: Path, data: bytes) -> None:
    """Write validated IDENTITY.BIN into ::/EFI/DARWIN/IDENTITY.BIN in esp.fat."""
    unpack_identity(data)
    if not shutil.which("mcopy"):
        raise RuntimeError("mcopy (mtools) is required to write ESP FAT images")
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "IDENTITY.BIN"
        src.write_bytes(data)
        subprocess.run(
            ["mcopy", "-o", "-i", str(esp_fat), str(src), ESP_IDENTITY_PATH],
            check=True,
        )


def _write_private_file(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(str(path), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        os.write(fd, data)
    finally:
        os.close(fd)


def fingerprint(data: bytes) -> str:
    """Return a non-reversible SHA-256[:12] fingerprint safe for logs."""
    return hashlib.sha256(data).hexdigest()[:12]


def ensure_identity(store_path: Path, esp_fat: Path | None = None, create_if_missing: bool = True) -> tuple[str, bytes]:
    """Ensure a persistent per-device identity exists and is synced to esp_fat without ever rotating an existing ECID.

    Precedence (strictly anti-rotation):
      1. Existing valid IDENTITY.BIN already inside esp_fat (also backed up to store_path if missing)
      2. Existing valid IDENTITY.BIN at store_path (injected into esp_fat if esp_fat lacks it)
      3. Newly generated IDENTITY.BIN saved to store_path (mode 0600) and injected into esp_fat
    """
    esp_data: bytes | None = None
    if esp_fat is not None and esp_fat.is_file():
        esp_data = read_from_esp(esp_fat)
        if esp_data is not None:
            unpack_identity(esp_data)

    store_data: bytes | None = None
    if store_path.is_file():
        store_data = store_path.read_bytes()
        unpack_identity(store_data)

    if esp_data is not None and store_data is not None:
        if esp_data != store_data:
            raise ValueError(
                f"IDENTITY MISMATCH: {esp_fat} ({fingerprint(esp_data)}) != {store_path} ({fingerprint(store_data)}). "
                "Refusing to overwrite ECID; resolve manually to avoid resetting Keychain/BT/Apple ID."
            )
        return "preserved_both", esp_data

    if esp_data is not None:
        _write_private_file(store_path, esp_data)
        return "backed_up_from_esp", esp_data

    if store_data is not None:
        if esp_fat is not None and esp_fat.is_file():
            write_to_esp(esp_fat, store_data)
            return "injected_from_store", store_data
        return "verified_store", store_data

    if not create_if_missing:
        raise FileNotFoundError(f"No IDENTITY.BIN found in {store_path} or {esp_fat}")

    fresh = generate_identity()
    _write_private_file(store_path, fresh)
    if esp_fat is not None and esp_fat.is_file():
        write_to_esp(esp_fat, fresh)
        return "generated_and_injected", fresh
    return "generated", fresh


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ens = sub.add_parser("ensure", help="Ensure persistent IDENTITY.BIN exists and sync into esp.fat without rotation")
    p_ens.add_argument("--file", type=Path, required=True, help="Local persistent backup path (outside git)")
    p_ens.add_argument("--esp-fat", type=Path, default=None, help="Optional stage2b/esp.fat to inspect/inject")
    p_ens.add_argument("--no-create", action="store_true", help="Fail instead of generating a new identity if missing")

    p_ver = sub.add_parser("verify", help="Validate DRID v2 IDENTITY.BIN in a file and/or esp.fat")
    p_ver.add_argument("--file", type=Path, default=None, help="Path to IDENTITY.BIN")
    p_ver.add_argument("--esp-fat", type=Path, default=None, help="Path to esp.fat")

    args = ap.parse_args()

    if args.cmd == "ensure":
        action, data = ensure_identity(args.file, args.esp_fat, create_if_missing=not args.no_create)
        print(f"IDENTITY.BIN OK ({action}, sha256={fingerprint(data)}, bytes={len(data)})")
        return 0

    if args.cmd == "verify":
        checked = 0
        if args.file is not None:
            data = args.file.read_bytes()
            unpack_identity(data)
            print(f"PASS file {args.file.name} (DRID v2, sha256={fingerprint(data)})")
            checked += 1
        if args.esp_fat is not None:
            data = read_from_esp(args.esp_fat)
            if data is None:
                print(f"FAIL {args.esp_fat} missing {ESP_IDENTITY_PATH}", file=sys.stderr)
                return 1
            unpack_identity(data)
            print(f"PASS esp {args.esp_fat.name}:{ESP_IDENTITY_PATH} (DRID v2, sha256={fingerprint(data)})")
            checked += 1
        if checked == 0:
            ap.error("Provide --file and/or --esp-fat")
        return 0

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
