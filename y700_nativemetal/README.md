# Y700 NativeMetal (Adreno 830) integration

This directory switches the Y700 macOS graphics stack from the prebuilt
`metal2vulkan` + Mesa Turnip bundle to the direct **AIR -> NIR -> IR3 -> PM4**
NativeMetal stack (`native-metal/`):

- `native-metal/objc/NativeAdrenoMetalV2` — arm64e Objective-C++ Metal plugin
- `native-metal/rust/native-metal-v2-ffi` + `metal-plan` + `backend-xnu-adreno`
- `native-metal/cpp/pm4-a740` (A740 C ABI) and the same sources compiled with
  `-DNM_PM4_TARGET_A830=1` (`nm_pm4_a830_*`, Gen8 registers) plus
  `native-metal/cpp/pm4-a830` descriptor packer
- `native-metal/cpp/air-to-nir` against patched Mesa `85fda3b` static compiler archives

## Build the arm64e bundle (GitHub Actions / macOS)

`.github/workflows/native-metal.yml` runs on `macos-latest`:

1. `native-metal/tools/build_mesa_macos.py` — builds the pinned Mesa static
   compiler archives for `arm64e-apple-macos14.0` (4 patches from
   `native-metal/patches/mesa-a830/`).
2. `native-metal/tools/build_bundle_macos.py` — compiles the ObjC++ front-end,
   Rust FFI (`arm64e-apple-darwin`, nightly `-Zbuild-std`), pm4-a740/a830 and
   air-to-nir, links `NativeAdrenoMetal.bundle` and ad-hoc signs it.
3. Uploads the bundle artifact `NativeAdrenoMetal-bundle`.

The same workflow also runs the host regression suite (schema + Mesa pin +
Rust tests + pm4-a830 ASan/UBSan tests) on Ubuntu.

On a Linux host the same bundle can be cross-compiled in the build container
`ghcr.io/yzddmr6/erhai-macos-build:72bd104aabefd5bd`
(`native-metal/tools/build_mesa_macos.py` then `build_bundle_macos.py` with the
macOS SDK mounted at `/macos-sdk`); the exact commands used on 2026-12-24 are in
[`../HANDOFF.md`](../HANDOFF.md) §3.3. Kernel-side `Sm8750Gpu` kext sources can
also be recompiled locally — see [`kext/README.md`](kext/README.md).

## Package the flash set

Download the `NativeAdrenoMetal-bundle` artifact and run:

```sh
python3 y700_nativemetal/build_image.py --bundle /path/to/NativeAdrenoMetal.bundle
```

It rebuilds the project volume/BOOT.BIN with the NativeMetal bundle, then
`y700_input/build_input.py` produces the Y700 landscape BOOT.BIN, and finally
packages `y700_nativemetal/candidate/`:

| File | Purpose |
| --- | --- |
| `BOOT.BIN` | ESP `EFI/DARWIN/BOOT.BIN` (project image + kernel collection + trust cache) |
| `esp-nativemetal.sparse` | 1 GiB ESP FAT32 (hidden sectors = 41467904) as Android sparse |
| `boot-elden-v4.img` | `boot_a`/`boot_b`: raw standalone kernel in an Android v4 header (1584-byte header, `signature_size=0`, **no AVB footer**) |
| `flash.sh` | `fastboot flash boot_a/boot_b/macos_esp` + `set_active a` |

Boot format note: the Y700 ABL rejects `boot-hook.py --no-android` v2 images
when flashed to `boot_a`/`boot_b` (they only work with `fastboot boot`). The
persistent image is the elden-style layout: `mkbootimg` v3 header relabelled to
v4 (`header_size=1584`, `header_version=4`, `signature_size=0`) with no AVB
footer. See [BOOT_IMAGE.md](BOOT_IMAGE.md) for the exact header field table,
standalone-kernel layout (Stage0 + BootShim), `mkbootimg` relabel commands,
verification and pitfalls. `bootimg.py` is the shared packer:

```sh
python3 y700_nativemetal/bootimg.py build     # compose from /root/y700-build -> candidate/boot-elden-v4.img
python3 y700_nativemetal/bootimg.py inspect y700_nativemetal/candidate/boot-elden-v4.img
python3 y700_nativemetal/bootimg.py extract --image boot-elden-v4.img --output standalone.Image
python3 y700_nativemetal/bootimg.py wrap --kernel standalone.Image --output boot-elden-v4.img
```

`build_image.py` calls `bootimg.build_boot_image()`; rebuilding the boot image
is only needed when the standalone kernel (`stage0.bin` / `boot-esp-persistent.img`)
changes — bundle, kext and boot-arg changes live in `BOOT.BIN` (ESP).
