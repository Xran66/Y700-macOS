// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure SM8750 DPU 12.0 external DisplayPort pipeline model (CTL1 + LM4 + DMA0 + INTF0).
// Zero kernel dependencies: unit-tested under ASan/UBSan and compiled by DpuFlip.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "DpuHw.h"
#include "Sm8750DpuDpClient.h"

namespace sm8750dpu {
namespace dpout {

// Dedicated external-DP SMMU IOVA arena inside Bank 2 L1[0], strictly disjoint from:
//   - Internal desktop windows: 0x10000000 .. 0x1fffffff (4 x 64 MiB)
//   - Internal cursor windows : 0x20000000 .. 0x21ffffff (16 x 2 MiB)
//   - Identity DDR map        : 0x80000000 .. 0xffffffff
constexpr uint32_t kDpWindowBase   = 0x30000000u;
constexpr uint32_t kDpSlotBytes    = 32u << 20;           // 32 MiB per slot (fits up to 3840x2160x4 = 31.64 MiB)
constexpr unsigned kDpSlots        = 4u;                  // 0x30000000 .. 0x37ffffff (128 MiB total)
constexpr unsigned kDpSlotPages    = kDpSlotBytes / 4096u; // 8192 pages per slot
constexpr unsigned kDpL3PerSlot    = kDpSlotBytes >> 21;  // 16 L3 tables per slot (64 pages total)
constexpr unsigned kDpGuardPages   = 4u;
constexpr uint32_t kDpMaxWidth     = 2560u;               // single-LM4 safe max width on SM8750 DPU 12.0

constexpr uint32_t dpSlotIova(unsigned slot) { return kDpWindowBase + kDpSlotBytes * slot; }
static_assert(kDpWindowBase >= 0x22000000u && dpSlotIova(kDpSlots) <= 0x40000000u,
              "DP SMMU windows must stay strictly disjoint inside L1[0]");

// Dedicated DPU 12.0 hardware blocks (zero overlap with internal CTL0/LM0+1/VIG0+1/DMA4/INTF1+2):
constexpr unsigned kPipeArrIdx     = 4u;                  // kPipes[4] = DMA0 (base 0x24000, id=0, flushBit=11, activeBit=0)
constexpr unsigned kLmIdx          = 4u;                  // LM4 (0x48000, PP4, flushBit=kLmFlushBit[4]=10)
constexpr unsigned kCtlIdx         = 1u;                  // CTL1 (0x16000)
constexpr unsigned kIntfIdx        = 0u;                  // INTF0 (0x34000, MSM_DP_CONTROLLER_0)

constexpr uint64_t kPipePa         = kMdp + kPipes[kPipeArrIdx].base;
constexpr uint64_t kLmPa           = kMdp + kLmBase + kLmStride * kLmIdx;
constexpr uint64_t kCtlPa          = kMdp + kCtlBase + kCtlStride * kCtlIdx;
constexpr uint64_t kIntfPa         = kMdp + kIntfBase + kIntfStride * kIntfIdx;

constexpr uint32_t kPipeActiveBit  = 1u << kPipes[kPipeArrIdx].activeBit; // bit 0 (DMA0)
constexpr uint32_t kPipeFlushBit   = 1u << kPipes[kPipeArrIdx].flushBit;  // bit 11 (DMA0)
constexpr uint32_t kLmFlushBitMask = 1u << kLmFlushBit[kLmIdx];           // bit 10 (LM4)
constexpr uint32_t kCtlSelfFlush   = 1u << 17;
constexpr uint32_t kIntfFlushBit   = 1u << 31;
constexpr uint32_t kFullFlushMask  = kPipeFlushBit | kLmFlushBitMask | kCtlSelfFlush | kIntfFlushBit;
constexpr uint32_t kLmSrcDma0      = 0xc000u | kPipes[kPipeArrIdx].id;    // 0xc000 (DMA type 0, rect 0, id 0)
constexpr uint32_t kLmNoSource     = 0xc0c0u;

// Linear XRGB8888 / BGRX8888 opaque format (verified against DpuCursor.h BGRA 0x000237ff)
constexpr uint32_t kFormatXrgb8888 = 0x000236ffu;
constexpr uint32_t kUnpackBgra     = 0x03020001u;
constexpr uint32_t kOpModePeOvrd   = 1u << 31;
constexpr uint32_t kPixExt[3]      = {0x100u, 0x110u, 0x120u};

struct IntfTimingRegs {
    uint32_t hsync, vper, vpw, dhctl, dvs, dve, avs, ave, pol, cfg2, ddhctl, fetch;
};

constexpr IntfTimingRegs computeIntfTiming(const Sm8750DpuDpTiming &m) {
    IntfTimingRegs t{};
    uint32_t w = m.hdisplay, hfp = m.hfp, hsw = m.hsync, hbp = m.hbp;
    uint32_t h = m.vdisplay, vfp = m.vfp, vsw = m.vsync, vbp = m.vbp;
    if (m.wideBus) {
        hbp += hfp; hfp = 0u;
        vbp += vfp; vfp = 0u;
        w >>= 1; hbp >>= 1; hsw >>= 1;
    }
    const uint32_t hper = hsw + hbp + w + hfp;
    const uint32_t vper = vsw + vbp + h + vfp;
    const uint32_t hs   = hbp + hsw;
    const uint32_t dvs  = (vsw + vbp) * hper + hs;
    const uint32_t dve  = (vper - vfp) * hper - 1u - hfp;

    t.hsync  = (hper << 16) | hsw;
    t.vper   = vper * hper;
    t.vpw    = vsw * hper;
    t.dhctl  = ((hs + w - 1u) << 16) | hs;
    t.dvs    = dvs;
    t.avs    = dvs;
    t.dve    = dve;
    t.ave    = dvs + h * hper - 1u;
    t.pol    = (uint32_t(m.vsyncNeg ? 1u : 0u) << 1) | uint32_t(m.hsyncNeg ? 1u : 0u);
    t.cfg2   = (1u << 4) | (m.wideBus ? 1u : 0u); // DATA_HCTL_EN | optional DATABUS_WIDEN
    t.ddhctl = t.dhctl;
    t.fetch  = 0u;
    if (vbp + vsw < 24u) {
        const uint32_t need  = 24u - (vbp + vsw);
        const uint32_t lines = (vfp < need) ? vfp : need;
        t.fetch = lines ? ((vper - lines) * hper + 1u) : 0u;
    }
    return t;
}

// Fill RAM framebuffer with 8-color SMPTE-like vertical bars + 4px white border + center green crosshair (BGRX8888).
inline void fillColorBarsBgra(uint32_t *px, uint32_t w, uint32_t h) {
    if (!px || w == 0u || h == 0u) return;
    // Little-endian BGRA32: 0xAARRGGBB (B in bits 7:0, G in 15:8, R in 23:16, A in 31:24)
    static constexpr uint32_t kBars[8] = {
        0xffffffffu, // White
        0xffffff00u, // Yellow
        0xff00ffffu, // Cyan
        0xff00ff00u, // Green
        0xffff00ffu, // Magenta
        0xffff0000u, // Red
        0xff0000ffu, // Blue
        0xff181820u, // Dark slate
    };
    const uint32_t cx = w / 2u, cy = h / 2u;
    for (uint32_t y = 0; y < h; ++y) {
        uint32_t *row = px + size_t(y) * w;
        const bool borderY = (y < 4u || y + 4u >= h);
        const bool crossY  = (y + 3u >= cy && y <= cy + 3u);
        for (uint32_t x = 0; x < w; ++x) {
            const bool borderX = (x < 4u || x + 4u >= w);
            const bool crossX  = (x + 3u >= cx && x <= cx + 3u);
            if (borderY || borderX) {
                row[x] = 0xffffffffu;
            } else if ((crossY && x + 64u >= cx && x <= cx + 64u) ||
                       (crossX && y + 64u >= cy && y <= cy + 64u)) {
                row[x] = 0xff00ff66u;
            } else {
                const uint32_t bar = (x * 8u) / w;
                row[x] = kBars[bar < 8u ? bar : 7u];
            }
        }
    }
}

}  // namespace dpout
}  // namespace sm8750dpu
