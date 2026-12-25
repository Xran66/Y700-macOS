// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room SM8750 front camera driver (Phase C1 probe + Phase C2 RAW10 DMA + Phase C3 ABI v2 live 30 fps)
// for Lenovo Legion Y700 Gen 4 (TB322FC / elden, GalaxyCore GC08A8).
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "Sm8750BitI2c.h"
#include "Sm8750CameraABI.h"
#include "Gc08a8.h"
#include "Gc08a8Regs.h"
#include "S5kjns.h"
#include "S5kjnsRegs.h"
#include "EldenCamssC2.h"
#include <CmdDb.h>
#include <Sm8750SmmuLock.h>

struct sm8750_rpmh_cmd {
    uint32_t addr;
    uint32_t data;
    uint32_t wait;
};
extern "C" {
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t sm8750_mm_votes_owner;
extern volatile uint32_t sm8750_mm_votes[32];
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
int pmap_valid_address(uint64_t pa);
}
#include <Sm8750MmVotes.h>

namespace {

using sm8750i2c::BitI2c;
using sm8750i2c::I2c;

constexpr uint32_t kEldenCamTag = 0x4543414du;  // "ECAM"
constexpr uint64_t kTlmmBase = 0x0f100000ULL;
constexpr uint64_t kTlmmStride = 0x1000ULL;
constexpr uint64_t kCmdDbBase = 0x81c60000ULL;
constexpr uint32_t kCmdDbBytes = 0x20000u;
constexpr uint64_t kGccCamPage = 0x00126000ULL;
constexpr uint32_t kGccCamAhbOff = 0x004u;
constexpr uint32_t kGccCamHfAxiOff = 0x014u;
constexpr uint32_t kGccCamXoOff = 0x034u;
constexpr uint64_t kCamCcBase = 0x0ade0000ULL;
constexpr uint64_t kCamCcSize = 0x20000ULL;
constexpr uint32_t kCcDrvAhb = 0x113c4u, kCcDrvXo = 0x113c0u, kCcGdscClk = 0x1137cu, kCcSleepClk = 0x11398u;
constexpr uint32_t kGdscTitanTop = 0x1134cu, kGdscCfg = 4u;
constexpr uint32_t kGdscPwrOn = 1u << 31, kGdscRetainFf = 1u << 11, kGdscSwOverride = 1u << 2, kGdscHwControl = 1u << 1, kGdscCollapse = 1u << 0;
constexpr uint32_t kGdscWaitMask = 0xfffu << 12, kGdscWaitValues = (2u << 20) | (8u << 16) | (2u << 12);
constexpr uint32_t kGdscCfgUpDone = 1u << 16, kGdscCfgDownDone = 1u << 15;
constexpr uint64_t kGccMclkAhbPage = 0x001a0000ULL;
constexpr uint32_t kGccMclkAhbOff = 0x004u;
constexpr uint64_t kMclkCcBase = 0x01760000ULL;
constexpr uint64_t kMclkCcSize = 0x6000ULL;
constexpr uint32_t kMclk4RcgCmd = 0x4000u + 0x1cu * eldengc08a8::kMclkIndex;
constexpr uint32_t kMclk4RcgCfg = kMclk4RcgCmd + 4u;
constexpr uint32_t kMclk4Branch = 0x4018u + 0x1cu * eldengc08a8::kMclkIndex;
constexpr uint32_t kCbcrEnable = 1u << 0;
constexpr uint32_t kCbcrHwCtl = 1u << 1;
constexpr uint32_t kCbcrClkOff = 1u << 31;
constexpr uint32_t kCamMxcNeed = 0x40u;
constexpr uint32_t kCamMmcxNeed = 0x40u;
constexpr uint32_t kCamMmcxFloor = 0x140u;
constexpr uint32_t kVrmVoltageOff = 0u, kVrmEnableOff = 4u, kVrmModeOff = 8u, kVrmModeHpm = 7u;
constexpr uint64_t kDmaPhysicalMask = (eldencamc2::kWmAddressLimit - 1ULL) & ~uint64_t(eldencamc2::kIovaPageBytes - 1u);

// --- Live ABI v2 ring state (protected by gServeLock; hardware serialized by gSequenceLock) ---
enum EldenLiveSlotState : uint8_t { kSlotFree = 0, kSlotWriting, kSlotReady, kSlotHeld };

IOLock *gSequenceLock = nullptr;
IOLock *gServeLock = nullptr;
bool gServing = false;
bool gRearReady = false;
bool gLiveActive = false;
bool gLiveStop = false;
bool gSuspended = false;
bool gHardwareUnsafe = false;
uint64_t gLiveToken = 0;
uint32_t gLiveSensor = 0;
uint32_t gLiveAntiBandingHz = 50u;
IOBufferMemoryDescriptor *gLiveMemory = nullptr;
EldenLiveSlotState gSlotState[kSm8750CameraSlots] = {};
Sm8750CameraLiveFrame gSlots[kSm8750CameraSlots] = {};
Sm8750CameraLiveStatus gLiveStatus = {};

inline bool validAntiBandingHz(uint32_t hz) { return hz == 0u || hz == 50u || hz == 60u; }

inline void cancelLiveLocked() {
    gLiveStop = true;
    IOLockWakeup(gServeLock, &gLiveStatus, false);
}

inline unsigned leaseOldestLocked() {
    unsigned best = kSm8750CameraSlots;
    for (unsigned i = 0; i < kSm8750CameraSlots; ++i) {
        if (gSlotState[i] == kSlotReady &&
            (best == kSm8750CameraSlots || gSlots[i].sequence < gSlots[best].sequence)) {
            best = i;
        }
    }
    if (best < kSm8750CameraSlots) gSlotState[best] = kSlotHeld;
    return best;
}

inline bool releaseLeaseLocked(const Sm8750CameraLiveReleaseArgs &arg) {
    if (arg.version != kSm8750CameraLiveVersion || arg.slot >= kSm8750CameraSlots ||
        gSlotState[arg.slot] != kSlotHeld || gSlots[arg.slot].sequence != arg.sequence) {
        return false;
    }
    gSlotState[arg.slot] = kSlotFree;
    return true;
}

void spinDelayUs(void *, unsigned us) {
    uint64_t interval = 0;
    nanoseconds_to_absolutetime(uint64_t(us) * 1000ULL, &interval);
    const uint64_t start = mach_absolute_time();
    while (mach_absolute_time() - start < interval) asm volatile("yield");
}

bool gccLockAcquire(volatile uint32_t *lock, unsigned maxSteps = 5000u) {
    for (unsigned i = 0; i < maxSteps; ++i) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(lock, &expected, kEldenCamTag, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return true;
        }
        IODelay(10u);
    }
    return false;
}

void gccLockRelease(volatile uint32_t *lock) {
    __atomic_store_n(lock, 0u, __ATOMIC_RELEASE);
}

void cacheCivacRange(const void *p, uint64_t n) {
    if (!p || !n) return;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4u) << ((ctr >> 16) & 15u);
    const uintptr_t start = reinterpret_cast<uintptr_t>(p) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(p) + uintptr_t(n);
    for (uintptr_t a = start; a < end; a += line) {
        __asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
    }
    __builtin_arm_dsb(0xf);
}

struct MmioPage {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;

    bool acquire(uint64_t pa, uint64_t bytes) {
        IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
        if (!m) return false;
        map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
        m->release();
        if (!map) return false;
        base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return true;
    }
    uint32_t rd(uint32_t off) const { return base[off >> 2]; }
    void wr(uint32_t off, uint32_t val) {
        base[off >> 2] = val;
        __builtin_arm_dsb(0xf);
    }
    void close() {
        OSSafeReleaseNULL(map);
        base = nullptr;
    }
};

// Shared MXC + MMCX + MM1 RPMh multimedia voter and CSIPHY4 shared rail enabler (ldoi3/ldog3).
struct MmDomainVoter {
    Sm8750MmArc arc[2]{};  // 0=mxc.lvl, 1=mmcx.lvl
    uint32_t mm1Addr = 0;
    uint32_t ldoi3Addr = 0;
    uint32_t ldof1Addr = 0;
    uint32_t ldog3Addr = 0;
    bool lookedUp = false;
    bool active = false;
    bool mm1Active = false;
    int lastRc = 0;

    static uint32_t addrCb(void *ctx, unsigned r) {
        auto *self = static_cast<MmDomainVoter *>(ctx);
        if (r < 2u) return self->arc[r].addr;
        if (r == SM8750_MM_MM1) return self->mm1Addr;
        return 0u;
    }
    static int levelCb(void *ctx, unsigned r, uint32_t vlvl, uint32_t *hlvl) {
        auto *self = static_cast<MmDomainVoter *>(ctx);
        return r < 2u ? sm8750_mm_arc_level(&self->arc[r], vlvl, hlvl) : -3;
    }
    static int sendCb(void *, const Sm8750MmCmd *cmds, unsigned n) {
        if (!cmds || !n || n > 3u) return -22;
        sm8750_rpmh_cmd batch[3];
        for (unsigned i = 0; i < n; ++i) {
            if (!cmds[i].addr) return -22;
            batch[i] = {cmds[i].addr, cmds[i].data, 1u};
        }
        const int kr = sm8750_rpmh_write_batch(0u, batch, n);
        return kr == 0 ? 0 : kr == 6 ? -16 : kr == 49 ? -60 : -5;
    }
    static void sleepCb(void *, uint32_t ms) { IOSleep(ms); }
    static void reportCb(void *, uint32_t, uint32_t, uint32_t) {}

    bool ensureLookup() {
        if (lookedUp) return true;
        uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
        if (!copy) { lastRc = -12; return false; }
        MmioPage db{};
        if (!db.acquire(kCmdDbBase, kCmdDbBytes)) {
            IOFreeData(copy, kCmdDbBytes);
            lastRc = -19;
            return false;
        }
        for (uint32_t i = 0; i < kCmdDbBytes; i += 4u) {
            const uint32_t w = db.rd(i);
            memcpy(copy + i, &w, 4u);
        }
        db.close();
        int rc = sm8750_mm_cmd_db_arc(copy, kCmdDbBytes, "mxc.lvl", &arc[0]);
        if (!rc) rc = sm8750_mm_cmd_db_arc(copy, kCmdDbBytes, "mmcx.lvl", &arc[1]);
        if (!rc) rc = sm8750_mm_cmd_db(copy, kCmdDbBytes, "MM1", SM8750_MM_SLAVE_BCM, &mm1Addr, nullptr, nullptr);
        (void)sm8750_rpmh::cmdDbFind(copy, kCmdDbBytes, "ldoi3", &ldoi3Addr);
        (void)sm8750_rpmh::cmdDbFind(copy, kCmdDbBytes, "ldof1", &ldof1Addr);
        (void)sm8750_rpmh::cmdDbFind(copy, kCmdDbBytes, "ldog3", &ldog3Addr);
        IOFreeData(copy, kCmdDbBytes);
        if (rc || arc[0].addr == arc[1].addr || !mm1Addr) {
            lastRc = rc ? rc : -3;
            return false;
        }
        lookedUp = true;
        return true;
    }

    bool vote(bool on) {
        if (!ensureLookup()) return false;
        const Sm8750MmVotesOps ops = {this, addrCb, levelCb, sendCb, sleepCb, reportCb};
        Sm8750MmVotes mm{};
        mm.words = sm8750_mm_votes;
        mm.lock = &sm8750_mm_votes_owner;
        mm.tag = Sm8750MmTagCamera;
        mm.client = SM8750_MM_CAMERA;
        mm.floor[SM8750_MM_MMCX] = kCamMmcxFloor;
        mm.ops = &ops;
        const uint32_t need[SM8750_MM_RESOURCES] = {on ? kCamMxcNeed : 0u, on ? kCamMmcxNeed : 0u, 0u};
        lastRc = sm8750_mm_votes_update(&mm, (1u << SM8750_MM_MXC) | (1u << SM8750_MM_MMCX), need);
        if (lastRc == 0) active = on;
        return lastRc == 0;
    }

    bool voteMm1(bool on) {
        if (!ensureLookup()) return false;
        const Sm8750MmVotesOps ops = {this, addrCb, levelCb, sendCb, sleepCb, reportCb};
        Sm8750MmVotes mm{};
        mm.words = sm8750_mm_votes;
        mm.lock = &sm8750_mm_votes_owner;
        mm.tag = Sm8750MmTagCamera;
        mm.client = SM8750_MM_CAMERA;
        mm.floor[SM8750_MM_MMCX] = kCamMmcxFloor;
        mm.ops = &ops;
        const uint32_t need[SM8750_MM_RESOURCES] = {0u, 0u, on ? SM8750_MM_BCM_ON : 0u};
        lastRc = sm8750_mm_votes_update(&mm, (1u << SM8750_MM_MM1), need);
        if (lastRc == 0) mm1Active = on;
        return lastRc == 0;
    }

    // Shared CSIPHY rails: vote ON only, NEVER disable (ldoi3 shared w/ DSI, ldof1 shared w/ PCIe0 Wi-Fi).
    bool voteCsiphyRailsOn(bool isRear) {
        if (!ensureLookup()) return false;
        const uint32_t rail0p9 = isRear ? ldof1Addr : ldoi3Addr;
        if (!rail0p9 || !ldog3Addr) { lastRc = -19; return false; }
        auto enableOne = [&](uint32_t base, uint32_t mv) -> bool {
            const sm8750_rpmh_cmd cmds[3] = {
                {base + kVrmModeOff, kVrmModeHpm, 1u},
                {base + kVrmVoltageOff, mv, 1u},
                {base + kVrmEnableOff, 1u, 1u},
            };
            const int kr = sm8750_rpmh_write_batch(0u, cmds, 3u);
            lastRc = kr;
            return kr == 0;
        };
        return enableOne(rail0p9, 880u) && enableOne(ldog3Addr, 1200u);
    }
};

struct TlmmPin {
    MmioPage page;
    uint32_t origCfg = 0;
    uint32_t origIo = 0;
    uint32_t releasedCfg = 0;
    bool owned = false;

    uint32_t claimedBase(uint32_t func, uint32_t pull) const {
        uint32_t c = (origCfg & ~(0x3ffu | (1u << 12))) | ((func & 0xfu) << 2) | (pull & 3u);
        if (origCfg & (1u << 11)) c |= (1u << 12);
        return c;
    }
    bool acquire(unsigned gpio) {
        if (!page.acquire(kTlmmBase + uint64_t(gpio) * kTlmmStride, 4096u)) return false;
        origCfg = page.rd(0);
        origIo = page.rd(4) & 2u;
        releasedCfg = claimedBase(0u, 3u);
        owned = true;
        return true;
    }
    void setOpenDrainMux() {
        page.wr(4, 0);
        page.wr(0, releasedCfg);
    }
    void line(bool high) { page.wr(0, high ? releasedCfg : (releasedCfg | (1u << 9))); }
    bool high() const { return (page.rd(4) & 1u) != 0u; }
    void setOutput(bool level) {
        page.wr(4, level ? 2u : 0u);
        page.wr(0, claimedBase(0u, 0u) | (1u << 9));
    }
    void setFunc(uint32_t func) { page.wr(0, claimedBase(func, 0u)); }
    void restore() {
        if (!owned) return;
        page.wr(0, releasedCfg);
        page.wr(4, origIo);
        page.wr(0, origCfg);
    }
    void close() {
        if (owned) {
            restore();
            owned = false;
        }
        page.close();
    }
};

struct EldenCamHwOps {
    IOService *backlight = nullptr;
    MmDomainVoter mmVoter{};
    MmioPage gccXo;
    MmioPage gccMclkAhb;
    MmioPage camCc;
    MmioPage mclkCc;
    MmioPage csiphy4;
    MmioPage csidLite0;
    MmioPage tfeLite0;
    MmioPage appsSmmu;
    TlmmPin pinReset;
    TlmmPin pinMclk;
    TlmmPin pinSda;
    TlmmPin pinScl;
    BitI2c i2c;
    bool isRear = false;
    uint32_t mclkRcgCmd = kMclk4RcgCmd;
    uint32_t mclkRcgCfg = kMclk4RcgCfg;
    uint32_t mclkBranch = kMclk4Branch;
    bool acquired = false;
    bool c2Mapped = false;
    bool smmuHeld = false;
    bool camAhbChanged = false;
    bool xoChanged = false;
    bool ahbChanged = false;
    uint32_t origCamAhb = 0;
    uint32_t origXo = 0;
    uint32_t origAhb = 0;
    bool ccCritChanged[4] = {};
    bool titanOnFlag = false;
    uint32_t titanFound = 0;
    uint32_t origMclkCfg = 0;
    uint32_t origMclkBranch = 0;
    bool mclkRootForced = false;
    bool mclkActive = false;
    I2c lastI2c = I2c::ok;
    unsigned mclkFailSub = 0;
    uint32_t diagXo = 0, diagAhb = 0, diagCmd = 0, diagCfg = 0, diagBr = 0;

    bool acquire(IOService *bl, bool rear = false) {
        backlight = bl;
        isRear = rear;
        const unsigned mclkIdx = rear ? 3u : eldengc08a8::kMclkIndex;
        mclkRcgCmd = 0x4000u + 0x1cu * mclkIdx;
        mclkRcgCfg = mclkRcgCmd + 4u;
        mclkBranch = 0x4018u + 0x1cu * mclkIdx;
        if (!backlight) return false;
        if (!gccXo.acquire(kGccCamPage, 4096u) ||
            !gccMclkAhb.acquire(kGccMclkAhbPage, 4096u) ||
            !camCc.acquire(kCamCcBase, kCamCcSize) ||
            !mclkCc.acquire(kMclkCcBase, kMclkCcSize) ||
            !pinReset.acquire(rear ? eldens5kjns::kResetGpio : eldengc08a8::kResetGpio) ||
            !pinMclk.acquire(rear ? eldens5kjns::kMclkGpio : eldengc08a8::kMclkGpio) ||
            !pinSda.acquire(rear ? eldens5kjns::kSdaGpio : eldengc08a8::kSdaGpio) ||
            !pinScl.acquire(rear ? eldens5kjns::kSclGpio : eldengc08a8::kSclGpio)) {
            close();
            return false;
        }
        i2c.configure({this,
            [](void *ctx, bool high) { static_cast<EldenCamHwOps *>(ctx)->pinSda.line(high); },
            [](void *ctx, bool high) { static_cast<EldenCamHwOps *>(ctx)->pinScl.line(high); },
            [](void *ctx) { return static_cast<EldenCamHwOps *>(ctx)->pinSda.high(); },
            [](void *ctx) { return static_cast<EldenCamHwOps *>(ctx)->pinScl.high(); },
            spinDelayUs}, 3u, 2000u);
        acquired = true;
        return true;
    }

    bool acquireC2() {
        if (c2Mapped) return true;
        if (!csiphy4.acquire(isRear ? eldencamc2::kCsiphy3Base : eldencamc2::kCsiphy4Base, eldencamc2::kCsiphyBytes) ||
            !csidLite0.acquire(eldencamc2::kCsidLite0Base, eldencamc2::kCsidLiteBytes) ||
            !tfeLite0.acquire(eldencamc2::kTfeLite0Base, eldencamc2::kTfeLiteBytes) ||
            !appsSmmu.acquire(eldencamc2::kSmmuBase, eldencamc2::kSmmuBytes)) {
            closeC2();
            return false;
        }
        c2Mapped = true;
        return true;
    }

    void closeC2() {
        if (smmuHeld) {
            sm8750AppsSmmuRelease();
            smmuHeld = false;
        }
        appsSmmu.close();
        tfeLite0.close();
        csidLite0.close();
        csiphy4.close();
        c2Mapped = false;
    }

    void close() {
        closeC2();
        if (mclkActive || mmVoter.active) (void)setMclk(false);
        pinScl.close();
        pinSda.close();
        pinMclk.close();
        pinReset.close();
        mclkCc.close();
        camCc.close();
        gccMclkAhb.close();
        gccXo.close();
        acquired = false;
    }

    bool pollCleared(const MmioPage &p, uint32_t off, uint32_t mask, unsigned maxUs) {
        for (unsigned i = 0; i < maxUs; ++i) {
            if ((p.rd(off) & mask) == 0u) return true;
            spinDelayUs(nullptr, 1u);
        }
        return (p.rd(off) & mask) == 0u;
    }

    bool pollSet(const MmioPage &p, uint32_t off, uint32_t mask, unsigned maxUs) {
        for (unsigned i = 0; i < maxUs; ++i) {
            if ((p.rd(off) & mask) == mask) return true;
            spinDelayUs(nullptr, 1u);
        }
        return (p.rd(off) & mask) == mask;
    }

    bool setRails(bool on, uint8_t *outEn) {
        if (!backlight) return false;
        OSSymbol *sym = const_cast<OSSymbol *>(OSSymbol::withCString("EldenCameraPower"));
        if (!sym) return false;
        uint32_t en32 = 0xffu;
        const uint32_t mode = on ? (isRear ? 2u : 1u) : 0u;
        const IOReturn kr = backlight->callPlatformFunction(
            sym, true, reinterpret_cast<void *>(uintptr_t(mode)), &en32, nullptr, nullptr);
        sym->release();
        if (outEn) *outEn = uint8_t(en32 & 0xffu);
        return kr == kIOReturnSuccess;
    }
    bool readRailsEnable(uint8_t &outEn) { return setRails(false, &outEn); }

    bool voteCsiphyRailsOn() { return mmVoter.voteCsiphyRailsOn(isRear); }
    bool voteMm1(bool on)    { return mmVoter.voteMm1(on); }

    bool setHfAxi(bool on) {
        const bool locked = gccLockAcquire(&sm8750_gcc_vote_owner);
        const uint32_t v = gccXo.rd(kGccCamHfAxiOff);
        bool changed = false;
        if (on) {
            if (!(v & kCbcrEnable)) {
                gccXo.wr(kGccCamHfAxiOff, v | kCbcrEnable);
                changed = true;
            }
        } else {
            gccXo.wr(kGccCamHfAxiOff, v & ~kCbcrEnable);
            changed = true;
        }
        if (locked) gccLockRelease(&sm8750_gcc_vote_owner);
        return changed;
    }

    bool smmuLock(bool take) {
        if (take) {
            smmuHeld = sm8750AppsSmmuAcquire(kEldenCamTag);
            return smmuHeld;
        }
        if (smmuHeld) {
            sm8750AppsSmmuRelease();
            smmuHeld = false;
        }
        return true;
    }

    uint32_t rdCamCc(uint32_t off) const { return camCc.rd(off); }
    void wrCamCc(uint32_t off, uint32_t v) { camCc.wr(off, v); }
    uint32_t rdPhy(uint32_t off) const { return csiphy4.rd(off); }
    void wrPhy(uint32_t off, uint32_t v) { csiphy4.wr(off, v); }
    uint32_t rdCsid(uint32_t off) const { return csidLite0.rd(off); }
    void wrCsid(uint32_t off, uint32_t v) { csidLite0.wr(off, v); }
    uint32_t rdTfe(uint32_t off) const { return tfeLite0.rd(off); }
    void wrTfe(uint32_t off, uint32_t v) { tfeLite0.wr(off, v); }
    uint32_t rdSmmu(uint32_t off) const { return appsSmmu.rd(off); }
    void wrSmmu(uint32_t off, uint32_t v) { appsSmmu.wr(off, v); }

    bool setReset(bool high) {
        if (!pinReset.owned) return false;
        pinReset.setOutput(high);
        return true;
    }
    void releaseReset() { pinReset.restore(); }

    bool rcgSwitch(uint32_t cfg) {
        constexpr uint32_t kRcgRootEn = 1u << 1;
        constexpr uint32_t kRcgRootOff = 1u << 31;
        constexpr uint32_t kRcgUpdate = 1u << 0;
        constexpr uint32_t kRcgCfgMask = 0x1fu | (7u << 8) | (3u << 12) | (1u << 20);
        mclkCc.wr(mclkRcgCmd, mclkCc.rd(mclkRcgCmd) | kRcgRootEn);
        bool ok = pollCleared(mclkCc, mclkRcgCmd, kRcgRootOff, 500u);
        if (ok) {
            const uint32_t oldCfg = mclkCc.rd(mclkRcgCfg);
            mclkCc.wr(mclkRcgCfg, (oldCfg & ~kRcgCfgMask) | (cfg & kRcgCfgMask));
            mclkCc.wr(mclkRcgCmd, mclkCc.rd(mclkRcgCmd) | kRcgUpdate);
            ok = pollCleared(mclkCc, mclkRcgCmd, kRcgUpdate, 500u);
        }
        mclkCc.wr(mclkRcgCmd, mclkCc.rd(mclkRcgCmd) & ~kRcgRootEn);
        return ok;
    }

    void snapshotMclk(unsigned sub) {
        mclkFailSub = sub;
        diagXo = gccXo.rd(kGccCamXoOff);
        diagAhb = gccMclkAhb.rd(kGccMclkAhbOff);
        if (sub >= 3u) {
            diagCmd = mclkCc.rd(mclkRcgCmd);
            diagCfg = mclkCc.rd(mclkRcgCfg);
            diagBr = mclkCc.rd(mclkBranch);
        }
    }

    bool titanUp() {
        const uint32_t crit[4] = {kCcDrvAhb, kCcDrvXo, kCcGdscClk, kCcSleepClk};
        for (unsigned i = 0; i < 4u; ++i) {
            const uint32_t v = camCc.rd(crit[i]);
            if ((v & kCbcrEnable) && !(v & kCbcrClkOff)) continue;
            ccCritChanged[i] = true;
            camCc.wr(crit[i], v | kCbcrEnable);
            if (!pollCleared(camCc, crit[i], kCbcrClkOff, 500u)) return false;
        }
        const uint32_t v = camCc.rd(kGdscTitanTop);
        if ((v & kGdscPwrOn) && !(v & kGdscCollapse)) return true;
        titanFound = v;
        titanOnFlag = true;
        const uint32_t init = (v & ~(kGdscHwControl | kGdscSwOverride | kGdscWaitMask)) | kGdscWaitValues;
        camCc.wr(kGdscTitanTop, init);
        camCc.wr(kGdscTitanTop, init & ~kGdscCollapse);
        if (!pollSet(camCc, kGdscTitanTop + kGdscCfg, kGdscCfgUpDone, 2000u) || !(camCc.rd(kGdscTitanTop) & kGdscPwrOn))
            return false;
        spinDelayUs(nullptr, 2u);
        camCc.wr(kGdscTitanTop, camCc.rd(kGdscTitanTop) | kGdscRetainFf);
        return true;
    }

    void titanDown() {
        if (titanOnFlag) {
            camCc.wr(kGdscTitanTop, camCc.rd(kGdscTitanTop) | kGdscCollapse);
            (void)pollSet(camCc, kGdscTitanTop + kGdscCfg, kGdscCfgDownDone, 2000u);
            if (titanFound & kGdscCollapse) camCc.wr(kGdscTitanTop, titanFound);
            titanOnFlag = false;
        }
        const uint32_t crit[4] = {kCcDrvAhb, kCcDrvXo, kCcGdscClk, kCcSleepClk};
        for (int i = 3; i >= 0; --i) {
            if (ccCritChanged[i]) {
                camCc.wr(crit[i], camCc.rd(crit[i]) & ~kCbcrEnable);
                (void)pollSet(camCc, crit[i], kCbcrClkOff, 500u);
                ccCritChanged[i] = false;
            }
        }
    }

    bool setMclk(bool on) {
        if (!acquired) return false;
        if (on) {
            if (!mmVoter.vote(true)) { snapshotMclk(1u); return false; }
            origCamAhb = gccXo.rd(kGccCamAhbOff);
            if (!(origCamAhb & kCbcrEnable)) {
                gccXo.wr(kGccCamAhbOff, origCamAhb | kCbcrEnable);
                camAhbChanged = true;
                if (!(origCamAhb & kCbcrHwCtl) && !pollCleared(gccXo, kGccCamAhbOff, kCbcrClkOff, 500u)) {
                    snapshotMclk(21u); (void)setMclk(false); return false;
                }
            }
            origXo = gccXo.rd(kGccCamXoOff);
            if (!(origXo & kCbcrEnable)) {
                gccXo.wr(kGccCamXoOff, origXo | kCbcrEnable);
                xoChanged = true;
                if (!(origXo & kCbcrHwCtl) && !pollCleared(gccXo, kGccCamXoOff, kCbcrClkOff, 500u)) {
                    snapshotMclk(2u); (void)setMclk(false); return false;
                }
            }
            origAhb = gccMclkAhb.rd(kGccMclkAhbOff);
            if (!(origAhb & kCbcrEnable)) {
                gccMclkAhb.wr(kGccMclkAhbOff, origAhb | kCbcrEnable);
                ahbChanged = true;
                if (!(origAhb & kCbcrHwCtl) && !pollCleared(gccMclkAhb, kGccMclkAhbOff, kCbcrClkOff, 500u)) {
                    snapshotMclk(3u); (void)setMclk(false); return false;
                }
            }
            if (!titanUp()) { snapshotMclk(35u); (void)setMclk(false); return false; }
            constexpr uint32_t kMclkSleep = 0x40f8u;
            const uint32_t slp = mclkCc.rd(kMclkSleep);
            if (!(slp & kCbcrEnable)) {
                mclkCc.wr(kMclkSleep, slp | kCbcrEnable);
                (void)pollCleared(mclkCc, kMclkSleep, kCbcrClkOff, 500u);
            }
            origMclkCfg = mclkCc.rd(mclkRcgCfg);
            origMclkBranch = mclkCc.rd(mclkBranch);
            if (!rcgSwitch(1u)) { snapshotMclk(4u); (void)setMclk(false); return false; }
            mclkCc.wr(mclkBranch, origMclkBranch | kCbcrEnable);
            if (!pollCleared(mclkCc, mclkBranch, kCbcrClkOff, 500u)) {
                mclkCc.wr(mclkRcgCmd, mclkCc.rd(mclkRcgCmd) | (1u << 1));
                mclkRootForced = true;
                if (!pollCleared(mclkCc, mclkBranch, kCbcrClkOff, 500u)) {
                    snapshotMclk(5u); (void)setMclk(false); return false;
                }
            }
            pinMclk.setFunc(1u);
            mclkActive = true;
            snapshotMclk(0u);
            return true;
        }
        pinMclk.restore();
        if (mclkActive || mclkRootForced) {
            mclkCc.wr(mclkBranch, origMclkBranch & ~kCbcrEnable);
            spinDelayUs(nullptr, 50u);
            if (mclkRootForced) {
                mclkCc.wr(mclkRcgCmd, mclkCc.rd(mclkRcgCmd) & ~(1u << 1));
                mclkRootForced = false;
            }
            (void)rcgSwitch(origMclkCfg);
            mclkActive = false;
        }
        titanDown();
        if (ahbChanged)    { gccMclkAhb.wr(kGccMclkAhbOff, origAhb); ahbChanged = false; }
        if (xoChanged)     { gccXo.wr(kGccCamXoOff, origXo); xoChanged = false; }
        if (camAhbChanged) { gccXo.wr(kGccCamAhbOff, origCamAhb); camAhbChanged = false; }
        if (mmVoter.active) (void)mmVoter.vote(false);
        return true;
    }

    bool readReg16(uint8_t addr, uint16_t reg, uint16_t &outVal) {
        pinSda.setOpenDrainMux();
        pinScl.setOpenDrainMux();
        spinDelayUs(nullptr, 15u);
        const uint8_t tx[2] = {uint8_t(reg >> 8), uint8_t(reg & 0xffu)};
        uint8_t rx[2] = {0, 0};
        lastI2c = i2c.writeRead(addr, tx, 2u, rx, 2u);
        pinSda.restore();
        pinScl.restore();
        if (lastI2c != I2c::ok) return false;
        outVal = uint16_t((uint16_t(rx[0]) << 8) | rx[1]);
        return true;
    }

    bool writeReg8Batch(uint8_t addr, const eldengc08a8::Reg8 *regs, size_t count) {
        if (!regs || !count) return true;
        pinSda.setOpenDrainMux();
        pinScl.setOpenDrainMux();
        spinDelayUs(nullptr, 15u);
        bool ok = true;
        for (size_t i = 0; i < count; ++i) {
            const uint8_t tx[3] = {uint8_t(regs[i].reg >> 8), uint8_t(regs[i].reg & 0xffu), regs[i].val};
            lastI2c = i2c.write(addr, tx, 3u);
            if (lastI2c != I2c::ok) {
                spinDelayUs(nullptr, 50u);
                lastI2c = i2c.write(addr, tx, 3u);
            }
            if (lastI2c != I2c::ok) {
                ok = false;
                break;
            }
        }
        pinSda.restore();
        pinScl.restore();
        return ok;
    }

    bool writeReg16Batch(uint8_t addr, const eldens5kjns::Reg16 *regs, size_t count) {
        if (!regs || !count) return true;
        pinSda.setOpenDrainMux();
        pinScl.setOpenDrainMux();
        spinDelayUs(nullptr, 15u);
        bool ok = true;
        for (size_t i = 0; i < count; ++i) {
            const uint8_t tx[4] = {
                uint8_t(regs[i].reg >> 8), uint8_t(regs[i].reg & 0xffu),
                uint8_t(regs[i].val >> 8), uint8_t(regs[i].val & 0xffu),
            };
            lastI2c = i2c.write(addr, tx, 4u);
            if (lastI2c != I2c::ok) {
                spinDelayUs(nullptr, 50u);
                lastI2c = i2c.write(addr, tx, 4u);
            }
            if (lastI2c != I2c::ok) {
                ok = false;
                break;
            }
        }
        pinSda.restore();
        pinScl.restore();
        return ok;
    }

    bool dmaAlloc(uint64_t bytes, eldencamc2::DmaBuf &d) {
        d = eldencamc2::DmaBuf{};
        if (!bytes || bytes > eldencamc2::kMaxArenaBytes || (bytes & (eldencamc2::kIovaPageBytes - 1u))) return false;
        const uint32_t pageCount = uint32_t(bytes / eldencamc2::kIovaPageBytes);
        const unsigned tablePages = eldencamc2::tablePagesForRange(eldencamc2::kIovaWindowBase, uint32_t(bytes));
        if (!tablePages || tablePages > eldencamc2::kMaxTablePages) return false;

        IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, IOOptionBits(kIODirectionInOut), bytes, kDmaPhysicalMask);
        if (!buf || buf->getLength() < bytes) {
            if (buf) buf->release();
            return false;
        }
        if (buf->prepare() != kIOReturnSuccess) {
            buf->release();
            return false;
        }
        d.bufCookie = buf;
        d.bytes = bytes;
        d.cpu = static_cast<uint8_t *>(buf->getBytesNoCopy());
        d.pagePas = static_cast<uint64_t *>(IOMallocData(uint64_t(pageCount) * sizeof(uint64_t)));
        if (!d.cpu || !d.pagePas) { dmaFree(d); return false; }
        d.pageCount = pageCount;

        for (uint32_t i = 0; i < pageCount;) {
            IOByteCount segLen = 0;
            const uint64_t segPa = buf->getPhysicalSegment(uint64_t(i) * eldencamc2::kIovaPageBytes, &segLen, kIOMemoryMapperNone);
            if (!segPa || (segPa & 0xfffu) || segLen < eldencamc2::kIovaPageBytes) { dmaFree(d); return false; }
            uint32_t run = uint32_t(segLen / eldencamc2::kIovaPageBytes);
            if (run > pageCount - i) run = pageCount - i;
            for (uint32_t k = 0; k < run; ++k) {
                const uint64_t pa = segPa + uint64_t(k) * eldencamc2::kIovaPageBytes;
                if (pa >= eldencamc2::kWmAddressLimit || !pmap_valid_address(pa)) { dmaFree(d); return false; }
                d.pagePas[i + k] = pa;
            }
            i += run;
        }

        const uint64_t tableBytes = uint64_t(tablePages) * eldencamc2::kIovaPageBytes;
        IOBufferMemoryDescriptor *tmem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, IOOptionBits(kIODirectionInOut), tableBytes, kDmaPhysicalMask);
        if (!tmem || tmem->getLength() < tableBytes) {
            if (tmem) tmem->release();
            dmaFree(d);
            return false;
        }
        if (tmem->prepare() != kIOReturnSuccess) {
            tmem->release();
            dmaFree(d);
            return false;
        }
        d.tblCookie = tmem;
        d.tableBytes = tableBytes;
        d.tablePages = tablePages;
        d.tables = static_cast<uint64_t *>(tmem->getBytesNoCopy());
        if (!d.tables) { dmaFree(d); return false; }
        for (unsigned i = 0; i < tablePages; ++i) {
            IOByteCount tlen = 0;
            const uint64_t tpa = tmem->getPhysicalSegment(uint64_t(i) * eldencamc2::kIovaPageBytes, &tlen, kIOMemoryMapperNone);
            if (!tpa || (tpa & 0xfffu) || tlen < eldencamc2::kIovaPageBytes ||
                tpa >= eldencamc2::kWmAddressLimit || !pmap_valid_address(tpa)) {
                dmaFree(d);
                return false;
            }
            d.tablePagePa[i] = tpa;
        }
        return true;
    }

    void dmaFree(eldencamc2::DmaBuf &d) {
        if (auto *buf = static_cast<IOBufferMemoryDescriptor *>(d.bufCookie)) {
            buf->complete();
            buf->release();
        }
        if (auto *tmem = static_cast<IOBufferMemoryDescriptor *>(d.tblCookie)) {
            tmem->complete();
            tmem->release();
        }
        if (d.pagePas) IOFreeData(d.pagePas, uint64_t(d.pageCount) * sizeof(uint64_t));
        d = eldencamc2::DmaBuf{};
    }

    void cacheClean(const void *p, uint64_t n)      { cacheCivacRange(p, n); }
    void cacheInvalidate(const void *p, uint64_t n) { cacheCivacRange(p, n); }

    uint64_t nowUs() const {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000ULL;
    }
    uint64_t hostTicks() const { return mach_absolute_time(); }
    void udelay(unsigned us) {
        if (us >= 2000u) IOSleep((us + 999u) / 1000u);
        else spinDelayUs(nullptr, us);
    }
    void msleep(unsigned ms) { IOSleep(ms); }
    void delayUs(unsigned us) {
        if (us >= 1000u) IOSleep(us / 1000u);
        const unsigned rem = us % 1000u;
        if (rem) spinDelayUs(nullptr, rem);
    }

    // --- Live ABI v2 callbacks ---
    bool liveCancelled() const {
        if (!gServeLock) return true;
        IOLockLock(gServeLock);
        const bool stop = gLiveStop || gSuspended;
        IOLockUnlock(gServeLock);
        return stop;
    }

    void liveFrame(const uint8_t *buf, uint32_t bytes, uint32_t exposure, uint32_t gain,
                   uint64_t sequence, uint64_t sofTicks, uint64_t missing) {
        if (!gServeLock) return;
        IOLockLock(gServeLock);
        gLiveStatus.dropped += missing;
        if (gLiveStop || gSuspended || !gLiveMemory) {
            IOLockUnlock(gServeLock);
            return;
        }
        unsigned slot = 0;
        while (slot < kSm8750CameraSlots && gSlotState[slot] != kSlotFree) ++slot;
        if (slot == kSm8750CameraSlots || !bytes || bytes > kSm8750CameraSlotBytes) {
            ++gLiveStatus.dropped;
            IOLockUnlock(gServeLock);
            return;
        }
        auto *base = static_cast<uint8_t *>(gLiveMemory->getBytesNoCopy());
        gSlotState[slot] = kSlotWriting;
        IOLockUnlock(gServeLock);

        memcpy(base + uint64_t(slot) * kSm8750CameraSlotBytes, buf, bytes);

        IOLockLock(gServeLock);
        if (gLiveStop || gSuspended) {
            gSlotState[slot] = kSlotFree;
        } else {
            const bool rear = (gLiveSensor == kSm8750CameraRear);
            gSlots[slot] = {
                kSm8750CameraLiveVersion,
                gLiveSensor,
                slot,
                rear ? eldens5kjns::kWidth : eldengc08a8::kWidth,
                rear ? eldens5kjns::kHeight : eldengc08a8::kHeight,
                rear ? eldens5kjns::kRaw10Stride : eldengc08a8::kRaw10Stride,
                rear ? uint32_t(kSm8750CameraGRBG) : uint32_t(kSm8750CameraRGGB),
                rear ? eldens5kjns::kBlack : eldencamc2::kGc08a8Black,
                exposure,
                gain,
                rear ? eldens5kjns::kGainMin : eldencamc2::kGc08a8GainMin,
                bytes,
                sequence,
                sofTicks,
                gLiveStatus.dropped,
            };
            gSlotState[slot] = kSlotReady;
            gLiveStatus.state = kSm8750CameraStreaming;
            if (++gLiveStatus.produced == 1u) {
                IOLog("EldenCamLive: first RAW10 frame sensor=%u seq=%llu bytes=%u exp=%u gain=%u\n",
                      gLiveSensor, (unsigned long long)sequence, bytes, exposure, gain);
            }
            IOLockWakeup(gServeLock, &gLiveStatus, false);
        }
        IOLockUnlock(gServeLock);
    }
};

}  // namespace

// ------------------------------------------------------------------------------------------------ Service
class Sm8750Camera : public IOService {
    OSDeclareDefaultStructors(Sm8750Camera)
    bool pmJoined = false;
    bool runC2Flag = false;
    bool exportThumbFlag = false;
    IOService *backlightRef = nullptr;
    static void workerEntry(void *arg, wait_result_t);
    void runBringupAndServe();
    void serveLiveSession(uint32_t sensor, uint32_t antiBandingHz);
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
};
OSDefineMetaClassAndStructors(Sm8750Camera, IOService)

void Sm8750Camera::workerEntry(void *arg, wait_result_t) {
    auto *self = static_cast<Sm8750Camera *>(arg);
    self->runBringupAndServe();
    self->release();
}

void Sm8750Camera::serveLiveSession(uint32_t sensor, uint32_t antiBandingHz) {
    IOLockLock(gSequenceLock);
    IOLockLock(gServeLock);
    const bool cancelled = gLiveStop || gSuspended;
    IOLockUnlock(gServeLock);

    eldencamc2::CaptureResult res{};
    bool ran = false;

    if (!cancelled && backlightRef) {
        auto *hw = static_cast<EldenCamHwOps *>(IOMallocData(sizeof(EldenCamHwOps)));
        if (hw) {
            memset(hw, 0, sizeof(EldenCamHwOps));
            hw->lastI2c = I2c::ok;
            const bool rear = (sensor == kSm8750CameraRear);
            if (hw->acquire(backlightRef, rear) && hw->acquireC2()) {
                IOLog("EldenCamLive: session start sensor=%u antiBandingHz=%u\n", sensor, antiBandingHz);
                const auto spec = rear ? eldencamc2::rearSpec() : eldencamc2::frontSpec();
                res = eldencamc2::runLiveSensor(*hw, spec, antiBandingHz);
                ran = true;
            } else {
                res.failedStepCode = 99u;
                res.error = "mmio_acquire";
            }
            hw->close();
            IOFreeData(hw, sizeof(EldenCamHwOps));
        } else {
            res.failedStepCode = 98u;
            res.error = "oom";
        }
    }

    IOLockLock(gServeLock);
    gLiveStatus.cleanOff = !ran || res.cleanOff;
    gLiveStatus.failedStep = ran ? res.failedStepCode : 0u;
    gLiveStatus.guardFault = ran && res.guardFault ? 1u : 0u;
    gLiveStatus.smmuFault = ran ? (res.fault.fsr & eldencamc2::smmu::kFsrFaults) : 0u;
    gLiveStatus.aeSamples = ran ? res.aeSamples : 0u;
    gLiveStatus.state = (!ran || res.ok) ? kSm8750CameraStopped : kSm8750CameraFailed;
    if (!gLiveStatus.cleanOff || gLiveStatus.guardFault || gLiveStatus.smmuFault) gHardwareUnsafe = true;
    IOLog("EldenCamLive: session stop sensor=%u state=%u clean=%u guard=%u smmu=%08x produced=%llu dropped=%llu ae=%u end=0x%02x leak=%u err=%s\n",
          sensor, gLiveStatus.state, gLiveStatus.cleanOff, gLiveStatus.guardFault, gLiveStatus.smmuFault,
          (unsigned long long)gLiveStatus.produced, (unsigned long long)gLiveStatus.dropped,
          gLiveStatus.aeSamples, res.wl2868cEndEnable, res.zeroLeak ? 1u : 0u, res.error);
    IOBufferMemoryDescriptor *mem = gLiveMemory;
    gLiveMemory = nullptr;
    gLiveActive = false;
    IOLockWakeup(gServeLock, &gLiveStatus, false);
    IOLockUnlock(gServeLock);

    IOLockUnlock(gSequenceLock);
    if (mem) mem->release();
}

void Sm8750Camera::runBringupAndServe() {
    OSDictionary *match = IOService::serviceMatching("ErhaiBacklight");
    IOService *bl = match ? IOService::waitForMatchingService(match, 10ULL * kSecondScale) : nullptr;
    OSSafeReleaseNULL(match);
    if (!bl) {
        setProperty("EldenCamC1Error", "backlight_timeout");
        IOLog("EldenCameraGC08A8: C1 probe aborted (ErhaiBacklight not ready)\n");
        return;
    }
    backlightRef = bl;

    bool c2Passed = false;
    IOLockLock(gSequenceLock);
    {
        auto *hw = static_cast<EldenCamHwOps *>(IOMallocData(sizeof(EldenCamHwOps)));
        if (!hw) {
            setProperty("EldenCamC1Error", "oom");
        } else {
            memset(hw, 0, sizeof(EldenCamHwOps));
            hw->lastI2c = I2c::ok;
            if (!hw->acquire(bl)) {
                setProperty("EldenCamC1Error", "hw_acquire");
                IOLog("EldenCameraGC08A8: C1 probe failed to acquire MMIO/TLMM\n");
            } else {
                // Phase C1: 10-cycle zero-leak probe
                const eldengc08a8::ProbeSummary sum = eldengc08a8::probeCycles(*hw, 10u);
                const unsigned lastI2cCode = static_cast<unsigned>(hw->lastI2c);
                char diag[160];
                snprintf(diag, sizeof(diag), "sub=%u mmrc=%d xo=%08x ahb=%08x cmd=%08x cfg=%08x br=%08x",
                         hw->mclkFailSub, hw->mmVoter.lastRc, hw->diagXo, hw->diagAhb, hw->diagCmd, hw->diagCfg, hw->diagBr);

                setProperty("EldenCamFrontChipID", uint64_t(sum.lastChipId), 32);
                setProperty("EldenCamC1CyclesPass", uint64_t(sum.passed), 32);
                setProperty("EldenCamC1CyclesTotal", uint64_t(sum.total), 32);
                setProperty("EldenCamWl2868cEndEnable", uint64_t(sum.endEnable), 32);
                setProperty("EldenCamWl2868cZeroLeak", sum.zeroLeak ? kOSBooleanTrue : kOSBooleanFalse);
                setProperty("EldenCamC1LastI2c", uint64_t(lastI2cCode), 32);
                setProperty("EldenCamC1Error", sum.lastError);
                setProperty("EldenCamMclkDiag", diag);

                IOLog("EldenCameraGC08A8: C1 probe pass=%u/%u id=0x%04x end_en=0x%02x zero_leak=%u i2c=%u err=%s (%s)\n",
                      sum.passed, sum.total, sum.lastChipId, sum.endEnable,
                      sum.zeroLeak ? 1u : 0u, lastI2cCode, sum.lastError, diag);

                // Phase C2: bounded 3-frame RAW10 DMA capture
                if (runC2Flag && sum.passed == sum.total && sum.zeroLeak) {
                    if (!hw->acquireC2()) {
                        setProperty("EldenCamC2Ok", kOSBooleanFalse);
                        setProperty("EldenCamC2Error", "c2_mmio_acquire");
                        IOLog("EldenCamC2: failed to map CAMSS/SMMU MMIO\n");
                    } else {
                        uint8_t *thumb = exportThumbFlag ? static_cast<uint8_t *>(IOMallocData(eldencamc2::kThumbBytes)) : nullptr;
                        if (thumb) memset(thumb, 0, eldencamc2::kThumbBytes);
                        const eldencamc2::CaptureResult c2 = eldencamc2::runCaptureC2(*hw, thumb, 3u);
                        c2Passed = c2.ok && c2.cleanOff && c2.zeroLeak;

                        char meanStr[64], rangeStr[64], irqStr[160], firstHex[48];
                        snprintf(meanStr, sizeof(meanStr), "%u/%u/%u/%u",
                                 c2.stats.bayerMean[0], c2.stats.bayerMean[1], c2.stats.bayerMean[2], c2.stats.bayerMean[3]);
                        snprintf(rangeStr, sizeof(rangeStr), "%u..%u/%u..%u",
                                 c2.stats.bayerMin[0], c2.stats.bayerMax[0], c2.stats.bayerMin[1], c2.stats.bayerMax[1]);
                        snprintf(irqStr, sizeof(irqStr), "top=%08x buf=%08x rx=%08x rdi=%08x phy0=%08x phy1=%08x",
                                 c2.topOr, c2.bufOr, c2.rxOr, c2.rdiOr, c2.phyStatus0, c2.phyStatus1);
                        for (unsigned i = 0; i < 16u; ++i) {
                            snprintf(firstHex + i * 2u, sizeof(firstHex) - i * 2u, "%02x", c2.stats.firstBytes[i]);
                        }

                        setProperty("EldenCamC2Ok", c2.ok ? kOSBooleanTrue : kOSBooleanFalse);
                        setProperty("EldenCamC2CleanOff", c2.cleanOff ? kOSBooleanTrue : kOSBooleanFalse);
                        setProperty("EldenCamC2Quarantined", c2.quarantined ? kOSBooleanTrue : kOSBooleanFalse);
                        setProperty("EldenCamC2Frames", uint64_t(c2.frames), 32);
                        setProperty("EldenCamC2Sof", uint64_t(c2.sof), 32);
                        setProperty("EldenCamC2Eof", uint64_t(c2.eof), 32);
                        setProperty("EldenCamC2FirstFrameMs", uint64_t(c2.firstFrameMs), 32);
                        setProperty("EldenCamC2IntervalMs", uint64_t(c2.lastIntervalMs), 32);
                        setProperty("EldenCamC2CsidVer", uint64_t(c2.csidVersion), 32);
                        setProperty("EldenCamC2TfeVer", uint64_t(c2.tfeVersion), 32);
                        setProperty("EldenCamC2PhyVer", uint64_t(c2.phyVersion), 32);
                        setProperty("EldenCamC2Settle", uint64_t(c2.settle), 32);
                        setProperty("EldenCamC2SmmuSlot", uint64_t(c2.smmuSlot), 32);
                        setProperty("EldenCamC2SmmuBank", uint64_t(c2.smmuBank), 32);
                        setProperty("EldenCamC2SmmuFsr", uint64_t(c2.fault.fsr), 32);
                        setProperty("EldenCamC2GuardOk", c2.stats.guardOk ? kOSBooleanTrue : kOSBooleanFalse);
                        setProperty("EldenCamC2NonZero", uint64_t(c2.stats.nonZeroBytes), 32);
                        setProperty("EldenCamC2BayerMean", meanStr);
                        setProperty("EldenCamC2BayerRange", rangeStr);
                        setProperty("EldenCamC2First16", firstHex);
                        setProperty("EldenCamC2Wl2868cEndEnable", uint64_t(c2.wl2868cEndEnable), 32);
                        setProperty("EldenCamC2ZeroLeak", c2.zeroLeak ? kOSBooleanTrue : kOSBooleanFalse);
                        setProperty("EldenCamC2RegWrites", uint64_t(c2.regWriteCount), 32);
                        setProperty("EldenCamC2Step", c2.step);
                        setProperty("EldenCamC2Error", c2.error);
                        setProperty("EldenCamC2IrqDiag", irqStr);
                        if (thumb && c2.thumbValid && c2.stats.guardOk) {
                            if (OSData *td = OSData::withBytes(thumb, eldencamc2::kThumbBytes)) {
                                setProperty("EldenCamC2ThumbRgb", td);
                                td->release();
                            }
                        }
                        if (thumb) IOFreeData(thumb, eldencamc2::kThumbBytes);

                        IOLog("EldenCamC2: ok=%u clean=%u frames=%u sof=%u eof=%u firstMs=%u ivMs=%u nz=%u mean=%s guard=%u fsr=%08x end=0x%02x leak=%u step=%s err=%s (%s)\n",
                              c2.ok ? 1u : 0u, c2.cleanOff ? 1u : 0u, c2.frames, c2.sof, c2.eof,
                              c2.firstFrameMs, c2.lastIntervalMs, c2.stats.nonZeroBytes, meanStr,
                              c2.stats.guardOk ? 1u : 0u, c2.fault.fsr, c2.wl2868cEndEnable,
                              c2.zeroLeak ? 1u : 0u, c2.step, c2.error, irqStr);
                    }
                }
                hw->close();
            }
            // Rear S5KJNS Phase R1 probe (3 cycles -> 0x38ee + zero-leak); non-fatal to front camera
            if (c2Passed) {
                memset(hw, 0, sizeof(EldenCamHwOps));
                hw->lastI2c = I2c::ok;
                if (hw->acquire(bl, true)) {
                    const auto r1 = eldens5kjns::probeRear(*hw, 3u);
                    setProperty("EldenCamRearSensor", "S5KJNS");
                    setProperty("EldenCamRearAddr", uint64_t(eldens5kjns::kI2cAddr), 32);
                    setProperty("EldenCamRearProbeOk", r1.ok ? kOSBooleanTrue : kOSBooleanFalse);
                    setProperty("EldenCamRearChipId", uint64_t(r1.chipId), 32);
                    setProperty("EldenCamRearCyclesPass", uint64_t(r1.cyclesPassed), 32);
                    setProperty("EldenCamRearWl2868cEndEnable", uint64_t(r1.wl2868cEndEnable), 32);
                    setProperty("EldenCamRearZeroLeak", r1.zeroLeak ? kOSBooleanTrue : kOSBooleanFalse);
                    setProperty("EldenCamRearError", r1.error);
                    IOLog("EldenCameraS5KJNS: R1 probe ok=%u id=0x%04x cycles=%u/%u end=0x%02x leak=%u err=%s\n",
                          r1.ok ? 1u : 0u, r1.chipId, r1.cyclesPassed, r1.cyclesAttempted,
                          r1.wl2868cEndEnable, r1.zeroLeak ? 1u : 0u, r1.error);
                    if (r1.ok && r1.zeroLeak) {
                        IOLockLock(gServeLock);
                        gRearReady = true;
                        IOLockUnlock(gServeLock);
                    }
                    hw->close();
                } else {
                    setProperty("EldenCamRearError", "mmio_acquire");
                }
            }
            IOFreeData(hw, sizeof(EldenCamHwOps));
        }
    }
    IOLockUnlock(gSequenceLock);

    // Phase C3: persistent on-demand live ABI v2 worker (powered 100% down between client sessions)
    if (!runC2Flag || !c2Passed) {
        backlightRef = nullptr;
        bl->release();
        return;
    }

    IOLockLock(gServeLock);
    gServing = true;
    IOLockUnlock(gServeLock);
    setProperty("EldenCamPhase", "C3");
    setProperty("EldenCamLiveReady", kOSBooleanTrue);
    IOLog("EldenCamLive: ready for ABI v2 CMIO clients (front GC08A8 3264x2448 RGGB10 30fps)\n");

    for (;;) {
        IOLockLock(gServeLock);
        while (!gLiveActive) IOLockSleep(gServeLock, &gLiveActive, THREAD_UNINT);
        const uint32_t sensor = gLiveSensor;
        const uint32_t antiBandingHz = gLiveAntiBandingHz;
        IOLockUnlock(gServeLock);
        serveLiveSession(sensor, antiBandingHz);
    }
}

bool Sm8750Camera::start(IOService *provider) {
    uint32_t camMode = 0;
    PE_parse_boot_argn("elden-cam", &camMode, sizeof(camMode));
    if (camMode != 1u) return false;
    uint32_t c2Mode = 0;
    PE_parse_boot_argn("elden-cam-c2", &c2Mode, sizeof(c2Mode));
    runC2Flag = (c2Mode == 1u);
    uint32_t thumbMode = 0;
    PE_parse_boot_argn("elden-cam-c2-thumb", &thumbMode, sizeof(thumbMode));
    exportThumbFlag = (thumbMode == 1u);
    if (!IOService::start(provider)) return false;

    setProperty("EldenCamPhase", runC2Flag ? "C2" : "C1");
    setProperty("EldenCamFrontSensor", "GC08A8");
    setProperty("EldenCamFrontAddr", uint64_t(eldengc08a8::kI2cAddr), 32);
    setProperty("EldenCamFrontMclkHz", uint64_t(eldengc08a8::kMclkHz), 32);
    if (runC2Flag) setProperty("IOUserClientClass", "Sm8750CameraUserClient");

    gSequenceLock = IOLockAlloc();
    gServeLock = IOLockAlloc();
    if (!gSequenceLock || !gServeLock) {
        if (gSequenceLock) { IOLockFree(gSequenceLock); gSequenceLock = nullptr; }
        if (gServeLock) { IOLockFree(gServeLock); gServeLock = nullptr; }
        setProperty("EldenCamC1Error", "lock_alloc");
        return false;
    }

    static IOPMPowerState states[2] = {
        {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    PMinit();
    pmJoined = true;
    if (auto *plat = IOService::getPlatform()) plat->PMRegisterDevice(provider, this);
    if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) changePowerStateTo(1);
    registerService();

    retain();
    thread_t th = nullptr;
    if (kernel_thread_start(workerEntry, this, &th) == KERN_SUCCESS) {
        thread_set_thread_name(th, runC2Flag ? "EldenCamLive" : "EldenCamC1");
        thread_deallocate(th);
    } else {
        release();
        setProperty("EldenCamC1Error", "thread_start");
    }
    return true;
}

IOReturn Sm8750Camera::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    const bool off = (powerStateOrdinal == 0u);
    if (gServeLock) {
        IOLockLock(gServeLock);
        gSuspended = off;
        if (off && gLiveActive) cancelLiveLocked();
        IOLockUnlock(gServeLock);
    }
    if (off && gSequenceLock) {
        // Wait for any active camera stream to complete full zero-leak teardown before s2idle.
        IOLockLock(gSequenceLock);
        IOLockUnlock(gSequenceLock);
    }
    return kIOPMAckImplied;
}

void Sm8750Camera::stop(IOService *provider) {
    if (gServeLock) {
        IOLockLock(gServeLock);
        gSuspended = true;
        if (gLiveActive) cancelLiveLocked();
        IOLockUnlock(gServeLock);
    }
    if (pmJoined) {
        pmJoined = false;
        PMstop();
    }
    IOService::stop(provider);
}

// ------------------------------------------------------------------------------------------------ UserClient (ABI v2)
class Sm8750CameraUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Sm8750CameraUserClient)
    IOBufferMemoryDescriptor *ring_ = nullptr;
    task_t owningTask_ = nullptr;
    uint64_t token_ = 0;
    uint32_t antiBandingHz_ = 50u;
    bool admin_ = false;
    bool closed_ = false;
    IOReturn startLive(const Sm8750CameraLiveStartArgs &args);
    IOReturn liveMethod(uint32_t selector, IOExternalMethodArguments *a);
public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override;
    IOReturn setProperties(OSObject *properties) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
};
OSDefineMetaClassAndStructors(Sm8750CameraUserClient, IOUserClient)

bool Sm8750CameraUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) {
    if (type != 0u) return false;
    admin_ = (clientHasPrivilege(securityToken, kIOClientPrivilegeAdministrator) == kIOReturnSuccess);
    if (!admin_) {
        OSObject *e = IOUserClient::copyClientEntitlement(owningTask, "org.erhai.camera.client");
        const bool allowed = (e == kOSBooleanTrue);
        if (e) e->release();
        if (!allowed) return false;
    }
    if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) return false;
    owningTask_ = owningTask;
    return true;
}

IOReturn Sm8750CameraUserClient::setProperties(OSObject *properties) {
    if (!gServeLock) return kIOReturnNotReady;
    const task_t caller = current_task();
    IOLockLock(gServeLock);
    const bool callerOk = (owningTask_ && caller == owningTask_);
    IOLockUnlock(gServeLock);
    if (!callerOk) return kIOReturnNotPrivileged;

    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict || dict->getCount() != 1u) return kIOReturnBadArgument;
    OSNumber *num = OSDynamicCast(OSNumber, dict->getObject("AntiBandingHz"));
    if (!num) return kIOReturnBadArgument;
    const uint64_t raw = num->unsigned64BitValue();
    if (raw > 60u || !validAntiBandingHz(uint32_t(raw))) return kIOReturnBadArgument;

    IOLockLock(gServeLock);
    IOReturn rc = kIOReturnSuccess;
    if (!owningTask_ || caller != owningTask_) rc = kIOReturnNotPrivileged;
    else if (closed_) rc = kIOReturnNotOpen;
    else if (token_) rc = kIOReturnBusy;
    else antiBandingHz_ = uint32_t(raw);
    IOLockUnlock(gServeLock);
    return rc;
}

IOReturn Sm8750CameraUserClient::clientClose() {
    if (!gServeLock) return kIOReturnNotReady;
    IOLockLock(gServeLock);
    closed_ = true;
    IOReturn result = kIOReturnSuccess;
    if (token_ && token_ == gLiveToken && gLiveActive) {
        cancelLiveLocked();
        uint64_t deadline = 0;
        clock_interval_to_deadline(4000u, kMillisecondScale, &deadline);
        while (gLiveActive && token_ == gLiveToken) {
            if (IOLockSleepDeadline(gServeLock, &gLiveStatus, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
                result = kIOReturnTimeout;
                break;
            }
        }
    }
    IOLockUnlock(gServeLock);
    if (!isInactive()) terminate();
    return result;
}

void Sm8750CameraUserClient::free() {
    if (ring_) {
        ring_->release();
        ring_ = nullptr;
    }
    IOUserClient::free();
}

IOReturn Sm8750CameraUserClient::startLive(const Sm8750CameraLiveStartArgs &args) {
    if (args.version != kSm8750CameraLiveVersion) return kIOReturnBadArgument;
    if (args.sensor != kSm8750CameraFront && args.sensor != kSm8750CameraRear) return kIOReturnUnsupported;

    IOLockLock(gServeLock);
    if (args.sensor == kSm8750CameraRear && !gRearReady) {
        IOLockUnlock(gServeLock);
        return kIOReturnNotReady;
    }
    if (closed_ || token_ || gLiveActive || !gServing || gSuspended || gHardwareUnsafe) {
        IOLockUnlock(gServeLock);
        return kIOReturnBusy;
    }
    IOLockUnlock(gServeLock);

    const IOOptionBits options = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared);
    const uint64_t ringBytes = uint64_t(kSm8750CameraSlots) * kSm8750CameraSlotBytes;
    auto *ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, ringBytes, 1u);
    if (!ring || !ring->getBytesNoCopy()) {
        if (ring) ring->release();
        return kIOReturnNoMemory;
    }
    memset(ring->getBytesNoCopy(), 0, ringBytes);

    IOLockLock(gServeLock);
    if (closed_ || token_ || gLiveActive || gSuspended || gHardwareUnsafe) {
        IOLockUnlock(gServeLock);
        ring->release();
        return kIOReturnBusy;
    }
    ring_ = ring;
    ring->retain();
    gLiveMemory = ring;
    token_ = ++gLiveToken;
    gLiveSensor = args.sensor;
    gLiveAntiBandingHz = antiBandingHz_;
    gLiveStatus = {};
    gLiveStatus.version = kSm8750CameraLiveVersion;
    gLiveStatus.sensor = args.sensor;
    gLiveStatus.state = kSm8750CameraStarting;
    for (auto &s : gSlotState) s = kSlotFree;
    gLiveStop = false;
    gLiveActive = true;
    IOLockWakeup(gServeLock, &gLiveActive, false);
    IOLockUnlock(gServeLock);
    return kIOReturnSuccess;
}

IOReturn Sm8750CameraUserClient::liveMethod(uint32_t selector, IOExternalMethodArguments *a) {
    if (selector == kSm8750CameraLiveStart) {
        if (!a->structureInput || a->structureInputSize != sizeof(Sm8750CameraLiveStartArgs) || a->structureOutputSize)
            return kIOReturnBadArgument;
        Sm8750CameraLiveStartArgs args{};
        memcpy(&args, a->structureInput, sizeof(args));
        return startLive(args);
    }
    Sm8750CameraLiveReleaseArgs rel{};
    if (selector == kSm8750CameraLiveRelease) {
        if (!a->structureInput || a->structureInputSize != sizeof(rel) || a->structureOutputSize)
            return kIOReturnBadArgument;
        memcpy(&rel, a->structureInput, sizeof(rel));
        if (rel.version != kSm8750CameraLiveVersion || rel.slot >= kSm8750CameraSlots) return kIOReturnBadArgument;
    } else {
        const size_t need = (selector == kSm8750CameraLiveWait) ? sizeof(Sm8750CameraLiveFrame) : sizeof(Sm8750CameraLiveStatus);
        if (a->structureInputSize || !a->structureOutput || a->structureOutputSize != need) return kIOReturnBadArgument;
    }

    IOLockLock(gServeLock);
    IOReturn rc = kIOReturnNotOpen;
    if (closed_ || !token_ || token_ != gLiveToken) {
        IOLockUnlock(gServeLock);
        return rc;
    }
    switch (selector) {
    case kSm8750CameraLiveStop: {
        cancelLiveLocked();
        uint64_t deadline = 0;
        clock_interval_to_deadline(4000u, kMillisecondScale, &deadline);
        while (gLiveActive && token_ == gLiveToken) {
            if (IOLockSleepDeadline(gServeLock, &gLiveStatus, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
        }
        rc = (token_ != gLiveToken) ? kIOReturnNotOpen : gLiveActive ? kIOReturnTimeout : kIOReturnSuccess;
        if (rc == kIOReturnSuccess) memcpy(a->structureOutput, &gLiveStatus, sizeof(gLiveStatus));
        break;
    }
    case kSm8750CameraLiveInfo:
        memcpy(a->structureOutput, &gLiveStatus, sizeof(gLiveStatus));
        rc = kIOReturnSuccess;
        break;
    case kSm8750CameraLiveWait: {
        uint64_t deadline = 0;
        clock_interval_to_deadline(250u, kMillisecondScale, &deadline);
        while (!closed_ && gLiveActive && !gLiveStop && token_ == gLiveToken) {
            const unsigned best = leaseOldestLocked();
            if (best < kSm8750CameraSlots) {
                memcpy(a->structureOutput, &gSlots[best], sizeof(Sm8750CameraLiveFrame));
                rc = kIOReturnSuccess;
                break;
            }
            const int wake = IOLockSleepDeadline(gServeLock, &gLiveStatus, deadline, THREAD_ABORTSAFE);
            if (wake != THREAD_AWAKENED) {
                rc = (wake == THREAD_TIMED_OUT) ? kIOReturnTimeout : kIOReturnAborted;
                break;
            }
        }
        break;
    }
    case kSm8750CameraLiveRelease:
        rc = releaseLeaseLocked(rel) ? kIOReturnSuccess : kIOReturnBadArgument;
        break;
    default:
        rc = kIOReturnUnsupported;
        break;
    }
    IOLockUnlock(gServeLock);
    return rc;
}

IOReturn Sm8750CameraUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                                IOExternalMethodDispatch *, OSObject *, void *) {
    if (!a || a->scalarInputCount || a->scalarOutputCount || !gServeLock) return kIOReturnBadArgument;
    if (selector >= kSm8750CameraLiveStart && selector <= kSm8750CameraLiveRelease) return liveMethod(selector, a);
    return kIOReturnUnsupported;
}

IOReturn Sm8750CameraUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    if (!gServeLock) return kIOReturnNotReady;
    IOLockLock(gServeLock);
    IOBufferMemoryDescriptor *buf = (!closed_ && type == kSm8750CameraMemoryRing) ? ring_ : nullptr;
    if (buf) buf->retain();
    IOLockUnlock(gServeLock);
    if (!buf) return kIOReturnBadArgument;
    *memory = buf;
    *options = kIOMapReadOnly;
    return kIOReturnSuccess;
}
