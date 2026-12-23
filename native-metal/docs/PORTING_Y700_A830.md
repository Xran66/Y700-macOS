# NativeMetal on Lenovo Y700 4th gen (TB322FU, SM8750, Adreno 830)

Status: port started on branch `port/y700-a830` from upstream `7b8620c`.
Scope: replace the current Y700 `metal2vulkan` + Mesa Turnip runtime with the
direct `AIR -> NIR -> IR3 -> PM4` NativeMetal stack, keeping the existing
fastboot/boot and recovery path intact.

## 1. Target facts (transcribed from `Y700-macOS/y700-macos`)

| Item | Value | Source |
| --- | --- | --- |
| SoC / GPU | SM8750 / Adreno 830 (Gen8) | `Sm8750GpuInputs.h` |
| Chip ID | `0x44050001` (`qcom,adreno-44050001`) | `Sm8750GpuInputs.h:25` |
| GMEM | 12 MiB at `0x04000000` (64 MiB aligned) | `A830Regs.h` |
| UBWC | version 5, hbb 16, swizzle 6, macrotile mode 1, min access 32 B | `A830Regs.h` |
| UCHE trap | `0x0001FFFFFFFFF000` | `A830Regs.h` |
| CPU page | 4 KiB (`NativeAdrenoABI`, 4K pages) | `NativeAdrenoABI.h` |
| Kernel GPU driver | `Adreno830` (Shad0w23333 lineage) + `ArmSmmu4K` + `AdrenoPM4` | `drivers/soc/gpu/Sm8750Gpu` |
| Kernel ABI | `NativeAdrenoABI` version 2, methods **1..16** dispatched only (`Query..BoImport`; no `SetPriority` 17, no manifest/surface/sync methods). Read-only `'FN'` fence page (`NativeAdrenoFencePageType=0x464E`, magic `'FNC1'`, version 2, 24 B) via `clientMemoryForType`; `Query.flags` = `HostImport(1) \| GpuPrivate(4)` | `NativeAdrenoABI.h`, `NativeAdrenoUserClient.cpp`, `NativeAdrenoPublish.cpp` |
| Display | SM8750 DPU 12.0 via `Sm8750Dpu` / `NativeGopDisplay`; rotated 270° | `drivers/soc/display` |
| OS profile | macOS 27.3 (`26C5035r`), arm64e | Y700 repo |
| Existing Metal path | `metal2vulkan` + Mesa Turnip (`userland/metal`, `userland/turnip`) | Y700 repo |
| Mesa pin (Y700) | `5595ee94083734fd7d065b17fe5495110f9cbfe1` | `pins/kernel-build.lock.toml` |
| Mesa pin (NativeMetal) | `85fda3b36405bcaea8bffc64aa4f2651dc90770d` | `manifests/mesa_pin.json` |

Both Mesa pins contain the A830 (`0x44050001`) device description and a8xx
device properties (`src/freedreno/common/freedreno_devices.py`), so the
compiler side already has a Mesa IR3 backend for the chip.

## 2. Upstream NativeMetal assumptions vs Y700

| Area | NativeMetal (upstream) | Y700 | Work |
| --- | --- | --- | --- |
| Chip | A740 `0x43050a01`, A750 `0x43051401` | A830 `0x44050001` | New `AdrenoProfile`; route every hardcoded A740 constant through it |
| GMEM | 3 MiB at `0x01000000` | 12 MiB at `0x04000000` | Planner/GMEM tile calculator must use profile + `DeviceInfo` |
| UBWC | version 4 | version 5 | New UBWC 5.0 metadata/layout rules in `metal-plan` and `pm4` |
| Tiling limits | `tile_align_w=96`, `tile_align_h=32`, `num_ccu=6` (A740) | A830: same Mesa gen8 values (`96/32/6`, 3 slices) | Validate against `freedreno_devices.py`; keep runtime facts |
| VA / IOVA aperture | fixed A740 constants in Rust | Y700 `Query`/`GetDeviceInfo` reports board-selected aperture (`pagani-gpu-va`, 4/16/64/512 GiB modes); default macOS `paging` uses its own mode | Backend already calls `GET_DEVICE_INFO`; remove fixed VA defaults from non-test paths |
| BO limit | `NativeAdrenoAbiMaxBoBytesShift = 28` (256 MiB) upstream A740 header | same shift in A830 header; `BoAlloc` still bounded by `Query.max_bo_bytes` | Validate client window/limit handling; no kernel change for bring-up |
| Submission ABI | Method 19 `SubmitManifest`, Method 21 `SubmitManifestFlex`, scoped imports, status page, owned-coherent flags | `NativeAdrenoABI.h` ends at `NativeAdrenoMethodBoImport = 16`; `NativeAdrenoUserClient::dispatch` handles only methods 1..16 and returns `kIOReturnUnsupported` for anything else. There is no Method 17 `SetPriority`, no Method 19/20/21 manifest/surface-gen, no scoped-import flag, and no surface/sync family (`SyncCreate`..`BoImportSurface` exist only in a different A830 driver tree, not this Y700 kernel) | Host gates every A740-only manifest/scoped/method-17 path on `a740_protocol` (A7xx only); A830 uses plain Method 5 `Submit` (`NativeAdrenoAbiSubmit`, up to 128 IBs) |
| `Query.flags` dialect | `HostImport=1`, `OwnedCoherent=2`, `MemoryPressure=4`, `SubmitManifest=8`, `SubmiManifestSeed=16`, `StatusPage=32`, `ManifestFlex=64`, `ImportRwCoherent=128`, `ImportUncachedProbe=256` | Only `HostImport=1` and `GpuPrivate=4` (`NativeAdrenoParamsGpuPrivate`); bit 1 unused; bit 2 is **not** `MemoryPressure`; bits ≥3 never set (`NativeAdrenoUserClient::query`) | Host gates all A740-only flag interpretations on `a740_protocol`; A830 has its own `a830_params_flags` (`HOST_IMPORT\|GPU_PRIVATE`) and `memory_pressure_active()` is false for A830 so `GpuPrivate` cannot trigger IB-pool purges |
| Status page | 64-byte `'ADRS'` seqlock record | No A740 status page. Y700 kernel exposes a 24-byte read-only fence page at `clientMemoryForType('FN')` = `0x464E`, magic `'FNC1'` (`0x464E4331`), version 2: `{magic, version, retired, flags, epoch, reserved}`; `retired` is the latest retired 32-bit CP fence seqno, `flags` = `LOST(1)/POLLING(2)/RECOVERING(4)`, `epoch` bumps on loss/recovery. Fences are raw 32-bit sequence numbers (`atOrAfter(a,b) = a-b < 0x8000_0000`, zero reserved) | Host maps `'FNC1'` for A830 (`map_fence_page`/`unmap_fence_page`) and uses it for zero-trap `status_page_fence_retired` / `try_fast_wait_fence` / `poll_status`; any non-zero flag or epoch change falls back to kernel `WaitFence`/`GetStatus` |
| Queue priority | `SetPriority` Method 17 | does not exist (methods stop at 16) | Host `set_priority` is a local `Ok(())` no-op on A830 (no tunnel call) |
| `GetSurfaceGen` | Method 20 | does not exist on Y700 A830 (no method above 16) | Host never issues it on A830; presentation keeps using IOSurface / `NativeGOPWire` handoff path |
| Display handoff | `GopFramebuffer` handoff with bidirectional GPU/DPU fences (SM8550 DPU 9.0) | `Sm8750Dpu` + `NativeGopDisplay` (DPU 12.0, zero-copy IOSurface flip) | Phase 3: connect NativeMetal scanout to Y700's DPU client/fences, not upstream GopFramebuffer names |
| Build | macOS 27 + Xcode macOS SDK, Mesa static archives pinned to 85fda; Rust nightly with build-std; bundle `NativeAdrenoMetalV2` | Y700 builds in its own container/tooling; existing bundle/trust-cache paths | Phase 5: adapt `build-adreno-metal-*` style scripts to Y700 profile; keep Turnip driver installed as fallback |
| Compiler gates | `nm_air_compiler_create` accepts only 740/750; A7xx assumptions throughout `ir3_pipeline.cpp` (`mad.f16`, early preamble, descriptor set layout, `r48.x` sysvals) | A830 is A8XX: different availability of features, e.g. FP16 subnormal handling note in `ir3_pipeline.cpp`, preamble/const rules | Phase 0/1: allow chip ID, run corpus + `ir3-disasm -c 0x44050001`, fix A7xx-only branches |
| PM4 | `cpp/pm4-a740` (emitter + UBWC4 + descriptors + GMEM) hardcodes A740 register layout/packet state | Gen8 register/state layout | Phase 2/3: new `pm4-a830` emitter with A8XX register names generated from Mesa's `a6xx.xml`; reuse generic packet/IB writer; derive command streams from Mesa Turnip A830 emission |
| Tests | host `verify_schemas.py`, `run_cpp_tests.py`, Rust workspace tests, AIR corpus tests | Linux host + device serial shell + fastboot rollback | Host tests now use Fedora `g++`; `libasan.so.8` missing and `harness-host` needs `-fPIC`-clean link — fix test env locally before relying on gates |

## 3. Porting phases and exit criteria

### Phase 0 — profile + host baseline (this branch)
- Add `AdrenoProfile`/`AdrenoGeneration` to `native-metal-schema`
  (A740/A750/A830 facts; `ADRENO830_CHIP_ID = 0x44050001`).
- Keep `is_supported_adreno_chip` conservative until every consumer uses the
  profile (no accidental A830 boot with A740 tiling).
- Document target facts and delta.
- Exit: `cargo test -p native-metal-schema` passes; upstream host checks have a
  documented local invocation (`libasan` issue worked around with clang/ASan
  or `RUSTFLAGS` PIC for `harness-host`).

### Phase 1 — runtime profile everywhere (no GPU execution yet)
- Replace A740 constants in `schema/rust/resource.rs`, `metal-plan/layout.rs`,
  `rust/backend-*`, `native-metal-v2-ffi` with `AdrenoProfile` lookups keyed by
  `GetDeviceInfo.chip_id` / runtime `DeviceInfo` fields.
- Parameterize UBWC layout selection (`ubwc_version` 4 vs 5) and GMEM base/size
  in planner, descriptors, and allocation alignment.
- Add A830 mock transport profile and tests covering `Query`/`GetDeviceInfo`,
  BO alloc/map/import, plain `Submit` fallback (no manifest/status page).
- Exit: all host unit tests pass for both A740 and A830 profiles; FFI structs
  still validate against frozen schemas.

### Phase 2 — kernel ABI and scheduler parity
- Y700 `adreno830` `NativeAdrenoABI.h` version 2 implements **only methods 1..16**
  (`Query`, `BoAlloc`, `BoMap`, `BoFree`, `Submit`, `WaitFence`, `GetTimestamp`,
  `GetStatus`, `SetMetadata`, `GetMetadata`, `CreateQueue`, `CloseQueue`,
  `BoCpuMap`, `BoCpuUnmap`, `GetDeviceInfo`, `BoImport`); `dispatch` returns
  `kIOReturnUnsupported` for anything else. (The `SyncCreate`/`SyncExport`/
  `SubmitSync`/`Bo*Surface` methods and the `'A83S'` 32-byte status page exist
  in a separate A830 driver tree, not this Y700 kernel.)
- `Query.flags` is `HostImport(1) | GpuPrivate(4)`; bit 2 is `GpuPrivate`, not
  A740 `MemoryPressure`, and bit 1 (`OwnedCoherent`) is unused. Host backend
  gates all A740-only masks/methods on `a740_protocol` (A7xx only), keeps a
  separate `a830_params_flags`, treats A830 owned BOs as non-coherent (explicit
  cache maintenance), and never reads bit 2 as memory pressure.
- Fence page: Y700 exposes `clientMemoryForType('FN')` = `0x464E`, magic
  `'FNC1'`, version 2, 24 bytes `{magic, version, retired, flags, epoch,
  reserved}`. `retired` is the latest retired 32-bit CP fence sequence number;
  `flags` = `LOST|POLLING|RECOVERING`; `epoch` bumps on loss/recovery. Host maps
  it on A830 and uses `retired` + `atOrAfter()` for zero-trap retire/wait/poll
  fast paths, falling back to kernel `WaitFence`/`GetStatus` on any flag or epoch
  change.
- `set_priority` (Method 17) does not exist on Y700; host no-ops locally on A830.
  The build uses plain Method 5 `Submit` (up to 128 IBs); no manifest/scoped-import
  fast path exists or is needed.
- Exit: alignment with `backend-xnu-adreno` handshake/mock tests (done: A830 mock
  profile/alloc/plain-submit, dialect gate, FNC1 fast retire/poll) and on-device
  Query/fence-page run through Y700 serial shell when available.

### Phase 3 — AIR -> NIR -> IR3 compiler for A8XX
- Add `NM_AIR_CHIP_ADRENO_830 = 0x44050001`, relax compiler-create gate.
  (Done 2026-12-23: accepts `0x44050000` and KGSL `0x44050001`, expected `fd_dev_gen` 8 for
  A830 vs 7 for A740/A750; stub compile + non-Mesa unit subset PASS. Full Mesa 85fda3b
  build/link and `ir3-disasm` still pending on this offline host.)
- Decide Mesa pin: `85fda3b` already has A830 entry; verify `ir3_shader_get_variant`
  and `ir3_disasm` for `-c 0x44050001`; diff A7xx-specific comments/branches in
  `ir3_pipeline.cpp` (FP16 subnormals, early preamble, sysval register
  allocation, shared memory limits, descriptor layout).
- Run existing corpus tests; add A830 `ir3-disasm -c 44050001` gate.
- Exit: corpus compiles to IR3 without A740-only assumptions; no A7xx register
  constants leak into A830 shaders.

### Phase 4 — PM4 emitter for Gen8
- Fork `cpp/pm4-a740` -> `cpp/pm4-a830` (keep A740 tests green).
  (Done 2026-12-23: `cpp/pm4-a830` imported; a8xx generated headers bit-exact via
  `verify_mesa_pin.py`; ASan/UBSan suite PASS 76/76; cffdump decode pending host binary.)
- Reuse `IbWriter`, schema/FFI batch format, and generic packet encoder;
  regenerate A8XX register headers/enums from Mesa's `a6xx.xml` (pin shared with
  Mesa) and replace A740 state groups (`CP_SET_DRAW_STATE`, raster/blend/depth/
  texture/sampler descriptors, GMEM/UBWC5 metadata).
- Cross-check emitted streams against Turnip A830 command buffers and
  `cffdump`; add offline golden/round-trip tests.
- Exit: sysmem/GMEM clear, draw, blit, MSAA4, YUV and UBWC5 scanout descriptors
  match hardware expectations in isolated submissions.

### Phase 5 — display/scanout and bundle
- Wire backend scanout to Y700 DPU (`Sm8750Dpu` IOSurface flip + fences);
  replace upstream `GopFramebuffer`/SM8550 assumptions with Y700 equivalents.
- Build arm64e `NativeAdrenoMetalV2` bundle and GL compiler only if needed;
  stage into Y700 payload, trust cache/signing, and selectable backend
  (`--gpu-backend` equivalent) with Turnip fallback.
- Bring-up on device: boot to login window, SMMU fault check, desktop, Metal
  test apps; preserve fastboot recovery and working boot image backups.
- Exit: desktop + simple Metal app on A830 NativeMetal with zero SMMU faults;
  documented performance metrics vs current Turnip path.

## 4. Known risks / blockers

1. **PM4 Gen8 emitter** is the largest unit of work: ~27k lines of A740-specific
   emitter/descriptors/UBWC/GMEM code; Gen8 register/field changes must be taken
   from Mesa's A8XX definitions, not guessed.
2. **UBWC 5.0 layout**: planner and descriptor packer currently encode UBWC 4.0;
   wrong metadata/stride produces silent corruption or SMMU faults. Validate
   against Mesa/Turnip A830 formulas first.
3. **Kernel ABI gap**: Method 21 manifest/scoped imports are the fast path;
   fallback Method 5 works functionally but costs extra CPU and may limit
   zero-copy surface imports/perf targets.
4. **Compiler A7xx assumptions**: simply accepting chip ID is not enough;
   `ir3_pipeline.cpp` contains explicit A740 comments (FP16 FTZ vs A8XX,
   preamble, `sysval` regs). Need corpus and disassembly checks.
5. **Test environment**: local Linux `g++` lacks `libasan.so.8`; Rust
   `harness-host` staticlib needs PIC flags. Fix host test invocation before
   trusting ASan/UBSan gates.
6. **Device availability**: USB serial (`/dev/ttyACM1`) is currently
   disconnected; keep all work host-side until device is available, and use
   only boot images verified by the Y700 repo's build/signing pipeline.

## 5. Immediate next actions

1. Finish profile plumbing in `schema` and `metal-plan` (parameterize hardcoded
   A740 constants).
2. Add A830 mock device-info/transport test and keep A740 tests unchanged.
3. Make host `verify_schemas.py` / `cargo test` runnable on this machine.
4. Fetch Mesa 85fda3b and compile one trivial AIR shader for chip `0x44050001`
   with `ir3-disasm -c 0x44050001` to prove the compiler path before touching PM4.

## Progress 2026-12-23 — Phase 3/4 integration (host-verified)

- `cpp/pm4-a830` imported from reference delta (`include/`, `src/`, `tests/`, `tools/`).
  `cpp/pm4-a740/third_party/mesa-registers/generated/` now also holds `a8xx_descriptors.xml.h`,
  `a8xx_enums.xml.h`, `a8xx_perfcntrs.xml.h`; added to `manifests/mesa_pin.json` and
  `tools/verify_mesa_pin.py` GEN_SPECS. `python3 tools/verify_mesa_pin.py` → PASS: all 14 Mesa XML
  headers bit-exact reproduced from pin `85fda3b36405bcaea8bffc64aa4f2651dc90770d`.
- `schema/include/native_metal/resource_contract.h`: added `NM_ADRENO830_*` constants
  (`CHIP_ID=0x44050001` Y700 kernel, `CHIP_ID_RAW=0x44050000` Mesa/board alias, GMEM 12 MiB at
  `0x04000000`, UBWC 5, 6 CCU / 3 slices, VA defaults `0x20000000/0xE0000000`, tile align/max,
  4 KiB page). Existing macros untouched. `verify_schemas.verify_json_schemas` PASS (4 schemas,
  35 structs, 0 implicit padding); C11 header compile and C++ `schema_layout_test` PASS.
- `python3 cpp/pm4-a830/tools/run_pm4_a830_tests.py` → C11 header check + clang++ 22 ASan/UBSan
  test PASS **76/76 checks** (compute+blit IB 311 dwords, graphics 3D IB 459 dwords). `.rd` export
  uses `NM_ADRENO830_CHIP_ID_RAW` (0x44050000) to match Mesa/cffdump. `cffdump` decode step skipped
  (host `build/mesa-host-85fda3b36405/.../cffdump` absent).
- `cpp/air-to-nir` A830 acceptance ported onto newer v121 tree (no overwrite of existing logic):
  - `include/air_to_nir/air_to_nir_cabi.h`: `NM_AIR_CHIP_ADRENO_830=0x44050000`,
    `NM_AIR_CHIP_ADRENO_830_KGSL=0x44050001`; `NM_AIR_REFL_PREAMBLE_CONSTS=1u<<29` and
    `NM_AIR_REFL_QCTDD10982019_PVTMEM2X=1u<<30` (bits 22/23 already taken by `CS_HAS_BARRIER` /
    `FS_NO_SIDE_EFFECTS` in this tree).
  - `src/air_to_nir_cabi.cpp`: `nm_air_compiler_create` accepts 740/750 and both 830 ids; Mesa path
    checks expected gen (8 for 830, 7 otherwise); A830 keeps Mesa props defaults (no early-preamble /
    preamble-const overrides), A740/A750 branches unchanged; revision string appends `+a830`.
  - `src/air_cache.cpp`: already keyed on `nm_air_compiler_chip_id(compiler)` (nonzero) with 740
    fallback at lines 1442-1444 — no change needed; 740/750/830 caches isolated.
  - `src/ir3_pipeline.cpp`: wavesize forces `IR3_SINGLE_ONLY` when
    `!compiler->info->props.supports_double_threadsize`; reflection sets `PREAMBLE_CONSTS` from
    `load_shader_consts_via_preamble` and `QCTDD10982019_PVTMEM2X` from
    `props.QCTDD10982019_double_pvtmem_size` (uses `if constexpr (requires ...)`, gen==8 fallback).
  - `tools/nm_air_precompile.cpp`: `--chip` accepts `a830|A830|830` and
    `a830kgsl|A830_KGSL|A830KGSL|830kgsl`.
  - Host checks: stub-mode `g++ -std=c++20 -O2 -Wall -Wextra -Werror -c` PASS for
    `air_to_nir_cabi.cpp`, `air_cache.cpp`, `ir3_pipeline.cpp`, `nm_air_precompile.cpp`;
    `test_air_v6_unit` non-Mesa subset PASS (new A830_KGSL create OK + bogus chip rejected).
    Full Mesa 85fda3b compile/link and `ir3-disasm` NOT run offline (no Mesa sources/binaries here).
- `patches/mesa-a830/`: copied 4 Mesa patches (`0001-freedreno-a830-QCTDD10982019-double-pvtmem-size`,
  `0002-ir3-array-to-ssa-follow-chained-removed-phis`, `0003-ir3-nir-opt-preamble-promote-load-global`,
  `0004-darwin-host-freedreno-tools-build`). Reference plan copied to
  `docs/A830-IPADOS27-REFERENCE-PLAN.md`.

**Unresolved / not verified:** full Mesa 85fda3b compile+link with the new `supports_double_threadsize`
/ `QCTDD10982019_double_pvtmem_size` mesh (requires Mesa sources + applying `patches/mesa-a830` and
building host libs), `ir3-disasm -c 0x44050000` acceptance run (needs compiled `ir3-disasm` and
Metal corpus), and `cffdump` decode of the `.rd` streams (needs host Mesa build).

## Progress 2026-12-23 — Mesa 85fda3b host build on Linux (host verification only)

> Note: this Mesa host build is **test/verification infrastructure** for the A830
> compiler + PM4 emitter (`ir3-disasm`, `cffdump`). It is not shipped to Y700;
> the device runtime target remains NativeMetal (AIR -> NIR -> IR3 -> PM4)
> replacing `metal2vulkan` + Turnip.

- Added `tools/build_mesa_host.py` (ported from the reference delta, Linux-adapted):
  patches read from `patches/mesa-a830/000*.patch`, `--mesa-git` or `--fetch`
  (shallow `git fetch --depth 1` of pinned `85fda3b36405`), auto-detects
  `build/.mesa-venv/bin` (meson/mako/pyyaml/packaging), `--wrap-mode=nodownload`,
  and renames failed/stale build dirs instead of deleting.
- Fedora 44 host prerequisites installed: venv `build/.mesa-venv`
  (meson 1.13.1, mako 1.4.3, PyYAML, packaging) plus system RPMs
  `libarchive-devel`, `lua-devel` (Lua 5.4), `libxml2-devel`
  (needed for `cffdump`; without them Mesa silently skips `decode/`).
- Mesa `85fda3b36405` fetched from `gitlab.freedesktop.org` and patched with
  `patches/mesa-a830/0001..0004` (all apply cleanly on Linux). Built
  `libnir.a`, `libfreedreno_ir3.a`, `libir3encode.a`, `libir3decode.a`,
  `libfreedreno_common.a`, `libisaspec.a`, `libcompiler.a`, `libmesa_util*.a`,
  `libblake3.a`, `ir3-disasm`, `cffdump`. (`build/mesa-host-85fda3b36405/build`
  points at the build dir; `-lzstd` is required when linking `libmesa_util.a`.)
- `ir3-disasm -c 44050000 -x 0300000000000000` -> `0[03000000_00000000] end`.
- `python3 cpp/pm4-a830/tools/run_pm4_a830_tests.py` now auto-discovers the
  host `cffdump`: **69/69 decode assertions green** —
  `compute_blit_a830` 0 errors, 49 PKT7 / 70 PKT4 writes, 28/28 A830 tokens;
  `graphics_3d_a830` 0 errors, 49 PKT7 / 74 PKT4 writes, 41/41 A830 tokens.
- Ported `cpp/air-to-nir/tests/test_air_a830.cpp` and
  `cpp/air-to-nir/tools/run_a830_air_tests.py` (added `--metallib` so Linux
  hosts can reuse a prebuilt metallib without `xcrun metal`, `--cxx`,
  and Linux `-lzstd`). Fixed missing prototype `nm_air_compiler_chip_id` in
  `air_to_nir_cabi.h` (was defined in `.cpp` and only forward-declared locally
  in `air_cache.cpp`).
- Real Mesa runtime probe (`clang++` linked against patched Mesa 85fda3b):
  `nm_air_compiler_create(0x44050000)` and `(0x44050001)` return OK with
  `has_mesa_backend=1` and correct chip-id getter; `0xdeadbeef` rejected with
  `NM_AIR_ERR_UNSUPPORTED_CHIP`; revision string ends `...85fda3b...+a830`.
  `test_air_a830.cpp` compiles clean in Mesa mode.
- `run_air_tests.py` improvements: ASan-capable C++ compiler auto-detect
  (`CXX`/g++/clang++ — Fedora g++ lacks `libasan.so.8`), default Mesa host
  discovery under `build/mesa-host-85fda3b36405`, `--chip` for `ir3-disasm`
  (A830 = `44050000`), `--stub-only` without metallibs, `-lzstd`.
  `precompile_corpus.py`: same default Mesa host path + `CXX` env + `-lzstd`.
- `python3 cpp/air-to-nir/tools/run_air_tests.py --stub-only` PASS;
  `python3 tools/verify_mesa_pin.py` PASS (14/14 headers bit-exact).

**Still not runnable on this host:** live AIR->IR3 compile needs real Apple
`.metallib` inputs (no `xcrun metal` and no golden-capture corpus present here);
the A830 test binary itself builds/links clean. Remaining device stages
(Phase 5: Sm8750Dpu/NativeGopDisplay scanout, arm64e bundle, trust-cache
signing, on-device validation with Turnip fallback) still pending; serial
`/dev/ttyACM1` offline.

## Progress 2026-12-23 — A830 production emitter 3D path + descriptor dispatch

> Goal unchanged: replace Y700's `metal2vulkan` + Mesa Turnip runtime with
> NativeMetal (AIR -> NIR -> IR3 -> PM4). Mesa host build remains verification
> infrastructure only.

- **A830 production emitter (`cpp/pm4-a740` compiled with `-DNM_PM4_TARGET_A830=1`)**:
  - `emit_a830_bin_size()` (13 CRB: `TPL1_BIN_SIZE`, `TPL1_A2D_BIN_SIZE`, `SP_BIN_SIZE`,
    `RB_MRT_GMEM_DIMENSION[0..7]`, `RB_DEPTH/STENCIL_GMEM_DIMENSION`) and
    `emit_a830_vpc_gmem_bufs()` (9 CRB: `VPC_ATTR_BUF_GMEM_SIZE/BASE`, `VPC_POS_BUF_GMEM_SIZE/BASE`,
    `VPC_BV_POS_BUF_GMEM_BASE/SIZE`, `PC_*_BUF_GMEM_SIZE`) wired into sysmem begin, GMEM binning
    pass begin, GMEM tile begin and pass epilogue.
  - 3D A8XX register differences fixed per Mesa `85fda3b` Turnip: per-viewport
    `RB_VIEWPORT_ZCLAMP_MIN_REG/MAX_REG[0..15]`, removal of `TPL1_MSAA_SAMPLE_POS_CNTL` and
    `VPC_*_V2` registers, Gen8 `RB_CCU_CACHE_CNTL` 4 KiB-unit offsets (GMEM depth `0x9CC000`
    FULL / color `0xB4C000` EIGHTH; SYSMEM depth `0x870000` FULL / color `0x9F0000` FULL),
    field removals in `GRAS_SC_CNTL`/`GRAS_SC_BIN_CNTL`/`RB_CNTL`/`GRAS_SU_CNTL`/`SP_PS_WAVE_CNTL`,
    `RB_DEPTH_CNTL.o_depth_01_clamp_en`, and new Gen8 registers `RB_PS_CNTL`, `PC_VS_INPUT_CNTL`,
    `GRAS_RAST_CNTL`, `GRAS_SU_STEREO_CNTL`, `SP_MRT_BLEND_CNTL_REG[i]`.
  - Threadsize: compute state encodes `THREAD128` (dual-wave dispatch), FS forces `THREAD64`;
    `SP_PS_WAVE_CNTL` writes only `varyings`.
  - Tests: `run_a830_prod_emitter_test.py` PASS (11 cffdump tokens);
    `run_a830_3d_emitter_test.py` PASS — GMEM UBWC4 (2560x1440, 4 draws, 3 viewports,
    HW VSC binning pass with IB2 enabled) + SYSMEM TILE6_3 depth (512x512) passes emit
    2178 dwords across 2 segments; cffdump clean with 39 tokens including
    `RB_VIEWPORT_ZCLAMP_{MIN,MAX}[0..2]`, `VSC_BIN_SIZE: { BINW = 864 | BINH = 1440 }`,
    `VSC_EXPANDED_BIN_CNTL: { NX = 3 | NY = 1 }`, `VSC_PIPE_CONFIG[0..2]` and
    `VSC_BINNING_START/END`; A740 `pm4_a740_test` regression PASS (ASan/UBSan clean).
    (Runtime `hw_vsc_disabled()` still gates VSC to A750; the test enables it through
    `NATIVE_METAL_DISABLE_HW_VSC=0` until on-device validation.)
- **A830 descriptor packer extended (`cpp/pm4-a830/src/descriptors_a830.cpp`)**:
  - `nm_a830_pack_buffer_u8_descriptor`, `nm_a830_pack_null_texture_descriptor`, explicit UBWC5
    sub-view (`explicit_ubwc` or `ubwc_flag_va != 0`), 248-slot map aligned with the A740 front-end.
  - `run_pm4_a830_tests.py` PASS: 112/112 checks, cffdump 69/69 decode assertions green.
- **ObjC++ front-end chip dispatch (`objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm`)**:
  - Added `nm_v2_pack_*` wrappers selecting `nm_a830_pack_*` for chip ids `0x44050001`/`0x44050000`
    vs `nm_a740_pack_*` otherwise; all 29 descriptor pack call sites converted (textures, samplers,
    UBOs, SSBOs, u8 buffers, null texture/sampler, Tier-2 heaps, commit-time argbuf patches, CS/GFX
    pipeline binds). `tools/run_objc_tests.py` now compiles/links `descriptors_a830.cpp` with
    `-I cpp/pm4-a830/include`.
  - Host limitation: ObjC++ front-end cannot be compiled on Linux (Metal SDK required); the
    dispatch wrapper translation was compile-checked standalone and the A830 packers are covered
    by the ASan/UBSan host tests.
- **Rust regression**: `cargo test -p native-metal-schema -p metal-plan -p backend-xnu-adreno
  -p backend-linux-msm -p native-metal-v2-ffi --lib` all green (schema 6 / metal-plan 52 /
  backend-xnu-adreno 26 / backend-linux-msm 2 / ffi 42).

**Remaining**: on-device validation of A830 HW VSC binning before un-gating it from A750-only in
`hw_vsc_disabled()`; Phase 5 device stages (Sm8750Dpu/NativeGopDisplay scanout, arm64e bundle,
signing, on-device validation); serial `/dev/ttyACM1` offline.
