#!/bin/bash
# Compile one Sm8750Gpu kext source against the pinned XNU headers, matching the
# XNU DEVELOPMENT arm64e (BCM2837) recipe that y700-macos/tools/build-support/drivers.py
# expects (output object must be ABI-compatible with the prebuilt Sm8750Gpu objects).
#
# Run INSIDE the build container (ghcr.io/yzddmr6/erhai-macos-build:72bd104aabefd5bd):
#
#   docker run --rm \
#       -v "$REPO/y700-macos":/project \
#       -v "$XNU_TREE":/xnu \
#       -v "$SDK":/macos-sdk \
#       -v "$PWD/y700_nativemetal/kext":/kb \
#       -w /project \
#       erhai-macos-build:72bd104aabefd5bd \
#       bash /kb/compile_sm8750gpu.sh drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoPublish.cpp /out/NativeAdrenoPublish.o
#
# Two things are easy to get wrong and both crash the booted kernel:
#   * XNU_TARGET_OS_OSX / XNU_PLATFORM_MacOSX / ARM_LARGE_MEMORY / VM_KERNEL_LINK_ADDRESS:
#     without them OSMetaClass's APPLE_KEXT_VTABLE_PADDING has the wrong number of
#     _RESERVED slots and the kernel panics during GPU init (vtable mismatch).
#   * -fptrauth-calls -fptrauth-function-pointer-type-discrimination:
#     without them calls through function pointers are emitted as blraaz instead of
#     typed blraa and die on PAC authentication after launchd starts WindowServer.
set -u
B=${KB:-/kb}
REPO=${REPO:-/project}
DRV=$REPO/drivers
GPU=$DRV/soc/gpu
A=$GPU/Sm8750Gpu/adreno830
SOC=$A/platform/sm8750
KITS=$GPU/Sm8750Gpu/kits
BOARD=$GPU/Sm8750Gpu/board
XNU=${XNU:-/xnu}
SDK=${SDK:-/macos-sdk}
SRC=${1:?source}
OUT=${2:?object}

CC=${CC:-/usr/lib/llvm-21/bin/clang++}

# Stage the out-of-tree headers the kext sources include (same set drivers.py stages).
if [ ! -f "$B/include/ErhaiWifiBoard.h" ] || [ ! -f "$B/include/LogLine.h" ]; then
  python3 - "$REPO" "$B" <<'EOF'
import sys, pathlib, subprocess
repo = pathlib.Path(sys.argv[1]); kb = pathlib.Path(sys.argv[2])
inc = kb / 'include'; inc.mkdir(parents=True, exist_ok=True)
drv = repo / 'drivers'
for rel in ('common/smmu/Sm8750SmmuLock.h', 'common/smmu/DramStage1.h', 'common/log/LogLine.h',
            'soc/frametrace/FrameTrace.h', 'soc/gpu/DisplayHold.h'):
    src = drv / rel
    (inc / src.name).write_bytes(src.read_bytes())
board = repo / 'boards/erhai/board.toml'
hdr = drv / 'soc/wifi/board-header.py'
if board.is_file() and hdr.is_file():
    subprocess.run([sys.executable, str(hdr), str(board), str(inc / 'ErhaiWifiBoard.h')], check=True)
EOF
fi

"$CC" -target arm64e-apple-ios26.0 -isysroot "$SDK" \
  -std=gnu++2b -fsized-deallocation -fapple-kext \
  -nostdlibinc -ferror-limit=10000 -fno-builtin -fno-common -ftrivial-auto-var-init=zero \
  -fsigned-bitfields -fmerge-all-constants -fno-c++-static-destructors \
  -mkernel -march=armv8.5a+crypto \
  -Darm64 -DARM64 -D__ARM64__ -DLP64 -DPAGE_SIZE_FIXED \
  -DVM_KERNEL_LINK_ADDRESS=0xfffffe0007004000 -DARM_LARGE_MEMORY=1 -UARM_LARGE_MEMORY_KERNONLY \
  -momit-leaf-frame-pointer -fno-strict-aliasing -D__API__=v4 \
  -DAPPLE -DKERNEL -DKERNEL_PRIVATE -DXNU_KERNEL_PRIVATE -DPRIVATE -D__MACHO__=1 \
  -Dvolatile=__volatile -DXNU_KERN_EVENT_DATA_IS_VLA -DCURRENT_MACHINE_CONFIG_LC=bcm2837 \
  -DXNU_TARGET_OS_OSX -DXNU_PLATFORM_MacOSX \
  -DARM64_BOARD_CONFIG_BCM2837 \
  -D__PTRAUTH_INTRINSICS__=1 -DADRENO830_MACOS -DSM8750_KEXT_NAME='"Gpu"' \
  -O2 -fptrauth-calls -fptrauth-function-pointer-type-discrimination \
  -Wno-everything \
  -I"$B/include" \
  -I"$A" -I"$SOC" -I"$KITS/ArmSmmu4K" -I"$KITS/AdrenoPM4" -I"$BOARD" -I"$GPU" \
  -I"$DRV/common/include" -I"$DRV/common/irq" -I"$DRV/common/smmu" -I"$DRV/common/scm" \
  -I"$DRV/common/mdt" -I"$DRV/common/fat" -I"$DRV/common/rpmh" -I"$DRV/common/hid" \
  -I"$XNU/osfmk" -I"$XNU/bsd" -I"$XNU/libkern" -I"$XNU/iokit" -I"$XNU/pexpert" \
  -I"$XNU/security" -I"$XNU/EXTERNAL_HEADERS" -I"$SDK/System/Library/Frameworks/Kernel.framework/Versions/A/Headers" -I"$SDK/usr/include" \
  -c "$SRC" -o "$OUT"
