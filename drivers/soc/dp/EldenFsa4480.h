// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room ON Semi FSA4480 USB-C SBU/USB2 switch register model for Lenovo Legion Y700 Gen 4 (TB322FC / elden).
// Hardware contract: QUPv3 SE5 I2C (TLMM GPIO 52 SDA / GPIO 53 SCL):
//   0x43 = connector@0 (long-edge USB 3.2 + DP Alt-Mode)
//   0x42 = connector@1 (short-edge USB 2.0 + 68W PD)
// DP-0 stage is strictly READ-ONLY: zero register writes are emitted on I2C.
#pragma once
#include <stdint.h>

namespace sm8750dp {

constexpr uint32_t kEldenTlmmBase = 0x0f100000u;
constexpr unsigned kEldenFsa4480SdaGpio = 52u;
constexpr unsigned kEldenFsa4480SclGpio = 53u;
constexpr uint8_t kEldenFsa4480LongAddr = 0x43u;   // connector@0 (long-edge DP + USB3)
constexpr uint8_t kEldenFsa4480ShortAddr = 0x42u;  // connector@1 (short-edge USB2 + PD)

// FSA4480 register offsets (read-only subset in DP-0)
constexpr uint8_t kFsa4480RegDeviceId = 0x00u;
constexpr uint8_t kFsa4480RegSwitchEnable = 0x04u;
constexpr uint8_t kFsa4480RegSwitchSelect = 0x05u;
constexpr uint8_t kFsa4480RegSwitchStatus0 = 0x06u;
constexpr uint8_t kFsa4480RegSwitchStatus1 = 0x07u;

// FSA4480 SWITCH_ENABLE (0x04) bits
constexpr uint8_t kFsa4480EnableDevice = 0x80u;  // BIT(7)
constexpr uint8_t kFsa4480EnableSbu = 0x60u;     // GENMASK(6, 5)
constexpr uint8_t kFsa4480EnableUsb = 0x18u;     // GENMASK(4, 3)

// FSA4480 SWITCH_SELECT (0x05) bits
constexpr uint8_t kFsa4480SelSbuReverse = 0x60u; // GENMASK(6, 5): SBU1<->SBU2 swap
constexpr uint8_t kFsa4480SelUsb = 0x18u;        // GENMASK(4, 3): DN_L/DP_R to USB

struct Fsa4480Plan {
    bool valid = false;
    uint8_t enable = 0;
    uint8_t select = 0;
};

// Pure state-plan calculation for FSA4480 (replaces incompatible OnePlus WCD9390-USBSS wcdPlan).
// orientation: 0 = normal (CC1), 1 = reverse (CC2), >1 = unknown/unplugged.
constexpr Fsa4480Plan fsa4480Plan(bool dp, uint8_t orientation) {
    if (!dp) {
        // USB-only safe state: DEVICE_ENABLE | USB2 D+/D-, SBU disconnected.
        return {true, uint8_t(kFsa4480EnableDevice | kFsa4480EnableUsb), kFsa4480SelUsb};
    }
    if (orientation > 1u) return {};
    // DP Alt-Mode (Pin C/D/E/F): keep USB 2.0 D+/D- enabled and route SBU1/SBU2 for AUX.
    const uint8_t en = uint8_t(kFsa4480EnableDevice | kFsa4480EnableUsb | kFsa4480EnableSbu);
    const uint8_t sel = uint8_t(kFsa4480SelUsb | (orientation == 1u ? kFsa4480SelSbuReverse : 0u));
    return {true, en, sel};
}

struct Fsa4480Snapshot {
    bool valid = false;
    uint8_t deviceId = 0;
    uint8_t switchEnable = 0;
    uint8_t switchSelect = 0;
    uint8_t switchStatus0 = 0;
    uint8_t switchStatus1 = 0;
};

constexpr bool fsa4480SbuEnabled(const Fsa4480Snapshot &s) {
    return s.valid && ((s.switchEnable & kFsa4480EnableDevice) != 0) &&
           ((s.switchEnable & kFsa4480EnableSbu) == kFsa4480EnableSbu);
}

constexpr bool fsa4480SbuReversed(const Fsa4480Snapshot &s) {
    return s.valid && ((s.switchSelect & kFsa4480SelSbuReverse) == kFsa4480SelSbuReverse);
}

constexpr bool fsa4480UsbEnabled(const Fsa4480Snapshot &s) {
    return s.valid && ((s.switchEnable & kFsa4480EnableDevice) != 0) &&
           ((s.switchEnable & kFsa4480EnableUsb) == kFsa4480EnableUsb) &&
           ((s.switchSelect & kFsa4480SelUsb) == kFsa4480SelUsb);
}

constexpr bool fsa4480MatchesPlan(const Fsa4480Snapshot &s, const Fsa4480Plan &p) {
    if (!s.valid || !p.valid) return false;
    constexpr uint8_t kEnableMask = uint8_t(kFsa4480EnableDevice | kFsa4480EnableSbu | kFsa4480EnableUsb);
    constexpr uint8_t kSelectMask = uint8_t(kFsa4480SelSbuReverse | kFsa4480SelUsb);
    return (s.switchEnable & kEnableMask) == (p.enable & kEnableMask) &&
           (s.switchSelect & kSelectMask) == (p.select & kSelectMask);
}

}  // namespace sm8750dp
