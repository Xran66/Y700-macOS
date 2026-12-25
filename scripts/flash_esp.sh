#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Gated qdl flasher for macos_esp + macos_nvram ONLY (never touches sda1..sda15, macOS system partition sda19, or boot_a).
# Usage:
#   ELDEN_WORKDIR=/path/to/work ./scripts/flash_esp.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip --dry-run
#   ELDEN_WORKDIR=/path/to/work [ELDEN_EDL_SERIAL=<serial>] ./scripts/flash_esp.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
WORKDIR="${ELDEN_WORKDIR:-$REPO_ROOT/work}"
STAGE2B="$WORKDIR/stage2b"
VERIFY="$SCRIPT_DIR/verify_release.py"
CONFIG="${ELDEN_CONFIG:-$REPO_ROOT/config/elden_config.toml}"

PROFILE="gpu_touch_wifi_usb_s4b6b_dpuflip"
DRY_RUN=0
XML="$REPO_ROOT/templates/qdl/flash_esp.xml"
BOOT_BIN="$STAGE2B/BOOT.BIN"
ESP_FAT="$STAGE2B/esp.fat"
EDL_SERIAL="${ELDEN_EDL_SERIAL:-}"

need_arg() { [[ $# -ge 2 ]] || { echo "ERROR: $1 requires an argument" >&2; exit 2; }; }

while [[ $# -gt 0 ]]; do
  case "$1" in
    --profile) need_arg "$@"; PROFILE="$2"; shift 2 ;;
    --workdir) need_arg "$@"; WORKDIR="$2"; STAGE2B="$WORKDIR/stage2b"; BOOT_BIN="$STAGE2B/BOOT.BIN"; ESP_FAT="$STAGE2B/esp.fat"; shift 2 ;;
    --xml) need_arg "$@"; XML="$2"; shift 2 ;;
    --boot-bin) need_arg "$@"; BOOT_BIN="$2"; shift 2 ;;
    --esp-fat) need_arg "$@"; ESP_FAT="$2"; shift 2 ;;
    --serial) need_arg "$@"; EDL_SERIAL="$2"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    -h|--help)
      sed -n '3,6p' "$0"
      exit 0
      ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

echo "[1/3] Running pre-flash hard gate (BOOT.BIN + esp.fat payload match + XML partition whitelist)..."
DIFF_ARGS=()
if [[ -f "$STAGE2B/releases/KNOWN_GOOD.BOOT.BIN" ]]; then
  DIFF_ARGS=(--diff-against "$STAGE2B/releases/KNOWN_GOOD.BOOT.BIN")
fi
python3 "$VERIFY" --config "$CONFIG" --boot-bin "$BOOT_BIN" --esp-fat "$ESP_FAT" --profile "$PROFILE" --xml "$XML" ${DIFF_ARGS[@]+"${DIFF_ARGS[@]}"}

echo "[2/3] Running qdl -n dry-run against $XML..."
(cd "$WORKDIR" && qdl -n -s ufs prog_firehose_ddr.elf "$XML")

if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "[DRY-RUN PASS] Gate & qdl -n dry-run passed. No device write performed."
  exit 0
fi

SERIAL_ARGS=()
if [[ -n "$EDL_SERIAL" ]]; then
  SERIAL_ARGS=(-S "$EDL_SERIAL")
fi

echo "[3/3] Starting live qdl (hold ONLY Vol+ while plugging long-edge USB-C)..."
cd "$WORKDIR"
exec qdl -s ufs "${SERIAL_ARGS[@]}" prog_firehose_ddr.elf "$XML"
