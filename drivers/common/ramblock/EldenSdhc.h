// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Y700 Gen 4 (TB322FC / elden) SM8750 SDCC2 / SDHCI-MSM v5 microSD controller.
// Hardware specs verified from sm8750-lenovo-elden.dts (&sdhc_2: sdhci@8804000, cd-gpios GPIO 55
// ACTIVE_HIGH, vmmc=ldob9 2.96V, vqmmc=ldob8 2.96V). Protocol & register sequence adapted from
// mainline Linux sdhci-msm.c and miaoyu114514-coder/Y700-macOS (BSD-2-Clause-Patent).
#ifndef ELDEN_SDHC_H
#define ELDEN_SDHC_H

#include <stddef.h>
#include <stdint.h>

namespace elden_sdhc {

// SM8750 / TB322FC Physical Addresses
static constexpr uint64_t kCmdDbPhys       = 0x81c60000ULL;
static constexpr uint64_t kCmdDbSize       = 0x00020000ULL;
static constexpr uint64_t kGccSdcc2Phys    = 0x00114000ULL;
static constexpr uint64_t kGccSdcc2Size    = 0x00001000ULL;
static constexpr uint64_t kTlmmSdcc2Phys   = 0x0f1db000ULL;
static constexpr uint64_t kTlmmCdGpioPhys  = 0x0f137000ULL;  // TLMM 0x0f100000 + 55 * 0x1000
static constexpr uint64_t kTlmmPageSize    = 0x00001000ULL;
static constexpr uint64_t kSdhciPhys       = 0x08804000ULL;
static constexpr uint64_t kSdhciSize       = 0x00001000ULL;

// RPMh VRM Regulator Offsets (ldob9 = vmmc 2.96V, ldob8 = vqmmc 2.96V)
static constexpr uint32_t kRpmhStateActive = 0u;
static constexpr uint32_t kVrmRegVoltage   = 0x0u;
static constexpr uint32_t kVrmRegEnable    = 0x4u;
static constexpr uint32_t kVrmRegMode      = 0x8u;
static constexpr uint32_t kVrmModeNpm      = 7u;
static constexpr uint32_t kVddMv           = 2960u;
static constexpr uint32_t kVddIoMv         = 2960u;

// Block geometry
static constexpr uint32_t kBlockSize       = 512u;
static constexpr uint32_t kMaxChunkBlocks  = 64u;  // 32 KiB bounce buffer

// Boot-arg elden-sdhc modes (read-only first policy)
static constexpr uint32_t kModeDisabled    = 0u;
static constexpr uint32_t kModeReadOnly    = 1u;
static constexpr uint32_t kModeReadWrite   = 2u;

inline constexpr bool allowWriteForMode(uint32_t mode) {
  return mode == kModeReadWrite;
}

// TLMM SDC2_HDRV_PULL_CTL (0x0f1db000) & GPIO 55 CD (0x0f137000)
inline constexpr uint32_t makeSdcc2PinCtl(
    uint32_t clkPull, uint32_t clkDrv,
    uint32_t cmdPull, uint32_t cmdDrv,
    uint32_t datPull, uint32_t datDrv) {
  return ((clkPull & 3u) << 14) | ((cmdPull & 3u) << 11) | ((datPull & 3u) << 9) |
         ((clkDrv  & 7u) << 6)  | ((cmdDrv  & 7u) << 3)  | ((datDrv  & 7u) << 0);
}

static constexpr uint32_t kTlmmSdcc2On      = makeSdcc2PinCtl(0, 2, 3, 2, 3, 2);  // 0x1e92
static constexpr uint32_t kTlmmSdcc2Off     = makeSdcc2PinCtl(0, 0, 1, 0, 1, 0);  // 0x0a00
static constexpr uint32_t kTlmmGpioCfg      = 0x00u;
static constexpr uint32_t kTlmmGpioInOut    = 0x04u;
static constexpr uint32_t kTlmmCdCfgInputPu = 0x00000003u;  // func=0, pull-up=3, 2mA, input

// GCC SDCC2 Clocks & Reset
static constexpr uint32_t kGccSdcc2Bcr      = 0x000u;
static constexpr uint32_t kGccSdcc2AppsCbcr = 0x004u;
static constexpr uint32_t kGccSdcc2AhbCbcr  = 0x014u;
static constexpr uint32_t kGccSdcc2CmdRcgr  = 0x01cu;
static constexpr uint32_t kGccSdcc2CfgRcgr  = 0x020u;
static constexpr uint32_t kGccSdcc2M        = 0x024u;
static constexpr uint32_t kGccSdcc2N        = 0x028u;
static constexpr uint32_t kGccSdcc2D        = 0x02cu;
static constexpr uint32_t kCbcrEnable       = 1u << 0;
static constexpr uint32_t kCbcrClkOff       = 1u << 31;
static constexpr uint32_t kRcgCmdUpdate     = 1u << 0;
static constexpr uint32_t kRcgCmdRootEn     = 1u << 1;

struct RcgConfig {
  uint32_t hz;
  uint32_t cfg;
  uint32_t m;
  uint32_t n;
  uint32_t d;
};

inline constexpr uint32_t makeRcgCfg(uint32_t mode, uint32_t srcSel, uint32_t hidDiv) {
  return ((mode & 3u) << 12) | ((srcSel & 7u) << 8) | (hidDiv & 0x1fu);
}

static constexpr RcgConfig kClk400kHz = {
    400000u, makeRcgCfg(2u, 0u, 23u), 1u, static_cast<uint32_t>(~(4u - 1u)) & 0xffu,
    static_cast<uint32_t>(~4u) & 0xffu,
};
static constexpr RcgConfig kClk25MHz = {25000000u, makeRcgCfg(0u, 6u, 23u), 0u, 0u, 0u};
static constexpr RcgConfig kClk50MHz = {50000000u, makeRcgCfg(0u, 6u, 11u), 0u, 0u, 0u};

inline constexpr uint64_t rcgEffectiveHz(const RcgConfig &c) {
  const uint32_t mode = (c.cfg >> 12) & 3u;
  const uint32_t srcSel = (c.cfg >> 8) & 7u;
  const uint32_t hid = c.cfg & 0x1fu;
  const uint64_t srcHz = (srcSel == 0u) ? 19200000ULL : (srcSel == 6u ? 300000000ULL : 0ULL);
  if (!srcHz) return 0ULL;
  if (mode == 0u) return (srcHz * 2ULL) / (hid + 1ULL);
  if (mode == 2u) {
    const uint32_t nVal = ((~c.n) & 0xffu) + c.m;
    return nVal ? (srcHz * 2ULL * c.m) / (static_cast<uint64_t>(nVal) * (hid + 1ULL)) : 0ULL;
  }
  return 0ULL;
}

// Standard SDHCI & Qualcomm MSM v5 Vendor Registers
static constexpr uint32_t kRegBlockSize       = 0x04u;
static constexpr uint32_t kRegBlockCount      = 0x06u;
static constexpr uint32_t kRegArgument        = 0x08u;
static constexpr uint32_t kRegTransferMode    = 0x0cu;
static constexpr uint32_t kRegCommand         = 0x0eu;
static constexpr uint32_t kRegResponse0       = 0x10u;
static constexpr uint32_t kRegBuffer          = 0x20u;
static constexpr uint32_t kRegPresentState    = 0x24u;
static constexpr uint32_t kRegHostControl     = 0x28u;
static constexpr uint32_t kRegPowerControl    = 0x29u;
static constexpr uint32_t kRegClockControl    = 0x2cu;
static constexpr uint32_t kRegTimeoutControl  = 0x2eu;
static constexpr uint32_t kRegSoftwareReset   = 0x2fu;
static constexpr uint32_t kRegIntStatus       = 0x30u;
static constexpr uint32_t kRegIntEnable       = 0x34u;
static constexpr uint32_t kRegSignalEnable    = 0x38u;
static constexpr uint32_t kRegHostControl2    = 0x3eu;
static constexpr uint32_t kRegCapabilities    = 0x40u;
static constexpr uint32_t kRegHostVersion     = 0xfeu;

static constexpr uint32_t kPrsCmdInhibit      = 1u << 0;
static constexpr uint32_t kPrsDataInhibit     = 1u << 1;
static constexpr uint32_t kPrsSpaceAvail      = 1u << 10;
static constexpr uint32_t kPrsDataAvail       = 1u << 11;

static constexpr uint16_t kXferBlkCntEn       = 1u << 1;
static constexpr uint16_t kXferRead           = 1u << 4;
static constexpr uint16_t kXferMulti          = 1u << 5;

static constexpr uint16_t kCmdRespNone        = 0x00u;
static constexpr uint16_t kCmdRespLong        = 0x01u;
static constexpr uint16_t kCmdRespShort       = 0x02u;
static constexpr uint16_t kCmdRespShortBusy   = 0x03u;
static constexpr uint16_t kCmdCrc             = 0x08u;
static constexpr uint16_t kCmdIndex           = 0x10u;
static constexpr uint16_t kCmdData            = 0x20u;
static constexpr uint16_t kCmdAbort           = 0xc0u;

static constexpr uint8_t  kHostCtrl4Bit       = 1u << 1;
static constexpr uint8_t  kHostCtrlHiSpd      = 1u << 2;
static constexpr uint8_t  kPwrOn              = 0x01u;
static constexpr uint8_t  kPwr300V            = 0x0cu;
static constexpr uint16_t kClkIntEn           = 1u << 0;
static constexpr uint16_t kClkIntStable       = 1u << 1;
static constexpr uint16_t kClkCardEn          = 1u << 2;
static constexpr uint8_t  kResetAll           = 1u << 0;
static constexpr uint8_t  kResetCmd           = 1u << 1;
static constexpr uint8_t  kResetData          = 1u << 2;

static constexpr uint32_t kIntResponse        = 1u << 0;
static constexpr uint32_t kIntDataEnd         = 1u << 1;
static constexpr uint32_t kIntSpaceAvail      = 1u << 4;
static constexpr uint32_t kIntDataAvail       = 1u << 5;
static constexpr uint32_t kIntErrorMask       = 0xffff8000u;
static constexpr uint32_t kIntStatusEnableAll = 0x03ff00fbu;

static constexpr uint32_t kMsmVendorSpec      = 0x20cu;
static constexpr uint32_t kMsmVendorCaps0     = 0x21cu;
static constexpr uint32_t kMsmPwrctlStatus    = 0x240u;
static constexpr uint32_t kMsmPwrctlMask      = 0x244u;
static constexpr uint32_t kMsmPwrctlClear     = 0x248u;
static constexpr uint32_t kMsmPwrctlCtl       = 0x24cu;
static constexpr uint32_t kMsmVendorSpec3     = 0x250u;
static constexpr uint32_t kMsmCoreMciVersion  = 0x318u;

static constexpr uint32_t kMsmVendorPorVal    = 0x00000a9cu;
static constexpr uint32_t kMsmClkPwrsave      = 1u << 1;
static constexpr uint32_t kMsmHcMclkSelMask   = 3u << 8;
static constexpr uint32_t kMsmHcMclkSelDflt   = 2u << 8;
static constexpr uint32_t kMsmIoPadPwrSwEn    = 1u << 15;
static constexpr uint32_t kMsmIoPadPwrSw      = 1u << 16;
static constexpr uint32_t kMsmHcSelectInEn    = 1u << 18;
static constexpr uint32_t kMsmHcSelectInMask  = 7u << 19;
static constexpr uint32_t kMsmCanVdd300       = 1u << 25;
static constexpr uint32_t kMsmPwrsaveDll      = 1u << 3;
static constexpr uint32_t kMsmPwrBusOff       = 1u << 0;
static constexpr uint32_t kMsmPwrBusOn        = 1u << 1;
static constexpr uint32_t kMsmPwrIoLow        = 1u << 2;
static constexpr uint32_t kMsmPwrIoHigh       = 1u << 3;
static constexpr uint32_t kMsmPwrIntMask      = 0x0fu;
static constexpr uint32_t kMsmPwrBusSuccess   = 1u << 0;
static constexpr uint32_t kMsmPwrIoSuccess    = 1u << 2;

// cmd-db Parser
static constexpr uint32_t kCmdDbMagic = 0x0c0330dbu;
struct CmdDbRscHdr {
  uint16_t slv_id, header_offset, data_offset, cnt, version, reserved[3];
};
struct CmdDbHeader {
  uint32_t version, magic;
  CmdDbRscHdr header[8];
  uint32_t checksum, reserved;
};
struct CmdDbEntry {
  uint8_t id[8];
  uint32_t priority[2];
  uint32_t addr;
  uint16_t len, offset;
};
static_assert(sizeof(CmdDbHeader) == 144, "CmdDbHeader size mismatch");
static_assert(sizeof(CmdDbEntry) == 24, "CmdDbEntry size mismatch");

inline uint32_t cmdDbLookup(const void *base, size_t size, const char *name) {
  if (!base || !name || size < sizeof(CmdDbHeader)) return 0;
  const auto *bytes = static_cast<const uint8_t *>(base);
  const auto *hdr = reinterpret_cast<const CmdDbHeader *>(bytes);
  if (hdr->magic != kCmdDbMagic) return 0;
  uint8_t key[8] = {};
  for (size_t i = 0; i < 8 && name[i] != '\0'; ++i) key[i] = static_cast<uint8_t>(name[i]);
  const size_t dataBase = sizeof(CmdDbHeader);
  for (size_t s = 0; s < 8; ++s) {
    const CmdDbRscHdr &rsc = hdr->header[s];
    if (rsc.slv_id == 0 || rsc.cnt == 0) continue;
    const size_t entOff = dataBase + rsc.header_offset;
    const size_t entEnd = entOff + static_cast<size_t>(rsc.cnt) * sizeof(CmdDbEntry);
    if (entEnd > size) continue;
    const auto *ents = reinterpret_cast<const CmdDbEntry *>(bytes + entOff);
    for (uint16_t j = 0; j < rsc.cnt; ++j) {
      bool eq = true;
      for (size_t k = 0; k < 8; ++k) {
        if (ents[j].id[k] != key[k]) { eq = false; break; }
      }
      if (eq) return ents[j].addr;
    }
  }
  return 0;
}

// SDHCI R2 CSD / CID Decoders
inline uint32_t r2Bits(const uint32_t r[4], uint32_t hi, uint32_t lo) {
  if (hi < lo || lo < 8 || hi > 127 || (hi - lo + 1) > 32) return 0;
  const uint32_t width = hi - lo + 1;
  const uint32_t shift = lo - 8;
  const uint32_t word = shift >> 5;
  const uint32_t bit = shift & 31u;
  uint64_t val = r[word] >> bit;
  if (bit + width > 32 && word + 1 < 4) val |= static_cast<uint64_t>(r[word + 1]) << (32 - bit);
  const uint64_t mask = (width == 32) ? 0xffffffffULL : ((1ULL << width) - 1ULL);
  return static_cast<uint32_t>(val & mask);
}

inline int decodeCsdSectors(const uint32_t r[4], uint64_t *sectorsOut) {
  if (!sectorsOut) return -1;
  const uint32_t csdStruct = r2Bits(r, 127, 126);
  if (csdStruct == 0) {
    const uint32_t readBlLen = r2Bits(r, 83, 80);
    const uint32_t cSize = r2Bits(r, 73, 62);
    const uint32_t cSizeMult = r2Bits(r, 49, 47);
    if (readBlLen < 9 || readBlLen > 11) return -1;
    *sectorsOut = ((static_cast<uint64_t>(cSize) + 1ULL) << (cSizeMult + 2u + readBlLen)) >> 9;
    return 0;
  }
  if (csdStruct == 1) {
    *sectorsOut = (static_cast<uint64_t>(r2Bits(r, 69, 48)) + 1ULL) * 1024ULL;
    return 1;
  }
  if (csdStruct == 2) {
    *sectorsOut = (static_cast<uint64_t>(r2Bits(r, 75, 48)) + 1ULL) * 1024ULL;
    return 2;
  }
  return -1;
}

inline void decodeCidProduct(const uint32_t r[4], uint8_t *midOut, char pnmOut[6]) {
  if (midOut) *midOut = static_cast<uint8_t>(r2Bits(r, 127, 120));
  if (pnmOut) {
    pnmOut[0] = static_cast<char>(r2Bits(r, 103, 96));
    pnmOut[1] = static_cast<char>(r2Bits(r, 95, 88));
    pnmOut[2] = static_cast<char>(r2Bits(r, 87, 80));
    pnmOut[3] = static_cast<char>(r2Bits(r, 79, 72));
    pnmOut[4] = static_cast<char>(r2Bits(r, 71, 64));
    pnmOut[5] = '\0';
    for (int i = 0; i < 5; ++i) {
      if (pnmOut[i] < 0x20 || pnmOut[i] > 0x7e) pnmOut[i] = '?';
    }
  }
}

#ifdef KERNEL

struct sm8750_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };
extern "C" int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);

struct Controller {
  uint32_t mode = kModeDisabled;  // 1=RO, 2=RW
  IOLock *lock = nullptr;
  IOMemoryMap *gccMap = nullptr, *tlmmSdcc2Map = nullptr, *tlmmCdMap = nullptr, *sdhciMap = nullptr;
  uintptr_t gccBase = 0, tlmmSdcc2Base = 0, tlmmCdBase = 0, sdhciBase = 0;
  uint8_t *ioBuf = nullptr;
  uint32_t vddAddr = 0, vddIoAddr = 0;

  bool hwMapped = false, clocksOn = false, hwQuiesced = false;
  bool cardPresent = false, ejected = false, sdhc = false, highSpeed = false;
  bool suspended = false, wasPresentBeforeSleep = false;
  volatile uint32_t suspending = 0;
  uint32_t rca = 0, busClockHz = 0, busBits = 1;
  uint64_t totalSectors = 0, ioReads = 0, ioWrites = 0, ioErrors = 0;
  uint16_t hostVer = 0, mbrSig = 0;
  uint32_t mciVer = 0, cdIoLast = 0, lastErr = 0;
  uint8_t cidMid = 0;
  char cidPnm[6] = "SD";
  char productStr[32] = "Legion Y700 TF";
  const char *lastStep = "idle";

  static inline uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
  }
  static inline uint32_t rd32(uintptr_t b, uint32_t o) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + o);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
  }
  static inline uint16_t rd16(uintptr_t b, uint32_t o) {
    uint16_t v = *reinterpret_cast<volatile uint16_t *>(b + o);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
  }
  static inline uint8_t rd8(uintptr_t b, uint32_t o) {
    uint8_t v = *reinterpret_cast<volatile uint8_t *>(b + o);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
  }
  static inline void wr32(uintptr_t b, uint32_t o, uint32_t v) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(b + o) = v;
    __asm__ volatile("dsb sy" ::: "memory");
  }
  static inline void wr16(uintptr_t b, uint32_t o, uint16_t v) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint16_t *>(b + o) = v;
    __asm__ volatile("dsb sy" ::: "memory");
  }
  static inline void wr8(uintptr_t b, uint32_t o, uint8_t v) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint8_t *>(b + o) = v;
    __asm__ volatile("dsb sy" ::: "memory");
  }

  static uintptr_t mapRegion(uint64_t phys, uint64_t bytes, IOMemoryMap **keep) {
    IODeviceMemory *m = IODeviceMemory::withRange(phys, bytes);
    if (!m) return 0;
    IOMemoryMap *map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!map) return 0;
    if (keep) *keep = map;
    return static_cast<uintptr_t>(map->getVirtualAddress());
  }

  bool lookupRegulators() {
    IOMemoryMap *cmdMap = nullptr;
    uintptr_t va = mapRegion(kCmdDbPhys, kCmdDbSize, &cmdMap);
    if (!va) {
      IOLog("EldenSdhc: failed to map cmd-db @ 0x%llx\n", kCmdDbPhys);
      return false;
    }
    const void *base = reinterpret_cast<const void *>(va);
    vddAddr = cmdDbLookup(base, static_cast<size_t>(kCmdDbSize), "ldob9");
    vddIoAddr = cmdDbLookup(base, static_cast<size_t>(kCmdDbSize), "ldob8");
    if (cmdMap) cmdMap->release();
    IOLog("EldenSdhc: cmd-db vmmc(ldob9)=0x%x vqmmc(ldob8)=0x%x\n", vddAddr, vddIoAddr);
    return vddAddr != 0 && vddIoAddr != 0;
  }

  bool setRail(uint32_t addr, uint32_t mv, bool enable) {
    if (!addr) return false;
    if (enable) {
      const sm8750_rpmh_cmd batch[3] = {
          {addr + kVrmRegVoltage, mv, 1u},
          {addr + kVrmRegMode, kVrmModeNpm, 1u},
          {addr + kVrmRegEnable, 1u, 1u},
      };
      const int kr = sm8750_rpmh_write_batch(kRpmhStateActive, batch, 3u);
      if (kr != 0) {
        IOLog("EldenSdhc: rpmh on addr=0x%x kr=%d\n", addr, kr);
        return false;
      }
    } else {
      const sm8750_rpmh_cmd batch[1] = {{addr + kVrmRegEnable, 0u, 1u}};
      const int kr = sm8750_rpmh_write_batch(kRpmhStateActive, batch, 1u);
      if (kr != 0) {
        IOLog("EldenSdhc: rpmh off addr=0x%x kr=%d\n", addr, kr);
        return false;
      }
    }
    return true;
  }

  void powerRailsOn() {
    setRail(vddAddr, kVddMv, true);
    setRail(vddIoAddr, kVddIoMv, true);
    IOSleep(15);
    wr32(tlmmSdcc2Base, 0, kTlmmSdcc2On);
    IOSleep(2);
  }

  void powerRailsOff() {
    if (tlmmSdcc2Base) wr32(tlmmSdcc2Base, 0, kTlmmSdcc2Off);
    setRail(vddIoAddr, kVddIoMv, false);
    setRail(vddAddr, kVddMv, false);
    IOSleep(25);
  }

  bool readCardDetectRaw() {
    uint32_t io = rd32(tlmmCdBase, kTlmmGpioInOut);
    cdIoLast = io;
    return (io & 1u) != 0u;
  }

  bool gccSetAppsClock(const RcgConfig &cfg) {
    uint32_t cmd = rd32(gccBase, kGccSdcc2CmdRcgr);
    wr32(gccBase, kGccSdcc2CmdRcgr, cmd | kRcgCmdRootEn);
    if (((cfg.cfg >> 12) & 3u) == 2u) {
      wr32(gccBase, kGccSdcc2M, cfg.m);
      wr32(gccBase, kGccSdcc2N, cfg.n);
      wr32(gccBase, kGccSdcc2D, cfg.d);
    }
    wr32(gccBase, kGccSdcc2CfgRcgr, cfg.cfg);
    wr32(gccBase, kGccSdcc2CmdRcgr, cmd | kRcgCmdRootEn | kRcgCmdUpdate);
    for (int i = 0; i < 1000; ++i) {
      if ((rd32(gccBase, kGccSdcc2CmdRcgr) & kRcgCmdUpdate) == 0) {
        busClockHz = cfg.hz;
        return true;
      }
      IODelay(10);
    }
    IOLog("EldenSdhc: GCC RCG update timeout (%u Hz)\n", cfg.hz);
    return false;
  }

  bool gccWaitCbcr(uint32_t off, const char *label) {
    wr32(gccBase, off, rd32(gccBase, off) | kCbcrEnable);
    for (int i = 0; i < 1000; ++i) {
      if ((rd32(gccBase, off) & kCbcrClkOff) == 0) return true;
      IODelay(10);
    }
    IOLog("EldenSdhc: GCC %s CBCR timeout (0x%x)\n", label, rd32(gccBase, off));
    return false;
  }

  void gccDisableClocks() {
    if (!gccBase || !clocksOn) return;
    wr32(gccBase, kGccSdcc2AppsCbcr, rd32(gccBase, kGccSdcc2AppsCbcr) & ~kCbcrEnable);
    wr32(gccBase, kGccSdcc2AhbCbcr, rd32(gccBase, kGccSdcc2AhbCbcr) & ~kCbcrEnable);
    clocksOn = false;
  }

  bool gccResetAndEnableClocks() {
    wr32(gccBase, kGccSdcc2Bcr, 1u);
    IODelay(100);
    wr32(gccBase, kGccSdcc2Bcr, 0u);
    IODelay(100);
    if (!gccWaitCbcr(kGccSdcc2AhbCbcr, "AHB")) return false;
    if (!gccSetAppsClock(kClk400kHz)) return false;
    if (!gccWaitCbcr(kGccSdcc2AppsCbcr, "APPS")) return false;
    clocksOn = true;
    return true;
  }

  uint32_t handlePwrCtl(bool waitForEvent) {
    uint32_t st = rd32(sdhciBase, kMsmPwrctlStatus) & kMsmPwrIntMask;
    if (st == 0 && waitForEvent) {
      for (int i = 0; i < 1000; ++i) {
        st = rd32(sdhciBase, kMsmPwrctlStatus) & kMsmPwrIntMask;
        if (st != 0) break;
        IODelay(10);
      }
    }
    if (!st) return 0;
    for (int i = 0; i < 50; ++i) {
      wr32(sdhciBase, kMsmPwrctlClear, st);
      if ((rd32(sdhciBase, kMsmPwrctlStatus) & st) == 0) break;
      IODelay(10);
    }
    uint32_t ack = 0;
    if (st & (kMsmPwrBusOn | kMsmPwrBusOff)) ack |= kMsmPwrBusSuccess;
    if (st & (kMsmPwrIoHigh | kMsmPwrIoLow)) ack |= kMsmPwrIoSuccess;
    if (ack) wr32(sdhciBase, kMsmPwrctlCtl, ack);
    uint32_t vs = rd32(sdhciBase, kMsmVendorSpec);
    vs |= kMsmIoPadPwrSwEn;
    vs &= ~kMsmIoPadPwrSw;
    wr32(sdhciBase, kMsmVendorSpec, vs);
    return st;
  }

  bool sdhciReset(uint8_t mask) {
    wr8(sdhciBase, kRegSoftwareReset, mask);
    for (int i = 0; i < 2000; ++i) {
      handlePwrCtl(false);
      if ((rd8(sdhciBase, kRegSoftwareReset) & mask) == 0) {
        if (mask & kResetAll) handlePwrCtl(false);
        return true;
      }
      IODelay(50);
    }
    IOLog("EldenSdhc: SW reset 0x%x timeout\n", mask);
    return false;
  }

  bool sdhciSetBusClock(const RcgConfig &cfg) {
    wr16(sdhciBase, kRegClockControl, 0);
    IODelay(50);
    if (!gccSetAppsClock(cfg)) return false;
    wr16(sdhciBase, kRegClockControl, kClkIntEn);
    bool stable = false;
    for (int i = 0; i < 2000; ++i) {
      if (rd16(sdhciBase, kRegClockControl) & kClkIntStable) { stable = true; break; }
      IODelay(10);
    }
    if (!stable) {
      IOLog("EldenSdhc: internal clock unstable (0x%x)\n", rd16(sdhciBase, kRegClockControl));
      return false;
    }
    wr16(sdhciBase, kRegClockControl, static_cast<uint16_t>(kClkIntEn | kClkCardEn));
    IODelay(200);
    return true;
  }

  bool sdhciInitHost() {
    wr32(sdhciBase, kMsmVendorSpec, kMsmVendorPorVal);
    uint32_t vs = rd32(sdhciBase, kMsmVendorSpec);
    vs &= ~(kMsmClkPwrsave | kMsmHcMclkSelMask | kMsmHcSelectInEn | kMsmHcSelectInMask | kMsmIoPadPwrSw);
    vs |= (kMsmHcMclkSelDflt | kMsmIoPadPwrSwEn);
    wr32(sdhciBase, kMsmVendorSpec, vs);

    uint32_t vs3 = rd32(sdhciBase, kMsmVendorSpec3);
    vs3 &= ~kMsmPwrsaveDll;
    wr32(sdhciBase, kMsmVendorSpec3, vs3);

    uint32_t caps = rd32(sdhciBase, kRegCapabilities);
    wr32(sdhciBase, kMsmVendorCaps0, caps | kMsmCanVdd300);
    wr32(sdhciBase, kMsmPwrctlMask, 0);
    handlePwrCtl(false);

    if (!sdhciReset(kResetAll)) return false;
    vs = rd32(sdhciBase, kMsmVendorSpec);
    vs &= ~(kMsmClkPwrsave | kMsmHcMclkSelMask | kMsmHcSelectInEn | kMsmHcSelectInMask | kMsmIoPadPwrSw);
    vs |= (kMsmHcMclkSelDflt | kMsmIoPadPwrSwEn);
    wr32(sdhciBase, kMsmVendorSpec, vs);

    wr32(sdhciBase, kRegIntEnable, kIntStatusEnableAll);
    wr32(sdhciBase, kRegSignalEnable, 0);
    wr32(sdhciBase, kRegIntStatus, 0xffffffffu);
    wr8(sdhciBase, kRegTimeoutControl, 0x0eu);
    wr8(sdhciBase, kRegHostControl, 0);
    wr16(sdhciBase, kRegHostControl2, 0);

    wr8(sdhciBase, kRegPowerControl, static_cast<uint8_t>(kPwr300V | kPwrOn));
    uint32_t pwrSt = handlePwrCtl(true);
    hostVer = rd16(sdhciBase, kRegHostVersion);
    mciVer = rd32(sdhciBase, kMsmCoreMciVersion);
    IOLog("EldenSdhc: host ver=0x%04x mci=0x%08x caps=0x%08x pwrAck=0x%x\n", hostVer, mciVer, caps, pwrSt);
    if (!sdhciSetBusClock(kClk400kHz)) return false;
    IOSleep(5);
    return true;
  }

  bool waitPresentClear(uint32_t mask, uint32_t timeoutMs) {
    const uint64_t deadline = nowMs() + timeoutMs;
    while (true) {
      if ((rd32(sdhciBase, kRegPresentState) & mask) == 0) return true;
      if (nowMs() >= deadline) return false;
      IODelay(10);
    }
  }

  bool sendCmd(uint8_t cmdIdx, uint32_t arg, uint16_t flags, uint32_t resp[4], bool quiet = false) {
    const bool waitBusy = (flags & 0x03u) == kCmdRespShortBusy;
    const uint32_t inhibit = waitBusy ? (kPrsCmdInhibit | kPrsDataInhibit) : kPrsCmdInhibit;
    if (!waitPresentClear(inhibit, 500)) {
      if (!quiet) IOLog("EldenSdhc: CMD%u inhibit timeout\n", cmdIdx);
      sdhciReset(kResetCmd | kResetData);
      return false;
    }
    wr32(sdhciBase, kRegIntStatus, 0xffffffffu);
    wr32(sdhciBase, kRegArgument, arg);
    wr16(sdhciBase, kRegTransferMode, 0);
    wr16(sdhciBase, kRegCommand, static_cast<uint16_t>((uint16_t(cmdIdx) << 8) | (flags & 0xffu)));

    const uint64_t deadline = nowMs() + 500;
    uint32_t st = 0;
    while (true) {
      st = rd32(sdhciBase, kRegIntStatus);
      if (st & (kIntResponse | kIntErrorMask)) break;
      if (nowMs() >= deadline) {
        if (!quiet) IOLog("EldenSdhc: CMD%u timeout (st=0x%x)\n", cmdIdx, st);
        sdhciReset(kResetCmd);
        return false;
      }
      IODelay(5);
    }
    if (st & kIntErrorMask) {
      if (!quiet) IOLog("EldenSdhc: CMD%u err st=0x%x\n", cmdIdx, st);
      wr32(sdhciBase, kRegIntStatus, st);
      sdhciReset(kResetCmd | kResetData);
      return false;
    }
    wr32(sdhciBase, kRegIntStatus, kIntResponse);
    if (resp) {
      resp[0] = rd32(sdhciBase, kRegResponse0 + 0);
      resp[1] = rd32(sdhciBase, kRegResponse0 + 4);
      resp[2] = rd32(sdhciBase, kRegResponse0 + 8);
      resp[3] = rd32(sdhciBase, kRegResponse0 + 12);
    }
    if (waitBusy) {
      const uint64_t bdl = nowMs() + 2000;
      while (true) {
        st = rd32(sdhciBase, kRegIntStatus);
        if (st & kIntErrorMask) {
          wr32(sdhciBase, kRegIntStatus, st);
          sdhciReset(kResetCmd | kResetData);
          return false;
        }
        if (st & kIntDataEnd) { wr32(sdhciBase, kRegIntStatus, kIntDataEnd); break; }
        if (nowMs() >= bdl) { sdhciReset(kResetCmd | kResetData); return false; }
        IODelay(10);
      }
    }
    return true;
  }

  bool sendAppCmd(uint8_t acmdIdx, uint32_t arg, uint16_t flags, uint32_t rcaArg, uint32_t resp[4], bool quiet = false) {
    uint32_t r55[4] = {};
    if (!sendCmd(55, rcaArg, kCmdRespShort | kCmdCrc | kCmdIndex, r55, quiet)) return false;
    return sendCmd(acmdIdx, arg, flags, resp, quiet);
  }

  bool pioTransfer(uint8_t cmdIdx, uint32_t arg, bool isRead, uint16_t blkSize, uint16_t blkCount, uint8_t *buf) {
    if (!isRead && !allowWriteForMode(mode)) return false;
    if (!waitPresentClear(kPrsCmdInhibit | kPrsDataInhibit, 1000)) {
      sdhciReset(kResetCmd | kResetData);
      return false;
    }
    wr32(sdhciBase, kRegIntStatus, 0xffffffffu);
    wr16(sdhciBase, kRegBlockSize, blkSize);
    wr16(sdhciBase, kRegBlockCount, blkCount);
    wr32(sdhciBase, kRegArgument, arg);
    uint16_t xfer = isRead ? kXferRead : 0u;
    if (blkCount > 1) xfer |= (kXferMulti | kXferBlkCntEn);
    wr16(sdhciBase, kRegTransferMode, xfer);
    wr16(sdhciBase, kRegCommand, static_cast<uint16_t>((uint16_t(cmdIdx) << 8) | kCmdRespShort | kCmdCrc | kCmdIndex | kCmdData));

    const uint64_t cmdDl = nowMs() + 500;
    uint32_t st = 0;
    while (true) {
      st = rd32(sdhciBase, kRegIntStatus);
      if (st & (kIntResponse | kIntErrorMask)) break;
      if (nowMs() >= cmdDl) { sdhciReset(kResetCmd | kResetData); return false; }
      IODelay(2);
    }
    if (st & kIntErrorMask) {
      wr32(sdhciBase, kRegIntStatus, st);
      sdhciReset(kResetCmd | kResetData);
      return false;
    }
    wr32(sdhciBase, kRegIntStatus, kIntResponse);

    const uint32_t wordsPerBlock = blkSize / 4u;
    const uint32_t readyInt = isRead ? kIntDataAvail : kIntSpaceAvail;
    const uint32_t readyPrs = isRead ? kPrsDataAvail : kPrsSpaceAvail;
    volatile uint32_t *fifo = reinterpret_cast<volatile uint32_t *>(sdhciBase + kRegBuffer);

    for (uint16_t b = 0; b < blkCount; ++b) {
      const uint64_t blkDl = nowMs() + 1500;
      while (true) {
        st = rd32(sdhciBase, kRegIntStatus);
        if (st & kIntErrorMask) {
          wr32(sdhciBase, kRegIntStatus, st);
          sdhciReset(kResetCmd | kResetData);
          if (blkCount > 1) sendCmd(12, 0, kCmdRespShortBusy | kCmdCrc | kCmdIndex | kCmdAbort, nullptr, true);
          return false;
        }
        if ((st & readyInt) || (rd32(sdhciBase, kRegPresentState) & readyPrs)) {
          wr32(sdhciBase, kRegIntStatus, readyInt);
          break;
        }
        if (nowMs() >= blkDl) {
          sdhciReset(kResetCmd | kResetData);
          if (blkCount > 1) sendCmd(12, 0, kCmdRespShortBusy | kCmdCrc | kCmdIndex | kCmdAbort, nullptr, true);
          return false;
        }
        IODelay(2);
      }
      uint8_t *dst = buf + static_cast<size_t>(b) * blkSize;
      if (isRead) {
        for (uint32_t w = 0; w < wordsPerBlock; ++w) {
          uint32_t v = *fifo;
          dst[w * 4 + 0] = static_cast<uint8_t>(v & 0xffu);
          dst[w * 4 + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
          dst[w * 4 + 2] = static_cast<uint8_t>((v >> 16) & 0xffu);
          dst[w * 4 + 3] = static_cast<uint8_t>((v >> 24) & 0xffu);
        }
      } else {
        for (uint32_t w = 0; w < wordsPerBlock; ++w) {
          uint32_t v = uint32_t(dst[w * 4 + 0]) | (uint32_t(dst[w * 4 + 1]) << 8) |
                       (uint32_t(dst[w * 4 + 2]) << 16) | (uint32_t(dst[w * 4 + 3]) << 24);
          *fifo = v;
        }
      }
      __asm__ volatile("dsb sy" ::: "memory");
    }

    const uint64_t endDl = nowMs() + 2500;
    while (true) {
      st = rd32(sdhciBase, kRegIntStatus);
      if (st & kIntErrorMask) {
        wr32(sdhciBase, kRegIntStatus, st);
        sdhciReset(kResetCmd | kResetData);
        if (blkCount > 1) sendCmd(12, 0, kCmdRespShortBusy | kCmdCrc | kCmdIndex | kCmdAbort, nullptr, true);
        return false;
      }
      if (st & kIntDataEnd) { wr32(sdhciBase, kRegIntStatus, kIntDataEnd); break; }
      if (nowMs() >= endDl) {
        sdhciReset(kResetCmd | kResetData);
        if (blkCount > 1) sendCmd(12, 0, kCmdRespShortBusy | kCmdCrc | kCmdIndex | kCmdAbort, nullptr, true);
        return false;
      }
      IODelay(5);
    }

    if (blkCount > 1) {
      if (!sendCmd(12, 0, kCmdRespShortBusy | kCmdCrc | kCmdIndex | kCmdAbort, nullptr)) return false;
    }

    if (!isRead) {
      const uint64_t wrDl = nowMs() + 3000;
      while (true) {
        uint32_t r13[4] = {};
        if (!sendCmd(13, rca, kCmdRespShort | kCmdCrc | kCmdIndex, r13)) return false;
        if ((r13[0] & (1u << 8)) && (((r13[0] >> 9) & 0xfu) == 4u)) break;
        if (nowMs() >= wrDl) return false;
        IODelay(50);
      }
    }
    return true;
  }

  bool transferBlocksLocked(uint64_t lba, uint32_t count, bool isRead, uint8_t *buf) {
    if (!count || count > kMaxChunkBlocks) return false;
    if (!isRead && !allowWriteForMode(mode)) return false;
    const uint32_t arg = sdhc ? static_cast<uint32_t>(lba) : static_cast<uint32_t>(lba << 9);
    const uint8_t cmdIdx = isRead ? (count > 1 ? 18 : 17) : (count > 1 ? 25 : 24);
    for (int attempt = 0; attempt < 3; ++attempt) {
      if (pioTransfer(cmdIdx, arg, isRead, kBlockSize, static_cast<uint16_t>(count), buf)) return true;
      IODelay(1000);
    }
    return false;
  }

  bool initCardLocked() {
    cardPresent = false; sdhc = false; highSpeed = false; rca = 0; totalSectors = 0;
    lastStep = "rails"; lastErr = 0;
    powerRailsOff();
    powerRailsOn();
    lastStep = "gcc";
    if (!gccResetAndEnableClocks()) return false;
    lastStep = "host";
    if (!sdhciInitHost()) return false;

    lastStep = "cmd0";
    if (!sendCmd(0, 0, kCmdRespNone, nullptr)) return false;
    IOSleep(2);

    lastStep = "cmd8";
    uint32_t r8[4] = {};
    const bool v2 = sendCmd(8, 0x000001aau, kCmdRespShort | kCmdCrc | kCmdIndex, r8, true) && ((r8[0] & 0xfffu) == 0x1aau);

    lastStep = "acmd41";
    const uint32_t ocrArg = v2 ? 0x40ff8000u : 0x00ff8000u;
    uint32_t ocr = 0;
    const uint64_t ocrDl = nowMs() + 1500;
    while (true) {
      uint32_t r41[4] = {};
      if (!sendAppCmd(41, ocrArg, kCmdRespShort, 0, r41, true)) {
        if (nowMs() >= ocrDl) { lastErr = rd32(sdhciBase, kRegPresentState); return false; }
        IOSleep(10);
        continue;
      }
      ocr = r41[0];
      if (ocr & (1u << 31)) break;
      if (nowMs() >= ocrDl) { lastErr = ocr; return false; }
      IOSleep(10);
    }
    sdhc = (ocr & (1u << 30)) != 0;

    lastStep = "cmd2";
    uint32_t cid[4] = {};
    if (!sendCmd(2, 0, kCmdRespLong | kCmdCrc, cid)) return false;
    decodeCidProduct(cid, &cidMid, cidPnm);

    lastStep = "cmd3";
    uint32_t r3[4] = {};
    if (!sendCmd(3, 0, kCmdRespShort | kCmdCrc | kCmdIndex, r3)) return false;
    rca = r3[0] & 0xffff0000u;

    lastStep = "cmd9";
    uint32_t csd[4] = {};
    if (!sendCmd(9, rca, kCmdRespLong | kCmdCrc, csd)) return false;
    const int csdVer = decodeCsdSectors(csd, &totalSectors);
    if (csdVer < 0 || !totalSectors) { lastErr = csd[3]; return false; }

    lastStep = "cmd7";
    uint32_t r7[4] = {};
    if (!sendCmd(7, rca, kCmdRespShortBusy | kCmdCrc | kCmdIndex, r7)) return false;
    if (!sdhc) {
      lastStep = "cmd16";
      if (!sendCmd(16, kBlockSize, kCmdRespShort | kCmdCrc | kCmdIndex, nullptr)) return false;
    }

    lastStep = "clk25";
    if (!sdhciSetBusClock(kClk25MHz)) return false;

    uint8_t scr[8] = {};
    uint32_t r55[4] = {};
    const bool hasScr = sendCmd(55, rca, kCmdRespShort | kCmdCrc | kCmdIndex, r55) && pioTransfer(51, 0, true, 8, 1, scr);
    const uint8_t sdSpec = hasScr ? (scr[0] & 0x0fu) : 0u;
    const uint8_t busWidths = hasScr ? (scr[1] & 0x0fu) : 0x05u;

    bool fourBit = false;
    if (busWidths & 0x04u) {
      if (sendAppCmd(6, 2u, kCmdRespShort | kCmdCrc | kCmdIndex, rca, nullptr)) {
        wr8(sdhciBase, kRegHostControl, static_cast<uint8_t>(rd8(sdhciBase, kRegHostControl) | kHostCtrl4Bit));
        fourBit = true;
      }
    }

    bool hsOk = false;
    if (sdSpec >= 1u) {
      uint8_t sw[64] = {};
      if (pioTransfer(6, 0x00fffff1u, true, 64, 1, sw) && (sw[13] & 0x02u) &&
          pioTransfer(6, 0x80fffff1u, true, 64, 1, sw) && ((sw[16] & 0x0fu) == 1u)) {
        wr8(sdhciBase, kRegHostControl, static_cast<uint8_t>(rd8(sdhciBase, kRegHostControl) | kHostCtrlHiSpd));
        if (sdhciSetBusClock(kClk50MHz) && transferBlocksLocked(0, 1, true, ioBuf)) {
          hsOk = true;
        } else {
          wr8(sdhciBase, kRegHostControl, static_cast<uint8_t>(rd8(sdhciBase, kRegHostControl) & ~kHostCtrlHiSpd));
          sdhciSetBusClock(kClk25MHz);
        }
      }
    }

    if (!hsOk) {
      lastStep = "read0";
      if (!transferBlocksLocked(0, 1, true, ioBuf)) return false;
    }

    mbrSig = static_cast<uint16_t>(ioBuf[510]) | (static_cast<uint16_t>(ioBuf[511]) << 8);
    busBits = fourBit ? 4u : 1u;
    highSpeed = hsOk;
    cardPresent = true;
    lastStep = "ok";
    lastErr = 0;
    snprintf(productStr, sizeof(productStr), "Legion Y700 TF %.5s", cidPnm);
    IOLog("EldenSdhc: READY mode=%s mid=0x%02x pnm=%s %s sectors=%llu (%llu MiB) %u-bit %u MHz mbr=0x%04x\n",
          allowWriteForMode(mode) ? "rw" : "ro", cidMid, cidPnm, sdhc ? "SDHC/XC" : "SDSC",
          totalSectors, (totalSectors * 512ULL) >> 20, busBits, busClockHz / 1000000u, mbrSig);
    return true;
  }

  void powerDownCardLocked() {
    if (hwMapped) {
      if (clocksOn) {
        wr16(sdhciBase, kRegClockControl, 0);
        wr8(sdhciBase, kRegPowerControl, 0);
        handlePwrCtl(false);
      }
      gccDisableClocks();
      powerRailsOff();
    }
    hwQuiesced = false;
    cardPresent = false;
    highSpeed = false;
    rca = 0;
    totalSectors = 0;
    busClockHz = 0;
  }

  void quiesceForSleepLocked() {
    if (!hwMapped || hwQuiesced) return;
    if (clocksOn) {
      wr16(sdhciBase, kRegClockControl, 0);
      wr8(sdhciBase, kRegPowerControl, 0);
      handlePwrCtl(false);
    }
    gccDisableClocks();
    powerRailsOff();
    hwQuiesced = true;
  }

  bool initHw(uint32_t runMode) {
    mode = runMode;
    lock = IOLockAlloc();
    ioBuf = static_cast<uint8_t *>(IOMallocZero(size_t(kMaxChunkBlocks) * kBlockSize));
    if (!lock || !ioBuf) return false;
    if (!lookupRegulators()) return false;
    gccBase = mapRegion(kGccSdcc2Phys, kGccSdcc2Size, &gccMap);
    tlmmSdcc2Base = mapRegion(kTlmmSdcc2Phys, kTlmmPageSize, &tlmmSdcc2Map);
    tlmmCdBase = mapRegion(kTlmmCdGpioPhys, kTlmmPageSize, &tlmmCdMap);
    sdhciBase = mapRegion(kSdhciPhys, kSdhciSize, &sdhciMap);
    if (!gccBase || !tlmmSdcc2Base || !tlmmCdBase || !sdhciBase) {
      IOLog("EldenSdhc: MMIO map failed\n");
      return false;
    }
    wr32(tlmmCdBase, kTlmmGpioCfg, kTlmmCdCfgInputPu);
    IODelay(200);
    hwMapped = true;
    const bool cd = readCardDetectRaw();
    IOLog("EldenSdhc: TB322FC SDCC2 ready (mode=%s, gpio55_cd=%d, io=0x%x)\n",
          allowWriteForMode(mode) ? "rw" : "ro", cd ? 1 : 0, cdIoLast);
    if (cd) {
      IOLockLock(lock);
      if (!initCardLocked()) {
        IOLog("EldenSdhc: initial card probe failed at step=%s err=0x%x\n", lastStep, lastErr);
        powerDownCardLocked();
      }
      IOLockUnlock(lock);
    }
    return true;
  }

  void teardown() {
    if (lock) {
      IOLockLock(lock);
      powerDownCardLocked();
      IOLockUnlock(lock);
    }
    if (sdhciMap) { sdhciMap->release(); sdhciMap = nullptr; sdhciBase = 0; }
    if (tlmmCdMap) { tlmmCdMap->release(); tlmmCdMap = nullptr; tlmmCdBase = 0; }
    if (tlmmSdcc2Map) { tlmmSdcc2Map->release(); tlmmSdcc2Map = nullptr; tlmmSdcc2Base = 0; }
    if (gccMap) { gccMap->release(); gccMap = nullptr; gccBase = 0; }
    if (ioBuf) { IOFree(ioBuf, size_t(kMaxChunkBlocks) * kBlockSize); ioBuf = nullptr; }
    if (lock) { IOLockFree(lock); lock = nullptr; }
    hwMapped = false;
  }
};

#endif  // KERNEL
}  // namespace elden_sdhc

#endif  // ELDEN_SDHC_H
