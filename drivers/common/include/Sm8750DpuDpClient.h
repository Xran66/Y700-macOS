// SPDX-License-Identifier: BSD-2-Clause-Patent
// Header-only cross-kext contract between Sm8750Dpu and Sm8750Dp / NativeGopDisplay
// for SM8750 DPU 12.0 external DisplayPort pipeline (CTL1 + LM4 + DMA0 + INTF0 + SMMU 0x30000000).
#ifndef SM8750_DPU_DP_CLIENT_H
#define SM8750_DPU_DP_CLIENT_H
#include <stddef.h>
#include <stdint.h>

#define kSm8750DpuDpOutFunction "Sm8750DpuDpOut"
#define kSm8750DpuDpOutVersion  1u

enum Sm8750DpuDpOutOp : uint32_t {
    kSm8750DpuDpOpQuery         = 0,
    kSm8750DpuDpOpStartBars     = 1,
    kSm8750DpuDpOpStop          = 2,
    kSm8750DpuDpOpMapSlot       = 3,
    kSm8750DpuDpOpUnmapSlot     = 4,
    kSm8750DpuDpOpStartSurface  = 5,
    kSm8750DpuDpOpFlipSurface   = 6,
    kSm8750DpuDpOpFlipIosurface = 7,
};

struct Sm8750DpuDpTiming {
    uint16_t hdisplay, hfp, hsync, hbp;
    uint16_t vdisplay, vfp, vsync, vbp;
    uint8_t  hsyncNeg, vsyncNeg, wideBus, reserved;
};

struct Sm8750DpuDpOutRequest {
    uint32_t size;
    uint32_t version;
    uint32_t op;
    uint32_t slot;
    Sm8750DpuDpTiming timing;
    uint32_t iova;
    uint32_t stride;
    uint16_t srcX, srcY, srcW, srcH;
    uint16_t dstX, dstY, dstW, dstH;
    const uint64_t *pages;
    uint32_t pageCount;
    // Zero-copy IOSurface flip inputs (op == kSm8750DpuDpOpFlipIosurface)
    void    *surface;
    void    *memory;
    uint64_t offset;
    uint64_t flagsBytes;
    uint32_t flagsStride;
    uint32_t producerComplete;
    // outputs
    uint32_t ok;
    uint32_t hwOn;
    uint32_t iovaOut;
    uint32_t frameCount;
    uint32_t flushPending;
    uint32_t smmuFsr;
    uint32_t topIntr;
    uint32_t dpPhySel;
    uint32_t maxWidth;
    uint32_t latched;
    uint32_t ubwcErr;
    char     why[64];
};

#endif // SM8750_DPU_DP_CLIENT_H
