// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dual Awinic AW88461 (PID 0x2308) SmartPA driver for Lenovo Legion Y700 Gen 4 (TB322FC / elden).
// SE9 I2C on GPIO 4/5 (0x34, 0x37) + Secondary MI2S SD1 on GPIO 121..124.
#include "Hardware.h"
#include "ErhaiAudioBoard.h"
#include "Aw88461Logic.h"
#include "AwProfile.h"
#include "Sm8750BitI2c.h"
#include <pexpert/pexpert.h>

// Retain exact Lenovo TB322FC aw882xx_acf.bin SHA-256 digest in binary for verify_release.py gate.
extern "C" __attribute__((used)) const unsigned char elden_aw88461_acf_digest_pin[32] = {
    elden_aw88461_acf_sha256[0],  elden_aw88461_acf_sha256[1],  elden_aw88461_acf_sha256[2],  elden_aw88461_acf_sha256[3],
    elden_aw88461_acf_sha256[4],  elden_aw88461_acf_sha256[5],  elden_aw88461_acf_sha256[6],  elden_aw88461_acf_sha256[7],
    elden_aw88461_acf_sha256[8],  elden_aw88461_acf_sha256[9],  elden_aw88461_acf_sha256[10], elden_aw88461_acf_sha256[11],
    elden_aw88461_acf_sha256[12], elden_aw88461_acf_sha256[13], elden_aw88461_acf_sha256[14], elden_aw88461_acf_sha256[15],
    elden_aw88461_acf_sha256[16], elden_aw88461_acf_sha256[17], elden_aw88461_acf_sha256[18], elden_aw88461_acf_sha256[19],
    elden_aw88461_acf_sha256[20], elden_aw88461_acf_sha256[21], elden_aw88461_acf_sha256[22], elden_aw88461_acf_sha256[23],
    elden_aw88461_acf_sha256[24], elden_aw88461_acf_sha256[25], elden_aw88461_acf_sha256[26], elden_aw88461_acf_sha256[27],
    elden_aw88461_acf_sha256[28], elden_aw88461_acf_sha256[29], elden_aw88461_acf_sha256[30], elden_aw88461_acf_sha256[31],
};

namespace erhai {

unsigned eldenAudioMode() {
    uint32_t v = 0;
    if (!PE_parse_boot_argn("elden-audio", &v, sizeof(v))) return 0u;
    return v;
}

unsigned eldenAudioAtten() {
    uint32_t v = elden::aw88461::kDefaultHardwareAtten;
    PE_parse_boot_argn("elden-audio-atten", &v, sizeof(v));
    return elden::aw88461::clampAttenuation(v);
}

namespace {
using namespace elden::aw88461;

struct Pin {
    Mmio reg;
    uint32_t ctl = 0;
    uint32_t io = 0;
    uint32_t released = 0;
    bool muxed = false;
};

struct I2cBus {
    Pin sda, scl;
    sm8750i2c::BitI2c master;
    bool busy = false;

    bool mapOnce() {
        if (sda.reg.map && scl.reg.map) return true;
        if (!sda.reg.open(ERHAI_AUDIO_TLMM + erhai_i2c_pins[0] * 0x1000u, 4096u) ||
            !scl.reg.open(ERHAI_AUDIO_TLMM + erhai_i2c_pins[1] * 0x1000u, 4096u)) {
            sda.reg.close();
            scl.reg.close();
            return false;
        }
        return true;
    }

    static void line(Pin &p, bool high) {
        p.reg.write(0, high ? p.released : (p.released | 0x200u));
    }

    bool open() {
        if (!mapOnce()) return false;
        sda.ctl = sda.reg.read(0);
        sda.io = sda.reg.read(4) & 2u;
        scl.ctl = scl.reg.read(0);
        scl.io = scl.reg.read(4) & 2u;
        // TB322FC DTS assigns SE9 (GPIO 4/5) to APPS; if island bit 11 is set, assert bit 12 for APPS routing.
        sda.released = (sda.ctl & ~0x3ffu) | 3u | ((sda.ctl & 0x800u) ? 0x1000u : 0u);
        scl.released = (scl.ctl & ~0x3ffu) | 3u | ((scl.ctl & 0x800u) ? 0x1000u : 0u);
        if (!((sda.reg.read(4) & 1u) && (scl.reg.read(4) & 1u))) {
            IOLog("EldenAw88461: SE9 GPIO%u/%u bus held low (sda=%#x scl=%#x)\n",
                  erhai_i2c_pins[0], erhai_i2c_pins[1], sda.reg.read(4), scl.reg.read(4));
            return false;
        }
        line(sda, true);
        sda.reg.write(4, 0u);
        line(scl, true);
        scl.reg.write(4, 0u);
        busy = true;
        master.configure({
            this,
            [](void *c, bool h) { line(static_cast<I2cBus *>(c)->sda, h); },
            [](void *c, bool h) { line(static_cast<I2cBus *>(c)->scl, h); },
            [](void *c) { return bool(static_cast<I2cBus *>(c)->sda.reg.read(4) & 1u); },
            [](void *c) { return bool(static_cast<I2cBus *>(c)->scl.reg.read(4) & 1u); },
            [](void *, unsigned us) { IODelay(us); },
        }, 5u, 2000u);
        IODelay(12u);
        return true;
    }

    void close() {
        if (!busy) return;
        line(scl, true);
        scl.reg.write(4, scl.io);
        scl.reg.write(0, scl.ctl);
        line(sda, true);
        sda.reg.write(4, sda.io);
        sda.reg.write(0, sda.ctl);
        busy = false;
    }
};

struct BusGuard {
    I2cBus &bus;
    ~BusGuard() { bus.close(); }
};

I2cBus gBus;
Pin gMi2sPins[4];
bool gMi2sActive = false;
bool gPrepared = false;
bool gRunning = false;
uint16_t gExpectedI2s[2] = {};
uint16_t gProfileTxen[2] = {};
uint16_t gActiveAtten = kDefaultHardwareAtten;

struct KernelOps {
    bool read(unsigned ch, uint8_t reg, uint16_t &val) {
        if (ch >= 2u) return false;
        uint8_t buf[2] = {};
        if (gBus.master.writeRead(uint8_t(erhai_smartpa_addrs[ch]), &reg, 1u, buf, 2u) != sm8750i2c::I2c::ok) {
            return false;
        }
        val = uint16_t((unsigned(buf[0]) << 8) | buf[1]);
        return true;
    }
    bool write(unsigned ch, uint8_t reg, uint16_t val) {
        if (ch >= 2u) return false;
        uint8_t buf[3] = {reg, uint8_t(val >> 8), uint8_t(val & 0xffu)};
        for (unsigned i = 0; i < 3u; ++i) {
            if (gBus.master.write(uint8_t(erhai_smartpa_addrs[ch]), buf, 3u) == sm8750i2c::I2c::ok) {
                return true;
            }
            IODelay(50u);
        }
        IOLog("EldenAw88461: I2C write failed ch=%u addr=%#x reg=%#x\n", ch, erhai_smartpa_addrs[ch], reg);
        return false;
    }
    void sleepMs(unsigned ms) { IOSleep(ms); }
    void delayUs(unsigned us) { IODelay(us); }
};

bool verifyIdentity(KernelOps &ops) {
    for (unsigned ch = 0; ch < 2u; ++ch) {
        uint16_t id = 0u;
        if (!ops.read(ch, kRegId, id) || id != kChipId) {
            IOLog("EldenAw88461: invalid chip ID ch=%u addr=%#x got=%04x expected=%04x\n",
                  ch, erhai_smartpa_addrs[ch], id, kChipId);
            return false;
        }
    }
    return true;
}

bool configureAll(KernelOps &ops) {
    for (unsigned ch = 0; ch < 2u; ++ch) {
        if (!configureAmp(ops, ch, elden_aw88461_profile[ch], 74u, &gExpectedI2s[ch], &gProfileTxen[ch])) {
            IOLog("EldenAw88461: configure failed ch=%u addr=%#x\n", ch, erhai_smartpa_addrs[ch]);
            return false;
        }
    }
    return true;
}

void parkAll(KernelOps &ops) {
    for (unsigned ch = 0; ch < 2u; ++ch) parkAmpDown(ops, ch);
    gRunning = false;
}

}  // namespace

bool tdmPins(bool enable) {
    if (!enable) {
        if (!gMi2sActive) return true;
        for (int i = 3; i >= 0; --i) {
            if (gMi2sPins[i].muxed && gMi2sPins[i].reg.map) {
                gMi2sPins[i].reg.write(0, gMi2sPins[i].ctl);
                gMi2sPins[i].muxed = false;
            }
        }
        gMi2sActive = false;
        return true;
    }
    if (gMi2sActive) return true;
    for (unsigned i = 0; i < 4u; ++i) {
        Pin &p = gMi2sPins[i];
        if (!p.reg.map && !p.reg.open(ERHAI_AUDIO_TLMM + erhai_tdm_pins[i] * 0x1000u, 4096u)) {
            tdmPins(false);
            return false;
        }
        p.ctl = p.reg.read(0);
        if ((p.ctl & 0x1800u) == 0x800u) {
            IOLog("EldenAw88461: MI2S gpio%u routed to foreign island (ctl=%#x), refusing\n",
                  erhai_tdm_pins[i], p.ctl);
            tdmPins(false);
            return false;
        }
        const uint32_t cfg = (p.ctl & ~0x3ffu) | 0xc4u; // func 1, 8 mA, no pull
        p.reg.write(0, cfg);
        p.muxed = true;
        if (p.reg.read(0) != cfg) {
            IOLog("EldenAw88461: MI2S gpio%u mux readback mismatch\n", erhai_tdm_pins[i]);
            tdmPins(false);
            return false;
        }
    }
    gMi2sActive = true;
    IOLog("EldenAw88461: Secondary MI2S SD1 GPIO %u..%u active\n", erhai_tdm_pins[0], erhai_tdm_pins[3]);
    return true;
}

bool ampsProbe() {
    const unsigned mode = eldenAudioMode();
    if (mode == 0u) return false;
    BusGuard guard{gBus};
    KernelOps ops;
    gPrepared = false;
    gRunning = false;
    if (!gBus.open()) {
        IOLog("EldenAw88461: SE9 GPIO %u/%u open failed\n", erhai_i2c_pins[0], erhai_i2c_pins[1]);
        return false;
    }
    if (mode == 1u) {
        // Stage-1 strictly read-only probe: zero I2C writes.
        bool ok = true;
        for (unsigned ch = 0; ch < 2u; ++ch) {
            uint16_t id = 0, st = 0, ctl = 0, vol = 0, i2s = 0, ng = 0;
            const bool r0 = ops.read(ch, kRegId, id);
            const bool r1 = ops.read(ch, kRegSysst, st);
            const bool r2 = ops.read(ch, kRegSysctrl, ctl);
            const bool r3 = ops.read(ch, kRegSysctrl2, vol);
            const bool r4 = ops.read(ch, kRegI2sctrl1, i2s);
            const bool r5 = ops.read(ch, kRegNgctrl3, ng);
            IOLog("EldenAw88461: probe-ro ch=%u addr=%#x ok=%u%u%u%u%u%u id=%04x sysst=%04x ctl=%04x vol=%04x i2s=%04x ng=%04x\n",
                  ch, erhai_smartpa_addrs[ch], r0, r1, r2, r3, r4, r5, id, st, ctl, vol, i2s, ng);
            if (!r0 || id != kChipId) ok = false;
        }
        IOLog("EldenAw88461: probe-ro acf_sha256=%02x%02x%02x%02x ok=%d (zero writes)\n",
              elden_aw88461_acf_digest_pin[0], elden_aw88461_acf_digest_pin[1],
              elden_aw88461_acf_digest_pin[2], elden_aw88461_acf_digest_pin[3], ok);
        gPrepared = ok;
        return ok;
    }
    if (!verifyIdentity(ops)) return false;
    gPrepared = configureAll(ops);
    if (!gPrepared) {
        parkAll(ops);
        return false;
    }
    IOLog("EldenAw88461: stereo AW88461 (0x2308/0x2308) configured & muted, acf=%02x%02x%02x%02x, atten=%u (floor>=%u)\n",
          elden_aw88461_acf_digest_pin[0], elden_aw88461_acf_digest_pin[1],
          elden_aw88461_acf_digest_pin[2], elden_aw88461_acf_digest_pin[3],
          eldenAudioAtten(), kMinHardwareAtten);
    return true;
}

int ampsOff(void *) {
    const unsigned mode = eldenAudioMode();
    if (!gPrepared || mode < 2u) return 0;
    BusGuard guard{gBus};
    KernelOps ops;
    if (!gBus.open() || !verifyIdentity(ops)) return -1;
    bool ok = true;
    for (unsigned ch = 0; ch < 2u; ++ch) {
        if (gRunning) {
            if (!stopAmp(ops, ch, gActiveAtten)) ok = false;
        } else {
            if (!parkAmpDown(ops, ch)) ok = false;
        }
    }
    gRunning = false;
    return ok ? 0 : -1;
}

int ampsOn(void *) {
    const unsigned mode = eldenAudioMode();
    if (mode < 2u) {
        IOLog("EldenAw88461: probe-ro mode reached ampsOn (ADSP Secondary MI2S SD1 graph OK), keeping amps muted\n");
        return -1;
    }
    if (!gPrepared) return -1;
    BusGuard guard{gBus};
    KernelOps ops;
    if (!gBus.open() || !verifyIdentity(ops)) return -1;

    // Detect register loss across s2idle state=3 power collapse and replay Lenovo ACF profile automatically.
    bool needReconfig = false;
    for (unsigned ch = 0; ch < 2u; ++ch) {
        uint16_t i2s = 0u, intm = 0u;
        if (!ops.read(ch, kRegI2sctrl1, i2s) || !ops.read(ch, kRegSysintm, intm)) {
            parkAll(ops);
            return -1;
        }
        if (i2s != gExpectedI2s[ch] || intm != 0xffffu) {
            needReconfig = true;
            break;
        }
    }
    if (needReconfig) {
        IOLog("EldenAw88461: register reset detected (post-sleep), replaying Lenovo ACF profile\n");
        if (!configureAll(ops)) {
            parkAll(ops);
            return -1;
        }
    }

    const uint16_t atten = uint16_t(eldenAudioAtten());
    uint16_t st[2] = {};
    bool anyFault = false;
    for (unsigned ch = 0; ch < 2u; ++ch) {
        bool faulted = false;
        if (!startAmp(ops, ch, atten, gProfileTxen[ch], &st[ch], &faulted)) {
            anyFault = anyFault || faulted;
            IOLog("EldenAw88461: start failed ch=%u sysst=%04x faulted=%d\n", ch, st[ch], faulted);
            if (anyFault) {
                IOLog("EldenAw88461: HW fault detected, soft-resetting & re-parking both amps\n");
                configureAll(ops);
            }
            parkAll(ops);
            return -1;
        }
    }
    gActiveAtten = atten;
    gRunning = true;
    IOLog("EldenAw88461: stereo running, SYSST=%04x/%04x, atten=%u\n", st[0], st[1], atten);
    return 0;
}

}  // namespace erhai
