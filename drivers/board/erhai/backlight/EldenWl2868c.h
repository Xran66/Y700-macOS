// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room WL2868C (@0x2f on shared i2c10/SE2) camera PMIC sequencer for
// Lenovo Legion Y700 Gen 4 (TB322FC / elden).
// Verified contract: boards/elden/board.toml [camera.wl2868c] & Pitfall #33.
// MUST ONLY be invoked while holding ErhaiBacklight::hwLock.
#pragma once
#include <stdint.h>

namespace eldenwl2868c {

constexpr uint8_t kAddr = 0x2fu;
constexpr uint8_t kRegChipId = 0x00u;
constexpr uint8_t kChipId = 0x82u;
constexpr uint8_t kRegLdo1Dvdd = 0x03u;
constexpr uint8_t kRegLdo2Dvdd = 0x04u;
constexpr uint8_t kRegLdo3Avdd = 0x05u;
constexpr uint8_t kRegLdo4Avdd = 0x06u;
constexpr uint8_t kRegLdo7Dovdd = 0x09u;
constexpr uint8_t kRegLdoEnable = 0x0eu;

// Verified selectors from TB322FC elden-linux wl2868c regulator contract:
//   LDO7 (shared DOVDD): 1.800 V -> sel 37  (0x25)
//   LDO2 (front DVDD)  : 1.288 V -> sel 99  (0x63)
//   LDO3 (front AVDD)  : 2.816 V -> sel 164 (0xa4)
//   LDO1 (rear DVDD)   : 1.128 V -> sel 79  (0x4f)
//   LDO4 (rear AVDD)   : 2.816 V -> sel 165 (0xa5)
constexpr uint8_t kSelFrontDovdd = 37u;
constexpr uint8_t kSelFrontDvdd = 99u;
constexpr uint8_t kSelFrontAvdd = 164u;
constexpr uint8_t kSelRearDovdd = 37u;
constexpr uint8_t kSelRearDvdd = 79u;
constexpr uint8_t kSelRearAvdd = 165u;

constexpr uint8_t kSysEnableBit = 0x80u;
constexpr uint8_t kMaskLdo1 = 1u << 0;  // Rear DVDD
constexpr uint8_t kMaskLdo2 = 1u << 1;  // Front DVDD
constexpr uint8_t kMaskLdo3 = 1u << 2;  // Front AVDD
constexpr uint8_t kMaskLdo4 = 1u << 3;  // Rear AVDD
constexpr uint8_t kMaskLdo7 = 1u << 6;  // Shared DOVDD
constexpr uint8_t kMaskFrontAll = kMaskLdo7 | kMaskLdo2 | kMaskLdo3;  // 0x46
constexpr uint8_t kEnableFrontAll = kSysEnableBit | kMaskFrontAll;    // 0xc6
constexpr uint8_t kMaskRearAll = kMaskLdo7 | kMaskLdo1 | kMaskLdo4;   // 0x49
constexpr uint8_t kEnableRearAll = kSysEnableBit | kMaskRearAll;      // 0xc9

// C-NEG-8: Writable register allowlist {0x03..0x09, 0x0e} ONLY.
constexpr bool isAllowedWriteReg(uint8_t reg) {
    return (reg >= 0x03u && reg <= 0x09u) || reg == kRegLdoEnable;
}

// C-NEG-7: Never clear SYS_ENABLE (bit 7) while any LDO bit [6:0] is enabled.
constexpr bool isLegalEnableByte(uint8_t en) {
    return !(((en & 0x7fu) != 0u) && ((en & kSysEnableBit) == 0u));
}

constexpr bool isZeroLeakEnable(uint8_t en) {
    return (en & 0x7fu) == 0u;
}

template <class Io>
inline bool safeWrite(Io &io, uint8_t reg, uint8_t val) {
    if (!isAllowedWriteReg(reg)) return false;
    if (reg == kRegLdoEnable && !isLegalEnableByte(val)) return false;
    return io.writeReg(kAddr, reg, val);
}

template <class Io>
inline bool powerOffAll(Io &io, uint8_t *outEn = nullptr) {
    const bool wOk = safeWrite(io, kRegLdoEnable, kSysEnableBit);
    io.delayUs(1000u);
    uint8_t rb = 0xffu;
    const bool rOk = io.readReg(kAddr, kRegLdoEnable, rb);
    if (outEn) *outEn = rb;
    return wOk && rOk && isZeroLeakEnable(rb);
}

template <class Io>
inline bool powerOnFront(Io &io, uint8_t *outEn = nullptr) {
    uint8_t id = 0xffu;
    if (!io.readReg(kAddr, kRegChipId, id) || id != kChipId) {
        if (outEn) *outEn = 0xffu;
        return false;
    }
    bool ok = safeWrite(io, kRegLdo7Dovdd, kSelFrontDovdd) &&
              safeWrite(io, kRegLdo2Dvdd, kSelFrontDvdd) &&
              safeWrite(io, kRegLdo3Avdd, kSelFrontAvdd);
    if (ok) {
        ok = safeWrite(io, kRegLdoEnable, uint8_t(kSysEnableBit | kMaskLdo7));
        io.delayUs(1500u);
    }
    if (ok) {
        ok = safeWrite(io, kRegLdoEnable, uint8_t(kSysEnableBit | kMaskLdo7 | kMaskLdo2));
        io.delayUs(1500u);
    }
    if (ok) {
        ok = safeWrite(io, kRegLdoEnable, kEnableFrontAll);
        io.delayUs(2000u);
    }
    uint8_t rb = 0xffu;
    if (ok) {
        ok = io.readReg(kAddr, kRegLdoEnable, rb) && ((rb & kEnableFrontAll) == kEnableFrontAll);
    }
    if (!ok) {
        (void)powerOffAll(io, outEn);
        return false;
    }
    if (outEn) *outEn = rb;
    return true;
}

template <class Io>
inline bool powerOnRear(Io &io, uint8_t *outEn = nullptr) {
    uint8_t id = 0xffu;
    if (!io.readReg(kAddr, kRegChipId, id) || id != kChipId) {
        if (outEn) *outEn = 0xffu;
        return false;
    }
    bool ok = safeWrite(io, kRegLdo7Dovdd, kSelRearDovdd) &&
              safeWrite(io, kRegLdo1Dvdd, kSelRearDvdd) &&
              safeWrite(io, kRegLdo4Avdd, kSelRearAvdd);
    if (ok) {
        ok = safeWrite(io, kRegLdoEnable, uint8_t(kSysEnableBit | kMaskLdo7));
        io.delayUs(1500u);
    }
    if (ok) {
        ok = safeWrite(io, kRegLdoEnable, uint8_t(kSysEnableBit | kMaskLdo7 | kMaskLdo1));
        io.delayUs(1500u);
    }
    if (ok) {
        ok = safeWrite(io, kRegLdoEnable, kEnableRearAll);
        io.delayUs(2000u);
    }
    uint8_t rb = 0xffu;
    if (ok) {
        ok = io.readReg(kAddr, kRegLdoEnable, rb) && ((rb & kEnableRearAll) == kEnableRearAll);
    }
    if (!ok) {
        (void)powerOffAll(io, outEn);
        return false;
    }
    if (outEn) *outEn = rb;
    return true;
}

}  // namespace eldenwl2868c
