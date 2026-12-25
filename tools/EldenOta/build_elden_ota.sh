#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build & ad-hoc sign elden-ota (arm64 macOS) for Lenovo Legion Y700 Gen 4 (TB322FC / elden).
#
# Usage:
#   bash tools/EldenOta/build_elden_ota.sh [--out <dir>] [--install <dir>]
#
# In-place update on tablet (leave /Library/LaunchAgents/org.elden.boot-healthy.plist
# untouched and avoid bootout/bootstrap so macOS BTM does not stack duplicate alerts):
#   sudo install -m 755 build/elden-ota /usr/local/bin/elden-ota
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="$DIR/build"
INSTALL_DIR=""

while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT_DIR="$2"; shift 2 ;;
    --install) INSTALL_DIR="$2"; shift 2 ;;
    -h|--help)
      sed -n '2,10p' "$0"
      exit 0
      ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

mkdir -p "$OUT_DIR"
BIN="$OUT_DIR/elden-ota"

swiftc -O -target arm64-apple-macos15.0 \
  -framework CryptoKit -framework Foundation -framework IOKit \
  "$DIR/elden-ota.swift" -o "$BIN"

codesign --force --sign - "$BIN"
echo "[OK] Built $BIN ($(ls -lh "$BIN" | awk '{print $5}'))"

if [ -n "$INSTALL_DIR" ]; then
  mkdir -p "$INSTALL_DIR"
  cp -f "$BIN" "$INSTALL_DIR/elden-ota"
  echo "[OK] Installed $INSTALL_DIR/elden-ota"
fi
