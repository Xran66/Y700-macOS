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

## Optimisation candidates found while merging

1. **Refresh reporting (miaoyu's `gop.cpp` finding).** chenyuhao's
   `NativeGopDisplay::createDisplayAttributes` builds the single timing element
   from `kModes[0]`'s blanking while using `fRefreshHz` as the rate. The two
   disagree after a dynamic switch and WindowServer sees one timing ID only.
   miaoyu publishes every mode as its own `IOAVTimingElement` (timing IDs
   1000..1003, score = mode order, active mode first) and maps
   `set_digital_out_mode(timingID)` to the DPU switch. Porting that pattern
   onto chenyuhao's 5 modes/enum would make the system's own Displays pane able
   to change the rate and eliminate the `kModes[0]` descriptor mismatch.
   (Not included in this commit: it overlaps chenyuhao's sysctl-based path and
   needs an on-device test.)
2. **PPS charge-reading filter** (miaoyu `ChargeReading.h`, see table): adopt
   the `suspect` rule into `EldenStatus` so a PD/PPS sample with 9–12 mA does
   not show a near-zero charge power.
3. **Mode table duplication:** board.toml mode list is the source for the
   generated `kModes`; keep 120 Hz first (chenyuhao: 120/165/144/90/60) and do
   not re-order — miaoyu lists 120/60/90/165 but the chenyuhao order is what
   `modeIndex(forHz:)` expects.
4. **Panel variants:** the tree keeps both `boards/elden` (PP8807HB1-1) and
   `boards/erhai` (XN242 / NT36536E for miaoyu's batch); the build profile
   chooses the matching board. Do not cross-apply panel init tables.
