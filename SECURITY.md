# Hardware Safety & Security Policy / 硬件安全与红线守则

This project flashes low-level bootloaders and custom kernels onto real Snapdragon 8 Elite (`SM8750P`) hardware. Follow every redline below without exception.

## 1. Banned Hardware-Hazard Modules (NEVER Link)

The Lenovo Legion Y700 Gen 4 (`TB322FC` / `elden`) does **not** share charging ICs, speaker amplifiers, stylus chargers, or pogo keyboards with the OnePlus Pad 2 Pro (`erhai`). Linking mismatched I2C/SPMI power or audio drivers can physically damage hardware.

The following modules are **permanently banned** in `config/elden_config.toml`, enforced at link time (`ELDEN_SAFETY_GUARD_V2`), and hard-blocked before flashing (`verify_release.py`):

- `ErhaiPump` (`org.erhai.driver.ErhaiPump`)
- `ErhaiPenCharger` (`org.erhai.driver.ErhaiPenCharger`)
- `ErhaiKeyboard` (`org.erhai.driver.ErhaiKeyboard`)
- Upstream OnePlus 6× `AW88261` amplifier code (`Aw88261.o` — its GPIO 72/73 I2C collides with `elden` LCD bias VSP/VSN). `ErhaiAudio` / `ErhaiAudioOutput` are strictly blocked on all non-AW88461 profiles and permitted **only** when built with `ERHAI_BOARD=elden`, `ELDEN_AUDIO_AW88461=1`, `Aw88461.o` (SE9 GPIO 4/5, Secondary MI2S SD1), pinned Lenovo `aw882xx_acf.bin` (`9f2a14b4...`), and hardware attenuation `elden-audio-atten >= 107`.

## 2. Green Lock (`flash_locked=1`) AVB Redlines

When using Route 1 (Locked Bootloader / Verified Green) with AOSP `testkey_rsa4096.pem`:

- `boot_a` image size MUST be exact `100,663,296` bytes (96 MiB).
- `rollback_index` MUST equal `0` (a higher value can permanently advance the RPMB anti-rollback floor!).
- `flags` MUST equal `0` and `rollback_location` MUST equal `0`.
- Always verify every `boot_a` image with `python3 scripts/verify_release.py --boot-a <image>` before flashing.

## 3. Protected Partition Redlines (LUN0 `sda1..sda15`)

- **NEVER** write to LUN0 protected partitions `sda1..sda15` (LBA `6..5,972,391`).
- During kernel/driver iteration, flash **only** `macos_esp` (`sda17`) and `macos_nvram` (`sda18`) via `templates/qdl/flash_esp.xml` (~6 seconds). Never touch `sda19` (macOS system partition; ~140 GiB template / ~21 GiB initial image) or `boot_a` unless intentionally re-installing or updating UEFI.
- Always run `verify_release.py --xml <xml>` and `qdl -n` dry-run before live writes.
- Ensure tablet battery is ≥ 50% and connect directly to a native host USB-C port (avoid flaky USB hubs).

## 4. Safe Recovery to Stock Android

1. Run `python3 scripts/tablet_selfcheck.py --sync` (if macOS is running) to flush APFS cleanly.
2. Enter EDL 9008: unplug USB-C → hold **Power + Vol-** ~10s to force power off → release → hold **ONLY Vol+** and plug the **long-edge USB-C** port for 3–5s.
3. Run `ELDEN_WORKDIR=/path/to/work ./scripts/restore_android_boot.sh` to restore your backed-up stock `boot.img` with automatic byte-for-byte readback SHA-256 verification.

## 5. Intellectual Property & Compliance

Pull requests or issues containing Apple binaries, macOS/KDK installers, Lenovo/Qualcomm closed-source firmware (`.mbn`, `.elf`, `.bin`, `.img`, `BOOT.BIN`), Firehose loaders, or personal credentials will be rejected and removed immediately.
