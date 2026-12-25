# Developer & Agent Guide (`TB322FC` / `elden`)

[中文版](DEVELOPERS.zh.md) · [README](../README.en.md) · [SECURITY](../SECURITY.md)

This repository enforces hardware invariants via **executable configs, pre-flash gates, and unit tests** rather than prose documentation. Read the structured truth files below directly instead of searching for narrative docs.

## Single Source of Truth Map

| File | Purpose |
| --- | --- |
| [`boards/elden/board.toml`](../boards/elden/board.toml) + [`gop.toml`](../boards/elden/gop.toml) | Verified TB322FC hardware spec: panel (`CSOT PP8807HB1-1` `1904×3040` / 16:10 HiDPI, `v0.15.0` `gop.toml`), dual USB-C thermistors (`0x747`/`0x147`), sensors (`CB3`, `a-x+y-z`), RTC (`0xb0`), SIP (`lp-sip0=0x6f` + `lp-sip1/2/3=1` + `lp-smb1=1`), WCD9395 capture, camera `WL2868C`/`GC08A8`/`S5KJNS` |
| [`config/elden_config.toml`](../config/elden_config.toml) | Partition LBAs (`sda1..sda15` redlines, `sda17..sda19` macOS layout), AVB green-lock rules, Lenovo firmware SHA-256 pins, banned module list, and build profiles |
| [`config/pitfall_registry.toml`](../config/pitfall_registry.toml) | Machine-checked index of all 50 real-hardware pitfalls mapped 1:1 to executable guards in `verify_release.py`, `tablet_selfcheck.py`, `elden-pack-boot.sh`, `tests/test_verify_release.py`, and `tests/test_elden_ota.py` |
| [`config/experiments.jsonl`](../config/experiments.jsonl) | Compact JSON-Lines bring-up ledger (`#1..#N`, profile, 8-char SHA-256, status, concise hardware outcome) |
| [`config/roadmap.toml`](../config/roadmap.toml) | Structured project roadmap spec (`T1_near` / `T2_mid` / `T3_long`): chartered tracks, upstream/reference sources, safety gates, and hardware acceptance criteria |
| [`patches/v0.15.0-elden/`](../patches/v0.15.0-elden/series) | Subsystem-split pure-text patch series (8 patches, 146 files, 0-fuzz, zero binary placeholders) on top of upstream `v0.15.0` (`c5dee36`, TurnipMetal) |
| [`SECURITY.md`](../SECURITY.md) | Hardware safety redlines, banned modules, and lossless stock Android recovery |

## Standard Build, Gate & Flash Workflow

1. **Incremental driver compile (Linux builder)**:
   ```bash
   scripts/builder/elden-compile-driver.sh <Driver> <RelativeCpp> <DescriptorJson>
   ```
   Check `tools/build-support/drivers.py` and `drivers/soc/power/compile.py` for driver-specific flags (`ERHAI_BOARD=elden`, `ELDEN_POWER_READONLY=1`, `ELDEN_BT_WCN7861=1`, `NATIVE_GOP_IOMFB_ABI=2`).
2. **Relink kernel & pack `BOOT.BIN`** (pass `--rebuild-project` when `project.img` payload or `ELDEN_HIDPI_PORTRAIT` orientation changes; `disk.img` inode/mtime is hard-locked):
   ```bash
   scripts/builder/elden-pack-boot.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip [--rebuild-project]
   ```
3. **Pull, gate-check & stage `esp.fat` (host)**:
   ```bash
   scripts/stage_esp.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip
   ```
4. **Update ESP — on-device OTA (recommended) or 6-second 9008 flash**:
   ```bash
   scripts/ota_push.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip --reboot
   # Or initial/recovery EDL 9008 flash (power off -> hold ONLY Vol+ while plugging long-edge USB-C):
   scripts/flash_esp.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip
   ```
5. **Build macOS companion utilities** (on macOS):
   ```bash
   bash tools/EldenOta/build_elden_ota.sh && bash tools/EldenHaptics/build_elden_haptic.sh
   ```
   (`elden-ota` backs up to `EFI/DARWIN/BOOT.PREV.BIN` for native UEFI `macos_nvram` 2-fail auto-rollback, clears `ErhaiBootMailbox` `clear-attempts`, and clears `autoLoginUserScreenLocked` unless `--keep-screen-lock` is passed; install `tools/EldenOta/org.elden.boot-healthy.plist` once if `org.erhai.boot-healthy.plist` is absent. For subsequent updates to `EldenStatus.app`, `elden-refreshd`, or `elden-ota`, replace the binary/bundle in place and restart with `launchctl kickstart -k`—never delete/rewrite existing `LaunchAgents/*.plist` or `bootout`/`bootstrap`, so macOS BTM preserves its UUID and does not stack duplicate Background Activity alerts.)
6. **Run all CI & consistency gates**:
   ```bash
   python3 scripts/check_docs_and_pitfalls.py && python3 -m unittest discover -s tests
   ```

## Adding a New Hardware Discovery or Fix

1. Add an executable guard in `scripts/verify_release.py`, `scripts/tablet_selfcheck.py`, or `tests/test_verify_release.py`.
2. Register it in `config/pitfall_registry.toml` (with `guards = [...]`).
3. Append one JSON line to `config/experiments.jsonl` after real-hardware verification.
4. Keep `boards/elden/board.toml`, `boards/elden/gop.toml`, `config/elden_config.toml`, and `patches/v0.15.0-elden/` strictly free of personal paths, serials, SSIDs, or LAN IPs.
