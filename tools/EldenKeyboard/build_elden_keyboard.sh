#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build standalone EldenKeyboard.app v3.4 (Full 6-Row Mac Liquid Glass Floating Keyboard + Kernel Virtual HID).
#
# Usage:
#   bash tools/EldenKeyboard/build_elden_keyboard.sh [--out <dir>]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="$SCRIPT_DIR/build"

while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT_DIR="$2"; shift 2 ;;
    -h|--help)
      sed -n '2,6p' "$0"
      exit 0
      ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

APP="$OUT_DIR/EldenKeyboard.app"

if [[ -d "/Applications/Xcode.app/Contents/Developer" ]]; then
  export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi
unset SDKROOT
SDK="$(xcrun --sdk macosx --show-sdk-path)"
TARGET="${ELDEN_MACOS_TARGET:-arm64-apple-macos26.0}"

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

echo "[1/2] Compiling EldenKeyboard v3.4 (Full 6-Row Mac Liquid Glass + Kernel Virtual HID)..."
swiftc -parse-as-library -target "$TARGET" -sdk "$SDK" -O \
  "$SCRIPT_DIR/EldenFullKeyboard.swift" \
  -framework AppKit -framework CoreGraphics -framework Carbon -framework ApplicationServices -framework AVFoundation -framework IOKit \
  -o "$APP/Contents/MacOS/EldenKeyboard"

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleExecutable</key>
    <string>EldenKeyboard</string>
    <key>CFBundleIdentifier</key>
    <string>org.elden.EldenKeyboard</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>EldenKeyboard</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>3.4</string>
    <key>CFBundleVersion</key>
    <string>34</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
    <key>LSUIElement</key>
    <true/>
    <key>NSHighResolutionCapable</key>
    <true/>
</dict>
</plist>
PLIST

echo "[2/2] Signing EldenKeyboard.app (ad-hoc)..."
codesign --force --sign - --deep "$APP"
ls -lh "$APP/Contents/MacOS/EldenKeyboard"
echo "PASS ✅ Built $APP"
