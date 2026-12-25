#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Join the panel's factory luminance calibration to its backlight register codes."""
from pathlib import Path
import re
import sys
import tomllib
import xml.etree.ElementTree as ET
from decimal import Decimal

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]


def _generate_aw99706(board, destination):
    # Lenovo Legion Y700 Gen 4 (TB322FC / elden): single AW99706 on I2C10 (GPIO 8/9, addr 0x76, HWEN GPIO 88).
    # 12-bit hardware brightness code (0..4095); 2048 logical levels with smooth perceptual gamma curve (~2..500 nits).
    sda, scl = board["i2c_pins"][0]
    hwen = int(board.get("hwen_gpio", 88))
    addr = int(board["address"])
    tlmm = int(board["tlmm"])
    min_level = 16
    last_level = 2047
    boot_level = int(board.get("default_level", 1024))
    min_nits = 2.14
    max_nits = 500.0
    rows = []
    prev_nits = 0
    prev_code = 0
    for i in range(last_level + 1):
        if i == 0:
            nits_fp = 0
            code = 0
        else:
            frac = i / float(last_level)
            # Smooth gamma (~2.0) curve so low-end slider steps feel natural on the 8.8-inch LCD.
            nits = min_nits + (max_nits - min_nits) * (frac ** 2.0)
            nits_fp = max(prev_nits, int(round(nits * 65536.0)))
            code = max(35, min(4095, int(round(35 + 4060.0 * (frac ** 1.8)))))
            if code < prev_code:
                code = prev_code
            prev_nits = nits_fp
            prev_code = code
        rows.append(f"{{{nits_fp}u, {code}}}")
    lines = [
        "// Generated from the elden board contract (AW99706 12-bit backlight).",
        "#pragma once",
        "#include <stdint.h>",
        "#define ELDEN_BACKLIGHT_AW99706 1",
        f"constexpr uint64_t kTlmm = {tlmm:#x}ULL;",
        f"constexpr unsigned kPins[1][2] = {{{{{sda}, {scl}}}}};",
        f"constexpr unsigned kHwenPin = {hwen}u;",
        f"constexpr uint8_t kAddress = {addr:#x}, kSinks = 0x78u;",
        f"constexpr unsigned kMinLevel = {min_level}, kLastLevel = {last_level};",
        f"constexpr unsigned kBootLevel = {boot_level};",
        "struct CalPoint { uint32_t nits; uint16_t code; };",
        "constexpr CalPoint kPanel[] = {",
    ]
    lines.extend("    " + ", ".join(rows[i:i + 6]) + "," for i in range(0, len(rows), 6))
    destination.write_text("\n".join([*lines, "};", ""]))


def generate(board_path, destination):
    board = tomllib.loads(board_path.read_text())["display"]["backlight"]
    if board.get("controller") == "aw99706":
        _generate_aw99706(board, destination)
        return
    # The stock panel calibration and the OnePlus register map; their .license files name the sources.
    table = ET.fromstring((HERE / "vendor/display_brightness_config_P_D.xml").read_bytes()).find("brightness_table")
    body = re.search(rb"backlight_map\s*\[[^\]]*\]\s*=\s*\{([^}]*)\}", (HERE / "vendor/oplus_bl_ic_ktz8868.h").read_bytes(), re.S)
    codes = [int(x) for x in re.findall(rb"\d+", body[1])]
    rows = []
    high = 0
    for i, line in enumerate(table.findall("level")):
        level, dbv, nits, _ = (Decimal(v.strip()) for v in line.text.split(","))
        if level != i or dbv != i:
            raise ValueError("Unexpected panel calibration index")
        # Small reversals in the factory samples should not dim a rising slider.
        high = max(high, int(round(nits * 65536)))
        rows.append(f"{{{high}u, {codes[i]}}}")
    if len(rows) != 2048 or len(codes) != len(rows) or codes != sorted(codes) or codes[-1] != 2047:
        raise ValueError("Unexpected KTZ8868 calibration dimensions")
    pins = ", ".join("{%d, %d}" % tuple(pair) for pair in board["i2c_pins"])
    sinks = sum(1 << bit for bit in board["led_sources"])
    lines = ["// Generated from the Erhai board and stock display calibration.",
             "#include <stdint.h>", f"constexpr uint64_t kTlmm = {board["tlmm"]:#x}ULL;",
             f"constexpr unsigned kPins[2][2] = {{{pins}}};",
             f"constexpr uint8_t kAddress = {board["address"]:#x}, kSinks = {sinks:#x};",
             f"constexpr unsigned kMinLevel = {int(table.attrib["min"])}, kLastLevel = {len(rows)-1};",
             f"constexpr unsigned kBootLevel = {board["default_level"]};",
             "struct CalPoint { uint32_t nits; uint16_t code; };",
             "constexpr CalPoint kPanel[] = {"]
    lines.extend("    " + ", ".join(rows[i:i + 6]) + "," for i in range(0, len(rows), 6))
    destination.write_text("\n".join([*lines, "};", ""]))


if __name__ == "__main__":
    generate(Path(sys.argv[1]), Path(sys.argv[2]))
