// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, host-testable register and power-sequencing logic for dual Awinic AW88461 (PID 0x2308)
// SmartPAs on Lenovo Legion Y700 Gen 4 (TB322FC / elden).
// Register map and PWDN -> PLL lock -> AMPPD -> TXEN + fault recovery + pop-free fade follow
// Linux aw88461.c; Secondary MI2S SD1 attenuation floor concept acknowledges miaoyu Y700-macOS.
#pragma once
#include <stdint.h>

namespace elden::aw88461 {

struct RegPair {
    uint16_t reg;
    uint16_t value;
};

constexpr uint8_t kRegId       = 0x00u;
constexpr uint8_t kRegSysst    = 0x01u;
constexpr uint8_t kRegSysintm  = 0x03u;
constexpr uint8_t kRegSysctrl  = 0x04u;
constexpr uint8_t kRegSysctrl2 = 0x05u;
constexpr uint8_t kRegI2sctrl1 = 0x06u;
constexpr uint8_t kRegNgctrl3  = 0x5eu;

constexpr uint16_t kChipId        = 0x2308u;
constexpr uint16_t kSoftResetVal  = 0x55aau;

constexpr uint16_t kBitPwdn       = 0x0001u;
constexpr uint16_t kBitAmppd      = 0x0002u;
constexpr uint16_t kBitHmute      = 0x0100u;
constexpr uint16_t kBitTxen       = 0x2000u;
constexpr uint16_t kBitUlsHmute   = 0x8000u;
constexpr uint16_t kParkedMask    = kBitPwdn | kBitAmppd | kBitHmute | kBitUlsHmute; // 0x8103

constexpr uint16_t kVolMask       = 0x03ffu;
constexpr uint16_t kMuteVol       = 0x03ffu; // 1023 = -96.23 dB (full mute)

constexpr uint16_t kSysstPllLock    = 0x0011u; // BIT(4) | BIT(0)
constexpr uint16_t kSysstSwitching  = 0x0100u; // BIT(8)
constexpr uint16_t kSysstBoostReady = 0x0200u; // BIT(9)
constexpr uint16_t kSysstFaults     = 0x080au; // BIT(11) | BIT(3) | BIT(1) (sticky HW faults)
constexpr uint16_t kNgEnableBit     = 0x0001u;

// Anti-burnout hardware attenuation ceiling (raw SYSCTRL2.VOL steps, ~0.094 dB/step):
// Stock Music profile is 11 (~-1.0 dB). Without ADSP IV-sense thermal/excursion protection,
// clamp hardware attenuation to >= 107 (11 + 96, ~-9 dB below stock) unconditionally,
// and default conservatively to 171 (11 + 160, ~-15 dB below stock).
constexpr uint16_t kProfileDefaultAtten  = 11u;
constexpr uint16_t kMinHardwareAtten     = 107u;
constexpr uint16_t kDefaultHardwareAtten = 171u;
constexpr uint16_t kFadeStep             = 64u;

constexpr bool isAllowedProfileReg(uint16_t reg) {
    return reg >= 0x03u && reg <= 0x6du;
}

constexpr uint16_t clampAttenuation(uint32_t requested) {
    if (requested < kMinHardwareAtten) return kMinHardwareAtten;
    if (requested > kMuteVol) return kMuteVol;
    return uint16_t(requested);
}

constexpr uint16_t sanitizeProfileReg(uint16_t reg, uint16_t value) {
    if (reg == kRegSysintm) return 0xffffu;
    if (reg == kRegSysctrl) return uint16_t((value | kParkedMask) & ~kBitTxen);
    if (reg == kRegSysctrl2) return uint16_t((value & ~kVolMask) | kMuteVol);
    return value;
}

constexpr uint16_t readyMaskForNoiseGate(uint16_t ngctrl3) {
    return uint16_t(kSysstPllLock | kSysstBoostReady | ((ngctrl3 & kNgEnableBit) ? 0u : kSysstSwitching));
}

enum class SysstState : uint8_t { waiting, ready, fault };

constexpr SysstState classifySysst(uint16_t sysst, uint16_t needMask) {
    if ((sysst & kSysstFaults) != 0u) return SysstState::fault;
    if ((sysst & needMask) == needMask) return SysstState::ready;
    return SysstState::waiting;
}

constexpr uint16_t nextFadeAtten(uint16_t current, uint16_t target, uint16_t step = kFadeStep) {
    if (current == target || step == 0u) return target;
    if (current > target) {
        return (current - target > step) ? uint16_t(current - step) : target;
    }
    return (target - current > step) ? uint16_t(current + step) : target;
}

template <class Ops>
bool updateBits(Ops &ops, unsigned ch, uint8_t reg, uint16_t mask, uint16_t val) {
    uint16_t old = 0;
    if (!ops.read(ch, reg, old)) return false;
    return ops.write(ch, reg, uint16_t((old & ~mask) | (val & mask)));
}

template <class Ops>
bool parkAmpDown(Ops &ops, unsigned ch) {
    bool ok = true;
    if (!updateBits(ops, ch, kRegSysctrl, kBitHmute | kBitUlsHmute, kBitHmute | kBitUlsHmute)) ok = false;
    if (!updateBits(ops, ch, kRegSysctrl, kBitTxen, 0u)) ok = false;
    if (!updateBits(ops, ch, kRegSysctrl2, kVolMask, kMuteVol)) ok = false;
    if (!updateBits(ops, ch, kRegSysctrl, kBitPwdn | kBitAmppd, kBitPwdn | kBitAmppd)) ok = false;
    return ok;
}

template <class Ops>
bool configureAmp(Ops &ops, unsigned ch, const RegPair *regs, unsigned count,
                  uint16_t *outExpectedI2s, uint16_t *outProfileTxen) {
    if (!regs || count == 0u) return false;
    for (unsigned i = 0; i < count; ++i) {
        if (!isAllowedProfileReg(regs[i].reg)) return false;
    }
    if (!ops.write(ch, kRegId, kSoftResetVal)) return false;
    ops.sleepMs(2u);
    uint16_t expectedI2s = 0u;
    uint16_t profileTxen = 0u;
    bool sawI2s = false;
    for (unsigned i = 0; i < count; ++i) {
        const uint16_t r = regs[i].reg;
        const uint16_t raw = regs[i].value;
        if (r == kRegI2sctrl1) { expectedI2s = raw; sawI2s = true; }
        if (r == kRegSysctrl) { profileTxen = uint16_t(raw & kBitTxen); }
        if (!ops.write(ch, uint8_t(r), sanitizeProfileReg(r, raw))) return false;
    }
    if (!sawI2s) return false;
    uint16_t ctl = 0u, i2s = 0u, intm = 0u;
    if (!ops.read(ch, kRegSysctrl, ctl) || !ops.read(ch, kRegI2sctrl1, i2s) || !ops.read(ch, kRegSysintm, intm)) {
        return false;
    }
    if ((ctl & kParkedMask) != kParkedMask || (ctl & kBitTxen) != 0u || i2s != expectedI2s || intm != 0xffffu) {
        return false;
    }
    if (outExpectedI2s) *outExpectedI2s = expectedI2s;
    if (outProfileTxen) *outProfileTxen = profileTxen;
    return true;
}

template <class Ops>
bool fadeVolume(Ops &ops, unsigned ch, uint16_t from, uint16_t to, unsigned delayUs) {
    uint16_t v = from;
    for (;;) {
        if (!updateBits(ops, ch, kRegSysctrl2, kVolMask, v)) return false;
        if (v == to) return true;
        ops.delayUs(delayUs);
        v = nextFadeAtten(v, to, kFadeStep);
    }
}

template <class Ops>
bool stopAmp(Ops &ops, unsigned ch, uint16_t currentAtten) {
    const uint16_t startVol = (currentAtten > kMuteVol) ? kMuteVol : currentAtten;
    if (!updateBits(ops, ch, kRegSysctrl, kBitUlsHmute, kBitUlsHmute)) return parkAmpDown(ops, ch), false;
    if (!fadeVolume(ops, ch, startVol, kMuteVol, 200u)) return parkAmpDown(ops, ch), false;
    if (!updateBits(ops, ch, kRegSysctrl, kBitHmute, kBitHmute)) return parkAmpDown(ops, ch), false;
    ops.sleepMs(10u);
    if (!updateBits(ops, ch, kRegSysctrl, kBitTxen, 0u)) return parkAmpDown(ops, ch), false;
    ops.sleepMs(1u);
    if (!updateBits(ops, ch, kRegSysctrl, kBitPwdn | kBitAmppd, kBitPwdn | kBitAmppd)) return parkAmpDown(ops, ch), false;
    return true;
}

template <class Ops>
bool pollSysst(Ops &ops, unsigned ch, uint16_t needMask, unsigned maxPolls, uint16_t *outSysst, bool *outFaulted) {
    uint16_t st = 0u;
    for (unsigned i = 0; i < maxPolls; ++i) {
        ops.sleepMs(2u);
        if (!ops.read(ch, kRegSysst, st)) {
            if (outSysst) *outSysst = st;
            return false;
        }
        const SysstState state = classifySysst(st, needMask);
        if (state == SysstState::fault) {
            if (outSysst) *outSysst = st;
            if (outFaulted) *outFaulted = true;
            return false;
        }
        if (state == SysstState::ready) {
            if (outSysst) *outSysst = st;
            return true;
        }
    }
    if (outSysst) *outSysst = st;
    return false;
}

template <class Ops>
bool startAmp(Ops &ops, unsigned ch, uint32_t requestedAtten, uint16_t profileTxen,
              uint16_t *outSysst, bool *outFaulted) {
    if (outFaulted) *outFaulted = false;
    const uint16_t target = clampAttenuation(requestedAtten);

    if (!updateBits(ops, ch, kRegSysctrl, kBitPwdn, 0u)) return false;
    if (!pollSysst(ops, ch, kSysstPllLock, 15u, outSysst, outFaulted)) return false;

    if (!updateBits(ops, ch, kRegSysctrl, kBitAmppd, 0u)) return false;
    uint16_t ng = 0u;
    if (!ops.read(ch, kRegNgctrl3, ng)) return false;
    const uint16_t need = readyMaskForNoiseGate(ng);
    if (!pollSysst(ops, ch, need, 12u, outSysst, outFaulted)) return false;

    if (!updateBits(ops, ch, kRegSysctrl, kBitTxen | kBitHmute | kBitUlsHmute, profileTxen)) return false;
    if (!fadeVolume(ops, ch, kMuteVol, target, 150u)) return false;

    uint16_t ctl = 0u, vol = 0u;
    if (!ops.read(ch, kRegSysctrl, ctl) || !ops.read(ch, kRegSysctrl2, vol)) return false;
    if ((ctl & kParkedMask) != 0u || (vol & kVolMask) != target) return false;
    return true;
}

}  // namespace elden::aw88461
