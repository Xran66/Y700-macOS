// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room GalaxyCore GC08A8 (8 MP front sensor) Phase C1 controller for
// Lenovo Legion Y700 Gen 4 (TB322FC / elden).
// Verified hardware truth: boards/elden/board.toml [camera.front],
// sm8750-lenovo-elden.dts (front_camera@31, MCLK4 19.2 MHz GPIO 93,
// Reset GPIO 7 Active-Low, CCI1_0 SDA=GPIO 117 / SCL=GPIO 118).
#pragma once
#include <stdint.h>

namespace eldengc08a8 {

constexpr uint8_t kI2cAddr = 0x31u;
constexpr uint16_t kRegChipIdHi = 0x03f0u;
constexpr uint16_t kExpectedChipId = 0x08a8u;

constexpr unsigned kResetGpio = 7u;
constexpr unsigned kMclkIndex = 4u;
constexpr unsigned kMclkGpio = 93u;
constexpr uint32_t kMclkHz = 19200000u;
constexpr unsigned kSdaGpio = 117u;
constexpr unsigned kSclGpio = 118u;
constexpr unsigned kPhyIndex = 4u;
constexpr uint32_t kLinkHz = 336000000u;

struct ProbeCycleResult {
    bool ok = false;
    uint16_t chipId = 0;
    uint8_t onEnable = 0xffu;
    uint8_t offEnable = 0xffu;
    bool zeroLeak = false;
    const char *step = "none";
};

struct ProbeSummary {
    unsigned passed = 0;
    unsigned total = 0;
    uint16_t lastChipId = 0;
    uint8_t endEnable = 0xffu;
    bool zeroLeak = false;
    const char *lastError = "none";
};

template <class Ops>
inline ProbeCycleResult probeOnce(Ops &ops) {
    ProbeCycleResult r{};
    bool resetOwned = false;
    bool railsOn = false;
    bool mclkOn = false;

    auto unwind = [&]() {
        if (resetOwned) {
            (void)ops.setReset(false);  // assert active-low reset
            ops.delayUs(1000u);
        }
        if (mclkOn) {
            ops.setMclk(false);
            mclkOn = false;
        }
        if (resetOwned) {
            ops.releaseReset();
            resetOwned = false;
        }
        if (railsOn) {
            uint8_t offEn = 0xffu;
            const bool offOk = ops.setRails(false, &offEn);
            r.offEnable = offEn;
            r.zeroLeak = offOk && ((offEn & 0x7fu) == 0u);
            railsOn = false;
        }
    };

    if (!ops.setReset(false)) {
        r.step = "reset_assert";
        unwind();
        return r;
    }
    resetOwned = true;

    uint8_t onEn = 0xffu;
    if (!ops.setRails(true, &onEn)) {
        r.step = "wl2868c_on";
        r.onEnable = onEn;
        // setRails(true) already powers off on failure; read off state cleanly.
        r.offEnable = onEn;
        r.zeroLeak = ((onEn & 0x7fu) == 0u);
        unwind();
        return r;
    }
    railsOn = true;
    r.onEnable = onEn;
    ops.delayUs(2000u);

    if (!ops.setMclk(true)) {
        r.step = "mclk4_on";
        unwind();
        return r;
    }
    mclkOn = true;
    ops.delayUs(2000u);

    if (!ops.setReset(true)) {
        r.step = "reset_deassert";
        unwind();
        return r;
    }
    ops.delayUs(6000u);

    uint16_t id = 0;
    bool readOk = ops.readReg16(kI2cAddr, kRegChipIdHi, id);
    if (!readOk) {
        ops.delayUs(5000u);
        readOk = ops.readReg16(kI2cAddr, kRegChipIdHi, id);
    }
    r.chipId = id;
    if (!readOk) {
        r.step = "i2c_read";
        unwind();
        return r;
    }
    if (id != kExpectedChipId) {
        r.step = "id_mismatch";
        unwind();
        return r;
    }

    unwind();
    if (!r.zeroLeak) {
        r.step = "zero_leak";
        return r;
    }
    r.ok = true;
    r.step = "none";
    return r;
}

template <class Ops>
inline ProbeSummary probeCycles(Ops &ops, unsigned count) {
    ProbeSummary s{};
    s.total = count;
    for (unsigned i = 0; i < count; ++i) {
        const ProbeCycleResult c = probeOnce(ops);
        s.lastChipId = c.chipId;
        s.endEnable = c.offEnable;
        s.zeroLeak = c.zeroLeak;
        if (c.ok) {
            ++s.passed;
        } else {
            s.lastError = c.step;
        }
        if (i + 1u < count) ops.delayUs(5000u);
    }
    if (s.passed == s.total && s.total > 0u) s.lastError = "none";
    return s;
}

}  // namespace eldengc08a8
