// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../../board/erhai/backlight/EldenWl2868c.h"
#include "../Gc08a8.h"

struct FakeWlIo {
    uint8_t regs[256]{};
    unsigned writes = 0;
    bool failWrite = false;
    FakeWlIo() {
        regs[0x00] = 0x82;
        regs[0x0e] = 0x80;
    }
    bool readReg(uint8_t addr, uint8_t reg, uint8_t &val) {
        assert(addr == eldenwl2868c::kAddr);
        val = regs[reg];
        return true;
    }
    bool writeReg(uint8_t addr, uint8_t reg, uint8_t val) {
        assert(addr == eldenwl2868c::kAddr);
        if (failWrite) return false;
        assert(eldenwl2868c::isAllowedWriteReg(reg));
        if (reg == eldenwl2868c::kRegLdoEnable) assert(eldenwl2868c::isLegalEnableByte(val));
        regs[reg] = val;
        ++writes;
        return true;
    }
    void delayUs(unsigned) {}
};

static void testWl2868c() {
    // C-NEG-8: disallow writes outside {0x03..0x09, 0x0e}
    assert(!eldenwl2868c::isAllowedWriteReg(0x00));
    assert(!eldenwl2868c::isAllowedWriteReg(0x01));
    assert(!eldenwl2868c::isAllowedWriteReg(0x02));
    assert(!eldenwl2868c::isAllowedWriteReg(0x0a));
    assert(!eldenwl2868c::isAllowedWriteReg(0x0f));
    for (uint8_t r = 0x03; r <= 0x09; ++r) assert(eldenwl2868c::isAllowedWriteReg(r));
    assert(eldenwl2868c::isAllowedWriteReg(0x0e));

    // C-NEG-7: disallow LDO bits active with SYS_ENABLE=0
    assert(eldenwl2868c::isLegalEnableByte(0x80));
    assert(eldenwl2868c::isLegalEnableByte(0xc6));
    assert(!eldenwl2868c::isLegalEnableByte(0x46));
    assert(!eldenwl2868c::isLegalEnableByte(0x01));

    FakeWlIo io{};
    assert(!eldenwl2868c::safeWrite(io, 0x00, 0x11));
    assert(!eldenwl2868c::safeWrite(io, 0x0e, 0x46));
    assert(io.writes == 0);

    uint8_t en = 0;
    assert(eldenwl2868c::powerOnFront(io, &en));
    assert(en == 0xc6);
    assert(io.regs[0x09] == 37 && io.regs[0x04] == 99 && io.regs[0x05] == 164);
    assert(!eldenwl2868c::isZeroLeakEnable(en));

    assert(eldenwl2868c::powerOffAll(io, &en));
    assert(en == 0x80 && eldenwl2868c::isZeroLeakEnable(en));

    // Wrong Chip ID must refuse before any write
    FakeWlIo badId{};
    badId.regs[0x00] = 0x00;
    assert(!eldenwl2868c::powerOnFront(badId, &en));
    assert(badId.writes == 0);
}

struct FakeCamOps {
    bool railsOn = false;
    bool mclkOn = false;
    bool resetOwned = false;
    bool resetHigh = false;
    uint16_t chipId = 0x08a8;
    bool failI2c = false;
    bool leakOnOff = false;

    bool setRails(bool on, uint8_t *outEn) {
        railsOn = on;
        if (on) {
            if (outEn) *outEn = 0xc6;
            return true;
        }
        const uint8_t en = leakOnOff ? 0x84 : 0x80;
        if (outEn) *outEn = en;
        return !leakOnOff;
    }
    bool setMclk(bool on) { mclkOn = on; return true; }
    bool setReset(bool high) { resetOwned = true; resetHigh = high; return true; }
    void releaseReset() { resetOwned = false; }
    bool readReg16(uint8_t addr, uint16_t reg, uint16_t &outVal) {
        assert(addr == 0x31 && reg == 0x03f0);
        assert(railsOn && mclkOn && resetHigh);
        if (failI2c) return false;
        outVal = chipId;
        return true;
    }
    void delayUs(unsigned) {}
};

static void testGc08a8() {
    FakeCamOps ok{};
    auto sum = eldengc08a8::probeCycles(ok, 10u);
    assert(sum.passed == 10u && sum.total == 10u);
    assert(sum.lastChipId == 0x08a8 && sum.endEnable == 0x80 && sum.zeroLeak);
    assert(!ok.railsOn && !ok.mclkOn && !ok.resetOwned);
    assert(strcmp(sum.lastError, "none") == 0);

    // NACK must still fully unwind rails + MCLK + reset with zero leak
    FakeCamOps nack{};
    nack.failI2c = true;
    auto rNack = eldengc08a8::probeOnce(nack);
    assert(!rNack.ok && strcmp(rNack.step, "i2c_read") == 0);
    assert(!nack.railsOn && !nack.mclkOn && !nack.resetOwned && rNack.zeroLeak);

    // Chip ID mismatch must unwind cleanly
    FakeCamOps bad{};
    bad.chipId = 0xd154;
    auto rBad = eldengc08a8::probeOnce(bad);
    assert(!rBad.ok && strcmp(rBad.step, "id_mismatch") == 0);
    assert(!bad.railsOn && !bad.mclkOn && !bad.resetOwned && rBad.zeroLeak);

    // Residual LDO leak must fail
    FakeCamOps leak{};
    leak.leakOnOff = true;
    auto rLeak = eldengc08a8::probeOnce(leak);
    assert(!rLeak.ok && !rLeak.zeroLeak && strcmp(rLeak.step, "zero_leak") == 0);
}

int main() {
    testWl2868c();
    testGc08a8();
    puts("ELDEN_CAMERA_C1_HOST_ASAN_PASS");
    return 0;
}
