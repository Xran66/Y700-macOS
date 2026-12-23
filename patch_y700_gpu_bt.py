#!/usr/bin/env python3
"""Patch Lenovo Y700 Gen 4 GPU ZAP firmware (gen80000_zap.mbn) + SHA256 and Bluetooth firmware prefix (gng->brh)."""
import hashlib
import shutil
from pathlib import Path

PROJECT = Path(__file__).resolve().parent
REPO = PROJECT / "y700-macos"
BUILD = Path("/root/y700-build")
Y700_ZAP = PROJECT / "backups/gpu_fw/gen80000_zap.mbn"

zap_bytes = Y700_ZAP.read_bytes()
assert len(zap_bytes) == 12088, f"Unexpected ZAP size: {len(zap_bytes)}"
y700_sha = hashlib.sha256(zap_bytes).digest()
erhai_sha = bytes([
    0x06, 0xae, 0x28, 0x4f, 0xff, 0x4c, 0x95, 0x3b, 0xdd, 0x0d, 0xa2, 0xe6, 0x28, 0xa2, 0x8d, 0x53,
    0x1c, 0xfa, 0x65, 0x03, 0xe6, 0xa9, 0x82, 0xfc, 0xbc, 0x3b, 0x7f, 0x75, 0xcc, 0x6b, 0x37, 0x46,
])
print("Y700 gen80000_zap.mbn sha256:", y700_sha.hex())

# 1. Replace firmware/vendor/erhai/Adreno830/gen80000_zap.mbn (backing up original once)
dst_zap = REPO / "firmware/vendor/erhai/Adreno830/gen80000_zap.mbn"
bak_zap = PROJECT / "backups/gpu_fw/erhai_orig_gen80000_zap.mbn"
if not bak_zap.is_file() and dst_zap.is_file():
    shutil.copyfile(dst_zap, bak_zap)
shutil.copyfile(Y700_ZAP, dst_zap)
print("==> Updated", dst_zap)

# 2. Update drivers/soc/gpu/erhai/StockFirmware.h
sf_path = REPO / "drivers/soc/gpu/erhai/StockFirmware.h"
sf_text = sf_path.read_text()
hex_array = ", ".join(f"0x{b:02x}" for b in y700_sha)
new_line = f'    {{"gen80000_zap.mbn", 12088, {{{hex_array}}}}},'
# The StockFirmware.h pin may come from a different board drop than the one the
# binary patch below expects (observed: PKX110 fe464b22... here vs OPD2413
# 06ae284f... in the prebuilt objects). Replace whichever digest is present.
import re
zap_re = re.compile(r'^    \{"gen80000_zap\.mbn", 12088, \{[^}]*\}\},$', re.M)
matches = zap_re.findall(sf_text)
if len(matches) == 1 and matches[0] == new_line:
    print("==> StockFirmware.h already updated")
elif len(matches) == 1:
    sf_path.write_text(sf_text.replace(matches[0], new_line))
    print("==> Updated StockFirmware.h (matched on-device board pin)")
else:
    raise RuntimeError(f"Could not find a unique gen80000_zap.mbn line in StockFirmware.h (got {len(matches)})")

# 3. Binary-patch prebuilt VendorFirmware.o (both regular & coalesced)
for rel in ("native-kexts/Sm8750Gpu/VendorFirmware.o", "native-kexts/Sm8750Gpu/coalesced/VendorFirmware.o"):
    p = BUILD / rel
    data = bytearray(p.read_bytes())
    if erhai_sha in data:
        idx = data.index(erhai_sha)
        assert data.count(erhai_sha) == 1
        data[idx : idx + 32] = y700_sha
        p.write_bytes(data)
        print(f"==> Patched {p} at offset {idx}")
    elif y700_sha in data:
        print(f"==> {p} already patched")
    else:
        raise RuntimeError(f"Neither erhai nor y700 SHA found in {p}")

# 4. Binary-patch prebuilt Sm8750Bluetooth.o (gngb -> brhb for Lenovo bluetooth_a brhbtfw20.mbn / brhbtnv20.*)
bt_o = BUILD / "native-kexts/Sm8750Bluetooth/Sm8750Bluetooth.o"
bt_data = bytearray(bt_o.read_bytes())
cnt = bt_data.count(b"gngb")
if cnt == 3:
    bt_data = bt_data.replace(b"gngb", b"brhb")
    bt_o.write_bytes(bt_data)
    print(f"==> Patched {bt_o}: replaced 3x gngb -> brhb")
elif bt_data.count(b"brhb") >= 3 and cnt == 0:
    print(f"==> {bt_o} already patched")
else:
    raise RuntimeError(f"Unexpected gngb count ({cnt}) in {bt_o}")

# 5. Force relink of kernelcollection-persistent.bin & rebuild of project.img
kc = BUILD / "kernelcollection-persistent.bin"
if kc.is_file():
    kc.unlink()
    print("==> Removed stale kernelcollection-persistent.bin to trigger relink")
proj_img = BUILD / "desktop/volumes/project.img"
if proj_img.is_file():
    proj_img.unlink()
    print("==> Removed stale project.img to repack Lenovo gen80000_zap.mbn")
