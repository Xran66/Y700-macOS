// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#include "EldenHaptics.h"

using namespace eldenhaptics;

struct MockMotor {
    uint8_t regs[128] = {};
    uint8_t sram[4096] = {};
    uint16_t ramPtr = 0;
    bool present = true;
    unsigned goCount = 0;
    MockMotor() {
        regs[kRegChipIdH] = 0x93;
        regs[kRegChipIdL] = 0x70;
    }
};

struct MockBus {
    MockMotor left, right;
    MockMotor *dev(uint8_t addr) {
        if (addr == kAddrLeft && left.present) return &left;
        if (addr == kAddrRight && right.present) return &right;
        return nullptr;
    }
    bool readReg(uint8_t addr, uint8_t reg, uint8_t &out) {
        auto *m = dev(addr);
        if (!m || reg >= 128) return false;
        out = m->regs[reg];
        return true;
    }
    bool writeReg(uint8_t addr, uint8_t reg, uint8_t val) {
        auto *m = dev(addr);
        if (!m || reg >= 128) return false;
        m->regs[reg] = val;
        if (reg == kRegRamAddrH) m->ramPtr = uint16_t((uint16_t(val) << 8) | (m->ramPtr & 0xff));
        if (reg == kRegRamAddrL) m->ramPtr = uint16_t((m->ramPtr & 0xff00) | val);
        if (reg == kRegPlayCfg4 && (val & 1u)) ++m->goCount;
        return true;
    }
    bool writeBlock(uint8_t addr, uint8_t reg, const uint8_t *buf, size_t n) {
        auto *m = dev(addr);
        if (!m || reg != kRegRamData || m->ramPtr + n > sizeof(m->sram)) return false;
        std::memcpy(m->sram + m->ramPtr, buf, n);
        m->ramPtr = uint16_t(m->ramPtr + n);
        return true;
    }
    bool readBlock(uint8_t addr, uint8_t reg, uint8_t *buf, size_t n) {
        auto *m = dev(addr);
        if (!m || reg != kRegRamData || m->ramPtr + n > sizeof(m->sram)) return false;
        std::memcpy(buf, m->sram + m->ramPtr, n);
        m->ramPtr = uint16_t(m->ramPtr + n);
        return true;
    }
    void delayUs(unsigned) {}
};

int main() {
    // 1. Pulse decode & gain ceiling enforcement
    {
        auto p1 = decodePulse(1);
        assert(p1.valid && p1.motorMask == 3 && p1.wave == 1 && p1.gain == 0x38);
        auto pOver = decodePulse((1u << 16) | (0xffu << 8) | 2u);
        assert(pOver.valid && pOver.motorMask == 1 && pOver.wave == 2 && pOver.gain == kMaxGain);
        assert(!decodePulse(0).valid);
        assert(!decodePulse((3u << 16) | (0x40u << 8) | 4u).valid);
    }

    // 2. Init + SRAM readback verify + 7.0V boost cap + single-shot click + standby
    {
        MockBus bus;
        Aw86937Controller<MockBus> ctrl(bus);
        uint16_t idL = 0, idR = 0;
        assert(ctrl.initMotor(kAddrLeft, idL) && idL == kExpectedChipId);
        assert(ctrl.initMotor(kAddrRight, idR) && idR == kExpectedChipId);
        assert((bus.left.regs[kRegPlayCfg1] & 0x1fu) == kBoost7000mV);
        assert((bus.right.regs[kRegPlayCfg1] & 0x1fu) == kBoost7000mV);
        assert(bus.left.regs[kRegTmCfg] == 0x00u);
        assert((bus.left.regs[kRegSysCtrl3] & 0x04u) == 0u); // EN_RAMINIT off
        assert(std::memcmp(bus.left.sram + kSramBase, kSramImage, kSramImageBytes) == 0);

        // Single-shot click with over-max gain gets clamped to kMaxGain and uses SEQ1LOOP=0
        assert(ctrl.playOnce(kAddrLeft, 1, 0xfe));
        assert(bus.left.goCount == 1);
        assert(bus.left.regs[kRegPlayCfg2] == kMaxGain);
        assert((bus.left.regs[kRegWavCfg9] & 0xf0u) == 0u);
        assert((bus.left.regs[kRegWavCfg1] & 0x7fu) == 1u);
        assert((bus.left.regs[kRegWavCfg2] & 0x7fu) == 0u);

        // Standby zeroes gain and sets STANDBY bit
        assert(ctrl.standby(kAddrLeft));
        assert(bus.left.regs[kRegPlayCfg2] == 0u);
        assert((bus.left.regs[kRegSysCtrl3] & 0x20u) == 0x20u);
    }

    // 3. Wrong Chip ID rejected
    {
        MockBus bus;
        bus.left.regs[kRegChipIdH] = 0x12;
        Aw86937Controller<MockBus> ctrl(bus);
        uint16_t id = 0;
        assert(!ctrl.initMotor(kAddrLeft, id));
    }

    std::puts("EldenHaptics AW86937 host tests: PASSED");
    return 0;
}
