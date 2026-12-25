#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build & package a zero-proprietary-firmware companion toolkit & read-only
# self-check bundle for Lenovo Legion Y700 Gen 4 (TB322FC / elden).
#
# Usage:
#   bash scripts/package_toolkit_release.sh [--version <tag>] [--out <dir>] [--skip-build]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
VERSION="v0.15.0-elden-toolkit3"
OUT_DIR="$REPO_ROOT/.build/release"
SKIP_BUILD=0

while [ $# -gt 0 ]; do
  case "$1" in
    --version) VERSION="$2"; shift 2 ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    --skip-build) SKIP_BUILD=1; shift ;;
    -h|--help)
      sed -n '2,7p' "$0"
      exit 0
      ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

PKG_NAME="legion-y700-gen4-macos-toolkit-${VERSION}-macos-arm64"
STAGE_PARENT="$(mktemp -d "${TMPDIR:-/tmp}/elden-release-XXXXXX")"
STAGE="$STAGE_PARENT/$PKG_NAME"
trap 'rm -rf "$STAGE_PARENT"' EXIT

mkdir -p "$OUT_DIR" \
  "$STAGE/tools/EldenOta" "$STAGE/tools/EldenStatus" "$STAGE/tools/EldenUnlock" \
  "$STAGE/scripts" "$STAGE/config" "$STAGE/boards/elden" "$STAGE/patches"

if [ "$SKIP_BUILD" -eq 0 ]; then
  if [ "$(uname -s)" != "Darwin" ]; then
    echo "ERROR: Building macOS arm64 companion binaries requires macOS (or pass --skip-build for scripts-only dry-run)." >&2
    exit 1
  fi
  echo "==> [1/4] Building all 5 arm64 companion tools..."
  bash "$REPO_ROOT/tools/EldenHaptics/build_elden_haptic.sh" --out "$STAGE/tools/EldenHaptics"
  bash "$REPO_ROOT/tools/EldenOta/build_elden_ota.sh" --out "$STAGE/tools/EldenOta"
  bash "$REPO_ROOT/tools/EldenStatus/build_elden_status.sh" --out "$STAGE/tools/EldenStatus"
  bash "$REPO_ROOT/tools/EldenKeyboard/build_elden_keyboard.sh" --out "$STAGE/tools/EldenKeyboard"
  bash "$REPO_ROOT/tools/EldenUnlock/build_elden_unlock.sh" --out "$STAGE/tools/EldenUnlock"
  # Remove build intermediates (.o, test binaries, dSYM) before packaging
  rm -rf \
    "$STAGE/tools/EldenUnlock/"*.o \
    "$STAGE/tools/EldenUnlock/test_elden_unlock_core" \
    "$STAGE/tools/EldenUnlock/test_elden_unlock_core.dSYM"
fi

echo "==> [2/4] Copying companion LaunchDaemon/Agent plists, read-only diagnostics, board & subsystem patches..."
cp "$REPO_ROOT/tools/EldenOta/org.elden.boot-healthy.plist" "$STAGE/tools/EldenOta/"
cp "$REPO_ROOT/tools/EldenStatus/org.elden.refreshd.plist" "$STAGE/tools/EldenStatus/"
cp "$REPO_ROOT/tools/EldenUnlock/org.elden.unlockd.plist" "$STAGE/tools/EldenUnlock/"
cp "$REPO_ROOT/tools/EldenUnlock/restore_authdb.sh" "$STAGE/tools/EldenUnlock/"

for sc in \
  check_firmware_pins.py \
  elden-sign-boot.py \
  verify_release.py \
  split_elden_patch.py \
  tablet_selfcheck.py \
  restore_android_boot.sh
do
  cp "$REPO_ROOT/scripts/$sc" "$STAGE/scripts/"
done

cp "$REPO_ROOT/config/elden_config.toml" "$STAGE/config/"
cp "$REPO_ROOT/boards/elden/board.toml" "$STAGE/boards/elden/"
cp "$REPO_ROOT/boards/elden/gop.toml" "$STAGE/boards/elden/"
cp -R "$REPO_ROOT/patches/v0.15.0-elden" "$STAGE/patches/"
cp "$REPO_ROOT/LICENSE" "$REPO_ROOT/NOTICE" "$REPO_ROOT/SECURITY.md" "$STAGE/"

cat > "$STAGE/README-TOOLKIT.md" <<EOF
# Legion Y700 Gen 4 (TB322FC / elden) 配套工具包 / Companion Toolkit (${VERSION})

> **零专有文件声明 / Zero Proprietary Binaries**：本压缩包仅包含 \`BSD-2-Clause-Patent\` 开源协议的 macOS arm64 配套工具、只读刷前体检脚本、板级配置与基于上游 \`onepluspad-2pro-macos\` \`v0.15.0\` (\`c5dee36\`) 的纯文本补丁集；**不含**任何苹果 macOS 系统镜像或联想/高通专有固件。
>
> This archive ships **ONLY** open-source (\`BSD-2-Clause-Patent\`) macOS arm64 utilities, read-only pre-flight scripts, board metadata, and pure-text patches on top of upstream \`v0.15.0\` (\`c5dee36\`). It contains **NO** Apple macOS binaries, **NO** Lenovo/Qualcomm firmware blobs, and **NO** Firehose programmers.

---

## 中文快速指南

### 1. 包含的 5 套预编译 macOS arm64 配套工具（\`tools/\`）
- \`tools/EldenStatus/EldenStatus.app\` + \`elden-refreshd\`：菜单栏控制中心（60–165Hz 自适应刷新率、80%/40–60%/旁路充放保护、四档手电筒、旋转锁、PD/PPS 双口功率与温控实时显示）
- \`tools/EldenKeyboard/EldenKeyboard.app\`：8.8 寸屏专用 6 行液态玻璃浮动软键盘（内核虚拟 HID，免辅助功能弹窗）
- \`tools/EldenOta/elden-ota\` + \`org.elden.boot-healthy.plist\`：免 9008 机内 \`BOOT.BIN\` 原子级更新与 \`BOOT.PREV.BIN\` 自动回滚工具
- \`tools/EldenHaptics/elden-haptic\`：免 sudo 双线性马达震动反馈命令行工具
- \`tools/EldenUnlock/\`：触控 PIN/图案锁屏插件 + 1 秒还原脚本 \`restore_authdb.sh\`

### 2. 刷机前只读体检（12+256 / 16+512 通用）
先备份原厂 \`boot_a.img\` 与 LUN0 分区表，再运行：
\`\`\`bash
python3 scripts/elden-sign-boot.py verify <原厂boot_a.img>
python3 scripts/check_firmware_pins.py --fw-root <本机提取的固件目录> --require-video --require-audio
\`\`\`

### 3. 应用 \`v0.15.0-elden\` 子系统补丁集
\`\`\`bash
git clone https://github.com/yzddmr6/onepluspad-2pro-macos.git && cd onepluspad-2pro-macos
git checkout c5dee36
git apply <本工具包目录>/patches/v0.15.0-elden/*.patch
cp -r <本工具包目录>/boards/elden boards/
\`\`\`

---

## English Quick Guide

### 1. Included Pre-Built macOS arm64 Utilities (\`tools/\`)
- \`tools/EldenStatus/EldenStatus.app\` + \`elden-refreshd\`: Menu bar control center (60–165 Hz adaptive refresh, 80%/40–60%/bypass charge limits, 4-level rear torch, rotation lock, live PD/PPS dual-port power & thermal telemetry)
- \`tools/EldenKeyboard/EldenKeyboard.app\`: 6-row Liquid Glass floating keyboard via Kernel Virtual HID (zero TCC prompts)
- \`tools/EldenOta/elden-ota\` + \`org.elden.boot-healthy.plist\`: Atomic on-device \`BOOT.BIN\` updater & UEFI \`BOOT.PREV.BIN\` auto-rollback helper
- \`tools/EldenHaptics/elden-haptic\`: Zero-sudo dual AW86937 linear haptics CLI
- \`tools/EldenUnlock/\`: PIN/pattern touch lockscreen AuthorizationPlugin + 1-second \`restore_authdb.sh\` recovery

### 2. Read-Only Pre-Flight Check (12+256 / 16+512 TB322FC)
Back up your stock \`boot_a.img\` and LUN0 GPT table first, then run:
\`\`\`bash
python3 scripts/elden-sign-boot.py verify <your-stock-boot_a.img>
python3 scripts/check_firmware_pins.py --fw-root <your-extracted-fw-dir> --require-video --require-audio
\`\`\`

### 3. Apply the \`v0.15.0-elden\` Patch Series
\`\`\`bash
git clone https://github.com/yzddmr6/onepluspad-2pro-macos.git && cd onepluspad-2pro-macos
git checkout c5dee36
git apply <this-bundle>/patches/v0.15.0-elden/*.patch
cp -r <this-bundle>/boards/elden boards/
\`\`\`
EOF

echo "==> [3/4] Running strict zero-proprietary-firmware & privacy audit on staged bundle..."
BAD_FILES=$(find "$STAGE" -type f | grep -iE '\.(img|sparse|dmg|pkg|ipsw|bin|mbn|elf|fw|fat|fd|dtb|dtbo|raw|zst|pem|key)$|BOOT\.BIN' || true)
if [ -n "$BAD_FILES" ]; then
  echo "ERROR: Forbidden binary/proprietary files found in release stage:" >&2
  echo "$BAD_FILES" >&2
  exit 1
fi
PRIV_HITS=$(python3 - "$STAGE" <<'PY'
import re, sys
from pathlib import Path
stage = Path(sys.argv[1])
pat = re.compile(r"/Users/(?!Shared\b)[A-Za-z0-9._-]+|192\.168\.\d+\.\d+")
hits = []
for sub in ("scripts", "config", "boards", "patches"):
    root = stage / sub
    if not root.exists():
        continue
    for p in root.rglob("*"):
        if not p.is_file():
            continue
        txt = p.read_text(encoding="utf-8", errors="ignore")
        for m in pat.finditer(txt):
            # Ignore example RFC1918 docs in README/comments only if needed; keep strict here
            hits.append(f"{p.relative_to(stage)}: {m.group(0)}")
if hits:
    print("\n".join(hits[:20]))
PY
)
if [ -n "$PRIV_HITS" ]; then
  echo "ERROR: Private path/IP leaked into release stage:" >&2
  echo "$PRIV_HITS" >&2
  exit 1
fi
echo "PASS: zero proprietary binaries and zero private identifiers in stage."

echo "==> [4/4] Creating tar.gz archive & SHA256SUMS.txt..."
ARCHIVE="$OUT_DIR/${PKG_NAME}.tar.gz"
COPYFILE_DISABLE=1 tar -czf "$ARCHIVE" -C "$STAGE_PARENT" "$PKG_NAME"
(
  cd "$OUT_DIR"
  shasum -a 256 "${PKG_NAME}.tar.gz" > SHA256SUMS.txt
)

PATCH_FILE_COUNT="$(grep -c '^diff --git ' "$STAGE"/patches/v0.15.0-elden/*.patch | awk -F: '{s+=$2} END{print s}')"

cat > "$OUT_DIR/RELEASE_NOTES.md" <<EOF
## 联想拯救者 Y700 四代 (\`TB322FC\` / \`elden\`) 工具包发布 — \`${VERSION}\`

基于上游 \`onepluspad-2pro-macos\` **\`v0.15.0\`（\`c5dee36\` · TurnipMetal）** 构建，实机验收基线 **\`3fa7608f\`**（\`gpu_touch_wifi_usb_s4b6b_dpuflip\`，内核 SIP \`0x86f\` / \`csrutil disabled\`）。

> **合规声明**：本 Release 仅包含 \`BSD-2-Clause-Patent\` 开源配套工具、只读安全校验脚本、板级配置和纯文本补丁，**不含**任何苹果 macOS 镜像或联想/高通专有固件。

### 相比 \`v0.14.1-elden-toolkit2\` 的核心更新
- **USB-C 外接 2K 显示器（原生双屏即插即用）**：长边 Type-C 接扩展坞/显示器自动点亮原生 \`2560×1440@60Hz\` 扩展屏，100% 硬件 UBWC 5.0 零拷贝直出（0 欠载 / 0 SMMU 错），支持物理热插拔自动恢复；新增插坞锁屏守护（避免 \`AppleUSBXHCI\` 休眠卡死看门狗，拔坞后仍保持完整 \`s2idle state=3\` 深睡与 0.55 秒秒醒）。
- **全面升级上游 \`v0.15.0\` TurnipMetal（\`c5dee36\`）**：Adreno 830 实测 **1.88 TFLOPS** FP32（冷启动 45 ms、提交延迟 21.9 µs），100% DPU UBWC 5.0 压缩零拷贝，Wi-Fi 6 PCIe0 MSI 零丢包，\`BOOT.BIN\` 瘦身 30 MB。
- **PD/PPS 68W 原厂快充功率遥测修复**：修复 \`PowerSourceMap.h\` 与 \`EldenStatus.app\`，直充时准确显示真实入电池与适配器功率（双口实测可达 ~50W 入电池）。

### 压缩包内容
- **5 套预编译 macOS arm64 配套工具**：\`EldenStatus.app\` + \`elden-refreshd\`、\`EldenKeyboard.app\` v3.4、\`elden-ota\`、\`elden-haptic\`、\`EldenUnlock\`
- **\`v0.15.0-elden\` 8 模块纯文本补丁集**（${PATCH_FILE_COUNT} 个文件，零二进制占位）+ 双语 \`README-TOOLKIT.md\`
- **刷前只读体检与无损还原脚本**：\`elden-sign-boot.py\`、\`check_firmware_pins.py\`、\`verify_release.py\`、\`restore_android_boot.sh\`

---

## Legion Y700 Gen 4 (\`TB322FC\` / \`elden\`) Toolkit Release — \`${VERSION}\`

Zero-proprietary-firmware toolkit release built on top of upstream \`onepluspad-2pro-macos\` **\`v0.15.0\` (\`c5dee36\`, TurnipMetal)** and verified against hardware baseline **\`3fa7608f\`** (**\`gpu_touch_wifi_usb_s4b6b_dpuflip\`, kernel SIP \`0x86f\` / \`csrutil disabled\`**).

> **Compliance Notice**: This release contains **only** \`BSD-2-Clause-Patent\` open-source utilities, read-only safety/verification scripts, board metadata, and pure-text subsystem patches. It contains **zero** Apple macOS binaries and **zero** Lenovo/Qualcomm proprietary firmware.

### What's New Since \`v0.14.1-elden-toolkit2\`
- **USB-C DisplayPort Alt-Mode Native 2K Dual-Display (Boot Plug-and-Play)**:
  - Clean-room long-edge USB-C DP bring-up (FSA4480 SBU + QMP DP PLL + HBR2×2 TPS3 + disjoint DPU \`CTL1+LM4+DMA0+INTF0\`) with **100% hardware UBWC 5.0 zero-copy direct flip** at \`2560×1440@60Hz\`, physical hot-unplug/replug, HDMI 1.4 TMDS \`<=297 MHz\` filtering, \`Sm8750DisplayFollow\`, and \`Sm8750Policy\` docked sleep guard (prevents \`AppleUSBXHCI\` 32 s WDT hang while preserving full undocked \`s2idle state=3\` deep sleep: 29.46 s, \`cxsd/ddr\` 22 entries / 27.5 s, 0.55 s wake).
- **Upstream \`v0.15.0\` TurnipMetal Rebase (\`c5dee36\`)**:
  - Adreno 830 TurnipMetal (45 ms cold open, 21.9 µs submit, **1.88 TFLOPS** FP32 FMA, 6 MiB LLCC + IFPC), 100% DPU UBWC 5.0 compressed scanout with 0 underruns, Wi-Fi PCIe0 MSI zero-loss IRQs, \`asmb\` SIP \`0x86f\` parity, and 30 MB smaller \`BOOT.BIN\`.
- **PD/PPS 68 W Direct-Charge Power Telemetry Fix**:
  - Fixed \`PowerSourceMap.h\` and \`EldenStatus.app\` so ADSP 2:1 charge-pump direct-charge reports real battery/adapter wattage (verified up to ~50 W net battery charge on both USB-C ports).

### What's Included
- **5 Pre-built macOS arm64 Companion Utilities** (ad-hoc signed): \`EldenStatus.app\` + \`elden-refreshd\`, \`EldenKeyboard.app\` v3.4, \`elden-ota\`, \`elden-haptic\`, and \`EldenUnlock\`
- **Subsystem-Split \`v0.15.0\` Patch Series** (\`patches/v0.15.0-elden/01..08\`, ${PATCH_FILE_COUNT} files, pure text) + bilingual \`README-TOOLKIT.md\`
- **Read-Only Pre-Flight & Restore Suite**: \`elden-sign-boot.py\`, \`check_firmware_pins.py\`, \`verify_release.py\`, \`restore_android_boot.sh\`

### Call for \`TB322FC 12+256\` Data / 征集 12+256 分区体检数据 ([Issue #1](https://github.com/chenyuhao0628/legion-y700-gen4-macos/issues/1))
If you own a **TB322FC 12GB+256GB** (or another ZUXOS revision) and want to help add verified 256 GB partition templates without unlocking Bootloader, run the read-only checks in \`README-TOOLKIT.md\` and share the sanitized output on [Issue #1](https://github.com/chenyuhao0628/legion-y700-gen4-macos/issues/1).

### Checksums (\`SHA-256\`)
\`\`\`text
$(cat "$OUT_DIR/SHA256SUMS.txt")
\`\`\`
EOF

ls -lh "$ARCHIVE" "$OUT_DIR/SHA256SUMS.txt" "$OUT_DIR/RELEASE_NOTES.md"
echo "PASS ✅ Packaged $ARCHIVE"
