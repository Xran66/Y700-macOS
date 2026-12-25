#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build-host single-entry relink + optional project.img rebuild + BOOT.BIN packager.
# Reads module list, banned-module list, and boot-args directly from config/elden_config.toml.
# NEVER silently falls back to full erhai modules and NEVER modifies disk.img.
#
# Usage:
#   ./scripts/builder/elden-pack-boot.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip [--rebuild-project] [--verbose]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

PROFILE="gpu_touch_wifi_usb_s4b6b_dpuflip"
REBUILD_PROJECT=0
VERBOSE_BOOT=0
CONFIG="${ELDEN_CONFIG:-$REPO_ROOT/config/elden_config.toml}"
ENV_SCRIPT="${ELDEN_ENV_SCRIPT:-}"

need_arg() { [[ $# -ge 2 ]] || { echo "ERROR: $1 requires an argument" >&2; exit 2; }; }

while [[ $# -gt 0 ]]; do
  case "$1" in
    --profile) need_arg "$@"; PROFILE="$2"; shift 2 ;;
    --config) need_arg "$@"; CONFIG="$2"; shift 2 ;;
    --rebuild-project) REBUILD_PROJECT=1; shift ;;
    --verbose) VERBOSE_BOOT=1; shift ;;
    -h|--help)
      sed -n '3,8p' "$0"
      exit 0
      ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

[[ -f "$CONFIG" ]] || { echo "ERROR: config not found: $CONFIG" >&2; exit 1; }

REPO="${ELDEN_REPO:-/data/elden-macos/onepluspad-2pro-macos-v0.15.0}"
OUT="${ELDEN_OUT:-/data/elden-macos/out-v0.15.0}"
INP="${ELDEN_INP:-/data/elden-macos/inputs}"
REL="${ELDEN_REL:-/data/elden-macos/elden-v0.15.0-release}"
ROOT_UUID="${ELDEN_ROOT_UUID:-A1F403C5-3F35-493E-9265-223E2549ECF9}"

if [[ -n "$ENV_SCRIPT" && -f "$ENV_SCRIPT" ]]; then
  # shellcheck disable=SC1090
  source "$ENV_SCRIPT"
fi
cd "$REPO"

# Prebuilt XNU 27.3 kernel.macho from upstream v0.15.0 archive layout.
if [[ ! -f "$OUT/builder/out/k27/kernel.macho" ]]; then
  echo "[1/5] Restoring prebuilt kernel.macho from v0.15.0 erhai-prebuilt-kernel.tar.zst..."
  tar --zstd -xf "$INP/prebuilt/v0.15.0/erhai-prebuilt-kernel.tar.zst" -C "$OUT" builder/out/k27/kernel.macho
fi

# Pitfall #46 & #47 guard: block missing boards/elden/gop.toml and unadapted OnePlus prebuilt userland binaries
python3 - "$CONFIG" "$OUT" <<'PY'
import struct, sys, tomllib
from pathlib import Path
cfg = tomllib.loads(Path(sys.argv[1]).read_text())
out = Path(sys.argv[2])
if not Path("boards/elden/gop.toml").is_file():
    sys.exit("ABORT (Pitfall #47): missing boards/elden/gop.toml required by v0.15.0 DPU/ADT")
wf = out / "wifi/install/usr/local/libexec/wcn7860-firmware"
if wf.is_file():
    data = wf.read_bytes()
    lenovo_sz = struct.pack("<Q", int(cfg["firmware"]["wifi_amss_bytes"]))
    oplus_sz = struct.pack("<Q", int(cfg["firmware"].get("oplus_amss_bytes_banned", 6840384)))
    if oplus_sz in data or lenovo_sz not in data:
        sys.exit(
            "ABORT (Pitfall #46): wcn7860-firmware embeds OnePlus amss20.bin size instead of Lenovo 6959168 B; "
            "rebuild wifi.py services with ERHAI_BOARD=elden before packing!"
        )
rot_inst = out / "rotate/install/usr/local/libexec/sm8750-rotated"
rot_built = out / "rotate/sm8750-rotated"
if rot_inst.is_file():
    if not (out / "rotate/ErhaiSensorsBoard.h").is_file():
        sys.exit(
            "ABORT (Pitfall #46): missing $OUT/rotate/ErhaiSensorsBoard.h; "
            "rebuild sm8750-rotated with ERHAI_BOARD=elden (never ship OnePlus prebuilt sm8750-rotated)!"
        )
    if rot_built.is_file() and rot_inst.read_bytes() != rot_built.read_bytes():
        sys.exit(
            "ABORT (Pitfall #46): $OUT/rotate/install/usr/local/libexec/sm8750-rotated is stale vs $OUT/rotate/sm8750-rotated!"
        )
PY

eval "$(python3 - "$CONFIG" "$PROFILE" "$VERBOSE_BOOT" <<'PY'
import shlex, sys, tomllib
cfg_path, prof_name, verbose_cli = sys.argv[1], sys.argv[2], sys.argv[3] == "1"
with open(cfg_path, "rb") as f:
    cfg = tomllib.load(f)
if prof_name not in cfg["profiles"]:
    sys.exit(f"Unknown profile {prof_name}; available: {sorted(cfg['profiles'])}")
prof = cfg["profiles"][prof_name]
mods = prof["modules"]
banned = set(cfg["modules"]["banned_module_names"])
allow_aw88461 = bool(prof.get("require_elden_aw88461", False))
if not allow_aw88461:
    banned |= set(cfg["modules"].get("audio_opt_in_modules", ["ErhaiAudio", "ErhaiAudioOutput"]))
hit = sorted(banned.intersection(mods))
if hit:
    sys.exit(f"REFUSING TO BUILD: profile '{prof_name}' contains banned module(s): {hit}")
builtin_val = "1" if prof.get("builtin_display", True) else "0"
# Desktop profiles default to graphics console (no -v), matching upstream onepluspad-2pro-macos
# tools/build desktop boot_arguments(): -v forces kPETextMode which scrolls the 22.1 MiB uncached
# WC framebuffer (~0.6-0.7 s/line) on 1904x3040 panels while pstore-console + ERHAIDBG1 remain
# active without -v. Pass --verbose (or set verbose_boot = true) only for early text debugging.
use_verbose = verbose_cli or bool(prof.get("verbose_boot", prof_name == "minimal_9"))
base_args = (["-v"] if use_verbose else []) + [
    "sheng-smp=1", "pstore-console=0xc2000000", "pstore-console-size=0x200000",
    "vm_compressor=4", "droidvm-timebase-hz=24000000", "native-ufs-root=1",
    "offline-apfs-load=1", "rootauth=0", "panic_on_crash_disabled=1", "acm_fastsim=1",
    "data-persist=2", "stdio-log=apfs_boot_util", f"native-gop-display-builtin={builtin_val}",
    "sm8750-rtc=1", "sm8750-rtc-sdam-offset=0xb0",
]
extra = prof.get("extra_boot_args", [])
guard_s = int(prof.get("boot_guard_s", 300))
tail = [f"erhai-boot-guard={guard_s}", "erhai-boot-guard-exec=WindowServer", "erhai-reset-to=normal"]
boot_args = " ".join(base_args + extra + tail)
print(f"ELDEN_MODULES_CSV={shlex.quote(','.join(mods))}")
print(f"BOOT_ARGS={shlex.quote(boot_args)}")
banned_bundles = list(cfg["modules"]["banned_bundle_ids"])
if not allow_aw88461:
    banned_bundles.extend(cfg["modules"].get("audio_opt_in_bundle_ids", ["org.erhai.driver.ErhaiAudio", "org.erhai.driver.ErhaiAudioOutput"]))
print(f"BANNED_BUNDLES_CSV={shlex.quote(','.join(banned_bundles))}")
print(f"ELDEN_AUDIO_AW88461={'1' if allow_aw88461 else '0'}")
print(f"ELDEN_HIDPI_PORTRAIT={'0' if 'native-gop-display-rotate=90' in extra else '1'}")
PY
)"

echo "[2/5] Linking kernelcollection-elden.bin (profile=$PROFILE)..."
ERHAI_BOARD=elden \
ELDEN_AUDIO_AW88461="$ELDEN_AUDIO_AW88461" \
ELDEN_MODULES="$ELDEN_MODULES_CSV" \
PYTHONDONTWRITEBYTECODE=1 \
python3 tools/build-support/collection.py "$OUT" --persistent-data

cp "$OUT/kernelcollection-persistent.bin" "$OUT/elden-release/kernelcollection-elden.bin"
cp "$OUT/kernelcollection-persistent.natives.json" "$OUT/elden-release/kernelcollection-elden.natives.json"

DISK_BEFORE="$(stat -c '%i %Y %s' "$OUT/desktop/volumes/disk.img")"
if [[ "$REBUILD_PROJECT" -eq 1 ]]; then
  echo "[3/5] Rebuilding ONLY project.img + scratch-project.img + graphics.trustcache (disk.img locked)..."
  sudo -n sysctl -w kernel.apparmor_restrict_unprivileged_userns=0
  trap 'sudo -n sysctl -w kernel.apparmor_restrict_unprivileged_userns=1 >/dev/null 2>&1 || true' EXIT
  ERHAI_BOARD=elden ELDEN_HIDPI_PORTRAIT="$ELDEN_HIDPI_PORTRAIT" APFS_PREBUILT_DIR="$OUT/prebuilt-host-tools" PYTHONDONTWRITEBYTECODE=1 python3 - "$OUT" "$INP" <<'PY'
import json, runpy, sys
from pathlib import Path

output, inputs = Path(sys.argv[1]), Path(sys.argv[2])
desktop_mod = runpy.run_path("tools/build-support/desktop.py")
directory = output / "desktop"
work = directory / "volumes"
profile = desktop_mod["desktop_recipe"](output, None, directory, development=False)
digests = desktop_mod["_recipe_volume_digests"](profile)
old_data_digest = (directory / "data-recipe.sha256").read_text()
old_proj_digest = (directory / "project-recipe.sha256").read_text()
assert digests["Data"] == old_data_digest, "ABORT: Data digest changed — refusing to risk touching 21 GiB disk.img!"
if digests["Project"] == old_proj_digest:
    print("Project digest unchanged; skipping redundant project.img rebuild.")
else:
    disk_json = json.loads((work / "disk.json").read_text())
    disk_size_mib = int(disk_json.get("size_mib") or (work / "disk.img").stat().st_size // (1024 * 1024))
    desktop_mod["build"](output, inputs, None, disk_size_mib, development=False, cryptex_in_system=False)
    print("VERIFIED: project.img + scratch-project.img + graphics.trustcache rebuilt cleanly.")
PY
else
  echo "[3/5] Skipping project.img rebuild (pass --rebuild-project if firmware files changed)."
fi
DISK_AFTER="$(stat -c '%i %Y %s' "$OUT/desktop/volumes/disk.img")"
if [[ "$DISK_BEFORE" != "$DISK_AFTER" ]]; then
  echo "CRITICAL: disk.img metadata changed! before=$DISK_BEFORE after=$DISK_AFTER" >&2
  exit 1
fi

echo "[4/5] Packing BOOT.BIN..."
mkdir -p "$REL"
ERHAI_BOARD=elden PYTHONDONTWRITEBYTECODE=1 python3 tools/boot-build-kc.py \
  --kc "$OUT/elden-release/kernelcollection-elden.bin" \
  --fd "$OUT/elden-release/elden-esp-v0.14.0.fd" \
  --dtb "$OUT/boot-inputs/erhai-abl.dtb" \
  --abl-splash-region \
  --board-config boards/elden/board.toml \
  --shim "$OUT/elden-release/esp-shim.bin" \
  --board-dtb "$OUT/elden-release/erhai-hw.dtb" \
  --root-image "$OUT/desktop/volumes/disk.img" \
  --trust-inventory "$OUT/desktop/volumes/inventory.json" \
  --root-volume-uuid "$ROOT_UUID" \
  --data-seed "$OUT/desktop/volumes/scratch-disk.img" \
  --trust-cache "$OUT/desktop/volumes/graphics.trustcache" \
  --project-image "$OUT/desktop/volumes/scratch-project.img" \
  --boot-args "$BOOT_ARGS" \
  --output "$OUT/elden-release/boot-elden-esp-v2-unused.img" \
  --esp-bundle "$REL/BOOT.BIN"

echo "[5/5] Verifying BOOT.BIN and writing BOOT.BIN.manifest.json..."
python3 - "$REL/BOOT.BIN" "$REL/BOOT.BIN.manifest.json" "$PROFILE" "$BOOT_ARGS" "$BANNED_BUNDLES_CSV" <<'PY'
import datetime, hashlib, json, re, sys
from pathlib import Path

boot_p, man_p, profile, boot_args, banned_csv = sys.argv[1:6]
data = Path(boot_p).read_bytes()
banned = [b for b in banned_csv.split(",") if b]
leaked = [b for b in banned if b.encode("ascii") in data]
if leaked:
    sys.exit(f"FAIL: banned bundle(s) leaked into BOOT.BIN: {leaked}")

drivers = sorted(set(m.decode("ascii") for m in re.findall(rb"org\.erhai\.driver\.[A-Za-z0-9_]+", data)))
sha = hashlib.sha256(data).hexdigest()
manifest = {
    "built_at_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "profile": profile,
    "size_bytes": len(data),
    "sha256": sha,
    "driver_count": len(drivers),
    "drivers": drivers,
    "boot_args": boot_args,
}
Path(man_p).write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n")
print(f"PASS ✅ BOOT.BIN ({len(data):,} B, sha256={sha[:12]}..., {len(drivers)} drivers)")
PY
