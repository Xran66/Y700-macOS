# Merge decisions: miaoyu114514-coder/Y700-macOS + chenyuhao0628/legion-y700-gen4-macos

Both repositories target the Lenovo Legion Y700 Gen 4 (TB322FC / TB322FU, have
identical hardware, `elden`, SM8750). They are two different ways of landing the
same board on macOS 27.3 with the v0.15.0 TurnipMetal stack. This tree is
upstream yzddmr6/onepluspad-2pro-macos **v0.15.0 (`c5dee36`)** with the
`solution` of both Y700 repositories applied.

## What was merged

1. **chenyuhao0628 patch series (the base).** The eight `patches/v0.15.0-elden/*.patch`
   (applied cleanly with `git apply` on v0.15.0) plus the companion tree:
   `boards/elden/`, `config/`, `scripts/`, `tests/`, `templates/`, `tools/`
   (EldenStatus, EldenKeyboard, EldenOta, EldenHaptics, EldenUnlock) and docs.
   This is source-level work for the full board: display/DPU/backlight, touch/pen/
   virtual keyboard, audio, power, Wi-Fi/BT/USB/DP/GPU, haptics/camera/OTA/UFS,
   build tooling and signing.
2. **miaoyu114514-coder/Y700-macOS.** That tree (v0.14.0 board layer + the
   `y700_metal/` TurnipMetal assembly scripts) is the ancestor this fork came from.
   Its v0.15.0 layer is a set of prebuilt-object binary patches, so for anything
   that chenyuhao0628 already does in source, the source version was kept and the
   binary patch discarded (see below). The one miaoyu fix that has no source
   counterpart — the AppleKeyStore empty-password unlock — was ported as source
   into `drivers/common/platform/KeyStoreStandIn.cpp`.
3. **Optimisation pass from the merge:** see "Optimisation candidates" at the end.

## Same fix present in both — which was kept and why

| area | miaoyu | chenyuhao | kept |
| --- | --- | --- | --- |
| display geometry / DPU (1904x3040, 2-LM split, UBWC, flip) | binary patches to prebuilt `DpuFlip.o` / `DpuSlices.o` / `Sm8750Dpu.o` / `NativeGopDisplay.o` | source changes in the same files + DPU UBWC 5.0 / 2-LM singlePair cursor | **chenyuhao** — readable source, testable host tests |
| panel power / on-commands | binary patch + `y700_metal/display.py` renames | `boards/elden/board.toml` panel block (PP8807HB1-1 in chenyuhao's board; the NT36536E block in miaoyu's erhai board is the other known Y700 panel batch) | **chenyuhao** for board; both panels remain in tree (`boards/erhai` keeps miaoyu's NT36536E/XN242) |
| refresh rate reporting | published all four timing elements, active mode first, distinct timing IDs + score (gop.cpp) | 5 modes, `machdep.sm8750_dpu_mode` sysctl + `elden-refreshd`; `appendTiming` uses `kModes[0]` descriptor and `fRefreshHz` | **chenyuhao** (dynamic path); **see optimisation candidate 1** |
| touch / pen / virtual keyboard | binary patches to ErhaiTouch etc. | source `Nt36536.cpp`, `EldenPen.h`, `VirtualKbdHid.h`, GENI SE4 | **chenyuhao** |
| audio (AW88461, dual mic) | binary patches (AMIC1/AMIC4, 2000 mV) | source `Aw88461.cpp`, `Sm8750AudioReach.c`, board parameters AMIC1+AMIC4 | **chenyuhao** |
| USB-C dual port | binary patch `dual.c` | source `Sm8750UsbHost` + `Sm8750Dwc3` role handling, controller witnesses | **chenyuhao** |
| torch | `torch_priv.cpp` gate: root OR active console user | `CallerPrivilege::callerPrivilege` root OR console; `sm8750-torch-set` | both equivalent → **chenyuhao source**, no need to port |
| SDHC / s2idle / sensors / rotation | binary patches | source `EldenSdhc.h`, s2idle flags, sensor pack | **chenyuhao** |
| AKS empty-password widget unlock | **present** (`y700_sdhc/aks_unlock.cpp`, `KeyStoreStandIn.o` patch): `len == 0` still checks `""` against ShadowHash and unlocks | missing: `len == 0` → `unlock(false)`, stays locked on an empty-password account | **ported miaoyu's fix into source** (this commit) |
| charge power reading (PD PPS jump-to-zero) | `ChargeReading.h` filter (suspect when mA<=15 / mV<3000, cell net fallback) | `EldenStatus.activeDisplayPowerW` uses max of inputs without filter | **open** — candidate 2 |
| menubar / status app | in-tree menubar (rotation lock, torch) | EldenStatus (richer: refreshd, charge limit, haptics, OTA, unlock plugin) | **chenyuhao** |

Detailed rule: the source-code fix always wins over a binary patch of a prebuilt
object because it survives rebuilds, can be reviewed, and has host tests. The
binary patches were only consulted to confirm intent.

## Ported from miaoyu (this commit)

* `drivers/common/platform/KeyStoreStandIn.cpp` (`unlockDevice`): after the
  existing non-empty-password path, an empty password (`len == 0`) first tries
  the already-unlocked grace path, then verifies `""` against the caller's
  ShadowHash with the existing `deviceBagUser` / `readShadowHash` /
  `passwordMatches` helpers; only a match calls `unlock(true)`. Protected
  accounts still fail. Fixes the empty-password account "widgets stay redacted"
  bug (`authentication user has empty password`).
  Verified: `platform-keystore` host test (all assertions) passes.

## Optimisation applied in this merge (second commit)

1. **Timing element matches the reported rate** — `NativeGopDisplay.cpp`
   `createDisplayAttributes`: the single timing element used to be built from
   `kModes[0]`'s blanking even when `fRefreshHz` was another mode's (e.g. after
   `sm8750-dpu-mode` selects 165 Hz, or after `vsyncAction` follows a switch).
   It now picks the `sm8750dpu::Mode` whose `hz == fRefreshHz` (falling back to
   `kModes[0]` as before when none matches).  This is the small, source-level
   part of miaoyu's "active timing first" finding; the full multi-timing-element
   publication (timing IDs 1000..1003) is still a candidate — it has to be
   wired together with chenyuhao's sysctl + `elden-refreshd` path and verified
   on device.
   Verified: `drivers/soc/display/NativeGopDisplay/tests/gop_host.cpp` →
   `ok: 2908 checks, 0 failures`.
2. **PPS charge-reading filter** — `tools/EldenStatus/EldenStatus.swift`:
   a VBUS/IBUS sample with `VBUS < 3.0 V` or `IBUS <= 15 mA` (the PD PPS
   sensor artefact miaoyu documented: 9–12 mA / ~1 V) is no longer multiplied
   into a near-zero input power; the port's power shows 0 and the battery's
   net `packPowerW` is the reading.  Same rule as miaoyu's `ChargeReading.h`
   on both USB-C ports.

## Remaining candidates (not applied here)

1. **Full multi-mode TimingElements** (miaoyu `gop.cpp`: publish every mode as
   its own IOAVTimingElement, timing IDs 1000..1003, score = mode order, active
   mode first) so the system Displays pane can change the rate directly and
   `set_digital_out_mode(timingID)` maps to the DPU switch.  chenyuhao currently
   publishes one timing and switches via `machdep.sm8750_dpu_mode` +
   `elden-refreshd`; the two must be reconciled and tested on device.
2. **Mode table ordering** — keep 120 Hz first (`boards/elden/board.toml`
   order 120/165/144/90/60) because `modeIndex(forHz:)` in `elden-refreshd`
   and the GOP `kModes[0]` default depend on it.  (miaoyu's 120/60/90/165 order
   must NOT be copied over blindly.)
3. **Panel variants** — the tree keeps both `boards/elden` (PP8807HB1-1) and
   `boards/erhai` (XN242/NT36536E for miaoyu's batch); the build profile picks
   the matching board.  Do not cross-apply panel init tables (the two panel
   batches have different DSCs and on-commands).
4. **miaoyu-only boot menu additions** (not merged): the EDL boot action
   (`ErhaiEnterEdl`, SCM dload cookie via QCOM_SCM IO_WRITE at 0x01fd9000) and
   `allow_empty_password` seed option (`image/seed_settings.py`) and the
   `ERHAI_PRODUCT_CACHE` env override / TCG QEMU fallback.  They are build-host
   or emergency-menu conveniences — not part of the normal boot path.  v0.15.0
   already has Android/Fastboot menu actions.

## Provenance note

`patches/v0.15.0-elden/` is kept byte-for-byte as chenyuhao0628's series (the
test suite reads it for regression invariants).  The working tree starts from
v0.15.0 + that series; later merge fix-ups (the AppleKeyStore port, the two
optimisations above, gate scoping) are source edits on top of it, not appended
to the patch files.  `docs/MERGE_OWNED_FILES.txt` lists the files the merge
owns for the docs/privacy gate.
