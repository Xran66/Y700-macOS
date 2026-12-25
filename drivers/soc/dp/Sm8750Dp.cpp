// SPDX-License-Identifier: BSD-2-Clause-Patent
// Port-state adapter & TB322FC (elden) DP-0/DP-1/DP-2 (S1 AUX/EDID + S2a Link Training/TPG) driver.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <Sm8750AdspContract.h>
#include "DpPort.h"
#if defined(ERHAI_BOARD_ELDEN)
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <string.h>
#include <Sm8750BitI2c.h>
#include "EldenFsa4480.h"
#include "EldenDpS1.h"
#include "EldenDpS2.h"
#include <Sm8750DpuDpClient.h>
#include <Sm8750DpDisplayClient.h>
#include <Sm8750DisplayFollow.h>

extern "C" {
struct sm8750_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
}

namespace {

static inline uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0;
    volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb st" ::: "memory");
    __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

struct MmioWin {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    uint32_t size = 0;

    bool open(uint64_t phys, uint32_t bytes) {
        if (va) return true;
        auto *desc = IOMemoryDescriptor::withPhysicalAddress(phys, bytes, kIODirectionInOut);
        if (!desc) return false;
        map = desc->map(kIOMapInhibitCache);
        desc->release();
        if (!map) return false;
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        size = bytes;
        return va != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
        size = 0;
    }
};

struct TlmmPin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;
    uint32_t savedCtl = 0;
    uint32_t savedIo = 0;
    uint32_t releasedCtl = 0;

    bool open(uint32_t addr) {
        if (base) return true;
        auto *desc = IOMemoryDescriptor::withPhysicalAddress(addr, 4096u, kIODirectionInOut);
        if (!desc) return false;
        map = desc->map(kIOMapInhibitCache);
        desc->release();
        if (!map) return false;
        base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return base != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        base = nullptr;
    }
    uint32_t rd(unsigned off) const { return base[off >> 2]; }
    void wr(unsigned off, uint32_t v) const {
        base[off >> 2] = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct FsaI2cBus {
    TlmmPin sda, scl;
    sm8750i2c::BitI2c master;
    bool active = false;

    static void drive(TlmmPin &p, bool release) {
        p.wr(0u, release ? p.releasedCtl : (p.releasedCtl | 0x200u));
    }

    bool open() {
        if (!sda.open(sm8750dp::kEldenTlmmBase + sm8750dp::kEldenFsa4480SdaGpio * 0x1000u) ||
            !scl.open(sm8750dp::kEldenTlmmBase + sm8750dp::kEldenFsa4480SclGpio * 0x1000u)) {
            sda.close();
            scl.close();
            return false;
        }
        sda.savedCtl = sda.rd(0u);
        sda.savedIo = sda.rd(4u) & 2u;
        scl.savedCtl = scl.rd(0u);
        scl.savedIo = scl.rd(4u) & 2u;
        sda.releasedCtl = (sda.savedCtl & ~0x3ffu) | 3u | ((sda.savedCtl & 0x800u) ? 0x1000u : 0u);
        scl.releasedCtl = (scl.savedCtl & ~0x3ffu) | 3u | ((scl.savedCtl & 0x800u) ? 0x1000u : 0u);
        if (!((sda.rd(4u) & 1u) && (scl.rd(4u) & 1u))) {
            sda.close();
            scl.close();
            return false;
        }
        drive(sda, true);
        sda.wr(4u, 0u);
        drive(scl, true);
        scl.wr(4u, 0u);
        active = true;
        master.configure({
            this,
            [](void *c, bool rel) { drive(static_cast<FsaI2cBus *>(c)->sda, rel); },
            [](void *c, bool rel) { drive(static_cast<FsaI2cBus *>(c)->scl, rel); },
            [](void *c) { return bool(static_cast<FsaI2cBus *>(c)->sda.rd(4u) & 1u); },
            [](void *c) { return bool(static_cast<FsaI2cBus *>(c)->scl.rd(4u) & 1u); },
            [](void *, unsigned us) { IODelay(us); },
        }, 5u, 2000u);
        IODelay(12u);
        return true;
    }

    void close() {
        if (active) {
            drive(scl, true);
            scl.wr(4u, scl.savedIo);
            scl.wr(0u, scl.savedCtl);
            drive(sda, true);
            sda.wr(4u, sda.savedIo);
            sda.wr(0u, sda.savedCtl);
            active = false;
        }
        sda.close();
        scl.close();
    }

    sm8750i2c::I2c readReg(uint8_t addr, uint8_t reg, uint8_t &out) {
        return master.writeRead(addr, &reg, 1u, &out, 1u);
    }

    sm8750i2c::I2c writeReg(uint8_t addr, uint8_t reg, uint8_t val) {
        const uint8_t buf[2] = {reg, val};
        return master.write(addr, buf, 2u);
    }

    sm8750i2c::I2c probeSnapshot(uint8_t addr, sm8750dp::Fsa4480Snapshot &snap) {
        snap = {};
        uint8_t id = 0, en = 0, sel = 0, st0 = 0, st1 = 0;
        auto rc = readReg(addr, sm8750dp::kFsa4480RegDeviceId, id);
        if (rc != sm8750i2c::I2c::ok) return rc;
        rc = readReg(addr, sm8750dp::kFsa4480RegSwitchEnable, en);
        if (rc != sm8750i2c::I2c::ok) return rc;
        rc = readReg(addr, sm8750dp::kFsa4480RegSwitchSelect, sel);
        if (rc != sm8750i2c::I2c::ok) return rc;
        rc = readReg(addr, sm8750dp::kFsa4480RegSwitchStatus0, st0);
        if (rc != sm8750i2c::I2c::ok) return rc;
        rc = readReg(addr, sm8750dp::kFsa4480RegSwitchStatus1, st1);
        if (rc != sm8750i2c::I2c::ok) return rc;
        snap.valid = true;
        snap.deviceId = id;
        snap.switchEnable = en;
        snap.switchSelect = sel;
        snap.switchStatus0 = st0;
        snap.switchStatus1 = st1;
        return sm8750i2c::I2c::ok;
    }

    sm8750i2c::I2c applySbuPlan(uint8_t addr, bool enableDp, uint8_t orientation, bool swapPol,
                                sm8750dp::Fsa4480Snapshot &afterSnap) {
        sm8750dp::Fsa4480Snapshot before{};
        auto rc = probeSnapshot(addr, before);
        if (rc != sm8750i2c::I2c::ok) return rc;
        const auto act = sm8750dp::planFsa4480Sbu(before.switchEnable, before.switchSelect,
                                                  enableDp, orientation, swapPol);
        if (!act.valid) return sm8750i2c::I2c::nackData;
        if (act.changed) {
            rc = writeReg(addr, sm8750dp::kFsa4480RegSwitchEnable, act.breakEn);
            if (rc != sm8750i2c::I2c::ok) return rc;
            IODelay(150u);
            rc = writeReg(addr, sm8750dp::kFsa4480RegSwitchSelect, act.targetSel);
            if (rc != sm8750i2c::I2c::ok) return rc;
            IODelay(150u);
            rc = writeReg(addr, sm8750dp::kFsa4480RegSwitchEnable, act.targetEn);
            if (rc != sm8750i2c::I2c::ok) return rc;
            IODelay(300u);
        }
        return probeSnapshot(addr, afterSnap);
    }
};

static bool waitBits(volatile uint8_t *base, uint32_t off, uint32_t mask, uint32_t want,
                     uint32_t maxIters, uint32_t delayUs) {
    for (uint32_t i = 0; i < maxIters; ++i) {
        if ((mmioRd32(base, off) & mask) == want) return true;
        IODelay(delayUs);
    }
    return (mmioRd32(base, off) & mask) == want;
}

static bool waitCbcrOn(volatile uint8_t *base, uint32_t off) {
    return waitBits(base, off, sm8750dp::kEldenCbcrClkOff, 0u, 1000u, 10u);
}

static void formatHex(const uint8_t *buf, size_t len, char *out, size_t outSz) {
    static const char kHex[] = "0123456789abcdef";
    size_t pos = 0;
    for (size_t i = 0; i < len && pos + 2u < outSz; ++i) {
        out[pos++] = kHex[(buf[i] >> 4) & 0xfu];
        out[pos++] = kHex[buf[i] & 0xfu];
    }
    if (outSz > 0) out[pos] = 0;
}

}  // namespace
#endif

class Sm8750Dp : public IOService {
    OSDeclareDefaultStructors(Sm8750Dp)
    sm8750dp::PortState ports[sm8750dp::kPorts];
#if defined(ERHAI_BOARD_ELDEN)
    IOLock *dpLock = nullptr;
    thread_call_t workCall = nullptr;
    uint32_t bootDpArg = 0;

    // Runtime sysctl controls (boot default: mode=0 -> 100% read-only DP-0)
    // 0=OFF/RO, 1=S1 auto(HPD), 2=S1 force(ignore HPD), 3=RO census, 4=S2a LinkTrain+TPG
    volatile int32_t ctrlMode = 0;
    volatile int32_t ctrlSbuPol = 0;    // 0=auto(std->swap), 1=standard, 2=swapped
    volatile int32_t ctrlModeIdx = -1;  // -1=auto(extMode[0]), 0..15=force extMode index
    volatile int32_t ctrlReprobe = 0;
    volatile uint32_t pendingMask = 0;

    // MMIO windows
    MmioWin wGccUsb3, wGccPhy, wTcsr, wDispcc, wQmp, wDp;

    // RPMh cmd-db cache for ON-only QMP PHY shared rails (ldod2=0.88V, ldog3=1.2V)
    bool cmdDbLookedUp = false;
    uint32_t ldod2Addr = 0;
    uint32_t ldog3Addr = 0;
    int lastRpmhRc = 0;

    // S1 state & saved registers
    bool s1Active = false;
    bool sbuEnabled = false;
    bool sbuSwapped = false;
    bool savedDispAux = false;
    uint32_t prevDispAuxCbcr = 0;
    uint32_t prevDispAuxRcgCfg = 0;
    bool savedGccAux = false;
    uint32_t prevGccAuxCbcr = 0;
    uint32_t prevGccComAuxCbcr = 0;
    uint32_t prevTcsrClkref = 0;
    bool savedQmpCom = false;
    uint32_t prevComMode = 0;
    uint32_t prevComPd = 0;
    uint32_t prevComTypec = 0;
    uint32_t prevComOvrd = 0;
    bool savedAuxCtrl = false;
    uint32_t prevAuxCtrl = 0;
    uint32_t prevAuxTimeout = 0;
    uint32_t prevAuxLimits = 0;

    // S1 discovered capabilities & modes
    uint8_t lastDpcdRaw[16]{};
    sm8750dp::DpReceiverCaps lastCaps{};
    bool haveCaps = false;
    sm8750dp::EdidInfo lastEdid{};
    bool haveEdid = false;
    sm8750dp::DpExternalModes lastExtModes{};

    // S2a state & saved clocks
    bool s2Active = false;
    sm8750display::Follow displayFollow;
    volatile uint32_t dpActiveFlag = 0;
    bool pllLocked = false;
    bool linkClkOn = false;
    bool pixelClkOn = false;
    bool tpgOn = false;
    bool dpuOutActive = false;
    bool macDisplayPlugged = false;
    uint8_t lastEdidRaw[256] = {};
    uint32_t lastEdidLen = 0;
    char lastMonitorName[16] = {};
    uint32_t prevLinkCbcr = 0;
    uint32_t prevLinkIntfCbcr = 0;
    uint32_t prevLinkRcgCfg = 0;
    uint32_t prevPixelCbcr = 0;
    uint32_t prevPixelRcgCfg = 0;
    int trainedRateIdx = -1;
    uint8_t trainedLanes = 0;
    uint8_t trainSwing = 0;
    uint8_t trainPre = 0;
    uint8_t trainTps = 0;
    uint8_t trainTries = 0;

    // AUX telemetry
    uint32_t auxXfers = 0;
    uint32_t auxLastIntr = 0;
    uint32_t auxLastPhyInt = 0;
    uint32_t auxLastErr = 0;

    static Sm8750Dp *gInstance;
    struct sysctl_oid oidMode{};
    struct sysctl_oid oidSbuPol{};
    struct sysctl_oid oidModeIdx{};
    struct sysctl_oid oidReprobe{};

    bool ensureWindowsLocked() {
        return wGccUsb3.open(sm8750dp::kEldenGccPhys + 0x39000u, 0x1000u) &&
               wGccPhy.open(sm8750dp::kEldenGccPhys + 0x50000u, 0x1000u) &&
               wTcsr.open(sm8750dp::kEldenTcsrUsb3Page, 0x1000u) &&
               wDispcc.open(sm8750dp::kEldenDispccPhys, sm8750dp::kEldenDispccSize) &&
               wQmp.open(sm8750dp::kEldenQmpPhys, sm8750dp::kEldenQmpSize) &&
               wDp.open(sm8750dp::kEldenDpCtrlPhys, sm8750dp::kEldenDpCtrlSize);
    }

    bool ensureQmpRailsOnLocked() {
        if (!cmdDbLookedUp) {
            uint8_t *copy = static_cast<uint8_t *>(IOMallocData(sm8750dp::kEldenCmdDbBytes));
            if (copy) {
                MmioWin db{};
                if (db.open(sm8750dp::kEldenCmdDbPhys, sm8750dp::kEldenCmdDbBytes)) {
                    for (uint32_t i = 0; i < sm8750dp::kEldenCmdDbBytes; i += 4u) {
                        const uint32_t w = mmioRd32(db.va, i);
                        memcpy(copy + i, &w, 4u);
                    }
                    db.close();
                    ldod2Addr = sm8750dp::findCmdDbVrmAddr(copy, sm8750dp::kEldenCmdDbBytes, "ldod2");
                    ldog3Addr = sm8750dp::findCmdDbVrmAddr(copy, sm8750dp::kEldenCmdDbBytes, "ldog3");
                    cmdDbLookedUp = true;
                }
                IOFreeData(copy, sm8750dp::kEldenCmdDbBytes);
            }
        }
        setProperty("EldenDpLdod2Addr", static_cast<uint64_t>(ldod2Addr), 32);
        setProperty("EldenDpLdog3Addr", static_cast<uint64_t>(ldog3Addr), 32);
        if (!ldod2Addr || !ldog3Addr) { lastRpmhRc = -19; return false; }
        auto enableVrm = [&](uint32_t base, uint32_t mv) -> bool {
            const sm8750_rpmh_cmd cmds[3] = {
                {base + sm8750dp::kEldenVrmModeOff, sm8750dp::kEldenVrmModeHpm, 1u},
                {base + sm8750dp::kEldenVrmVoltageOff, mv, 1u},
                {base + sm8750dp::kEldenVrmEnableOff, 1u, 1u},
            };
            lastRpmhRc = sm8750_rpmh_write_batch(0u, cmds, 3u);
            return lastRpmhRc == 0;
        };
        const bool ok = enableVrm(ldod2Addr, 880u) && enableVrm(ldog3Addr, 1200u);
        setProperty("EldenDpRpmhRc", static_cast<uint64_t>(uint32_t(lastRpmhRc)), 32);
        return ok;
    }

    void publishFsaSnapshot(const char *prefix, sm8750i2c::I2c rc, const sm8750dp::Fsa4480Snapshot &s) {
        char k[64];
        snprintf(k, sizeof(k), "%sProbeResult", prefix);
        setProperty(k, sm8750i2c::i2cName(rc));
        if (!s.valid) return;
        snprintf(k, sizeof(k), "%sDeviceID", prefix); setProperty(k, s.deviceId, 32);
        snprintf(k, sizeof(k), "%sSwitchEnable", prefix); setProperty(k, s.switchEnable, 32);
        snprintf(k, sizeof(k), "%sSwitchSelect", prefix); setProperty(k, s.switchSelect, 32);
        snprintf(k, sizeof(k), "%sSwitchStatus0", prefix); setProperty(k, s.switchStatus0, 32);
        snprintf(k, sizeof(k), "%sSwitchStatus1", prefix); setProperty(k, s.switchStatus1, 32);
        snprintf(k, sizeof(k), "%sUsbEnabled", prefix); setProperty(k, sm8750dp::fsa4480UsbEnabled(s) ? kOSBooleanTrue : kOSBooleanFalse);
        snprintf(k, sizeof(k), "%sSbuEnabled", prefix); setProperty(k, sm8750dp::fsa4480SbuEnabled(s) ? kOSBooleanTrue : kOSBooleanFalse);
        snprintf(k, sizeof(k), "%sSbuReversed", prefix); setProperty(k, sm8750dp::fsa4480SbuReversed(s) ? kOSBooleanTrue : kOSBooleanFalse);
    }

    void probeFsa4480Locked(bool probeBoth) {
        if (bootDpArg != 1u) return;
        FsaI2cBus bus;
        if (!bus.open()) {
            setProperty("Fsa4480LongProbeResult", "bus unavailable");
            if (probeBoth) setProperty("Fsa4480ShortProbeResult", "bus unavailable");
            return;
        }
        sm8750dp::Fsa4480Snapshot longSnap, shortSnap;
        const auto rcLong = bus.probeSnapshot(sm8750dp::kEldenFsa4480LongAddr, longSnap);
        sm8750i2c::I2c rcShort = sm8750i2c::I2c::ok;
        if (probeBoth) rcShort = bus.probeSnapshot(sm8750dp::kEldenFsa4480ShortAddr, shortSnap);
        bus.close();
        publishFsaSnapshot("Fsa4480Long", rcLong, longSnap);
        if (probeBoth) publishFsaSnapshot("Fsa4480Short", rcShort, shortSnap);
    }

    void dumpRegsRoLocked() {
        if (!ensureWindowsLocked()) {
            setProperty("EldenDpRegsSummary", "mmap-fail");
            return;
        }
        const uint32_t gccAux    = mmioRd32(wGccUsb3.va, sm8750dp::kEldenGccUsb3AuxOff & 0xfffu);
        const uint32_t gccComAux = mmioRd32(wGccUsb3.va, sm8750dp::kEldenGccUsb3ComOff & 0xfffu);
        const uint32_t phyGdsc   = mmioRd32(wGccPhy.va,  sm8750dp::kEldenGccPhyGdscOff & 0xfffu);
        const uint32_t tcsrRef   = mmioRd32(wTcsr.va,    sm8750dp::kEldenTcsrUsb3Off);
        const uint32_t mdssGdsc  = mmioRd32(wDispcc.va,  sm8750dp::kEldenCcMdssGdsc);
        const uint32_t ccAhb     = mmioRd32(wDispcc.va,  sm8750dp::kEldenCcAhbCbcr);
        const uint32_t ccAux     = mmioRd32(wDispcc.va,  sm8750dp::kCcDpAux);
        const uint32_t ccLink    = mmioRd32(wDispcc.va,  sm8750dp::kCcDpLink);
        const uint32_t ccLIntf   = mmioRd32(wDispcc.va,  sm8750dp::kCcDpLinkIntf);
        const uint32_t ccPix0    = mmioRd32(wDispcc.va,  sm8750dp::kCcDpPixel0);

        char qmpBuf[160] = "qmp=off";
        const bool phyClocked = ((phyGdsc & sm8750dp::kEldenGdscPwrOn) != 0u) &&
                                ((gccAux & sm8750dp::kEldenCbcrClkOff) == 0u) &&
                                ((gccComAux & sm8750dp::kEldenCbcrClkOff) == 0u);
        if (phyClocked) {
            const uint32_t mode = mmioRd32(wQmp.va, sm8750dp::kEldenComPhyMode) & 0xffu;
            const uint32_t pd   = mmioRd32(wQmp.va, sm8750dp::kEldenComPowerDown) & 0xffu;
            const uint32_t tc   = mmioRd32(wQmp.va, sm8750dp::kEldenComTypec) & 0xffu;
            const uint32_t ovrd = mmioRd32(wQmp.va, sm8750dp::kEldenComResetOvrd) & 0xffu;
            const uint32_t pPd  = mmioRd32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyPdCtl) & 0xffu;
            const uint32_t pSt  = mmioRd32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyStatus) & 0xffu;
            const uint32_t cmn  = mmioRd32(wQmp.va, sm8750dp::kQmpDpSerdes + sm8750dp::kSerdesCmnStatus) & 0xffu;
            const uint32_t crdy = mmioRd32(wQmp.va, sm8750dp::kQmpDpSerdes + sm8750dp::kSerdesCReadyStatus) & 0xffu;
            snprintf(qmpBuf, sizeof(qmpBuf), "qmp(m=%x pd=%x tc=%x ov=%x phyPd=%x st=%x cmn=%x cr=%x)",
                     mode, pd, tc, ovrd, pPd, pSt, cmn, crdy);
        }

        char dpBuf[160] = "dp0=off";
        if ((mdssGdsc & sm8750dp::kEldenGdscPwrOn) &&
            ((ccAhb & sm8750dp::kEldenCbcrClkOff) == 0u) &&
            ((ccAux & sm8750dp::kEldenCbcrClkOff) == 0u)) {
            const uint32_t hwv  = mmioRd32(wDp.va, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbHwVersion);
            const uint32_t intr = mmioRd32(wDp.va, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbIntrStatus);
            const uint32_t actl = mmioRd32(wDp.va, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegCtrl);
            if (((ccLink & sm8750dp::kEldenCbcrClkOff) == 0u) && ((ccLIntf & sm8750dp::kEldenCbcrClkOff) == 0u)) {
                const uint32_t ml = mmioRd32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkReady);
                const uint32_t st = mmioRd32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkStateCtrl);
                const uint32_t p0te = ((ccPix0 & sm8750dp::kEldenCbcrClkOff) == 0u)
                    ? mmioRd32(wDp.va, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0TimingEngineEn) : 0xdead0000u;
                snprintf(dpBuf, sizeof(dpBuf), "dp0(hwv=%08x aux=%x mlRdy=%x st=%x p0Te=%x)", hwv, actl, ml, st, p0te);
            } else {
                snprintf(dpBuf, sizeof(dpBuf), "dp0(hwv=%08x intr=%08x aux=%x)", hwv, intr, actl);
            }
        }

        char summary[448];
        snprintf(summary, sizeof(summary),
                 "phyGdsc=%08x aux=%08x com=%08x tcsr=%08x mdss=%08x dpAux=%08x dpLk=%08x dpLi=%08x dpPx=%08x | %s | %s",
                 phyGdsc, gccAux, gccComAux, tcsrRef, mdssGdsc, ccAux, ccLink, ccLIntf, ccPix0, qmpBuf, dpBuf);
        setProperty("EldenDpRegsSummary", summary);
        IOLog("EldenDpFsa4480: census %s\n", summary);
    }

    // ---- Polled DP AUX ----
    uint32_t auxXferRawLocked(bool native, bool read, bool noStop, uint32_t addr, uint8_t *buf, uint32_t len) {
        if (!wDp.va || !wQmp.va || len == 0u || len > 16u) return 1u << 31;
        volatile uint8_t *dp = wDp.va;
        volatile uint8_t *qmp = wQmp.va;

        uint32_t st = mmioRd32(dp, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbIntrStatus);
        if (st & sm8750dp::kDpIntrStatus1Mask) {
            mmioWr32(dp, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbIntrStatus,
                     ((st & sm8750dp::kDpIntrStatus1Mask) << 1) | (st & sm8750dp::kDpIntrEnables1Mask));
        }

        ++auxXfers;
        uint8_t hdr[4];
        sm8750dp::encodeAuxHeader(read, addr, len, hdr);
        const uint32_t total = 4u + (read ? 0u : len);

        for (uint32_t i = 0; i < total; ++i) {
            const uint8_t b = (i < 4u) ? hdr[i] : buf[i - 4u];
            const uint32_t word = (uint32_t(b) << 8) | ((i == 0u) ? 0x80000000u : 0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegData, word);
        }

        mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegTransCtrl, 0u);
        (void)mmioRd32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegPhyIntStatus);
        mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegPhyIntClear, 0x1fu);
        mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegPhyIntClear, 0x9fu);
        mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegPhyIntClear, 0x00u);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntClear, 0x1fu);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntClear, 0x9fu);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntClear, 0x00u);

        mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegTransCtrl,
                 sm8750dp::buildAuxTransCtrl(native, read, noStop));

        uint32_t raw = 0u;
        st = 0u;
        for (uint32_t t = 0; t < 5000u; ++t) {
            raw = mmioRd32(dp, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbIntrStatus);
            st = raw & sm8750dp::kDpIntrStatus1Mask;
            if (st != 0u) break;
            IODelay(10u);
        }
        auxLastIntr = raw;
        auxLastPhyInt = mmioRd32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyAuxIntStatus);
        if (st != 0u) {
            mmioWr32(dp, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbIntrStatus,
                     (st << 1) | (raw & sm8750dp::kDpIntrEnables1Mask));
        }
        if (st & sm8750dp::kDpIntrAuxError) {
            (void)mmioRd32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegPhyIntStatus);
            mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegPhyIntClear, 0x1fu);
            mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegPhyIntClear, 0x9fu);
            mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegPhyIntClear, 0x00u);
            mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntClear, 0x1fu);
            mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntClear, 0x9fu);
            mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntClear, 0x00u);
        }
        if (st == 0u || (st & ~sm8750dp::kDpIntrAuxDone) != 0u) {
            auxLastErr = st ? st : (1u << 31);
            return auxLastErr;
        }
        if (read) {
            mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegTransCtrl,
                     mmioRd32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegTransCtrl) & ~sm8750dp::kAuxTransGo);
            mmioWr32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegData, 0x80000001u);
            (void)mmioRd32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegData);
            for (uint32_t i = 0; i < len; ++i) {
                const uint32_t v = mmioRd32(dp, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegData);
                buf[i] = uint8_t((v >> 8) & 0xffu);
                if (((v >> 16) & 0xffu) != i) {
                    auxLastErr = 1u << 30;
                    return auxLastErr;
                }
            }
        }
        auxLastErr = 0u;
        return 0u;
    }

    uint32_t auxTryLocked(bool native, bool read, bool noStop, uint32_t addr, uint8_t *buf, uint32_t len, uint32_t tries) {
        uint32_t rc = 0u;
        for (uint32_t i = 0; i < tries; ++i) {
            rc = auxXferRawLocked(native, read, noStop, addr, buf, len);
            if (rc == 0u) return 0u;
            if ((rc & (sm8750dp::kDpIntrRetryMask | (1u << 31))) == 0u) return rc;
            IODelay(600u);
        }
        return rc;
    }

    uint32_t dpcdWriteBytesLocked(uint32_t addr, const uint8_t *data, uint32_t len) {
        uint8_t tmp[16];
        if (!data || len == 0u || len > 16u) return 1u << 31;
        memcpy(tmp, data, len);
        return auxTryLocked(true, false, false, addr, tmp, len, 8u);
    }

    uint32_t dpcdWrite1Locked(uint32_t addr, uint8_t val) {
        return dpcdWriteBytesLocked(addr, &val, 1u);
    }

    bool waitIntr2BitLocked(uint32_t bit, uint32_t msLimit) {
        if (!wDp.va) return false;
        for (uint32_t t = 0; t <= msLimit; ++t) {
            const uint32_t v = mmioRd32(wDp.va, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbIntrStatus2);
            if (v & bit) {
                mmioWr32(wDp.va, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbIntrStatus2,
                         (bit << 1) | (v & sm8750dp::kDpIntr2EnablesMask));
                return true;
            }
            IOSleep(1);
        }
        return false;
    }

    // ---- S2a: QMP DP PLL + DISPCC Clocks + Mainlink Training + TPG ----
    void s2WriteSwingPreLocked(uint8_t bwCode, uint8_t swing, uint8_t pre) {
        uint8_t vx = 0, px = 0;
        if (!sm8750dp::lookupSm8750SwingPre(bwCode, swing, pre, vx, px)) return;
        mmioWr32(wQmp.va, sm8750dp::kQmpDpTxA + sm8750dp::kEldenTxDrvLvl, vx);
        mmioWr32(wQmp.va, sm8750dp::kQmpDpTxA + sm8750dp::kEldenTxEmpPost1Lvl, px);
        mmioWr32(wQmp.va, sm8750dp::kQmpDpTxB + sm8750dp::kEldenTxDrvLvl, vx);
        mmioWr32(wQmp.va, sm8750dp::kQmpDpTxB + sm8750dp::kEldenTxEmpPost1Lvl, px);
    }

    bool s2PhyPowerOnLocked(int rateIdx, uint8_t lanes, bool reverseOrient) {
        volatile uint8_t *qmp = wQmp.va;
        const auto &rc = sm8750dp::kSm8750DpRates[rateIdx];

        // 1. SM8750 QMP v6 SERDES COM common + rate-specific settings
        for (size_t i = 0; i < sizeof(sm8750dp::kSm8750SerdesCommon) / sizeof(sm8750dp::kSm8750SerdesCommon[0]); ++i) {
            mmioWr32(qmp, sm8750dp::kQmpDpSerdes + sm8750dp::kSm8750SerdesCommon[i].off,
                     sm8750dp::kSm8750SerdesCommon[i].val);
        }
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + 0x03cu, rc.hsclkSel1);
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + 0x088u, rc.decStart);
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + 0x090u, 0x00u);
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + 0x094u, rc.frac2);
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + 0x098u, rc.frac3);
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + 0x080u, rc.lockCmp1);
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + 0x084u, rc.lockCmp2);
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + 0x120u, rc.lockCmpEn);
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + 0x058u, rc.vcocal1);
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + 0x05cu, rc.vcocal2);

        // 2. TXA & TXB init + baseline swing/pre (0, 0)
        for (uint32_t tx = 0; tx < 2u; ++tx) {
            const uint32_t base = (tx == 0u) ? sm8750dp::kQmpDpTxA : sm8750dp::kQmpDpTxB;
            for (size_t i = 0; i < sizeof(sm8750dp::kSm8750DpTxShared) / sizeof(sm8750dp::kSm8750DpTxShared[0]); ++i) {
                mmioWr32(qmp, base + sm8750dp::kSm8750DpTxShared[i].off, sm8750dp::kSm8750DpTxShared[i].val);
            }
            mmioWr32(qmp, base + sm8750dp::kEldenTxDrvLvl, 0x27u);
            mmioWr32(qmp, base + sm8750dp::kEldenTxEmpPost1Lvl, 0x20u);
        }
        s2WriteSwingPreLocked(rc.bwCode, 0u, 0u);

        // 3. DP_PHY config & PLL lock sequence (mainline qmp_v456_configure_dp_phy)
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyCfg1, 0x0fu);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyPdCtl, sm8750dp::sm8750DpPhyPdCtl(lanes, reverseOrient));
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyMode, sm8750dp::sm8750DpPhyModeReg(reverseOrient));
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyAuxCfg0 + 4u, 0x13u);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyAuxCfg0 + 8u, 0xa4u);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyTx01LaneCtl, 0x05u);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyTx23LaneCtl, 0x05u);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyVcoDiv, rc.phyVcoDiv);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhySpare0, sm8750dp::sm8750DpPhySpare0(lanes, reverseOrient));

        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyCfg, 0x01u);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyCfg, 0x05u);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyCfg, 0x01u);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyCfg, 0x09u);
        mmioWr32(qmp, sm8750dp::kQmpDpSerdes + sm8750dp::kEldenSerdesResetsmCtrl, 0x20u);

        const bool k0 = waitBits(qmp, sm8750dp::kQmpDpSerdes + sm8750dp::kSerdesCReadyStatus, 1u, 1u, 10000u, 200u);
        const bool k1 = waitBits(qmp, sm8750dp::kQmpDpSerdes + sm8750dp::kSerdesCmnStatus, 3u, 3u, 10000u, 200u);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyCfg, 0x19u);
        const bool k2 = waitBits(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyStatus, 3u, 3u, 10000u, 200u);

        // 4. Late PHY lane bias & driver enables (mainline qmp_v4_configure_dp_phy)
        uint8_t b0 = 0, b1 = 0, d0 = 0, d1 = 0;
        sm8750dp::sm8750DpTxLaneBiasAndDrvr(lanes, reverseOrient, b0, b1, d0, d1);
        mmioWr32(qmp, sm8750dp::kQmpDpTxA + sm8750dp::kEldenTxHighzDrvrEn, d0);
        mmioWr32(qmp, sm8750dp::kQmpDpTxA + sm8750dp::kEldenTxTransceiverBias, b0);
        mmioWr32(qmp, sm8750dp::kQmpDpTxB + sm8750dp::kEldenTxHighzDrvrEn, d1);
        mmioWr32(qmp, sm8750dp::kQmpDpTxB + sm8750dp::kEldenTxTransceiverBias, b1);

        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyCfg, 0x18u);
        IODelay(2000u);
        mmioWr32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyCfg, 0x19u);
        const bool k3 = waitBits(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyStatus, 2u, 2u, 10000u, 200u);

        mmioWr32(qmp, sm8750dp::kQmpDpTxA + sm8750dp::kEldenTxPolInv, 0x0au);
        mmioWr32(qmp, sm8750dp::kQmpDpTxB + sm8750dp::kEldenTxPolInv, 0x0au);
        s2WriteSwingPreLocked(rc.bwCode, 0u, 0u);

        pllLocked = (k0 && k1 && k2 && k3);
        setProperty("EldenDpPllLocked", pllLocked ? kOSBooleanTrue : kOSBooleanFalse);
        IOLog("EldenDpFsa4480: s2 phy %uMbps x%u rev=%u lock=%u (k0=%u k1=%u k2=%u k3=%u crdy=%02x cmn=%02x st=%02x)\n",
              rc.linkKhz / 100u, lanes, reverseOrient ? 1u : 0u, pllLocked ? 1u : 0u,
              k0 ? 1u : 0u, k1 ? 1u : 0u, k2 ? 1u : 0u, k3 ? 1u : 0u,
              mmioRd32(qmp, sm8750dp::kQmpDpSerdes + sm8750dp::kSerdesCReadyStatus) & 0xffu,
              mmioRd32(qmp, sm8750dp::kQmpDpSerdes + sm8750dp::kSerdesCmnStatus) & 0xffu,
              mmioRd32(qmp, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyStatus) & 0xffu);
        return pllLocked;
    }

    bool s2LinkClksOnLocked() {
        volatile uint8_t *cc = wDispcc.va;
        if (!linkClkOn) {
            prevLinkCbcr     = mmioRd32(cc, sm8750dp::kCcDpLink);
            prevLinkIntfCbcr = mmioRd32(cc, sm8750dp::kCcDpLinkIntf);
            prevLinkRcgCfg   = mmioRd32(cc, sm8750dp::kCcDpLinkRcg + sm8750dp::kRcgCfg);
        }
        // SM8750 disp_cc_parent_map_8: P_DP0_PHY_PLL_LINK_CLK = 1, hid = 1 (div 1)
        const uint32_t cfg = (mmioRd32(cc, sm8750dp::kCcDpLinkRcg + sm8750dp::kRcgCfg) & ~0x371fu) | (1u << 8) | 1u;
        mmioWr32(cc, sm8750dp::kCcDpLinkRcg + sm8750dp::kRcgCfg, cfg);
        mmioWr32(cc, sm8750dp::kCcDpLinkRcg + sm8750dp::kRcgCmd,
                 mmioRd32(cc, sm8750dp::kCcDpLinkRcg + sm8750dp::kRcgCmd) | sm8750dp::kEldenRcgCmdUpdate);
        (void)waitBits(cc, sm8750dp::kCcDpLinkRcg + sm8750dp::kRcgCmd, sm8750dp::kEldenRcgCmdUpdate, 0u, 1000u, 10u);

        mmioWr32(cc, sm8750dp::kCcDpLink,     mmioRd32(cc, sm8750dp::kCcDpLink)     | sm8750dp::kEldenCbcrEnable);
        mmioWr32(cc, sm8750dp::kCcDpLinkIntf, mmioRd32(cc, sm8750dp::kCcDpLinkIntf) | sm8750dp::kEldenCbcrEnable);
        const bool a = waitCbcrOn(cc, sm8750dp::kCcDpLink);
        const bool b = waitCbcrOn(cc, sm8750dp::kCcDpLinkIntf);
        const bool u = waitBits(cc, sm8750dp::kCcDpLinkRcg + sm8750dp::kRcgCmd, sm8750dp::kEldenRcgCmdUpdate, 0u, 2000u, 10u);
        linkClkOn = (a && b);
        if (!linkClkOn || !u) {
            IOLog("EldenDpFsa4480: s2 link clk FAIL a=%u b=%u u=%u rcg=%08x lk=%08x li=%08x\n",
                  a ? 1u : 0u, b ? 1u : 0u, u ? 1u : 0u,
                  mmioRd32(cc, sm8750dp::kCcDpLinkRcg),
                  mmioRd32(cc, sm8750dp::kCcDpLink),
                  mmioRd32(cc, sm8750dp::kCcDpLinkIntf));
        }
        return linkClkOn && u;
    }

    void s2LinkClksOffLocked() {
        if (!linkClkOn || !wDispcc.va) return;
        mmioWr32(wDispcc.va, sm8750dp::kCcDpLinkIntf, prevLinkIntfCbcr & ~sm8750dp::kEldenCbcrEnable);
        mmioWr32(wDispcc.va, sm8750dp::kCcDpLink,     prevLinkCbcr & ~sm8750dp::kEldenCbcrEnable);
        linkClkOn = false;
    }

    bool s2PixelClkOnLocked(int rateIdx, uint32_t pclkKhz, sm8750dp::Pixel0Mnd &outMnd) {
        volatile uint8_t *cc = wDispcc.va;
        const auto &rc = sm8750dp::kSm8750DpRates[rateIdx];
        outMnd = sm8750dp::solvePixel0Mnd(pclkKhz, rc.vcoDivKhz);

        if (!pixelClkOn) {
            prevPixelCbcr   = mmioRd32(cc, sm8750dp::kCcDpPixel0);
            prevPixelRcgCfg = mmioRd32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgCfg);
        }
        if (outMnd.useMnd) {
            mmioWr32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgM,
                     (mmioRd32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgM) & ~0xffffu) | outMnd.mReg);
            mmioWr32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgN,
                     (mmioRd32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgN) & ~0xffffu) | outMnd.nReg);
            mmioWr32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgD,
                     (mmioRd32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgD) & ~0xffffu) | outMnd.dReg);
        }
        // SM8750 disp_cc_parent_map_5: P_DP0_PHY_PLL_VCO_DIV_CLK = 2
        const uint32_t cfg = (mmioRd32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgCfg) & ~0x371fu) |
                             (2u << 8) | (outMnd.useMnd ? 0x2000u : 0u);
        mmioWr32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgCfg, cfg);
        mmioWr32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgCmd,
                 mmioRd32(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgCmd) | sm8750dp::kEldenRcgCmdUpdate);
        (void)waitBits(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgCmd, sm8750dp::kEldenRcgCmdUpdate, 0u, 1000u, 10u);

        mmioWr32(cc, sm8750dp::kCcDpPixel0, mmioRd32(cc, sm8750dp::kCcDpPixel0) | sm8750dp::kEldenCbcrEnable);
        const bool b = waitCbcrOn(cc, sm8750dp::kCcDpPixel0);
        const bool u = waitBits(cc, sm8750dp::kCcDpPixel0Rcg + sm8750dp::kRcgCmd, sm8750dp::kEldenRcgCmdUpdate, 0u, 2000u, 10u);
        pixelClkOn = b;
        IOLog("EldenDpFsa4480: s2 pixel0=%ukHz (%ukHz * %u/%u) ok=%u u=%u cbcr=%08x\n",
              pclkKhz, rc.vcoDivKhz, outMnd.m, outMnd.n, b ? 1u : 0u, u ? 1u : 0u,
              mmioRd32(cc, sm8750dp::kCcDpPixel0));
        return b && u;
    }

    void s2PixelClkOffLocked() {
        if (!pixelClkOn || !wDispcc.va) return;
        mmioWr32(wDispcc.va, sm8750dp::kCcDpPixel0, prevPixelCbcr & ~sm8750dp::kEldenCbcrEnable);
        pixelClkOn = false;
    }

    bool s2SetTrainStateLocked(uint32_t bit) {
        volatile uint8_t *dp = wDp.va;
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkStateCtrl, bit ? (1u << (bit - 1u)) : 0u);
        if (bit == 0u) return true;
        return waitBits(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkReady,
                        1u << (bit + 2u), 1u << (bit + 2u), 10000u, 200u);
    }

    uint32_t s2ApplyTrainLevelsLocked(uint8_t bwCode, uint8_t lanes) {
        s2WriteSwingPreLocked(bwCode, trainSwing, trainPre);
        uint8_t b[4]{};
        const uint8_t enc = sm8750dp::dpEncodeTrainLaneByte(trainSwing, trainPre);
        for (uint8_t i = 0; i < lanes && i < 4u; ++i) b[i] = enc;
        return dpcdWriteBytesLocked(0x00103u, b, lanes);
    }

    // Returns 0=trained, 1=CR failed, 2=EQ failed
    int s2TrainOnceLocked(int rateIdx, uint8_t lanes, uint8_t statusOut[6]) {
        const auto &rc = sm8750dp::kSm8750DpRates[rateIdx];
        const uint8_t rdInt = lastDpcdRaw[14] & 0x7fu;
        const uint32_t crUs = (lastCaps.revision >= 0x14u || rdInt == 0u) ? 100u : uint32_t(rdInt) * 4000u;
        const uint32_t eqMs = (rdInt == 0u) ? 1u : uint32_t(rdInt) * 4u;

        // 1. Clock Recovery (TPS1)
        mmioWr32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkStateCtrl, 0u);
        if (!s2SetTrainStateLocked(1u)) {
            IOLog("EldenDpFsa4480: s2 TPS1 mainlink_ready timeout (%08x)\n",
                  mmioRd32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkReady));
            return 1;
        }
        (void)dpcdWrite1Locked(0x00102u, 0x21u); // TPS1 | disable scrambling
        trainSwing = 0u;
        trainPre = 0u;
        (void)s2ApplyTrainLevelsLocked(rc.bwCode, lanes);

        uint8_t prevSwing = 0u;
        uint32_t sameTries = 0u;
        bool crPassed = false;
        for (uint32_t iter = 0; iter < 16u; ++iter) {
            IODelay(crUs);
            if (auxTryLocked(true, true, false, 0x00202u, statusOut, 6u, 8u) != 0u) return 1;
            if (sm8750dp::dpCrOk(statusOut, lanes)) { crPassed = true; break; }
            if (trainSwing >= 3u) return 1;
            sm8750dp::dpAdjustLevels(statusOut, lanes, trainSwing, trainPre);
            if (trainSwing != prevSwing) { prevSwing = trainSwing; sameTries = 0u; }
            else if (++sameTries >= 4u) return 1;
            (void)s2ApplyTrainLevelsLocked(rc.bwCode, lanes);
        }
        if (!crPassed) return 1;

        // 2. Channel Equalization (TPS4 / TPS3 / TPS2)
        const uint32_t tps = (lastCaps.eqPattern == sm8750dp::DpTrainingPattern::Tps4) ? 4u :
                             (lastCaps.eqPattern == sm8750dp::DpTrainingPattern::Tps3) ? 3u : 2u;
        const uint8_t pat = (tps == 4u) ? 0x07u : (tps == 3u) ? 0x23u : 0x22u;
        mmioWr32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkStateCtrl, 0u);
        if (!s2SetTrainStateLocked(tps)) {
            IOLog("EldenDpFsa4480: s2 TPS%u mainlink_ready timeout (%08x)\n",
                  tps, mmioRd32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkReady));
            return 2;
        }
        (void)dpcdWrite1Locked(0x00102u, pat);
        for (uint32_t iter = 0; iter < 6u; ++iter) {
            IOSleep(eqMs);
            if (auxTryLocked(true, true, false, 0x00202u, statusOut, 6u, 8u) != 0u) return 2;
            if (sm8750dp::dpEqOk(statusOut, lanes)) {
                trainTps = uint8_t(tps);
                return 0;
            }
            sm8750dp::dpAdjustLevels(statusOut, lanes, trainSwing, trainPre);
            (void)s2ApplyTrainLevelsLocked(rc.bwCode, lanes);
        }
        return 2;
    }

    bool s2TrainLinkLocked(int startRateIdx, int maxRateIdx, uint8_t startLanes, bool reverseOrient) {
        int ri = startRateIdx;
        uint8_t ln = startLanes;
        uint8_t st[6]{};

        (void)dpcdWrite1Locked(0x00600u, 0x01u); // Wake sink to D0

        for (uint8_t attempt = 1u; attempt <= 4u; ++attempt) {
            if (attempt > 1u) {
                mmioWr32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkCtrl,
                         mmioRd32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkCtrl) & ~1u);
                s2LinkClksOffLocked();
                mmioWr32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyPdCtl, sm8750dp::kPdPoweredOff);
                IOSleep(20);
            }
            if (!s2PhyPowerOnLocked(ri, ln, reverseOrient)) return false;
            if (!s2LinkClksOnLocked()) return false;

            volatile uint8_t *dp = wDp.va;
            mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkStateCtrl, 0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkCtrl, 0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkCtrl, 2u); // MAINLINK_RESET
            IODelay(100u);
            mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkCtrl, 0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkCtrl, 1u | 0x02000000u);
            mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkLevels, 0x0a08u);
            const uint32_t cfg = (2u << 13) | (uint32_t(ln - 1u) << 4) | 0x107u |
                                 (lastCaps.enhancedFraming ? 0x40u : 0u) |
                                 (lastCaps.edpAlternateScrambler ? 0x400u : 0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkConfigCtrl, cfg);
            mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkLaneMap, 0xe4u);

            const auto &rc = sm8750dp::kSm8750DpRates[ri];
            (void)dpcdWrite1Locked(0x00101u, uint8_t(ln | (lastCaps.enhancedFraming ? 0x80u : 0u)));
            (void)dpcdWrite1Locked(0x00100u, rc.bwCode);
            const uint8_t cfg107[2] = { uint8_t(lastCaps.downspread ? 0x10u : 0x00u), 0x01u };
            (void)dpcdWriteBytesLocked(0x00107u, cfg107, 2u);
            if (lastCaps.edpAlternateScrambler) (void)dpcdWrite1Locked(0x0010au, 0x01u);

            memset(st, 0, sizeof(st));
            const int tr = s2TrainOnceLocked(ri, ln, st);
            mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkStateCtrl, 0u);
            (void)dpcdWrite1Locked(0x00102u, 0x00u);

            char stHex[20];
            formatHex(st, 6u, stHex, sizeof(stHex));
            setProperty("EldenDpTrainStatusHex", stHex);
            if (tr == 0) {
                trainedRateIdx = ri;
                trainedLanes = ln;
                trainTries = attempt;
                setProperty("EldenDpTrainedRateKhz", static_cast<uint64_t>(rc.linkKhz), 32);
                setProperty("EldenDpTrainedLanes", static_cast<uint64_t>(ln), 32);
                setProperty("EldenDpTrainTps", static_cast<uint64_t>(trainTps), 32);
                setProperty("EldenDpTrainSwing", static_cast<uint64_t>(trainSwing), 32);
                setProperty("EldenDpTrainPre", static_cast<uint64_t>(trainPre), 32);
                setProperty("EldenDpTrainTries", static_cast<uint64_t>(attempt), 32);
                IOLog("EldenDpFsa4480: s2 train PASS try=%u %uMbps x%u TPS%u v=%u p=%u st=%s\n",
                      attempt, rc.linkKhz / 100u, ln, trainTps, trainSwing, trainPre, stHex);
                return true;
            }
            IOLog("EldenDpFsa4480: s2 train FAIL try=%u stage=%s %uMbps x%u st=%s\n",
                  attempt, (tr == 1) ? "CR" : "EQ", rc.linkKhz / 100u, ln, stHex);
            if (!sm8750dp::dpTrainFallback(tr == 2, st, ri, maxRateIdx, ln)) return false;
            IOSleep(2);
        }
        return false;
    }

    bool callDpuOutLocked(Sm8750DpuDpOutRequest &req) {
        req.size = sizeof(req);
        req.version = kSm8750DpuDpOutVersion;
        OSDictionary *match = IOService::serviceMatching("Sm8750Dpu");
        if (!match) {
            strlcpy(req.why, "serviceMatching failed", sizeof(req.why));
            return false;
        }
        IOService *dpu = IOService::waitForMatchingService(match, 500000000ULL);
        match->release();
        if (!dpu) {
            strlcpy(req.why, "Sm8750Dpu not found", sizeof(req.why));
            return false;
        }
        const IOReturn kr = dpu->callPlatformFunction(kSm8750DpuDpOutFunction, false, &req, nullptr, nullptr, nullptr);
        dpu->release();
        if (kr != kIOReturnSuccess) {
            snprintf(req.why, sizeof(req.why), "callPlatformFunction 0x%x", unsigned(kr));
            return false;
        }
        return req.ok != 0u;
    }

    bool callDpDisplayLocked(Sm8750DpDisplayRequest &req) {
        req.size = sizeof(req);
        req.version = kSm8750DpDisplayVersion;
        OSDictionary *match = IOService::serviceMatching("NativeGopDisplay");
        OSDictionary *props = OSDictionary::withCapacity(1);
        OSNumber *one = OSNumber::withNumber(1ULL, 32);
        if (!match || !props || !one) {
            OSSafeReleaseNULL(match); OSSafeReleaseNULL(props); OSSafeReleaseNULL(one);
            strlcpy(req.why, "matching alloc failed", sizeof(req.why));
            return false;
        }
        props->setObject("elden-dpout", one);
        match->setObject(gIOPropertyMatchKey, props);
        OSSafeReleaseNULL(props);
        OSSafeReleaseNULL(one);
        IOService *disp = IOService::waitForMatchingService(match, 500000000ULL);
        match->release();
        if (!disp) {
            strlcpy(req.why, "NativeGopDisplay(elden-dpout) not found", sizeof(req.why));
            return false;
        }
        const IOReturn kr = disp->callPlatformFunction(kSm8750DpDisplayFunction, false, &req, nullptr, nullptr, nullptr);
        disp->release();
        if (kr != kIOReturnSuccess) {
            snprintf(req.why, sizeof(req.why), "callPlatformFunction 0x%x", unsigned(kr));
            return false;
        }
        return req.ok != 0u;
    }

    // streamKind: 0=TPG (mode 4), 1=DPU bars (mode 5), 2=macOS native dual display (mode 6)
    bool s2ConfigureStreamLocked(const sm8750dp::DpExternalTiming &em, int streamKind,
                                 const sm8750dp::DpExternalModes *allModes, size_t chosenExtIdx) {
        const bool enableTpg = (streamKind == 0);
        const bool useDpuBars = (streamKind == 1);
        const bool useMacDisplay = (streamKind == 2);
        const auto &rc = sm8750dp::kSm8750DpRates[trainedRateIdx];
        const uint32_t pclkKhz = em.pixelHz / 1000u;

        sm8750dp::Pixel0Mnd mnd{};
        if (!s2PixelClkOnLocked(trainedRateIdx, pclkKhz, mnd)) return false;

        const auto tu = sm8750dp::calcSm8750DpTu(em, rc.bwCode, trainedLanes);
        uint32_t mvid = 0, nvid = 0;
        sm8750dp::computeDpMvidNvid(mnd.m, mnd.n, rc.bwCode, false, mvid, nvid);

        const uint32_t htot   = em.horizontal.total;
        const uint32_t vtot   = em.vertical.total;
        const uint32_t hStart = uint32_t(em.horizontal.syncWidth) + em.horizontal.backPorch;
        const uint32_t vStart = uint32_t(em.vertical.syncWidth) + em.vertical.backPorch;
        const bool hsyncNeg   = !em.horizontal.positiveSync;
        const bool vsyncNeg   = !em.vertical.positiveSync;

        volatile uint8_t *dp = wDp.va;
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkCtrl,
                 mmioRd32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkCtrl) | (3u << 23));
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMisc,
                 (mmioRd32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMisc) & ~0xe0u) | 0x21u);
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkTotalHorVer,  (vtot << 16) | htot);
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkStartHorVer,  (vStart << 16) | hStart);
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkSyncWidthPol,
                 (vsyncNeg ? (1u << 31) : 0u) | (uint32_t(em.vertical.syncWidth) << 16) |
                 (hsyncNeg ? (1u << 15) : 0u) | uint32_t(em.horizontal.syncWidth));
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkActiveHorVer,
                 (uint32_t(em.vertical.active) << 16) | em.horizontal.active);
        mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0IntfConfig,
                 mmioRd32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0IntfConfig) & ~0x10u);
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMvid, mvid);
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkNvid, nvid);
        mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0CompressionDto, 0u);
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkValidBoundary,  tu.validBoundary);
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkTu,             tu.tuReg);
        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkValidBoundary2, tu.validBoundary2);

        if (enableTpg) {
            const uint32_t vstart = vStart * htot + hStart;
            const uint32_t vend   = (vtot - em.vertical.frontPorch) * htot - 1u - em.horizontal.frontPorch;
            const uint32_t dhctl  = ((htot - em.horizontal.frontPorch - 1u) << 16) | hStart;
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0HsyncCtl,        (htot << 16) | em.horizontal.syncWidth);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0VsyncPeriodF0,   vtot * htot);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0VsyncPulseF0,    uint32_t(em.vertical.syncWidth) * htot);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0VsyncPeriodF1,   0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0VsyncPulseF1,    0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0DisplayHctl,     dhctl);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0ActiveHctl,      0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0DisplayVStartF0, vstart);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0DisplayVEndF0,   vend);
            for (uint32_t o = 0x30u; o <= 0x48u; o += 4u) {
                if (o != sm8750dp::kP0DisplayVEndF0) mmioWr32(dp, sm8750dp::kEldenDpOffP0 + o, 0u);
            }
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0HsyncSkew,       0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0TpgMain,         0x100u); // checkered rectangles
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0TpgCfgCtrl,      0x05u);  // 8bpc RGB
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0BistEnable,      1u);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0TimingEngineEn,  1u);
            tpgOn = true;
        } else {
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0TpgMain,         0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0BistEnable,      0u);
            mmioWr32(dp, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0TimingEngineEn,  0u);
            tpgOn = false;
        }

        Sm8750DpuDpOutRequest dpuStart{};
        dpuStart.timing.hdisplay = uint16_t(em.horizontal.active);
        dpuStart.timing.hfp      = uint16_t(em.horizontal.frontPorch);
        dpuStart.timing.hsync    = uint16_t(em.horizontal.syncWidth);
        dpuStart.timing.hbp      = uint16_t(em.horizontal.backPorch);
        dpuStart.timing.vdisplay = uint16_t(em.vertical.active);
        dpuStart.timing.vfp      = uint16_t(em.vertical.frontPorch);
        dpuStart.timing.vsync    = uint16_t(em.vertical.syncWidth);
        dpuStart.timing.vbp      = uint16_t(em.vertical.backPorch);
        dpuStart.timing.hsyncNeg = hsyncNeg ? 1u : 0u;
        dpuStart.timing.vsyncNeg = vsyncNeg ? 1u : 0u;
        dpuStart.timing.wideBus  = 0u;

        if (useDpuBars) {
            dpuStart.op = kSm8750DpuDpOpStartBars;
            if (!callDpuOutLocked(dpuStart)) {
                setProperty("EldenDpDpuActive", kOSBooleanFalse);
                setProperty("EldenDpDpuInfo", dpuStart.why);
                setProperty("EldenDpStage", "s2b-dpu-start-fail");
                IOLog("EldenDpFsa4480: s2b dpu start FAIL why=%s\n", dpuStart.why);
                return false;
            }
            dpuOutActive = true;
        } else if (useMacDisplay) {
            Sm8750DpDisplayRequest cfg{};
            cfg.op = kSm8750DpDispOpConfigure;
            uint32_t outCount = 0;
            uint32_t outChosen = 0;
            if (allModes) {
                const bool isTmdsBridge = (uint32_t(lastCaps.downstream) == 3u);
                for (size_t i = 0; i < allModes->count && outCount < 16u; ++i) {
                    const auto &m = allModes->modes[i];
                    if (m.horizontal.active > 2560u || m.vertical.active > 2160u) continue;
                    // HDMI 1.4 TMDS bridges cap at 297 MHz (302.33 MHz 1440p75 blacks out TMDS docks)
                    if (isTmdsBridge && m.pixelHz > 297000000u) continue;
                    auto &dst = cfg.modes[outCount];
                    dst.width = uint16_t(m.horizontal.active);
                    dst.height = uint16_t(m.vertical.active);
                    dst.hz = uint16_t((m.refresh16_16 + 0x8000u) >> 16);
                    dst.hfp = uint16_t(m.horizontal.frontPorch);
                    dst.hsync = uint16_t(m.horizontal.syncWidth);
                    dst.hbp = uint16_t(m.horizontal.backPorch);
                    dst.vfp = uint16_t(m.vertical.frontPorch);
                    dst.vsync = uint16_t(m.vertical.syncWidth);
                    dst.vbp = uint16_t(m.vertical.backPorch);
                    dst.hsyncNeg = m.horizontal.positiveSync ? 0u : 1u;
                    dst.vsyncNeg = m.vertical.positiveSync ? 0u : 1u;
                    dst.extIdx = uint8_t(i);
                    if (i == chosenExtIdx) outChosen = outCount;
                    ++outCount;
                }
            }
            cfg.modeCount = outCount;
            cfg.chosenIdx = outChosen;
            cfg.edidLen = lastEdidLen;
            memcpy(cfg.edid, lastEdidRaw, lastEdidLen);
            memcpy(cfg.mfg, lastEdid.manufacturer, 4u);
            cfg.productId = lastEdid.productCode;
            strlcpy(cfg.monitorName, lastMonitorName, sizeof(cfg.monitorName));
            cfg.widthMm = lastEdid.widthMm;
            cfg.heightMm = lastEdid.heightMm;
            if (!callDpDisplayLocked(cfg)) {
                setProperty("EldenDpMacDisplayPlugged", kOSBooleanFalse);
                setProperty("EldenDpDpuInfo", cfg.why);
                setProperty("EldenDpStage", "s3-disp-cfg-fail");
                IOLog("EldenDpFsa4480: s3 disp configure FAIL why=%s\n", cfg.why);
                return false;
            }
            dpuStart.op = kSm8750DpuDpOpStartSurface;
            dpuStart.iova = cfg.iovaOut;
            dpuStart.stride = cfg.strideOut;
            dpuStart.srcW = dpuStart.dstW = uint16_t(em.horizontal.active);
            dpuStart.srcH = dpuStart.dstH = uint16_t(em.vertical.active);
            if (!callDpuOutLocked(dpuStart)) {
                setProperty("EldenDpDpuActive", kOSBooleanFalse);
                setProperty("EldenDpDpuInfo", dpuStart.why);
                setProperty("EldenDpStage", "s3-dpu-surf-fail");
                IOLog("EldenDpFsa4480: s3 dpu surface FAIL why=%s\n", dpuStart.why);
                return false;
            }
            dpuOutActive = true;
        }

        mmioWr32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkStateCtrl, 0x80u); // SEND_VIDEO
        const bool rdy = waitIntr2BitLocked(sm8750dp::kDpIntr2ReadyVideo, 200u);
        const bool mlRdy = waitBits(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkReady, 1u, 1u, 5000u, 100u);
        const uint32_t mlVal = mmioRd32(dp, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkReady);

        if (useMacDisplay) {
            Sm8750DpDisplayRequest plugReq{};
            plugReq.op = kSm8750DpDispOpSetPlug;
            plugReq.plug = 1u;
            if (callDpDisplayLocked(plugReq)) {
                macDisplayPlugged = true;
                setProperty("EldenDpMacDisplayPlugged", kOSBooleanTrue);
            } else {
                setProperty("EldenDpMacDisplayPlugged", kOSBooleanFalse);
                IOLog("EldenDpFsa4480: s3 hotplug(1) FAIL why=%s\n", plugReq.why);
            }
        }

        if (useDpuBars || useMacDisplay) {
            IOSleep(150);
            Sm8750DpuDpOutRequest q{};
            q.op = kSm8750DpuDpOpQuery;
            (void)callDpuOutLocked(q);
            char dpuInfo[160];
            snprintf(dpuInfo, sizeof(dpuInfo),
                     "iova=0x%08x fr=%u->%u flush=0x%08x fsr=0x%08x dpPhySel=0x%08x top=0x%08x why=%s",
                     useMacDisplay ? dpuStart.iova : dpuStart.iovaOut,
                     dpuStart.frameCount, q.frameCount, q.flushPending,
                     q.smmuFsr, q.dpPhySel, q.topIntr, q.why);
            setProperty("EldenDpDpuActive", q.hwOn ? kOSBooleanTrue : kOSBooleanFalse);
            setProperty("EldenDpDpuFrames", static_cast<uint64_t>(q.frameCount), 32);
            setProperty("EldenDpDpuFsr", static_cast<uint64_t>(q.smmuFsr), 32);
            setProperty("EldenDpDpuInfo", dpuInfo);
            IOLog("EldenDpFsa4480: %s dpu %s\n", useMacDisplay ? "s3" : "s2b", dpuInfo);
        } else {
            setProperty("EldenDpDpuActive", kOSBooleanFalse);
        }

        s2Active = true;
        __atomic_store_n(&dpActiveFlag, 1u, __ATOMIC_RELEASE);
        char modeStr[96], tuStr[128];
        snprintf(modeStr, sizeof(modeStr), "%ux%u@%u.%02uHz pclk=%ukHz",
                 em.horizontal.active, em.vertical.active,
                 em.refresh16_16 >> 16, ((em.refresh16_16 & 0xffffu) * 100u) >> 16, pclkKhz);
        snprintf(tuStr, sizeof(tuStr), "mvid=%x nvid=%x tu=%x vb=%08x vb2=%08x rdy=%u ml=%08x",
                 mvid, nvid, tu.tuReg, tu.validBoundary, tu.validBoundary2, rdy ? 1u : 0u, mlVal);
        setProperty("EldenDpS2Active", kOSBooleanTrue);
        setProperty("EldenDpTpgOn", tpgOn ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("EldenDpActiveMode", modeStr);
        setProperty("EldenDpTuInfo", tuStr);
        setProperty("EldenDpMainlinkReady", static_cast<uint64_t>(mlVal), 32);
        setProperty("EldenDpStage", useMacDisplay ? "s3-macos-display-on" : (useDpuBars ? "s2b-dpu-bars-on" : (enableTpg ? "s2a-tpg-on" : "s2a-stream-on")));
        IOLog("EldenDpFsa4480: s2 stream %s %s (mlRdy=%u)\n", modeStr, tuStr, mlRdy ? 1u : 0u);
        return true;
    }

    void s2TeardownLocked(const char *reason) {
        if (!s2Active && !linkClkOn && !pixelClkOn && !pllLocked && !tpgOn && !dpuOutActive && !macDisplayPlugged) return;
        if (macDisplayPlugged) {
            Sm8750DpDisplayRequest unplugReq{};
            unplugReq.op = kSm8750DpDispOpSetPlug;
            unplugReq.plug = 0u;
            (void)callDpDisplayLocked(unplugReq);
            macDisplayPlugged = false;
            setProperty("EldenDpMacDisplayPlugged", kOSBooleanFalse);
        }
        if (wDp.va && linkClkOn) {
            mmioWr32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkStateCtrl, 0x100u); // PUSH_IDLE
            (void)waitIntr2BitLocked(sm8750dp::kDpIntr2IdleSent, 80u);
        }
        if (dpuOutActive) {
            Sm8750DpuDpOutRequest stopReq{};
            stopReq.op = kSm8750DpuDpOpStop;
            (void)callDpuOutLocked(stopReq);
            dpuOutActive = false;
            setProperty("EldenDpDpuActive", kOSBooleanFalse);
            setProperty("EldenDpDpuFsr", static_cast<uint64_t>(stopReq.smmuFsr), 32);
        }
        if (wDp.va && linkClkOn) {
            if (pixelClkOn) {
                mmioWr32(wDp.va, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0TpgMain, 0u);
                mmioWr32(wDp.va, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0BistEnable, 0u);
                mmioWr32(wDp.va, sm8750dp::kEldenDpOffP0 + sm8750dp::kP0TimingEngineEn, 0u);
            }
            mmioWr32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkStateCtrl, 0u);
            mmioWr32(wDp.va, sm8750dp::kEldenDpOffLink + sm8750dp::kLinkMainlinkCtrl, 0u);
        }
        s2PixelClkOffLocked();
        s2LinkClksOffLocked();
        if (wQmp.va && pllLocked) {
            mmioWr32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyPdCtl, s1Active ? 0x67u : sm8750dp::kPdPoweredOff);
        }
        s2Active = false;
        __atomic_store_n(&dpActiveFlag, 0u, __ATOMIC_RELEASE);
        pllLocked = false;
        tpgOn = false;
        trainedRateIdx = -1;
        trainedLanes = 0;
        setProperty("EldenDpS2Active", kOSBooleanFalse);
        setProperty("EldenDpPllLocked", kOSBooleanFalse);
        setProperty("EldenDpTpgOn", kOSBooleanFalse);
        IOLog("EldenDpFsa4480: s2 teardown (%s)\n", reason ? reason : "-");
    }

    // ---- S1 Teardown & Probe ----
    void s1TeardownLocked(const char *reason) {
        s2TeardownLocked(reason);
        const bool wasAny = s1Active || sbuEnabled || savedAuxCtrl || savedQmpCom || savedGccAux || savedDispAux;
        if (!wasAny) return;

        if (savedAuxCtrl && wDp.va) {
            mmioWr32(wDp.va, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegCtrl,
                     prevAuxCtrl & ~sm8750dp::kAuxCtrlEnable);
            mmioWr32(wDp.va, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegTimeoutCount, prevAuxTimeout);
            mmioWr32(wDp.va, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegLimits, prevAuxLimits);
            savedAuxCtrl = false;
        }
        if (savedQmpCom && wQmp.va) {
            mmioWr32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntMask, 0x00u);
            mmioWr32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyPdCtl, sm8750dp::kPdPoweredOff);
            mmioWr32(wQmp.va, sm8750dp::kEldenComPhyMode, prevComMode);
            mmioWr32(wQmp.va, sm8750dp::kEldenComResetOvrd, prevComOvrd);
            savedQmpCom = false;
        }
        if (sbuEnabled) {
            FsaI2cBus bus;
            sm8750dp::Fsa4480Snapshot snap{};
            if (bus.open()) {
                const auto rc = bus.applySbuPlan(sm8750dp::kEldenFsa4480LongAddr, false, 0u, false, snap);
                bus.close();
                publishFsaSnapshot("Fsa4480Long", rc, snap);
            }
            sbuEnabled = false;
        }
        if (savedDispAux && wDispcc.va) {
            if ((prevDispAuxCbcr & sm8750dp::kEldenCbcrEnable) == 0u) {
                mmioWr32(wDispcc.va, sm8750dp::kCcDpAux, prevDispAuxCbcr);
            }
            savedDispAux = false;
        }
        if (savedGccAux && wGccUsb3.va && wTcsr.va) {
            if ((prevGccAuxCbcr & sm8750dp::kEldenCbcrEnable) == 0u) {
                mmioWr32(wGccUsb3.va, sm8750dp::kEldenGccUsb3AuxOff & 0xfffu, prevGccAuxCbcr);
            }
            if ((prevGccComAuxCbcr & sm8750dp::kEldenCbcrEnable) == 0u) {
                mmioWr32(wGccUsb3.va, sm8750dp::kEldenGccUsb3ComOff & 0xfffu, prevGccComAuxCbcr);
            }
            savedGccAux = false;
        }
        s1Active = false;
        haveCaps = false;
        haveEdid = false;
        lastExtModes = {};
        setProperty("EldenDpS1Active", kOSBooleanFalse);
        setProperty("EldenDpStage", reason ? reason : "teardown");
        IOLog("EldenDpFsa4480: s1 teardown (%s)\n", reason ? reason : "-");
    }

    bool applyFsaSbuLocked(uint8_t orientation, bool swapPol) {
        FsaI2cBus bus;
        if (!bus.open()) {
            setProperty("EldenDpFsaWriteRc", "bus unavailable");
            return false;
        }
        sm8750dp::Fsa4480Snapshot snap{};
        const auto rc = bus.applySbuPlan(sm8750dp::kEldenFsa4480LongAddr, true, orientation, swapPol, snap);
        bus.close();
        publishFsaSnapshot("Fsa4480Long", rc, snap);
        setProperty("EldenDpFsaWriteRc", sm8750i2c::i2cName(rc));
        if (rc != sm8750i2c::I2c::ok || !sm8750dp::fsa4480SbuEnabled(snap)) return false;
        sbuEnabled = true;
        sbuSwapped = swapPol;
        setProperty("EldenDpSbuPolarity", swapPol ? "swapped" : "standard");
        return true;
    }

    bool s1RunProbeLocked(uint8_t orientation, bool comboTwoLane, const char *why) {
        if (!ensureWindowsLocked()) {
            setProperty("EldenDpStage", "mmap-fail");
            return false;
        }
        const bool reverseOrient = (orientation == 1u);

        const uint32_t mdssGdsc = mmioRd32(wDispcc.va, sm8750dp::kEldenCcMdssGdsc);
        const uint32_t ccAhb    = mmioRd32(wDispcc.va, sm8750dp::kEldenCcAhbCbcr);
        if ((mdssGdsc & sm8750dp::kEldenGdscPwrOn) == 0u || (ccAhb & sm8750dp::kEldenCbcrClkOff) != 0u) {
            setProperty("EldenDpStage", "mdss-off");
            dumpRegsRoLocked();
            return false;
        }
        if (!savedDispAux) {
            prevDispAuxCbcr   = mmioRd32(wDispcc.va, sm8750dp::kCcDpAux);
            prevDispAuxRcgCfg = mmioRd32(wDispcc.va, sm8750dp::kCcDpAuxRcg + sm8750dp::kRcgCfg);
            savedDispAux      = true;
        }
        if ((prevDispAuxRcgCfg & 0x700u) != 0u) {
            mmioWr32(wDispcc.va, sm8750dp::kCcDpAuxRcg + sm8750dp::kRcgCfg, 0u);
            mmioWr32(wDispcc.va, sm8750dp::kCcDpAuxRcg + sm8750dp::kRcgCmd, sm8750dp::kEldenRcgCmdUpdate);
            (void)waitBits(wDispcc.va, sm8750dp::kCcDpAuxRcg + sm8750dp::kRcgCmd,
                           sm8750dp::kEldenRcgCmdUpdate, 0u, 1000u, 10u);
        }
        mmioWr32(wDispcc.va, sm8750dp::kCcDpAux,
                 mmioRd32(wDispcc.va, sm8750dp::kCcDpAux) | sm8750dp::kEldenCbcrEnable);
        if (!waitCbcrOn(wDispcc.va, sm8750dp::kCcDpAux)) {
            setProperty("EldenDpStage", "dispcc-aux-fail");
            s1TeardownLocked("dispcc-aux-fail");
            return false;
        }

        uint32_t phyGdsc = mmioRd32(wGccPhy.va, sm8750dp::kEldenGccPhyGdscOff & 0xfffu);
        if ((phyGdsc & sm8750dp::kEldenGdscPwrOn) == 0u) {
            if (!ensureQmpRailsOnLocked()) {
                setProperty("EldenDpStage", "rpmh-rails-fail");
                s1TeardownLocked("rpmh-rails-fail");
                return false;
            }
            mmioWr32(wGccPhy.va, sm8750dp::kEldenGccPhyGdscOff & 0xfffu,
                     phyGdsc & ~sm8750dp::kEldenGdscSwCollapse);
            if (!waitBits(wGccPhy.va, sm8750dp::kEldenGccPhyGdscOff & 0xfffu,
                          sm8750dp::kEldenGdscPwrOn, sm8750dp::kEldenGdscPwrOn, 1000u, 10u)) {
                setProperty("EldenDpStage", "phy-gdsc-timeout");
                dumpRegsRoLocked();
                s1TeardownLocked("phy-gdsc-timeout");
                return false;
            }
        }
        if (!savedGccAux) {
            prevGccAuxCbcr    = mmioRd32(wGccUsb3.va, sm8750dp::kEldenGccUsb3AuxOff & 0xfffu);
            prevGccComAuxCbcr = mmioRd32(wGccUsb3.va, sm8750dp::kEldenGccUsb3ComOff & 0xfffu);
            prevTcsrClkref    = mmioRd32(wTcsr.va,    sm8750dp::kEldenTcsrUsb3Off);
            savedGccAux       = true;
        }
        mmioWr32(wTcsr.va, sm8750dp::kEldenTcsrUsb3Off, prevTcsrClkref | 1u);
        mmioWr32(wGccUsb3.va, sm8750dp::kEldenGccUsb3AuxOff & 0xfffu, prevGccAuxCbcr | sm8750dp::kEldenCbcrEnable);
        mmioWr32(wGccUsb3.va, sm8750dp::kEldenGccUsb3ComOff & 0xfffu, prevGccComAuxCbcr | sm8750dp::kEldenCbcrEnable);
        if (!waitCbcrOn(wGccUsb3.va, sm8750dp::kEldenGccUsb3AuxOff & 0xfffu) ||
            !waitCbcrOn(wGccUsb3.va, sm8750dp::kEldenGccUsb3ComOff & 0xfffu)) {
            setProperty("EldenDpStage", "gcc-aux-timeout");
            dumpRegsRoLocked();
            s1TeardownLocked("gcc-aux-timeout");
            return false;
        }

        if (!savedQmpCom) {
            prevComMode  = mmioRd32(wQmp.va, sm8750dp::kEldenComPhyMode);
            prevComPd    = mmioRd32(wQmp.va, sm8750dp::kEldenComPowerDown);
            prevComTypec = mmioRd32(wQmp.va, sm8750dp::kEldenComTypec);
            prevComOvrd  = mmioRd32(wQmp.va, sm8750dp::kEldenComResetOvrd);
            savedQmpCom  = true;
        }
        const auto cplan = sm8750dp::planQmpComForDp(prevComMode & 0xffu, comboTwoLane, reverseOrient, false);
        mmioWr32(wQmp.va, sm8750dp::kEldenComPowerDown, 0x01u);
        if (cplan.needComReset) {
            mmioWr32(wQmp.va, sm8750dp::kEldenComResetOvrd, 0x0au);
            mmioWr32(wQmp.va, sm8750dp::kEldenComPhyMode, cplan.modeCtrl);
            mmioWr32(wQmp.va, sm8750dp::kEldenComSwReset, 0x01u);
            mmioWr32(wQmp.va, sm8750dp::kEldenComTypec, cplan.typecCtrl);
            mmioWr32(wQmp.va, sm8750dp::kEldenComSwi, 0x00u);
            mmioWr32(wQmp.va, sm8750dp::kEldenComSwReset, 0x00u);
            mmioWr32(wQmp.va, sm8750dp::kEldenComResetOvrd, 0x00u);
        } else {
            mmioWr32(wQmp.va, sm8750dp::kEldenComTypec, cplan.typecCtrl);
            mmioWr32(wQmp.va, sm8750dp::kEldenComPhyMode, cplan.modeCtrl);
            const uint32_t curOvrd = mmioRd32(wQmp.va, sm8750dp::kEldenComResetOvrd);
            mmioWr32(wQmp.va, sm8750dp::kEldenComResetOvrd, curOvrd & ~cplan.resetOvrdClearMask);
        }

        if (!savedAuxCtrl) {
            prevAuxCtrl    = mmioRd32(wDp.va, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegCtrl);
            prevAuxTimeout = mmioRd32(wDp.va, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegTimeoutCount);
            prevAuxLimits  = mmioRd32(wDp.va, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegLimits);
            savedAuxCtrl   = true;
        }
        mmioWr32(wDp.va, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbSwReset, 1u);
        IODelay(1000u);
        mmioWr32(wDp.va, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbSwReset, 0u);
        mmioWr32(wDp.va, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegTimeoutCount, 0xffffu);
        mmioWr32(wDp.va, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegLimits, 0xffffu);
        mmioWr32(wDp.va, sm8750dp::kEldenDpOffAux + sm8750dp::kAuxRegCtrl,
                 (prevAuxCtrl & ~sm8750dp::kAuxCtrlReset) | sm8750dp::kAuxCtrlEnable);

        mmioWr32(wDp.va, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbPhyCtrl, 0x05u);
        IODelay(1000u);
        mmioWr32(wDp.va, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbPhyCtrl, 0x00u);

        mmioWr32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyPdCtl, 0x67u);
        mmioWr32(wQmp.va, sm8750dp::kQmpDpSerdes + sm8750dp::kEldenSerdesBiasEn, 0x17u);
        for (uint32_t i = 0; i < 10u; ++i) {
            mmioWr32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kDpPhyAuxCfg0 + i * 4u, sm8750dp::kEldenAuxCfg[i]);
        }
        mmioWr32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntMask, 0x1fu);
        mmioWr32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntClear, 0x1fu);
        mmioWr32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntClear, 0x9fu);
        mmioWr32(wQmp.va, sm8750dp::kQmpDpPhy + sm8750dp::kEldenDpPhyAuxIntClear, 0x00u);

        const uint32_t hwv = mmioRd32(wDp.va, sm8750dp::kEldenDpOffAhb + sm8750dp::kAhbHwVersion);
        setProperty("EldenDpHwVersion", static_cast<uint64_t>(hwv), 32);
        s1Active = true;
        setProperty("EldenDpS1Active", kOSBooleanTrue);

        const int32_t polSetting = __atomic_load_n(&ctrlSbuPol, __ATOMIC_ACQUIRE);
        bool tryOrder[2] = {false, true};
        unsigned tryCount = 2u;
        if (polSetting == 1) { tryOrder[0] = false; tryCount = 1u; }
        else if (polSetting == 2) { tryOrder[0] = true; tryCount = 1u; }

        uint8_t dpcdRaw[16]{};
        uint32_t rcCap = 1u << 31;
        for (unsigned attempt = 0; attempt < tryCount; ++attempt) {
            if (!applyFsaSbuLocked(orientation, tryOrder[attempt])) {
                setProperty("EldenDpStage", "fsa-sbu-fail");
                dumpRegsRoLocked();
                s1TeardownLocked("fsa-sbu-fail");
                return false;
            }
            IOSleep(3);
            uint8_t wakeByte = 0u;
            (void)auxTryLocked(true, true, false, 0x00102u, &wakeByte, 1u, 6u);
            rcCap = auxTryLocked(true, true, false, 0x00000u, dpcdRaw, 16u, 10u);
            if (rcCap == 0u) break;
        }

        setProperty("EldenDpAuxXfers", static_cast<uint64_t>(auxXfers), 32);
        setProperty("EldenDpAuxLastIntr", static_cast<uint64_t>(auxLastIntr), 32);
        setProperty("EldenDpAuxLastPhyInt", static_cast<uint64_t>(auxLastPhyInt), 32);
        setProperty("EldenDpAuxLastErr", static_cast<uint64_t>(auxLastErr), 32);

        if (rcCap != 0u) {
            haveCaps = false;
            haveEdid = false;
            setProperty("EldenDpDpcdOk", kOSBooleanFalse);
            setProperty("EldenDpEdidOk", kOSBooleanFalse);
            setProperty("EldenDpStage", "dpcd-fail");
            dumpRegsRoLocked();
            return false;
        }

        memcpy(lastDpcdRaw, dpcdRaw, 16u);
        char hexBuf[520];
        formatHex(dpcdRaw, 16u, hexBuf, sizeof(hexBuf));
        setProperty("EldenDpDpcdRaw", hexBuf);

        sm8750dp::DpReceiverCaps caps{};
        bool capsOk = sm8750dp::parseDpReceiverCaps(dpcdRaw, 16u, caps);
        if (capsOk && caps.extendedCapsPresent) {
            uint8_t extRaw[16]{};
            if (auxTryLocked(true, true, false, 0x02200u, extRaw, 16u, 8u) == 0u) {
                formatHex(extRaw, 16u, hexBuf, sizeof(hexBuf));
                setProperty("EldenDpDpcdExtRaw", hexBuf);
                sm8750dp::DpReceiverCaps extCaps{};
                if (sm8750dp::parseDpReceiverCaps(extRaw, 16u, extCaps) && extCaps.revision >= caps.revision) {
                    caps = extCaps;
                    caps.extendedCapsPresent = true;
                    memcpy(lastDpcdRaw, extRaw, 16u);
                }
            }
        }
        lastCaps = caps;
        haveCaps = capsOk;

        uint8_t sinkSt[8]{};
        uint32_t sinkCount = 0u;
        if (auxTryLocked(true, true, false, 0x00200u, sinkSt, 8u, 8u) == 0u) {
            sinkCount = uint32_t((sinkSt[0] & 0x3fu) | ((caps.revision >= 0x14u && (sinkSt[0] & 0x80u)) ? 0x40u : 0u));
            formatHex(sinkSt, 8u, hexBuf, sizeof(hexBuf));
            setProperty("EldenDpLinkStatusRaw", hexBuf);
        }
        setProperty("EldenDpDpcdOk", capsOk ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("EldenDpDpcdRev", static_cast<uint64_t>(caps.revision), 32);
        setProperty("EldenDpDpcdMaxRateKhz", static_cast<uint64_t>(caps.maxRateKhz), 32);
        setProperty("EldenDpDpcdMaxLanes", static_cast<uint64_t>(caps.maxLanes), 32);
        setProperty("EldenDpDpcdEnhanced", caps.enhancedFraming ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("EldenDpDpcdDownstream", static_cast<uint64_t>(uint32_t(caps.downstream)), 32);
        setProperty("EldenDpSinkCount", static_cast<uint64_t>(sinkCount), 32);

        uint8_t edidBuf[256]{};
        uint32_t edidLen = 0u;
        uint8_t offByte = 0x00u;
        bool edidReadOk = (auxTryLocked(false, false, true, 0x50u, &offByte, 1u, 8u) == 0u);
        for (uint32_t blk = 0; edidReadOk && blk < 8u; ++blk) {
            if (auxTryLocked(false, true, blk < 7u, 0x50u, edidBuf + blk * 16u, 16u, 8u) != 0u) edidReadOk = false;
        }
        if (edidReadOk) {
            edidLen = 128u;
            if (edidBuf[126] >= 1u) {
                offByte = 0x80u;
                bool extOk = (auxTryLocked(false, false, true, 0x50u, &offByte, 1u, 8u) == 0u);
                for (uint32_t blk = 0; extOk && blk < 8u; ++blk) {
                    if (auxTryLocked(false, true, blk < 7u, 0x50u, edidBuf + 128u + blk * 16u, 16u, 8u) != 0u) extOk = false;
                }
                if (extOk) edidLen = 256u;
            }
        }
        setProperty("EldenDpAuxXfers", static_cast<uint64_t>(auxXfers), 32);
        setProperty("EldenDpAuxLastErr", static_cast<uint64_t>(auxLastErr), 32);
        setProperty("EldenDpEdidLen", static_cast<uint64_t>(edidLen), 32);

        sm8750dp::EdidInfo edid{};
        bool edidParsed = false;
        if (edidLen >= 128u) {
            edidParsed = (sm8750dp::parseEdid(edidBuf, edidLen, edid) == sm8750dp::EdidStatus::Ok);
        }
        lastEdid = edid;
        haveEdid = edidParsed;
        lastExtModes = {};

        if (edidParsed) {
            char monName[14];
            sm8750dp::extractEdidMonitorName(edidBuf, edidLen, monName);
            memcpy(lastEdidRaw, edidBuf, edidLen <= 256u ? edidLen : 256u);
            lastEdidLen = edidLen <= 256u ? edidLen : 256u;
            strlcpy(lastMonitorName, monName, sizeof(lastMonitorName));
            formatHex(edidBuf, edidLen, hexBuf, sizeof(hexBuf));
            setProperty("EldenDpEdidOk", kOSBooleanTrue);
            setProperty("EldenDpEdidMfg", edid.manufacturer);
            setProperty("EldenDpEdidProduct", static_cast<uint64_t>(edid.productCode), 32);
            setProperty("EldenDpEdidName", monName);
            setProperty("EldenDpEdidWidthMm", static_cast<uint64_t>(edid.widthMm), 32);
            setProperty("EldenDpEdidHeightMm", static_cast<uint64_t>(edid.heightMm), 32);
            setProperty("EldenDpEdidExtCount", static_cast<uint64_t>(edid.extensionCount), 32);
            setProperty("EldenDpEdidModesCount", static_cast<uint64_t>(edid.modeCount), 32);
            setProperty("EldenDpEdidHex", hexBuf);

            const auto plan = sm8750dp::plugPlan(ports[0]);
            const unsigned effLanes = (caps.maxLanes && plan.lanes)
                                          ? (caps.maxLanes < plan.lanes ? caps.maxLanes : plan.lanes)
                                          : (caps.maxLanes ? caps.maxLanes : 2u);
            const uint32_t effRate = caps.maxRateKhz ? caps.maxRateKhz : sm8750dp::kDpHbr2Khz;
            lastExtModes = sm8750dp::buildDpExternalModes(edid, {effRate, effLanes}, sm8750dp::DpPixelFormat::Rgb8);
            setProperty("EldenDpExtModesCount", static_cast<uint64_t>(lastExtModes.count), 32);
            for (size_t i = 0; i < lastExtModes.count && i < 6u; ++i) {
                char key[32], val[96];
                const auto &em = lastExtModes.modes[i];
                snprintf(key, sizeof(key), "EldenDpExtMode%zu", i);
                snprintf(val, sizeof(val), "%ux%u@%u.%02uHz pclk=%ukHz",
                         em.horizontal.active, em.vertical.active,
                         em.refresh16_16 >> 16, ((em.refresh16_16 & 0xffffu) * 100u) >> 16,
                         em.pixelHz / 1000u);
                setProperty(key, val);
            }
            setProperty("EldenDpStage", "edid-ok");
            IOLog("EldenDpFsa4480: s1 (%s) EDID OK (%uB) mfg=%s name=%s modes=%zu extModes=%zu\n",
                  why ? why : "-", edidLen, edid.manufacturer, monName, edid.modeCount, lastExtModes.count);
            return true;
        }
        setProperty("EldenDpEdidOk", kOSBooleanFalse);
        setProperty("EldenDpStage", "dpcd-ok-no-edid");
        return false;
    }

    bool s2BringupTpgLocked(const char *why, int streamKind) {
        const auto &p0 = ports[0];
        const auto plan = sm8750dp::plugPlan(p0);
        const bool comboTwoLane = (plan.lanes <= 2u) || plan.usb3;
        const bool reverseOrient = (p0.orientation == 1u);

        s2TeardownLocked("re-bringup");
        if (!s1Active || !haveCaps || !haveEdid || lastExtModes.count == 0u) {
            if (!s1RunProbeLocked(p0.orientation, comboTwoLane, why)) return false;
        }
        if (!haveCaps || !haveEdid || lastExtModes.count == 0u) {
            setProperty("EldenDpStage", "s2-no-modes");
            return false;
        }

        const int maxRateIdx = sm8750dp::findSm8750RateIndexByKhz(lastCaps.maxRateKhz);
        if (maxRateIdx < 0) {
            setProperty("EldenDpStage", "s2-bad-rate");
            return false;
        }
        const uint8_t startLanes = uint8_t((lastCaps.maxLanes && plan.lanes)
                                               ? (lastCaps.maxLanes < plan.lanes ? lastCaps.maxLanes : plan.lanes)
                                               : (lastCaps.maxLanes ? lastCaps.maxLanes : 2u));
        if (!s2TrainLinkLocked(maxRateIdx, maxRateIdx, startLanes, reverseOrient)) {
            setProperty("EldenDpStage", "s2-train-fail");
            dumpRegsRoLocked();
            s2TeardownLocked("train-fail");
            return false;
        }

        // Re-filter modes against actually trained link
        const auto &rc = sm8750dp::kSm8750DpRates[trainedRateIdx];
        const auto trainedModes = sm8750dp::buildDpExternalModes(
            lastEdid, {rc.linkKhz, trainedLanes}, sm8750dp::DpPixelFormat::Rgb8);
        if (trainedModes.count == 0u) {
            setProperty("EldenDpStage", "s2-trained-no-mode");
            s2TeardownLocked("no-mode");
            return false;
        }
        int32_t reqIdx = __atomic_load_n(&ctrlModeIdx, __ATOMIC_ACQUIRE);
        size_t chosen = 0;
        if (reqIdx >= 0 && size_t(reqIdx) < trainedModes.count) {
            chosen = size_t(reqIdx);
        } else if (streamKind >= 1) {
            const bool isTmdsBridge = (uint32_t(lastCaps.downstream) == 3u);
            for (size_t i = 0; i < trainedModes.count; ++i) {
                if (trainedModes.modes[i].horizontal.active <= 2560u &&
                    (!isTmdsBridge || trainedModes.modes[i].pixelHz <= 297000000u)) {
                    chosen = i;
                    break;
                }
            }
        }

        if (!s2ConfigureStreamLocked(trainedModes.modes[chosen], streamKind, &trainedModes, chosen)) {
            setProperty("EldenDpStage", "s2-stream-fail");
            dumpRegsRoLocked();
            s2TeardownLocked("stream-fail");
            return false;
        }
        dumpRegsRoLocked();
        return true;
    }

    void reconcileLocked(const char *why) {
        const int32_t mode = __atomic_load_n(&ctrlMode, __ATOMIC_ACQUIRE);
        setProperty("EldenDpEnableMode", static_cast<uint64_t>(uint32_t(mode)), 32);
        if (mode == 3) {
            dumpRegsRoLocked();
            probeFsa4480Locked(false);
            setProperty("EldenDpStage", "ro-census");
            return;
        }
        const auto &p0 = ports[0];
        const auto plan = sm8750dp::plugPlan(p0);
        const bool hpdReady = p0.attached && p0.dp && p0.hpd && p0.orientation <= 1u;
        const bool forceReady = p0.attached && p0.dp && p0.orientation <= 1u;
        const bool dark = displayFollow.dark();

        if (mode == 0 || (mode == 1 && !hpdReady) || (mode == 2 && !forceReady) || (mode >= 4 && (!hpdReady || dark))) {
            if (s2Active || s1Active || sbuEnabled) {
                s1TeardownLocked(mode == 0 ? "mode-off" : (dark ? "display-sleep" : "unplugged-or-hpd-low"));
            } else {
                setProperty("EldenDpStage", mode == 0 ? "dp0-ro" : (dark ? "display-sleep" : "waiting-hpd"));
            }
            return;
        }
        if (mode == 1 || mode == 2) {
            s2TeardownLocked("downgrade-to-s1");
            const bool comboTwoLane = (plan.lanes <= 2u) || plan.usb3;
            (void)s1RunProbeLocked(p0.orientation, comboTwoLane, why);
            dumpRegsRoLocked();
            return;
        }
        if (mode == 4 || mode == 5 || mode == 6) {
            (void)s2BringupTpgLocked(why, mode - 4);
        }
    }

    static void workFn(thread_call_param_t p0, thread_call_param_t) {
        auto *self = static_cast<Sm8750Dp *>(p0);
        if (!self || !self->dpLock) return;
        IOLockLock(self->dpLock);
        const uint32_t mask = __atomic_exchange_n(&self->pendingMask, 0u, __ATOMIC_ACQ_REL);
        if (mask & 4u) {
            self->dumpRegsRoLocked();
            self->probeFsa4480Locked(false);
        }
        if (mask & 2u) {
            self->probeFsa4480Locked(false);
        }
        if (mask & 1u) {
            self->reconcileLocked("work");
        }
        IOLockUnlock(self->dpLock);
    }

    void kickWork(uint32_t bits) {
        __atomic_fetch_or(&pendingMask, bits, __ATOMIC_RELEASE);
        if (workCall) thread_call_enter(workCall);
    }

    static int sysctlModeHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
        auto *self = gInstance;
        int val = self ? int(__atomic_load_n(&self->ctrlMode, __ATOMIC_ACQUIRE)) : 0;
        const int err = sysctl_handle_int(oidp, &val, 0, req);
        if (err || !req->newptr || !self) return err;
        if (val < 0 || val > 6) return EINVAL;
        __atomic_store_n(&self->ctrlMode, int32_t(val), __ATOMIC_RELEASE);
        self->kickWork(val == 3 ? 4u : 1u);
        return 0;
    }

    static int sysctlPolHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
        auto *self = gInstance;
        int val = self ? int(__atomic_load_n(&self->ctrlSbuPol, __ATOMIC_ACQUIRE)) : 0;
        const int err = sysctl_handle_int(oidp, &val, 0, req);
        if (err || !req->newptr || !self) return err;
        if (val < 0 || val > 2) return EINVAL;
        __atomic_store_n(&self->ctrlSbuPol, int32_t(val), __ATOMIC_RELEASE);
        if (__atomic_load_n(&self->ctrlMode, __ATOMIC_ACQUIRE) > 0) self->kickWork(1u);
        return 0;
    }

    static int sysctlModeIdxHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
        auto *self = gInstance;
        int val = self ? int(__atomic_load_n(&self->ctrlModeIdx, __ATOMIC_ACQUIRE)) : -1;
        const int err = sysctl_handle_int(oidp, &val, 0, req);
        if (err || !req->newptr || !self) return err;
        if (val < -1 || val >= 16) return EINVAL;
        __atomic_store_n(&self->ctrlModeIdx, int32_t(val), __ATOMIC_RELEASE);
        const int32_t cm = __atomic_load_n(&self->ctrlMode, __ATOMIC_ACQUIRE);
        if (cm >= 4 && cm <= 6) self->kickWork(1u);
        return 0;
    }

    static int sysctlReprobeHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
        auto *self = gInstance;
        int val = 0;
        const int err = sysctl_handle_int(oidp, &val, 0, req);
        if (err || !req->newptr || !self) return err;
        if (val != 1) return EINVAL;
        __atomic_store_n(&self->ctrlReprobe, 1, __ATOMIC_RELEASE);
        self->kickWork(1u | 2u);
        return 0;
    }

    void registerSysctls() {
        auto reg = [](struct sysctl_oid &o, const char *name,
                      int (*fn)(struct sysctl_oid *, void *, int, struct sysctl_req *),
                      const char *descr) {
            o.oid_parent = &sysctl__kern_children;
            o.oid_number = OID_AUTO;
            o.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
            o.oid_name = name;
            o.oid_handler = fn;
            o.oid_fmt = "I";
            o.oid_descr = descr;
            o.oid_version = SYSCTL_OID_VERSION;
            sysctl_register_oid(&o);
        };
        reg(oidMode,    "elden_dp_mode",     sysctlModeHandler,    "Elden DP mode: 0=RO, 1=S1, 2=S1 force, 3=census, 4=S2a TPG, 5=S2b DPU bars, 6=S3 macOS display");
        reg(oidSbuPol,  "elden_dp_sbu_pol",  sysctlPolHandler,     "Elden DP FSA4480 SBU polarity: 0=auto, 1=std, 2=swap");
        reg(oidModeIdx, "elden_dp_mode_idx", sysctlModeIdxHandler, "Elden DP external mode index (-1=auto)");
        reg(oidReprobe, "elden_dp_reprobe",  sysctlReprobeHandler, "Write 1 to trigger Elden DP reprobe");
    }

    void publishPortState(unsigned idx, const sm8750dp::PortState &s) {
        char k[64];
        snprintf(k, sizeof(k), "Port%uSeen", idx); setProperty(k, s.seen ? kOSBooleanTrue : kOSBooleanFalse);
        snprintf(k, sizeof(k), "Port%uAttached", idx); setProperty(k, s.attached ? kOSBooleanTrue : kOSBooleanFalse);
        snprintf(k, sizeof(k), "Port%uAltMode", idx); setProperty(k, s.dp ? kOSBooleanTrue : kOSBooleanFalse);
        snprintf(k, sizeof(k), "Port%uHPD", idx); setProperty(k, s.hpd ? kOSBooleanTrue : kOSBooleanFalse);
        snprintf(k, sizeof(k), "Port%uMux", idx); setProperty(k, sm8750dp::muxName(s.mux));
        snprintf(k, sizeof(k), "Port%uOrientation", idx); setProperty(k, sm8750dp::orientationName(s.orientation));
        snprintf(k, sizeof(k), "Port%uPin", idx); setProperty(k, s.pin, 32);
        snprintf(k, sizeof(k), "Port%uSVID", idx); setProperty(k, s.svid, 32);
        snprintf(k, sizeof(k), "Port%uEvents", idx); setProperty(k, s.events, 32);
        snprintf(k, sizeof(k), "Port%uPlugs", idx); setProperty(k, s.plugs, 32);
        snprintf(k, sizeof(k), "Port%uUnplugs", idx); setProperty(k, s.unplugs, 32);
        snprintf(k, sizeof(k), "Port%uIrqs", idx); setProperty(k, s.irqs, 32);
    }
#endif
    static void event(void *ctx, const Sm8750PortEvent *raw) {
        auto *self = static_cast<Sm8750Dp *>(ctx);
        auto e = sm8750dp::decodePortEvent(raw->data, raw->length);
        if (!e.valid) return;
        auto &state = self->ports[e.port];
        const auto step = sm8750dp::portStep(state, e);
#if defined(ERHAI_BOARD_ELDEN)
        self->publishPortState(e.port, state);
        if (e.port == 0u) {
            auto plan = sm8750dp::plugPlan(state);
            self->setProperty("HPD", state.hpd ? kOSBooleanTrue : kOSBooleanFalse);
            self->setProperty("AltMode", state.dp ? kOSBooleanTrue : kOSBooleanFalse);
            self->setProperty("LaneCount", plan.lanes, 32);
            self->setProperty("Orientation", state.orientation, 32);
            auto mux = sm8750dp::fsa4480Plan(state.dp, state.orientation);
            self->setProperty("SBUPlanValid", (mux.valid && (!state.dp || plan.drive)) ? kOSBooleanTrue : kOSBooleanFalse);
            self->setProperty("SBUPlanEnable", mux.enable, 32);
            self->setProperty("SBUPlanSelect", mux.select, 32);
            constexpr uint32_t kSigCh = sm8750dp::kChAttach | sm8750dp::kChDetach |
                                        sm8750dp::kChDpEnter | sm8750dp::kChDpExit |
                                        sm8750dp::kChHpdUp | sm8750dp::kChHpdDown;
            if (self->bootDpArg == 1u && (step.changes & kSigCh)) {
                const int32_t m = __atomic_load_n(&self->ctrlMode, __ATOMIC_ACQUIRE);
                self->kickWork((m == 1 || m == 2 || m >= 4) ? 1u : 2u);
            }
        }
#else
        (void)step;
        auto plan = sm8750dp::plugPlan(state);
        self->setProperty("HPD", state.hpd ? kOSBooleanTrue : kOSBooleanFalse);
        self->setProperty("AltMode", state.dp ? kOSBooleanTrue : kOSBooleanFalse);
        self->setProperty("LaneCount", plan.lanes, 32);
        self->setProperty("Orientation", state.orientation, 32);
        auto mux = sm8750dp::wcdPlan(state.dp, plan.usb3, state.orientation);
        self->setProperty("SBUPlanValid", (mux.valid && (!state.dp || plan.drive)) ? kOSBooleanTrue : kOSBooleanFalse);
#endif
    }
public:
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) override {
        if (functionName && functionName->isEqualTo(kSm8750DpModeReqFunction)) {
            const int32_t newIdx = int32_t(reinterpret_cast<uintptr_t>(param1));
            if (newIdx >= 0 && newIdx < 16) {
                __atomic_store_n(&ctrlModeIdx, newIdx, __ATOMIC_RELEASE);
                if (__atomic_load_n(&ctrlMode, __ATOMIC_ACQUIRE) == 6) kickWork(1u);
                return kIOReturnSuccess;
            }
            return kIOReturnBadArgument;
        }
        return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
    }

    static void onDisplayPower(void *ctx, int st) {
        auto *self = static_cast<Sm8750Dp *>(ctx);
        if (!self) return;
        const int32_t m = __atomic_load_n(&self->ctrlMode, __ATOMIC_ACQUIRE);
        if (m < 4) return;
        if (st == sm8750display::kOff) {
            self->kickWork(1u);
        } else if (st == sm8750display::kOn) {
            if (__atomic_load_n(&self->dpActiveFlag, __ATOMIC_ACQUIRE) == 0u) {
                self->kickWork(1u);
            }
        }
    }

    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
#if defined(ERHAI_BOARD_ELDEN)
        uint32_t arg = 0;
        PE_parse_boot_argn("elden-dp", &arg, sizeof(arg));
        bootDpArg = (arg == 1u) ? 1u : 0u;
        uint32_t initMode = 0;
        if (PE_parse_boot_argn("elden-dp-mode", &initMode, sizeof(initMode)) && initMode <= 6u) {
            __atomic_store_n(&ctrlMode, int32_t(initMode), __ATOMIC_RELEASE);
        }
        dpLock = IOLockAlloc();
        workCall = thread_call_allocate(workFn, this);
        gInstance = this;
        setProperty("EldenDpMode", static_cast<uint64_t>(bootDpArg), 32);
        setProperty("EldenDpEnableMode", static_cast<uint64_t>(initMode), 32);
        setProperty("EldenDpStage", initMode == 0u ? "dp0-ro" : "waiting-hpd");
        setProperty("SBUController", "FSA4480");
        IOLog("EldenDpFsa4480: started DP-0/DP-1/DP-2/DP-3/DP-4 driver (boot elden-dp=%u, elden-dp-mode=%u)\n",
              bootDpArg, initMode);
        if (bootDpArg == 1u && dpLock) {
            IOLockLock(dpLock);
            probeFsa4480Locked(true);
            IOLockUnlock(dpLock);
            registerSysctls();
            displayFollow.start(onDisplayPower, this);
        }
#endif
        static const Sm8750PortClient client = {event};
        if (sm8750_port_events(&client, this) < 0) return false;
        retain();
        registerService();
        return true;
    }
};
#if defined(ERHAI_BOARD_ELDEN)
Sm8750Dp *Sm8750Dp::gInstance = nullptr;
#endif
OSDefineMetaClassAndStructors(Sm8750Dp, IOService)
