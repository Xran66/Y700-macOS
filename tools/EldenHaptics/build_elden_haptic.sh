#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build & ad-hoc sign elden-haptic (arm64 macOS) for Lenovo Legion Y700 Gen 4 (TB322FC / elden).
#
# Usage:
#   bash tools/EldenHaptics/build_elden_haptic.sh [--out <dir>] [--install <dir>]
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="$DIR/build"
INSTALL_DIR=""

while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT_DIR="$2"; shift 2 ;;
    --install) INSTALL_DIR="$2"; shift 2 ;;
    -h|--help)
      sed -n '2,6p' "$0"
      exit 0
      ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

mkdir -p "$OUT_DIR"
BIN="$OUT_DIR/elden-haptic"

clang -O2 -arch arm64 -mmacosx-version-min=15.0 \
  -Wall -Wextra -Werror \
  -framework CoreFoundation -framework IOKit \
  "$DIR/elden-haptic.c" -o "$BIN"

codesign --force --sign - "$BIN"
echo "[OK] Built $BIN ($(ls -lh "$BIN" | awk '{print $5}'))"

if [ -n "$INSTALL_DIR" ]; then
  mkdir -p "$INSTALL_DIR"
  cp -f "$BIN" "$INSTALL_DIR/elden-haptic"
  echo "[OK] Installed $INSTALL_DIR/elden-haptic"
fi
