// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable KTZ8868 dual-lamp power policy, synchronous I2C apply/retry, and sleep readback formatting.
#pragma once

#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace erhaibacklight {

struct LampState {
    unsigned code = 0;
    uint8_t control = 0;
    uint8_t sinks = 0;

    bool on() const { return (control & 1u) != 0u && (sinks & 0x40u) != 0u && (sinks & 0x3fu) != 0u; }
    bool fullyOff() const { return code == 0u && control == 0u && sinks == 0u; }
};

struct PolicyState {
    bool ready = false;
    bool displayPower = false;
    bool systemAwake = true;
    unsigned target = 0;
    uint64_t seq = 0;
    uint64_t appliedSeq = 0;
    bool appliedOk = false;
    uint32_t sleepSeq = 0;

    bool wantOn() const { return ready && systemAwake && displayPower && target != 0u; }
    unsigned wantCode() const { return wantOn() ? target : 0u; }

    // Records a brightness or display-power request and reports whether the lamps need a new I2C sync.
    // Unchanged effective hardware targets are coalesced when already applied cleanly or already in flight,
    // so CoreBrightness 16.16 micro-ramps that round to the same 11-bit KTZ8868 code do not spin bit-banged I2C.
    bool updateRequest(bool powerRequest, unsigned code, bool powerOn, bool forceSync = false) {
        const bool prevOn = wantOn();
        const unsigned prevCode = wantCode();
        if (powerRequest) displayPower = powerOn;
        else target = code;
        const bool nextOn = wantOn();
        const unsigned nextCode = wantCode();
        if (!forceSync && nextOn == prevOn && nextCode == prevCode && (seq != appliedSeq || appliedOk)) {
            return false;
        }
        ++seq;
        return true;
    }
};

template <class Io>
inline bool readLampState(Io &io, unsigned i, LampState &s)
{
    uint8_t lo = 0, hi = 0;
    if (!io.read(i, 0x01u, s.control) || !io.read(i, 0x08u, s.sinks) ||
        !io.read(i, 0x04u, lo) || !io.read(i, 0x05u, hi)) {
        return false;
    }
    s.code = (unsigned(hi) << 3) | (lo & 7u);
    return true;
}

template <class Io, class SleepMs>
inline bool applyLamps(Io &io, SleepMs &&sleepMs, unsigned code, bool on, uint8_t kSinks, LampState out[2])
{
    LampState initial[2]{};
    if (!readLampState(io, 0u, initial[0]) || !readLampState(io, 1u, initial[1])) {
        return false;
    }
    bool ok = true;
    bool transition[2];
    for (unsigned i = 0; i < 2; ++i) {
        transition[i] = on ? !initial[i].on() : (initial[i].control & 1u) != 0u;
    }
    auto writeSel = [&](uint8_t reg, uint8_t value, const bool selected[2]) {
        for (unsigned i = 0; i < 2; ++i) {
            if (selected[i] && !io.write(i, reg, value)) {
                ok = false;
            }
        }
    };
    if (on && (transition[0] || transition[1])) {
        const uint8_t setup[][2] = {
            {0x02u, 0xb3u}, {0x03u, 0xebu}, {0x11u, 0x76u}, {0x15u, 0xf8u}, {0x08u, uint8_t(0x40u | kSinks)},
        };
        for (const auto &setting : setup) {
            writeSel(setting[0], setting[1], transition);
            if (!ok) return false;
        }
    }
    if (!on && (transition[0] || transition[1])) {
        writeSel(0x01u, 0u, transition);
        if (!ok) return false;
        sleepMs(9u);
    }
    const unsigned actual = on ? code : 0u;
    bool changed[2];
    for (unsigned i = 0; i < 2; ++i) {
        changed[i] = transition[i] || initial[i].code != actual;
    }
    writeSel(0x04u, uint8_t(actual & 7u), changed);
    if (!ok) return false;
    writeSel(0x05u, uint8_t(actual >> 3), changed);
    if (!ok) return false;
    if (on && (transition[0] || transition[1])) {
        sleepMs(15u);
        writeSel(0x01u, 1u, transition);
    }
    if (!on) {
        const bool enabled[2] = {initial[0].sinks != 0u, initial[1].sinks != 0u};
        writeSel(0x08u, 0u, enabled);
    }
    bool complete = ok;
    for (unsigned i = 0; i < 2; ++i) {
        if (!readLampState(io, i, out[i])) {
            complete = false;
            continue;
        }
        const uint8_t expectedSinks = on ? (transition[i] ? uint8_t(0x40u | kSinks) : initial[i].sinks) : 0u;
        if (out[i].code != actual || bool(out[i].control & 1u) != on ||
            (!on && out[i].control != 0u) || out[i].sinks != expectedSinks) {
            complete = false;
        }
    }
    return complete;
}

template <class Io, class SleepMs, class NextDesired, class OnApplied>
inline bool syncLamps(Io &io, SleepMs &&sleepMs, uint8_t kSinks, NextDesired &&nextDesired,
                      OnApplied &&onApplied, LampState readback[2], unsigned maxRetries = 2u)
{
    bool lastOk = false;
    for (;;) {
        bool ready = false, on = false;
        unsigned code = 0;
        uint64_t seq = 0;
        nextDesired(ready, code, on, seq);
        if (!ready) {
            return false;
        }
        bool done = false;
        for (unsigned attempt = 0u; attempt <= maxRetries; ++attempt) {
            done = applyLamps(io, sleepMs, code, on, kSinks, readback);
            if (done) {
                break;
            }
            bool r2 = false, on2 = false;
            unsigned c2 = 0;
            uint64_t seq2 = 0;
            nextDesired(r2, c2, on2, seq2);
            if (!r2 || seq2 != seq) {
                break;
            }
        }
        onApplied(seq, done, code, on, readback);
        lastOk = done;

        bool rNext = false, onNext = false;
        unsigned cNext = 0;
        uint64_t seqNext = 0;
        nextDesired(rNext, cNext, onNext, seqNext);
        if (!rNext || seqNext == seq) {
            break;
        }
    }
    return lastOk;
}

inline void formatSleepLine(char *buf, size_t cap, uint32_t sleepSeq, bool readOk, const LampState s[2])
{
    if (!buf || !cap) return;
    const bool off = readOk && s[0].fullyOff() && s[1].fullyOff();
    snprintf(buf, cap,
             "ErhaiBacklight: sleep #%u: lamps %s (code %u/%u, control 0x%x/0x%x, sinks 0x%x/0x%x)",
             sleepSeq, off ? "off" : "ON",
             s[0].code, s[1].code,
             unsigned(s[0].control), unsigned(s[1].control),
             unsigned(s[0].sinks), unsigned(s[1].sinks));
}


// ---- Lenovo Legion Y700 Gen 4 (TB322FC / elden): AW99706 single-chip backlight ----
// Register contract verified against TB322FC I2C trace and UNIXNU_elden Aw99706.c:
//   - I2C10 (GPIO 8/9), 7-bit addr 0x76, HWEN GPIO 88 (read-only check; never driven low).
//   - Read whitelist: 0x00, 0x04, 0x05, 0x07, 0x0d, 0x10, 0x11, 0x12, 0x13.
//   - Write whitelist: ONLY 0x04 (hi 4 bits), 0x05 (lo 8 bits), 0x0d (bit 7 enable, low 7 bits preserved = 0x78).
//   - Never touches boost/current/reset/MTP registers.
struct Aw99706State {
    bool ready = false;
    bool failed = false;
    bool enabled = false;
    bool hwenHigh = false;
    uint16_t code = 0;
    uint8_t cfg4Reserved = 0;
    uint8_t ledConfig = 0;
    uint8_t observedId = 0;
    uint8_t observedMode = 0;
    uint8_t observedHi = 0;
    uint8_t observedLo = 0;
    uint8_t observedConfig = 0;
    uint8_t observedOpen = 0;
    uint8_t observedShort = 0;
    uint8_t observedFlags = 0;
    uint8_t observedCfg7 = 0;
    int lastError = 0;  // 0=ok, -1=arg, -2=io, -3=id, -4=cfg, -5=fault, -6=verify, -7=hwen

    bool on() const { return enabled && (observedConfig & 0x80u) != 0u && code != 0u; }
    bool fullyOff() const { return !enabled && (observedConfig & 0x80u) == 0u && code == 0u; }
};

inline bool aw99706ReadableReg(uint8_t reg)
{
    return reg == 0x00u || reg == 0x04u || reg == 0x05u || reg == 0x07u || reg == 0x0du ||
           reg == 0x10u || reg == 0x11u || reg == 0x12u || reg == 0x13u;
}

inline bool aw99706WritableReg(uint8_t reg)
{
    return reg == 0x04u || reg == 0x05u || reg == 0x0du;
}

template <class Io>
inline bool inspectAw99706(Io &io, Aw99706State &s)
{
    s = Aw99706State{};
    s.hwenHigh = io.hwenHigh();
    if (!s.hwenHigh) {
        s.failed = true;
        s.lastError = -7;
        return false;
    }
    if (!io.read(0x11u, s.observedId)) {
        s.failed = true;
        s.lastError = -2;
        return false;
    }
    if (s.observedId != 0x07u) {
        s.failed = true;
        s.lastError = -3;
        return false;
    }
    if (!io.read(0x00u, s.observedMode) || !io.read(0x04u, s.observedHi) ||
        !io.read(0x05u, s.observedLo) || !io.read(0x0du, s.observedConfig) ||
        !io.read(0x12u, s.observedOpen) || !io.read(0x13u, s.observedShort) ||
        !io.read(0x10u, s.observedFlags) || !io.read(0x07u, s.observedCfg7)) {
        s.failed = true;
        s.lastError = -2;
        return false;
    }
    // Preserve TB322FC boot-initialized configuration: I2C mode (mode&3==1), LED1..4 enabled (config&0x7f==0x78), cfg7&3==1.
    if ((s.observedMode & 0x03u) != 0x01u || (s.observedConfig & 0x7fu) != 0x78u || (s.observedCfg7 & 0x03u) != 0x01u) {
        s.failed = true;
        s.lastError = -4;
        return false;
    }
    // TB322FC AW99706 latches boot-time status (open=0x3c, flags=0x8/0x9) which clears on read.
    // Re-read once to distinguish a benign boot latch from a persistent hardware fault.
    if (s.observedOpen != 0u || s.observedShort != 0u || s.observedFlags != 0u) {
        uint8_t o2 = 0xffu, sh2 = 0xffu, f2 = 0xffu;
        if (!io.read(0x12u, o2) || !io.read(0x13u, sh2) || !io.read(0x10u, f2)) {
            s.failed = true;
            s.lastError = -2;
            return false;
        }
        s.observedOpen = o2;
        s.observedShort = sh2;
        s.observedFlags = f2;
        if (o2 != 0u || sh2 != 0u || f2 != 0u) {
            s.failed = true;
            s.lastError = -5;
            return false;
        }
    }
    s.cfg4Reserved = uint8_t(s.observedHi & 0xf0u);
    s.ledConfig = uint8_t(s.observedConfig & 0x7fu);
    s.enabled = (s.observedConfig & 0x80u) != 0u;
    s.code = s.enabled ? uint16_t(((unsigned(s.observedHi) & 0x0fu) << 8) | unsigned(s.observedLo)) : 0u;
    s.ready = true;
    s.lastError = 0;
    return true;
}

template <class Io>
inline bool applyAw99706(Io &io, unsigned code, bool on, Aw99706State &s)
{
    if (!s.ready || code > 4095u) {
        s.lastError = -1;
        return false;
    }
    s.hwenHigh = io.hwenHigh();
    if (!s.hwenHigh) {
        s.lastError = -7;
        return false;
    }
    uint8_t open = 0, shorted = 0, flags = 0, before = 0;
    if (!io.read(0x12u, open) || !io.read(0x13u, shorted) || !io.read(0x10u, flags) || !io.read(0x0du, before)) {
        s.lastError = -2;
        return false;
    }
    // TB322FC AW99706 latches benign boost-transition status across sleep/wake (clears on read).
    // Re-read once to distinguish a transient latch from a persistent LED open/short hardware fault.
    if (open != 0u || shorted != 0u || flags != 0u) {
        uint8_t o2 = 0xffu, sh2 = 0xffu, f2 = 0xffu;
        if (!io.read(0x12u, o2) || !io.read(0x13u, sh2) || !io.read(0x10u, f2)) {
            s.lastError = -2;
            return false;
        }
        open = o2;
        shorted = sh2;
        flags = f2;
    }
    s.observedOpen = open;
    s.observedShort = shorted;
    s.observedFlags = flags;
    if (open != 0u || shorted != 0u || flags != 0u) {
        s.failed = true;
        s.lastError = -5;
        return false;
    }
    if ((before & 0x7fu) != s.ledConfig) {
        s.failed = true;
        s.lastError = -4;
        return false;
    }

    const unsigned actual = (on && code != 0u) ? code : 0u;
    const bool wantEnable = actual != 0u;
    const uint8_t wantHi = uint8_t(s.cfg4Reserved | ((actual >> 8) & 0x0fu));
    const uint8_t wantLo = uint8_t(actual & 0xffu);
    const uint8_t wantCfg = uint8_t(s.ledConfig | (wantEnable ? 0x80u : 0x00u));

    if (!wantEnable) {
        // Turn off LED driver bit first so panel goes dark immediately, then zero 12-bit code.
        if (before != wantCfg && !io.write(0x0du, wantCfg)) { s.lastError = -2; return false; }
        if (!io.write(0x04u, wantHi) || !io.write(0x05u, wantLo)) { s.lastError = -2; return false; }
    } else {
        // Program 12-bit code before enabling bit 7 so wake never flashes a stale level.
        if (!io.write(0x04u, wantHi) || !io.write(0x05u, wantLo)) { s.lastError = -2; return false; }
        if (before != wantCfg && !io.write(0x0du, wantCfg)) { s.lastError = -2; return false; }
    }

    uint8_t hi = 0, lo = 0, cfg = 0;
    if (!io.read(0x04u, hi) || !io.read(0x05u, lo) || !io.read(0x0du, cfg)) {
        s.lastError = -2;
        return false;
    }
    s.observedHi = hi;
    s.observedLo = lo;
    s.observedConfig = cfg;
    s.enabled = (cfg & 0x80u) != 0u;
    s.code = s.enabled ? uint16_t(((unsigned(hi) & 0x0fu) << 8) | unsigned(lo)) : 0u;
    if (hi != wantHi || lo != wantLo || cfg != wantCfg) {
        s.lastError = -6;
        return false;
    }
    s.lastError = 0;
    return true;
}

template <class Io, class NextDesired, class OnApplied>
inline bool syncAw99706(Io &io, Aw99706State &state, NextDesired &&nextDesired,
                        OnApplied &&onApplied, unsigned maxRetries = 2u)
{
    bool lastOk = false;
    for (;;) {
        bool ready = false, on = false;
        unsigned code = 0;
        uint64_t seq = 0;
        nextDesired(ready, code, on, seq);
        if (!ready) return false;
        bool done = false;
        for (unsigned attempt = 0u; attempt <= maxRetries; ++attempt) {
            done = applyAw99706(io, code, on, state);
            if (done) break;
            // Hard faults / bad config should not blindly hammer the bus.
            if (state.lastError == -4 || state.lastError == -5 || state.lastError == -7) break;
            bool r2 = false, on2 = false;
            unsigned c2 = 0;
            uint64_t seq2 = 0;
            nextDesired(r2, c2, on2, seq2);
            if (!r2 || seq2 != seq) break;
        }
        onApplied(seq, done, code, on, state);
        lastOk = done;

        bool rNext = false, onNext = false;
        unsigned cNext = 0;
        uint64_t seqNext = 0;
        nextDesired(rNext, cNext, onNext, seqNext);
        if (!rNext || seqNext == seq) break;
    }
    return lastOk;
}

inline void formatAw99706SleepLine(char *buf, size_t cap, uint32_t sleepSeq, bool readOk, const Aw99706State &s)
{
    if (!buf || !cap) return;
    const bool off = readOk && s.fullyOff();
    snprintf(buf, cap,
             "ErhaiBacklight: sleep #%u: aw99706 %s (code %u, config 0x%x, err %d)",
             sleepSeq, off ? "off" : "ON",
             unsigned(s.code), unsigned(s.observedConfig), s.lastError);
}

}  // namespace erhaibacklight
