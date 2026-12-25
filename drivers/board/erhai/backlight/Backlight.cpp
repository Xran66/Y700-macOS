// SPDX-License-Identifier: BSD-2-Clause-Patent
// CoreBrightness interface and software I2C adapted from Leo Zhang's ErhaiBacklight,
// lenzhang/UniXNU-xiaomipad8pro 3365412ecd7bfe63fd7a7c83e309a25c8bec6119.
// Lenovo Legion Y700 Gen 4 (TB322FC / elden) AW99706 single-chip backlight adaptation
// follows verified register contract from UNIXNU_elden Aw99706.c (I2C10 GPIO 8/9, 0x76, HWEN GPIO 88).
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "Sm8750BitI2c.h"
#include "BacklightLogic.h"
#include "ErhaiBacklightBoard.h"
#include "EldenWl2868c.h"

#ifdef ELDEN_BACKLIGHT_AW99706

namespace {
using sm8750i2c::BitI2c;
using sm8750i2c::I2c;

void delayUs(void *, unsigned us) {
    uint64_t interval = 0;
    nanoseconds_to_absolutetime(uint64_t(us) * 1000ULL, &interval);
    const uint64_t start = mach_absolute_time();
    while (mach_absolute_time() - start < interval) asm volatile("yield");
}

struct Pin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *regs = nullptr;
    uint32_t original = 0, output = 0, released = 0;
    bool owned = false;

    void write(unsigned word, uint32_t value) {
        regs[word] = value;
        __builtin_arm_dsb(0xf);
    }
    bool acquire(unsigned number) {
        IODeviceMemory *memory = IODeviceMemory::withRange(kTlmm + number * 0x1000ULL, 4096);
        if (!memory) return false;
        map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        original = regs[0];
        output = regs[1] & 2u;
        if ((original & (1u << 11)) && !(original & (1u << 12))) {
            OSSafeReleaseNULL(map);
            regs = nullptr;
            return false;
        }
        released = (original & ~0x23fu) | 3u;
        owned = true;
        return true;
    }
    void mux() {
        if (!owned) return;
        write(1, 0);
        write(0, released);
    }
    void restore() {
        if (!owned) return;
        write(0, released);
        write(1, output);
        write(0, original);
    }
    void line(bool high) { write(0, high ? released : (released | (1u << 9))); }
    bool high() const { return regs[1] & 1u; }
    void close() {
        if (owned) {
            restore();
            owned = false;
        }
        OSSafeReleaseNULL(map);
        regs = nullptr;
    }
};

// Read-only HWEN observer (GPIO 88): NEVER drives HWEN low or mutates its TLMM configuration.
struct HwenPin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *regs = nullptr;

    bool acquire(unsigned number) {
        IODeviceMemory *memory = IODeviceMemory::withRange(kTlmm + number * 0x1000ULL, 4096);
        if (!memory) return false;
        map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return true;
    }
    bool isHigh() const {
        if (!regs) return false;
        const uint32_t ctl = regs[0];
        const uint32_t io = regs[1];
        // FUNC_SEL == 0 (GPIO), GPIO_OE == 1 (output), GPIO_OUT == 1 (high)
        return ((ctl & (0xfu << 2)) == 0u) && ((ctl & (1u << 9)) != 0u) && ((io & 2u) != 0u);
    }
    void close() {
        OSSafeReleaseNULL(map);
        regs = nullptr;
    }
};

struct AwLamp {
    Pin sda, scl;
    BitI2c bus;
    bool muxed = false;

    bool acquire() {
        if (!sda.acquire(kPins[0][0]) || !scl.acquire(kPins[0][1])) return false;
        bus.configure({this,
            [](void *ctx, bool high) { static_cast<AwLamp *>(ctx)->sda.line(high); },
            [](void *ctx, bool high) { static_cast<AwLamp *>(ctx)->scl.line(high); },
            [](void *ctx) { return static_cast<AwLamp *>(ctx)->sda.high(); },
            [](void *ctx) { return static_cast<AwLamp *>(ctx)->scl.high(); },
            delayUs}, 5, 2000);
        return true;
    }
    void ensureMuxed() {
        if (muxed) return;
        sda.mux();
        scl.mux();
        muxed = true;
        delayUs(nullptr, 12);
    }
    void finishBurst() {
        if (!muxed) return;
        sda.restore();
        scl.restore();
        muxed = false;
    }
    void close() { finishBurst(); scl.close(); sda.close(); }
    bool write(uint8_t reg, uint8_t value) {
        if (!erhaibacklight::aw99706WritableReg(reg)) return false;
        ensureMuxed();
        const uint8_t tx[] = {reg, value};
        return bus.write(kAddress, tx, sizeof(tx)) == I2c::ok;
    }
    bool read(uint8_t reg, uint8_t &value) {
        if (!erhaibacklight::aw99706ReadableReg(reg)) return false;
        ensureMuxed();
        return bus.writeRead(kAddress, &reg, 1, &value, 1) == I2c::ok;
    }
    bool readExternal(uint8_t addr, uint8_t reg, uint8_t &value) {
        ensureMuxed();
        const bool ok = (bus.writeRead(addr, &reg, 1, &value, 1) == I2c::ok);
        finishBurst();
        return ok;
    }
    bool writeExternal(uint8_t addr, uint8_t reg, uint8_t value) {
        ensureMuxed();
        const uint8_t tx[] = {reg, value};
        const bool ok = (bus.write(addr, tx, sizeof(tx)) == I2c::ok);
        finishBurst();
        return ok;
    }
};

struct Aw99706Io {
    AwLamp *lamp;
    HwenPin *hwen;
    ~Aw99706Io() { finishBurst(); }
    void finishBurst() { if (lamp) lamp->finishBurst(); }
    bool hwenHigh() const { return hwen && hwen->isHigh(); }
    bool read(uint8_t reg, uint8_t &value) { return lamp && lamp->read(reg, value); }
    bool write(uint8_t reg, uint8_t value) { return lamp && lamp->write(reg, value); }
};

unsigned nearest(uint32_t value, bool byCode) {
    unsigned first = kMinLevel, last = kLastLevel;
    auto at = [byCode](unsigned n) -> uint32_t { return byCode ? kPanel[n].code : kPanel[n].nits; };
    if (value <= at(first)) return first;
    if (value >= at(last)) return last;
    while (last - first > 1) {
        unsigned mid = (first + last) / 2;
        if (at(mid) < value) first = mid;
        else last = mid;
    }
    return value - at(first) <= at(last) - value ? first : last;
}
uint32_t milli(uint32_t fixed) { return (uint64_t(fixed) * 1000 + 32768) >> 16; }

class NativeProperties {
 public:
  explicit NativeProperties(IOService &service) : service_(service), fields_(OSDictionary::withCapacity(6)) {}
  ~NativeProperties() { OSSafeReleaseNULL(fields_); }

  bool range(const char *key, uint32_t min, uint32_t max, uint32_t value)
  {
    OSDictionary *range = OSDictionary::withCapacity(3);
    const bool ok = fields_ && range && put(range, "min", min) && put(range, "max", max)
        && put(range, "value", value) && fields_->setObject(key, range);
    OSSafeReleaseNULL(range);
    return ok;
  }
  bool number(const char *key, uint32_t value) { return put(fields_, key, value); }
  bool scalar(const char *key, uint32_t value) { return service_.setProperty(key, uint64_t(value), 32); }
  bool data(const char *key, const void *bytes, unsigned size)
  {
    OSData *data = OSData::withBytes(bytes, size);
    const bool ok = data && service_.setProperty(key, data);
    OSSafeReleaseNULL(data);
    return ok;
  }
  bool commit(const char *key) { return fields_ && service_.setProperty(key, fields_); }

 private:
  static bool put(OSDictionary *dict, const char *key, uint32_t value)
  {
    OSNumber *number = OSNumber::withNumber(uint64_t(value), 32);
    const bool ok = dict && number && dict->setObject(key, number);
    OSSafeReleaseNULL(number);
    return ok;
  }
  IOService &service_;
  OSDictionary *fields_;
};

}  // namespace

class ErhaiBacklight : public IOService {
    OSDeclareDefaultStructors(ErhaiBacklight)
    AwLamp lamp;
    HwenPin hwen;
    erhaibacklight::Aw99706State chip{};
    IOLock *stateLock = nullptr;
    IOLock *hwLock = nullptr;
    bool workerRunning = false;
    bool workerStop = false;
    bool workerDone = false;
    bool pmJoined = false;
    bool readOnlyMode = false;
    bool camPowerDirty = false;
    erhaibacklight::PolicyState policy{};
    uint64_t failures = 0;
    static void workerEntry(void *self, wait_result_t);
    void workerLoop();
    bool publish(unsigned code, bool calibration);
    void publishChipTelemetry(const erhaibacklight::Aw99706State &st);
    bool recordReadback(const erhaibacklight::Aw99706State &st, bool ok, unsigned code, bool on, uint64_t seq);
    bool syncNow(erhaibacklight::Aw99706State &outState, bool *okOut = nullptr, bool onlyIfPending = false);
    IOReturn request(bool powerRequest, int64_t value, bool sync);
    IOReturn stepRequest(intptr_t delta);
    IOReturn cameraPowerRequest(uint32_t mode, uint32_t *outEn);
    void forceCameraPowerOffLocked(const char *why);
    void shutdown();
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
};
OSDefineMetaClassAndStructors(ErhaiBacklight, IOService)

bool ErhaiBacklight::publish(unsigned code, bool calibration) {
    const uint32_t lo = kPanel[kMinLevel].nits, hi = kPanel[kLastLevel].nits;
    const uint32_t nits = code ? kPanel[nearest(code, true)].nits : 0;
    NativeProperties params(*this);
    if (!params.range("brightness", kPanel[kMinLevel].code, kPanel[kLastLevel].code, code) ||
        !params.range("BrightnessMilliNits", milli(lo), milli(hi), milli(nits)) ||
        !params.commit("IODisplayParameters")) return false;
    if (!calibration) return true;
    const uint32_t table[] = {lo, kPanel[(kMinLevel + kLastLevel) / 2].nits, hi};
    NativeProperties props(*this);
    return props.number("lMinProduct", table[0]) && props.number("lMidProduct", table[1]) &&
        props.number("lMaxProduct", table[2]) && props.number("lMinPanel", table[0]) &&
        props.number("lMidPanel", table[1]) && props.number("lMaxPanel", table[2]) &&
        props.commit("backlight-calibration-parameters") &&
        props.data("backlight-marketing-table", table, sizeof(table)) &&
        props.data("LmaxProduct", &table[2], sizeof(table[2])) &&
        props.scalar("LminProduct", (table[0] + 32768) >> 16) &&
        props.scalar("LmidProduct", (table[1] + 32768) >> 16) &&
        setProperty("backlight-control", true);
}

void ErhaiBacklight::publishChipTelemetry(const erhaibacklight::Aw99706State &st) {
    setProperty("elden-backlight-chip", "aw99706");
    setProperty("elden-aw99706-hwen", st.hwenHigh);
    setProperty("elden-aw99706-id", uint64_t(st.observedId), 32);
    setProperty("elden-aw99706-mode", uint64_t(st.observedMode), 32);
    setProperty("elden-aw99706-config", uint64_t(st.observedConfig), 32);
    setProperty("elden-aw99706-cfg7", uint64_t(st.observedCfg7), 32);
    setProperty("elden-aw99706-open", uint64_t(st.observedOpen), 32);
    setProperty("elden-aw99706-short", uint64_t(st.observedShort), 32);
    setProperty("elden-aw99706-flags", uint64_t(st.observedFlags), 32);
    setProperty("elden-aw99706-code", uint64_t(st.code), 32);
    setProperty("elden-aw99706-error", uint64_t(uint32_t(st.lastError)), 32);
    setProperty("erhai-primary-code", uint64_t(st.code), 32);
    setProperty("erhai-primary-control", uint64_t(st.enabled ? 1u : 0u), 32);
    setProperty("erhai-primary-sinks", uint64_t(st.observedConfig), 32);
}

bool ErhaiBacklight::recordReadback(const erhaibacklight::Aw99706State &st, bool ok, unsigned code, bool on, uint64_t seq) {
    publishChipTelemetry(st);
    const bool done = ok && publish(on ? code : 0, false);
    if (!done) {
        IOLockLock(stateLock);
        const uint64_t errs = ++failures;
        IOLockUnlock(stateLock);
        setProperty("erhai-backlight-errors", errs, 64);
    }
    setProperty("erhai-backlight-applied", done);
    setProperty("erhai-backlight-request", seq, 64);
    return done;
}

bool ErhaiBacklight::syncNow(erhaibacklight::Aw99706State &outState, bool *okOut, bool onlyIfPending) {
    IOLockLock(hwLock);
    if (onlyIfPending) {
        IOLockLock(stateLock);
        const bool skip = workerStop || !policy.ready || policy.seq == policy.appliedSeq;
        IOLockUnlock(stateLock);
        if (skip) {
            outState = chip;
            IOLockUnlock(hwLock);
            if (okOut) *okOut = true;
            return true;
        }
    }
    Aw99706Io io{&lamp, &hwen};
    const bool ok = erhaibacklight::syncAw99706(
        io, chip,
        [this](bool &r, unsigned &c, bool &o, uint64_t &s) {
            IOLockLock(stateLock);
            r = policy.ready;
            c = policy.wantCode();
            o = policy.wantOn();
            s = policy.seq;
            IOLockUnlock(stateLock);
        },
        [this](uint64_t seq, bool appliedOk, unsigned code, bool on, const erhaibacklight::Aw99706State &rb) {
            const bool done = recordReadback(rb, appliedOk, code, on, seq);
            IOLockLock(stateLock);
            policy.appliedSeq = seq;
            policy.appliedOk = done;
            IOLockUnlock(stateLock);
        });
    outState = chip;
    IOLockUnlock(hwLock);
    if (okOut) *okOut = ok;
    return ok;
}

void ErhaiBacklight::workerEntry(void *arg, wait_result_t) {
    static_cast<ErhaiBacklight *>(arg)->workerLoop();
}

void ErhaiBacklight::workerLoop() {
    for (;;) {
        IOLockLock(stateLock);
        while (!workerStop && (!policy.ready || policy.seq == policy.appliedSeq)) {
            IOLockSleep(stateLock, &policy, THREAD_UNINT);
        }
        if (workerStop) {
            workerDone = true;
            IOLockWakeup(stateLock, &workerDone, false);
            IOLockUnlock(stateLock);
            return;
        }
        IOLockUnlock(stateLock);
        erhaibacklight::Aw99706State rb{};
        (void)syncNow(rb, nullptr, true);
    }
}

IOReturn ErhaiBacklight::request(bool powerRequest, int64_t value, bool sync) {
    if (readOnlyMode) return kIOReturnSuccess;
    IOLockLock(stateLock);
    if (!policy.ready) { IOLockUnlock(stateLock); return kIOReturnNotReady; }
    unsigned code = 0;
    bool powerOn = false;
    if (powerRequest) powerOn = value != 0;
    else if (value > 0) code = kPanel[nearest(value > INT32_MAX ? INT32_MAX : uint32_t(value), false)].code;
    else if (value == 0) code = kPanel[kMinLevel].code;
    else { IOLockUnlock(stateLock); return kIOReturnBadArgument; }
    const bool needsSync = policy.updateRequest(powerRequest, code, powerOn, sync);
    if (needsSync && !sync) IOLockWakeup(stateLock, &policy, true);
    IOLockUnlock(stateLock);
    if (!sync || !needsSync) return kIOReturnSuccess;
    erhaibacklight::Aw99706State rb{};
    return syncNow(rb) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn ErhaiBacklight::stepRequest(intptr_t delta) {
    if (readOnlyMode) return kIOReturnSuccess;
    if (delta == 0) return kIOReturnSuccess;
    IOLockLock(stateLock);
    if (!policy.ready) { IOLockUnlock(stateLock); return kIOReturnNotReady; }
    const unsigned curIdx = nearest(policy.target ? policy.target : kPanel[kMinLevel].code, true);
    const int stepLevels = int((kLastLevel - kMinLevel) / 16u);
    int nextIdx = int(curIdx) + int(delta) * (stepLevels > 0 ? stepLevels : 1);
    if (nextIdx < int(kMinLevel)) nextIdx = int(kMinLevel);
    if (nextIdx > int(kLastLevel)) nextIdx = int(kLastLevel);
    const unsigned code = kPanel[unsigned(nextIdx)].code;
    const bool needsSync = policy.updateRequest(false, code, true, false);
    if (needsSync) IOLockWakeup(stateLock, &policy, true);
    IOLockUnlock(stateLock);
    return kIOReturnSuccess;
}

IOReturn ErhaiBacklight::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    if (readOnlyMode) return kIOPMAckImplied;
    const bool wake = powerStateOrdinal != 0;
    IOLockLock(stateLock);
    if (!policy.ready) { IOLockUnlock(stateLock); return kIOPMAckImplied; }
    policy.systemAwake = wake;
    ++policy.seq;
    const uint32_t sleepId = wake ? 0u : ++policy.sleepSeq;
    IOLockUnlock(stateLock);

    erhaibacklight::Aw99706State rb{};
    bool ok = false;
    (void)syncNow(rb, &ok);
    if (!wake) {
        if (hwLock) {
            IOLockLock(hwLock);
            if (camPowerDirty) forceCameraPowerOffLocked("sleep");
            IOLockUnlock(hwLock);
        }
        char line[160];
        erhaibacklight::formatAw99706SleepLine(line, sizeof(line), sleepId, ok, rb);
        IOLog("%s\n", line);
    }
    return kIOPMAckImplied;
}

void ErhaiBacklight::forceCameraPowerOffLocked(const char *why) {
    struct WlIo {
        AwLamp *l;
        bool readReg(uint8_t addr, uint8_t reg, uint8_t &val) { return l->readExternal(addr, reg, val); }
        bool writeReg(uint8_t addr, uint8_t reg, uint8_t val) { return l->writeExternal(addr, reg, val); }
        void delayUs(unsigned us) { ::delayUs(nullptr, us); }
    } io{&lamp};
    uint8_t rb = 0xffu;
    const bool ok = eldenwl2868c::powerOffAll(io, &rb);
    camPowerDirty = false;
    setProperty("EldenCamWl2868cLdoEnable", uint64_t(rb), 32);
    setProperty("EldenCamWl2868cZeroLeak", (ok && eldenwl2868c::isZeroLeakEnable(rb)) ? kOSBooleanTrue : kOSBooleanFalse);
    IOLog("EldenCameraC0: WL2868C forced off (%s) ok=%u en=0x%02x zero_leak=%u\n",
          why, ok ? 1u : 0u, rb, eldenwl2868c::isZeroLeakEnable(rb) ? 1u : 0u);
}

IOReturn ErhaiBacklight::cameraPowerRequest(uint32_t mode, uint32_t *outEn) {
    if (mode > 2u) return kIOReturnBadArgument;
    if (!hwLock || !stateLock || readOnlyMode) return kIOReturnNotReady;
    const bool enable = (mode != 0u);
    IOLockLock(stateLock);
    const bool readyAwake = policy.ready && policy.systemAwake;
    IOLockUnlock(stateLock);
    if (enable && !readyAwake) return kIOReturnNotReady;

    struct WlIo {
        AwLamp *l;
        bool readReg(uint8_t addr, uint8_t reg, uint8_t &val) { return l->readExternal(addr, reg, val); }
        bool writeReg(uint8_t addr, uint8_t reg, uint8_t val) { return l->writeExternal(addr, reg, val); }
        void delayUs(unsigned us) { ::delayUs(nullptr, us); }
    } io{&lamp};

    IOLockLock(hwLock);
    uint8_t rb = 0xffu;
    const bool ok = (mode == 1u) ? eldenwl2868c::powerOnFront(io, &rb)
                  : (mode == 2u) ? eldenwl2868c::powerOnRear(io, &rb)
                                 : eldenwl2868c::powerOffAll(io, &rb);
    camPowerDirty = enable && ok;
    IOLockUnlock(hwLock);

    if (outEn) *outEn = rb;
    setProperty("EldenCamWl2868cLdoEnable", uint64_t(rb), 32);
    setProperty("EldenCamWl2868cZeroLeak", eldenwl2868c::isZeroLeakEnable(rb) ? kOSBooleanTrue : kOSBooleanFalse);
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn ErhaiBacklight::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) {
    if (name && name->isEqualTo("ErhaiBacklightNits")) return request(false, int32_t(uintptr_t(p1)), false);
    if (name && name->isEqualTo("ErhaiBacklightDisplay")) return request(true, uintptr_t(p1) != 0, p4 != nullptr);
    if (name && name->isEqualTo("ErhaiBacklightStep")) return stepRequest(intptr_t(p1));
    if (name && name->isEqualTo("EldenCameraPower")) {
        return cameraPowerRequest(uint32_t(uintptr_t(p1)), reinterpret_cast<uint32_t *>(p2));
    }
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

bool ErhaiBacklight::start(IOService *provider) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("erhai-backlight", &enabled, sizeof(enabled)) || (enabled != 1 && enabled != 2)) {
        return false;
    }
    if (!IOService::start(provider)) return false;
    readOnlyMode = (enabled == 1);
    setProperty("erhai-backlight-mode", uint64_t(enabled), 32);
    stateLock = IOLockAlloc();
    hwLock = IOLockAlloc();
    if (!stateLock || !hwLock || !hwen.acquire(kHwenPin) || !lamp.acquire()) {
        IOLog("ErhaiBacklight(AW99706): failed to acquire locks or GPIO pins (sda=%u scl=%u hwen=%u)\n",
              kPins[0][0], kPins[0][1], kHwenPin);
        shutdown();
        return false;
    }
    {
        Aw99706Io io{&lamp, &hwen};
        const bool ok = erhaibacklight::inspectAw99706(io, chip);
        publishChipTelemetry(chip);
        IOLog("ErhaiBacklight(AW99706): inspect %s (hwen=%u id=0x%x mode=0x%x cfg=0x%x cfg7=0x%x code=%u open=0x%x short=0x%x flags=0x%x err=%d)\n",
              ok ? "ok" : "FAIL", unsigned(chip.hwenHigh), unsigned(chip.observedId),
              unsigned(chip.observedMode), unsigned(chip.observedConfig), unsigned(chip.observedCfg7),
              unsigned(chip.code), unsigned(chip.observedOpen), unsigned(chip.observedShort),
              unsigned(chip.observedFlags), chip.lastError);
        if (!ok) {
            if (readOnlyMode) {
                registerService();
                return true;
            }
            shutdown();
            return false;
        }
    }
    if (readOnlyMode) {
        registerService();
        return true;
    }

    // Preserve boot brightness seamlessly on start without jarring flash.
    policy.target = chip.code ? chip.code : kPanel[kBootLevel].code;
    policy.displayPower = chip.on();
    policy.systemAwake = true;
    if (!publish(policy.displayPower ? policy.target : 0, true)) {
        shutdown();
        return false;
    }
    const bool initialApplied = recordReadback(chip, true, policy.target, policy.displayPower, 0u);
    IOLockLock(stateLock);
    policy.appliedSeq = 0u;
    policy.appliedOk = initialApplied;
    workerStop = false;
    workerDone = false;
    workerRunning = true;
    IOLockUnlock(stateLock);
    thread_t worker = nullptr;
    if (kernel_thread_start(workerEntry, this, &worker) != KERN_SUCCESS) {
        IOLog("ErhaiBacklight(AW99706): failed to start worker thread\n");
        IOLockLock(stateLock);
        workerRunning = false;
        IOLockUnlock(stateLock);
        shutdown();
        return false;
    }
    thread_set_thread_name(worker, "ErhaiBacklight");
    thread_deallocate(worker);
    IOLockLock(stateLock);
    policy.ready = true;
    IOLockUnlock(stateLock);

    static IOPMPowerState states[2] = {
        {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    PMinit();
    pmJoined = true;
    if (auto *plat = IOService::getPlatform()) plat->PMRegisterDevice(provider, this);
    if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) changePowerStateTo(1);
    uint32_t camProbe = 0;
    PE_parse_boot_argn("elden-cam-probe", &camProbe, sizeof(camProbe));
    if (camProbe == 1u && hwLock) {
        uint8_t wlId = 0xffu, wlEn = 0xffu;
        IOLockLock(hwLock);
        const bool okId = lamp.readExternal(0x2fu, 0x00u, wlId);
        const bool okEn = okId && lamp.readExternal(0x2fu, 0x0eu, wlEn);
        IOLockUnlock(hwLock);
        const bool zeroLeak = okEn && ((wlEn & 0x7fu) == 0u);
        setProperty("EldenCamWl2868cOk", okEn ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("EldenCamWl2868cChipID", uint64_t(wlId), 32);
        setProperty("EldenCamWl2868cLdoEnable", uint64_t(wlEn), 32);
        setProperty("EldenCamWl2868cZeroLeak", zeroLeak ? kOSBooleanTrue : kOSBooleanFalse);
        IOLog("EldenCameraC0: WL2868C @0x2f ok=%u id=0x%02x en=0x%02x zero_leak=%u (shared i2c10 RO)\n",
              okEn ? 1u : 0u, wlId, wlEn, zeroLeak ? 1u : 0u);
    }
    registerService();
    IOLog("ErhaiBacklight(AW99706): ready (target=%u displayPower=%u)\n",
          policy.target, unsigned(policy.displayPower));
    return true;
}

void ErhaiBacklight::shutdown() {
    bool wasReady = false;
    if (stateLock) {
        IOLockLock(stateLock);
        wasReady = policy.ready && !readOnlyMode;
        policy.systemAwake = false;
        ++policy.seq;
        IOLockUnlock(stateLock);
    }
    if (wasReady && hwLock) {
        IOLockLock(hwLock);
        if (camPowerDirty) forceCameraPowerOffLocked("shutdown");
        IOLockUnlock(hwLock);
        erhaibacklight::Aw99706State rb{};
        (void)syncNow(rb);
    }
    if (stateLock) {
        IOLockLock(stateLock);
        policy.ready = false;
        workerStop = true;
        IOLockWakeup(stateLock, &policy, false);
        while (workerRunning && !workerDone) {
            IOLockSleep(stateLock, &workerDone, THREAD_UNINT);
        }
        workerRunning = false;
        IOLockUnlock(stateLock);
    }
    if (pmJoined) {
        pmJoined = false;
        PMstop();
    }
    lamp.close();
    hwen.close();
}
void ErhaiBacklight::stop(IOService *provider) { shutdown(); IOService::stop(provider); }
void ErhaiBacklight::free() {
    shutdown();
    if (stateLock) { IOLockFree(stateLock); stateLock = nullptr; }
    if (hwLock) { IOLockFree(hwLock); hwLock = nullptr; }
    IOService::free();
}

#else  // !ELDEN_BACKLIGHT_AW99706 (upstream OnePlus Pad 2 Pro dual KTZ8868)

namespace {
using sm8750i2c::BitI2c;
using sm8750i2c::I2c;

void delayUs(void *, unsigned us) {
    uint64_t interval = 0;
    nanoseconds_to_absolutetime(uint64_t(us) * 1000ULL, &interval);
    const uint64_t start = mach_absolute_time();
    while (mach_absolute_time() - start < interval) asm volatile("yield");
}

struct Pin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *regs = nullptr;
    uint32_t original = 0, output = 0, released = 0;
    bool owned = false;

    void write(unsigned word, uint32_t value) {
        regs[word] = value;
        __builtin_arm_dsb(0xf);
    }
    bool acquire(unsigned number) {
        IODeviceMemory *memory = IODeviceMemory::withRange(kTlmm + number * 0x1000ULL, 4096);
        if (!memory) return false;
        map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        original = regs[0];
        output = regs[1] & 2u;
        // The other TLMM owns an eGPIO pin when its AP enable bit is clear.
        if ((original & (1u << 11)) && !(original & (1u << 12))) {
            OSSafeReleaseNULL(map);
            regs = nullptr;
            return false;
        }
        released = (original & ~0x23fu) | 3u;
        owned = true;
        return true;
    }
    void mux() {
        if (!owned) return;
        write(1, 0);
        write(0, released);
    }
    void restore() {
        if (!owned) return;
        write(0, released);
        write(1, output);
        write(0, original);
    }
    void line(bool high) { write(0, high ? released : (released | (1u << 9))); }
    bool high() const { return regs[1] & 1u; }
    void close() {
        if (owned) {
            restore();
            owned = false;
        }
        OSSafeReleaseNULL(map);
        regs = nullptr;
    }
};

// Shared i2c_master_hub_0 (0x9c0000) carries ADSP charger_pd and audio buses alongside primary
// backlight GPIO 64/65: mux TLMM pins only for the duration of an I2C burst and restore pin.ctl
// immediately afterwards (including before any IOSleep inside applyLamps).
struct Lamp {
    Pin sda, scl;
    BitI2c bus;
    bool muxed = false;
    using State = erhaibacklight::LampState;
    bool acquire(unsigned i) {
        if (!sda.acquire(kPins[i][0]) || !scl.acquire(kPins[i][1])) return false;
        bus.configure({this,
            [](void *ctx, bool high) { static_cast<Lamp *>(ctx)->sda.line(high); },
            [](void *ctx, bool high) { static_cast<Lamp *>(ctx)->scl.line(high); },
            [](void *ctx) { return static_cast<Lamp *>(ctx)->sda.high(); },
            [](void *ctx) { return static_cast<Lamp *>(ctx)->scl.high(); },
            delayUs}, 5, 2000);
        return true;
    }
    void ensureMuxed() {
        if (muxed) return;
        sda.mux();
        scl.mux();
        muxed = true;
        delayUs(nullptr, 12);
    }
    void finishBurst() {
        if (!muxed) return;
        sda.restore();
        scl.restore();
        muxed = false;
    }
    void close() { finishBurst(); scl.close(); sda.close(); }
    bool write(uint8_t reg, uint8_t value) {
        ensureMuxed();
        const uint8_t tx[] = {reg, value};
        return bus.write(kAddress, tx, sizeof(tx)) == I2c::ok;
    }
    bool read(uint8_t reg, uint8_t &value) {
        ensureMuxed();
        return bus.writeRead(kAddress, &reg, 1, &value, 1) == I2c::ok;
    }
};

struct LampArrayIo {
    Lamp *lamps;
    ~LampArrayIo() { finishBurst(); }
    void finishBurst() {
        lamps[0].finishBurst();
        lamps[1].finishBurst();
    }
    bool read(unsigned i, uint8_t reg, uint8_t &value) { return lamps[i].read(reg, value); }
    bool write(unsigned i, uint8_t reg, uint8_t value) { return lamps[i].write(reg, value); }
};

unsigned nearest(uint32_t value, bool byCode) {
    unsigned first = kMinLevel, last = kLastLevel;
    auto at = [byCode](unsigned n) -> uint32_t { return byCode ? kPanel[n].code : kPanel[n].nits; };
    if (value <= at(first)) return first;
    if (value >= at(last)) return last;
    while (last - first > 1) {
        unsigned mid = (first + last) / 2;
        if (at(mid) < value) first = mid;
        else last = mid;
    }
    return value - at(first) <= at(last) - value ? first : last;
}
uint32_t milli(uint32_t fixed) { return (uint64_t(fixed) * 1000 + 32768) >> 16; }

class NativeProperties {
 public:
  explicit NativeProperties(IOService &service) : service_(service), fields_(OSDictionary::withCapacity(6)) {}
  ~NativeProperties() { OSSafeReleaseNULL(fields_); }

  bool range(const char *key, uint32_t min, uint32_t max, uint32_t value)
  {
    OSDictionary *range = OSDictionary::withCapacity(3);
    const bool ok = fields_ && range && put(range, "min", min) && put(range, "max", max)
        && put(range, "value", value) && fields_->setObject(key, range);
    OSSafeReleaseNULL(range);
    return ok;
  }
  bool number(const char *key, uint32_t value) { return put(fields_, key, value); }
  bool scalar(const char *key, uint32_t value) { return service_.setProperty(key, uint64_t(value), 32); }
  bool data(const char *key, const void *bytes, unsigned size)
  {
    OSData *data = OSData::withBytes(bytes, size);
    const bool ok = data && service_.setProperty(key, data);
    OSSafeReleaseNULL(data);
    return ok;
  }
  bool commit(const char *key) { return fields_ && service_.setProperty(key, fields_); }

 private:
  static bool put(OSDictionary *dict, const char *key, uint32_t value)
  {
    OSNumber *number = OSNumber::withNumber(uint64_t(value), 32);
    const bool ok = dict && number && dict->setObject(key, number);
    OSSafeReleaseNULL(number);
    return ok;
  }
  IOService &service_;
  OSDictionary *fields_;
};

}  // namespace

class ErhaiBacklight : public IOService {
    OSDeclareDefaultStructors(ErhaiBacklight)
    Lamp lamps[2];
    IOLock *stateLock = nullptr;
    IOLock *hwLock = nullptr;
    bool workerRunning = false;
    bool workerStop = false;
    bool workerDone = false;
    bool pmJoined = false;
    erhaibacklight::PolicyState policy{};
    uint64_t failures = 0;
    static void workerEntry(void *self, wait_result_t);
    void workerLoop();
    bool publish(unsigned code, bool calibration);
    bool recordReadback(const Lamp::State readback[2], bool ok, unsigned code, bool on, uint64_t seq);
    bool syncNow(Lamp::State readback[2], bool *okOut = nullptr, bool onlyIfPending = false);
    IOReturn request(bool powerRequest, int64_t value, bool sync);
    void shutdown();
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
};
OSDefineMetaClassAndStructors(ErhaiBacklight, IOService)

bool ErhaiBacklight::publish(unsigned code, bool calibration) {
    const uint32_t lo = kPanel[kMinLevel].nits, hi = kPanel[kLastLevel].nits;
    const uint32_t nits = code ? kPanel[nearest(code, true)].nits : 0;
    NativeProperties params(*this);
    if (!params.range("brightness", kPanel[kMinLevel].code, kPanel[kLastLevel].code, code) ||
        !params.range("BrightnessMilliNits", milli(lo), milli(hi), milli(nits)) ||
        !params.commit("IODisplayParameters")) return false;
    if (!calibration) return true;
    const uint32_t table[] = {lo, kPanel[(kMinLevel + kLastLevel) / 2].nits, hi};
    NativeProperties props(*this);
    // No force-brightness-control, as on the Apple silicon backlight nodes: brightness arrives with the
    // swap (ErhaiBacklightNits), and WindowServer's sandbox allows brightness-nits only on AppleARMBacklight.
    return props.number("lMinProduct", table[0]) && props.number("lMidProduct", table[1]) &&
        props.number("lMaxProduct", table[2]) && props.number("lMinPanel", table[0]) &&
        props.number("lMidPanel", table[1]) && props.number("lMaxPanel", table[2]) &&
        props.commit("backlight-calibration-parameters") &&
        props.data("backlight-marketing-table", table, sizeof(table)) &&
        props.data("LmaxProduct", &table[2], sizeof(table[2])) &&
        props.scalar("LminProduct", (table[0] + 32768) >> 16) &&
        props.scalar("LmidProduct", (table[1] + 32768) >> 16) &&
        setProperty("backlight-control", true);
}

bool ErhaiBacklight::recordReadback(const Lamp::State readback[2], bool ok, unsigned code, bool on, uint64_t seq) {
    for (unsigned i = 0; i < 2; ++i) {
        setProperty(i == 0 ? "erhai-primary-code" : "erhai-secondary-code", uint64_t(readback[i].code), 32);
        setProperty(i == 0 ? "erhai-primary-control" : "erhai-secondary-control", uint64_t(readback[i].control), 32);
        setProperty(i == 0 ? "erhai-primary-sinks" : "erhai-secondary-sinks", uint64_t(readback[i].sinks), 32);
    }
    const bool done = ok && publish(on ? code : 0, false);
    if (!done) {
        IOLockLock(stateLock);
        const uint64_t errs = ++failures;
        IOLockUnlock(stateLock);
        setProperty("erhai-backlight-errors", errs, 64);
    }
    setProperty("erhai-backlight-applied", done);
    setProperty("erhai-backlight-request", seq, 64);
    return done;
}

bool ErhaiBacklight::syncNow(Lamp::State readback[2], bool *okOut, bool onlyIfPending) {
    IOLockLock(hwLock);
    if (onlyIfPending) {
        IOLockLock(stateLock);
        const bool skip = workerStop || !policy.ready || policy.seq == policy.appliedSeq;
        IOLockUnlock(stateLock);
        if (skip) {
            IOLockUnlock(hwLock);
            if (okOut) *okOut = true;
            return true;
        }
    }
    LampArrayIo io{lamps};
    const bool ok = erhaibacklight::syncLamps(
        io, [&io](unsigned ms) { io.finishBurst(); IOSleep(ms); }, kSinks,
        [this](bool &r, unsigned &c, bool &o, uint64_t &s) {
            IOLockLock(stateLock);
            r = policy.ready;
            c = policy.wantCode();
            o = policy.wantOn();
            s = policy.seq;
            IOLockUnlock(stateLock);
        },
        [this](uint64_t seq, bool appliedOk, unsigned code, bool on, const Lamp::State rb[2]) {
            const bool done = recordReadback(rb, appliedOk, code, on, seq);
            IOLockLock(stateLock);
            policy.appliedSeq = seq;
            policy.appliedOk = done;
            IOLockUnlock(stateLock);
        },
        readback);
    IOLockUnlock(hwLock);
    if (okOut) *okOut = ok;
    return ok;
}

void ErhaiBacklight::workerEntry(void *arg, wait_result_t) {
    static_cast<ErhaiBacklight *>(arg)->workerLoop();
}

// Bit-banged I2C busy-waits for milliseconds; on the shared kernel thread-call pool it starves other callouts.
void ErhaiBacklight::workerLoop() {
    for (;;) {
        IOLockLock(stateLock);
        while (!workerStop && (!policy.ready || policy.seq == policy.appliedSeq)) {
            IOLockSleep(stateLock, &policy, THREAD_UNINT);
        }
        if (workerStop) {
            workerDone = true;
            IOLockWakeup(stateLock, &workerDone, false);
            IOLockUnlock(stateLock);
            return;
        }
        IOLockUnlock(stateLock);
        Lamp::State readback[2]{};
        (void)syncNow(readback, nullptr, true);
    }
}

IOReturn ErhaiBacklight::request(bool powerRequest, int64_t value, bool sync) {
    IOLockLock(stateLock);
    if (!policy.ready) { IOLockUnlock(stateLock); return kIOReturnNotReady; }
    unsigned code = 0;
    bool powerOn = false;
    if (powerRequest) powerOn = value != 0;
    else if (value > 0) code = kPanel[nearest(value > INT32_MAX ? INT32_MAX : uint32_t(value), false)].code;
    else if (value == 0) code = 0;
    else { IOLockUnlock(stateLock); return kIOReturnBadArgument; }
    const bool needsSync = policy.updateRequest(powerRequest, code, powerOn, sync);
    if (needsSync && !sync) IOLockWakeup(stateLock, &policy, true);
    IOLockUnlock(stateLock);
    if (!sync || !needsSync) return kIOReturnSuccess;
    Lamp::State readback[2]{};
    return syncNow(readback) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn ErhaiBacklight::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    const bool wake = powerStateOrdinal != 0;
    IOLockLock(stateLock);
    if (!policy.ready) { IOLockUnlock(stateLock); return kIOPMAckImplied; }
    policy.systemAwake = wake;
    ++policy.seq;
    const uint32_t sleepId = wake ? 0u : ++policy.sleepSeq;
    IOLockUnlock(stateLock);

    Lamp::State readback[2]{};
    bool ok = false;
    (void)syncNow(readback, &ok);
    if (!wake) {
        char line[160];
        erhaibacklight::formatSleepLine(line, sizeof(line), sleepId, ok, readback);
        IOLog("%s\n", line);
    }
    return kIOPMAckImplied;
}

IOReturn ErhaiBacklight::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) {
    if (name && name->isEqualTo("ErhaiBacklightNits")) return request(false, int32_t(uintptr_t(p1)), false);
    if (name && name->isEqualTo("ErhaiBacklightDisplay")) return request(true, uintptr_t(p1) != 0, p4 != nullptr);
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

bool ErhaiBacklight::start(IOService *provider) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("erhai-backlight", &enabled, sizeof(enabled)) || enabled != 2) return false;
    if (!IOService::start(provider)) return false;
    stateLock = IOLockAlloc();
    hwLock = IOLockAlloc();
    Lamp::State s[2]{};
    LampArrayIo io{lamps};
    if (!stateLock || !hwLock || !lamps[0].acquire(0) || !lamps[1].acquire(1) ||
        !erhaibacklight::readLampState(io, 0, s[0]) || !erhaibacklight::readLampState(io, 1, s[1])) {
        shutdown();
        return false;
    }
    policy.target = s[0].code ? s[0].code : kPanel[kBootLevel].code;
    policy.displayPower = s[0].on();
    policy.systemAwake = true;
    Lamp::State rb[2]{};
    if (!erhaibacklight::applyLamps(io, [&io](unsigned ms) { io.finishBurst(); IOSleep(ms); }, policy.target, policy.displayPower, kSinks, rb) ||
        !publish(policy.displayPower ? policy.target : 0, true)) {
        shutdown();
        return false;
    }
    const bool initialApplied = recordReadback(rb, true, policy.target, policy.displayPower, 0u);
    IOLockLock(stateLock);
    policy.appliedSeq = 0u;
    policy.appliedOk = initialApplied;
    workerStop = false;
    workerDone = false;
    workerRunning = true;
    IOLockUnlock(stateLock);
    thread_t worker = nullptr;
    if (kernel_thread_start(workerEntry, this, &worker) != KERN_SUCCESS) {
        IOLog("ErhaiBacklight: failed to start worker thread\n");
        IOLockLock(stateLock);
        workerRunning = false;
        IOLockUnlock(stateLock);
        shutdown();
        return false;
    }
    thread_set_thread_name(worker, "ErhaiBacklight");
    thread_deallocate(worker);
    IOLockLock(stateLock);
    policy.ready = true;
    IOLockUnlock(stateLock);

    // Join IOKit's power tree so system sleep/shutdown waits for synchronous lamp-off + readback.
    static IOPMPowerState states[2] = {
        {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    PMinit();
    pmJoined = true;
    if (auto *plat = IOService::getPlatform()) plat->PMRegisterDevice(provider, this);
    if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) changePowerStateTo(1);

    registerService();
    IOLog("ErhaiBacklight: paired KTZ8868 ready, inherited code %u, display power %u\n",
          policy.target, unsigned(policy.displayPower));
    return true;
}

void ErhaiBacklight::shutdown() {
    bool wasReady = false;
    if (stateLock) {
        IOLockLock(stateLock);
        wasReady = policy.ready;
        policy.systemAwake = false;
        ++policy.seq;
        IOLockUnlock(stateLock);
    }
    if (wasReady && hwLock) {
        Lamp::State rb[2]{};
        (void)syncNow(rb);
    }
    if (stateLock) {
        IOLockLock(stateLock);
        policy.ready = false;
        workerStop = true;
        IOLockWakeup(stateLock, &policy, false);
        while (workerRunning && !workerDone) {
            IOLockSleep(stateLock, &workerDone, THREAD_UNINT);
        }
        workerRunning = false;
        IOLockUnlock(stateLock);
    }
    if (pmJoined) {
        pmJoined = false;
        PMstop();
    }
    for (Lamp &lamp : lamps) lamp.close();
}
void ErhaiBacklight::stop(IOService *provider) { shutdown(); IOService::stop(provider); }
void ErhaiBacklight::free() {
    shutdown();
    if (stateLock) { IOLockFree(stateLock); stateLock = nullptr; }
    if (hwLock) { IOLockFree(hwLock); hwLock = nullptr; }
    IOService::free();
}

#endif  // ELDEN_BACKLIGHT_AW99706
