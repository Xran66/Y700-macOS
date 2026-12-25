// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID integration derived from ErhaiTouch, copyright 2026 Leo Zhang and macOS-DroidVM contributors.
// Origin: lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311 (native touch screen and injection).
// Register sequence references drivers/input/touchscreen/nt36536 (linux-sm8750
// 658c139dd9f3f51acd019545febb65f7a7956be2) and the XN242 cascade SRAM layout in
// linux0922/UniXNU-erhai@5d1f305549cb2c5376f583e08a628546efca064b.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IONotifier.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
// Shared IRQ dispatcher: lenzhang/UniXNU-xiaomipad8pro@3365412ecd7bfe63fd7a7c83e309a25c8bec6119.
// IRQ and recovery facts: linux-sm8750@91cf63eb6f80c6dec942f7bdc95cb6b031677387,
// arch/arm64/boot/dts/qcom/sm8750-erhai.dts and drivers/input/touchscreen/nt36536.
#include "../../../common/tlmm/Sm8750TlmmIrq.h"
#include "../../../common/privilege/CallerPrivilege.h"
#include <Sm8750DisplayFollow.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <sys/proc.h>
#include <libkern/crypto/sha2.h>
#include "ErhaiBoard.h"
#include "ErhaiTouchWake.h"
#include "TouchRotation.h"
#include "TouchScreenHid.h"
#include "TouchDisplaySync.h"
#include "TouchNative.h"
#include "TouchInject.h"
#include "TouchSpiTiming.h"
#include "GeniSpi.h"
#include "StylusHid.h"
#include "EldenPen.h"
#include "VirtualKbdHid.h"

using namespace erhai;
using namespace erhaitouch;

static inline void sm8750_cpu_input_boost(void) {}
extern "C" void sm8750_gpu_input_boost(void);
extern "C" volatile uint32_t sm8750_gcc_vote_owner;

static_assert(erhai::width == erhaitouchboard::panel_width && erhai::height == erhaitouchboard::panel_height,
              "NT36536 sensor axes must match board.toml panel active size");

namespace {
struct Pin {
    IOMemoryMap *map;
    volatile uint32_t *regs;
    uint32_t control, output, intr;
    bool open(unsigned n, bool readOnly = false) {
        auto *mem = IODeviceMemory::withRange(tlmm + n * stride, stride);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache | (readOnly ? kIOMapReadOnly : 0)) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        control = regs[0]; output = regs[1] & 2; intr = regs[2];
        return true;
    }
    void configure(unsigned drive, bool out) {
        regs[0] = (control & ~0x3ffu) | (drive << 6) | (unsigned(out) << 9) |
                  ((control & (1u << 11)) ? (1u << 12) : 0u);
    }
    void configureFunc(unsigned func, unsigned drive, unsigned pull) {
        regs[0] = (control & ~0x3ffu) | (pull & 3u) | ((func & 0xfu) << 2) |
                  ((drive & 7u) << 6) | ((control & (1u << 11)) ? (1u << 12) : 0u);
    }
    void set(bool high) {
        regs[1] = high ? 2 : 0;
        __builtin_arm_dsb(0xf);
    }
    void setRaw(bool high) { regs[1] = high ? 2 : 0; }
    bool hasDirection(bool out) const {
        const uint32_t ctl = regs[0];
        return !(ctl & (0xfu << 2)) && bool(ctl & (1u << 9)) == out &&
               (!(ctl & (1u << 11)) || (ctl & (1u << 12)));
    }
    void log(unsigned n, const char *name) const {
        if (!map) {
            IOLog("ErhaiTouch: %s GPIO%u unmapped\n", name, n);
            return;
        }
        const uint32_t ctl = regs[0], io = regs[1];
        IOLog("ErhaiTouch: %s GPIO%u ctl=%08x (was %08x) mux=%u oe=%u io=%08x in=%u out=%u\n",
              name, n, ctl, control, (ctl >> 2) & 0xf, (ctl >> 9) & 1, io, io & 1, (io >> 1) & 1);
    }
};

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

uint64_t nowUs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

uint32_t bootArgU32(const char *name, uint32_t fallback) {
    uint32_t value = fallback;
    return PE_parse_boot_argn(name, &value, sizeof(value)) ? value : fallback;
}

IOBufferMemoryDescriptor *loadImage() {
    auto ctx = vfs_context_kernel();
    vnode_t file = nullptr;
    if (vnode_lookup(firmwarePath, 0, &file, ctx)) return nullptr;
    auto *buf = IOBufferMemoryDescriptor::withCapacity(imageSize, kIODirectionNone);
    bool ok = false;
    if (buf && vnode_isreg(file)) {
        int residual = imageSize;
        auto *data = static_cast<char *>(buf->getBytesNoCopy());
        int err = vn_rdwr(UIO_READ, file, data, imageSize, 0, UIO_SYSSPACE, 0,
                          vfs_context_ucred(ctx), &residual, kernproc);
        if (!err && !residual) {
            SHA256_CTX sha;
            uint8_t hash[32];
            SHA256_Init(&sha);
            SHA256_Update(&sha, data, imageSize);
            SHA256_Final(hash, &sha);
            ok = memcmp(hash, digest, sizeof(hash)) == 0;
        }
    }
    vnode_put(file);
    if (!ok) OSSafeReleaseNULL(buf);
    return buf;
}
}

constexpr uint32_t kStylusVendorId = 0x1af4, kStylusProductId = 0x5055;

class ErhaiStylusHID : public IOHIDDevice {
    OSDeclareDefaultStructors(ErhaiStylusHID)
public:
    bool eldenMode = false;
    bool rotated90 = false;
    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override {
        if (eldenMode) {
            const auto &desc = rotated90 ? erhaitouch::eldenpen::kDescriptorRot90
                                         : erhaitouch::eldenpen::kDescriptorPortrait;
            *d = IOBufferMemoryDescriptor::withBytes(desc.bytes, desc.length, kIODirectionNone);
            return *d ? kIOReturnSuccess : kIOReturnNoMemory;
        }
        const auto &desc=erhaitouch::stylus::kPenDescriptor;
        *d=IOBufferMemoryDescriptor::withBytes(desc.bytes,desc.length,kIODirectionNone);
        return *d?kIOReturnSuccess:kIOReturnNoMemory;
    }
    OSString *newTransportString() const override{return OSString::withCString("SPI");}
    OSString *newProductString() const override{return OSString::withCString(eldenMode ? "Lenovo AP501U Active Pen" : "NT36536 Active Pen");}
    OSNumber *newVendorIDNumber() const override{return OSNumber::withNumber(kStylusVendorId,32);}
    OSNumber *newProductIDNumber() const override{return OSNumber::withNumber(kStylusProductId,32);}
    OSNumber *newPrimaryUsagePageNumber() const override{return OSNumber::withNumber(0x0d,32);}
    OSNumber *newPrimaryUsageNumber() const override{return OSNumber::withNumber(2,32);}
};
OSDefineMetaClassAndStructors(ErhaiStylusHID,IOHIDDevice)

// Standard HID Digitizer / Touch Screen (TouchScreenHid.h) for macOS 27.3's direct-touch stack.
static constexpr ScreenDescriptor kScreenDescriptorRot90 = makeScreenDescriptor(kScreenPhysH, kScreenPhysW);

class ErhaiTouchScreenHID : public IOHIDDevice {
    OSDeclareDefaultStructors(ErhaiTouchScreenHID)
public:
    bool rotated90 = false;
    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override {
        const auto &desc = rotated90 ? kScreenDescriptorRot90 : kScreenDescriptor;
        *d = IOBufferMemoryDescriptor::withBytes(desc.bytes,
                     desc.length, kIODirectionNone);
        return *d ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Lenovo"); }
    OSString *newProductString() const override { return OSString::withCString("NT36536 Touch Screen"); }
    OSString *newSerialNumberString() const override { return OSString::withCString("EldenTouchScreen"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kScreenVendorId, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kScreenProductId, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(kScreenLocationId, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(kPageDigitizer, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(kUsageTouchScreen, 32); }
};
OSDefineMetaClassAndStructors(ErhaiTouchScreenHID, IOHIDDevice)

// Hardware-grade virtual USB HID Boot Keyboard + Consumer Control (Report IDs 3 & 4).
// Paired with EldenKbdCtrlHID (UsagePage 0xFF00 Feature ID 7) so non-root EldenKeyboard.app
// injects 6KRO keys & media keys with zero TCC prompts and full Secure Input / password support.
class EldenVirtualKbdHID : public IOHIDDevice {
    OSDeclareDefaultStructors(EldenVirtualKbdHID)
    IOLock *lock = nullptr;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *tapTimer = nullptr;
    IOTimerEventSource *wdogTimer = nullptr;
    IOBufferMemoryDescriptor *kbdBuf = nullptr;
    IOBufferMemoryDescriptor *conBuf = nullptr;
    erhaitouch::vkbd::WatchdogState wdog{};
    volatile uint32_t stopping = 0;
    bool tapPending = false;
    bool conTapPending = false;
    uint32_t injectCount = 0;
    uint32_t errorCount = 0;

    static uint64_t nowMs() {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000000ULL;
    }

    void emitKbdLocked(uint8_t mods, const uint8_t keys[erhaitouch::vkbd::kMaxKeys]) {
        if (!kbdBuf || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) return;
        uint8_t raw[erhaitouch::vkbd::kKbdReportLen]{};
        erhaitouch::vkbd::buildBootKbdReport(mods, keys, raw);
        memcpy(kbdBuf->getBytesNoCopy(), raw, sizeof(raw));
        handleReport(kbdBuf);
    }

    void emitConsumerLocked(uint16_t usage) {
        if (!conBuf || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) return;
        uint8_t raw[erhaitouch::vkbd::kConsumerReportLen]{};
        erhaitouch::vkbd::buildConsumerReport(usage, raw);
        memcpy(conBuf->getBytesNoCopy(), raw, sizeof(raw));
        handleReport(conBuf);
    }

    static void onTapTimer(OSObject *owner, IOTimerEventSource *) {
        auto *self = OSDynamicCast(EldenVirtualKbdHID, owner);
        if (!self || !self->lock) return;
        IOLockLock(self->lock);
        if (!__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE)) {
            if (self->tapPending) {
                self->tapPending = false;
                // Restore held 6KRO state (or all-zero if nothing held)
                self->emitKbdLocked(self->wdog.activeMods, self->wdog.activeKeys);
            }
            if (self->conTapPending) {
                self->conTapPending = false;
                self->emitConsumerLocked(0u);
            }
        }
        IOLockUnlock(self->lock);
    }

    static void onWatchdogTimer(OSObject *owner, IOTimerEventSource *timer) {
        auto *self = OSDynamicCast(EldenVirtualKbdHID, owner);
        if (!self || !self->lock) return;
        bool expired = false;
        uint32_t releases = 0;
        IOLockLock(self->lock);
        if (!__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE)) {
            if (erhaitouch::vkbd::watchdogExpired(self->wdog, nowMs())) {
                expired = true;
                releases = self->wdog.watchdogReleases;
                self->tapPending = false;
                self->conTapPending = false;
                const uint8_t zero[erhaitouch::vkbd::kMaxKeys]{};
                self->emitKbdLocked(0u, zero);
                self->emitConsumerLocked(0u);
            } else if (self->wdog.hasActiveInput && timer) {
                timer->setTimeoutMS(500u);
            }
        }
        IOLockUnlock(self->lock);
        if (expired) {
            self->setProperty("EldenKbdWatchdogReleases", static_cast<unsigned long long>(releases), 32);
            IOLog("EldenVirtualKbd: watchdog released stuck keys (releases=%u)\n", releases);
        }
    }

public:
    using IOHIDDevice::setReport;

    bool start(IOService *provider) override {
        if (!IOHIDDevice::start(provider)) return false;
        lock = IOLockAlloc();
        kbdBuf = IOBufferMemoryDescriptor::withCapacity(erhaitouch::vkbd::kKbdReportLen, kIODirectionNone);
        conBuf = IOBufferMemoryDescriptor::withCapacity(erhaitouch::vkbd::kConsumerReportLen, kIODirectionNone);
        if (kbdBuf) kbdBuf->setLength(erhaitouch::vkbd::kKbdReportLen);
        if (conBuf) conBuf->setLength(erhaitouch::vkbd::kConsumerReportLen);
        loop = IOWorkLoop::workLoop();
        tapTimer = IOTimerEventSource::timerEventSource(this, &EldenVirtualKbdHID::onTapTimer);
        wdogTimer = IOTimerEventSource::timerEventSource(this, &EldenVirtualKbdHID::onWatchdogTimer);
        if (!lock || !kbdBuf || !conBuf || !loop || !tapTimer || !wdogTimer ||
            loop->addEventSource(tapTimer) != kIOReturnSuccess ||
            loop->addEventSource(wdogTimer) != kIOReturnSuccess) {
            stop(provider);
            return false;
        }
        erhaitouch::vkbd::watchdogInit(wdog);
        setProperty("Built-In", true);
        setProperty("CountryCode", 0ULL, 32);
        setProperty("KeyboardLanguage", "ANSI");
        setProperty("EldenVirtualKbdReady", true);
        setProperty("EldenKbdInjectCount", 0ULL, 32);
        setProperty("EldenKbdWatchdogReleases", 0ULL, 32);
        return true;
    }

    void stop(IOService *provider) override {
        __atomic_store_n(&stopping, 1u, __ATOMIC_RELEASE);
        if (tapTimer) {
            tapTimer->cancelTimeout();
            if (loop) loop->removeEventSource(tapTimer);
        }
        if (wdogTimer) {
            wdogTimer->cancelTimeout();
            if (loop) loop->removeEventSource(wdogTimer);
        }
        OSSafeReleaseNULL(tapTimer);
        OSSafeReleaseNULL(wdogTimer);
        OSSafeReleaseNULL(loop);
        OSSafeReleaseNULL(kbdBuf);
        OSSafeReleaseNULL(conBuf);
        if (lock) { IOLockFree(lock); lock = nullptr; }
        IOHIDDevice::stop(provider);
    }

    IOReturn applyInjectPacket(const erhaitouch::vkbd::DecodedPacket &dec) {
        if (!lock || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) return kIOReturnOffline;
        uint32_t cnt = 0;
        IOLockLock(lock);
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
            IOLockUnlock(lock);
            return kIOReturnOffline;
        }
        cnt = ++injectCount;
        switch (dec.op) {
            case erhaitouch::vkbd::kOpSetKeyState: {
                tapPending = false;
                erhaitouch::vkbd::watchdogUpdate(wdog, dec.mods, dec.keys, nowMs());
                emitKbdLocked(wdog.activeMods, wdog.activeKeys);
                if (wdogTimer) {
                    if (wdog.hasActiveInput) wdogTimer->setTimeoutMS(500u);
                    else wdogTimer->cancelTimeout();
                }
                break;
            }
            case erhaitouch::vkbd::kOpConsumerTap: {
                conTapPending = true;
                emitConsumerLocked(dec.consumerUsage);
                if (tapTimer) tapTimer->setTimeoutMS(erhaitouch::vkbd::kTapReleaseMs);
                break;
            }
            case erhaitouch::vkbd::kOpClearAll: {
                tapPending = false;
                conTapPending = false;
                erhaitouch::vkbd::watchdogClear(wdog);
                if (tapTimer) tapTimer->cancelTimeout();
                if (wdogTimer) wdogTimer->cancelTimeout();
                const uint8_t zero[erhaitouch::vkbd::kMaxKeys]{};
                emitKbdLocked(0u, zero);
                emitConsumerLocked(0u);
                break;
            }
            case erhaitouch::vkbd::kOpKeyTap: {
                uint8_t tapKeys[erhaitouch::vkbd::kMaxKeys]{};
                tapKeys[0] = dec.keys[0];
                tapPending = true;
                emitKbdLocked(dec.mods, tapKeys);
                if (tapTimer) tapTimer->setTimeoutMS(erhaitouch::vkbd::kTapReleaseMs);
                break;
            }
        }
        IOLockUnlock(lock);
        if ((cnt & 15u) == 1u) {
            setProperty("EldenKbdInjectCount", static_cast<unsigned long long>(cnt), 32);
        }
        return kIOReturnSuccess;
    }

    void noteError() {
        if (!lock) return;
        IOLockLock(lock);
        const uint32_t e = ++errorCount;
        IOLockUnlock(lock);
        if (e <= 16u || (e & 63u) == 0u) {
            setProperty("EldenKbdInjectErrors", static_cast<unsigned long long>(e), 32);
        }
    }

    void snapshotPacket(uint8_t out[erhaitouch::vkbd::kInjectReportLen]) {
        uint8_t mods = 0;
        uint8_t keys[erhaitouch::vkbd::kMaxKeys]{};
        if (lock) {
            IOLockLock(lock);
            mods = wdog.activeMods;
            memcpy(keys, wdog.activeKeys, sizeof(keys));
            IOLockUnlock(lock);
        }
        erhaitouch::vkbd::encodeSetKeyState(mods, keys, erhaitouch::vkbd::kMaxKeys, out);
    }

    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (type == kIOHIDReportTypeOutput) return kIOReturnSuccess; // Accept CapsLock/NumLock LED writes
        return IOHIDDevice::setReport(report, type, options);
    }

    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override {
        *d = IOBufferMemoryDescriptor::withBytes(erhaitouch::vkbd::kVirtualKbdDescriptor,
                                                 sizeof(erhaitouch::vkbd::kVirtualKbdDescriptor),
                                                 kIODirectionNone);
        return *d ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    OSString *newTransportString() const override { return OSString::withCString("USB"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Lenovo"); }
    OSString *newProductString() const override { return OSString::withCString("Elden Virtual Keyboard"); }
    OSString *newSerialNumberString() const override { return OSString::withCString("EldenVirtKbd01"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(erhaitouch::vkbd::kVendorId, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(erhaitouch::vkbd::kKbdProductId, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(erhaitouch::vkbd::kKbdLocationId, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0x01u, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x06u, 32); }
};
OSDefineMetaClassAndStructors(EldenVirtualKbdHID, IOHIDDevice)

// Dedicated Vendor-Defined Control HID (UsagePage 0xFF00 / Usage 0x01, Feature Report ID 7).
// Zero TCC / Accessibility restrictions for non-root userland EldenKeyboard.app.
class EldenKbdCtrlHID : public IOHIDDevice {
    OSDeclareDefaultStructors(EldenKbdCtrlHID)
    IOLock *targetLock = nullptr;
    EldenVirtualKbdHID *target = nullptr;
public:
    using IOHIDDevice::getReport;
    using IOHIDDevice::setReport;

    bool start(IOService *provider) override {
        if (!IOHIDDevice::start(provider)) return false;
        targetLock = IOLockAlloc();
        if (!targetLock) { IOHIDDevice::stop(provider); return false; }
        setProperty("Built-In", true);
        setProperty("EldenKbdCtrlReady", true);
        return true;
    }

    void stop(IOService *provider) override {
        setTarget(nullptr);
        if (targetLock) { IOLockFree(targetLock); targetLock = nullptr; }
        IOHIDDevice::stop(provider);
    }

    void setTarget(EldenVirtualKbdHID *kbd) {
        if (!targetLock) { target = kbd; return; }
        IOLockLock(targetLock);
        target = kbd;
        IOLockUnlock(targetLock);
    }

    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (!report || type != kIOHIDReportTypeFeature) return kIOReturnUnsupported;
        const uint8_t id = static_cast<uint8_t>(options & 0xffu);
        if (id != erhaitouch::vkbd::kInjectReportId) return kIOReturnUnsupported;
        uint8_t pkt[erhaitouch::vkbd::kInjectReportLen]{};
        EldenVirtualKbdHID *kbd = nullptr;
        if (targetLock) {
            IOLockLock(targetLock);
            kbd = target;
            if (kbd) kbd->retain();
            IOLockUnlock(targetLock);
        }
        if (kbd) {
            kbd->snapshotPacket(pkt);
            kbd->release();
        } else {
            erhaitouch::vkbd::encodeClearAll(pkt);
        }
        const IOByteCount cap = report->getLength();
        if (cap >= sizeof(pkt)) {
            return report->writeBytes(0, pkt, sizeof(pkt)) == sizeof(pkt) ? kIOReturnSuccess : kIOReturnNoSpace;
        }
        if (cap == sizeof(pkt) - 1u) {
            return report->writeBytes(0, pkt + 1, sizeof(pkt) - 1u) == sizeof(pkt) - 1u ? kIOReturnSuccess : kIOReturnNoSpace;
        }
        return kIOReturnNoSpace;
    }

    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (!report || type != kIOHIDReportTypeFeature) return kIOReturnUnsupported;
        const uint8_t id = static_cast<uint8_t>(options & 0xffu);
        if (id != erhaitouch::vkbd::kInjectReportId) return kIOReturnUnsupported;

        uint8_t pkt[erhaitouch::vkbd::kInjectReportLen]{};
        const IOByteCount len = report->getLength();
        if (len >= sizeof(pkt)) {
            if (report->readBytes(0, pkt, sizeof(pkt)) != sizeof(pkt)) return kIOReturnBadArgument;
        } else if (len == sizeof(pkt) - 1u) {
            pkt[0] = erhaitouch::vkbd::kInjectReportId;
            if (report->readBytes(0, pkt + 1, sizeof(pkt) - 1u) != sizeof(pkt) - 1u) return kIOReturnBadArgument;
        } else {
            return kIOReturnBadArgument;
        }

        erhaitouch::vkbd::DecodedPacket dec{};
        EldenVirtualKbdHID *kbd = nullptr;
        if (targetLock) {
            IOLockLock(targetLock);
            kbd = target;
            if (kbd) kbd->retain();
            IOLockUnlock(targetLock);
        }
        if (!kbd) return kIOReturnOffline;
        if (!erhaitouch::vkbd::decodeInjectReport(pkt, dec)) {
            kbd->noteError();
            kbd->release();
            return kIOReturnBadArgument;
        }
        const IOReturn rc = kbd->applyInjectPacket(dec);
        kbd->release();
        return rc;
    }

    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override {
        *d = IOBufferMemoryDescriptor::withBytes(erhaitouch::vkbd::kCtrlDescriptor,
                                                 sizeof(erhaitouch::vkbd::kCtrlDescriptor),
                                                 kIODirectionNone);
        return *d ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Lenovo"); }
    OSString *newProductString() const override { return OSString::withCString("Elden Virtual Keyboard Control"); }
    OSString *newSerialNumberString() const override { return OSString::withCString("EldenVirtKbdCtrl01"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(erhaitouch::vkbd::kVendorId, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(erhaitouch::vkbd::kCtrlProductId, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(erhaitouch::vkbd::kCtrlLocationId, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0xff00u, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x01u, 32); }
};
OSDefineMetaClassAndStructors(EldenKbdCtrlHID, IOHIDDevice)

class ErhaiTouchHID : public IOService {
    OSDeclareDefaultStructors(ErhaiTouchHID)
    Pin bus[4]{}, interrupt{};
    sm8750tlmm::Pin irqPin{};
    IOBufferMemoryDescriptor *firmware = nullptr;
    IONotifier *sleepNotifier = nullptr;
    void *pendingSleepRef = nullptr;
    volatile uint32_t stopping = 0, running = 0;
    volatile uint32_t displayDark = 0, systemAsleep = 0, coldWakeReloadPending = 0;
    bool dpuColdEnabled = false;
    bool configured = false, wide = false, recoveryPending = false;
    uint8_t bootFwVer = 0;
    erhaitouch::TouchWakeMachine wakeState{};
    uint32_t publishedWakes = ~0u, publishedReloads = ~0u, publishedSkips = ~0u;
    bool publishedAsleep = false;
    sm8750display::Follow displayFollow{};
    static void irqThread(void *context, wait_result_t);
    static void displayPowerChanged(void *context, int state);
    static void displayPublished(void *context, IOService *display);
    static IOReturn sleepWakeEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t);
    IOWorkLoop *pollLoop = nullptr;
    IOTimerEventSource *pollTimer = nullptr;
    bool pollAdded = false;
    bool shouldSleep() const {
        return __atomic_load_n(&displayDark, __ATOMIC_ACQUIRE) != 0 ||
               __atomic_load_n(&systemAsleep, __ATOMIC_ACQUIRE) != 0;
    }
    bool irqHwArmed() const { return interrupt.regs && (interrupt.regs[2] & sm8750irq::tlmm::kCfgEnable) != 0; }
    void ackPendingSleep();
    bool checkFirmwareAlive();
    bool reloadCascadeFirmware();
    uint32_t serviceStep();
    void waitWorker(volatile uint32_t *event, uint32_t seen, uint32_t waitMs);
    static void pollTick(OSObject *owner, IOTimerEventSource *timer);
    uint64_t edges = 0;
    uint32_t badChecksums = 0;
    PatRotation rotation{};
    bool contactsDown = false;
    ErhaiStylusHID *pen=nullptr;
    EldenVirtualKbdHID *vkbd = nullptr;
    EldenKbdCtrlHID *vkbdCtrl = nullptr;
    erhaitouch::stylus::NtPen penCodec{};
    uint32_t penWanted=0;
    uint8_t penApplied=0;
    bool penKnown=false;
    uint8_t penReport[10]={1};
    uint32_t penAngle=0;
    IOBufferMemoryDescriptor *screenReportBuf = nullptr, *penReportBuf = nullptr;
    uint64_t halfCycleTicks = 2, fastHalfCycleTicks = 1;
    uint32_t lastReloadMs = 0;
    bool lastReloadFastTx = false;
    uint64_t spiReadCount = 0, spiReadTotalUs = 0;
    uint32_t spiReadMaxUs = 0;
    uint64_t penFrames = 0;
    uint32_t penReleases = 0, penIdFrames = 0, penBadChecksums = 0;
    bool eldenPenEnabled = false;
    erhaitouch::eldenpen::Decoder eldenPenCodec{};
    uint32_t eldenPenRangeDrops = 0;
    uint8_t eldenPenBatteryRaw = 0;

    // Hardware QUPv3_1 GENI SE4 SPI4 (0x00a90000) with automatic GPIO bit-bang fallback (P-NEG-5).
    IOMemoryMap *geniGccMap = nullptr, *geniQupMap = nullptr, *geniSeMap = nullptr;
    volatile uint32_t *geniGcc = nullptr, *geniQup = nullptr, *geniSe = nullptr;
    bool geniRequested = true, geniActive = false, geniFallback = false;
    uint32_t geniFifoDepth = 0, geniClockHz = 0, geniFailCount = 0;
    char geniInfo[128]{};

    // Native multi-touch screen (TouchScreenHid.h, TouchNative.h) and dev-only injection
    // (lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311, 8 ms frame step).
    bool injectEnabled = false;
    uint32_t fixedRotate = 0;
    static constexpr uint32_t injectPeriodMs = 8;
    ErhaiTouchScreenHID *screen = nullptr;
    IOService *eventService = nullptr;
    IONotifier *eventPublished = nullptr;
    IOLock *screenLock = nullptr;
    NativeRouter nativeRouter{};
    volatile uint32_t nativeSent = 0, nativeErrors = 0, nativeDropped = 0;
    const char *volatile nativeDriver = "none";
    volatile int32_t nativeDispInt = -1, nativeBuiltIn = -1, nativeCollection = -1, nativeUuidOnService = -1;
    volatile uint32_t nativePage = 0, nativeUsage = 0;
    erhaitouch::DisplayUuidLatch nativeUuidLatch{};

    // Dev-only touch frame injection (allocated dynamically when erhai-touch-inject=1).
    IOLock *injectLock = nullptr;
    InjectScript *injectNext = nullptr, *injectPlay = nullptr;
    volatile uint32_t injectPending = 0;
    uint32_t injectPlayed = 0, injectRefused = 0;
    char injectStatus[160] = "none";

    bool applyPenScan(){return applyPenScan(uint8_t(__atomic_load_n(&penWanted,__ATOMIC_ACQUIRE)));}
    bool applyPenScan(uint8_t wanted){
        if(!penKnown)__atomic_store_n(&penApplied,erhaitouch::stylus::kPenTypeOff,__ATOMIC_RELAXED);
        const uint8_t current=__atomic_load_n(&penApplied,__ATOMIC_RELAXED);
        if(current && current!=wanted)releasePen();
        // Stock nvt_enable_pen_mode sends the target 0x7f sub-command directly in one transaction.
        const bool ok=erhaitouch::stylus::scanModeCommand(wanted,
            [&](uint16_t command){word(0x130950,command,2);},
            [&](){uint8_t value;read(0x130950,&value,1);return value;},
            [](unsigned ms){IOSleep(ms);});
        penKnown=true;
        const uint8_t applied=ok?wanted:current;
        if(ok)__atomic_store_n(&penApplied,applied,__ATOMIC_RELAXED);
        setProperty("ErhaiPenType",uint64_t(applied),32);
        setProperty("ErhaiPenScanError",!ok);
        if(!applied)releasePen();
        return ok;
    }
    bool releasePen(){
        if(!penReport[1] && !penReport[6] && !penReport[7] && !penReport[8] && !penReport[9])return false;
        penReport[1]=0;penReport[6]=penReport[7]=penReport[8]=penReport[9]=0;
        sendPen();
        return true;
    }
    void sendPen(){
        if(!pen)return;
        if(penReport[1]){sm8750_cpu_input_boost();sm8750_gpu_input_boost();}
        if(penReportBuf){
            memcpy(penReportBuf->getBytesNoCopy(),penReport,sizeof(penReport));
            pen->handleReport(penReportBuf);
            return;
        }
        auto *data=IOBufferMemoryDescriptor::withBytes(penReport,sizeof(penReport),kIODirectionNone);
        if(data){pen->handleReport(data);data->release();}
    }
    static bool eventServicePublished(void *target, void *, IOService *service, IONotifier *);
    bool publishNative();
    void syncNativeScreen();
    void deliverNative(const NativeOut &o);
    void publishNativeProps();
    void processContacts(const InjectPoint *pts, unsigned count);
    void cancelAllTouches();
    void playInject();
    void kickWorker() {
        if (irqPin.ok) sm8750irq::kick(&irqPin.s->gen[irqPin.slot]);
        else if (pollAdded && pollTimer && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
            pollTimer->setTimeoutMS(1);
    }
    IOReturn requestRotation(uint64_t degrees);
    // Mode 0: bound both clock phases independently via inline cntvct_el0 (+1 tick guarantees >= halfCycleNs).
    static inline uint64_t readCntvct() {
        uint64_t v;
        __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(v) :: "memory");
        return v;
    }
    // ARM DDI 0487 B2.3.4 / B2.7.2 / D11.2.2: Device-nGnRnE orders LDR MISO behind STR CLK, and
    // a control dependency on the loaded value followed by ISB orders MRS CNTVCT_EL0 strictly
    // after the load completes without a separate DSB SY.
    static inline uint64_t readCntvctAfter(uint32_t dep) {
        uint64_t v;
        __asm__ volatile(
            "cbz %w1, 1f\n"
            "1:\n"
            "isb\n"
            "mrs %0, cntvct_el0"
            : "=&r"(v)
            : "r"(dep)
            : "memory");
        return v;
    }
    // For edges only the controller samples. Device-nGnRnE writes reach the TLMM in order, and it takes one in 56 ns, more than the
    // 41.7 ns half cycle of 12 MHz, so edges that queue up on the way stay far enough apart; a DSB for each costs 506 ns (both
    // measured on an OPD2413 with cntvct_el0).
    void waitHalfCycleQueued() const {
        const uint64_t start = readCntvct();
        while (readCntvct() - start < halfCycleTicks) {}
    }
    void waitHalfCycle() const {
        __builtin_arm_dsb(0xf);
        waitHalfCycleQueued();
    }
    void waitHalfCycleFastTx() const {
        const uint64_t start = readCntvct();
        while (readCntvct() - start < fastHalfCycleTicks) {}
    }
    void waitHalfCycleAfterLoad(uint32_t dep) const {
        const uint64_t start = readCntvctAfter(dep);
        while (readCntvct() - start < halfCycleTicks) {}
    }
    void waitHalfCycleFastRxLow() const {
        __asm__ volatile("dsb nshst" ::: "memory");
        const uint64_t start = readCntvct();
        while (readCntvct() - start < fastHalfCycleTicks) {}
    }
    struct FastSpiOps {
        ErhaiTouchHID *self;
        mutable uint64_t highStart = 0;
        void setMosi(bool high) const { self->bus[mosi-miso].setRaw(high); }
        void setClk(bool high) const {
            if (high) highStart = readCntvct();
            self->bus[clk-miso].setRaw(high);
        }
        uint32_t readMiso() const { return self->bus[0].regs[1]; }
        void paceLow() const {
            if (self->badChecksums == 0) self->waitHalfCycleFastRxLow();
            else self->waitHalfCycle();
        }
        void paceHigh() const { self->waitHalfCycle(); }
        void paceHighAfterLoad(uint32_t dep) const {
            const uint64_t now = readCntvctAfter(dep);
            if (self->badChecksums == 0 && highStart && (now - highStart >= self->halfCycleTicks)) return;
            while (readCntvct() - now < self->halfCycleTicks) {}
        }
    };
    struct FastSpiTxOps : FastSpiOps {
        void paceLow() const { self->waitHalfCycleQueued(); }
        void paceHigh() const { self->waitHalfCycleQueued(); }
    };
    struct BulkTxSpiOps {
        ErhaiTouchHID *self;
        void setMosi(bool high) const { self->bus[mosi-miso].setRaw(high); }
        void setClk(bool high) const { self->bus[clk-miso].setRaw(high); }
        void paceLow() const { self->waitHalfCycleFastTx(); }
        void paceHigh() const { self->waitHalfCycleFastTx(); }
    };
    void begin() { bus[cs-miso].set(false); IODelay(geniActive ? 1 : 2); }
    void end() { if (!geniActive) waitHalfCycle(); bus[cs-miso].set(true); IODelay(geniActive ? 1 : 2); }

    static uint32_t mmioRd(volatile uint32_t *base, uint32_t off) { return base[off >> 2]; }
    static void mmioWr(volatile uint32_t *base, uint32_t off, uint32_t v) {
        base[off >> 2] = v;
        __builtin_arm_dsb(0xf);
    }
    bool geniVoteGcc(uint32_t bits) {
        if (!geniGcc) return false;
        constexpr uint32_t kTag = 0x54434831u;  // "TCH1"
        bool locked = false;
        for (unsigned i = 0; i < 5000; ++i) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kTag, 0,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                locked = true;
                break;
            }
            IODelay(10);
        }
        const uint32_t cur = mmioRd(geniGcc, erhaitouch::genispi::kGccQup1Vote);
        if ((cur & bits) != bits) mmioWr(geniGcc, erhaitouch::genispi::kGccQup1Vote, cur | bits);
        if (locked) {
            uint32_t expected = kTag;
            __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, 0,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
        return true;
    }
    bool geniWaitCbcr(uint32_t cbcr, bool hwcg) {
        for (unsigned i = 0; i < 2000; ++i) {
            const uint32_t v = mmioRd(geniGcc, cbcr);
            if (!(v & erhaitouch::genispi::kCbcrClkOff) || (hwcg && (v & erhaitouch::genispi::kCbcrHwCtl)))
                return true;
            IODelay(1);
        }
        return false;
    }
    void configureBitbangPins() {
        for (unsigned i = 0; i < 4; ++i) {
            bus[i].configure(i % 2 ? 1 : 2, false);
            bus[i].regs[2] = bus[i].intr & ~0x81u;
        }
        __builtin_arm_dsb(0xf);
        bus[cs-miso].set(true); bus[clk-miso].set(false); bus[mosi-miso].set(false);
        bus[cs-miso].configure(1, true);
        bus[clk-miso].configure(2, true);
        bus[mosi-miso].configure(1, true);
        __builtin_arm_dsb(0xf);
    }
    void configureGeniPins() {
        // Keep GPIO51 (CS) as software GPIO output HIGH; mux GPIO48..50 to qup1_se4 (func=1, pull-down).
        bus[cs-miso].set(true);
        bus[cs-miso].configure(1, true);
        bus[cs-miso].regs[2] = bus[cs-miso].intr & ~0x81u;
        for (unsigned i = 0; i < 3; ++i) {
            bus[i].configureFunc(1u, i == 2 ? 2u : 1u, 1u);
            bus[i].regs[2] = bus[i].intr & ~0x81u;
        }
        __builtin_arm_dsb(0xf);
    }
    void geniPublishMode() {
        const char *mode = geniActive ? "geni-se4-fifo" : (geniFallback ? "bitbang-fallback" : "bitbang");
        setProperty("TouchSpiMode", mode);
        setProperty("TouchSpiClockHz", uint64_t(geniActive ? geniClockHz : 0u), 32);
        if (geniInfo[0]) setProperty("TouchGeniInfo", geniInfo);
    }
    bool geniConfigureHw() {
        using namespace erhaitouch::genispi;
        if (!geniGcc || !geniQup || !geniSe) return false;
        // 1. Vote QUP1 wrapper clocks first
        const uint32_t wrapBits = kVoteMAhb | kVoteSAhb | kVoteCore | kVoteCore2x;
        geniVoteGcc(wrapBits);
        for (unsigned i = 0; i < 4; ++i) {
            if (!geniWaitCbcr(kBranches[i].cbcr, kBranches[i].hwcg)) {
                snprintf(geniInfo, sizeof(geniInfo), "cbcr-timeout:%s", kBranches[i].name);
                return false;
            }
        }
        // 2. Configure or read S4 RCG (0x183dc)
        const uint32_t dfsCmd = mmioRd(geniGcc, kRcgS4 + kRcgDfsCmd);
        const bool dfsOn = (dfsCmd & 1u) != 0u;
        uint32_t levels[kRcgDfsLevels]{};
        unsigned levelCount = 0;
        if (dfsOn) {
            for (unsigned l = 0; l < kRcgDfsLevels; ++l) {
                const uint32_t cfg = mmioRd(geniGcc, kRcgS4 + kRcgDfsPerf + 4u * l);
                const uint32_t m = mmioRd(geniGcc, kRcgS4 + kRcgDfsM + 4u * l);
                const uint32_t n = mmioRd(geniGcc, kRcgS4 + kRcgDfsN + 4u * l);
                levels[l] = decodeDfsLevelHz(cfg, m, n);
            }
            levelCount = kRcgDfsLevels;
        } else {
            const bool gpll0Locked = (mmioRd(geniGcc, kGccGpll0Status) & (1u << 31)) != 0u;
            const uint32_t cfgVal = gpll0Locked ? ((1u << 8) | 11u) : ((0u << 8) | 1u);  // 100 MHz or 19.2 MHz
            mmioWr(geniGcc, kRcgS4 + kRcgM, 0u);
            mmioWr(geniGcc, kRcgS4 + kRcgN, 0u);
            mmioWr(geniGcc, kRcgS4 + kRcgD, 0u);
            mmioWr(geniGcc, kRcgS4 + kRcgCfg, cfgVal);
            mmioWr(geniGcc, kRcgS4 + kRcgCmd, mmioRd(geniGcc, kRcgS4 + kRcgCmd) | kRcgCmdUpdate);
            for (unsigned i = 0; i < 500; ++i) {
                if (!(mmioRd(geniGcc, kRcgS4 + kRcgCmd) & kRcgCmdUpdate)) break;
                IODelay(1);
            }
            levels[0] = gpll0Locked ? 100000000u : 19200000u;
            levelCount = 1u;
        }
        const ClockChoice clk = chooseSpiClock(spiMaxHz, levels, levelCount, dfsOn);
        if (!clk.ok) {
            snprintf(geniInfo, sizeof(geniInfo), "no-clk dfs=%u l0=%u", dfsOn ? 1u : 0u, levels[0]);
            return false;
        }
        // 3. Vote S4 branch clock and wait for CLK_OFF == 0
        geniVoteGcc(kVoteS4);
        if (!geniWaitCbcr(kBranches[4].cbcr, kBranches[4].hwcg)) {
            snprintf(geniInfo, sizeof(geniInfo), "cbcr-timeout:s4");
            return false;
        }
        // 4. Inspect QUP1 & SE4 identity/FIFO availability
        const uint32_t qupVer = mmioRd(geniQup, kQupHwVer);
        const uint32_t fwRev = mmioRd(geniSe, kFwRevision);
        const uint32_t proto = decodeProto(fwRev);
        const uint32_t ifDis = mmioRd(geniSe, kIfDisable);
        const uint32_t hw0 = mmioRd(geniSe, kHwParam0);
        const uint32_t depth = decodeFifoDepth(hw0, qupVer);
        const uint32_t width = decodeFifoWidth(hw0);
        snprintf(geniInfo, sizeof(geniInfo), "ver=%08x fw=%08x proto=%u ifdis=%x fifo=%ux%ub clk=%u/%u(dfs=%u,l=%u)",
                 qupVer, fwRev, proto, ifDis, depth, width, clk.sourceHz, clk.divider, dfsOn ? 1u : 0u, clk.level);
        IOLog("ErhaiTouch: GENI SE4 probe %s\n", geniInfo);
        if (proto != kProtoSpi || (ifDis & kFifoIfDisable) || depth < 8u || width != 32u) {
            return false;
        }
        geniFifoDepth = depth;
        geniClockHz = clk.actualHz;
        // 5. Program GENI SE4 FIFO + SPI Mode 0, 8-bit MSB-first, software CS
        mmioWr(geniSe, kGsiEventEn, 0u);
        mmioWr(geniSe, kMIrqClear, 0xffffffffu);
        mmioWr(geniSe, kSIrqClear, 0xffffffffu);
        mmioWr(geniSe, kDmaTxIrqClr, 0xffffffffu);
        mmioWr(geniSe, kDmaRxIrqClr, 0xffffffffu);
        mmioWr(geniSe, kCgcCtrl, mmioRd(geniSe, kCgcCtrl) | kDefaultCgc);
        mmioWr(geniSe, kDmaGeneralCfg, mmioRd(geniSe, kDmaGeneralCfg) | kDmaCgcOn);
        mmioWr(geniSe, kOutputCtrl, mmioRd(geniSe, kOutputCtrl) | kDefaultOutputCtrl);
        mmioWr(geniSe, kForceDefault, 1u);
        mmioWr(geniSe, kSeIrqEn, 0u);  // polled: keep GIC silent, status latches via M_IRQ_EN
        mmioWr(geniSe, kDmaModeEn, 0u);
        mmioWr(geniSe, kRxWatermark, depth > 3u ? depth - 3u : 1u);
        mmioWr(geniSe, kRxRfrWatermark, depth > 2u ? depth - 2u : 1u);
        mmioWr(geniSe, kMIrqEn, mmioRd(geniSe, kMIrqEn) | kMCommonIrqs | kMCmdDone);
        mmioWr(geniSe, kSIrqEn, 0u);
        mmioWr(geniSe, kTxPack0, kSpiPackCfg0);
        mmioWr(geniSe, kTxPack1, kSpiPackCfg1);
        mmioWr(geniSe, kRxPack0, kSpiPackCfg0);
        mmioWr(geniSe, kRxPack1, kSpiPackCfg1);
        mmioWr(geniSe, kByteGran, kSpiByteGran);
        mmioWr(geniSe, kSpiWordLen, kSpiWordLen8);
        mmioWr(geniSe, kSpiLoopback, 0u);
        mmioWr(geniSe, kSpiDemuxSel, 0u);
        mmioWr(geniSe, kSpiCpha, 0u);
        mmioWr(geniSe, kSpiCpol, 0u);
        mmioWr(geniSe, kSpiDemuxOutInv, 0u);
        mmioWr(geniSe, kSpiTransCfg, 0u);
        mmioWr(geniSe, kSpiPrePostDly, 0u);
        mmioWr(geniSe, kSpiDelayCnt, 0u);
        mmioWr(geniSe, kClkSel, clk.level & 7u);
        mmioWr(geniSe, kSerMClkCfg, clk.serClkCfg);
        return true;
    }
    bool geniInit() {
        using namespace erhaitouch::genispi;
        auto mapReg = [](uint64_t phys, uint64_t len, IOMemoryMap *&map, volatile uint32_t *&va) -> bool {
            if (map && va) return true;
            auto *mem = IODeviceMemory::withRange(phys, len);
            map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
            OSSafeReleaseNULL(mem);
            if (!map) return false;
            va = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
            return true;
        };
        if (!mapReg(kGccBase, kGccBytes, geniGccMap, geniGcc) ||
            !mapReg(kQup1Base, kQup1Bytes, geniQupMap, geniQup) ||
            !mapReg(kSe4Base, kSe4Bytes, geniSeMap, geniSe)) {
            snprintf(geniInfo, sizeof(geniInfo), "mmio-map-failed");
            return false;
        }
        return geniConfigureHw();
    }
    bool geniXfer(const uint8_t *txPrefix, unsigned txPrefixLen,
                  const uint8_t *txData, unsigned txDataLen,
                  uint8_t *rxOut, unsigned rxSkip, unsigned rxWant) {
        const bool ok = erhaitouch::genispi::fifoTransfer(
            [&](uint32_t off) { return mmioRd(geniSe, off); },
            [&](uint32_t off, uint32_t v) { mmioWr(geniSe, off, v); },
            []() { return nowUs(); },
            [](uint32_t us) { IODelay(us); },
            geniFifoDepth, txPrefix, txPrefixLen, txData, txDataLen, rxOut, rxSkip, rxWant);
        if (!ok) ++geniFailCount;
        return ok;
    }

    // Physical input samples during the trim address byte, including idle CS.
    // Each bit corresponds to MISO, MOSI, CLK or CS in ascending pin order.
    unsigned seenHigh = 0, seenLow = 0, mismatched = 0;
    void sampleBus(unsigned expectedOutputs) {
        unsigned levels = 0;
        for (unsigned n = 0; n < 4; ++n) levels |= (bus[n].regs[1] & 1u) << n;
        seenHigh |= levels;
        seenLow |= ~levels & 0xf;
        mismatched |= (levels ^ expectedOutputs) & 0xe;
    }
    template<bool trace = false> uint8_t byte(uint8_t tx) {
        uint8_t rx = 0;
        for (unsigned i = 0; i < 8; ++i) {
            bus[mosi-miso].setRaw((tx & 0x80) != 0);
            waitHalfCycle();
            if (trace) sampleBus((tx & 0x80) ? 2 : 0);
            bus[clk-miso].setRaw(true);
            waitHalfCycle();
            if (trace) sampleBus((tx & 0x80) ? 6 : 4);
            rx = (rx << 1) | (bus[0].regs[1] & 1);
            bus[clk-miso].setRaw(false);
            tx <<= 1;
        }
        return rx;
    }
    void selectPage(uint32_t address) {
        if (geniActive) {
            const uint8_t p[3] = {0xffu, uint8_t(address >> 15), uint8_t(address >> 7)};
            begin();
            geniXfer(p, 3u, nullptr, 0u, nullptr, 0u, 0u);
            end();
            return;
        }
        begin();
        FastSpiTxOps ops{{this}};
        bool mosiHigh = true;
        bus[mosi-miso].setRaw(true);
        spiWriteByte(ops, 0xff, mosiHigh);
        spiWriteByte(ops, uint8_t(address >> 15), mosiHigh);
        spiWriteByte(ops, uint8_t(address >> 7), mosiHigh);
        end();
    }
    void write(uint32_t addr, const uint8_t *data, unsigned size) {
        selectPage(addr);
        if (geniActive) {
            const uint8_t hdr = uint8_t(0x80u | (addr & 0x7fu));
            begin();
            geniXfer(&hdr, 1u, data, size, nullptr, 0u, 0u);
            end();
            return;
        }
        begin();
        FastSpiTxOps ops{{this}};
        bool mosiHigh = true;
        bus[mosi-miso].setRaw(true);
        spiWriteByte(ops, uint8_t(0x80u | (addr & 0x7fu)), mosiHigh);
        for (unsigned n = 0; n < size; ++n) spiWriteByte(ops, data[n], mosiHigh);
        end();
    }
    void writeFast(uint32_t addr, const uint8_t *data, unsigned size) {
        if (geniActive) {
            write(addr, data, size);
            return;
        }
        selectPage(addr);
        begin();
        BulkTxSpiOps ops{this};
        bool mosiHigh = true;
        bus[mosi-miso].setRaw(true);
        spiWriteByte(ops, uint8_t(0x80u | (addr & 0x7fu)), mosiHigh);
        for (unsigned n = 0; n < size; ++n) spiWriteByte(ops, data[n], mosiHigh);
        end();
    }
    void word(uint32_t addr, uint32_t value, unsigned size = 1) {
        uint8_t data[4];
        for (unsigned i = 0; i < size; ++i) data[i] = value >> (8*i);
        write(addr, data, size);
    }
    void read(uint32_t addr, uint8_t *data, unsigned size) {
        selectPage(addr);
        if (geniActive) {
            const uint8_t hdr[2] = {uint8_t(addr & 0x7fu), 0u};
            begin();
            geniXfer(hdr, 2u, nullptr, 0u, data, 2u, size);
            end();
            return;
        }
        begin();
        FastSpiOps ops{this};
        bool mosiHigh = false;
        bus[mosi-miso].setRaw(false);
        spiWriteByte(ops, uint8_t(addr & 0x7fu), mosiHigh);
        spiWriteByte(ops, 0u, mosiHigh);
        waitHalfCycle();
        for (unsigned n = 0; n < size; ++n) data[n] = spiReadByte(ops);
        end();
    }
    static bool readFailed(const char *stage, const uint8_t *data, size_t length) {
        char hex[3*38 + 1]{};
        size_t used = 0;
        for (size_t n = 0; n < length && used + 3 < sizeof(hex); ++n)
            used += snprintf(hex + used, sizeof(hex) - used, "%02x ", data[n]);
        IOLog("ErhaiTouch: %s failed, raw RX %s\n", stage, hex);
        return false;
    }
    void dumpPins() const {
        constexpr const char *names[] = {"MISO","MOSI","CLK","CS"};
        for (unsigned n = 0; n < 4; ++n) bus[n].log(miso + n, names[n]);
        interrupt.log(irq, "IRQ");
        Pin reset{};
        reset.open(panelReset, true);
        reset.log(panelReset, "panel RESET_N");
        OSSafeReleaseNULL(reset.map);
    }
    bool download(const uint8_t *image);
    bool report();
    void releaseBus();

public:
    void nativeStatus(char *out, size_t size);
    void injectStatusLine(char *out, size_t size);
    int injectWrite(const char *text, unsigned len);
    IOReturn setProperties(OSObject *properties) override;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2,
                                  void *p3, void *p4) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};
OSDefineMetaClassAndStructors(ErhaiTouchHID, IOService)

namespace {
ErhaiTouchHID *volatile gTouch = nullptr;
struct sysctl_oid gOidTouchNative{}, gOidTouchInject{};
bool gRegisteredNative = false, gRegisteredInject = false;

int sysctlTouchNative(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    ErhaiTouchHID *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
    if (!t) return ENOENT;
    char line[768];
    t->nativeStatus(line, sizeof(line));
    return SYSCTL_OUT(req, line, strlen(line) + 1);
}

int sysctlTouchInject(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    ErhaiTouchHID *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
    if (!t) return ENOENT;
    char line[320];
    t->injectStatusLine(line, sizeof(line));
    int e = SYSCTL_OUT(req, line, strlen(line) + 1);
    if (e || !req->newptr) return e;
    const size_t len = req->newlen;
    if (!len || len >= kInjectMaxText) return EINVAL;
    char *text = static_cast<char *>(IOMallocZeroData(kInjectMaxText));
    if (!text) return ENOMEM;
    e = SYSCTL_IN(req, text, len);
    if (!e) e = t->injectWrite(text, unsigned(len));
    IOFreeData(text, kInjectMaxText);
    return e;
}

void registerOid(struct sysctl_oid &oid, const char *name, int kind,
                 int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *), const char *descr) {
    oid = {};
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = kind;
    oid.oid_name = name;
    oid.oid_handler = handler;
    oid.oid_fmt = "A";
    oid.oid_descr = descr;
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
}

void registerTouchSysctls(ErhaiTouchHID *t, bool inject) {
    __atomic_store_n(&gTouch, t, __ATOMIC_RELEASE);
    if (!gRegisteredNative) {
        registerOid(gOidTouchNative, "erhai_touch_native",
                    int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchNative,
                    "ErhaiTouch native touch screen status");
        gRegisteredNative = true;
    }
    if (inject && !gRegisteredInject) {
        registerOid(gOidTouchInject, "erhai_touch_inject",
                    int(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchInject,
                    "DEV ONLY (erhai-touch-inject=1): root writes a keyframe touch script");
        gRegisteredInject = true;
    }
}

void unregisterTouchSysctls() {
    __atomic_store_n(&gTouch, nullptr, __ATOMIC_RELEASE);
    if (gRegisteredInject) { sysctl_unregister_oid(&gOidTouchInject); gRegisteredInject = false; }
    if (gRegisteredNative) { sysctl_unregister_oid(&gOidTouchNative); gRegisteredNative = false; }
}
}  // namespace

void ErhaiTouchHID::publishNativeProps() {
    char uuid[40]{};
    bool published = false;
    if (screenLock) {
        IOLockLock(screenLock);
        strlcpy(uuid, nativeUuidLatch.uuid, sizeof(uuid));
        published = screen != nullptr;
        IOLockUnlock(screenLock);
    }
    setProperty("ErhaiTouchNativePublished", published);
    setProperty("ErhaiTouchNativeDriver", nativeDriver);
    setProperty("ErhaiTouchNativeDisplayUUID", uuid[0] ? uuid : "none");
    setProperty("ErhaiTouchNativeUUIDOnService", uint64_t(nativeUuidOnService >= 0 ? nativeUuidOnService : 0), 32);
    setProperty("ErhaiTouchNativeDisplayIntegrated", nativeDispInt == 1);
    setProperty("ErhaiTouchNativeBuiltIn", nativeBuiltIn == 1);
    setProperty("ErhaiTouchNativeCollectionDispatch", nativeCollection == 1);
    setProperty("ErhaiTouchNativeReports", uint64_t(nativeRouter.reports), 64);
    setProperty("ErhaiTouchNativeSent", uint64_t(__atomic_load_n(&nativeSent, __ATOMIC_RELAXED)), 64);
    setProperty("ErhaiTouchNativeErrors", uint64_t(__atomic_load_n(&nativeErrors, __ATOMIC_RELAXED)), 64);
    setProperty("ErhaiTouchNativeDowns", uint64_t(nativeRouter.downs), 64);
    setProperty("ErhaiTouchNativeUps", uint64_t(nativeRouter.ups), 64);
    setProperty("ErhaiTouchNativeCancels", uint64_t(nativeRouter.cancels), 64);
    setProperty("ErhaiTouchNativePalms", uint64_t(nativeRouter.palms), 64);
    setProperty("ErhaiTouchNativeMaxFingers", uint64_t(nativeRouter.maxFingers), 64);
    setProperty("ErhaiTouchFixedRotate", uint64_t(fixedRotate), 32);
    setProperty("ErhaiTouchInjectEnabled", injectEnabled);
    if (injectEnabled) {
        setProperty("ErhaiTouchInjectPlayed", uint64_t(injectPlayed), 64);
        setProperty("ErhaiTouchInjectRefused", uint64_t(injectRefused), 64);
        setProperty("ErhaiTouchInjectStatus", injectStatus);
    }
}

bool ErhaiTouchHID::eventServicePublished(void *target, void *, IOService *service, IONotifier *) {
    auto *self = static_cast<ErhaiTouchHID *>(target);
    for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider()) {
        if (OSDynamicCast(ErhaiTouchScreenHID, provider)) {
            auto flag = [service](const char *key) {
                const OSObject *o = service->getProperty(key);
                return o == kOSBooleanTrue ? 1 : o == kOSBooleanFalse ? 0 : -1;
            };
            self->nativeDriver = service->getMetaClass()->getClassName();
            self->nativeDispInt = flag("DisplayIntegrated");
            self->nativeBuiltIn = flag("Built-In");
            const OSDictionary *dig = OSDynamicCast(OSDictionary, service->getProperty("Digitizer"));
            const OSObject *cd = dig ? dig->getObject("collectionDispatch") : nullptr;
            self->nativeCollection = cd == kOSBooleanTrue ? 1 : cd == kOSBooleanFalse ? 0 : -1;
            const OSNumber *pg = OSDynamicCast(OSNumber, service->getProperty("PrimaryUsagePage"));
            const OSNumber *us = OSDynamicCast(OSNumber, service->getProperty("PrimaryUsage"));
            self->nativePage = pg ? pg->unsigned32BitValue() : 0;
            self->nativeUsage = us ? us->unsigned32BitValue() : 0;
            if (self->screenLock) {
                service->retain();
                IOLockLock(self->screenLock);
                IOService *prevEvent = self->eventService;
                self->eventService = service;
                IOLockUnlock(self->screenLock);
                OSSafeReleaseNULL(prevEvent);
            }
            // Attach displayUUID to the event service in first-publish, before WindowServer/BackBoard reads it.
            const char *loggedUuid = "none";
            if (OSString *uuid = OSDynamicCast(OSString, provider->getProperty("displayUUID"))) {
                service->setProperty("displayUUID", uuid);
                if (OSDynamicCast(OSString, service->getProperty("displayUUID"))) {
                    self->nativeUuidOnService = 1;
                    loggedUuid = uuid->getCStringNoCopy();
                } else {
                    self->nativeUuidOnService = 0;
                }
            } else {
                self->nativeUuidOnService = 0;
            }
            self->publishNativeProps();
            IOLog("ErhaiTouch: native event service %s: DisplayIntegrated=%d Built-In=%d collectionDispatch=%d "
                  "usage=%#x/%#x displayUUID=%s\n",
                  self->nativeDriver, self->nativeDispInt, self->nativeBuiltIn, self->nativeCollection,
                  self->nativePage, self->nativeUsage, loggedUuid);
            break;
        }
    }
    return true;
}

bool ErhaiTouchHID::publishNative() {
    char uuid[40]{};
    nativeUuidLatch.copyUuid(screenLock, uuid, sizeof(uuid));

    auto *s = new ErhaiTouchScreenHID;
    if (!s || !s->init()) {
        OSSafeReleaseNULL(s);
        IOLog("ErhaiTouch: native screen init failed\n");
        return false;
    }
    s->rotated90 = (fixedRotate == 90);
    s->setProperty("Built-In", true);
    s->setProperty("DisplayIntegrated", true);
    s->setProperty("DigitizerCollectionDispatch", true);
    if (uuid[0]) s->setProperty("displayUUID", uuid);
    if (!s->attach(this)) {
        OSSafeReleaseNULL(s);
        IOLog("ErhaiTouch: native screen attach failed\n");
        return false;
    }
    if (!s->start(this)) {
        s->detach(this);
        OSSafeReleaseNULL(s);
        IOLog("ErhaiTouch: native screen start failed\n");
        return false;
    }
    s->registerService();
    nativeReset(nativeRouter);
    IOLockLock(screenLock);
    screen = s;
    IOLockUnlock(screenLock);
    publishNativeProps();
    IOLog("ErhaiTouch: native touch screen published (%u-byte descriptor, displayUUID=%s)\n",
          kScreenDescriptor.length, uuid[0] ? uuid : "none");
    return true;
}

void ErhaiTouchHID::displayPublished(void *context, IOService *display) {
    auto *self = static_cast<ErhaiTouchHID *>(context);
    if (!self || __atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE)) return;
    if (self->nativeUuidLatch.record(display, self->screenLock, &self->screen)) {
        self->kickWorker();
    }
}

void ErhaiTouchHID::syncNativeScreen() {
    char uuid[40]{};
    if (!nativeUuidLatch.takePending(screenLock, uuid, sizeof(uuid))) return;
    ErhaiTouchScreenHID *existing = nullptr;
    IOService *ev = nullptr;
    IOLockLock(screenLock);
    existing = screen;
    if (existing) existing->retain();
    ev = eventService;
    if (ev) ev->retain();
    IOLockUnlock(screenLock);
    if (!existing) {
        OSSafeReleaseNULL(ev);
        publishNative();
        return;
    }
    const int uuidState = erhaitouch::updateScreenDisplayUuid(existing, ev, uuid);
    if (uuidState >= 0) nativeUuidOnService = uuidState;
    OSSafeReleaseNULL(ev);
    OSSafeReleaseNULL(existing);
    publishNativeProps();
    IOLog("ErhaiTouch: native touch screen displayUUID updated (%s)\n", uuid);
}

void ErhaiTouchHID::nativeStatus(char *out, size_t size) {
    char uuid[40]{};
    bool published = false;
    if (screenLock) {
        IOLockLock(screenLock);
        strlcpy(uuid, nativeUuidLatch.uuid, sizeof(uuid));
        published = screen != nullptr;
        IOLockUnlock(screenLock);
    }
    snprintf(out, size,
             "published=%u driver=%s dispint=%d builtin=%d collection=%d usage=%#x/%#x "
             "uuid=%s uuidservice=%d reports=%u sent=%u errors=%u dropped=%u "
             "downs=%u ups=%u cancels=%u palms=%u full=%u maxfingers=%u "
             "phase=%u wakes=%u reloads=%u skips=%u drained=%u "
             "irqlive=%u irqarmed=%u irqlatched=%u gpiolvl=%u intrcfg=%#x edges=%llu badcsum=%u "
             "pentype=%u penframes=%llu penrel=%u penf0=%u penbad=%u",
             published ? 1u : 0u, nativeDriver, nativeDispInt, nativeBuiltIn, nativeCollection,
             nativePage, nativeUsage, uuid[0] ? uuid : "none", nativeUuidOnService,
             nativeRouter.reports,
             __atomic_load_n(&nativeSent, __ATOMIC_RELAXED), __atomic_load_n(&nativeErrors, __ATOMIC_RELAXED),
             __atomic_load_n(&nativeDropped, __ATOMIC_RELAXED), nativeRouter.downs, nativeRouter.ups,
             nativeRouter.cancels, nativeRouter.palms, nativeRouter.full, nativeRouter.maxFingers,
             unsigned(wakeState.phase), wakeState.wakes, wakeState.reloads,
             wakeState.aliveSkips, wakeState.drainedFrames,
             irqPin.live() ? 1u : 0u, irqHwArmed() ? 1u : 0u,
             (irqPin.ok && irqPin.latched()) ? 1u : 0u,
             interrupt.regs ? (interrupt.regs[1] & 1u) : 0u,
             interrupt.regs ? interrupt.regs[2] : 0u,
             (unsigned long long)edges, badChecksums,
             unsigned(__atomic_load_n(&penApplied, __ATOMIC_RELAXED)),
             (unsigned long long)__atomic_load_n(&penFrames, __ATOMIC_RELAXED),
             __atomic_load_n(&penReleases, __ATOMIC_RELAXED),
             __atomic_load_n(&penIdFrames, __ATOMIC_RELAXED),
             __atomic_load_n(&penBadChecksums, __ATOMIC_RELAXED));
}

void ErhaiTouchHID::injectStatusLine(char *out, size_t size) {
    snprintf(out, size, "inject=%u period_ms=%u played=%u refused=%u last=\"%s\"",
             injectEnabled ? 1u : 0u, injectPeriodMs, injectPlayed, injectRefused, injectStatus);
}

int ErhaiTouchHID::injectWrite(const char *text, unsigned len) {
    if (!injectEnabled || !injectLock || !injectNext || !irqPin.ok) return ENOTSUP;
    IOLockLock(injectLock);
    const unsigned err = injectParse(text, len, erhaitouchboard::panel_width, erhaitouchboard::panel_height, *injectNext);
    if (!err) __atomic_store_n(&injectPending, 1u, __ATOMIC_RELEASE);
    const unsigned segments = injectNext->count, ms = injectNext->totalMs;
    IOLockUnlock(injectLock);
    if (err) {
        snprintf(injectStatus, sizeof(injectStatus), "parse error at char %u", err);
        return EINVAL;
    }
    IOLog("ErhaiTouch: inject queued %u segments (%u ms)\n", segments, ms);
    kickWorker();
    return 0;
}

void ErhaiTouchHID::deliverNative(const NativeOut &o) {
    for (unsigned i = 0; i < o.count; ++i) {
        IOBufferMemoryDescriptor *owned = nullptr;
        IOBufferMemoryDescriptor *report = screenReportBuf;
        if (report) {
            memcpy(report->getBytesNoCopy(), o.report[i], kScreenReportBytes);
        } else {
            report = owned = IOBufferMemoryDescriptor::withBytes(o.report[i], kScreenReportBytes, kIODirectionNone);
        }
        ErhaiTouchScreenHID *target = nullptr;
        if (screenLock) {
            IOLockLock(screenLock);
            target = screen;
            if (target) target->retain();
            IOLockUnlock(screenLock);
        }
        const IOReturn rc = !report ? kIOReturnNoMemory : target ? target->handleReport(report) : kIOReturnOffline;
        if (target) target->release();
        OSSafeReleaseNULL(owned);
        if (rc == kIOReturnOffline) {
            __atomic_add_fetch(&nativeDropped, 1u, __ATOMIC_RELAXED);
            continue;
        }
        __atomic_add_fetch(&nativeSent, 1u, __ATOMIC_RELAXED);
        if (rc != kIOReturnSuccess && __atomic_add_fetch(&nativeErrors, 1u, __ATOMIC_RELAXED) <= 5)
            IOLog("ErhaiTouch: native handleReport %#x\n", rc);
    }
    if (o.noteCount) publishNativeProps();
}

void ErhaiTouchHID::cancelAllTouches() {
    contactsDown = false;
    if (!screen) return;
    NativeOut no;
    nativeCancel(nativeRouter, no);
    deliverNative(no);
}

void ErhaiTouchHID::processContacts(const InjectPoint *pts, unsigned count) {
    unsigned mask = 0;
    NativeContact nc[10];
    unsigned outCount = 0;
    const bool rot90 = (fixedRotate == 90);
    for (unsigned i = 0; i < count && outCount < 10; ++i) {
        const unsigned id = pts[i].id;
        if (!id || id > 10 || (mask & (1u << (id - 1)))) continue;
        mask |= 1u << (id - 1);
        int32_t rx = pts[i].px, ry = pts[i].py;
        if (rot90) {
            rx = static_cast<int32_t>(height - 1) - pts[i].py;
            ry = pts[i].px;
        }
        nc[outCount++] = NativeContact{uint8_t(id), pts[i].palm, rx, ry};
    }
    contactsDown = outCount != 0;
    if (outCount) { sm8750_cpu_input_boost(); sm8750_gpu_input_boost(); }
    if (!screen) return;
    NativeOut no;
    // Note: Do NOT call pat_rotate() for fingers — BackBoard rotates native direct-touch via displayUUID.
    // When erhai-touch-fixed-rotate=90 pairs with native-gop-display-rotate=90, WindowServer/BackBoard runs at 0 deg.
    if (rot90)
        nativeUpdate(nativeRouter, nc, outCount, height, width, no);
    else
        nativeUpdate(nativeRouter, nc, outCount, width, height, no);
    deliverNative(no);
}

void ErhaiTouchHID::playInject() {
    IOLockLock(injectLock);
    *injectPlay = *injectNext;
    __atomic_store_n(&injectPending, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(injectLock);

    const char *why = (shouldSleep() || wakeState.asleep()) ? "display asleep"
                    : (recoveryPending || wakeState.reloading()) ? "firmware recovery pending"
                    : wakeState.phase != erhaitouch::WakePhase::Active ? "touch wake state not active"
                    : (irqPin.live() && !irqHwArmed()) ? "touch GPIO162 interrupt not armed"
                    : !screen ? "native touch screen not published"
                    : contactsDown ? "a finger is on the panel"
                    : !nativeIdle(nativeRouter) ? "a touch is active" : nullptr;
    if (why) {
        ++injectRefused;
        snprintf(injectStatus, sizeof(injectStatus), "refused %u: %s", injectRefused, why);
        publishNativeProps();
        IOLog("ErhaiTouch: inject %s\n", injectStatus);
        return;
    }

    const InjectScript &sc = *injectPlay;
    const uint32_t downsBefore = nativeRouter.downs, upsBefore = nativeRouter.ups;
    const uint32_t cancelsBefore = nativeRouter.cancels;
    const uint32_t sentBefore = __atomic_load_n(&nativeSent, __ATOMIC_RELAXED);
    const uint64_t t0 = nowMs();
    uint32_t frames = 0;
    InjectPoint pts[kInjectMaxContacts], first[kInjectMaxContacts];
    unsigned firstCount = 0;
    uint64_t moveAbs = 0;
    for (uint32_t t = 0;; t += injectPeriodMs) {
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) break;
        if (t > sc.totalMs) t = sc.totalMs;
        const unsigned n = injectAt(sc, t, pts);
        if (!frames) {
            firstCount = n;
            memcpy(first, pts, sizeof(InjectPoint) * n);
        } else if (!moveAbs && n && n == firstCount) {
            for (unsigned j = 0; j < n; ++j)
                if (pts[j].px != first[j].px || pts[j].py != first[j].py) { moveAbs = mach_absolute_time(); break; }
        }
        processContacts(pts, n);
        ++frames;
        if (t >= sc.totalMs) break;
        // Pace synthetic keyframes to script timestamps (lenzhang/UniXNU-xiaomipad8pro@ba3f4c8).
        const uint64_t due = t0 + t + injectPeriodMs, cur = nowMs();
        if (due > cur) IOSleep(uint32_t(due - cur));
    }
    // Ensure every injected finger lifts cleanly after the final segment (lenzhang/UniXNU-xiaomipad8pro@ba3f4c8).
    for (unsigned k = 0; k < 4 && (contactsDown || !nativeIdle(nativeRouter)); ++k) {
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) break;
        IOSleep(injectPeriodMs);
        processContacts(nullptr, 0);
        ++frames;
    }
    ++injectPlayed;
    // move_abs: mach_absolute_time() just before the first frame whose contacts moved from the script's first frame went to HID
    // (0: nothing moved), the start of a touch-to-display latency sample (userland/bench touchlat).
    snprintf(injectStatus, sizeof(injectStatus),
             "played %u: %u frames in %llu ms; reports=%u downs=%u ups=%u cancels=%u move_abs=%llu",
             injectPlayed, frames, (unsigned long long)(nowMs() - t0),
             __atomic_load_n(&nativeSent, __ATOMIC_RELAXED) - sentBefore,
             nativeRouter.downs - downsBefore, nativeRouter.ups - upsBefore, nativeRouter.cancels - cancelsBefore,
             (unsigned long long)moveAbs);
    publishNativeProps();
    IOLog("ErhaiTouch: inject %s\n", injectStatus);
}

IOReturn ErhaiTouchHID::requestRotation(uint64_t degrees) {
    if (degrees > 270 || !pat_valid(degrees)) return kIOReturnBadArgument;
    lockForArbitration();
    bool published = setProperty(PAT_PROPERTY, degrees, 32);
    if (published) pat_request(&rotation, degrees);
    unlockForArbitration();
    return published ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn ErhaiTouchHID::setProperties(OSObject *properties) {
    auto *dict = OSDynamicCast(OSDictionary, properties);
    if(dict && dict->getObject("ErhaiPenType")){
        auto *type=OSDynamicCast(OSNumber,dict->getObject("ErhaiPenType"));
        if(!type || dict->getCount()!=1)return kIOReturnBadArgument;
        const uint64_t v=type->unsigned64BitValue();
        if(v>erhaitouch::stylus::kPenTypeMax)return kIOReturnBadArgument;
        if(callerPrivilege(current_task())==CallerPrivilege::None)return kIOReturnNotPrivileged;
        __atomic_store_n(&penWanted,uint32_t(v),__ATOMIC_RELEASE);
        kickWorker();
        return kIOReturnSuccess;
    }
    auto *value = dict ? dict->getObject(PAT_PROPERTY) : nullptr;
    if (!value) return IOService::setProperties(properties);
    auto *number = OSDynamicCast(OSNumber, value);
    if (!number || dict->getCount() != 1) return kIOReturnBadArgument;
    if (callerPrivilege(current_task()) == CallerPrivilege::None) return kIOReturnNotPrivileged;
    return requestRotation(number->unsigned64BitValue());
}

IOReturn ErhaiTouchHID::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2,
                                             void *p3, void *p4) {
    if (name && name->isEqualTo(PAT_FUNCTION)) return requestRotation(reinterpret_cast<uintptr_t>(p1));
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

bool ErhaiTouchHID::download(const uint8_t *image) {
    const uint64_t totalStartMs = nowMs();
    const uint8_t zeros[6]{}, expected[] = {0x15,0x0e,0x00,0x23,0x65,0x03};
    uint8_t id[6]{};
    uint8_t addressRx = 0, dummyRx = 0;
    unsigned trimAttempts = 0;
    // Dynamic trim-ID readiness poll: avoids fixed 500 ms blind wait on wake while keeping >= 600 ms budget.
    const bool trimOk = erhaitouch::pollTrimReady(
        15u, 15u, 32u,
        [&](unsigned attempt) {
            trimAttempts = attempt + 1u;
            word(0x1fb43e, 0x69);
            IOSleep(5);
            write(0x1fb104, zeros, sizeof(zeros));
            // Linux leaves the trim page selected between the dummy write and read.
            if (geniActive) {
                const uint8_t hdr[2] = {0x04u, 0x00u};
                uint8_t rxAll[8]{};
                begin();
                geniXfer(hdr, 2u, nullptr, 0u, rxAll, 0u, 8u);
                end();
                addressRx = rxAll[0];
                dummyRx = rxAll[1];
                memcpy(id, rxAll + 2, 6);
            } else {
                sampleBus(8);
                begin();
                addressRx = byte<true>(0x04);
                dummyRx = byte(0);
                for (auto &v : id) v = byte(0);
                end();
            }
            return id[0] == expected[0] && memcmp(id + 3, expected + 3, 3) == 0;
        },
        [](unsigned ms) { IOSleep(ms); },
        [&]() { return __atomic_load_n(&stopping, __ATOMIC_ACQUIRE) || shouldSleep(); });
    const uint64_t trimDoneMs = nowMs();
    IOLog("ErhaiTouch: trim %02x %02x %02x %02x %02x %02x (attempts=%u, %llu ms)\n",
          id[0], id[1], id[2], id[3], id[4], id[5], trimAttempts,
          (unsigned long long)(trimDoneMs - totalStartMs));
    if (!trimOk) {
        IOLog("ErhaiTouch: trim prefix RX %02x %02x; GPIO48..51 high mask=%x low mask=%x output mismatch=%x\n",
              addressRx, dummyRx, seenHigh, seenLow, mismatched);
        return false;
    }
    uint8_t cascadeMode;
    read(0x1fb12c, &cascadeMode, 1);
    if (cascadeMode & 1) return readFailed("cascade", &cascadeMode, 1);

    struct Part { uint32_t addr, offset, size, crc; };
    constexpr Part parts[] = {
        {0,0x250,0x1fc2c,0xc9bbe411}, {0x100000,0x22000,0x158c0,0x47059e2f},
        {0x1158c0,0,0x100,0}, {0x1159c0,0x100,0x100,0}
    };
    auto uploadAndVerifyCrc = [&](bool fastTx, uint64_t &txMsOut, uint64_t &sramMsOut, uint8_t &stateOut) -> bool {
        word(0x1fb43e, 0x69);
        IOSleep(5);
        for (unsigned i = 0; i < 2; ++i) {
            uint32_t reg = 0x1fcc30 + 16 * i;
            word(reg, parts[i].addr, 3);
            word(reg + 4, parts[i].size - 1, 3);
            word(reg + 8, parts[i].crc, 4);
        }
        word(0x1fc825, 0x56);
        const uint64_t txStart = nowMs();
        for (const auto &part : parts) {
            for (unsigned n = 0; n < part.size; n += 1024) {
                const unsigned len = MIN(1024u, part.size - n);
                if (fastTx) writeFast(part.addr + n, image + part.offset + n, len);
                else        write(part.addr + n, image + part.offset + n, len);
            }
        }
        txMsOut = nowMs() - txStart;
        const uint64_t sramStart = nowMs();
        stateOut = 0xff;
        for (unsigned n = 0; n < 200 && stateOut; ++n) {
            read(0x1fc825, &stateOut, 1);
            if (stateOut) IOSleep(1);
        }
        sramMsOut = nowMs() - sramStart;
        return stateOut == 0;
    };

    uint64_t txMs = 0, sramMs = 0;
    uint8_t state = 0xff;
    bool usedFastTx = true;
    if (!uploadAndVerifyCrc(true, txMs, sramMs, state)) {
        IOLog("ErhaiTouch: fast TX SRAM CRC failed (state %02x, tx=%llu ms), falling back to safe TX\n",
              state, (unsigned long long)txMs);
        usedFastTx = false;
        if (!uploadAndVerifyCrc(false, txMs, sramMs, state))
            return readFailed("SRAM copy", &state, 1);
    }

    const uint64_t bootStartMs = nowMs();
    word(0x130960, 0); word(0x130950, 0xae); word(0x1fb50d, 1);
    for (unsigned n = 0; n < 11; ++n) {
        IOSleep(10); read(0x130960, &state, 1);
        if (state >= 0xa0 && state <= 0xaf) break;
    }
    if (state < 0xa0 || state > 0xaf) return readFailed("boot state", &state, 1);
    uint8_t info[38];
    read(0x130978, info, sizeof(info));
    if (unsigned(info[0]) + info[1] != 255) return readFailed("firmware info", info, sizeof(info));
    bootFwVer = info[0];
    wakeState.expectedFwVer = info[0];
    wide = info[12] == 0xf1;
    const uint64_t bootDoneMs = nowMs();
    const uint64_t totalMs = bootDoneMs - totalStartMs;
    lastReloadMs = uint32_t(totalMs);
    lastReloadFastTx = usedFastTx;
    setProperty("TouchLastReloadMs", uint64_t(lastReloadMs), 32);
    setProperty("TouchLastReloadFastTx", lastReloadFastTx);
    IOLog("ErhaiTouch: firmware %02x, %u-bit coordinates (total=%llu ms: trim=%llu tx=%llu fast=%u sram=%llu boot=%llu)\n",
          info[0], wide ? 16 : 12,
          (unsigned long long)totalMs,
          (unsigned long long)(trimDoneMs - totalStartMs),
          (unsigned long long)txMs,
          usedFastTx ? 1u : 0u,
          (unsigned long long)sramMs,
          (unsigned long long)(bootDoneMs - bootStartMs));
    // Skip the 135 ms pen mailbox handshake when active pen scanning is not requested on elden.
    if (__atomic_load_n(&penWanted, __ATOMIC_ACQUIRE) == 0u) {
        penKnown = true;
        return true;
    }
    IOSleep(35);
    word(0x130950, 0x017b, 2);
    for (unsigned n = 0; n < 10; ++n) {
        IOSleep(10); read(0x130950, &state, 1);
        if (!state) { penKnown = false; applyPenScan(); return true; }
    }
    IOLog("ErhaiTouch: pen mailbox ignored (state %02x), finger touch active\n", state);
    return true;
}

bool ErhaiTouchHID::report() {
    uint8_t frame[120];
    // Touch contacts + checksum occupy bytes 0..64; read 80B for Elden AP501U or 120B for legacy pen scan.
    const bool penActive = __atomic_load_n(&penApplied, __ATOMIC_RELAXED) != 0;
    const unsigned frameBytes = penActive ? sizeof(frame)
                              : (eldenPenEnabled ? erhaitouch::eldenpen::kFrameReadBytes : 65u);
    const uint64_t t0 = mach_absolute_time();
    read(0x130900, frame, frameBytes);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    const uint32_t readUs = uint32_t(ns / 1000);
    ++spiReadCount;
    spiReadTotalUs += readUs;
    if (readUs > spiReadMaxUs) spiReadMaxUs = readUs;
    if (spiReadCount == 1 || (spiReadCount & 63u) == 0) {
        setProperty("TouchSpiReadMeanUs", uint64_t(spiReadTotalUs / spiReadCount), 32);
        setProperty("TouchSpiReadMaxUs", uint64_t(spiReadMaxUs), 32);
    }
    // Linux nt36536.c nvt_fw_recovery: six 0x77 bytes request firmware recovery.
    if (erhaitouch::isRecoveryFrame(frame, frameBytes)) {
        recoveryPending = true;
        releasePen();
        cancelAllTouches();
        return false;
    }
    // Validate the 65-byte touch half before parsing fingers or pen (yzddmr6/linux-sm8750@e87020348141
    // drivers/input/touchscreen/nt36536/nt36536.c:892-898, 1006).
    uint8_t sum=0;
    for (unsigned i=0; i<65; ++i) sum+=frame[i];
    if (sum) {
        ++badChecksums;
        return true;
    }
    if (eldenPenEnabled && !penActive) {
        erhaitouch::eldenpen::Sample es{};
        const auto ek = eldenPenCodec.decode(frame, frameBytes, es);
        if (ek == erhaitouch::eldenpen::DecodeKind::Sample) {
            if (!penReport[1]) penAngle = __atomic_load_n(&rotation.requested, __ATOMIC_RELAXED);
            const uint64_t n = __atomic_add_fetch(&penFrames, 1u, __ATOMIC_RELAXED);
            erhaitouch::eldenpen::packReport(es, fixedRotate == 90, penAngle, penReport);
            sendPen();
            if (es.batteryRaw != eldenPenBatteryRaw) {
                eldenPenBatteryRaw = es.batteryRaw;
                setProperty("EldenPenLastBattery", uint64_t(eldenPenBatteryRaw), 32);
            }
            if (n == 1u || (n & 63u) == 0u) setProperty("EldenPenFrames", n, 64);
        } else if (ek == erhaitouch::eldenpen::DecodeKind::Release) {
            if (releasePen()) {
                const uint32_t r = __atomic_add_fetch(&penReleases, 1u, __ATOMIC_RELAXED);
                setProperty("EldenPenReleases", uint64_t(r), 32);
            }
        } else if (ek == erhaitouch::eldenpen::DecodeKind::Identity || ek == erhaitouch::eldenpen::DecodeKind::Info) {
            const uint32_t idc = __atomic_add_fetch(&penIdFrames, 1u, __ATOMIC_RELAXED);
            if (idc == 1u || (idc & 15u) == 0u) setProperty("EldenPenIdFrames", uint64_t(idc), 32);
        } else if (ek == erhaitouch::eldenpen::DecodeKind::RangeDrop) {
            const uint32_t dr = __atomic_add_fetch(&eldenPenRangeDrops, 1u, __ATOMIC_RELAXED);
            if (dr == 1u || (dr & 15u) == 0u) setProperty("EldenPenRangeDrops", uint64_t(dr), 32);
        }
    } else if(penActive){
        const uint8_t penId = frame[65];
        erhaitouch::stylus::PenSample sample;
        const auto kind = penCodec.decodeFrame(frame, sizeof(frame), sample);
        if (kind == erhaitouch::stylus::PenDecode::Sample) {
            if(!penReport[1]) penAngle=__atomic_load_n(&rotation.requested,__ATOMIC_RELAXED);
            __atomic_add_fetch(&penFrames, 1u, __ATOMIC_RELAXED);
            sample = erhaitouch::stylus::mapSensorPen(sample, penAngle);
            erhaitouch::stylus::packPenReport(sample, 0, penReport, sizeof(penReport));
            sendPen();
        } else if (kind == erhaitouch::stylus::PenDecode::Release) {
            if (releasePen()) __atomic_add_fetch(&penReleases, 1u, __ATOMIC_RELAXED);
        } else if (penId == 0xf0) {
            __atomic_add_fetch(&penIdFrames, 1u, __ATOMIC_RELAXED);
        } else if (penId == 0x01) {
            __atomic_add_fetch(&penBadChecksums, 1u, __ATOMIC_RELAXED);
        }
    }
    InjectPoint pts[10];
    unsigned count = 0, mask = 0;
    for (unsigned slot = 0; slot < 10; ++slot) {
        const auto *p = frame + 6 * slot;
        unsigned id = p[0] >> 3, status = p[0] & 7;
        if (!id || id > 10 || (status != 1 && status != 2) || (mask & (1u << (id - 1)))) continue;
        int x = wide ? ((p[1] << 8) | p[2]) / 10 : (p[1] << 4) | (p[3] >> 4);
        int y = wide ? ((p[3] << 8) | p[4]) / 10 : (p[2] << 4) | (p[3] & 15);
        if (x >= width || y >= height) continue;
        mask |= 1u << (id - 1);
        pts[count++] = InjectPoint{uint8_t(id), false, x, y};
    }
    processContacts(pts, count);
    return true;
}

void ErhaiTouchHID::displayPowerChanged(void *context, int state) {
    auto *t = static_cast<ErhaiTouchHID *>(context);
    const uint32_t dark = state == sm8750display::kOff ? 1u : 0u;
    if (!t || __atomic_load_n(&t->stopping, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&t->displayDark, dark, __ATOMIC_ACQ_REL) != dark)
        t->kickWorker();
}

IOReturn ErhaiTouchHID::sleepWakeEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t) {
    auto *self = static_cast<ErhaiTouchHID *>(target);
    auto *note = static_cast<IOPowerStateChangeNotification *>(argument);
    if (__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE)) return kIOReturnSuccess;
    switch (type) {
    case kIOMessageSystemWillSleep:
        __atomic_store_n(&self->systemAsleep, 1u, __ATOMIC_RELEASE);
        if ((self->irqPin.ok || self->pollAdded) && self->screenLock && note && note->powerRef) {
            IOLockLock(self->screenLock);
            void *stale = self->pendingSleepRef;
            self->pendingSleepRef = note->powerRef;
            IOLockUnlock(self->screenLock);
            if (stale) acknowledgeSleepWakeNotification(stale);
            // ErhaiPump.cpp kSleepAckUs: allow up to 5 s for the worker to park SPI before s2idle.
            note->returnValue = 5000000;
        }
        self->kickWorker();
        break;
    case kIOMessageSystemWillNotSleep:
        __atomic_store_n(&self->systemAsleep, 0u, __ATOMIC_RELEASE);
        self->kickWorker();
        break;
    case kIOMessageSystemHasPoweredOn:
        if (self->dpuColdEnabled)
            __atomic_store_n(&self->coldWakeReloadPending, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&self->systemAsleep, 0u, __ATOMIC_RELEASE);
        self->kickWorker();
        break;
    default:
        break;
    }
    return kIOReturnSuccess;
}

void ErhaiTouchHID::ackPendingSleep() {
    if (!screenLock) return;
    IOLockLock(screenLock);
    void *ref = pendingSleepRef;
    pendingSleepRef = nullptr;
    IOLockUnlock(screenLock);
    if (ref) acknowledgeSleepWakeNotification(ref);
}

bool ErhaiTouchHID::checkFirmwareAlive() {
    uint8_t resetState = 0;
    read(0x130960, &resetState, 1);
    uint8_t fwPair[2]{};
    read(0x130978, fwPair, sizeof(fwPair));
    return erhaitouch::bootSignatureOk(resetState, fwPair[0], fwPair[1], nullptr, bootFwVer);
}

bool ErhaiTouchHID::reloadCascadeFirmware() {
    IOBufferMemoryDescriptor *owned = nullptr;
    IOBufferMemoryDescriptor *img = firmware;
    if (!img) img = owned = loadImage();
    bool ok = false;
    if (img) {
        if (geniActive) {
            if (geniConfigureHw()) {
                configureGeniPins();
                ok = download(static_cast<const uint8_t *>(img->getBytesNoCopy()));
            }
            if (!ok) {
                IOLog("ErhaiTouch: GENI SPI reload failed (fails=%u), falling back to GPIO bit-bang\n", geniFailCount);
                geniActive = false;
                geniFallback = true;
                configureBitbangPins();
                geniPublishMode();
                ok = download(static_cast<const uint8_t *>(img->getBytesNoCopy()));
            }
        } else {
            ok = download(static_cast<const uint8_t *>(img->getBytesNoCopy()));
        }
    }
    OSSafeReleaseNULL(owned);
    if (ok && irqPin.ok) irqPin.clear();
    recoveryPending = !ok;
    setProperty("TouchRecoveryFailed", !ok);
    IOLog("ErhaiTouch: cascade firmware reload %s\n", ok ? "succeeded" : "failed");
    return ok;
}

// Both execution paths serialize SPI transfers on their sole worker through TouchWakeMachine.
uint32_t ErhaiTouchHID::serviceStep() {
    syncNativeScreen();
    struct Ops {
        ErhaiTouchHID *self;
        void onSleep() {
            if (self->irqPin.ok) self->irqPin.mask();
            self->releasePen();
            self->cancelAllTouches();
            self->ackPendingSleep();
        }
        void syncPen() {
            uint32_t want = __atomic_load_n(&self->penWanted, __ATOMIC_ACQUIRE);
            const uint8_t applied = __atomic_load_n(&self->penApplied, __ATOMIC_RELAXED);
            if (!self->penKnown || want != applied) {
                if (!self->applyPenScan(uint8_t(want))) {
                    const uint32_t current = __atomic_load_n(&self->penApplied, __ATOMIC_RELAXED);
                    __atomic_compare_exchange_n(&self->penWanted, &want, current, false,
                                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
                }
            }
        }
        bool checkFirmwareAlive() { return self->checkFirmwareAlive(); }
        bool reloadFirmware() { return self->reloadCascadeFirmware(); }
        bool irqLatched() { return self->irqPin.latched(); }
        void maskAndClearIrq() {
            self->irqPin.mask();
            self->irqPin.clear();
        }
        void armIrq() {
            if (self->irqPin.live()) self->irqPin.arm();
        }
        bool readFrame() {
            ++self->edges;
            return self->report();
        }
    } ops{this};

    if (!shouldSleep() && __atomic_exchange_n(&coldWakeReloadPending, 0u, __ATOMIC_ACQ_REL))
        wakeState.requestRecovery();
    if (recoveryPending) wakeState.requestRecovery();
    const uint32_t waitMs = wakeState.step(ops, shouldSleep(), irqPin.live());
    recoveryPending = wakeState.forceReload;
    const bool asleepNow = wakeState.asleep();
    if (asleepNow != publishedAsleep || wakeState.wakes != publishedWakes ||
        wakeState.reloads != publishedReloads || wakeState.aliveSkips != publishedSkips) {
        publishedAsleep = asleepNow;
        publishedWakes = wakeState.wakes;
        publishedReloads = wakeState.reloads;
        publishedSkips = wakeState.aliveSkips;
        setProperty("TouchDisplayAsleep", asleepNow);
        setProperty("TouchWakeCount", uint64_t(wakeState.wakes), 32);
        setProperty("TouchWakeReloads", uint64_t(wakeState.reloads), 32);
        setProperty("TouchWakeAliveSkips", uint64_t(wakeState.aliveSkips), 32);
        setProperty("TouchIrqLive", irqPin.live());
        setProperty("TouchIrqArmed", irqHwArmed());
    }
    return waitMs;
}

void ErhaiTouchHID::pollTick(OSObject *owner, IOTimerEventSource *timer) {
    auto *dev = static_cast<ErhaiTouchHID *>(owner);
    if (__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE)) return;
    const uint32_t waitMs = dev->serviceStep();
    if (!__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE) && !dev->shouldSleep()) {
        const uint32_t nextMs = dev->wakeState.forceReload ? waitMs : erhaitouch::kDrainYieldMs;
        timer->setTimeoutMS(nextMs ? nextMs : erhaitouch::kDrainYieldMs);
    }
}

void ErhaiTouchHID::waitWorker(volatile uint32_t *event, uint32_t seen, uint32_t waitMs) {
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) ||
        sm8750irq::generation(event) != seen ||
        nativeUuidLatch.hasPending() ||
        (!shouldSleep() && irqHwArmed() && irqPin.latched()) ||
        (injectEnabled && __atomic_load_n(&injectPending, __ATOMIC_ACQUIRE)))
        return;
    const uint32_t clampedMs = waitMs ? waitMs : 1u;
    // Sm8750Irq.h waitFor: 1/8 leeway on intervals >= 20 ms for kernel timer coalescing.
    const uint32_t leewayMs = clampedMs >= erhaitouch::kFallbackPollMs ? clampedMs / 8u : 0u;
    uint64_t waitAbs = 0, leewayAbs = 0;
    nanoseconds_to_absolutetime(uint64_t(clampedMs) * 1000000ULL, &waitAbs);
    nanoseconds_to_absolutetime(uint64_t(leewayMs) * 1000000ULL, &leewayAbs);
    assert_wait_deadline_with_leeway(reinterpret_cast<event_t>(const_cast<uint32_t *>(event)), THREAD_UNINT,
                                     leewayMs ? TIMEOUT_URGENCY_SYS_NORMAL | TIMEOUT_URGENCY_LEEWAY
                                              : TIMEOUT_URGENCY_SYS_NORMAL,
                                     mach_absolute_time() + waitAbs, leewayAbs);
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) ||
        sm8750irq::generation(event) != seen ||
        nativeUuidLatch.hasPending() ||
        (!shouldSleep() && irqHwArmed() && irqPin.latched()) ||
        (injectEnabled && __atomic_load_n(&injectPending, __ATOMIC_ACQUIRE))) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    thread_block(THREAD_CONTINUE_NULL);
}

// The shared primary handler masks GPIO162; this thread owns all SPI transfers.
void ErhaiTouchHID::irqThread(void *context, wait_result_t) {
    auto *dev = static_cast<ErhaiTouchHID *>(context);
    auto *event = &dev->irqPin.s->gen[dev->irqPin.slot];
    while (!__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE)) {
        const uint32_t seen = sm8750irq::generation(event);
        const uint32_t waitMs = dev->serviceStep();
        if (dev->injectEnabled && __atomic_load_n(&dev->injectPending, __ATOMIC_ACQUIRE)) {
            dev->playInject();
            continue;
        }
        dev->waitWorker(event, seen, waitMs);
    }
    dev->irqPin.mask();
    dev->ackPendingSleep();
    __atomic_store_n(&dev->running, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void ErhaiTouchHID::releaseBus() {
    unregisterTouchSysctls();
    __atomic_store_n(&stopping, 1u, __ATOMIC_RELEASE);
    displayFollow.stop();
    if (sleepNotifier) {
        sleepNotifier->remove();
        sleepNotifier = nullptr;
    }
    if (pollAdded) {
        pollTimer->cancelTimeout();
        pollLoop->removeEventSource(pollTimer);
        pollAdded = false;
    }
    OSSafeReleaseNULL(pollTimer);
    OSSafeReleaseNULL(pollLoop);
    if (irqPin.ok) {
        sm8750irq::kick(&irqPin.s->gen[irqPin.slot]);
        while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) IOSleep(1);
        irqPin.mask();
        // The shared dispatcher retains its slot storage for the life of the kernel.
        __atomic_store_n(&irqPin.s->gpio1[irqPin.slot], 0u, __ATOMIC_RELEASE);
        __atomic_fetch_and(&irqPin.s->claimed, ~(1u << irqPin.slot), __ATOMIC_RELEASE);
        irqPin.ok = false;
    }
    ackPendingSleep();
    OSSafeReleaseNULL(firmware);
    if (eventPublished) { eventPublished->remove(); eventPublished = nullptr; }
    if (eventService && screenLock) {
        IOLockLock(screenLock);
        IOService *oldEvent = eventService;
        eventService = nullptr;
        IOLockUnlock(screenLock);
        OSSafeReleaseNULL(oldEvent);
    }
    if (screen) {
        cancelAllTouches();
        IOLockLock(screenLock);
        ErhaiTouchScreenHID *old = screen;
        screen = nullptr;
        IOLockUnlock(screenLock);
        if (old) { old->terminate(kIOServiceSynchronous); old->release(); }
    }
    OSSafeReleaseNULL(screenReportBuf);
    OSSafeReleaseNULL(penReportBuf);
    if (screenLock) { IOLockFree(screenLock); screenLock = nullptr; }
    if (injectLock) { IOLockFree(injectLock); injectLock = nullptr; }
    if (injectNext) { IOFreeData(injectNext, sizeof(InjectScript)); injectNext = nullptr; }
    if (injectPlay) { IOFreeData(injectPlay, sizeof(InjectScript)); injectPlay = nullptr; }
    if (vkbdCtrl) {
        vkbdCtrl->setTarget(nullptr);
        vkbdCtrl->terminate(kIOServiceSynchronous);
        vkbdCtrl->release();
        vkbdCtrl = nullptr;
    }
    if (vkbd) {
        vkbd->terminate(kIOServiceSynchronous);
        vkbd->release();
        vkbd = nullptr;
    }
    if(pen){releasePen();pen->terminate(kIOServiceSynchronous);pen->release();pen=nullptr;}
    if (configured) {
        // INTR_CFG stays masked: an enabled pin without a slot would hold the line that the other drivers share.
        interrupt.regs[0]=interrupt.control;
        for (auto &pin : bus) { pin.regs[1]=pin.output; pin.regs[0]=pin.control; }
        configured=false;
    }
    OSSafeReleaseNULL(interrupt.map);
    OSSafeReleaseNULL(geniSeMap); geniSe = nullptr;
    OSSafeReleaseNULL(geniQupMap); geniQup = nullptr;
    OSSafeReleaseNULL(geniGccMap); geniGcc = nullptr;
    for (auto &pin : bus) OSSafeReleaseNULL(pin.map);
}

bool ErhaiTouchHID::start(IOService *provider) {
    injectEnabled = bootArgU32("erhai-touch-inject", 0) != 0;
    fixedRotate = bootArgU32("erhai-touch-fixed-rotate", 0) == 90 ? 90 : 0;
    eldenPenEnabled = (bootArgU32("elden-pen", 0) == 1u);
    wakeState.reloadOnWake = (bootArgU32("sm8750-dpu-panel", 0) == 1);
    dpuColdEnabled = (bootArgU32("sm8750-dpu", 0) >= 2 && bootArgU32("sm8750-dpu-cold", 3) >= 1);
    uint64_t cntfrq = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    halfCycleTicks = spiHalfCycleTicks(cntfrq, spiMaxHz);
    fastHalfCycleTicks = spiFastTxHalfCycleTicks(cntfrq, spiMaxHz);
    screenReportBuf = IOBufferMemoryDescriptor::withCapacity(kScreenReportBytes, kIODirectionNone);
    if (screenReportBuf) screenReportBuf->setLength(kScreenReportBytes);
    penReportBuf = IOBufferMemoryDescriptor::withCapacity(sizeof(penReport), kIODirectionNone);
    if (penReportBuf) penReportBuf->setLength(sizeof(penReport));

    char why[160]{};
    bool irqOk=false;
    bool ready=interrupt.open(irq);
    for (unsigned i=0; ready && i<4; ++i) ready=bus[i].open(miso+i);
    if (ready) {
        configured=true;
        geniRequested = bootArgU32("erhai-touch-geni-spi", 1) != 0;
        interrupt.configure(3,false);
        __builtin_arm_dsb(0xf);
        // This publishes the interrupt table that the keyboard, the charge pump and the pen charger match on. They must not go
        // without because the controller or its firmware file fails below.
        irqOk = irqPin.open("ErhaiTouch", irq, reinterpret_cast<uintptr_t>(interrupt.regs),
                            sm8750irq::tlmm::Trigger::falling, why, sizeof why, false);
        ready = interrupt.hasDirection(false);
        if (ready && geniRequested && geniInit()) {
            geniActive = true;
            configureGeniPins();
            if (!download(static_cast<const uint8_t *>(firmware->getBytesNoCopy()))) {
                IOLog("ErhaiTouch: GENI SE4 download failed (fails=%u), falling back to GPIO bit-bang\n", geniFailCount);
                geniActive = false;
                geniFallback = true;
            }
        } else if (ready && geniRequested) {
            IOLog("ErhaiTouch: GENI SE4 unavailable (%s), using GPIO bit-bang\n", geniInfo[0] ? geniInfo : "init-failed");
            geniFallback = true;
        }
        if (ready && !geniActive) {
            configureBitbangPins();
            for (unsigned i=0; i<4; ++i) ready &= bus[i].hasDirection(i!=0);
            if (!ready) IOLog("ErhaiTouch: GPIO mux/direction readback failed\n");
        }
    }
    if (ready && !geniActive) {
        firmware = loadImage();
        if (!firmware) IOLog("ErhaiTouch: missing or invalid %s\n", firmwarePath);
        ready = firmware && download(static_cast<const uint8_t *>(firmware->getBytesNoCopy()));
    }
    if (!ready) { dumpPins(); releaseBus(); IOLog("ErhaiTouch: controller startup failed\n"); return false; }
    interrupt.regs[3]=0;
    nativeReset(nativeRouter);
    setProperty(PAT_PROPERTY, 0ULL, 32);
    setProperty("Built-In",true);
    geniPublishMode();
    if (!IOService::start(provider)) { releaseBus(); return false; }
    pen=new ErhaiStylusHID;
    if(!pen || !pen->init()){OSSafeReleaseNULL(pen);releaseBus();IOService::stop(provider);return false;}
    pen->eldenMode = eldenPenEnabled;
    pen->rotated90 = (fixedRotate == 90);
    if (eldenPenEnabled) {
        pen->setProperty("Built-In", true);
        pen->setProperty("DisplayIntegrated", true);
    }
    if(!pen->attach(this)){OSSafeReleaseNULL(pen);releaseBus();IOService::stop(provider);return false;}
    if(!pen->start(this)){pen->detach(this);OSSafeReleaseNULL(pen);releaseBus();IOService::stop(provider);return false;}
    pen->registerService();
    setProperty("EldenPenEnabled", eldenPenEnabled ? kOSBooleanTrue : kOSBooleanFalse);
    if (eldenPenEnabled) {
        setProperty("EldenPenFrames", 0ULL, 64);
        setProperty("EldenPenReleases", 0ULL, 32);
        setProperty("EldenPenIdFrames", 0ULL, 32);
        setProperty("EldenPenRangeDrops", 0ULL, 32);
        IOLog("EldenPen: Lenovo AP501U SPI HID ready (rot90=%u, 19040x30400, 4095 pressure, 80B read, zero mailbox writes)\n",
              fixedRotate == 90 ? 1u : 0u);
    }

    // Non-fatal startup for EldenVirtualKbdHID + zero-TCC EldenKbdCtrlHID (never blocks touch/stylus).
    vkbd = new EldenVirtualKbdHID;
    if (vkbd && vkbd->init() && vkbd->attach(this) && vkbd->start(this)) {
        vkbd->registerService();
        vkbdCtrl = new EldenKbdCtrlHID;
        if (vkbdCtrl && vkbdCtrl->init() && vkbdCtrl->attach(this) && vkbdCtrl->start(this)) {
            vkbdCtrl->setTarget(vkbd);
            vkbdCtrl->registerService();
            IOLog("ErhaiTouch: EldenVirtualKbdHID (0x%04x:0x%04x) + zero-TCC Ctrl (0x%04x) ready\n",
                  erhaitouch::vkbd::kVendorId, erhaitouch::vkbd::kKbdProductId, erhaitouch::vkbd::kCtrlProductId);
        } else {
            IOLog("ErhaiTouch: EldenKbdCtrlHID startup failed (non-fatal)\n");
            if (vkbdCtrl) { vkbdCtrl->detach(this); OSSafeReleaseNULL(vkbdCtrl); }
        }
    } else {
        IOLog("ErhaiTouch: EldenVirtualKbdHID startup failed (non-fatal)\n");
        if (vkbd) { vkbd->detach(this); OSSafeReleaseNULL(vkbd); }
    }

    screenLock = IOLockAlloc();
    if (!screenLock) { releaseBus(); IOService::stop(provider); return false; }
    if (OSDictionary *matching = IOService::serviceMatching("IOHIDEventService")) {
        eventPublished = IOService::addMatchingNotification(gIOFirstPublishNotification, matching,
                                                            eventServicePublished, this, nullptr);
        matching->release();
    }

    if (injectEnabled) {
        injectLock = IOLockAlloc();
        injectNext = static_cast<InjectScript *>(IOMallocZeroData(sizeof(InjectScript)));
        injectPlay = static_cast<InjectScript *>(IOMallocZeroData(sizeof(InjectScript)));
        if (!injectLock || !injectNext || !injectPlay) {
            injectEnabled = false;
            IOLog("ErhaiTouch: dev injection allocation failed\n");
        }
    }

    registerTouchSysctls(this, irqOk && injectEnabled);
    const bool watchingDisplay = displayFollow.start(&ErhaiTouchHID::displayPowerChanged, this, &ErhaiTouchHID::displayPublished);
    if (!watchingDisplay) {
        IOLog("ErhaiTouch: failed to watch NativeGopDisplay\n");
    }
    __atomic_store_n(&displayDark, displayFollow.dark() ? 1u : 0u, __ATOMIC_RELEASE);
    syncNativeScreen();
    if (!screen) {
        publishNativeProps();
        if (watchingDisplay) {
            IOLog("ErhaiTouch: waiting for NativeGopDisplay IOMFBUUID before publishing native touch screen\n");
        }
    }
    sleepNotifier = registerSleepWakeInterest(&ErhaiTouchHID::sleepWakeEntry, this);
    if (!irqOk) {
        IOLog("ErhaiTouch: IRQ setup failed: %s; falling back to 2 ms polling\n", why);
        // open() leaves the pin masked with raw-status latching enabled.
        pollLoop = IOWorkLoop::workLoop();
        pollTimer = IOTimerEventSource::timerEventSource(this, pollTick);
        pollAdded = pollLoop && pollTimer && pollLoop->addEventSource(pollTimer) == kIOReturnSuccess;
        if (!pollAdded) {
            IOLog("ErhaiTouch: polling worker setup failed\n");
            releaseBus(); IOService::stop(provider); return false;
        }
        pollTimer->setTimeoutMS(erhaitouch::kDrainYieldMs);
        registerService();
        return true;
    }
    thread_t worker = nullptr;
    running = 1;
    if (kernel_thread_start(irqThread, this, &worker) != KERN_SUCCESS) {
        running = 0;
        releaseBus(); IOService::stop(provider); return false;
    }
    thread_deallocate(worker);
    registerService();
    return true;
}
void ErhaiTouchHID::stop(IOService *provider) {
    releaseBus();
    IOService::stop(provider);
}
