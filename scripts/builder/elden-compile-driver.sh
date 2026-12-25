#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build-host fast incremental driver compiler using an EXISTING locked Docker image
# (never triggers Docker rebuild or wipes builder/out/k27/kernel.macho).
#
# Usage:
#   ./scripts/builder/elden-compile-driver.sh ErhaiTouch drivers/board/erhai/touch/Nt36536.cpp drivers/board/erhai/touch/ErhaiTouch.json
set -euo pipefail

if [[ $# -lt 3 ]]; then
  echo "Usage: $0 <DriverName> <RelativeCppPath> <RelativeDescriptorJson> [extra_cpp ...]" >&2
  exit 2
fi

DRIVER="$1"
CPP_REL="$2"
DESC_REL="$3"
shift 3
EXTRA_CPPS=("$@")

REPO="${ELDEN_REPO:-/data/elden-macos/onepluspad-2pro-macos-v0.15.0}"
OUT="${ELDEN_OUT:-/data/elden-macos/out-v0.15.0}"
INP="${ELDEN_INP:-/data/elden-macos/inputs}"
DOCKER_IMG="${ELDEN_DOCKER_IMG:-erhai-macos-build:72bd104aabefd5bd}"

[[ -d "$REPO" ]] || { echo "ERROR: repo not found: $REPO" >&2; exit 1; }
[[ -d "$OUT/builder" ]] || { echo "ERROR: $OUT/builder missing (refusing to invoke tools/build)" >&2; exit 1; }
docker image inspect "$DOCKER_IMG" >/dev/null 2>&1 || {
  echo "ERROR: locked Docker image $DOCKER_IMG not found locally! Refusing to rebuild." >&2
  exit 1
}

OBJ_DIR="$OUT/native-kexts/$DRIVER"
BEFORE_MARKER="$(date +%s)"

echo "[elden-compile-driver] Compiling $DRIVER inside locked image $DOCKER_IMG (with -i)..."
docker run --rm -i --platform linux/amd64 --network none \
  --user "$(id -u):$(id -g)" \
  -v "$OUT:/build" \
  -v "$REPO:/project:ro" \
  -v "$INP/MacOSX26.1.sdk:/macos-sdk:ro" \
  -w /build/builder \
  -e HOME=/tmp \
  -e PATH=/usr/lib/llvm-21/bin:/usr/bin:/bin \
  -e PYTHONDONTWRITEBYTECODE=1 \
  -e MACOS_SDK=/macos-sdk \
  -e DRIVER_NAME="$DRIVER" \
  -e CPP_LIST="$CPP_REL ${EXTRA_CPPS[*]:-}" \
  -e DESC_REL="$DESC_REL" \
  "$DOCKER_IMG" \
  python3 - <<'PY'
import os, runpy
from pathlib import Path

d = runpy.run_path("/project/tools/build-support/drivers.py")
d["stage_common_headers"]()
inc = Path("/build/native-kexts/include")
driver = os.environ["DRIVER_NAME"]
cpps = [Path("/project") / p for p in os.environ["CPP_LIST"].split() if p.strip()]
desc = Path("/project") / os.environ["DESC_REL"]

if driver == "Sm8750Wifi":
    wifi_work = Path("/build/wifi")
    board_hdr = wifi_work / "ErhaiWifiBoard.h"
    if not board_hdr.is_file():
        raise SystemExit(f"ERROR: {board_hdr} missing; generate via wifi-kexts.py first")
    wifi_root = Path("/project/drivers/soc/wifi")
    includes = [wifi_work, wifi_root / "Sm8750Wifi", wifi_root / "include", d["INCLUDE"]]
    d["compile_driver"](driver, cpps, includes, descriptor=desc)
else:
    d["compile_driver"](
        driver,
        cpps,
        [inc],
        ["U:TARGET_OS_OSX", "TARGET_OS_OSX=1"],
        descriptor=desc,
    )
print(f"Compiled {driver}: {[p.name for p in cpps]}")
PY

FRESH_COUNT=$(find "$OBJ_DIR" -maxdepth 2 -name '*.o' -newermt "@$((BEFORE_MARKER - 1))" | wc -l)
if [[ "$FRESH_COUNT" -lt 1 ]]; then
  echo "FAIL: no .o files updated under $OBJ_DIR (silent compile no-op detected)!" >&2
  exit 1
fi
echo "PASS ✅ Updated $FRESH_COUNT object file(s) under $OBJ_DIR:"
ls -lh "$OBJ_DIR"/*.o
