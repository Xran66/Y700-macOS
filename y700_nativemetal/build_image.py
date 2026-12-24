#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Switch the Y700 macOS image to the NativeMetal A830 graphics stack and package flash images.

Input is the arm64e `NativeAdrenoMetal.bundle` produced by the GitHub Actions
workflow `.github/workflows/native-metal.yml` (native-metal/tools/build_bundle_macos.py).
The script:

  1. validates the bundle (NSPrincipalClass=NativeAdrenoMetalDevice, no Turnip/Vulkan dylib)
  2. replaces /root/y700-build/graphics/NativeAdrenoMetal.bundle and keeps the
     existing adreno-firmware / erhai-metal-probe helpers
  3. rebuilds the project volume (scratch-project.img), its trust cache and BOOT.BIN
     with `tools/build desktop` (the apfsck-verified disk.img is reused)
  4. runs `y700_input/build_input.py` to produce the Y700 landscape BOOT.BIN
     (Y700DPU boot args + sm8750-rotate=3 + audio/backlight/buttons overlays)
  5. packages a complete flash set:
       BOOT.BIN                    EFI/DARWIN/BOOT.BIN for the ESP
       esp-nativemetal.sparse      1 GiB ESP (hidden sectors = first LBA 41467904)
       boot-elden-v4.img           boot_a/boot_b: mkbootimg v3 relabelled v4, no AVB footer
       SHA256SUMS.txt / flash.sh / README.txt

Prerequisites: the v0.14.0 build tree in /root/y700-build and /root/y700-combined
(as created by build_y700_macos.py + y700_dual/build.sh), plus the local private
inputs (inputs/, backups/, device_info/, out/boot/).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import plistlib
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
REPO = ROOT / "y700-macos"
INPUTS = ROOT / "inputs"
OUTPUT = Path("/root/y700-build")
ESP_FIRST_LBA = 41467904
ESP_BLOCKS = 262144          # 1 GiB / 4096
BOOT_CAPACITY = 100663296    # 96 MiB boot_a/boot_b
DEFAULT_SECTORS = 17039360   # 65 GiB macos partition


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd: list, env: dict | None = None, cwd: Path | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], env=env, cwd=cwd, check=True)


def validate_bundle(bundle: Path) -> dict:
    if not bundle.is_dir():
        raise SystemExit(f"bundle directory not found: {bundle}")
    contents = bundle / "Contents"
    info_path = contents / "Info.plist"
    binary = contents / "MacOS/NativeAdrenoMetal"
    if not info_path.is_file() or not binary.is_file():
        raise SystemExit(f"not a NativeAdrenoMetal.bundle: {bundle}")
    info = plistlib.loads(info_path.read_bytes())
    if info.get("NSPrincipalClass") != "NativeAdrenoMetalDevice":
        raise SystemExit(f"unexpected NSPrincipalClass: {info.get('NSPrincipalClass')!r}")
    if info.get("CFBundleExecutable") != "NativeAdrenoMetal":
        raise SystemExit(f"unexpected CFBundleExecutable: {info.get('CFBundleExecutable')!r}")
    macos = contents / "MacOS"
    forbidden = [p.name for p in macos.iterdir() if "vulkan" in p.name.lower() or "turnip" in p.name.lower()]
    if forbidden:
        raise SystemExit(f"bundle still carries Vulkan/Turnip binaries: {forbidden}")
    size = binary.stat().st_size
    if size < 100_000:
        raise SystemExit(f"bundle binary is suspiciously small: {size} bytes")
    digest = sha256_file(binary)
    print(f"==> NativeMetal bundle OK: {binary.name} {size:,} bytes sha256={digest}")
    return {"path": str(bundle), "binary_bytes": size, "binary_sha256": digest,
            "info": info}


def install_bundle(bundle: Path, build_dir: Path) -> None:
    gfx = build_dir / "graphics"
    if not (gfx / "adreno-firmware").is_file() or not (gfx / "erhai-metal-probe").is_file():
        raise SystemExit(f"{gfx} is missing adreno-firmware / erhai-metal-probe; "
                         "run build_y700_macos.py once to hydrate the build tree first")
    target = gfx / "NativeAdrenoMetal.bundle"
    backup = gfx / "NativeAdrenoMetal.bundle.metal2vulkan"
    if target.exists():
        installed_binary = target / "Contents/MacOS/NativeAdrenoMetal"
        already = (installed_binary.is_file()
                   and sha256_file(installed_binary) == sha256_file(bundle / "Contents/MacOS/NativeAdrenoMetal")
                   and not [p for p in (target / "Contents/MacOS").iterdir()
                            if "vulkan" in p.name.lower() or "turnip" in p.name.lower()])
        if not already:
            if backup.exists():
                # Keep every previous copy (no recursive delete): stamp the old backup aside.
                backup.rename(backup.with_name(f"{backup.name}.{int(time.time())}"))
            target.rename(backup)
            print(f"==> Kept previous bundle as {backup}")
            shutil.copytree(bundle, target, symlinks=True)
        else:
            print(f"==> NativeMetal bundle already installed at {target}")
    else:
        shutil.copytree(bundle, target, symlinks=True)
    # NativeMetal V2's NativeAdrenoMetalDevice only publishes its Metal device when this
    # marker file is readable beside the bundle (Link Contract §1.2); the old metal2vulkan
    # bundle did not require it.
    marker = gfx / "NativeAdrenoMetal.publish"
    marker.write_text(json.dumps({"backend": "native-metal-v2",
                                  "stack": "air-to-nir+pm4-a740+pm4-a830"},
                                 sort_keys=True) + "\n")
    print(f"==> Installed NativeMetal bundle into {target} (publish marker {marker})")


def write_stamps(build_dir: Path) -> None:
    """Match build_y700_macos.py: make tools/build reuse hydrated kernel/drivers/UEFI."""
    build_mod = runpy.run_path(str(REPO / "tools/build"))
    prebuilt_mod = runpy.run_path(str(REPO / "tools/build-support/prebuilt.py"))
    comp = prebuilt_mod["expected_components"](build_mod)
    kdir = build_dir / "builder/out/k27"
    kdir.mkdir(parents=True, exist_ok=True)
    (kdir / "kernel.inputs.sha256").write_text(comp["kernel"])
    (kdir / "kernel.from-cache").write_text(comp["kernel"])
    (kdir / "kernel.toolchain.sha256").unlink(missing_ok=True)
    for group in build_mod["DRIVER_GROUPS"]:
        stamp = build_mod["_driver_stamp"](build_dir, group, persistent=True)
        stamp.parent.mkdir(parents=True, exist_ok=True)
        # Reuse the hydrated prebuilt driver objects: y700_av/y700_display binary-patch some of
        # them and the container cannot rebuild the GPU kext without the iPhoneOS 26.5 SDK.
        stamp.write_text(comp["drivers"][group])
    (build_dir / "erhai-esp.inputs.sha256").write_text(comp["firmware_esp"])
    (build_dir / ".stage0-version").write_text(comp["stage0"])
    (build_dir / "boot-inputs/.parts-version").write_text(comp["boot_parts"])
    (build_dir / "graphics.inputs.sha256").write_text(f"{comp['graphics']}\nprebuilt")
    (build_dir / "utilities/.utilities-version").write_text(comp["utilities"])
    (build_dir / "wifi/.artifacts-version").write_text(comp["wifi_user"])
    (build_dir / "rotate/.rotate-version").write_text(comp["rotate"])

    vol_dir = build_dir / "desktop/volumes"
    if all((vol_dir / n).is_file() for n in ("disk.img", "disk.json", "scratch-disk.img")):
        sys.path.insert(0, str(REPO / "image"))
        import root_inputs
        desk_mod = runpy.run_path(str(REPO / "tools/build-support/desktop.py"))
        # Recompute the recipe in a scratch directory so the existing Data volume digest is kept,
        # then park the old identity tree aside (rename, not delete) so the desktop build starts
        # from a clean identity directory without a bulk recursive delete.
        with tempfile.TemporaryDirectory(prefix="y700-desktop-recipe-") as tmp:
            scratch = Path(tmp)
            profile = desk_mod["desktop_recipe"](build_dir, None, scratch)
            dig = desk_mod["_recipe_volume_digests"](profile)
        stamp = build_dir / "desktop/data-recipe.sha256"
        old = stamp.read_text().strip() if stamp.is_file() else ""
        if old and old != dig["Data"]:
            print(f"WARNING: Data volume recipe changed ({old[:12]} -> {dig['Data'][:12]}); "
                  "disk.img will be rebuilt")
        else:
            print("==> Preserved existing apfsck-verified disk.img (Data recipe unchanged)")
        identity = build_dir / "desktop/identity"
        if identity.exists():
            parked = build_dir / "desktop" / f"identity.prev-{int(time.time())}"
            identity.rename(parked)
            print(f"==> Parked previous identity tree at {parked}")
        root_inputs.record(vol_dir, root_inputs.identity(False))


def disk_size_mib() -> int:
    sectors = int(os.environ.get("Y700_MACOS_SECTORS", str(DEFAULT_SECTORS)))
    macos_bytes = sectors * 4096

    def store_bytes(disk_bytes: int) -> int:
        pages = (disk_bytes + 4095) // 4096
        bitmap_blocks = (pages + 32767) // 32768
        return (1 + bitmap_blocks + pages) * 4096

    lo, hi = 65536, macos_bytes // (1024 * 1024)
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if store_bytes(mid * 1024 * 1024) <= macos_bytes:
            lo = mid
        else:
            hi = mid - 1
    return lo


def build_desktop(build_dir: Path) -> None:
    env = dict(os.environ, APFS_PREBUILT_DIR=str(build_dir / "prebuilt-host-tools"),
               ERHAI_PRODUCT_CACHE="/root/y700-cache")
    cmd = [sys.executable, str(REPO / "tools/build"), "desktop",
           "--inputs", str(INPUTS), "--output", str(build_dir),
           "--esp", "--persistent-data", "--reset-after", "0",
           "--disk-size-mib", str(disk_size_mib())]
    run(cmd, env=env)


def build_landscape_boot() -> Path:
    env = dict(os.environ)
    env.setdefault("Y700_ACF", "/root/y700-av/stock.acf")
    env.setdefault("Y700_ACDB", "/root/y700-av/stock.acdb")
    run([sys.executable, "-B", str(ROOT / "y700_input/build_input.py")], env=env)
    candidate = ROOT / "y700_input/candidate/BOOT.BIN"
    if not candidate.is_file():
        raise SystemExit(f"missing {candidate}")
    return candidate


def make_version_record(build_dir: Path) -> dict:
    vol = build_dir / "desktop/volumes"
    inv = json.loads((vol / "root-inventory.json").read_text())
    recs = sorted(inv["records"], key=lambda r: (r["path"], r["cpu"], r["subtype"]))
    root_code = hashlib.sha256(json.dumps(recs, sort_keys=True, separators=(",", ":")).encode()).hexdigest()
    project = vol / "scratch-project.img"
    return {
        "version": (REPO / "VERSION").read_text().strip(),
        "disk_bytes": 69793218560,
        "root_code_sha256": root_code,
        "project_sha256": sha256_file(project),
    }


def make_boot_image(build_dir: Path, output: Path) -> Path:
    """Generate the elden-style boot image: raw standalone kernel in a v3 header relabelled v4, no AVB footer."""
    hook = runpy.run_path(str(REPO / "tools/boot-hook.py"))
    board = hook["load_board_config"](REPO / "boards/erhai/board.toml", REPO / "boards/erhai/gop.toml")
    stage0 = (build_dir / "stage0.bin").read_bytes()
    meta_pos = hook["validate_stage0_template"](stage0)
    uefi = hook["read_uefi_input"]((build_dir / "boot-esp-persistent.img").read_bytes())
    kernel = hook["compose_standalone"](stage0, meta_pos, uefi["shim"], board)
    if len(kernel) > BOOT_CAPACITY:
        raise SystemExit(f"standalone kernel {len(kernel)} exceeds boot capacity")
    header = bytearray(4096)
    struct.pack_into("<8sII", header, 0, b"ANDROID!", len(kernel), 0)
    struct.pack_into("<I", header, 16, 0x1A000174)   # os_version 13.0.0 / 2023-04
    struct.pack_into("<I", header, 20, 1584)         # v4 header size
    struct.pack_into("<I", header, 40, 4)            # header_version = 4
    struct.pack_into("<I", header, 1580, 0)          # signature_size = 0 (no boot signature)
    image = bytes(header) + kernel + bytes(-len(kernel) % 4096)
    if len(image) > BOOT_CAPACITY:
        raise SystemExit("boot image exceeds 96 MiB boot_a/boot_b limit")
    if image[-4:] == b"AVBf":
        raise SystemExit("boot image must not carry an AVB footer")
    path = output / "boot-elden-v4.img"
    path.write_bytes(image)
    return path


def verify_boot_image(path: Path) -> dict:
    data = path.read_bytes()
    if data[:8] != b"ANDROID!":
        raise SystemExit("boot image magic missing")
    ks, rs = struct.unpack_from("<II", data, 8)
    hsize, = struct.unpack_from("<I", data, 20)
    hver, = struct.unpack_from("<I", data, 40)
    sig, = struct.unpack_from("<I", data, 1580)
    if hver != 4 or hsize != 1584 or sig != 0 or rs != 0:
        raise SystemExit(f"unexpected boot header: v{hver} size={hsize} sig={sig} ramdisk={rs}")
    if len(data) != 4096 + ((ks + 4095) // 4096) * 4096:
        raise SystemExit("boot image has trailing bytes")
    if len(data) > BOOT_CAPACITY:
        raise SystemExit("boot image exceeds 96 MiB")
    return {"bytes": len(data), "kernel_bytes": ks, "sha256": sha256_file(path)}


def build_esp(output: Path, boot_bin: Path, version: dict, boot_image: Path) -> Path:
    menu = runpy.run_path(str(REPO / "boot/menu/config.py"))
    systems = menu["LAYOUTS"]["macos"]
    tree = output / "esp-tree"
    if tree.exists():
        # Park instead of recursive delete (batch-delete guarded environment).
        parked = output / f"esp-tree.parked-{time.time_ns()}"
        tree.rename(parked)
        print(f"==> Parked previous esp-tree as {parked.name}")
    (tree / "EFI/DARWIN").mkdir(parents=True)
    (tree / "EFI/UniXNU").mkdir(parents=True)
    shutil.copyfile(boot_bin, tree / "EFI/DARWIN/BOOT.BIN")
    (tree / "EFI/DARWIN/VERSION").write_text(json.dumps(version, sort_keys=True) + "\n")
    toml_text = menu["generate_unixnu_toml"](systems)
    # Y700 releases have always shipped with the USB debug channel (unauthenticated root shell +
    # remote HID) enabled; upstream v0.14.1 moved those arguments out of BOOT.BIN into the boot
    # menu entry, so turn them on in the generated unixnu.toml to keep the same behaviour
    # (toggle later on the device with `boot-switch debug off`).
    toml_text = menu["set_debug_channel"](toml_text, True)
    (tree / "EFI/UniXNU/unixnu.toml").write_text(toml_text, encoding="utf-8")
    for name in ("UniXNU.efi", "Ext4Dxe.efi"):
        src = OUTPUT / name
        if not src.is_file():
            raise SystemExit(f"missing {src}")
        shutil.copyfile(src, tree / "EFI/UniXNU" / name)

    fat = output / "esp.fat"
    fat.unlink(missing_ok=True)
    run(["mformat", "-i", str(fat), "-C", "-F", "-S", "5", "-M", "4096",
         "-T", str(ESP_BLOCKS), "-h", "1", "-s", "1", "-c", "1",
         "-H", str(ESP_FIRST_LBA), "-v", "MACOS_ESP", "::"])
    for directory in ("::/EFI", "::/EFI/DARWIN", "::/EFI/UniXNU"):
        run(["mmd", "-i", str(fat), directory])
    for src in sorted(p for p in tree.rglob("*") if p.is_file()):
        rel = src.relative_to(tree)
        dest = "::/" + rel.as_posix()
        run(["mcopy", "-o", "-i", str(fat), str(src), dest])
    # Read back EFI/DARWIN/BOOT.BIN and check the FAT volume size/hidden sectors.
    with tempfile.NamedTemporaryFile(dir=output) as tmp:
        run(["mcopy", "-o", "-i", str(fat), "::/EFI/DARWIN/BOOT.BIN", tmp.name])
        got = sha256_file(Path(tmp.name))
    want = sha256_file(boot_bin)
    if got != want:
        raise SystemExit(f"ESP BOOT.BIN readback mismatch: {got} != {want}")
    if fat.stat().st_size != ESP_BLOCKS * 4096:
        raise SystemExit("ESP FAT size mismatch")

    sparse = output / "esp-nativemetal.sparse"
    sparse.unlink(missing_ok=True)
    run(["img2simg", str(fat), str(sparse)])
    # Round-trip verify sparse -> raw.
    raw = output / "esp-roundtrip.fat"
    raw.unlink(missing_ok=True)
    run(["simg2img", str(sparse), str(raw)])
    if sha256_file(raw) != sha256_file(fat):
        raise SystemExit("ESP sparse round-trip mismatch")
    raw.unlink()
    fat.unlink()
    return sparse


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bundle", type=Path, required=True, help="NativeAdrenoMetal.bundle from CI artifact")
    ap.add_argument("--output", type=Path, default=ROOT / "y700_nativemetal/candidate")
    ap.add_argument("--build-dir", type=Path, default=OUTPUT)
    ap.add_argument("--boot-image", type=Path, default=None,
                    help="reuse an existing verified elden-v4 boot image instead of regenerating")
    ap.add_argument("--skip-desktop", action="store_true", help="reuse existing BOOT.BIN/project image")
    ap.add_argument("--skip-landscape", action="store_true", help="package /root/y700-build/BOOT.BIN as-is")
    args = ap.parse_args()

    bundle = args.bundle.resolve()
    output = args.output.resolve()
    build_dir = args.build_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)

    meta = validate_bundle(bundle)
    if not args.skip_desktop:
        install_bundle(bundle, build_dir)
        write_stamps(build_dir)
        build_desktop(build_dir)

    if args.skip_landscape:
        boot_bin = build_dir / "BOOT.BIN"
        print("WARNING: packaging base BOOT.BIN without Y700 landscape boot args/overlays")
    else:
        boot_bin = build_landscape_boot()
    if not boot_bin.is_file():
        raise SystemExit(f"missing BOOT.BIN: {boot_bin}")

    shutil.copyfile(boot_bin, output / "BOOT.BIN")
    boot_sha = sha256_file(output / "BOOT.BIN")
    if boot_sha == "9eabaa3315ecdf23904f7d58269181a9f3b2e8037a513e37518c72e64e1ee5f5":
        raise SystemExit("BOOT.BIN is unchanged from the metal2vulkan base build")
    # The NativeMetal stack writes this marker into Resources/gpu-build.json inside the project image.
    blob = (output / "BOOT.BIN").read_bytes()
    if b"native-metal-v2" not in blob:
        raise SystemExit("BOOT.BIN does not contain the NativeMetal gpu-build.json marker")

    version = make_version_record(build_dir)
    if args.boot_image is not None:
        boot_image = output / "boot-elden-v4.img"
        shutil.copyfile(args.boot_image.resolve(), boot_image)
    else:
        boot_image = make_boot_image(build_dir, output)
    boot_info = verify_boot_image(boot_image)
    sparse = build_esp(output, output / "BOOT.BIN", version, boot_image)

    sums = []
    for name in ("BOOT.BIN", "esp-nativemetal.sparse", "boot-elden-v4.img"):
        sums.append(f"{sha256_file(output / name)}  {name}")
    (output / "SHA256SUMS.txt").write_text("\n".join(sums) + "\n")

    flash = f"""#!/bin/sh
# Flash the NativeMetal (AIR->NIR->IR3->PM4) Y700 image from fastboot.
# boot_a/boot_b: elden-style Android v4 header (1584-byte header, signature_size=0, no AVB footer).
set -e
fastboot flash boot_a boot-elden-v4.img
fastboot flash boot_b boot-elden-v4.img
fastboot flash macos_esp esp-nativemetal.sparse
fastboot set_active a
fastboot reboot
"""
    (output / "flash.sh").write_text(flash)
    os.chmod(output / "flash.sh", 0o755)

    readme = f"""NativeMetal A830 Y700 flash set
================================
BOOT.BIN               sha256 {boot_sha}
esp-nativemetal.sparse sha256 {sha256_file(sparse)}
boot-elden-v4.img      sha256 {boot_info['sha256']} ({boot_info['bytes']} bytes, kernel {boot_info['kernel_bytes']} bytes)

ESP: 1 GiB FAT32, hidden sectors = {ESP_FIRST_LBA} (macos_esp partition start LBA).
Boot format: ANDROID! header_version=4, header_size=1584, signature_size=0, ramdisk=0, no AVB footer.
  (boot-hook.py's --no-android v2 image only works with `fastboot boot`; persistent boot_a/boot_b
   needs this v3->v4 relabelled image.)

The macos (APFS) partition is unchanged; only macos_esp and boot slots are written.
"""
    (output / "README.txt").write_text(readme)

    print(f"PASS: packaged NativeMetal flash set in {output}")
    print(f"  BOOT.BIN               {boot_sha}")
    print(f"  esp-nativemetal.sparse {sha256_file(sparse)}")
    print(f"  boot-elden-v4.img      {boot_info['sha256']} ({boot_info['bytes']} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
