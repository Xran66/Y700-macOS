#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Stage a verified BOOT.BIN into <workdir>/stage2b/esp.fat with automatic archiving & pre-flash gate.
# Usage:
#   ELDEN_WORKDIR=/path/to/work ELDEN_BUILD_HOST=builder ./scripts/stage_esp.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip
#   ./scripts/stage_esp.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip --from-local <file>
#   ./scripts/stage_esp.sh --mark-known-good <release_dir_or_boot_bin>
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
WORKDIR="${ELDEN_WORKDIR:-$REPO_ROOT/work}"
STAGE2B="$WORKDIR/stage2b"
RELEASES="$STAGE2B/releases"
VERIFY="$SCRIPT_DIR/verify_release.py"
CONFIG="${ELDEN_CONFIG:-$REPO_ROOT/config/elden_config.toml}"
BUILD_HOST="${ELDEN_BUILD_HOST:-builder}"
REMOTE_RELEASE_DIR="${ELDEN_REMOTE_RELEASE_DIR:-/data/elden-macos/release}"

PROFILE="gpu_touch_wifi_usb_s4b6b_dpuflip"
FROM_LOCAL=""
MARK_GOOD=""
SKIP_ESP_WRITE=0
IDENTITY_FILE="${ELDEN_IDENTITY_FILE:-}"
SKIP_IDENTITY=0
IDENTITY_TOOL="$SCRIPT_DIR/elden_identity.py"

need_arg() { [[ $# -ge 2 ]] || { echo "ERROR: $1 requires an argument" >&2; exit 2; }; }

while [[ $# -gt 0 ]]; do
  case "$1" in
    --profile) need_arg "$@"; PROFILE="$2"; shift 2 ;;
    --workdir) need_arg "$@"; WORKDIR="$2"; STAGE2B="$WORKDIR/stage2b"; RELEASES="$STAGE2B/releases"; shift 2 ;;
    --from-local) need_arg "$@"; FROM_LOCAL="$2"; shift 2 ;;
    --remote-release-dir) need_arg "$@"; REMOTE_RELEASE_DIR="$2"; shift 2 ;;
    --identity) need_arg "$@"; IDENTITY_FILE="$2"; shift 2 ;;
    --skip-identity) SKIP_IDENTITY=1; shift ;;
    --mark-known-good) need_arg "$@"; MARK_GOOD="$2"; shift 2 ;;
    --archive-only) SKIP_ESP_WRITE=1; shift ;;
    -h|--help)
      sed -n '3,7p' "$0"
      exit 0
      ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

mkdir -p "$RELEASES"

if [[ -n "$MARK_GOOD" ]]; then
  if [[ -d "$MARK_GOOD" && -f "$MARK_GOOD/BOOT.BIN" ]]; then
    TARGET="$(cd "$MARK_GOOD" && pwd)/BOOT.BIN"
  elif [[ -f "$MARK_GOOD" ]]; then
    TARGET="$(cd "$(dirname "$MARK_GOOD")" && pwd)/$(basename "$MARK_GOOD")"
  else
    echo "ERROR: cannot find BOOT.BIN at $MARK_GOOD" >&2
    exit 1
  fi
  ln -sfn "$TARGET" "$RELEASES/KNOWN_GOOD.BOOT.BIN"
  echo "Updated KNOWN_GOOD -> $TARGET"
  shasum -a 256 "$TARGET"
  exit 0
fi

TMP_BOOT="$(mktemp "$RELEASES/.incoming.BOOT.BIN.XXXXXX")"
trap 'rm -f "$TMP_BOOT"' EXIT

if [[ -n "$FROM_LOCAL" ]]; then
  [[ -f "$FROM_LOCAL" ]] || { echo "ERROR: local file not found: $FROM_LOCAL" >&2; exit 1; }
  cp "$FROM_LOCAL" "$TMP_BOOT"
else
  echo "[1/4] Streaming BOOT.BIN from ${BUILD_HOST}:${REMOTE_RELEASE_DIR}/BOOT.BIN via zstd..."
  ssh "$BUILD_HOST" "zstd -T0 -3 -c '${REMOTE_RELEASE_DIR}/BOOT.BIN'" | zstd -d -f -o "$TMP_BOOT"
fi

SHA="$(shasum -a 256 "$TMP_BOOT" | awk '{print $1}')"
SHORT="${SHA:0:8}"
STAMP="$(date +%Y%m%d-%H%M%S)"
REL_DIR="$RELEASES/${STAMP}_${PROFILE}_${SHORT}"
mkdir -p "$REL_DIR"
mv "$TMP_BOOT" "$REL_DIR/BOOT.BIN"

if [[ -z "$FROM_LOCAL" ]]; then
  ssh "$BUILD_HOST" "test -f '${REMOTE_RELEASE_DIR}/BOOT.BIN.manifest.json' && cat '${REMOTE_RELEASE_DIR}/BOOT.BIN.manifest.json'" \
    > "$REL_DIR/BOOT.BIN.manifest.json" 2>/dev/null || rm -f "$REL_DIR/BOOT.BIN.manifest.json"
fi

echo "[2/4] Running pre-flash gate (profile=$PROFILE)..."
DIFF_ARGS=()
if [[ -L "$RELEASES/KNOWN_GOOD.BOOT.BIN" && -f "$RELEASES/KNOWN_GOOD.BOOT.BIN" ]]; then
  DIFF_ARGS=(--diff-against "$RELEASES/KNOWN_GOOD.BOOT.BIN")
fi

python3 "$VERIFY" --config "$CONFIG" --boot-bin "$REL_DIR/BOOT.BIN" --profile "$PROFILE" ${DIFF_ARGS[@]+"${DIFF_ARGS[@]}"} | tee "$REL_DIR/gate_report.txt"

if [[ "$SKIP_ESP_WRITE" -eq 1 ]]; then
  echo "[DONE] Archived and verified only (esp.fat untouched): $REL_DIR"
  exit 0
fi

echo "[3/4] Copying verified BOOT.BIN into stage2b/BOOT.BIN and stage2b/esp.fat..."
cp "$REL_DIR/BOOT.BIN" "$STAGE2B/BOOT.BIN"
mcopy -o -i "$STAGE2B/esp.fat" "$STAGE2B/BOOT.BIN" ::/EFI/DARWIN/BOOT.BIN
mcopy -o -i "$STAGE2B/esp.fat" "$STAGE2B/BOOT.BIN" ::/EFI/UNIXNU/BOOT.BIN
if [[ "$SKIP_IDENTITY" -eq 0 && -f "$IDENTITY_TOOL" ]]; then
  _id_file="${IDENTITY_FILE:-$STAGE2B/IDENTITY.BIN}"
  python3 "$IDENTITY_TOOL" ensure --file "$_id_file" --esp-fat "$STAGE2B/esp.fat"
fi
mdir -i "$STAGE2B/esp.fat" ::/EFI/DARWIN/

echo "[4/4] Staged successfully!"
echo "  Archive : $REL_DIR"
echo "  SHA-256 : $SHA"
echo "  Next    : $SCRIPT_DIR/flash_esp.sh --profile $PROFILE"
