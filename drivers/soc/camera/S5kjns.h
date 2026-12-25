// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room Samsung S5KJNS (rear 50 MP / 12.5 MP 4-in-1) sensor contract & Phase R1 probe
// for Lenovo Legion Y700 Gen 4 (TB322FC / elden).
#pragma once
#include <stdint.h>

namespace eldens5kjns {

constexpr uint8_t  kI2cAddr        = 0x56u;
constexpr uint16_t kRegChipId      = 0x0000u;
constexpr uint16_t kExpectedChipId = 0x38eeu;
constexpr uint16_t kRegPage        = 0x6028u;
constexpr uint16_t kPageDirect     = 0x4000u;
constexpr uint16_t kRegStreamCtrl  = 0x0100u;
constexpr uint16_t kRegGroupHold   = 0x0104u;
constexpr uint16_t kRegExposureHi  = 0x0202u;
constexpr uint16_t kRegExposureLo  = 0x0203u;
constexpr uint16_t kRegGainHi      = 0x0204u;
constexpr uint16_t kRegGainLo      = 0x0205u;

constexpr unsigned kResetGpio      = 11u;
constexpr unsigned kMclkGpio       = 92u;
constexpr uint32_t kMclkHz         = 19200000u;
constexpr unsigned kSdaGpio        = 113u;
constexpr unsigned kSclGpio        = 114u;
constexpr unsigned kPhyIndex       = 3u;
constexpr unsigned kLanes          = 4u;
constexpr uint64_t kLinkHz         = 672000000ULL;

constexpr uint32_t kWidth          = 4080u;
constexpr uint32_t kHeight         = 3072u;
constexpr uint32_t kRaw10Stride    = 5104u;  // ALIGN(4080 * 10 / 8, 16)
constexpr uint32_t kRaw10FrameBytes = kRaw10Stride * kHeight;  // 15,679,488 B (< 16 MiB)

constexpr uint32_t kVts            = 3184u;
constexpr uint32_t kExpMin         = 2u;
constexpr uint32_t kExpMax         = 3174u;
constexpr uint32_t kDefaultExp     = 1200u;
constexpr uint32_t kGainMin        = 32u;    // 1.0x (gainUnit = 32)
constexpr uint32_t kGainMax        = 2048u;  // 64.0x
constexpr uint32_t kDefaultGain    = 64u;    // 2.0x
constexpr uint32_t kBlack          = 64u;    // 0xb134 = 0x0040

struct ProbeResult {
    bool ok = false;
    bool zeroLeak = false;
    uint16_t chipId = 0;
    uint8_t wl2868cEndEnable = 0xffu;
    unsigned cyclesPassed = 0;
    unsigned cyclesAttempted = 0;
    const char *error = "none";
};

// Matches Linux s5kjns_power_on/off: reset LOW -> 1 ms -> WL2868C rear rails ON ->
// reset HIGH -> 1 ms -> MCLK3 19.2 MHz ON -> 15 ms -> read 0x0000 == 0x38ee ->
// MCLK3 OFF -> 10 ms -> reset LOW -> 1 ms -> WL2868C all OFF (0x80).
template <class Ops>
inline ProbeResult probeRear(Ops &ops, unsigned cycles = 3u) {
    ProbeResult res{};
    if (cycles < 1u) cycles = 1u;
    res.cyclesAttempted = cycles;

    for (unsigned c = 0; c < cycles; ++c) {
        bool railsOn = false;
        bool mclkOn = false;
        bool resetOwned = false;
        bool cycleOk = false;
        const char *err = "none";

        do {
            if (!ops.setReset(false)) { err = "reset_assert"; break; }
            resetOwned = true;
            ops.delayUs(1000u);

            uint8_t onEn = 0xffu;
            if (!ops.setRails(true, &onEn)) { err = "wl2868c_rear_on"; break; }
            railsOn = true;
            ops.delayUs(1000u);

            if (!ops.setReset(true)) { err = "reset_deassert"; break; }
            ops.delayUs(1000u);

            if (!ops.setMclk(true)) { err = "mclk3_on"; break; }
            mclkOn = true;
            ops.delayUs(15000u);

            uint16_t id = 0;
            if (!ops.readReg16(kI2cAddr, kRegChipId, id)) {
                ops.delayUs(5000u);
                if (!ops.readReg16(kI2cAddr, kRegChipId, id)) {
                    err = "i2c_id_read";
                    break;
                }
            }
            res.chipId = id;
            if (id != kExpectedChipId) { err = "chip_id_mismatch"; break; }
            cycleOk = true;
        } while (false);

        if (mclkOn) {
            (void)ops.setMclk(false);
            ops.delayUs(10000u);
        }
        if (resetOwned) {
            (void)ops.setReset(false);
            ops.delayUs(1000u);
        }
        uint8_t offEn = 0xffu;
        const bool offOk = railsOn ? ops.setRails(false, &offEn) : ops.readRailsEnable(offEn);
        if (resetOwned) ops.releaseReset();

        res.wl2868cEndEnable = offEn;
        res.zeroLeak = offOk && ((offEn & 0x7fu) == 0u);
        if (!cycleOk || !res.zeroLeak) {
            res.error = !cycleOk ? err : "wl2868c_leak";
            res.ok = false;
            return res;
        }
        ++res.cyclesPassed;
        if (c + 1u < cycles) ops.delayUs(3000u);
    }

    res.ok = (res.cyclesPassed == cycles) && res.zeroLeak;
    return res;
}

}  // namespace eldens5kjns
