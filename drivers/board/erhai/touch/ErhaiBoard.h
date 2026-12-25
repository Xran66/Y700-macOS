// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC / elden Novatek NT36536 SPI touch (GPIO 48..51, IRQ 162, panelReset 98, 1904x3040 portrait).
#pragma once
#include <stdint.h>
namespace erhai {
constexpr uint32_t tlmm = 0xf100000, stride = 0x1000;
constexpr unsigned miso = 48, mosi = 49, clk = 50, cs = 51, irq = 162;
constexpr unsigned panelReset = 98, spiMaxHz = 10000000;
constexpr int width = 1904, height = 3040;
constexpr char firmwarePath[] = "/Library/Firmware/novatek/novatek_ts_csot_3k_fw.bin";
constexpr unsigned imageSize = 253952;
constexpr uint8_t digest[] = {
    0x41, 0x32, 0x16, 0xd0, 0xe8, 0x73, 0x80, 0x78, 0x41, 0x4f, 0xa6, 0x81, 0x26, 0x24, 0x39, 0xab, 0x6d, 0x1c, 0x18, 0x1f, 0x02, 0x97, 0x42, 0x15, 0xe0, 0x39, 0x4f, 0x10, 0x2f, 0xcc, 0x08, 0xdc
};
}
