#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the arm64e `NativeAdrenoMetal.bundle` from the integrated NativeMetal sources.

Runs natively on macOS (Xcode SDK + codesign) or cross-compiles inside the
Y700 Linux build container (LLVM 21 + apple-toolchain ld64 + rcodesign with
`MACOS_SDK=/macos-sdk`, as `y700-macos/tools/build-support/graphics.py` does).
Produces:

  <output>/NativeAdrenoMetal.bundle/Contents/{Info.plist,MacOS/NativeAdrenoMetal,Resources/gpu-build.json,_CodeSignature}

The bundle is the direct AIR -> NIR -> IR3 -> PM4 NativeMetal stack
(`objc/NativeAdrenoMetalV2` + `rust/native-metal-v2-ffi` + `cpp/pm4-a740` /
`cpp/pm4-a740` with `-DNM_PM4_TARGET_A830=1` + `cpp/pm4-a830` descriptor packer
+ `cpp/air-to-nir` against pinned Mesa 85fda3b static archives). It links zero
metal2vulkan / Vulkan / Turnip / libLLVM code.

Usage:
  python3 tools/build_bundle_macos.py \
      --mesa-src build/mesa-arm64e/src --mesa-build build/mesa-arm64e/build \
      --work build/bundle-work --output build/dist
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]

PM4_SOURCES = (
    "src/ib_writer.cpp",
    "src/emitter.cpp",
    "src/sysmem_3d.cpp",
    "src/gmem_a740.cpp",
    "src/ubwc_a740.cpp",
    "src/descriptors_a740.cpp",
)

AIR_SOURCES = (
    "mtlb_parser.cpp",
    "bitcode_reader.cpp",
    "air_metadata.cpp",
    "air_to_nir.cpp",
    "ir3_pipeline.cpp",
    "air_to_nir_cabi.cpp",
    "air_cache.cpp",
)

MESA_LIBS = (
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
)

IOGPU_TBD = """--- !tapi-tbd
tbd-version:     4
targets:         [ arm64e-macos ]
install-name:    '/System/Library/PrivateFrameworks/IOGPU.framework/Versions/A/IOGPU'
current-version: 162.11
exports:
  - targets:         [ arm64e-macos ]
    objc-classes:    [ IOGPUMetalDevice ]
...
"""


def run(cmd: list, env: dict | None = None, cwd: Path | None = None, capture: bool = False):
    printable = " ".join(str(c) for c in cmd)
    print("+", printable, flush=True)
    return subprocess.run([str(c) for c in cmd], env=env, cwd=cwd, check=True,
                          text=capture, capture_output=capture)


def write_arm64e_target_spec(rust: str, dest: Path) -> Path:
    raw = subprocess.check_output(
        ["rustc", f"+{rust}", "-Z", "unstable-options", "--print", "target-spec-json",
         "--target", "aarch64-apple-darwin"],
        text=True,
    )
    spec = json.loads(raw)
    spec.pop("is-builtin", None)
    spec["llvm-target"] = "arm64e-apple-macosx"
    spec["abi"] = "pauthtest"
    spec["llvm-abiname"] = "pauthtest"
    metadata = dict(spec.get("metadata") or {})
    metadata.update(
        description="ARM64e Apple Darwin with clang arm64e pointer authentication",
        host_tools=True, std=True, tier=3,
    )
    spec["metadata"] = metadata
    dest.write_text(json.dumps(spec, indent=2) + "\n")
    return dest


def compile_one(clang: list[str], src: Path, obj: Path, extra: list[str]) -> Path:
    obj.parent.mkdir(parents=True, exist_ok=True)
    run([*clang, *extra, "-c", str(src), "-o", str(obj)])
    return obj


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--mesa-src", required=True, help="patched Mesa 85fda3b source tree")
    ap.add_argument("--mesa-build", required=True, help="arm64e Mesa build dir (libnir.a etc.)")
    ap.add_argument("--work", default=str(REPO_ROOT / "build/bundle-work"))
    ap.add_argument("--output", default=str(REPO_ROOT / "build/dist"))
    ap.add_argument("--rust-toolchain", default=os.environ.get("NM_RUST_TOOLCHAIN", "nightly"))
    ap.add_argument("--target", default="arm64e")
    ap.add_argument("--min-macos", default="14.0")
    ap.add_argument("--ffi-lib", default=None, help="prebuilt libnative_metal_v2_ffi.a (skips cargo)")
    ap.add_argument("--sdk", default=None, help="macOS SDK path (default: xcrun or $MACOS_SDK)")
    ap.add_argument("--skip-rust", action="store_true")
    ap.add_argument("--skip-air", action="store_true",
                    help="compile the bundle without the AIR compiler (NM_V2_NO_AIR_COMPILER)")
    ap.add_argument("--jobs", default=os.environ.get("JOBS", str(os.cpu_count() or 4)))
    args = ap.parse_args()

    mesa_src = Path(args.mesa_src).resolve()
    mesa_build = Path(args.mesa_build).resolve()
    work = Path(args.work).resolve()
    output = Path(args.output).resolve()
    work.mkdir(parents=True, exist_ok=True)

    darwin = sys.platform == "darwin"
    if darwin:
        sdk = (args.sdk or subprocess.check_output(
            ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip())
        cxx = ["xcrun", "clang++"]
        linker = None
        signer = "codesign"
    else:
        sdk = args.sdk or os.environ.get("MACOS_SDK")
        if not sdk or not Path(sdk, "SDKSettings.json").is_file():
            raise SystemExit("Linux cross build needs --sdk or MACOS_SDK pointing at a macOS SDK")
        cxx = [os.environ.get("NM_CXX") or shutil.which("clang++") or "/usr/lib/llvm-21/bin/clang++"]
        linker = os.environ.get("NM_LD") or shutil.which("aarch64-apple-darwin-ld") or "/opt/apple-toolchain/bin/aarch64-apple-darwin-ld"
        if not Path(linker).is_file() and not shutil.which(linker):
            raise SystemExit(f"missing Darwin linker: {linker}")
        signer = os.environ.get("NM_SIGNER") or shutil.which("rcodesign") or "/usr/local/bin/rcodesign"
    triple = f"{args.target}-apple-macos{args.min_macos}"
    common = [*cxx, "-target", triple, "-isysroot", sdk, "-O2", "-g",
              "-fstack-protector-strong"]
    objc_dir = REPO_ROOT / "objc/NativeAdrenoMetalV2"
    pm4_dir = REPO_ROOT / "cpp/pm4-a740"
    a830_dir = REPO_ROOT / "cpp/pm4-a830"
    air_dir = REPO_ROOT / "cpp/air-to-nir"
    gen_dir = pm4_dir / "third_party/mesa-registers/generated"
    obj_dir = work / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    jobs = max(1, int(args.jobs))

    # 1. Rust FFI staticlib for arm64e-apple-darwin (tier 3: nightly + build-std + json target spec)
    ffi_a = Path(args.ffi_lib).resolve() if args.ffi_lib else (
        work / "rust-target" / "arm64e-apple-darwin" / "release" / "libnative_metal_v2_ffi.a")
    if args.ffi_lib:
        pass
    elif not args.skip_rust:
        spec = write_arm64e_target_spec(args.rust_toolchain, work / "arm64e-apple-darwin.json")
        env = dict(os.environ)
        env.update(
            MACOSX_DEPLOYMENT_TARGET=args.min_macos,
            SDKROOT=sdk,
            RUSTFLAGS=(env.get("RUSTFLAGS", "") + " -Zpointer-authentication=-init-fini").strip(),
        )
        run(
            ["cargo", f"+{args.rust_toolchain}", "build", "--release", "-p", "native-metal-v2-ffi",
             "-Zbuild-std=std,panic_unwind", "-Zjson-target-spec",
             "--manifest-path", str(REPO_ROOT / "Cargo.toml"),
             "--target", str(spec), "--target-dir", str(work / "rust-target")],
            env=env,
        )
    if not ffi_a.is_file():
        found = sorted((work / "rust-target").glob("*/release/libnative_metal_v2_ffi.a"))
        if not found:
            raise SystemExit(f"Missing Rust staticlib (looked for {ffi_a})")
        ffi_a = found[0]

    # 2. pm4-a740 (default A740 C ABI) + pm4-a740 with -DNM_PM4_TARGET_A830=1 (nm_pm4_a830_*)
    #    + pm4-a830 descriptor packer (nm_a830_pack_* used by the front-end chip dispatch).
    pm4_flags = [
        *common, "-std=c++20", "-fPIC",
        f"-I{REPO_ROOT / 'schema/include'}",
        f"-I{pm4_dir / 'include'}",
        f"-I{a830_dir / 'include'}",
        f"-I{gen_dir}",
    ]
    pm4_jobs: list[tuple[Path, Path, list[str]]] = []
    for rel in PM4_SOURCES:
        src = pm4_dir / rel
        stem = Path(rel).stem
        pm4_jobs.append((src, obj_dir / "pm4-a740" / f"{stem}.o", []))
        pm4_jobs.append((src, obj_dir / "pm4-a830" / f"{stem}.o", ["-DNM_PM4_TARGET_A830=1"]))
    pm4_jobs.append((a830_dir / "src/descriptors_a830.cpp", obj_dir / "pm4-a830" / "descriptors_a830.o", []))

    # 3. air-to-nir against patched Mesa 85fda3b static compiler archives
    air_flags = [
        *common, "-std=c++20",
        "-DNM_AIR_HAS_MESA=1", "-DNDEBUG", "-DHAVE_FUNC_ATTRIBUTE_PACKED=1",
        "-DUTIL_ARCH_LITTLE_ENDIAN=1", "-DUTIL_ARCH_BIG_ENDIAN=0",
        "-DHAVE_PTHREAD=1", "-DHAVE_TIMESPEC_GET=1", "-DHAVE_STRUCT_TIMESPEC=1",
        f"-I{air_dir / 'include'}", f"-I{air_dir / 'src'}",
    ]
    for sub in ("include", "src", "src/compiler", "src/compiler/nir", "src/freedreno",
                "src/freedreno/common", "src/freedreno/ir3"):
        air_flags += ["-isystem", str(mesa_src / sub)]
    for sub in ("src", "src/compiler", "src/compiler/nir", "src/freedreno/ir3", "src/freedreno/isa"):
        air_flags += ["-isystem", str(mesa_build / sub)]

    air_objs: list[Path] = []
    if not args.skip_air:
        air_objs = [obj_dir / "air" / f"{Path(rel).stem}.o" for rel in AIR_SOURCES]

    # 4. ObjC++ front-end
    objc_flags = [
        *common, "-std=c++20", "-fobjc-arc", "-fblocks", "-Wno-deprecated-declarations",
        f"-I{objc_dir}",
        f"-I{REPO_ROOT / 'schema/include'}",
        f"-I{pm4_dir / 'include'}",
        f"-I{a830_dir / 'include'}",
        f"-I{gen_dir}",
    ]
    if not args.skip_air:
        objc_flags.append(f"-I{air_dir / 'include'}")
    else:
        objc_flags.append("-DNM_V2_NO_AIR_COMPILER=1")
    objc_obj = obj_dir / "NativeAdrenoMetalV2.o"

    tasks: list[tuple[list[str], Path, Path, list[str]]] = []
    for src, obj, extra in pm4_jobs:
        tasks.append((pm4_flags, src, obj, extra))
    for rel, obj in zip(AIR_SOURCES, air_objs):
        tasks.append((air_flags, air_dir / "src" / rel, obj, []))
    tasks.append((objc_flags + ["-x", "objective-c++"], objc_dir / "NativeAdrenoMetalV2.mm", objc_obj, []))

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = [pool.submit(compile_one, clang, src, obj, extra)
                   for clang, src, obj, extra in tasks]
        for fut in futures:
            fut.result()

    # 5. Link the MH_BUNDLE. IOGPUMetalDevice is declared by a tbd stub exactly like the
    #    Y700 metal2vulkan graphics.py did (the macOS SDK has no IOGPU.framework stub).
    frameworks_dir = work / "frameworks"
    iogpu_dir = frameworks_dir / "IOGPU.framework"
    iogpu_dir.mkdir(parents=True, exist_ok=True)
    (iogpu_dir / "IOGPU.tbd").write_text(IOGPU_TBD)

    bundle = output / "NativeAdrenoMetal.bundle"
    contents = bundle / "Contents"
    macos_dir = contents / "MacOS"
    resources = contents / "Resources"
    if bundle.exists():
        shutil.rmtree(bundle)
    macos_dir.mkdir(parents=True, exist_ok=True)
    resources.mkdir(parents=True, exist_ok=True)

    plugin = macos_dir / "NativeAdrenoMetal"
    link_objs = [str(p) for p in sorted((obj_dir / "pm4-a740").glob("*.o"))]
    link_objs += [str(p) for p in sorted((obj_dir / "pm4-a830").glob("*.o"))]
    link_objs += [str(p) for p in air_objs]
    link_objs += [str(objc_obj), str(ffi_a)]

    mesa_libs = [str(mesa_build / lib) for lib in MESA_LIBS]
    if not args.skip_air:
        for lib in mesa_libs:
            if not Path(lib).is_file():
                raise SystemExit(f"Missing Mesa archive: {lib}")
    link_tail = [
        "-F", str(frameworks_dir),
        "-framework", "Foundation",
        "-framework", "Metal",
        "-framework", "IOSurface",
        "-framework", "QuartzCore",
        "-framework", "IOKit",
        "-framework", "OSLog",
        "-framework", "IOGPU",
        "-lobjc", "-lc++", "-lSystem",
    ]
    if darwin:
        link_cmd = [*cxx, "-target", triple, "-isysroot", sdk, "-bundle", "-dead_strip",
                    "-o", str(plugin), *link_objs,
                    *([] if args.skip_air else mesa_libs + ["-lz"]), *link_tail]
    else:
        link_cmd = [linker, "-arch", args.target, "-platform_version", "macos",
                    args.min_macos, "26.1", "-syslibroot", sdk, "-bundle", "-dead_strip",
                    "-o", str(plugin), *link_objs,
                    *([] if args.skip_air else mesa_libs + ["-lz"]), *link_tail]
    run(link_cmd)

    info = dict(
        CFBundleIdentifier="org.erhai.NativeAdrenoMetal",
        CFBundleExecutable="NativeAdrenoMetal",
        CFBundlePackageType="BNDL",
        CFBundleVersion="1",
        CFBundleShortVersionString="1",
        NSPrincipalClass="NativeAdrenoMetalDevice",
        CFBundleSupportedPlatforms=["MacOSX"],
        LSMinimumSystemVersion="14.0",
    )
    (contents / "Info.plist").write_bytes(plistlib.dumps(info))
    digest = hashlib.sha256(plugin.read_bytes()).hexdigest()
    (resources / "gpu-build.json").write_text(json.dumps({
        "metal_source_sha256": digest,
        "backend": "native-metal-v2",
        "stack": "air-to-nir+pm4-a740+pm4-a830",
    }) + "\n")

    # 6. Ad-hoc sign so the bundle has a CodeDirectory + CodeResources for the trust cache.
    if darwin:
        run(["codesign", "--force", "--sign", "-", "--timestamp=none", str(bundle)])
        run(["codesign", "--verify", "--deep", "--strict", str(bundle)])
    else:
        signed = work / "signed-bundle" / bundle.name
        if signed.parent.exists():
            shutil.rmtree(signed.parent)
        signed.parent.mkdir(parents=True)
        run([signer, "sign", "--config-file", "/dev/null", str(bundle), str(signed)])
        if not (signed / "Contents/_CodeSignature/CodeResources").is_file():
            raise SystemExit("rcodesign produced no resource seal")
        shutil.rmtree(bundle)
        shutil.move(str(signed), str(bundle))

    print(f"PASS: built {bundle}")
    print(f"  plugin sha256: {digest} ({plugin.stat().st_size:,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
