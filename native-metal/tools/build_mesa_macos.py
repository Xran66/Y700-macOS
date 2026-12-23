#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the pinned Mesa 85fda3b36405 static compiler archives for arm64e macOS.

This is the macOS/arm64e sibling of `tools/build_mesa_host.py`: same Mesa pin,
same four `patches/mesa-a830/` patches, same compiler-only meson configuration,
but every object is compiled with `-target arm64e-apple-macos14.0` so the
archives can be linked into the Y700 `NativeAdrenoMetal.bundle` (arm64e).

Works natively on macOS (clang + Xcode SDK) and cross-compiles inside the Y700
Linux build container (clang-21 + apple-toolchain ld64) when `MACOS_SDK` (or
`--sdk`) points at a macOS SDK; `--mesa-src` accepts an already patched Mesa
source tree (e.g. the one left by `tools/build_mesa_host.py`).

Only the static compiler archives needed by `cpp/air-to-nir` are built:

  libfreedreno_ir3.a, libnir.a, libir3encode.a, libir3decode.a,
  libfreedreno_common.a, libisaspec.a, libcompiler.a, libmesa_util.a,
  libmesa_util_c11.a, libmesa_util_simd.a, libblake3.a

Usage:
  python3 tools/build_mesa_macos.py --out-root build/mesa-arm64e --fetch
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

MESA_COMMIT = "85fda3b36405bcaea8bffc64aa4f2651dc90770d"
MESA_URL = "https://gitlab.freedesktop.org/mesa/mesa.git"
REPO_ROOT = Path(__file__).resolve().parents[1]

STATIC_TARGETS = [
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/compiler/nir/libnir.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
]


def run(cmd: list[str], env: dict[str, str] | None = None, cwd: Path | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], env=env, cwd=cwd, check=True)


def has_commit(repo: Path) -> bool:
    if not (repo / ".git").exists():
        return False
    res = subprocess.run(
        ["git", "-C", str(repo), "cat-file", "-t", MESA_COMMIT],
        capture_output=True,
        text=True,
    )
    return res.returncode == 0 and res.stdout.strip() == "commit"


def fetch_mesa(dst: Path) -> Path:
    dst.mkdir(parents=True, exist_ok=True)
    if not (dst / ".git").exists():
        subprocess.run(["git", "init", "-q", str(dst)], check=True)
    if not has_commit(dst):
        print(f"Fetching Mesa {MESA_COMMIT} from {MESA_URL} ...", flush=True)
        subprocess.run(
            ["git", "-C", str(dst), "fetch", "--depth", "1", MESA_URL, MESA_COMMIT],
            check=True,
        )
        subprocess.run(["git", "-C", str(dst), "checkout", "-q", "FETCH_HEAD"], check=True)
    if not has_commit(dst):
        raise SystemExit(f"Failed to fetch Mesa commit {MESA_COMMIT} into {dst}")
    return dst


def find_mesa(user_repo: str | None, fetch: bool, cache_dir: Path) -> Path:
    if user_repo:
        p = Path(user_repo).resolve()
        if has_commit(p):
            return p
        raise SystemExit(f"--mesa-git {p} does not contain commit {MESA_COMMIT}")
    for cand in (
        REPO_ROOT / "build/mesa-git-cache",
        Path("/tmp/mesa_probe"),
    ):
        if has_commit(cand):
            return cand
    if fetch:
        return fetch_mesa(cache_dir)
    raise SystemExit("No local Mesa clone found; pass --mesa-git or --fetch")


def build_env(target: str, min_macos: str) -> dict[str, str]:
    env = dict(os.environ)
    prefix: list[str] = []
    # Homebrew bison is required by Mesa's parser generators on macOS.
    for cand in ("/opt/homebrew/opt/bison/bin", "/usr/local/opt/bison/bin"):
        if Path(cand).is_dir():
            prefix.append(cand)
    for cand in (
        str(REPO_ROOT / "build/.mesa-venv/bin"),
        "/opt/homebrew/bin",
        "/usr/local/bin",
    ):
        if Path(cand).is_dir():
            prefix.append(cand)
    if prefix:
        env["PATH"] = ":".join(prefix) + ":" + env.get("PATH", "")
    triple = f"{target}-apple-macos{min_macos}"
    for key in ("CFLAGS", "CXXFLAGS", "CPPFLAGS", "OBJCFLAGS"):
        env[key] = (env.get(key, "") + f" -target {triple}").strip()
    env["LDFLAGS"] = (env.get("LDFLAGS", "") + f" -target {triple}").strip()
    env.setdefault("CC", "clang")
    env.setdefault("CXX", "clang++")
    return env


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-root", default=str(REPO_ROOT / "build/mesa-arm64e"))
    ap.add_argument("--mesa-git", default=None, help="local git clone containing 85fda3b36405")
    ap.add_argument("--mesa-src", default=None, help="already patched Mesa source tree (read-only ok)")
    ap.add_argument("--fetch", action="store_true", help="shallow-fetch the pinned commit if absent")
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--sdk", default=None, help="macOS SDK path (default: $MACOS_SDK)")
    ap.add_argument("--target", default="arm64e")
    ap.add_argument("--min-macos", default="14.0")
    ap.add_argument("--jobs", default=os.environ.get("JOBS", str(os.cpu_count() or 4)))
    args = ap.parse_args()

    out_root = Path(args.out_root).resolve()
    src_dir = out_root / "src"
    bld_dir = out_root / "build"
    stamp = out_root / ".patches_applied"
    patch_dir = REPO_ROOT / "patches" / "mesa-a830"
    patches = sorted(patch_dir.glob("000*.patch"))
    if not patches:
        raise SystemExit(f"No Mesa patches found in {patch_dir}")
    patch_sig = "\n".join(f"{p.name}:{p.stat().st_size}" for p in patches) + "\n"

    darwin = sys.platform == "darwin"
    sdk = args.sdk or os.environ.get("MACOS_SDK")
    cross_file = None
    if darwin:
        env = build_env(args.target, args.min_macos)
    else:
        if not sdk or not Path(sdk, "SDKSettings.json").is_file():
            raise SystemExit("Linux cross build needs --sdk or MACOS_SDK pointing at a macOS SDK")
        clang = os.environ.get("NM_CXX") or shutil.which("clang++") or "/usr/lib/llvm-21/bin/clang++"
        cxx = os.environ.get("NM_CXX") or shutil.which("clang++") or "/usr/lib/llvm-21/bin/clang++"
        clang_c = os.environ.get("NM_CC") or shutil.which("clang") or "/usr/lib/llvm-21/bin/clang"
        ar = os.environ.get("NM_AR") or shutil.which("llvm-ar") or "/usr/lib/llvm-21/bin/llvm-ar"
        ld = os.environ.get("NM_LD") or shutil.which("aarch64-apple-darwin-ld") or "/opt/apple-toolchain/bin/aarch64-apple-darwin-ld"
        triple = f"{args.target}-apple-macos{args.min_macos}"
        flags = f"-target {triple} -isysroot {sdk} -fstack-protector-strong"
        link_flags = f"{flags} --ld-path={ld}"
        env = dict(os.environ)
        env.setdefault("PATH", "/usr/bin:/bin")
        cross_file = out_root / "darwin-cross.txt"
        out_root.mkdir(parents=True, exist_ok=True)
        cross_file.write_text("\n".join([
            "[binaries]",
            f"c = '{clang_c}'",
            f"cpp = '{cxx}'",
            f"objc = '{clang_c}'",
            f"ar = '{ar}'",
            "pkg-config = '/usr/bin/false'",
            "[host_machine]",
            "system = 'darwin'",
            "cpu_family = 'aarch64'",
            "cpu = 'arm64'",
            "endian = 'little'",
            "[properties]",
            "needs_exe_wrapper = true",
            "[built-in options]",
            f"c_args = '{flags}'",
            f"c_link_args = '{link_flags}'",
            f"cpp_args = '{flags}'",
            f"cpp_link_args = '{link_flags}'",
            "",
        ]))

    if args.mesa_src:
        src_dir = Path(args.mesa_src).resolve()
        if not (src_dir / "meson.build").is_file():
            raise SystemExit(f"--mesa-src is not a Mesa source tree: {src_dir}")
    elif args.clean or not stamp.is_file() or stamp.read_text() != patch_sig or not src_dir.is_dir():
        if src_dir.exists():
            shutil.rmtree(src_dir)
        if bld_dir.exists():
            shutil.rmtree(bld_dir)
        src_dir.mkdir(parents=True, exist_ok=True)
        mesa_git = find_mesa(args.mesa_git, args.fetch, REPO_ROOT / "build/mesa-git-cache")
        print(f"Extracting Mesa {MESA_COMMIT} from {mesa_git} ...", flush=True)
        archive = subprocess.Popen(["git", "-C", str(mesa_git), "archive", MESA_COMMIT],
                                   stdout=subprocess.PIPE)
        untar = subprocess.Popen(["tar", "-x", "-C", str(src_dir)], stdin=archive.stdout)
        assert archive.stdout is not None
        archive.stdout.close()
        if untar.wait() != 0 or archive.wait() != 0:
            raise SystemExit("git archive / tar extraction failed")
        for p in patches:
            print(f"Applying {p.name} ...", flush=True)
            with p.open("rb") as pf:
                subprocess.run(["patch", "-d", str(src_dir), "-p1"], stdin=pf, check=True)
        stamp.write_text(patch_sig)

    if not (bld_dir / "build.ninja").is_file():
        setup_cmd = [
            "meson", "setup", str(bld_dir), str(src_dir),
            "--wrap-mode=nodownload",
        ]
        if cross_file is not None:
            setup_cmd += ["--cross-file", str(cross_file)]
        setup_cmd += [
            "-Dbuildtype=release",
            "-Ddefault_library=static",
            "-Dgallium-drivers=",
            "-Dvulkan-drivers=",
            "-Dfreedreno-kmds=",
            "-Dplatforms=",
            "-Dglx=disabled",
            "-Degl=disabled",
            "-Dgbm=disabled",
            "-Dopengl=false",
            "-Dgles1=disabled",
            "-Dgles2=disabled",
            "-Dllvm=disabled",
            "-Dxmlconfig=disabled",
            "-Dshader-cache=enabled",
            "-Dtools=freedreno",
            "-Dbuild-tests=false",
            "-Dvideo-codecs=",
            "-Dvulkan-layers=",
            "-Dlibunwind=disabled",
            "-Dlmsensors=disabled",
            "-Dvalgrind=disabled",
            "-Dexpat=disabled",
            "-Dzstd=disabled",
        ]
        run(setup_cmd, env=env)

    run(["ninja", "-C", str(bld_dir), f"-j{args.jobs}", *STATIC_TARGETS], env=env)

    for rel in STATIC_TARGETS:
        p = bld_dir / rel
        if not p.is_file():
            raise SystemExit(f"Missing built archive: {p}")
        if shutil.which("lipo"):
            archs = subprocess.check_output(["lipo", "-archs", str(p)], text=True).strip()
            if args.target not in archs.split():
                raise SystemExit(f"{rel} is not {args.target}: {archs}")
        else:
            # Linux containers have no lipo; inspect the first Mach-O object in the ar archive.
            import struct
            blob = p.read_bytes()
            if blob[:8] != b"!<arch>\n":
                raise SystemExit(f"{rel}: not an ar archive")
            pos, hdr = 8, None
            while pos + 60 <= len(blob):
                head = blob[pos:pos + 60]
                size = int(head[48:58].decode("ascii").strip() or "0")
                name = head[:16].decode("ascii", "replace").strip()
                name_len = int(name[3:]) if name.startswith("#1/") else 0
                data = blob[pos + 60 + name_len:pos + 60 + size]
                if data[:4] in (b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf"):
                    hdr = data[:12]
                    break
                pos += 60 + size + (size & 1)
            if hdr is None:
                raise SystemExit(f"{rel}: no Mach-O object member found")
            magic, cputype, cpusubtype = struct.unpack("<Iii", hdr)
            subtype = cpusubtype & 0x00FFFFFF
            want_sub = {"arm64e": 2, "arm64": 0}.get(args.target)
            if magic != 0xFEEDFACF or cputype != 0x0100000C or (want_sub is not None and subtype != want_sub):
                raise SystemExit(f"{rel}: unexpected Mach-O header {hdr.hex()}")
        print(f"  {rel} ({p.stat().st_size:,} bytes)")

    print(f"\nPASS: Mesa {MESA_COMMIT[:12]} static compiler archives built for {args.target} macOS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
