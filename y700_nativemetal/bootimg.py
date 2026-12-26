#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pack / inspect the Y700 elden-style `boot-elden-v4.img` (boot_a / boot_b).

The image is the raw standalone kernel (arm64 Linux Image header + Stage0 + UEFI
BootShim) placed after a 4096-byte Android boot header that uses the **v3 field
layout** relabelled to v4:

    offset  size  field            value
    0       8     magic            "ANDROID!"
    8       4     kernel_size      len(standalone kernel), e.g. 4,891,696
    12      4     ramdisk_size     0
    16      4     os_version       0x1A000174  (13.0.0, 2023-04)
    20      4     header_size      1584        (v4 size, even though the fields are v3's)
    24      16    reserved         0
    40      4     header_version   4
    44      1536  cmdline          zero (boot args live in BOOT.BIN / ADT, not here)
    1580    4     signature_size   0           (v4 extension; no GKI boot signature)
    1584    2512  padding          zero
    4096    ...   kernel           standalone kernel, zero-padded to 4096

There is **no AVB footer** and no ramdisk/second/signature sections. The Y700
ABL rejects `boot-hook.py --no-android` v2 images when they are flashed to
boot_a/boot_b (they only work with `fastboot boot`), and rejects AVB-signed
`--android` v4 images ("Failed to load/authenticate boot image: Invalid
Parameter"). This v3->v4 relabelled layout is the one that boots persistently.

Two equivalent ways to produce the same bytes:

  * `bootimg.py build` — compose the standalone kernel from the build tree
    (`stage0.bin` + `boot-esp-persistent.img` + `boards/erhai/{board,gop}.toml`
    via `y700-macos/tools/boot-hook.py`) and wrap it.
  * `mkbootimg --header_version 3 ...` then relabel three words (see
    `y700_nativemetal/BOOT_IMAGE.md`), or `bootimg.py wrap --kernel <Image>`.

Usage:
  python3 y700_nativemetal/bootimg.py build   [--build-dir /root/y700-build] [--output PATH]
  python3 y700_nativemetal/bootimg.py wrap    --kernel standalone.Image [--output PATH]
  python3 y700_nativemetal/bootimg.py inspect PATH
  python3 y700_nativemetal/bootimg.py extract --image PATH --output standalone.Image
"""
from __future__ import annotations

import argparse
import hashlib
import runpy
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
REPO = ROOT / "y700-macos"
DEFAULT_BUILD_DIR = Path("/root/y700-build")
DEFAULT_OUTPUT = ROOT / "y700_nativemetal/candidate/boot-elden-v4.img"

PAGE = 4096
HEADER_BYTES = 4096
V4_HEADER_SIZE = 1584
BOOT_CAPACITY = 100663296  # 96 MiB: boot_a / boot_b partition size
OS_VERSION = 0x1A000174    # 13.0.0 / 2023-04, what mkbootimg --os_version 13.0.0 --os_patch_level 2023-04-01 emits
IMAGE_NAME = "boot-elden-v4.img"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with Path(path).open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_board(repo: Path = REPO) -> dict:
    hook = runpy.run_path(str(repo / "tools/boot-hook.py"))
    return hook["load_board_config"](repo / "boards/erhai/board.toml", repo / "boards/erhai/gop.toml")


def compose_standalone_kernel(build_dir: Path, repo: Path = REPO) -> bytes:
    """Stage0 + UEFI BootShim with a 64-byte arm64 Linux Image header (same as build_image.py)."""
    build_dir = Path(build_dir)
    hook = runpy.run_path(str(repo / "tools/boot-hook.py"))
    board = load_board(repo)
    stage0 = (build_dir / "stage0.bin").read_bytes()
    meta_pos = hook["validate_stage0_template"](stage0)
    uefi = hook["read_uefi_input"]((build_dir / "boot-esp-persistent.img").read_bytes())
    kernel = hook["compose_standalone"](stage0, meta_pos, uefi["shim"], board)
    if len(kernel) > BOOT_CAPACITY:
        raise SystemExit(f"standalone kernel {len(kernel)} exceeds boot capacity {BOOT_CAPACITY}")
    return kernel


def wrap_android_v4(kernel: bytes) -> bytes:
    """Wrap a raw standalone arm64 kernel into the elden-style v3-layout / v4-labelled boot image."""
    if len(kernel) > BOOT_CAPACITY:
        raise SystemExit(f"standalone kernel {len(kernel)} exceeds boot capacity {BOOT_CAPACITY}")
    header = bytearray(HEADER_BYTES)
    struct.pack_into("<8sII", header, 0, b"ANDROID!", len(kernel), 0)
    struct.pack_into("<I", header, 16, OS_VERSION)       # os_version
    struct.pack_into("<I", header, 20, V4_HEADER_SIZE)   # header_size = 1584
    struct.pack_into("<I", header, 40, 4)                # header_version = 4
    struct.pack_into("<I", header, 1580, 0)              # signature_size = 0
    image = bytes(header) + kernel + bytes(-len(kernel) % PAGE)
    if len(image) > BOOT_CAPACITY:
        raise SystemExit(f"boot image {len(image)} exceeds 96 MiB boot_a/boot_b limit")
    if image[-4:] == b"AVBf":
        raise SystemExit("boot image must not carry an AVB footer")
    return image


def build_boot_image(build_dir: Path = DEFAULT_BUILD_DIR, output: Path | None = None,
                     repo: Path = REPO) -> Path:
    """Compose the standalone kernel from build_dir and write boot-elden-v4.img."""
    output = Path(output) if output is not None else DEFAULT_OUTPUT
    kernel = compose_standalone_kernel(build_dir, repo)
    image = wrap_android_v4(kernel)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(image)
    return output


def extract_kernel(path: Path) -> bytes:
    data = Path(path).read_bytes()
    verify_boot_image(path)
    ksize, = struct.unpack_from("<I", data, 8)
    return data[PAGE:PAGE + ksize]


def verify_boot_image(path: Path) -> dict:
    """Structural check of the v3->v4 relabelled image; raises SystemExit on mismatch."""
    data = Path(path).read_bytes()
    if data[:8] != b"ANDROID!":
        raise SystemExit("boot image magic missing")
    ks, rs = struct.unpack_from("<II", data, 8)
    hsize, = struct.unpack_from("<I", data, 20)
    hver, = struct.unpack_from("<I", data, 40)
    sig, = struct.unpack_from("<I", data, 1580)
    if hver != 4 or hsize != V4_HEADER_SIZE or sig != 0 or rs != 0:
        raise SystemExit(f"unexpected boot header: v{hver} size={hsize} sig={sig} ramdisk={rs}")
    if len(data) != HEADER_BYTES + ((ks + PAGE - 1) // PAGE) * PAGE:
        raise SystemExit("boot image has trailing or missing bytes")
    if len(data) > BOOT_CAPACITY:
        raise SystemExit("boot image exceeds 96 MiB boot_a/boot_b limit")
    if data[-4:] == b"AVBf":
        raise SystemExit("boot image carries an AVB footer")
    return {"bytes": len(data), "kernel_bytes": ks, "sha256": sha256_bytes(data)}


def inspect_boot_image(path: Path) -> dict:
    """Parse and print the header + standalone-kernel header fields."""
    path = Path(path)
    data = path.read_bytes()
    info = verify_boot_image(path)
    magic, ks, rs = struct.unpack_from("<8sII", data, 0)
    osv, hsize = struct.unpack_from("<II", data, 16)
    hver, = struct.unpack_from("<I", data, 40)
    sig, = struct.unpack_from("<I", data, 1580)
    kernel = data[PAGE:PAGE + ks]
    print(f"image      {path}  ({info['bytes']} bytes, sha256 {info['sha256']})")
    print(f"header     magic={magic.decode()} version={hver} header_size={hsize} "
          f"os_version={osv:#x} kernel_size={ks} ramdisk_size={rs} signature_size={sig}")
    cmdline = data[44:1580].split(b"\0", 1)[0]
    print(f"cmdline    {cmdline.decode(errors='replace')!r} (boot args live in BOOT.BIN/ADT, not here)")
    print(f"avb footer {'present' if data[-4:] == b'AVBf' else 'absent'}")
    if len(kernel) >= 64:
        nop, br, text_off, img_size, flags = struct.unpack_from("<IIQQQ", kernel, 0)
        print(f"kernel     code0={nop:#x} code1={br:#x} text_offset={text_off} image_size={img_size} "
              f"flags={flags:#x} magic={kernel[56:60].decode(errors='replace')!r}")
        if nop == 0xD503201F and (br & 0xFC000000) == 0x14000000:
            branch_target = 4 + ((br & 0x03FFFFFF) << 2)
            print(f"           branch -> file offset {branch_target:#x} (stage0 starts at {PAGE:#x} of the kernel)")
        aligned = ((len(kernel) + PAGE - 1) // PAGE) * PAGE
        if img_size != aligned:
            print(f"WARNING: arm64 Image image_size {img_size} != page-aligned kernel payload {aligned}")
    return {**info, "header_version": hver, "header_size": hsize, "os_version": osv,
            "kernel_sha256": sha256_bytes(kernel)}


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_build = sub.add_parser("build", help="compose from the build tree and write boot-elden-v4.img")
    p_build.add_argument("--build-dir", type=Path, default=DEFAULT_BUILD_DIR,
                         help="build tree with stage0.bin and boot-esp-persistent.img")
    p_build.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)

    p_wrap = sub.add_parser("wrap", help="wrap an existing raw standalone arm64 Image")
    p_wrap.add_argument("--kernel", type=Path, required=True, help="standalone kernel (arm64 Linux Image)")
    p_wrap.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)

    p_inspect = sub.add_parser("inspect", help="verify and print header fields")
    p_inspect.add_argument("image", type=Path)

    p_extract = sub.add_parser("extract", help="extract the standalone kernel from a boot image")
    p_extract.add_argument("--image", type=Path, required=True)
    p_extract.add_argument("--output", type=Path, required=True)

    args = ap.parse_args(argv)
    if args.cmd == "build":
        path = build_boot_image(args.build_dir, args.output)
        info = inspect_boot_image(path)
        print(f"PASS: wrote {path} ({info['bytes']} bytes, kernel {info['kernel_bytes']})")
    elif args.cmd == "wrap":
        kernel = args.kernel.read_bytes()
        if len(kernel) < 64 or kernel[56:60] != b"ARMd":
            print("WARNING: input does not look like an arm64 Linux Image ('ARMd' missing at +56)",
                  file=sys.stderr)
        image = wrap_android_v4(kernel)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(image)
        inspect_boot_image(args.output)
        print(f"PASS: wrote {args.output} ({len(image)} bytes)")
    elif args.cmd == "inspect":
        inspect_boot_image(args.image)
    elif args.cmd == "extract":
        kernel = extract_kernel(args.image)
        args.output.write_bytes(kernel)
        print(f"PASS: wrote {args.output} ({len(kernel)} bytes, sha256 {sha256_bytes(kernel)})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
