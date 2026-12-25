// SPDX-License-Identifier: GPL-2.0-only
// Clean-room SM8750 CAMSS Phase C2/C3 RAW10 DMA capture & live 30 fps ping-pong engine for
// Lenovo Legion Y700 Gen 4 (TB322FC / elden) front camera (GC08A8 on CSIPHY4).
// CSIPHY v2.4 lane table originally from Linux camss-csiphy-3ph-1-0.c (GPL-2.0-only).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "Gc08a8.h"
#include "Gc08a8Regs.h"
#include "S5kjns.h"
#include "S5kjnsRegs.h"

namespace eldencamc2 {

// --- Hardware blocks (SM8750 / sm8750-lenovo-elden.dts) ---
constexpr uint64_t kCamCcBase     = 0x0ade0000ULL;
constexpr uint64_t kCsiphy3Base   = 0x0adaf000ULL;  // 0x0ada9000 + 3 * 0x2000
constexpr uint64_t kCsiphy4Base   = 0x0adb1000ULL;  // 0x0ada9000 + 4 * 0x2000
constexpr uint32_t kCsiphyBytes   = 0x2000u;
constexpr uint64_t kCsidLite0Base = 0x0ad6d000ULL;
constexpr uint32_t kCsidLiteBytes = 0x1000u;
constexpr uint64_t kTfeLite0Base  = 0x0ad6e000ULL;
constexpr uint32_t kTfeLiteBytes  = 0x3000u;
constexpr uint64_t kSmmuBase      = 0x15000000ULL;
constexpr uint32_t kSmmuBytes     = 0x100000u;
constexpr uint16_t kCamStreamId   = 0x1c00u;

// --- CAMCC PLL0 (Taycan ELU: 19.2 MHz x 62.5 = 1200 MHz, even /2 = 600 MHz, odd /3 = 400 MHz) ---
constexpr uint32_t kCcPll0          = 0x0000u;
constexpr uint32_t kPllOpmode       = 0x0004u;
constexpr uint32_t kPllLVal         = 0x0010u;
constexpr uint32_t kPllAlpha        = 0x0014u;
constexpr uint32_t kPllUserCtl      = 0x0018u;
constexpr uint32_t kPllUserCtlU     = 0x001cu;
constexpr uint32_t kPllConfigCtl    = 0x0020u;
constexpr uint32_t kPllConfigCtlU   = 0x0024u;
constexpr uint32_t kPllConfigCtlU1  = 0x0028u;
constexpr uint32_t kPll0LVal        = 0x3eu | (0x44u << 16);
constexpr uint32_t kPll0Alpha       = 0x8000u;
constexpr uint32_t kPll0ConfigCtl   = 0x19660387u;
constexpr uint32_t kPll0ConfigCtlU  = 0x098060a0u;
constexpr uint32_t kPll0ConfigCtlU1 = 0xb416cb20u;
constexpr uint32_t kPll0UserCtl     = 0x00008400u;
constexpr uint32_t kPll0UserCtlU    = 0x00000002u;
constexpr uint32_t kPllOutputs      = 0x7u;
constexpr uint32_t kPllLockDet      = 1u << 31;
constexpr uint32_t kPllResetN       = 1u << 2;
constexpr uint32_t kPllOutctrl      = 1u << 0;
constexpr unsigned kPllLockUs       = 1500u;

// --- CAMCC L3 RCGs & Branches for CSIPHY4 + CSID-lite0 + TFE-lite0 ---
constexpr uint32_t kRcgRootOff      = 1u << 31;
constexpr uint32_t kRcgRootEn       = 1u << 1;
constexpr uint32_t kRcgUpdate       = 1u << 0;
constexpr uint32_t kRcgCfgOff       = 4u;
constexpr uint32_t kRcgCfgMask      = 0x1fu | (7u << 8) | (3u << 12);
constexpr uint32_t kRcgCfg400       = 5u | (1u << 8);  // PLL0 main (1200 MHz) / 3 = 400 MHz
constexpr uint32_t kRcgCfg200Even   = 5u | (2u << 8);  // PLL0 even (600 MHz) / 3 = 200 MHz
constexpr uint32_t kCbcrEnable      = 1u << 0;
constexpr uint32_t kCbcrClkOff      = 1u << 31;

constexpr uint32_t phyTimerRcg(unsigned phy)    { return 0x10004u + 0x20u * phy; }
constexpr uint32_t phyTimerBranch(unsigned phy) { return phyTimerRcg(phy) + 0x18u; }
constexpr uint32_t phyBranch(unsigned phy)      { return phyTimerRcg(phy) + 0x1cu; }

struct C2Rcg {
    const char *name;
    uint32_t off;
    uint32_t cfg;
    uint64_t hz;
};
constexpr C2Rcg kC2Rcgs[6] = {
    {"slow-ahb",      0x10100u,        0u,             19200000ULL},
    {"cphy-rx",       0x11068u,        kRcgCfg400,     400000000ULL},
    {"csi4-timer",    phyTimerRcg(4u), kRcgCfg400,     400000000ULL},
    {"ife-lite",      0x11150u,        kRcgCfg400,     400000000ULL},
    {"ife-lite-csid", 0x1117cu,        kRcgCfg400,     400000000ULL},
    {"camnoc-rt-axi", 0x112e8u,        kRcgCfg200Even, 200000000ULL},
};

struct C2Branch {
    const char *name;
    uint32_t off;
    bool halt;
};
constexpr C2Branch kC2Branches[12] = {
    {"top-ahb",            0x113acu,           true},
    {"top-fast-ahb",       0x1139cu,           true},
    {"csiphy4",            phyBranch(4u),      true},
    {"csi4-timer",         phyTimerBranch(4u), true},
    {"camnoc-rt-axi",      0x11300u,           true},
    {"camnoc-nrt-axi",     0x11310u,           false},
    {"camnoc-rt-ife-lite", 0x11178u,           true},
    {"ife-lite-ahb",       0x111a8u,           true},
    {"ife-lite",           0x11168u,           true},
    {"ife-lite-csid",      0x11194u,           true},
    {"ife-lite-cphy-rx",   0x111a4u,           true},
    {"qdss-debug-xo",      0x11348u,           true},
};

// --- CSIPHY4 ---
constexpr uint32_t kCsiphyCommon     = 0x1000u;
constexpr uint32_t kCsiphyStatusBase = 0x1138u;
constexpr uint32_t kCsiphyClkEnable  = 1u << 7;
constexpr uint32_t kCsiphyPwrdnB     = 1u << 0;
constexpr uint32_t kCsiphyShowRevId  = 1u << 1;
constexpr uint32_t kCsiphyCtrl7Val   = 2u;
constexpr unsigned kCsiphyResetUs    = 8000u;

constexpr uint32_t csiphyCtrl(unsigned n)   { return kCsiphyCommon + 4u * n; }
constexpr uint32_t csiphyStatus(unsigned n) { return kCsiphyStatusBase + 4u * n; }

constexpr uint32_t csiphyLaneMask(unsigned lanes) {
    uint32_t v = kCsiphyClkEnable;
    for (unsigned i = 0; i < lanes; ++i) v |= (1u << (2u * i));
    return v;
}

constexpr uint8_t csiphySettle(uint64_t linkHz, uint64_t timerHz) {
    if (!linkHz || !timerHz) return 0u;
    const uint32_t ui = uint32_t(1000000000000ULL / linkHz) / 2u;
    const uint32_t settle = 85000u + 6u * ui;
    const uint32_t period = uint32_t(1000000000000ULL / timerHz);
    const uint32_t ticks = settle / period;
    return ticks > 6u ? uint8_t(ticks - 6u) : 0u;
}

struct CsiphyLaneReg {
    uint16_t offset;
    uint8_t value;
    uint8_t kind;
    uint16_t delayUs;
};

// 103-entry SM8750 CSIPHY v2.4 3-phase lane sequence (Linux camss-csiphy-3ph-1-0.c).
// kind == 2: substitute computed settle count; kind == 4/7: skip (dnp / skew calibration).
constexpr CsiphyLaneReg kCsiphyV24LaneRegs[103] = {
    {0x0094, 0x00, 0, 0},   {0x00a0, 0x00, 0, 0},   {0x0090, 0x0f, 0, 0},   {0x0098, 0x08, 0, 0},
    {0x0094, 0x07, 0, 209}, {0x0030, 0x00, 0, 0},   {0x0000, 0x8c, 0, 0},   {0x0038, 0xfe, 0, 0},
    {0x002c, 0x01, 0, 0},   {0x0034, 0x0f, 0, 0},   {0x001c, 0x0a, 0, 0},   {0x0014, 0x60, 0, 0},
    {0x003c, 0xb8, 0, 0},   {0x0004, 0x0c, 0, 0},   {0x0020, 0x00, 0, 0},   {0x0008, 0x19, 2, 0},
    {0x0010, 0x52, 0, 0},   {0x0094, 0xd7, 7, 0},   {0x005c, 0x54, 7, 0},   {0x0060, 0xfd, 7, 0},
    {0x0064, 0x7f, 7, 0},
    {0x0494, 0x00, 0, 0},   {0x04a0, 0x00, 0, 0},   {0x0490, 0x0f, 0, 0},   {0x0498, 0x08, 0, 0},
    {0x0494, 0x07, 0, 209}, {0x0430, 0x00, 0, 0},   {0x0400, 0x8c, 0, 0},   {0x0438, 0xfe, 0, 0},
    {0x042c, 0x01, 0, 0},   {0x0434, 0x0f, 0, 0},   {0x041c, 0x0a, 0, 0},   {0x0414, 0x60, 0, 0},
    {0x043c, 0xb8, 0, 0},   {0x0404, 0x0c, 0, 0},   {0x0420, 0x00, 0, 0},   {0x0408, 0x19, 2, 0},
    {0x0410, 0x52, 0, 0},   {0x0494, 0xd7, 7, 0},   {0x045c, 0x54, 7, 0},   {0x0460, 0xfd, 7, 0},
    {0x0464, 0x7f, 7, 0},
    {0x0894, 0x00, 0, 0},   {0x08a0, 0x00, 0, 0},   {0x0890, 0x0f, 0, 0},   {0x0898, 0x08, 0, 0},
    {0x0894, 0x07, 0, 209}, {0x0830, 0x00, 0, 0},   {0x0800, 0x8c, 0, 0},   {0x0838, 0xfe, 0, 0},
    {0x082c, 0x01, 0, 0},   {0x0834, 0x0f, 0, 0},   {0x081c, 0x0a, 0, 0},   {0x0814, 0x60, 0, 0},
    {0x083c, 0xb8, 0, 0},   {0x0804, 0x0c, 0, 0},   {0x0820, 0x00, 0, 0},   {0x0808, 0x19, 2, 0},
    {0x0810, 0x52, 0, 0},   {0x0894, 0xd7, 7, 0},   {0x085c, 0x54, 7, 0},   {0x0860, 0xfd, 7, 0},
    {0x0864, 0x7f, 7, 0},
    {0x0c94, 0x00, 0, 0},   {0x0ca0, 0x00, 0, 0},   {0x0c90, 0x0f, 0, 0},   {0x0c98, 0x08, 0, 0},
    {0x0c94, 0x07, 0, 209}, {0x0c30, 0x00, 0, 0},   {0x0c00, 0x8c, 0, 0},   {0x0c38, 0xfe, 0, 0},
    {0x0c2c, 0x01, 0, 0},   {0x0c34, 0x0f, 0, 0},   {0x0c1c, 0x0a, 0, 0},   {0x0c14, 0x60, 0, 0},
    {0x0c3c, 0xb8, 0, 0},   {0x0c04, 0x0c, 0, 0},   {0x0c20, 0x00, 0, 0},   {0x0c08, 0x19, 2, 0},
    {0x0c10, 0x52, 0, 0},   {0x0c94, 0xd7, 7, 0},   {0x0c5c, 0x54, 7, 0},   {0x0c60, 0xfd, 7, 0},
    {0x0c64, 0x7f, 7, 0},
    {0x0e94, 0x00, 0, 0},   {0x0ea0, 0x00, 0, 0},   {0x0e90, 0x0f, 0, 0},   {0x0e98, 0x08, 0, 0},
    {0x0e94, 0x07, 0, 209}, {0x0e30, 0x00, 0, 0},   {0x0e28, 0x04, 0, 0},   {0x0e00, 0x80, 0, 0},
    {0x0e0c, 0xff, 0, 0},   {0x0e38, 0x1f, 0, 0},   {0x0e2c, 0x01, 0, 0},   {0x0e34, 0x0f, 0, 0},
    {0x0e1c, 0x0a, 0, 0},   {0x0e14, 0x60, 0, 0},   {0x0e3c, 0xb8, 0, 0},   {0x0e04, 0x0c, 0, 0},
    {0x0e20, 0x00, 0, 0},   {0x0e08, 0x19, 2, 0},   {0x0e10, 0x52, 0, 0},
};

// --- CSID-lite0 (CSID 980-lite) ---
constexpr uint32_t kCsidRstCfg      = 0x00cu;
constexpr uint32_t kCsidRstCmd      = 0x010u;
constexpr uint32_t kCsidIrqCmd      = 0x014u;
constexpr uint32_t kCsidRupAup      = 0x018u;
constexpr uint32_t kCsidTopStatus   = 0x07cu;
constexpr uint32_t kCsidTopMask     = 0x080u;
constexpr uint32_t kCsidTopClear    = 0x084u;
constexpr uint32_t kCsidBufStatus   = 0x08cu;
constexpr uint32_t kCsidBufMask     = 0x090u;
constexpr uint32_t kCsidBufClear    = 0x094u;
constexpr uint32_t kCsidRxStatus    = 0x09cu;
constexpr uint32_t kCsidRxMask      = 0x0a0u;
constexpr uint32_t kCsidRxClear     = 0x0a4u;
constexpr uint32_t kCsidRdiStatus   = 0x0ecu;
constexpr uint32_t kCsidRdiMask     = 0x0f0u;
constexpr uint32_t kCsidRdiClear    = 0x0f4u;
constexpr uint32_t kCsidRxCfg0      = 0x200u;
constexpr uint32_t kCsidRxCfg1      = 0x204u;
constexpr uint32_t kCsidRdiCfg0     = 0x500u;
constexpr uint32_t kCsidRdiCtrl     = 0x504u;
constexpr uint32_t kCsidRdiCfg1     = 0x510u;

constexpr uint32_t kCsidRstDone     = 1u << 0;
constexpr uint32_t kCsidTopBufDone  = 1u << 13;
constexpr uint32_t kCsidBufRdi0     = 1u << 1;
constexpr uint32_t kCsidRstValue    = (1u << 4) | (1u << 0);
constexpr uint32_t kCsidRstCmdValue = (1u << 0) | (1u << 2);
constexpr uint32_t kCsidRupRdi0     = 1u << 4;
constexpr uint32_t kCsidAupRdi0     = 1u << 20;
constexpr uint32_t kRdiRupDone      = 1u << 23;
constexpr uint32_t kRdiInputSof     = 1u << 12;
constexpr uint32_t kRdiInputEof     = 1u << 9;
constexpr uint32_t kRdiCamifSof     = 1u << 4;
constexpr uint32_t kRdiCamifEof     = 1u << 3;
constexpr uint32_t kRdiErrors       = (1u << 2) | (1u << 13) | (1u << 14) | (1u << 18) | (1u << 19) | (1u << 26) | (1u << 27);
constexpr uint32_t kRdiMaskL3       = kRdiRupDone | kRdiInputSof | kRdiInputEof | kRdiCamifSof | kRdiCamifEof | kRdiErrors;
constexpr uint32_t kMipiRaw10       = 0x2bu;
constexpr uint32_t kDecodePayload   = 0xfu;
constexpr uint32_t kRdiCfg0Base     = (1u << 5) | (1u << 6) | (1u << 8) | (kDecodePayload << 12) | (kMipiRaw10 << 16);
constexpr uint32_t kRdiCfg0Enable   = 1u << 31;
constexpr uint32_t kRdiCfg1Mipi     = 1u << 15;
constexpr unsigned kCsidResetMs     = 500u;

constexpr uint32_t csidRxCfg0(unsigned lanes, unsigned phy) {
    return (lanes - 1u) | (0x3210u << 4) | ((phy + 1u) << 20);
}

// --- TFE-lite0 Write Master 0 ---
constexpr uint32_t kTfeCgcOverride = 0x208u;
constexpr uint32_t kTfeTestBus     = 0x328u;
constexpr uint32_t kWm0            = 0x700u;
constexpr uint32_t kWmCfg          = 0x00u;
constexpr uint32_t kWmImageAddr    = 0x04u;
constexpr uint32_t kWmFrameIncr    = 0x08u;
constexpr uint32_t kWmImageCfg0    = 0x0cu;
constexpr uint32_t kWmImageCfg2    = 0x14u;
constexpr uint32_t kWmPacker       = 0x18u;
constexpr uint32_t kWmSubPeriod    = 0x30u;
constexpr uint32_t kWmSubPattern   = 0x34u;
constexpr uint32_t kWmPrefetch     = 0x60u;
constexpr uint32_t kWmPrefetchMax  = 0x64u;
constexpr uint32_t kWmEnable       = 1u << 0;
constexpr uint32_t kWmFrameMode    = 1u << 16;
constexpr uint32_t kWmCgcAll       = 0x7ffffffu;
constexpr uint64_t kWmAddressLimit = 1ULL << 40;

// --- Apps SMMU (ARM MMU-500, VMSAv8-64 4 KiB translating window, up to 24 MiB for dual ping-pong) ---
constexpr uint32_t kIovaWindowBase = 0x20000000u;
constexpr uint32_t kIovaBlockBytes = 2u << 20;
constexpr uint32_t kIovaPageBytes  = 4096u;
constexpr uint32_t kMaxArenaBytes  = 36u << 20;
constexpr uint32_t kGuardBytes     = 65536u;
constexpr unsigned kMaxTablePages  = 2u + (kMaxArenaBytes / kIovaBlockBytes);  // 20 pages max
constexpr uint32_t kWindowEnd      = 512u * kIovaBlockBytes;

constexpr uint32_t frameArenaBytes(uint32_t frameBytes) {
    return ((frameBytes + (kIovaPageBytes - 1u)) & ~(kIovaPageBytes - 1u)) + kGuardBytes;
}

constexpr unsigned tablePagesForRange(uint32_t base, uint32_t bytes) {
    if (!bytes || (base & 0xfffu) || (bytes & 0xfffu) || base >= kWindowEnd || bytes > kWindowEnd - base) return 0u;
    const uint32_t firstL2 = base >> 21;
    const uint32_t lastL2 = (base + bytes - 1u) >> 21;
    return 2u + (lastL2 - firstL2 + 1u);
}

namespace smmu {

constexpr uint32_t kIdr0 = 0x020u, kIdr1 = 0x024u, kIdr2 = 0x028u;
constexpr uint32_t kIdr0S1ts = 1u << 30, kIdr0S2ts = 1u << 29, kIdr2Ptfs4k = 1u << 12;
constexpr uint32_t kTlbiAllNsNh = 0x068u, kTlbGSync = 0x070u, kTlbGStatus = 0x074u;
constexpr uint32_t smrOff(unsigned n)   { return 0x800u + 4u * n; }
constexpr uint32_t s2crOff(unsigned n)  { return 0xc00u + 4u * n; }
constexpr uint32_t cbarOff(unsigned n)  { return 0x1000u + 4u * n; }
constexpr uint32_t cba2rOff(unsigned n) { return 0x1800u + 4u * n; }

constexpr uint32_t kCbSctlr = 0x000u, kCbTcr2 = 0x010u, kCbTtbr0Lo = 0x020u, kCbTtbr0Hi = 0x024u;
constexpr uint32_t kCbTtbr1Lo = 0x028u, kCbTcr = 0x030u, kCbContextIdr = 0x034u;
constexpr uint32_t kCbMair0 = 0x038u, kCbMair1 = 0x03cu, kCbFsr = 0x058u;
constexpr uint32_t kCbTlbiAll = 0x618u, kCbTlbSync = 0x7f0u, kCbTlbStatus = 0x7f4u;

constexpr uint32_t kSctlrM       = 1u << 0;
constexpr uint32_t kSctlrCfre    = 1u << 5;
constexpr uint32_t kSctlrCfie    = 1u << 6;
constexpr uint32_t kSctlrCfcfg   = 1u << 7;
constexpr uint32_t kSctlrHupcf   = 1u << 8;
constexpr uint32_t kSctlrAsidpne = 1u << 12;
constexpr uint32_t kSctlrWindow  = kSctlrM | (1u << 1) | (1u << 2) | kSctlrCfre | kSctlrAsidpne;
constexpr uint32_t kSctlrReq     = kSctlrWindow & ~kSctlrAsidpne;
constexpr uint32_t kSctlrClear   = kSctlrCfie | kSctlrCfcfg | kSctlrHupcf;
constexpr uint32_t kCbarStage1   = (1u << 16) | (0xfu << 12) | (3u << 8);
constexpr uint32_t kFsrFaults    = 0xc00001feu;
constexpr uint32_t kTcrWindow    = 32u | (1u << 23);
constexpr uint32_t kMair0Nc      = 0x44u;
constexpr uint32_t kS2crFault    = 2u << 16;
constexpr unsigned kPaBits[6]    = {32u, 36u, 40u, 42u, 44u, 48u};
constexpr uint64_t kOutMask      = 0x0000fffffffff000ULL;
constexpr uint64_t kLeafRw       = (1ULL << 10) | (1ULL << 6) | (1ULL << 54) | (1ULL << 53);
constexpr uint64_t kDescPaLimit  = 1ULL << 48;

constexpr uint32_t kBankWords[9] = {
    kCbTcr2, kCbTcr, kCbTtbr0Lo, kCbTtbr0Hi, kCbTtbr1Lo, kCbTtbr1Lo + 4u, kCbContextIdr, kCbMair0, kCbMair1
};

constexpr uint32_t ttbr0Hi(uint64_t tablePa, unsigned bank) { return uint32_t(tablePa >> 32) | ((bank & 0xffu) << 16); }
constexpr uint32_t tcr2Window(unsigned pasize) { return uint32_t(pasize) | (7u << 15); }
constexpr uint64_t pageDesc(uint64_t pa)  { return (pa & kOutMask) | kLeafRw | 3ULL; }
constexpr uint64_t tableDesc(uint64_t pa) { return (pa & kOutMask) | 3ULL; }
constexpr bool fitsPhysical(uint64_t pa, uint64_t bytes, uint64_t limit) { return pa < limit && bytes <= limit - pa; }
constexpr bool s2crRestorable(uint32_t s2cr, unsigned banks) {
    const uint32_t t = (s2cr >> 16) & 3u;
    return t == 1u || t == 2u || (t == 0u && (s2cr & 0xffu) < banks);
}
constexpr bool cbarRestorable(uint32_t cbar, uint32_t idr0) {
    const uint32_t t = (cbar >> 16) & 3u;
    return t == 1u ? ((idr0 & kIdr0S1ts) != 0u) : ((idr0 & kIdr0S2ts) != 0u);
}

struct Window {
    uint64_t tablePa = 0;
    uint64_t *tables = nullptr;
    uint64_t tablePagePa[kMaxTablePages] = {};
    unsigned tablePages = 0;
    uint32_t base = kIovaWindowBase;
    uint32_t bytes = 0;
    uint32_t pages = 0;
};

struct RoutePlan {
    bool ok = false;
    bool reuse = false;
    const char *why = "unplanned";
    unsigned groups = 0, banks = 0, pages = 0, slot = ~0u, bank = ~0u, pasize = 0;
    uint32_t idr0 = 0, idr2 = 0, cb = 0;
    uint32_t foundSmr = 0, foundS2cr = 0, foundSctlr = 0, foundCbar = 0, foundCba2r = 0;
    uint32_t foundBank[9] = {};
};

struct Fault {
    uint32_t fsr = 0, farLo = 0, farHi = 0, fsynr0 = 0, gfsr = 0;
};

inline bool buildWindow(Window &w, uint64_t *tables, const uint64_t *tablePagePas, unsigned tablePages,
                        const uint64_t *pagePas, uint32_t pageCount, uint32_t base, uint64_t paLimit) {
    if (!tables || !tablePagePas || !pagePas || !pageCount || !paLimit || paLimit > kDescPaLimit || (base & 0xfffu))
        return false;
    const uint64_t bytes64 = uint64_t(pageCount) * kIovaPageBytes;
    if (bytes64 > kWindowEnd || base >= kWindowEnd || bytes64 > kWindowEnd - base) return false;
    const uint32_t bytes = uint32_t(bytes64);
    const unsigned needTables = tablePagesForRange(base, bytes);
    if (needTables < 3u || needTables > kMaxTablePages || tablePages < needTables) return false;
    for (unsigned i = 0; i < needTables; ++i) {
        if (!tablePagePas[i] || (tablePagePas[i] & 0xfffu) || !fitsPhysical(tablePagePas[i], kIovaPageBytes, paLimit))
            return false;
    }
    for (uint32_t i = 0; i < pageCount; ++i) {
        if (!pagePas[i] || (pagePas[i] & 0xfffu) || !fitsPhysical(pagePas[i], kIovaPageBytes, paLimit))
            return false;
    }
    memset(tables, 0, size_t(needTables) * 512u * sizeof(uint64_t));
    uint64_t *l1 = tables;
    uint64_t *l2 = tables + 512u;
    l1[0] = tableDesc(tablePagePas[1]);
    const uint32_t firstL2 = base >> 21;
    const uint32_t lastL2 = (base + bytes - 1u) >> 21;
    for (uint32_t b = firstL2; b <= lastL2; ++b) {
        l2[b] = tableDesc(tablePagePas[2u + (b - firstL2)]);
    }
    for (uint32_t i = 0; i < pageCount; ++i) {
        const uint32_t iova = base + i * kIovaPageBytes;
        const uint32_t l2Idx = (iova >> 21) & 511u;
        const uint32_t l3Idx = (iova >> 12) & 511u;
        uint64_t *l3 = tables + size_t(2u + (l2Idx - firstL2)) * 512u;
        l3[l3Idx] = pageDesc(pagePas[i]);
    }
    w.tablePa = tablePagePas[0];
    w.tables = tables;
    for (unsigned i = 0; i < needTables; ++i) w.tablePagePa[i] = tablePagePas[i];
    for (unsigned i = needTables; i < kMaxTablePages; ++i) w.tablePagePa[i] = 0;
    w.tablePages = needTables;
    w.base = base;
    w.bytes = bytes;
    w.pages = pageCount;
    return true;
}

inline const uint64_t *tablePageAt(const Window &w, uint64_t pa) {
    if (!w.tables || (pa & 0xfffu)) return nullptr;
    for (unsigned i = 0; i < w.tablePages && i < kMaxTablePages; ++i) {
        if (w.tablePagePa[i] == pa) return w.tables + size_t(i) * 512u;
    }
    return nullptr;
}

inline uint64_t translate(const Window &w, uint64_t iova) {
    if (!w.tables || !w.tablePages || (iova >> 32)) return 0;
    const uint64_t *l1 = tablePageAt(w, w.tablePa);
    if (!l1) return 0;
    const uint64_t d1 = l1[(iova >> 30) & 3u];
    if ((d1 & 3u) != 3u) return 0;
    const uint64_t *l2 = tablePageAt(w, d1 & kOutMask);
    if (!l2) return 0;
    const uint64_t d2 = l2[(iova >> 21) & 511u];
    if ((d2 & 3u) != 3u) return 0;
    const uint64_t *l3 = tablePageAt(w, d2 & kOutMask);
    if (!l3) return 0;
    const uint64_t d3 = l3[(iova >> 12) & 511u];
    if ((d3 & 3u) != 3u || !(d3 & (1ULL << 10))) return 0;
    return (d3 & kOutMask) | (iova & 0xfffu);
}

template <class Read>
inline RoutePlan planRoute(uint16_t stream, uint64_t smmuBytes, Read rd) {
    RoutePlan p{};
    p.idr0 = rd(kIdr0);
    p.idr2 = rd(kIdr2);
    const uint32_t idr1 = rd(kIdr1);
    if (!(p.idr0 & kIdr0S1ts) || !(p.idr2 & kIdr2Ptfs4k)) {
        p.why = "no_s1_4k";
        return p;
    }
    p.groups = p.idr0 & 0xffu;
    if (p.groups > 128u) p.groups = 128u;
    p.banks = idr1 & 0xffu;
    p.pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || !p.groups || p.banks < 2u || p.banks > 128u || p.pages > 128u ||
        uint64_t(p.pages + p.banks) * 4096ULL > smmuBytes) {
        p.why = "smmu_geom";
        return p;
    }
    const unsigned oas = (p.idr2 >> 4) & 0xfu;
    if (oas < 1u) {
        p.why = "smmu_oas_32";
        return p;
    }
    p.pasize = oas > 5u ? 5u : oas;

    uint64_t used[2] = {0, 0};
    unsigned freeSlot = ~0u, matches = 0;
    uint32_t matchSmr = 0, matchS2cr = 0;
    for (unsigned i = 0; i < p.groups; ++i) {
        const uint32_t smr = rd(smrOff(i));
        if (!(smr & 0x80000000u)) {
            if (freeSlot == ~0u) freeSlot = i;
            continue;
        }
        const uint32_t s2cr = rd(s2crOff(i));
        const uint32_t mask = (smr >> 16) & 0x7fffu;
        if (((smr ^ stream) & 0x7fffu & ~mask) == 0u) {
            ++matches;
            p.slot = i;
            matchSmr = smr;
            matchS2cr = s2cr;
            continue;
        }
        if (((s2cr >> 16) & 3u) == 0u) {
            used[(s2cr & 127u) / 64u] |= 1ULL << ((s2cr & 127u) % 64u);
        }
    }
    if (matches > 1u) {
        p.why = "multi_smr";
        return p;
    }
    if (matches == 1u) {
        const uint32_t type = (matchS2cr >> 16) & 3u;
        const bool masked = ((matchSmr >> 16) & 0x7fffu) != 0u;
        if (type == 1u) { p.why = "boot_bypass"; return p; }
        if (type == 0u) {
            const unsigned mb = matchS2cr & 0xffu;
            if (mb >= p.banks) { p.why = "bad_bank"; return p; }
            const uint32_t msctlr = rd((p.pages + mb) * 4096u);
            const uint32_t mcba2r = rd(cba2rOff(mb));
            if (msctlr & kSctlrM) { p.why = "bank_translating"; return p; }
            if (mcba2r & 1u) { p.why = "bank_64b_bypass"; return p; }
        }
        if (masked) { p.why = "masked_smr"; return p; }
        p.reuse = true;
    } else {
        if (freeSlot == ~0u) { p.why = "no_free_smr"; return p; }
        p.slot = freeSlot;
    }
    const unsigned own = (p.reuse && (((matchS2cr >> 16) & 3u) == 0u)) ? (matchS2cr & 0xffu) : ~0u;
    for (unsigned b = p.banks - 1u; b-- > 0u;) {
        if ((used[b / 64u] >> (b % 64u)) & 1u) continue;
        if ((rd((p.pages + b) * 4096u + kCbSctlr) & kSctlrM) && b != own) continue;
        p.bank = b;
        p.cb = (p.pages + b) * 4096u;
        p.foundSmr = rd(smrOff(p.slot));
        p.foundS2cr = rd(s2crOff(p.slot));
        p.foundSctlr = rd(p.cb);
        p.foundCbar = rd(cbarOff(p.bank));
        p.foundCba2r = rd(cba2rOff(p.bank));
        for (unsigned i = 0; i < 9u; ++i) p.foundBank[i] = rd(p.cb + kBankWords[i]);
        p.ok = true;
        p.why = p.reuse ? "reuse_slot" : "free_slot";
        return p;
    }
    p.why = "no_free_bank";
    return p;
}

template <class Read, class Write, class Expired>
inline const char *applyWindow(const RoutePlan &p, uint16_t stream, uint64_t tablePa, Read rd, Write wr, Expired expired) {
    if (!p.ok) return p.why;
    if (!tablePa || (tablePa & 0xfffu)) return "table_align";
    if (p.pasize >= 6u || !fitsPhysical(tablePa, kIovaPageBytes, 1ULL << kPaBits[p.pasize])) return "table_pa_oob";
    const uint32_t cb = p.cb;
    wr(cb + kCbSctlr, 0u);
    wr(cba2rOff(p.bank), 1u);
    wr(cbarOff(p.bank), kCbarStage1);
    wr(cb + kCbTcr2, tcr2Window(p.pasize));
    wr(cb + kCbTcr, kTcrWindow);
    wr(cb + kCbTtbr0Lo, uint32_t(tablePa));
    wr(cb + kCbTtbr0Hi, ttbr0Hi(tablePa, p.bank));
    wr(cb + kCbTtbr1Lo, 0u);
    wr(cb + kCbTtbr1Lo + 4u, 0u);
    wr(cb + kCbContextIdr, 0u);
    wr(cb + kCbMair0, kMair0Nc);
    wr(cb + kCbMair1, 0u);
    wr(cb + kCbTlbiAll, 0xffffffffu);
    wr(cb + kCbTlbSync, 0xffffffffu);
    while (rd(cb + kCbTlbStatus) & 1u) {
        if (expired()) return "cb_tlb_sync";
    }
    const uint32_t fsr = rd(cb + kCbFsr);
    if (fsr & kFsrFaults) wr(cb + kCbFsr, fsr & kFsrFaults);
    wr(cb + kCbSctlr, kSctlrWindow);
    const uint32_t sctlr = rd(cb + kCbSctlr);
    if ((sctlr & (kSctlrReq | kSctlrClear)) != kSctlrReq) return "cb_sctlr_rb";
    if (rd(cba2rOff(p.bank)) != 1u || rd(cbarOff(p.bank)) != kCbarStage1 ||
        rd(cb + kCbTtbr0Lo) != uint32_t(tablePa) || rd(cb + kCbTtbr0Hi) != ttbr0Hi(tablePa, p.bank) ||
        rd(cb + kCbTcr) != kTcrWindow)
        return "cb_cfg_rb";
    wr(s2crOff(p.slot), p.bank);
    if ((rd(s2crOff(p.slot)) & 0x300ffu) != p.bank) return "s2cr_rb";
    if (!p.reuse) wr(smrOff(p.slot), 0x80000000u | stream);
    if (rd(smrOff(p.slot)) != (0x80000000u | stream)) return "smr_rb";
    wr(kTlbiAllNsNh, 0xffffffffu);
    wr(kTlbGSync, 0xffffffffu);
    while (rd(kTlbGStatus) & 1u) {
        if (expired()) return "g_tlb_sync";
    }
    return nullptr;
}

template <class Read, class Write, class Expired>
inline const char *releaseRoute(const RoutePlan &p, Read rd, Write wr, Expired expired) {
    if (!p.ok) return nullptr;
    const uint32_t cb = p.cb;
    const bool s2crKept = !s2crRestorable(p.foundS2cr, p.banks);
    const bool cbarKept = !cbarRestorable(p.foundCbar, p.idr0);
    const uint32_t wantS2cr = s2crKept ? kS2crFault : p.foundS2cr;
    wr(s2crOff(p.slot), kS2crFault);
    if (!p.reuse) wr(smrOff(p.slot), p.foundSmr);
    if (!s2crKept && p.foundS2cr != kS2crFault) wr(s2crOff(p.slot), p.foundS2cr);
    wr(cb + kCbSctlr, p.foundSctlr & ~kSctlrM);
    const uint32_t fsr = rd(cb + kCbFsr);
    if (fsr & kFsrFaults) wr(cb + kCbFsr, fsr & kFsrFaults);
    wr(cb + kCbTlbiAll, 0xffffffffu);
    wr(cb + kCbTlbSync, 0xffffffffu);
    while (rd(cb + kCbTlbStatus) & 1u) {
        if (expired()) return "rel_cb_tlb";
    }
    for (unsigned i = 0; i < 9u; ++i) wr(cb + kBankWords[i], p.foundBank[i]);
    if (!cbarKept) {
        wr(cbarOff(p.bank), p.foundCbar);
        wr(cba2rOff(p.bank), p.foundCba2r);
    }
    wr(kTlbiAllNsNh, 0xffffffffu);
    wr(kTlbGSync, 0xffffffffu);
    while (rd(kTlbGStatus) & 1u) {
        if (expired()) return "rel_g_tlb";
    }
    if (rd(smrOff(p.slot)) != p.foundSmr || rd(s2crOff(p.slot)) != wantS2cr || (rd(cb + kCbSctlr) & kSctlrM))
        return "rel_rb";
    return nullptr;
}

template <class Read>
inline Fault readFault(const RoutePlan &p, Read rd) {
    Fault f{};
    if (!p.ok) return f;
    f.fsr = rd(p.cb + kCbFsr);
    f.farLo = rd(p.cb + 0x060u);
    f.farHi = rd(p.cb + 0x064u);
    f.fsynr0 = rd(p.cb + 0x068u);
    f.gfsr = rd(0x048u);
    return f;
}

}  // namespace smmu

// --- DMA buffer handle ---
struct DmaBuf {
    void *bufCookie = nullptr;
    void *tblCookie = nullptr;
    uint8_t *cpu = nullptr;
    uint64_t *pagePas = nullptr;
    uint32_t pageCount = 0;
    uint64_t bytes = 0;
    uint64_t *tables = nullptr;
    uint64_t tablePagePa[kMaxTablePages] = {};
    unsigned tablePages = 0;
    uint64_t tableBytes = 0;
};

// --- Thumbnail geometry (exact 24x downscale of 3264x2448 -> 136x102 RGB888) ---
constexpr unsigned kThumbW = eldengc08a8::kWidth / 24u;   // 136
constexpr unsigned kThumbH = eldengc08a8::kHeight / 24u;  // 102
constexpr unsigned kThumbBytes = kThumbW * kThumbH * 3u;  // 41,616 bytes

// --- GC08A8 Auto-Exposure / Auto-Gain (30 fps, VTS=2548, black=64, gain 1024..16384) ---
constexpr uint32_t kGc08a8Vts = 2548u;
constexpr uint32_t kGc08a8ExpMin = 4u;
constexpr uint32_t kGc08a8ExpMax = 2532u;
constexpr uint32_t kGc08a8GainMin = 1024u;
constexpr uint32_t kGc08a8GainMax = 16384u;
constexpr uint32_t kGc08a8Black = 64u;
constexpr uint32_t kGc08a8SatLevel = 1000u;

struct SensorSpec {
    bool isRear;
    uint8_t i2cAddr;
    uint8_t phyIndex;
    uint8_t lanes;
    uint16_t chipIdReg;
    uint16_t expectedId;
    uint64_t linkHz;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t frameBytes;
    uint32_t vts;
    uint32_t expMin;
    uint32_t expMax;
    uint32_t defaultExp;
    uint32_t gainMin;
    uint32_t gainMax;
    uint32_t defaultGain;
    uint32_t black;
};

constexpr SensorSpec frontSpec() {
    return {
        false, eldengc08a8::kI2cAddr, eldengc08a8::kPhyIndex, eldengc08a8::kLanes,
        eldengc08a8::kRegChipIdHi, eldengc08a8::kExpectedChipId, eldengc08a8::kLinkHz,
        eldengc08a8::kWidth, eldengc08a8::kHeight, eldengc08a8::kRaw10Stride, eldengc08a8::kRaw10FrameBytes,
        kGc08a8Vts, kGc08a8ExpMin, kGc08a8ExpMax, eldengc08a8::kDefaultExposure,
        kGc08a8GainMin, kGc08a8GainMax, eldengc08a8::kDefaultGain, kGc08a8Black,
    };
}

constexpr SensorSpec rearSpec() {
    return {
        true, eldens5kjns::kI2cAddr, eldens5kjns::kPhyIndex, eldens5kjns::kLanes,
        eldens5kjns::kRegChipId, eldens5kjns::kExpectedChipId, eldens5kjns::kLinkHz,
        eldens5kjns::kWidth, eldens5kjns::kHeight, eldens5kjns::kRaw10Stride, eldens5kjns::kRaw10FrameBytes,
        eldens5kjns::kVts, eldens5kjns::kExpMin, eldens5kjns::kExpMax, eldens5kjns::kDefaultExp,
        eldens5kjns::kGainMin, eldens5kjns::kGainMax, eldens5kjns::kDefaultGain, eldens5kjns::kBlack,
    };
}

inline uint32_t aeBandLinesFor(uint32_t vts, uint32_t mainsHz) {
    if (mainsHz != 50u && mainsHz != 60u) return 0u;
    return uint32_t((uint64_t(vts) * 500000ULL + 16666ULL) / (uint64_t(mainsHz) * 33333ULL));
}

inline uint32_t aeBandLines(uint32_t mainsHz) {
    return aeBandLinesFor(kGc08a8Vts, mainsHz);
}

inline void aeSplitEvSpec(const SensorSpec &spec, uint64_t ev, uint32_t band, uint32_t &outExp, uint32_t &outGain) {
    const uint64_t evMin = uint64_t(spec.expMin) * spec.gainMin;
    const uint64_t evMax = uint64_t(spec.expMax) * spec.gainMax;
    if (ev < evMin) ev = evMin;
    if (ev > evMax) ev = evMax;
    const uint32_t eCap = (band && spec.expMax >= band) ? (spec.expMax / band) * band : spec.expMax;
    uint32_t e = uint32_t((ev + spec.gainMin / 2u) / spec.gainMin);
    if (e < spec.expMin) e = spec.expMin;
    if (e > eCap) e = eCap;
    if (band && e >= band) {
        uint32_t snapped = (e / band) * band;
        if (snapped < band) snapped = band;
        if (snapped > eCap) snapped = eCap;
        e = snapped;
    }
    uint32_t g = uint32_t((ev + e / 2u) / e);
    if (g < spec.gainMin) g = spec.gainMin;
    if (g > spec.gainMax) g = spec.gainMax;
    outExp = e;
    outGain = g;
}

inline void aeSplitEv(uint64_t ev, uint32_t band, uint32_t &outExp, uint32_t &outGain) {
    aeSplitEvSpec(frontSpec(), ev, band, outExp, outGain);
}

inline void aeComputeNextSpec(const SensorSpec &spec, const uint8_t *raw, uint32_t curExp, uint32_t curGain,
                              uint32_t mainsHz, uint32_t &nextExp, uint32_t &nextGain) {
    uint64_t sum = 0;
    uint32_t samples = 0, sat = 0;
    for (unsigned k = 0; k < 32u; ++k) {
        const uint32_t y = ((k * (spec.height / 2u)) / 32u) * 2u;
        const uint8_t *row = raw + uint64_t(y) * spec.stride;
        for (uint32_t x = 0; x + 3u < spec.width; x += 16u) {
            const uint8_t *g = row + (x / 4u) * 5u;
            const uint32_t p0 = (uint32_t(g[0]) << 2) | (g[4] & 3u);
            const uint32_t p1 = (uint32_t(g[1]) << 2) | ((g[4] >> 2) & 3u);
            sum += p0 + p1;
            sat += (p0 >= kGc08a8SatLevel) + (p1 >= kGc08a8SatLevel);
            samples += 2u;
        }
    }
    const uint32_t mean = samples ? uint32_t(sum / samples) : spec.black;
    const uint32_t above = mean > spec.black ? mean - spec.black : 0u;
    const uint32_t satPermille = samples ? uint32_t((uint64_t(sat) * 1000ULL) / samples) : 0u;

    const uint64_t curEv = uint64_t(curExp) * curGain;
    uint64_t targetEv = curEv;
    constexpr uint32_t kTargetAbove = 190u;
    if (satPermille > 60u) {
        targetEv = (curEv * 75ULL) / 100ULL;
    } else if (above < 145u || above > 240u) {
        const uint32_t denom = above < 12u ? 12u : above;
        uint64_t ratio = (uint64_t(kTargetAbove) * 256ULL) / denom;
        if (ratio < 166ULL) ratio = 166ULL;
        if (ratio > 384ULL) ratio = 384ULL;
        targetEv = (curEv * ratio) >> 8;
    }
    aeSplitEvSpec(spec, targetEv, aeBandLinesFor(spec.vts, mainsHz), nextExp, nextGain);
}

inline void aeComputeNext(const uint8_t *raw, uint32_t curExp, uint32_t curGain, uint32_t mainsHz,
                          uint32_t &nextExp, uint32_t &nextGain) {
    aeComputeNextSpec(frontSpec(), raw, curExp, curGain, mainsHz, nextExp, nextGain);
}

inline bool checkGuardRange(const uint8_t *buf, uint32_t from, uint32_t to, uint32_t &firstBad, uint8_t &badVal) {
    uint32_t i = from;
    constexpr uint64_t kFill64 = 0xa5a5a5a5a5a5a5a5ULL;
    while (i < to && (reinterpret_cast<uintptr_t>(buf + i) & 7u)) {
        if (buf[i] != 0xa5u) { firstBad = i - from; badVal = buf[i]; return false; }
        ++i;
    }
    while (i + 8u <= to) {
        uint64_t w = 0;
        memcpy(&w, buf + i, 8u);
        if (w != kFill64) break;
        i += 8u;
    }
    for (; i < to; ++i) {
        if (buf[i] != 0xa5u) { firstBad = i - from; badVal = buf[i]; return false; }
    }
    return true;
}

struct FrameAnalysis {
    bool guardOk = false;
    uint32_t guardFirstBad = 0;
    uint8_t guardBadVal = 0xa5u;
    uint32_t nonZeroBytes = 0;
    uint32_t bayerMean[4] = {};   // R, Gr, Gb, B (10-bit 0..1023)
    uint32_t bayerMin[4] = {1023u, 1023u, 1023u, 1023u};
    uint32_t bayerMax[4] = {};
    uint8_t firstBytes[16] = {};
};

inline void analyzeRaw10(const uint8_t *buf, uint32_t frameBytes, uint32_t arenaBytes,
                         FrameAnalysis &out, uint8_t *thumbRgb) {
    out = FrameAnalysis{};
    out.guardOk = checkGuardRange(buf, frameBytes, arenaBytes, out.guardFirstBad, out.guardBadVal);
    const uint32_t copyN = frameBytes < 16u ? frameBytes : 16u;
    for (uint32_t i = 0; i < copyN; ++i) out.firstBytes[i] = buf[i];

    uint32_t nz = 0;
    for (uint32_t i = 0; i < frameBytes; ++i) {
        if (buf[i] != 0u) ++nz;
    }
    out.nonZeroBytes = nz;

    uint64_t sum[4] = {};
    uint32_t count = 0;
    const uint32_t stride = eldengc08a8::kRaw10Stride;
    for (unsigned ty = 0; ty < kThumbH; ++ty) {
        const uint32_t y = ty * 24u;
        const uint8_t *row0 = buf + uint64_t(y) * stride;
        const uint8_t *row1 = buf + uint64_t(y + 1u) * stride;
        for (unsigned tx = 0; tx < kThumbW; ++tx) {
            const uint32_t x = tx * 24u;
            const uint8_t *g0 = row0 + (x / 4u) * 5u;
            const uint8_t *g1 = row1 + (x / 4u) * 5u;
            const uint32_t r  = (uint32_t(g0[0]) << 2) | (g0[4] & 3u);
            const uint32_t gr = (uint32_t(g0[1]) << 2) | ((g0[4] >> 2) & 3u);
            const uint32_t gb = (uint32_t(g1[0]) << 2) | (g1[4] & 3u);
            const uint32_t b  = (uint32_t(g1[1]) << 2) | ((g1[4] >> 2) & 3u);
            const uint32_t c[4] = {r, gr, gb, b};
            for (unsigned k = 0; k < 4u; ++k) {
                sum[k] += c[k];
                if (c[k] < out.bayerMin[k]) out.bayerMin[k] = c[k];
                if (c[k] > out.bayerMax[k]) out.bayerMax[k] = c[k];
            }
            ++count;
            if (thumbRgb) {
                const size_t off = (size_t(ty) * kThumbW + tx) * 3u;
                thumbRgb[off + 0u] = uint8_t(r >> 2);
                thumbRgb[off + 1u] = uint8_t((gr + gb) >> 3);
                thumbRgb[off + 2u] = uint8_t(b >> 2);
            }
        }
    }
    if (count) {
        for (unsigned k = 0; k < 4u; ++k) out.bayerMean[k] = uint32_t(sum[k] / count);
    }
}

struct CaptureResult {
    bool ok = false;
    bool cleanOff = false;
    bool quarantined = false;
    bool zeroLeak = false;
    bool thumbValid = false;
    bool guardFault = false;
    uint8_t wl2868cEndEnable = 0xffu;
    uint8_t settle = 0;
    uint16_t chipId = 0;
    uint32_t csidVersion = 0;
    uint32_t tfeVersion = 0;
    uint32_t phyVersion = 0;
    uint32_t smmuSlot = ~0u;
    uint32_t smmuBank = ~0u;
    uint32_t frames = 0;
    uint32_t sof = 0;
    uint32_t eof = 0;
    uint32_t polls = 0;
    uint32_t firstFrameMs = 0;
    uint32_t lastIntervalMs = 0;
    uint32_t topOr = 0;
    uint32_t bufOr = 0;
    uint32_t rxOr = 0;
    uint32_t rdiOr = 0;
    uint32_t phyStatus0 = 0;
    uint32_t phyStatus1 = 0;
    uint32_t regWriteCount = 0;
    uint32_t aeSamples = 0;
    uint32_t failedStepCode = 0;
    uint32_t offWarnings = 0;
    smmu::Fault fault{};
    FrameAnalysis stats{};
    const char *step = "none";
    const char *error = "none";
};

// Shared capture/live engine:
// - liveMode == false: bounded Phase C2 boot verification (1 target, targetFrames frames, stats + optional thumb).
// - liveMode == true : continuous Phase C3 ping-pong dual-target 30 fps stream with AE + liveFrame callback
//                      until ops.liveCancelled() returns true (or fault/timeout).
template <class Ops>
inline CaptureResult runEngine(Ops &ops, const SensorSpec &spec, bool liveMode, uint8_t *thumbRgb,
                               unsigned targetFrames, uint32_t antiBandingHz) {
    CaptureResult r{};
    if (!liveMode && targetFrames < 1u) targetFrames = 1u;

    bool resetOwned = false;
    bool wlRailsOn = false;
    bool mclkOn = false;
    bool mm1On = false;
    bool hfAxiChanged = false;
    bool pll0Started = false;
    bool rcgChanged[6] = {};
    uint32_t rcgOrig[6] = {};
    bool brChanged[12] = {};
    bool dmaOwned = false;
    bool smmuApplied = false;
    bool wmActive = false;
    bool wmEver = false;
    bool wmStopped = true;
    bool csidActive = false;
    bool phyActive = false;
    bool sensorStreaming = false;
    bool quarantined = false;
    bool liveGuardOk = true;
    uint32_t rupAcc = 0;

    DmaBuf dma{};
    smmu::RoutePlan plan{};
    smmu::Window win{};

    const uint32_t frameBytes = spec.frameBytes;
    const uint32_t slotArena = frameArenaBytes(frameBytes);
    const unsigned numTargets = liveMode ? 2u : 1u;
    const uint32_t totalArena = slotArena * numTargets;

    const C2Rcg rcgs[6] = {
        kC2Rcgs[0],
        kC2Rcgs[1],
        {spec.isRear ? "csi3-timer" : "csi4-timer", phyTimerRcg(spec.phyIndex), kRcgCfg400, 400000000ULL},
        kC2Rcgs[3],
        kC2Rcgs[4],
        kC2Rcgs[5],
    };
    const C2Branch branches[12] = {
        kC2Branches[0],
        kC2Branches[1],
        {spec.isRear ? "csiphy3" : "csiphy4", phyBranch(spec.phyIndex), true},
        {spec.isRear ? "csi3-timer" : "csi4-timer", phyTimerBranch(spec.phyIndex), true},
        kC2Branches[4],
        kC2Branches[5],
        kC2Branches[6],
        kC2Branches[7],
        kC2Branches[8],
        kC2Branches[9],
        kC2Branches[10],
        kC2Branches[11],
    };

    struct Target {
        uint8_t *cpu = nullptr;
        uint32_t bus = 0;
    } target[2];

    constexpr unsigned kNone = 2u;
    unsigned armed = kNone;
    unsigned doneIdx = 0u;
    bool targetPending = false;

    uint32_t curExp = spec.defaultExp;
    uint32_t curGain = spec.defaultGain;

    auto applySensorAe = [&](uint32_t exp, uint32_t gain) -> bool {
        if (!spec.isRear) {
            const eldengc08a8::Reg8 aeWr[6] = {
                {eldengc08a8::kRegGroupHold,  0x01u},
                {eldengc08a8::kRegExposureHi, uint8_t(exp >> 8)},
                {eldengc08a8::kRegExposureLo, uint8_t(exp & 0xffu)},
                {eldengc08a8::kRegGainHi,     uint8_t(gain >> 8)},
                {eldengc08a8::kRegGainLo,     uint8_t(gain & 0xffu)},
                {eldengc08a8::kRegGroupHold,  0x00u},
            };
            if (!ops.writeReg8Batch(spec.i2cAddr, aeWr, 6u)) return false;
            r.regWriteCount += 6u;
            return true;
        }
        const eldens5kjns::Reg16 page[1] = {{eldens5kjns::kRegPage, eldens5kjns::kPageDirect}};
        const eldengc08a8::Reg8 holdOn[1] = {{eldens5kjns::kRegGroupHold, 0x01u}};
        const eldens5kjns::Reg16 vals[2] = {
            {eldens5kjns::kRegExposureHi, uint16_t(exp)},
            {eldens5kjns::kRegGainHi,     uint16_t(gain)},
        };
        const eldengc08a8::Reg8 holdOff[1] = {{eldens5kjns::kRegGroupHold, 0x00u}};
        bool ok = ops.writeReg16Batch(spec.i2cAddr, page, 1u) &&
                  ops.writeReg8Batch(spec.i2cAddr, holdOn, 1u) &&
                  ops.writeReg16Batch(spec.i2cAddr, vals, 2u);
        const bool relOk = ops.writeReg8Batch(spec.i2cAddr, holdOff, 1u);
        if (ok && relOk) r.regWriteCount += 5u;
        return ok && relOk;
    };

    auto fail = [&](uint32_t code, const char *step, const char *err) {
        if (strcmp(r.error, "none") == 0) {
            r.failedStepCode = code;
            r.step = step;
            r.error = err;
        }
    };

    auto pollCamCc = [&](uint32_t off, uint32_t mask, uint32_t want, unsigned maxUs) -> bool {
        for (unsigned i = 0; i <= maxUs; ++i) {
            if ((ops.rdCamCc(off) & mask) == want) return true;
            if (i < maxUs) ops.udelay(1u);
        }
        return false;
    };

    auto rcgSet = [&](uint32_t base, uint32_t cfg) -> bool {
        ops.wrCamCc(base, ops.rdCamCc(base) | kRcgRootEn);
        bool ok = pollCamCc(base, kRcgRootOff, 0u, 500u);
        if (ok) {
            const uint32_t cur = ops.rdCamCc(base + kRcgCfgOff);
            ops.wrCamCc(base + kRcgCfgOff, (cur & ~kRcgCfgMask) | (cfg & kRcgCfgMask));
            ops.wrCamCc(base, ops.rdCamCc(base) | kRcgUpdate);
            ok = pollCamCc(base, kRcgUpdate, 0u, 500u);
        }
        ops.wrCamCc(base, ops.rdCamCc(base) & ~kRcgRootEn);
        return ok;
    };

    auto resetCsid = [&]() -> bool {
        ops.wrCsid(kCsidTopClear, kCsidRstDone | kCsidTopBufDone);
        ops.wrCsid(kCsidTopMask, kCsidRstDone | kCsidTopBufDone);
        ops.wrCsid(kCsidBufClear, kCsidBufRdi0);
        ops.wrCsid(kCsidBufMask, kCsidBufRdi0);
        ops.wrCsid(kCsidIrqCmd, 1u);
        ops.wrCsid(kCsidRstCfg, kCsidRstValue);
        ops.wrCsid(kCsidRstCmd, kCsidRstCmdValue);
        for (unsigned ms = 0; ms <= kCsidResetMs; ++ms) {
            if (ops.rdCsid(kCsidTopStatus) & kCsidRstDone) {
                ops.wrCsid(kCsidTopClear, kCsidRstDone);
                ops.wrCsid(kCsidIrqCmd, 1u);
                return true;
            }
            if (ms < kCsidResetMs) ops.msleep(1u);
        }
        return false;
    };

    auto quarantineDma = [&]() {
        ops.wrTfe(kWm0 + kWmCfg, 0u);
        wmStopped = (ops.rdTfe(kWm0 + kWmCfg) & kWmEnable) == 0u;
        wmActive = !wmStopped;
        quarantined = true;
        r.quarantined = true;
        if (!smmuApplied) return;
        if (ops.smmuLock(true)) {
            ops.wrSmmu(smmu::s2crOff(plan.slot), smmu::kS2crFault);
            if (!(r.fault.fsr & smmu::kFsrFaults)) {
                r.fault = smmu::readFault(plan, [&](uint32_t off) { return ops.rdSmmu(off); });
            }
            ops.smmuLock(false);
        }
    };

    auto armTarget = [&](unsigned idx) {
        ops.wrTfe(kWm0 + kWmImageAddr, target[idx].bus >> 8);
        ops.wrCsid(kCsidRupAup, kCsidAupRdi0);
        armed = idx;
        targetPending = true;
    };

    auto checkTargetGuard = [&](unsigned idx) -> bool {
        ops.cacheInvalidate(target[idx].cpu + frameBytes, slotArena - frameBytes);
        uint32_t badOff = 0;
        uint8_t badVal = 0xa5u;
        if (!checkGuardRange(target[idx].cpu, frameBytes, slotArena, badOff, badVal)) {
            r.stats.guardOk = false;
            r.stats.guardFirstBad = badOff;
            r.stats.guardBadVal = badVal;
            r.guardFault = true;
            liveGuardOk = false;
            return false;
        }
        return true;
    };

    auto checkSmmuFault = [&]() -> bool {
        if (!smmuApplied) return true;
        if (ops.rdSmmu(plan.cb + smmu::kCbFsr) & smmu::kFsrFaults) {
            r.fault = smmu::readFault(plan, [&](uint32_t off) { return ops.rdSmmu(off); });
            return false;
        }
        return true;
    };

    // --- Bring-up + Capture/Live Loop ---
    do {
        if (liveMode && ops.liveCancelled()) break;

        // 1. Sensor power + shared CSIPHY4 rails + MCLK4 + GC08A8 probe
        if (!ops.setReset(false)) { fail(1u, "sensor_up", "reset_assert"); break; }
        resetOwned = true;
        ops.delayUs(1000u);

        uint8_t onEn = 0xffu;
        if (!ops.setRails(true, &onEn)) { fail(2u, "sensor_up", "wl2868c_on"); break; }
        wlRailsOn = true;
        ops.delayUs(spec.isRear ? 1000u : 2000u);

        if (!ops.voteCsiphyRailsOn()) { fail(3u, "sensor_up", "csiphy_rails"); break; }
        ops.delayUs(1000u);

        if (spec.isRear) {
            if (!ops.setReset(true)) { fail(5u, "sensor_up", "reset_deassert"); break; }
            ops.delayUs(1000u);
            if (!ops.setMclk(true)) { fail(4u, "sensor_up", "mclk3_on"); break; }
            mclkOn = true;
            ops.msleep(15u);
        } else {
            if (!ops.setMclk(true)) { fail(4u, "sensor_up", "mclk4_on"); break; }
            mclkOn = true;
            ops.delayUs(2000u);
            if (!ops.setReset(true)) { fail(5u, "sensor_up", "reset_deassert"); break; }
            ops.delayUs(6000u);
        }

        uint16_t id = 0;
        if (!ops.readReg16(spec.i2cAddr, spec.chipIdReg, id)) {
            ops.delayUs(5000u);
            if (!ops.readReg16(spec.i2cAddr, spec.chipIdReg, id)) {
                fail(6u, "sensor_up", "chip_id_read");
                break;
            }
        }
        r.chipId = id;
        if (id != spec.expectedId) { fail(7u, "sensor_up", "chip_id_mismatch"); break; }
        if (liveMode && ops.liveCancelled()) break;

        // 2. MM1 bus vote + GCC_CAMERA_HF_AXI
        if (!ops.voteMm1(true)) { fail(8u, "mm1_axi", "mm1_on"); break; }
        mm1On = true;
        if (ops.setHfAxi(true)) hfAxiChanged = true;

        // 3. CAMCC PLL0 (1200 MHz), 6 RCGs, 12 Branches (incl. top-ahb 0x113ac)
        {
            const uint32_t mode = ops.rdCamCc(kCcPll0);
            const uint32_t opmode = ops.rdCamCc(kCcPll0 + kPllOpmode);
            const bool running = (mode & kPllLockDet) && (mode & kPllOutctrl) && (opmode & 1u);
            if (running) {
                if ((ops.rdCamCc(kCcPll0 + kPllLVal) & 0xffffu) != (kPll0LVal & 0xffffu)) {
                    fail(9u, "pll0_clks", "pll0_foreign_rate");
                    break;
                }
            } else {
                if (ops.rdCamCc(kCcPll0 + kPllUserCtl) & (1u << 25)) {
                    fail(10u, "pll0_clks", "pll0_fsm_mode");
                    break;
                }
                const bool configured = (mode & kPllResetN) && !(mode & kPllOutctrl) && !(opmode & 1u) &&
                    ops.rdCamCc(kCcPll0 + kPllLVal) == kPll0LVal &&
                    ops.rdCamCc(kCcPll0 + kPllAlpha) == kPll0Alpha &&
                    ops.rdCamCc(kCcPll0 + kPllConfigCtl) == kPll0ConfigCtl &&
                    ops.rdCamCc(kCcPll0 + kPllConfigCtlU) == kPll0ConfigCtlU &&
                    ops.rdCamCc(kCcPll0 + kPllConfigCtlU1) == kPll0ConfigCtlU1 &&
                    (ops.rdCamCc(kCcPll0 + kPllUserCtl) & ~kPllOutputs) == kPll0UserCtl &&
                    ops.rdCamCc(kCcPll0 + kPllUserCtlU) == kPll0UserCtlU;
                if (!configured) {
                    if (mode & (kPllResetN | kPllOutctrl)) {
                        ops.wrCamCc(kCcPll0, mode & ~(kPllResetN | kPllOutctrl));
                    }
                    ops.wrCamCc(kCcPll0 + kPllLVal, kPll0LVal);
                    ops.wrCamCc(kCcPll0 + kPllAlpha, kPll0Alpha);
                    ops.wrCamCc(kCcPll0 + kPllConfigCtl, kPll0ConfigCtl);
                    ops.wrCamCc(kCcPll0 + kPllConfigCtlU, kPll0ConfigCtlU);
                    ops.wrCamCc(kCcPll0 + kPllConfigCtlU1, kPll0ConfigCtlU1);
                    ops.wrCamCc(kCcPll0 + kPllUserCtl, kPll0UserCtl);
                    ops.wrCamCc(kCcPll0 + kPllUserCtlU, kPll0UserCtlU);
                    ops.wrCamCc(kCcPll0, ops.rdCamCc(kCcPll0) & ~kPllOutctrl);
                    ops.wrCamCc(kCcPll0 + kPllOpmode, 0u);
                    ops.wrCamCc(kCcPll0, ops.rdCamCc(kCcPll0) | kPllResetN);
                }
                pll0Started = true;
                ops.wrCamCc(kCcPll0, ops.rdCamCc(kCcPll0) | kPllResetN);
                ops.wrCamCc(kCcPll0 + kPllOpmode, 1u);
                if (!pollCamCc(kCcPll0, kPllLockDet, kPllLockDet, kPllLockUs)) {
                    fail(11u, "pll0_clks", "pll0_lock");
                    break;
                }
                ops.wrCamCc(kCcPll0 + kPllUserCtl, ops.rdCamCc(kCcPll0 + kPllUserCtl) | kPllOutputs);
                ops.wrCamCc(kCcPll0, ops.rdCamCc(kCcPll0) | kPllOutctrl);
            }
        }
        bool clkFail = false;
        for (unsigned i = 0; i < 6u; ++i) {
            const uint32_t cur = ops.rdCamCc(rcgs[i].off + kRcgCfgOff);
            if ((cur & kRcgCfgMask) == rcgs[i].cfg) continue;
            rcgChanged[i] = true;
            rcgOrig[i] = cur;
            if (!rcgSet(rcgs[i].off, rcgs[i].cfg)) {
                fail(12u, "pll0_clks", rcgs[i].name);
                clkFail = true;
                break;
            }
        }
        if (clkFail) break;
        for (unsigned i = 0; i < 12u; ++i) {
            const uint32_t v = ops.rdCamCc(branches[i].off);
            if ((v & kCbcrEnable) && (!(v & kCbcrClkOff) || !branches[i].halt)) continue;
            brChanged[i] = true;
            ops.wrCamCc(branches[i].off, v | kCbcrEnable);
            if (branches[i].halt && !pollCamCc(branches[i].off, kCbcrClkOff, 0u, 500u)) {
                fail(13u, "pll0_clks", branches[i].name);
                clkFail = true;
                break;
            }
        }
        if (clkFail) break;

        r.csidVersion = ops.rdCsid(0u);
        r.tfeVersion = ops.rdTfe(0u);

        // 4. SMMU 0x1c00 translating 4 KiB window + DMA buffer(s)
        {
            if (!ops.smmuLock(true)) { fail(14u, "smmu_dma", "smmu_lock"); break; }
            plan = smmu::planRoute(kCamStreamId, kSmmuBytes, [&](uint32_t off) { return ops.rdSmmu(off); });
            r.smmuSlot = plan.slot;
            r.smmuBank = plan.bank;
            if (!plan.ok) {
                ops.smmuLock(false);
                fail(15u, "smmu_dma", plan.why);
                break;
            }
            if (!ops.dmaAlloc(totalArena, dma)) {
                ops.smmuLock(false);
                fail(16u, "smmu_dma", "dma_alloc");
                break;
            }
            dmaOwned = true;
            const uint32_t needPages = totalArena / kIovaPageBytes;
            const unsigned needTbls = tablePagesForRange(kIovaWindowBase, totalArena);
            if (!dma.cpu || !dma.pagePas || dma.pageCount < needPages || !dma.tables || dma.tablePages < needTbls) {
                ops.smmuLock(false);
                fail(17u, "smmu_dma", "dma_shape");
                break;
            }
            for (unsigned t = 0; t < numTargets; ++t) {
                target[t].cpu = dma.cpu + uint64_t(t) * slotArena;
                target[t].bus = kIovaWindowBase + t * slotArena;
                memset(target[t].cpu, 0, frameBytes);
                memset(target[t].cpu + frameBytes, 0xa5, slotArena - frameBytes);
            }
            ops.cacheClean(dma.cpu, totalArena);

            const uint64_t paLimit = 1ULL << smmu::kPaBits[plan.pasize];
            if (!smmu::buildWindow(win, dma.tables, dma.tablePagePa, dma.tablePages,
                                   dma.pagePas, needPages, kIovaWindowBase, paLimit)) {
                ops.smmuLock(false);
                fail(18u, "smmu_dma", "smmu_build");
                break;
            }
            bool xlatOk = (smmu::translate(win, kIovaWindowBase - kIovaPageBytes) == 0ULL &&
                           smmu::translate(win, uint64_t(kIovaWindowBase) + totalArena) == 0ULL);
            for (uint32_t i = 0; xlatOk && i < needPages; ++i) {
                if (smmu::translate(win, uint64_t(kIovaWindowBase) + uint64_t(i) * kIovaPageBytes) != dma.pagePas[i])
                    xlatOk = false;
            }
            if (!xlatOk) {
                ops.smmuLock(false);
                fail(19u, "smmu_dma", "smmu_xlat");
                break;
            }
            ops.cacheClean(dma.tables, dma.tableBytes);
            smmuApplied = true;
            unsigned spins = 0;
            const char *applyErr = smmu::applyWindow(
                plan, kCamStreamId, win.tablePa,
                [&](uint32_t off) { return ops.rdSmmu(off); },
                [&](uint32_t off, uint32_t v) { ops.wrSmmu(off, v); },
                [&]() { ops.udelay(1u); return ++spins > 10000u; });
            ops.smmuLock(false);
            if (applyErr) {
                fail(20u, "smmu_dma", applyErr);
                break;
            }
        }
        if (liveMode && ops.liveCancelled()) break;

        // 5. CSID-lite0 reset + TFE-lite0 WM0 + CSID-lite0 RDI0 + CSIPHY4
        if (!resetCsid()) { fail(21u, "csid_wm_phy", "csid_reset"); break; }

        wmActive = true;
        wmEver = true;
        wmStopped = false;
        ops.wrTfe(kTfeCgcOverride, kWmCgcAll);
        ops.wrTfe(kTfeTestBus, 0u);
        ops.wrTfe(kWm0 + kWmFrameIncr, frameBytes >> 8);
        ops.wrTfe(kWm0 + kWmImageCfg0, 0xffffu);
        ops.wrTfe(kWm0 + kWmImageCfg2, 0xffffu);
        ops.wrTfe(kWm0 + kWmPacker, 0u);
        ops.wrTfe(kWm0 + kWmSubPeriod, 0u);
        ops.wrTfe(kWm0 + kWmSubPattern, 1u);
        ops.wrTfe(kWm0 + kWmPrefetch, 1u);
        ops.wrTfe(kWm0 + kWmPrefetchMax, 0xffffffffu);
        ops.wrTfe(kWm0 + kWmCfg, kWmEnable | kWmFrameMode);
        ops.wrTfe(kWm0 + kWmImageAddr, target[0].bus >> 8);

        csidActive = true;
        ops.wrCsid(kCsidRxCfg0, csidRxCfg0(spec.lanes, spec.phyIndex));
        ops.wrCsid(kCsidRxCfg1, 1u);
        ops.wrCsid(kCsidRdiCfg0, kRdiCfg0Base);
        ops.wrCsid(kCsidRdiCfg1, kRdiCfg1Mipi);
        ops.wrCsid(kCsidRdiCtrl, 0u);
        ops.wrCsid(kCsidRdiCfg0, ops.rdCsid(kCsidRdiCfg0) | kRdiCfg0Enable);
        ops.wrCsid(kCsidRxMask, 0xffffffffu);
        ops.wrCsid(kCsidRdiMask, kRdiMaskL3);
        if (liveMode) {
            ops.wrCsid(kCsidRupAup, kCsidAupRdi0);
            armed = 0u;
            targetPending = true;
            ops.wrCsid(kCsidRupAup, kCsidRupRdi0);
            ops.wrCsid(kCsidRupAup, kCsidRupRdi0);
        } else {
            for (unsigned k = 0; k < 2u; ++k) {
                rupAcc |= kCsidAupRdi0;
                ops.wrCsid(kCsidRupAup, rupAcc);
                rupAcc |= kCsidRupRdi0;
                ops.wrCsid(kCsidRupAup, rupAcc);
            }
        }
        ops.wrCsid(kCsidRdiCtrl, 1u);

        phyActive = true;
        ops.wrPhy(csiphyCtrl(0u), 1u);
        ops.udelay(kCsiphyResetUs);
        ops.wrPhy(csiphyCtrl(0u), 0u);
        ops.wrPhy(csiphyCtrl(6u), kCsiphyShowRevId);
        r.phyVersion = (ops.rdPhy(csiphyStatus(12u)) & 0xffu) |
                       ((ops.rdPhy(csiphyStatus(13u)) & 0xffu) << 8) |
                       ((ops.rdPhy(csiphyStatus(14u)) & 0xffu) << 16) |
                       ((ops.rdPhy(csiphyStatus(15u)) & 0xffu) << 24);
        r.settle = csiphySettle(spec.linkHz, rcgs[2].hz);
        ops.wrPhy(csiphyCtrl(5u), csiphyLaneMask(spec.lanes));
        ops.wrPhy(csiphyCtrl(6u), kCsiphyPwrdnB);
        ops.wrPhy(csiphyCtrl(7u), kCsiphyCtrl7Val);
        ops.wrPhy(csiphyCtrl(0u), 0u);
        for (const CsiphyLaneReg &e : kCsiphyV24LaneRegs) {
            if (e.kind == 4u || e.kind == 7u) continue;
            ops.wrPhy(e.offset, e.kind == 2u ? uint32_t(r.settle) : uint32_t(e.value));
            if (e.delayUs) ops.udelay(e.delayUs);
        }
        for (unsigned n = 11u; n <= 21u; ++n) ops.wrPhy(csiphyCtrl(n), 0u);

        // 6. Sensor register configuration + stream ON
        if (!spec.isRear) {
            constexpr size_t nInit = sizeof(eldengc08a8::kGc08a8InitRegs) / sizeof(eldengc08a8::Reg8);
            constexpr size_t nMode = sizeof(eldengc08a8::kGc08a8Mode3264x2448Regs) / sizeof(eldengc08a8::Reg8);
            if (!ops.writeReg8Batch(spec.i2cAddr, eldengc08a8::kGc08a8InitRegs, nInit)) {
                fail(22u, "sensor_stream", "i2c_init_regs");
                break;
            }
            r.regWriteCount += uint32_t(nInit);
            if (!ops.writeReg8Batch(spec.i2cAddr, eldengc08a8::kGc08a8Mode3264x2448Regs, nMode)) {
                fail(23u, "sensor_stream", "i2c_mode_regs");
                break;
            }
            r.regWriteCount += uint32_t(nMode);
        } else {
            constexpr size_t nRst  = sizeof(eldens5kjns::kS5kjnsResetRegs) / sizeof(eldens5kjns::Reg16);
            constexpr size_t nInit = sizeof(eldens5kjns::kS5kjnsInitRegs) / sizeof(eldens5kjns::Reg16);
            constexpr size_t nMode = sizeof(eldens5kjns::kS5kjnsMode4080x3072Regs) / sizeof(eldens5kjns::Reg16);
            if (!ops.writeReg16Batch(spec.i2cAddr, eldens5kjns::kS5kjnsResetRegs, nRst)) {
                fail(22u, "sensor_stream", "i2c_reset_regs");
                break;
            }
            r.regWriteCount += uint32_t(nRst);
            ops.msleep(13u);
            if (!ops.writeReg16Batch(spec.i2cAddr, eldens5kjns::kS5kjnsInitRegs, nInit)) {
                fail(22u, "sensor_stream", "i2c_init_regs");
                break;
            }
            r.regWriteCount += uint32_t(nInit);
            if (!ops.writeReg16Batch(spec.i2cAddr, eldens5kjns::kS5kjnsMode4080x3072Regs, nMode)) {
                fail(23u, "sensor_stream", "i2c_mode_regs");
                break;
            }
            r.regWriteCount += uint32_t(nMode);
        }

        if (liveMode && antiBandingHz) {
            aeSplitEvSpec(spec, uint64_t(curExp) * curGain, aeBandLinesFor(spec.vts, antiBandingHz), curExp, curGain);
        }
        if (!applySensorAe(curExp, curGain)) {
            fail(24u, "sensor_stream", "i2c_exp_gain");
            break;
        }

        // Clear any pre-stream CSID status bits before sensor starts emitting MIPI packets
        {
            const uint32_t pt = ops.rdCsid(kCsidTopStatus);
            const uint32_t pb = ops.rdCsid(kCsidBufStatus);
            const uint32_t px = ops.rdCsid(kCsidRxStatus);
            const uint32_t pr = ops.rdCsid(kCsidRdiStatus);
            if (pt | pb | px | pr) {
                ops.wrCsid(kCsidTopClear, pt);
                ops.wrCsid(kCsidBufClear, pb);
                ops.wrCsid(kCsidRxClear, px);
                ops.wrCsid(kCsidRdiClear, pr);
                ops.wrCsid(kCsidIrqCmd, 1u);
            }
        }

        if (!spec.isRear) {
            const eldengc08a8::Reg8 streamOn[1] = {{eldengc08a8::kRegStreamCtrl, 0x01u}};
            if (!ops.writeReg8Batch(spec.i2cAddr, streamOn, 1u)) {
                fail(25u, "sensor_stream", "i2c_stream_on");
                break;
            }
            ++r.regWriteCount;
        } else {
            const eldens5kjns::Reg16 streamOn[2] = {
                {eldens5kjns::kRegPage,       eldens5kjns::kPageDirect},
                {eldens5kjns::kRegStreamCtrl, 0x0100u},
            };
            if (!ops.writeReg16Batch(spec.i2cAddr, streamOn, 2u)) {
                fail(25u, "sensor_stream", "i2c_stream_on");
                break;
            }
            r.regWriteCount += 2u;
        }
        sensorStreaming = true;

        // 7. Poll loop (bounded Phase C2 OR continuous ping-pong Phase C3 live stream)
        const uint64_t t0 = ops.nowUs();
        uint64_t lastFrameUs = t0;
        uint64_t frameDeadline = t0 + 1500000ULL;

        if (!liveMode) {
            const uint64_t deadline = t0 + 2500000ULL;
            while (r.frames < targetFrames) {
                ++r.polls;
                const uint32_t top = ops.rdCsid(kCsidTopStatus);
                const uint32_t buf = ops.rdCsid(kCsidBufStatus);
                const uint32_t rx  = ops.rdCsid(kCsidRxStatus);
                const uint32_t rdi = ops.rdCsid(kCsidRdiStatus);
                const uint64_t now = ops.nowUs();
                r.topOr |= top; r.bufOr |= buf; r.rxOr |= rx; r.rdiOr |= rdi;
                if (rdi & kRdiInputSof) ++r.sof;
                if (rdi & kRdiInputEof) ++r.eof;
                if (rdi & kRdiRupDone) rupAcc &= ~(kCsidRupRdi0 | kCsidAupRdi0);
                if (top | buf | rx | rdi) {
                    ops.wrCsid(kCsidTopClear, top);
                    ops.wrCsid(kCsidBufClear, buf);
                    ops.wrCsid(kCsidRxClear, rx);
                    ops.wrCsid(kCsidRdiClear, rdi);
                    ops.wrCsid(kCsidIrqCmd, 1u);
                }
                if ((buf & kCsidBufRdi0) && (now - lastFrameUs >= 5000ULL)) {
                    if (r.frames == 0u) r.firstFrameMs = uint32_t((now - t0) / 1000ULL);
                    else r.lastIntervalMs = uint32_t((now - lastFrameUs) / 1000ULL);
                    ++r.frames;
                    lastFrameUs = now;
                    frameDeadline = now + 1000000ULL;
                    if (r.frames < targetFrames) {
                        ops.wrTfe(kWm0 + kWmImageAddr, target[0].bus >> 8);
                        rupAcc |= kCsidAupRdi0;
                        ops.wrCsid(kCsidRupAup, rupAcc);
                    }
                }
                if (r.frames >= targetFrames) break;
                if (now >= frameDeadline || now >= deadline) {
                    fail(26u, "poll_frames", r.frames ? "frame_timeout" : "no_frame");
                    break;
                }
                ops.udelay(500u);
            }
        } else {
            // Continuous ping-pong dual-target live stream
            uint64_t seq = 0;
            uint64_t completedSeq = 0;
            uint64_t sofTicks = 0;
            uint32_t nextAeFrame = 4u;
            bool arming = true;
            bool draining = false;

            auto waitOneLive = [&]() -> bool {
                for (;;) {
                    if (ops.liveCancelled() && !targetPending) return false;
                    if (!checkSmmuFault()) {
                        quarantineDma();
                        fail(27u, "live_smmu", "smmu_fault");
                        return false;
                    }
                    ++r.polls;
                    const uint32_t top = ops.rdCsid(kCsidTopStatus);
                    const uint32_t buf = ops.rdCsid(kCsidBufStatus);
                    const uint32_t rx  = ops.rdCsid(kCsidRxStatus);
                    const uint32_t rdi = ops.rdCsid(kCsidRdiStatus);
                    const uint64_t now = ops.nowUs();
                    r.topOr |= top; r.bufOr |= buf; r.rxOr |= rx; r.rdiOr |= rdi;
                    if (rdi & kRdiInputSof) {
                        ++seq;
                        sofTicks = ops.hostTicks();
                        ++r.sof;
                    }
                    if (rdi & kRdiInputEof) ++r.eof;
                    if (top | buf | rx | rdi) {
                        ops.wrCsid(kCsidTopClear, top);
                        ops.wrCsid(kCsidBufClear, buf);
                        ops.wrCsid(kCsidRxClear, rx);
                        ops.wrCsid(kCsidRdiClear, rdi);
                        ops.wrCsid(kCsidIrqCmd, 1u);
                    }
                    if ((buf & kCsidBufRdi0) && (now - lastFrameUs >= 5000ULL)) {
                        if (r.frames == 0u) r.firstFrameMs = uint32_t((now - t0) / 1000ULL);
                        else r.lastIntervalMs = uint32_t((now - lastFrameUs) / 1000ULL);
                        lastFrameUs = now;
                        frameDeadline = now + 1000000ULL;
                        targetPending = false;
                        const unsigned was = armed;
                        armed = kNone;
                        if (was != kNone) doneIdx = was;
                        if (draining) return true;
                        if (arming && !ops.liveCancelled()) armTarget(doneIdx ^ 1u);
                        ++r.frames;
                        return true;
                    }
                    if (now >= frameDeadline) {
                        if (targetPending) quarantineDma();
                        fail(28u, "live_poll", r.frames ? "frame_timeout" : "no_frame");
                        return false;
                    }
                    ops.msleep(1u);
                }
            };

            while (waitOneLive()) {
                if (!checkSmmuFault()) {
                    quarantineDma();
                    fail(29u, "live_smmu", "smmu_fault");
                    break;
                }
                if (!checkTargetGuard(doneIdx)) {
                    quarantineDma();
                    fail(30u, "live_guard", "guard_corrupted");
                    break;
                }
                if (ops.liveCancelled()) break;

                ops.cacheInvalidate(target[doneIdx].cpu, frameBytes);
                if (seq == 0u) ++seq;
                const uint64_t deliverSeq = (seq > completedSeq) ? seq : (completedSeq + 1u);
                const uint64_t missing = deliverSeq - completedSeq - 1u;
                const uint64_t ts = sofTicks ? sofTicks : ops.hostTicks();
                ops.liveFrame(target[doneIdx].cpu, frameBytes, curExp, curGain, deliverSeq, ts, missing);
                completedSeq = deliverSeq;
                sofTicks = 0u;

                if (r.frames >= nextAeFrame && !ops.liveCancelled()) {
                    uint32_t nextExp = curExp, nextGain = curGain;
                    aeComputeNextSpec(spec, target[doneIdx].cpu, curExp, curGain, antiBandingHz, nextExp, nextGain);
                    ++r.aeSamples;
                    if (nextExp != curExp || nextGain != curGain) {
                        if (applySensorAe(nextExp, nextGain)) {
                            curExp = nextExp;
                            curGain = nextGain;
                        }
                    }
                    nextAeFrame = r.frames + 6u;
                }
                if (ops.liveCancelled()) break;
                if (armed == kNone) armTarget(doneIdx ^ 1u);
            }

            // Drain any in-flight ping-pong target to BUF_DONE before disabling WM0
            arming = false;
            draining = true;
            while (targetPending && !quarantined && waitOneLive()) {}
            draining = false;
        }

        if (!quarantined) {
            r.phyStatus0 = ops.rdPhy(csiphyStatus(0u));
            r.phyStatus1 = ops.rdPhy(csiphyStatus(1u));
        }
    } while (false);

    // --- 8. Stop delivery & receiver while clocks and SMMU mapping are STILL live ---
    if (wmActive) {
        ops.wrTfe(kWm0 + kWmCfg, 0u);
        wmStopped = (ops.rdTfe(kWm0 + kWmCfg) & kWmEnable) == 0u;
        wmActive = !wmStopped;
        if (!wmStopped) {
            quarantineDma();
            fail(31u, "stop", "wm_stop_unconfirmed");
        }
    }
    if (!quarantined && csidActive) {
        ops.wrCsid(kCsidRdiCtrl, 0u);
        ops.wrCsid(kCsidRdiCfg0, ops.rdCsid(kCsidRdiCfg0) & ~kRdiCfg0Enable);
    }
    if (sensorStreaming) {
        bool offOk = false;
        if (!spec.isRear) {
            const eldengc08a8::Reg8 streamOff[1] = {{eldengc08a8::kRegStreamCtrl, 0x00u}};
            offOk = ops.writeReg8Batch(spec.i2cAddr, streamOff, 1u);
        } else {
            const eldens5kjns::Reg16 page[1] = {{eldens5kjns::kRegPage, eldens5kjns::kPageDirect}};
            const eldengc08a8::Reg8 streamOff[1] = {{eldens5kjns::kRegStreamCtrl, 0x00u}};
            offOk = ops.writeReg16Batch(spec.i2cAddr, page, 1u) &&
                    ops.writeReg8Batch(spec.i2cAddr, streamOff, 1u);
        }
        if (!offOk) {
            ++r.offWarnings;
            (void)ops.setReset(false);
        }
        sensorStreaming = false;
    }
    if (!quarantined && phyActive) {
        ops.wrPhy(csiphyCtrl(5u), 0u);
        ops.wrPhy(csiphyCtrl(6u), 0u);
        ops.wrPhy(csiphyCtrl(0u), 1u);
        ops.udelay(kCsiphyResetUs);
        ops.wrPhy(csiphyCtrl(0u), 0u);
        phyActive = false;
    }
    if (!quarantined && csidActive) {
        for (unsigned ms = 0; ms < 20u; ++ms) {
            const uint32_t b = ops.rdCsid(kCsidBufStatus);
            if (b & kCsidBufRdi0) {
                ops.wrCsid(kCsidBufClear, b);
                ops.wrCsid(kCsidIrqCmd, 1u);
            }
            ops.msleep(1u);
        }
        if (!resetCsid()) {
            quarantineDma();
            fail(32u, "stop", "csid_reset_down");
        } else {
            csidActive = false;
        }
    }

    // Check SMMU faults & final guard check
    if (smmuApplied && !quarantined) {
        r.fault = smmu::readFault(plan, [&](uint32_t off) { return ops.rdSmmu(off); });
        if (r.fault.fsr & smmu::kFsrFaults) {
            quarantineDma();
            fail(33u, "smmu_check", "smmu_fault");
        }
    }
    if (!quarantined && dmaOwned && wmStopped) {
        if (liveMode) {
            for (unsigned t = 0; t < numTargets; ++t) {
                if (!checkTargetGuard(t)) {
                    quarantineDma();
                    fail(34u, "live_guard", "guard_corrupted");
                    break;
                }
            }
            r.stats.guardOk = liveGuardOk;
        } else if (r.frames > 0u) {
            ops.cacheInvalidate(target[0].cpu, slotArena);
            analyzeRaw10(target[0].cpu, frameBytes, slotArena, r.stats, thumbRgb);
            if (!r.stats.guardOk) {
                r.guardFault = true;
                quarantineDma();
                fail(35u, "analyze", "guard_corrupted");
            } else if (thumbRgb) {
                r.thumbValid = true;
            }
        }
    }

    // --- 9. Strict reverse-order teardown (skip clock/SMMU/DMA release if quarantined!) ---
    if (!quarantined) {
        if (smmuApplied) {
            if (!ops.smmuLock(true)) {
                quarantineDma();
                ++r.offWarnings;
            } else {
                unsigned spins = 0;
                const char *relErr = smmu::releaseRoute(
                    plan,
                    [&](uint32_t off) { return ops.rdSmmu(off); },
                    [&](uint32_t off, uint32_t v) { ops.wrSmmu(off, v); },
                    [&]() { ops.udelay(1u); return ++spins > 10000u; });
                ops.smmuLock(false);
                if (relErr) {
                    ++r.offWarnings;
                    fail(36u, "teardown", relErr);
                } else {
                    smmuApplied = false;
                }
            }
        }
    }
    if (!quarantined) {
        bool ifeLiteOff = true;
        for (unsigned i = 12u; i-- > 0u;) {
            if (!brChanged[i]) continue;
            ops.wrCamCc(branches[i].off, ops.rdCamCc(branches[i].off) & ~kCbcrEnable);
            if (branches[i].halt && !pollCamCc(branches[i].off, kCbcrClkOff, kCbcrClkOff, 500u)) {
                ++r.offWarnings;
                if (branches[i].off == 0x11168u) ifeLiteOff = false;
            }
            brChanged[i] = false;
        }
        for (unsigned i = 6u; i-- > 0u;) {
            if (!rcgChanged[i]) continue;
            if (!rcgSet(rcgs[i].off, rcgOrig[i])) ++r.offWarnings;
            rcgChanged[i] = false;
        }
        if (pll0Started) {
            ops.wrCamCc(kCcPll0, ops.rdCamCc(kCcPll0) & ~kPllOutctrl);
            ops.wrCamCc(kCcPll0 + kPllUserCtl, ops.rdCamCc(kCcPll0 + kPllUserCtl) & ~kPllOutputs);
            ops.wrCamCc(kCcPll0 + kPllOpmode, 0u);
            pll0Started = false;
        }
        if (hfAxiChanged) {
            (void)ops.setHfAxi(false);
            hfAxiChanged = false;
        }
        if (mm1On) {
            if (!ops.voteMm1(false)) ++r.offWarnings;
            else mm1On = false;
        }
        if (dmaOwned && (!wmEver || wmStopped) && ifeLiteOff && !smmuApplied) {
            ops.dmaFree(dma);
            dmaOwned = false;
        }
        if (resetOwned) {
            (void)ops.setReset(false);
            ops.delayUs(1000u);
        }
        if (mclkOn) {
            ops.setMclk(false);
            mclkOn = false;
        }
        if (resetOwned) {
            ops.releaseReset();
            resetOwned = false;
        }
        if (wlRailsOn) {
            uint8_t offEn = 0xffu;
            const bool offOk = ops.setRails(false, &offEn);
            r.wl2868cEndEnable = offEn;
            r.zeroLeak = offOk && ((offEn & 0x7fu) == 0u);
            wlRailsOn = false;
        } else {
            r.zeroLeak = true;
        }
    }

    r.cleanOff = !quarantined && !smmuApplied && !dmaOwned && !mm1On && !hfAxiChanged &&
                 !pll0Started && !wmActive && !csidActive && !phyActive && !sensorStreaming &&
                 !mclkOn && !wlRailsOn && !resetOwned && r.zeroLeak && (r.offWarnings == 0u);
    r.ok = (strcmp(r.error, "none") == 0) && r.cleanOff && !(r.fault.fsr & smmu::kFsrFaults) &&
           (liveMode ? liveGuardOk : ((r.frames >= targetFrames) && r.stats.guardOk));
    return r;
}

template <class Ops>
inline CaptureResult runCaptureC2(Ops &ops, uint8_t *thumbRgb, unsigned targetFrames = 3u) {
    return runEngine(ops, frontSpec(), false, thumbRgb, targetFrames, 0u);
}

template <class Ops>
inline CaptureResult runLiveC2(Ops &ops, uint32_t antiBandingHz = 50u) {
    return runEngine(ops, frontSpec(), true, nullptr, 0u, antiBandingHz);
}

template <class Ops>
inline CaptureResult runLiveSensor(Ops &ops, const SensorSpec &spec, uint32_t antiBandingHz = 50u) {
    return runEngine(ops, spec, true, nullptr, 0u, antiBandingHz);
}

}  // namespace eldencamc2
