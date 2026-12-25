// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Aw88461Logic.h: attenuation ceiling, register sanitization,
// Noise-Gate SYSST mask, sticky fault abort, soft-reset configure, and pop-free fade stop.
#include "../Aw88461Logic.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace elden::aw88461;

struct FakeAmp {
    uint16_t regs[2][128] = {};
    uint16_t sysstSeq[2][8] = {};
    unsigned sysstIdx[2] = {};
    unsigned sysstLen[2] = {};
    unsigned totalSleepMs = 0;
    unsigned totalDelayUs = 0;
    bool softResetSeen[2] = {};
    std::vector<uint16_t> volWrites[2];

    bool read(unsigned ch, uint8_t reg, uint16_t &val) {
        if (reg == kRegSysst && sysstLen[ch] > 0) {
            unsigned idx = sysstIdx[ch] < sysstLen[ch] ? sysstIdx[ch]++ : sysstLen[ch] - 1;
            val = sysstSeq[ch][idx];
            return true;
        }
        val = regs[ch][reg];
        return true;
    }
    bool write(unsigned ch, uint8_t reg, uint16_t val) {
        if (reg == kRegId && val == kSoftResetVal) {
            softResetSeen[ch] = true;
            std::memset(regs[ch], 0, sizeof(regs[ch]));
            regs[ch][kRegId] = kChipId;
            return true;
        }
        regs[ch][reg] = val;
        if (reg == kRegSysctrl2) volWrites[ch].push_back(uint16_t(val & kVolMask));
        return true;
    }
    void sleepMs(unsigned ms) { totalSleepMs += ms; }
    void delayUs(unsigned us) { totalDelayUs += us; }
};

int main() {
    // 1. Hardware attenuation anti-burnout floor clamp
    assert(clampAttenuation(0) == kMinHardwareAtten);
    assert(clampAttenuation(11) == kMinHardwareAtten);
    assert(clampAttenuation(106) == kMinHardwareAtten);
    assert(clampAttenuation(107) == 107u);
    assert(clampAttenuation(171) == 171u);
    assert(clampAttenuation(9999) == kMuteVol);

    // 2. Allowed profile register range (blocks eFuse >= 0x70 and ID/status < 0x03)
    assert(!isAllowedProfileReg(0x00));
    assert(!isAllowedProfileReg(0x01));
    assert(!isAllowedProfileReg(0x02));
    assert(isAllowedProfileReg(0x03));
    assert(isAllowedProfileReg(0x6d));
    assert(!isAllowedProfileReg(0x70));
    assert(!isAllowedProfileReg(0xff));

    // 3. Profile sanitization forces muted & powered-down state
    assert(sanitizeProfileReg(kRegSysintm, 0x0000) == 0xffffu);
    assert(sanitizeProfileReg(kRegSysctrl, 0xf240) == uint16_t((0xf240u | kParkedMask) & ~kBitTxen));
    assert((sanitizeProfileReg(kRegSysctrl2, 0x000b) & kVolMask) == kMuteVol);

    // 4. Noise-gate-aware SYSST ready mask & sticky fault classification
    assert(readyMaskForNoiseGate(0x0651) == 0x0211u); // NG enabled -> switching bit not required
    assert(readyMaskForNoiseGate(0x0650) == 0x0311u); // NG disabled -> switching bit required
    assert(classifySysst(0x0211, 0x0211) == SysstState::ready);
    assert(classifySysst(0x0211 | 0x0800, 0x0211) == SysstState::fault); // fault beats ready!
    assert(classifySysst(0x0011 | 0x0002, 0x0011) == SysstState::fault);
    assert(classifySysst(0x0001, 0x0011) == SysstState::waiting);

    // 5. Full configure -> start -> pop-free stop sequence
    FakeAmp fake;
    const RegPair sampleProfile[] = {
        {kRegSysintm, 0xffff},
        {kRegSysctrl, 0xf240},
        {kRegSysctrl2, 0x000b},
        {kRegI2sctrl1, 0x24e8},
        {kRegNgctrl3, 0x0651},
    };
    uint16_t expI2s = 0, txen = 0;
    assert(configureAmp(fake, 0, sampleProfile, 5, &expI2s, &txen));
    assert(fake.softResetSeen[0]);
    assert(expI2s == 0x24e8 && txen == kBitTxen);
    assert((fake.regs[0][kRegSysctrl] & kParkedMask) == kParkedMask);
    assert((fake.regs[0][kRegSysctrl2] & kVolMask) == kMuteVol);

    // Reject eFuse register in profile
    const RegPair badProfile[] = {{0x74, 0x1234}};
    assert(!configureAmp(fake, 0, badProfile, 1, &expI2s, &txen));

    // Normal start with attempted illegal atten=0 -> clamped to kMinHardwareAtten (107)
    fake.sysstSeq[0][0] = 0x0011; // PLL lock
    fake.sysstSeq[0][1] = 0x0211; // Boost ready (NG on)
    fake.sysstLen[0] = 2;
    uint16_t st = 0;
    bool faulted = false;
    assert(startAmp(fake, 0, 0u, txen, &st, &faulted));
    assert(!faulted && st == 0x0211u);
    assert((fake.regs[0][kRegSysctrl2] & kVolMask) == kMinHardwareAtten);
    assert((fake.regs[0][kRegSysctrl] & kBitTxen) == kBitTxen);
    assert((fake.regs[0][kRegSysctrl] & kParkedMask) == 0u);
    assert(fake.volWrites[0].size() > 5); // monotonically faded in

    // Pop-free stop checks 10ms mute settle + 1ms TXEN settle + parked state
    const unsigned sleepBefore = fake.totalSleepMs;
    assert(stopAmp(fake, 0, kMinHardwareAtten));
    assert(fake.totalSleepMs - sleepBefore >= 11u);
    assert((fake.regs[0][kRegSysctrl] & kParkedMask) == kParkedMask);
    assert((fake.regs[0][kRegSysctrl] & kBitTxen) == 0u);
    assert((fake.regs[0][kRegSysctrl2] & kVolMask) == kMuteVol);

    // 6. Sticky HW fault during start aborts immediately and flags faulted=true
    fake.sysstIdx[0] = 0;
    fake.sysstSeq[0][0] = 0x0011 | 0x0008; // fault bit 3 set
    fake.sysstLen[0] = 1;
    assert(!startAmp(fake, 0, 171u, txen, &st, &faulted));
    assert(faulted);

    std::puts("PASS aw88461_host: all attenuation, fault, soft-reset, and fade-stop invariants verified");
    return 0;
}
