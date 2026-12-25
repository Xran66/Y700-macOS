// SPDX-License-Identifier: BSD-2-Clause-Patent
// Header-only cross-kext contract between Sm8750Dp and NativeGopDisplay (external DP instance).
#ifndef SM8750_DP_DISPLAY_CLIENT_H
#define SM8750_DP_DISPLAY_CLIENT_H
#include <stdint.h>

#define kSm8750DpDisplayFunction "Sm8750DpDisplay"
#define kSm8750DpDisplayVersion  1u
#define kSm8750DpModeReqFunction "Sm8750DpModeRequest"

enum Sm8750DpDisplayOp : uint32_t {
    kSm8750DpDispOpQuery     = 0,
    kSm8750DpDispOpConfigure = 1,
    kSm8750DpDispOpSetPlug   = 2,
};

struct Sm8750DpDisplayMode {
    uint16_t width;
    uint16_t height;
    uint16_t hz;
    uint16_t hfp, hsync, hbp;
    uint16_t vfp, vsync, vbp;
    uint8_t  hsyncNeg;
    uint8_t  vsyncNeg;
    uint8_t  extIdx;
    uint8_t  reserved;
};

struct Sm8750DpDisplayRequest {
    uint32_t size;
    uint32_t version;
    uint32_t op;
    uint32_t plug;
    // Configure inputs
    Sm8750DpDisplayMode modes[16];
    uint32_t modeCount;
    uint32_t chosenIdx;
    uint8_t  edid[256];
    uint32_t edidLen;
    char     mfg[4];
    uint32_t productId;
    char     monitorName[16];
    uint32_t widthMm;
    uint32_t heightMm;
    // Outputs
    uint32_t ok;
    uint32_t plugged;
    uint32_t width;
    uint32_t height;
    uint32_t hz;
    uint32_t iovaOut;
    uint32_t strideOut;
    uint64_t framesShown;
    char     why[64];
};

#endif // SM8750_DP_DISPLAY_CLIENT_H
