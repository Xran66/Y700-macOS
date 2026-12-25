// SPDX-License-Identifier: BSD-2-Clause-Patent
// Steady-state zero-per-frame-allocation RAW10 Bayer ISP shared by the Erhai camera app, CLI, and CoreMediaIO extension:
// sensor-indexed mounting rotation and row-normalized gain-adaptive 3x3 linear CCM,
// gain-adaptive 5x5 Malvar-He-Cutler / 3x3 bilinear demosaic, Q20 divide-free scaling,
// warm-preserving neutral-midtone AWB, C1 filmic highlight shoulder + sRGB S-curve LUT,
// edge-preserving 2D spatial and linear motion-adaptive 3D temporal denoising, and BT.709 420v / 32BGRA output.
#pragma once

#include "CameraIsp.h"
#include "Sm8750CameraABI.h"

#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

typedef struct {
  float gainR;
  float gainB;
  float digital;
  int initialized;
} ErhaiIspAwbState;

static inline float erhaiIspSensorGain(uint32_t gain, uint32_t gainUnit)
{
  return (float)gain / (float)(gainUnit ? gainUnit : 1024u);
}

typedef struct {
  uint8_t *tmpY;
  uint8_t *tmpUV;
  uint8_t *prevY;
  uint8_t *prevUV;
  size_t capY;
  size_t capUV;
  uint32_t prevW;
  uint32_t prevH;
  int prevValid;
} ErhaiIspDenoiseBuf;

static inline void erhaiIspDenoiseReset(ErhaiIspDenoiseBuf *dn)
{
  if (!dn) return;
  dn->prevValid = 0;
  dn->prevW = 0;
  dn->prevH = 0;
}

static inline void erhaiIspDenoiseFree(ErhaiIspDenoiseBuf *dn)
{
  if (!dn) return;
  free(dn->tmpY);
  free(dn->tmpUV);
  free(dn->prevY);
  free(dn->prevUV);
  memset(dn, 0, sizeof(*dn));
}

static inline int erhaiIspDenoiseEnsure(ErhaiIspDenoiseBuf *dn, uint32_t dstW, uint32_t dstH)
{
  if (!dn || dstW < 4 || dstH < 4 || (dstW & 1u) || (dstH & 1u)) return -1;
  const size_t needY = (size_t)dstW * dstH;
  const size_t needUV = (size_t)dstW * (dstH / 2u);
  if (needY > dn->capY) {
    uint8_t *ty = (uint8_t *)malloc(needY);
    uint8_t *py = (uint8_t *)malloc(needY);
    if (!ty || !py) {
      free(ty);
      free(py);
      return -1;
    }
    free(dn->tmpY);
    free(dn->prevY);
    dn->tmpY = ty;
    dn->prevY = py;
    dn->capY = needY;
    dn->prevValid = 0;
  }
  if (needUV > dn->capUV) {
    uint8_t *tuv = (uint8_t *)malloc(needUV);
    uint8_t *puv = (uint8_t *)malloc(needUV);
    if (!tuv || !puv) {
      free(tuv);
      free(puv);
      return -1;
    }
    free(dn->tmpUV);
    free(dn->prevUV);
    dn->tmpUV = tuv;
    dn->prevUV = puv;
    dn->capUV = needUV;
    dn->prevValid = 0;
  }
  if (dn->prevW != dstW || dn->prevH != dstH) {
    dn->prevValid = 0;
    dn->prevW = dstW;
    dn->prevH = dstH;
  }
  return 0;
}

// Linear domain mapped into the 4096-entry tone LUT: [0.0 .. ERHAI_ISP_LUT_HEADROOM].
// Headroom > 1.0 preserves bright specular highlights through the C1 filmic shoulder.
#define ERHAI_ISP_LUT_HEADROOM 1.36f

// Base row-normalized Q8 linear Color Correction Matrix (each row sums strictly to 256 so
// neutral gray is invariant). At high ISO gain, off-diagonals soften up to 25% while keeping
// every row sum strictly equal to 256.
#define ERHAI_CCM_RR 424
#define ERHAI_CCM_RG (-132)
#define ERHAI_CCM_RB (-36)
#define ERHAI_CCM_GR (-68)
#define ERHAI_CCM_GG 392
#define ERHAI_CCM_GB (-68)
#define ERHAI_CCM_BR (-24)
#define ERHAI_CCM_BG (-132)
#define ERHAI_CCM_BB 412

typedef struct {
  int32_t rr, rg, rb;
  int32_t gr, gg, gb;
  int32_t br, bg, bb;
} ErhaiIspCcm;

static inline ErhaiIspCcm erhaiIspAdaptCcm(ErhaiIspCcm base, uint32_t noiseLevel)
{
  // noiseLevel in [0..256]: soften off-diagonals up to 25% at max gain to curb chroma noise
  // while guaranteeing every row sum == 256 exactly.
  if (noiseLevel > 256u) noiseLevel = 256u;
  const int32_t s = 256 - (int32_t)(noiseLevel >> 2); // 256 .. 192
  ErhaiIspCcm m;
  m.rg = (base.rg * s) / 256;
  m.rb = (base.rb * s) / 256;
  m.rr = 256 - m.rg - m.rb;
  m.gr = (base.gr * s) / 256;
  m.gb = (base.gb * s) / 256;
  m.gg = 256 - m.gr - m.gb;
  m.br = (base.br * s) / 256;
  m.bg = (base.bg * s) / 256;
  m.bb = 256 - m.br - m.bg;
  return m;
}

#define ERHAI_ISP_DEFAULT_CCM                                                 \
  {                                                                           \
      ERHAI_CCM_RR, ERHAI_CCM_RG, ERHAI_CCM_RB,                               \
      ERHAI_CCM_GR, ERHAI_CCM_GG, ERHAI_CCM_GB,                               \
      ERHAI_CCM_BR, ERHAI_CCM_BG, ERHAI_CCM_BB,                               \
  }

static inline ErhaiIspCcm erhaiIspBuildCcm(uint32_t noiseLevel)
{
  const ErhaiIspCcm base = ERHAI_ISP_DEFAULT_CCM;
  return erhaiIspAdaptCcm(base, noiseLevel);
}

typedef struct {
  int rotate180;
  ErhaiIspCcm ccm;
} ErhaiIspSensorParams;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(kSm8750CameraRear == 1 && kSm8750CameraFront == 2, "sensor table index order");
#endif

// Per-sensor parameters outside Sm8750CameraLiveFrame. Both camera@36 (SC1300CS rear) and
// camera@10 (SC820CS front) specify rotation = <180> in sm8750-erhai.dts with native unflipped
// readout in SmartSens.h.
static inline const ErhaiIspSensorParams *erhaiIspSensorParams(uint32_t sensor)
{
  static const ErhaiIspSensorParams kParams[3] = {
      {0, {0, 0, 0, 0, 0, 0, 0, 0, 0}},
#ifdef ERHAI_BOARD_ELDEN
      {0, ERHAI_ISP_DEFAULT_CCM}, /* kSm8750CameraRear (1): TB322FC S5KJNS native 0-deg */
#else
      {1, ERHAI_ISP_DEFAULT_CCM}, /* kSm8750CameraRear (1) */
#endif
      {1, ERHAI_ISP_DEFAULT_CCM}, /* kSm8750CameraFront (2) */
  };
  if (sensor != kSm8750CameraRear && sensor != kSm8750CameraFront) return NULL;
  return &kParams[sensor];
}

static inline void erhaiIspInitToneLut4096(uint8_t lut[4096])
{
  const double headroom = (double)ERHAI_ISP_LUT_HEADROOM;
  const double knee = 0.72;
  const double span = headroom - knee; // 0.64
  const double outSpan = 1.0 - knee;   // 0.28 (span <= 3*outSpan -> strictly monotonic)
  for (unsigned i = 0; i < 4096u; ++i) {
    double x = headroom * ((double)i / 4095.0);
    // Subtle flare floor cleanup so indoor shadows stay crisp rather than milky.
    x = x <= 0.003 ? 0.0 : (x - 0.003) / (1.0 - 0.003);
    if (x > headroom) x = headroom;

    // C1-continuous cubic Hermite highlight roll-off above knee into [knee .. 1.0].
    double t;
    if (x <= knee) {
      t = x;
    } else {
      const double u = (x - knee) / span;
      const double h = ((span - 2.0 * outSpan) * u + (3.0 * outSpan - 2.0 * span)) * u * u + span * u;
      t = knee + h;
    }
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;

    // Shared IEC 61966-2-1 sRGB OETF (drivers/soc/camera/CameraIsp.h) + gentle 10% contrast S-curve.
    const double s = (double)sm8750SrgbOetf((float)t);
    const double sc = s * s * (3.0 - 2.0 * s);
    const double y = 0.90 * s + 0.10 * sc;

    int v = (int)lrint(y * 255.0);
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    lut[i] = (uint8_t)v;
  }
}

static uint8_t gErhaiToneLut4096[4096];
static inline void erhaiIspInitGlobalToneLut(void) { erhaiIspInitToneLut4096(gErhaiToneLut4096); }

static inline const uint8_t *erhaiIspToneLut4096(void)
{
  // Portable thread-safe one-time initialization (pthread_once_t).
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, erhaiIspInitGlobalToneLut);
  return gErhaiToneLut4096;
}

static inline uint32_t erhaiIspClampU32(int32_t v, uint32_t lo, uint32_t hi)
{
  if (v < (int32_t)lo) return lo;
  if (v > (int32_t)hi) return hi;
  return (uint32_t)v;
}

static inline int32_t erhaiIspClampI32(int32_t v, int32_t lo, int32_t hi)
{
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static inline uint8_t erhaiIspClampU8(int32_t v, int32_t lo, int32_t hi)
{
  if (v < lo) return (uint8_t)lo;
  if (v > hi) return (uint8_t)hi;
  return (uint8_t)v;
}

// Compute an even-aligned centered crop inside (srcW, srcH) matching (dstW, dstH) aspect.
static inline int erhaiIspCropRect(uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH,
                                   uint32_t *cropX, uint32_t *cropY, uint32_t *cropW, uint32_t *cropH)
{
  if (srcW < 8 || srcH < 8 || (srcW & 3u) || (srcH & 1u) || dstW < 4 || dstH < 4 || (dstW & 1u) || (dstH & 1u))
    return -1;
  uint32_t cw = srcW;
  uint32_t ch = srcH;
  if ((uint64_t)srcW * dstH > (uint64_t)srcH * dstW) {
    cw = (uint32_t)(((uint64_t)srcH * dstW) / dstH) & ~1u;
    if (cw < 8) cw = 8;
    if (cw > srcW) cw = srcW;
  } else if ((uint64_t)srcW * dstH < (uint64_t)srcH * dstW) {
    ch = (uint32_t)(((uint64_t)srcW * dstH) / dstW) & ~1u;
    if (ch < 8) ch = 8;
    if (ch > srcH) ch = srcH;
  }
  *cropW = cw;
  *cropH = ch;
  *cropX = ((srcW - cw) / 2u) & ~1u;
  *cropY = ((srcH - ch) / 2u) & ~1u;
  return 0;
}

// Unpack MIPI RAW10 (4 pixels in 5 bytes) into linear uint16_t minus black level.
// When rotate180 is non-zero, output (dx, dy) receives source (srcW-1-dx, srcH-1-dy)
// and the effective Bayer order flips by XOR 3 (BGGR <-> RGGB, GRBG <-> GBRG).
typedef struct {
  const uint8_t *raw;
  uint16_t *lin;
  uint32_t srcW;
  uint32_t srcH;
  uint32_t stride;
  uint32_t black;
  int rotate180;
  uint32_t strips;
} ErhaiIspUnpackJob;

static inline void erhaiIspUnpackRows(const ErhaiIspUnpackJob *job, uint32_t y0, uint32_t y1)
{
  const uint32_t w = job->srcW;
  const uint32_t h = job->srcH;
  const uint32_t groups = w >> 2;
  const uint32_t blk = job->black;
#if defined(__aarch64__)
  const uint16x8_t vBlk = vdupq_n_u16((uint16_t)blk);
  static const uint8_t kHiIdx[16] = {0, 1, 2, 3, 5, 6, 7, 8, 10, 11, 12, 13, 15, 28, 29, 30};
  static const uint8_t kLoIdx[16] = {4, 4, 4, 4, 9, 9, 9, 9, 14, 14, 14, 14, 31, 31, 31, 31};
  static const int8_t kLoShift[16] = {0, -2, -4, -6, 0, -2, -4, -6, 0, -2, -4, -6, 0, -2, -4, -6};
  const uint8x16_t vHiIdx = vld1q_u8(kHiIdx);
  const uint8x16_t vLoIdx = vld1q_u8(kLoIdx);
  const int8x16_t vLoShift = vld1q_s8(kLoShift);
  const uint8x16_t vMask3 = vdupq_n_u8(3u);
#endif
  for (uint32_t dy = y0; dy < y1; ++dy) {
    const uint32_t sy = job->rotate180 ? (h - 1u - dy) : dy;
    const uint8_t *line = job->raw + (size_t)sy * job->stride;
    uint16_t *dst = job->lin + (size_t)dy * w;
    if (!job->rotate180) {
      uint32_t g = 0;
#if defined(__aarch64__)
      // Process 4 RAW10 groups = 20 bytes -> 16 uint16 pixels per iteration using overlapped 16B loads p[0..15] & p[4..19].
      for (; g + 4u <= groups; g += 4u) {
        const uint8_t *p = line + (size_t)g * 5u;
        const uint8x16x2_t tbl = {{vld1q_u8(p), vld1q_u8(p + 4)}};
        const uint8x16_t hiBytes = vqtbl2q_u8(tbl, vHiIdx);
        const uint8x16_t loBytes = vandq_u8(vshlq_u8(vqtbl2q_u8(tbl, vLoIdx), vLoShift), vMask3);
        const uint16x8_t px0 = vqsubq_u16(vorrq_u16(vshll_n_u8(vget_low_u8(hiBytes), 2), vmovl_u8(vget_low_u8(loBytes))), vBlk);
        const uint16x8_t px1 = vqsubq_u16(vorrq_u16(vshll_n_u8(vget_high_u8(hiBytes), 2), vmovl_u8(vget_high_u8(loBytes))), vBlk);
        vst1q_u16(dst + (size_t)g * 4u, px0);
        vst1q_u16(dst + (size_t)g * 4u + 8u, px1);
      }
#endif
      for (; g < groups; ++g) {
        uint32_t v[4];
        sm8750Raw10Group(line + (size_t)g * 5u, v);
        dst[g * 4u + 0u] = (uint16_t)(v[0] > blk ? v[0] - blk : 0u);
        dst[g * 4u + 1u] = (uint16_t)(v[1] > blk ? v[1] - blk : 0u);
        dst[g * 4u + 2u] = (uint16_t)(v[2] > blk ? v[2] - blk : 0u);
        dst[g * 4u + 3u] = (uint16_t)(v[3] > blk ? v[3] - blk : 0u);
      }
    } else {
      uint32_t g = 0;
#if defined(__aarch64__)
      for (; g + 4u <= groups; g += 4u) {
        const uint8_t *p = line + (size_t)g * 5u;
        const uint8x16x2_t tbl = {{vld1q_u8(p), vld1q_u8(p + 4)}};
        const uint8x16_t hiBytes = vqtbl2q_u8(tbl, vHiIdx);
        const uint8x16_t loBytes = vandq_u8(vshlq_u8(vqtbl2q_u8(tbl, vLoIdx), vLoShift), vMask3);
        const uint16x8_t px0 = vqsubq_u16(vorrq_u16(vshll_n_u8(vget_low_u8(hiBytes), 2), vmovl_u8(vget_low_u8(loBytes))), vBlk);
        const uint16x8_t px1 = vqsubq_u16(vorrq_u16(vshll_n_u8(vget_high_u8(hiBytes), 2), vmovl_u8(vget_high_u8(loBytes))), vBlk);
        const uint16x8_t rev0 = vcombine_u16(vrev64_u16(vget_high_u16(px0)), vrev64_u16(vget_low_u16(px0)));
        const uint16x8_t rev1 = vcombine_u16(vrev64_u16(vget_high_u16(px1)), vrev64_u16(vget_low_u16(px1)));
        const uint32_t base = w - (g + 4u) * 4u;
        vst1q_u16(dst + base, rev1);
        vst1q_u16(dst + base + 8u, rev0);
      }
#endif
      for (; g < groups; ++g) {
        uint32_t v[4];
        sm8750Raw10Group(line + (size_t)g * 5u, v);
        const uint32_t rx = w - 1u - g * 4u;
        dst[rx - 0u] = (uint16_t)(v[0] > blk ? v[0] - blk : 0u);
        dst[rx - 1u] = (uint16_t)(v[1] > blk ? v[1] - blk : 0u);
        dst[rx - 2u] = (uint16_t)(v[2] > blk ? v[2] - blk : 0u);
        dst[rx - 3u] = (uint16_t)(v[3] > blk ? v[3] - blk : 0u);
      }
    }
  }
}

#ifdef __APPLE__
static inline void erhaiIspUnpackStrip(void *ctx, size_t idx)
{
  const ErhaiIspUnpackJob *job = (const ErhaiIspUnpackJob *)ctx;
  const uint32_t y0 = (uint32_t)((uint64_t)idx * job->srcH / job->strips);
  const uint32_t y1 = (uint32_t)((uint64_t)(idx + 1u) * job->srcH / job->strips);
  erhaiIspUnpackRows(job, y0, y1);
}
#endif

// Estimate AWB gains (R, B relative to G) and center-weighted highlight-safe digital gain.
static inline void erhaiIspUpdateAwb(const uint16_t *lin, uint32_t srcW, uint32_t srcH,
                                     uint32_t effBayer, uint32_t black, float sensorGain,
                                     ErhaiIspAwbState *awb)
{
  const uint32_t full = 1023u - black;
  uint32_t rRow = 0, rCol = 0;
  sm8750BayerRedOffset(effBayer, &rRow, &rCol);
  const uint32_t bRow = rRow ^ 1u;
  const uint32_t bCol = rCol ^ 1u;

  const uint32_t roiX0 = srcW / 4u;
  const uint32_t roiX1 = (srcW * 3u) / 4u;
  const uint32_t roiY0 = (srcH * 3u) / 20u;
  const uint32_t roiY1 = (srcH * 3u) / 4u;

  uint64_t sumR = 0, sumG = 0, sumB = 0;
  uint64_t neutralR = 0, neutralG = 0, neutralB = 0, neutralN = 0;
  uint64_t roiSumY = 0, roiN = 0;
  uint32_t hist[256];
  memset(hist, 0, sizeof(hist));
  uint64_t samples = 0;

  for (uint32_t y = 2; y + 2 < srcH; y += 8) {
    const uint16_t *row0 = lin + (size_t)y * srcW;
    const uint16_t *row1 = row0 + srcW;
    const int inRoiY = (y >= roiY0 && y < roiY1);
    for (uint32_t x = 2; x + 2 < srcW; x += 8) {
      const uint32_t r = (rRow ? row1 : row0)[x + rCol];
      const uint32_t b = (bRow ? row1 : row0)[x + bCol];
      const uint32_t g0 = (rRow ? row1 : row0)[x + (rCol ^ 1u)];
      const uint32_t g1 = (bRow ? row1 : row0)[x + (bCol ^ 1u)];
      const uint32_t g = (g0 + g1) >> 1;

      sumR += r;
      sumG += g;
      sumB += b;

      // Neutral mid-tone filter avoids strong color casts from a single large colored subject,
      // while weighting brighter near-neutral surfaces 2x so the illuminant dominates.
      if (g > full / 16u && g < (full * 7u) / 8u &&
          r * 5u >= g * 2u && r * 2u <= g * 5u &&
          b * 5u >= g * 2u && b * 2u <= g * 5u) {
        const uint64_t w = (g >= full / 3u) ? 2u : 1u;
        neutralR += r * w;
        neutralG += g * w;
        neutralB += b * w;
        neutralN += w;
      }

      const uint32_t yEst = (r * 54u + g * 183u + b * 19u) >> 8;
      if (inRoiY && x >= roiX0 && x < roiX1) {
        roiSumY += yEst;
        ++roiN;
      }
      uint32_t bin = (yEst * 255u) / (full ? full : 1u);
      if (bin > 255u) bin = 255u;
      hist[bin]++;
      ++samples;
    }
  }

  float tR = 1.0f, tB = 1.0f, tDig = 1.0f;
  const uint64_t useR = (neutralN * 8u >= samples && neutralR > 0) ? neutralR : sumR;
  const uint64_t useG = (neutralN * 8u >= samples && neutralG > 0) ? neutralG : sumG;
  const uint64_t useB = (neutralN * 8u >= samples && neutralB > 0) ? neutralB : sumB;
  if (useR > 0 && useG > 0) tR = (float)useG / (float)useR;
  if (useB > 0 && useG > 0) tB = (float)useG / (float)useB;

  // Retain ~12% of warm indoor lighting ambience so tungsten/warm-LED rooms stay natural,
  // with a subtle portrait warmth calibration (+3.5% R, -3.5% B).
  if (tB > tR * 1.05f) {
    tB = tR + 0.88f * (tB - tR);
  }
  tR *= 1.035f;
  tB *= 0.965f;
  if (tR < 0.65f) tR = 0.65f;
  if (tR > 3.20f) tR = 3.20f;
  if (tB < 0.65f) tB = 0.65f;
  if (tB > 3.20f) tB = 3.20f;

  // Dual-anchor digital gain: aim center portrait ROI at ~0.19 linear full-scale while
  // capping p98 highlights within the filmic LUT headroom (1.18 * full) and limiting
  // extreme digital amplification at high analogue ISO.
  if (samples > 0) {
    const uint64_t targetRank = samples - samples / 50u; // p98
    uint64_t acc = 0;
    uint32_t p98 = 255u;
    for (uint32_t i = 0; i < 256u; ++i) {
      acc += hist[i];
      if (acc >= targetRank) {
        p98 = i;
        break;
      }
    }
    const float hiCap = (1.18f * 255.0f) / (float)(p98 + 1u);
    float roiGain = 1.0f;
    if (roiN > 0 && roiSumY > 0) {
      const float roiMean = (float)roiSumY / (float)roiN;
      roiGain = (0.19f * (float)full) / roiMean;
    } else {
      roiGain = hiCap;
    }
    const float maxDig = sensorGain >= 8.0f ? 2.15f : 3.00f;
    tDig = roiGain < hiCap ? roiGain : hiCap;
    if (tDig < 0.85f) tDig = 0.85f;
    if (tDig > maxDig) tDig = maxDig;
  }

  if (!awb->initialized) {
    awb->gainR = tR;
    awb->gainB = tB;
    awb->digital = tDig;
    awb->initialized = 1;
  } else {
    awb->gainR = 0.85f * awb->gainR + 0.15f * tR;
    awb->gainB = 0.85f * awb->gainB + 0.15f * tB;
    awb->digital = 0.85f * awb->digital + 0.15f * tDig;
  }
}

// Fast low-noise 3x3 bilinear demosaic used at high ISO (no high-pass Laplacian noise boost).
static inline void erhaiIspSampleRgbBilinear(const uint16_t *lin, uint32_t srcW, uint32_t sx, uint32_t sy,
                                             uint32_t effBayer, uint32_t *outR, uint32_t *outG, uint32_t *outB)
{
  const uint16_t *rM1 = lin + (size_t)(sy - 1u) * srcW + sx;
  const uint16_t *r0 = rM1 + srcW;
  const uint16_t *rP1 = r0 + srcW;
  const uint32_t phase = sm8750BayerPhase(effBayer, sy, sx);
  switch (phase) {
  case 0u: // R site
    *outR = r0[0];
    *outG = ((uint32_t)r0[-1] + r0[1] + rM1[0] + rP1[0] + 2u) >> 2;
    *outB = ((uint32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1] + 2u) >> 2;
    break;
  case 1u: // G on R-row
    *outR = ((uint32_t)r0[-1] + r0[1] + 1u) >> 1;
    *outG = r0[0];
    *outB = ((uint32_t)rM1[0] + rP1[0] + 1u) >> 1;
    break;
  case 2u: // G on B-row
    *outR = ((uint32_t)rM1[0] + rP1[0] + 1u) >> 1;
    *outG = r0[0];
    *outB = ((uint32_t)r0[-1] + r0[1] + 1u) >> 1;
    break;
  default: // B site
    *outR = ((uint32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1] + 2u) >> 2;
    *outG = ((uint32_t)r0[-1] + r0[1] + rM1[0] + rP1[0] + 2u) >> 2;
    *outB = r0[0];
    break;
  }
}

// Sharp 5x5 Malvar-He-Cutler gradient-corrected demosaic used in well-lit scenes.
// Requires 2 <= sx <= srcW-3 and 2 <= sy <= srcH-3.
static inline void erhaiIspSampleRgb(const uint16_t *lin, uint32_t srcW, uint32_t sx, uint32_t sy,
                                     uint32_t effBayer, uint32_t *outR, uint32_t *outG, uint32_t *outB)
{
  const uint16_t *rM2 = lin + (size_t)(sy - 2u) * srcW + sx;
  const uint16_t *rM1 = rM2 + srcW;
  const uint16_t *r0 = rM1 + srcW;
  const uint16_t *rP1 = r0 + srcW;
  const uint16_t *rP2 = rP1 + srcW;
  const int32_t c0 = (int32_t)r0[0];

  const uint32_t phase = sm8750BayerPhase(effBayer, sy, sx);
  int32_t rv, gv, bv;
  switch (phase) {
  case 0u: { // R site
    rv = c0;
    gv = (4 * c0 + 2 * ((int32_t)r0[-1] + r0[1] + rM1[0] + rP1[0]) -
          ((int32_t)r0[-2] + r0[2] + rM2[0] + rP2[0]) + 4) >> 3;
    bv = (12 * c0 + 4 * ((int32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1]) -
          3 * ((int32_t)rM2[0] + rP2[0] + r0[-2] + r0[2]) + 8) >> 4;
    break;
  }
  case 1u: { // G on R-row
    const int32_t diag = (int32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1];
    rv = (10 * c0 + 8 * ((int32_t)r0[-1] + r0[1]) - 2 * ((int32_t)r0[-2] + r0[2] + diag) +
          ((int32_t)rM2[0] + rP2[0]) + 8) >> 4;
    gv = c0;
    bv = (10 * c0 + 8 * ((int32_t)rM1[0] + rP1[0]) - 2 * ((int32_t)rM2[0] + rP2[0] + diag) +
          ((int32_t)r0[-2] + r0[2]) + 8) >> 4;
    break;
  }
  case 2u: { // G on B-row
    const int32_t diag = (int32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1];
    rv = (10 * c0 + 8 * ((int32_t)rM1[0] + rP1[0]) - 2 * ((int32_t)rM2[0] + rP2[0] + diag) +
          ((int32_t)r0[-2] + r0[2]) + 8) >> 4;
    gv = c0;
    bv = (10 * c0 + 8 * ((int32_t)r0[-1] + r0[1]) - 2 * ((int32_t)r0[-2] + r0[2] + diag) +
          ((int32_t)rM2[0] + rP2[0]) + 8) >> 4;
    break;
  }
  default: { // B site
    rv = (12 * c0 + 4 * ((int32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1]) -
          3 * ((int32_t)rM2[0] + rP2[0] + r0[-2] + r0[2]) + 8) >> 4;
    gv = (4 * c0 + 2 * ((int32_t)r0[-1] + r0[1] + rM1[0] + rP1[0]) -
          ((int32_t)r0[-2] + r0[2] + rM2[0] + rP2[0]) + 4) >> 3;
    bv = c0;
    break;
  }
  }
  *outR = erhaiIspClampU32(rv, 0u, 1023u);
  *outG = erhaiIspClampU32(gv, 0u, 1023u);
  *outB = erhaiIspClampU32(bv, 0u, 1023u);
}

// Apply AWB scaling, per-channel sensor-clip highlight recovery (prevents magenta/pink
// highlights when G clips at full-scale below R/B under ERHAI_ISP_LUT_HEADROOM > 1.0),
// row-normalized 3x3 linear CCM, and tone/OETF LUT lookup.
static inline void erhaiIspShadePixelCcmFull(uint32_t lr, uint32_t lg, uint32_t lb,
                                             uint32_t mulR, uint32_t mulG, uint32_t mulB,
                                             uint32_t full,
                                             const ErhaiIspCcm *ccm, const uint8_t *lut,
                                             uint8_t *r8, uint8_t *g8, uint8_t *b8)
{
  int32_t ar = (int32_t)((lr * mulR) >> 10);
  int32_t ag = (int32_t)((lg * mulG) >> 10);
  int32_t ab = (int32_t)((lb * mulB) >> 10);
  if (ar > 4095) ar = 4095;
  if (ag > 4095) ag = 4095;
  if (ab > 4095) ab = 4095;

  // Lift any sensor-saturated channel smoothly toward max(ar, ag, ab) so clipped white
  // light sources and their demosaiced edges roll off to neutral white instead of magenta.
  const uint32_t effFull = full ? full : 959u;
  const uint32_t clipLo = (effFull * 13u) >> 4; // 81.25% of full-scale
  const uint32_t clipSpan = effFull > clipLo ? (effFull - clipLo) : 1u;
  if (lr > clipLo || lg > clipLo || lb > clipLo) {
    const int32_t hi = ar > ag ? (ar > ab ? ar : ab) : (ag > ab ? ag : ab);
    if (lr > clipLo && ar < hi) {
      int32_t t = (int32_t)(((lr - clipLo) * 256u) / clipSpan);
      if (t > 256) t = 256;
      ar += ((hi - ar) * t) >> 8;
    }
    if (lg > clipLo && ag < hi) {
      int32_t t = (int32_t)(((lg - clipLo) * 256u) / clipSpan);
      if (t > 256) t = 256;
      ag += ((hi - ag) * t) >> 8;
    }
    if (lb > clipLo && ab < hi) {
      int32_t t = (int32_t)(((lb - clipLo) * 256u) / clipSpan);
      if (t > 256) t = 256;
      ab += ((hi - ab) * t) >> 8;
    }
  }

  const int32_t cr = erhaiIspClampI32((ccm->rr * ar + ccm->rg * ag + ccm->rb * ab + 128) >> 8, 0, 4095);
  const int32_t cg = erhaiIspClampI32((ccm->gr * ar + ccm->gg * ag + ccm->gb * ab + 128) >> 8, 0, 4095);
  const int32_t cb = erhaiIspClampI32((ccm->br * ar + ccm->bg * ag + ccm->bb * ab + 128) >> 8, 0, 4095);
  *r8 = lut[cr];
  *g8 = lut[cg];
  *b8 = lut[cb];
}

static inline void erhaiIspShadePixelCcm(uint32_t lr, uint32_t lg, uint32_t lb,
                                         uint32_t mulR, uint32_t mulG, uint32_t mulB,
                                         const ErhaiIspCcm *ccm, const uint8_t *lut,
                                         uint8_t *r8, uint8_t *g8, uint8_t *b8)
{
  erhaiIspShadePixelCcmFull(lr, lg, lb, mulR, mulG, mulB, 959u, ccm, lut, r8, g8, b8);
}

static inline void erhaiIspShadePixel(uint32_t lr, uint32_t lg, uint32_t lb,
                                      uint32_t mulR, uint32_t mulG, uint32_t mulB,
                                      const uint8_t *lut,
                                      uint8_t *r8, uint8_t *g8, uint8_t *b8)
{
  const ErhaiIspCcm ccm = erhaiIspBuildCcm(0u);
  erhaiIspShadePixelCcm(lr, lg, lb, mulR, mulG, mulB, &ccm, lut, r8, g8, b8);
}

typedef struct {
  const uint16_t *lin;
  const uint8_t *lut;
  uint8_t *plane0;
  uint8_t *plane1; // NULL for BGRA, UV plane for 420v
  size_t stride0;
  size_t stride1;
  uint32_t srcW;
  uint32_t srcH;
  uint32_t cropX;
  uint32_t cropY;
  uint32_t cropW;
  uint32_t cropH;
  uint32_t dstW;
  uint32_t dstH;
  uint32_t effBayer;
  uint32_t mulR; // Q10 -> maps linear [0..full*headroom] to LUT [0..4095]
  uint32_t mulG;
  uint32_t mulB;
  ErhaiIspCcm ccm;
  uint32_t strips;
  int is420v;
  int useBilinear;
  uint32_t full;
} ErhaiIspRenderJob;

static inline void erhaiIspShade4Pixels(const uint32_t lr[4], const uint32_t lg[4], const uint32_t lb[4],
                                        uint32_t mulR, uint32_t mulG, uint32_t mulB,
                                        uint32_t clipLo, const uint16_t *clipT,
                                        const ErhaiIspCcm *ccm, const uint8_t *lut,
                                        uint8_t r8[4], uint8_t g8[4], uint8_t b8[4])
{
#if defined(__aarch64__)
  const uint32x4_t vLr = vld1q_u32(lr);
  const uint32x4_t vLg = vld1q_u32(lg);
  const uint32x4_t vLb = vld1q_u32(lb);
  const int32x4_t vMax4095 = vdupq_n_s32(4095);
  const int32x4_t vZero = vdupq_n_s32(0);
  int32x4_t vAr = vminq_s32(vreinterpretq_s32_u32(vshrq_n_u32(vmulq_n_u32(vLr, mulR), 10)), vMax4095);
  int32x4_t vAg = vminq_s32(vreinterpretq_s32_u32(vshrq_n_u32(vmulq_n_u32(vLg, mulG), 10)), vMax4095);
  int32x4_t vAb = vminq_s32(vreinterpretq_s32_u32(vshrq_n_u32(vmulq_n_u32(vLb, mulB), 10)), vMax4095);

  const uint32x4_t vMaxCh = vmaxq_u32(vmaxq_u32(vLr, vLg), vLb);
  if (vmaxvq_u32(vMaxCh) > clipLo) {
    int32_t ar[4], ag[4], ab[4];
    vst1q_s32(ar, vAr);
    vst1q_s32(ag, vAg);
    vst1q_s32(ab, vAb);
    for (unsigned k = 0; k < 4u; ++k) {
      if (lr[k] > clipLo || lg[k] > clipLo || lb[k] > clipLo) {
        const int32_t hi = ar[k] > ag[k] ? (ar[k] > ab[k] ? ar[k] : ab[k]) : (ag[k] > ab[k] ? ag[k] : ab[k]);
        if (lr[k] > clipLo && ar[k] < hi) ar[k] += ((hi - ar[k]) * (int32_t)clipT[lr[k]]) >> 8;
        if (lg[k] > clipLo && ag[k] < hi) ag[k] += ((hi - ag[k]) * (int32_t)clipT[lg[k]]) >> 8;
        if (lb[k] > clipLo && ab[k] < hi) ab[k] += ((hi - ab[k]) * (int32_t)clipT[lb[k]]) >> 8;
      }
    }
    vAr = vld1q_s32(ar);
    vAg = vld1q_s32(ag);
    vAb = vld1q_s32(ab);
  }

  const int32x4_t v128 = vdupq_n_s32(128);
  int32x4_t vCr = vmlaq_n_s32(vmlaq_n_s32(vmlaq_n_s32(v128, vAr, ccm->rr), vAg, ccm->rg), vAb, ccm->rb);
  int32x4_t vCg = vmlaq_n_s32(vmlaq_n_s32(vmlaq_n_s32(v128, vAr, ccm->gr), vAg, ccm->gg), vAb, ccm->gb);
  int32x4_t vCb = vmlaq_n_s32(vmlaq_n_s32(vmlaq_n_s32(v128, vAr, ccm->br), vAg, ccm->bg), vAb, ccm->bb);
  vCr = vminq_s32(vmaxq_s32(vshrq_n_s32(vCr, 8), vZero), vMax4095);
  vCg = vminq_s32(vmaxq_s32(vshrq_n_s32(vCg, 8), vZero), vMax4095);
  vCb = vminq_s32(vmaxq_s32(vshrq_n_s32(vCb, 8), vZero), vMax4095);
  int32_t cr[4], cg[4], cb[4];
  vst1q_s32(cr, vCr);
  vst1q_s32(cg, vCg);
  vst1q_s32(cb, vCb);
  r8[0] = lut[cr[0]]; r8[1] = lut[cr[1]]; r8[2] = lut[cr[2]]; r8[3] = lut[cr[3]];
  g8[0] = lut[cg[0]]; g8[1] = lut[cg[1]]; g8[2] = lut[cg[2]]; g8[3] = lut[cg[3]];
  b8[0] = lut[cb[0]]; b8[1] = lut[cb[1]]; b8[2] = lut[cb[2]]; b8[3] = lut[cb[3]];
#else
  (void)clipLo; (void)clipT;
  for (unsigned k = 0; k < 4u; ++k) {
    erhaiIspShadePixelCcmFull(lr[k], lg[k], lb[k], mulR, mulG, mulB, 959u, ccm, lut, &r8[k], &g8[k], &b8[k]);
  }
#endif
}

// Fast row-hoisted Malvar-He-Cutler 5x5 demosaic (avoids per-pixel 2D multiply).
static inline void erhaiIspSampleRgbRow(const uint16_t *rM2, const uint16_t *rM1,
                                        const uint16_t *r0, const uint16_t *rP1,
                                        const uint16_t *rP2, uint32_t sx, uint32_t rowPhase,
                                        uint32_t *outR, uint32_t *outG, uint32_t *outB)
{
  const int32_t c0 = (int32_t)r0[sx];
  const uint32_t phase = rowPhase ^ (sx & 1u);
  int32_t rv, gv, bv;
  if (phase == 0u || phase == 3u) {
    const int32_t hv1 = (int32_t)r0[sx - 1u] + r0[sx + 1u] + rM1[sx] + rP1[sx];
    const int32_t hv2 = (int32_t)r0[sx - 2u] + r0[sx + 2u] + rM2[sx] + rP2[sx];
    const int32_t dg1 = (int32_t)rM1[sx - 1u] + rM1[sx + 1u] + rP1[sx - 1u] + rP1[sx + 1u];
    const int32_t g = (4 * c0 + 2 * hv1 - hv2 + 4) >> 3;
    const int32_t opp = (12 * c0 + 4 * dg1 - 3 * hv2 + 8) >> 4;
    if (phase == 0u) { rv = c0; gv = g; bv = opp; }
    else             { rv = opp; gv = g; bv = c0; }
  } else {
    const int32_t diag = (int32_t)rM1[sx - 1u] + rM1[sx + 1u] + rP1[sx - 1u] + rP1[sx + 1u];
    const int32_t h2 = (int32_t)r0[sx - 2u] + r0[sx + 2u];
    const int32_t v2 = (int32_t)rM2[sx] + rP2[sx];
    const int32_t h1 = (int32_t)r0[sx - 1u] + r0[sx + 1u];
    const int32_t v1 = (int32_t)rM1[sx] + rP1[sx];
    const int32_t chH = (10 * c0 + 8 * h1 - 2 * (h2 + diag) + v2 + 8) >> 4;
    const int32_t chV = (10 * c0 + 8 * v1 - 2 * (v2 + diag) + h2 + 8) >> 4;
    gv = c0;
    if (phase == 1u) { rv = chH; bv = chV; }
    else             { rv = chV; bv = chH; }
  }
  *outR = erhaiIspClampU32(rv, 0u, 1023u);
  *outG = erhaiIspClampU32(gv, 0u, 1023u);
  *outB = erhaiIspClampU32(bv, 0u, 1023u);
}

static inline void erhaiIspSampleRgbBilinearRow(const uint16_t *rM1, const uint16_t *r0,
                                                const uint16_t *rP1, uint32_t sx, uint32_t rowPhase,
                                                uint32_t *outR, uint32_t *outG, uint32_t *outB)
{
  const uint32_t phase = rowPhase ^ (sx & 1u);
  if (phase == 0u) {
    *outR = r0[sx];
    *outG = ((uint32_t)r0[sx - 1u] + r0[sx + 1u] + rM1[sx] + rP1[sx] + 2u) >> 2;
    *outB = ((uint32_t)rM1[sx - 1u] + rM1[sx + 1u] + rP1[sx - 1u] + rP1[sx + 1u] + 2u) >> 2;
  } else if (phase == 1u) {
    *outR = ((uint32_t)r0[sx - 1u] + r0[sx + 1u] + 1u) >> 1;
    *outG = r0[sx];
    *outB = ((uint32_t)rM1[sx] + rP1[sx] + 1u) >> 1;
  } else if (phase == 2u) {
    *outR = ((uint32_t)rM1[sx] + rP1[sx] + 1u) >> 1;
    *outG = r0[sx];
    *outB = ((uint32_t)r0[sx - 1u] + r0[sx + 1u] + 1u) >> 1;
  } else {
    *outR = ((uint32_t)rM1[sx - 1u] + rM1[sx + 1u] + rP1[sx - 1u] + rP1[sx + 1u] + 2u) >> 2;
    *outG = ((uint32_t)r0[sx - 1u] + r0[sx + 1u] + rM1[sx] + rP1[sx] + 2u) >> 2;
    *outB = r0[sx];
  }
}

static inline void erhaiIspRenderBlocks(const ErhaiIspRenderJob *job, uint32_t by0, uint32_t by1)
{
  const uint32_t dstW = job->dstW;
  const uint32_t dstH = job->dstH;
  const uint32_t minS = job->useBilinear ? 1u : 2u;
  const uint32_t maxSx = job->srcW - 1u - minS;
  const uint32_t maxSy = job->srcH - 1u - minS;
  const uint8_t *lut = job->lut;
  const uint32_t mulR = job->mulR, mulG = job->mulG, mulB = job->mulB;
  const ErhaiIspCcm ccm = job->ccm;
  const int useBilinear = job->useBilinear;
  const uint32_t full = job->full ? job->full : 959u;
#if defined(__aarch64__)
  const uint32_t clipLo = (full * 13u) >> 4;
  const uint32_t clipSpan = full > clipLo ? (full - clipLo) : 1u;
  uint16_t clipT[1024];
  for (uint32_t v = 0; v < 1024u; ++v) {
    if (v <= clipLo) clipT[v] = 0u;
    else {
      uint32_t t = ((v - clipLo) * 256u) / clipSpan;
      clipT[v] = (uint16_t)(t > 256u ? 256u : t);
    }
  }
#endif
  const uint64_t stepX = ((uint64_t)job->cropW << 20) / dstW;
  const uint64_t stepY = ((uint64_t)job->cropH << 20) / dstH;
  const uint64_t baseX = (uint64_t)job->cropX << 20;
  uint64_t yPos = ((uint64_t)job->cropY << 20) + (uint64_t)(by0 * 2u) * stepY;

  uint32_t sxStack[4096];
  const int useSxTab = (dstW <= 4096u);
  if (useSxTab) {
    uint64_t xp = baseX;
    for (uint32_t x = 0; x < dstW; ++x) {
      uint32_t sx = (uint32_t)(xp >> 20);
      xp += stepX;
      if (sx < minS) sx = minS; else if (sx > maxSx) sx = maxSx;
      sxStack[x] = sx;
    }
  }

  for (uint32_t by = by0; by < by1; ++by) {
    const uint32_t oy0 = by * 2u;
    const uint32_t oy1 = oy0 + 1u;
    uint32_t sy0 = (uint32_t)(yPos >> 20);
    yPos += stepY;
    uint32_t sy1 = (uint32_t)(yPos >> 20);
    yPos += stepY;
    if (sy0 < minS) sy0 = minS; else if (sy0 > maxSy) sy0 = maxSy;
    if (sy1 < minS) sy1 = minS; else if (sy1 > maxSy) sy1 = maxSy;

    const uint32_t srcW = job->srcW;
    const uint16_t *y0r0 = job->lin + (size_t)sy0 * srcW;
    const uint16_t *y0rM1 = y0r0 - srcW, *y0rP1 = y0r0 + srcW;
    const uint16_t *y0rM2 = useBilinear ? y0rM1 : (y0rM1 - srcW);
    const uint16_t *y0rP2 = useBilinear ? y0rP1 : (y0rP1 + srcW);
    const uint16_t *y1r0 = job->lin + (size_t)sy1 * srcW;
    const uint16_t *y1rM1 = y1r0 - srcW, *y1rP1 = y1r0 + srcW;
    const uint16_t *y1rM2 = useBilinear ? y1rM1 : (y1rM1 - srcW);
    const uint16_t *y1rP2 = useBilinear ? y1rP1 : (y1rP1 + srcW);
    const uint32_t rowPhase0 = sm8750BayerPhase(job->effBayer, sy0, 0u);
    const uint32_t rowPhase1 = sm8750BayerPhase(job->effBayer, sy1, 0u);

    uint64_t xPos = baseX;
    if (job->is420v) {
      uint8_t *yRow0 = job->plane0 + (size_t)oy0 * job->stride0;
      uint8_t *yRow1 = job->plane0 + (size_t)oy1 * job->stride0;
      uint8_t *uvRow = job->plane1 + (size_t)by * job->stride1;

      for (uint32_t bx = 0; bx < dstW / 2u; ++bx) {
        const uint32_t ox0 = bx * 2u;
        const uint32_t ox1 = ox0 + 1u;
        uint32_t sx0, sx1;
        if (useSxTab) {
          sx0 = sxStack[ox0];
          sx1 = sxStack[ox1];
        } else {
          sx0 = (uint32_t)(xPos >> 20); xPos += stepX;
          sx1 = (uint32_t)(xPos >> 20); xPos += stepX;
          if (sx0 < minS) sx0 = minS; else if (sx0 > maxSx) sx0 = maxSx;
          if (sx1 < minS) sx1 = minS; else if (sx1 > maxSx) sx1 = maxSx;
        }

        uint32_t lr[4], lg[4], lb[4];
        if (useBilinear) {
          erhaiIspSampleRgbBilinearRow(y0rM1, y0r0, y0rP1, sx0, rowPhase0, &lr[0], &lg[0], &lb[0]);
          erhaiIspSampleRgbBilinearRow(y0rM1, y0r0, y0rP1, sx1, rowPhase0, &lr[1], &lg[1], &lb[1]);
          erhaiIspSampleRgbBilinearRow(y1rM1, y1r0, y1rP1, sx0, rowPhase1, &lr[2], &lg[2], &lb[2]);
          erhaiIspSampleRgbBilinearRow(y1rM1, y1r0, y1rP1, sx1, rowPhase1, &lr[3], &lg[3], &lb[3]);
        } else {
          erhaiIspSampleRgbRow(y0rM2, y0rM1, y0r0, y0rP1, y0rP2, sx0, rowPhase0, &lr[0], &lg[0], &lb[0]);
          erhaiIspSampleRgbRow(y0rM2, y0rM1, y0r0, y0rP1, y0rP2, sx1, rowPhase0, &lr[1], &lg[1], &lb[1]);
          erhaiIspSampleRgbRow(y1rM2, y1rM1, y1r0, y1rP1, y1rP2, sx0, rowPhase1, &lr[2], &lg[2], &lb[2]);
          erhaiIspSampleRgbRow(y1rM2, y1rM1, y1r0, y1rP1, y1rP2, sx1, rowPhase1, &lr[3], &lg[3], &lb[3]);
        }

        uint8_t r8[4], g8[4], b8[4];
#if defined(__aarch64__)
        erhaiIspShade4Pixels(lr, lg, lb, mulR, mulG, mulB, clipLo, clipT, &ccm, lut, r8, g8, b8);
#else
        for (unsigned k = 0; k < 4u; ++k)
          erhaiIspShadePixelCcmFull(lr[k], lg[k], lb[k], mulR, mulG, mulB, full, &ccm, lut, &r8[k], &g8[k], &b8[k]);
#endif
        yRow0[ox0] = erhaiIspClampU8(((47 * (int32_t)r8[0] + 157 * (int32_t)g8[0] + 16 * (int32_t)b8[0] + 128) >> 8) + 16, 16, 235);
        yRow0[ox1] = erhaiIspClampU8(((47 * (int32_t)r8[1] + 157 * (int32_t)g8[1] + 16 * (int32_t)b8[1] + 128) >> 8) + 16, 16, 235);
        yRow1[ox0] = erhaiIspClampU8(((47 * (int32_t)r8[2] + 157 * (int32_t)g8[2] + 16 * (int32_t)b8[2] + 128) >> 8) + 16, 16, 235);
        yRow1[ox1] = erhaiIspClampU8(((47 * (int32_t)r8[3] + 157 * (int32_t)g8[3] + 16 * (int32_t)b8[3] + 128) >> 8) + 16, 16, 235);

        const int32_t ra = (int32_t)(((uint32_t)r8[0] + r8[1] + r8[2] + r8[3] + 2u) >> 2);
        const int32_t ga = (int32_t)(((uint32_t)g8[0] + g8[1] + g8[2] + g8[3] + 2u) >> 2);
        const int32_t ba = (int32_t)(((uint32_t)b8[0] + b8[1] + b8[2] + b8[3] + 2u) >> 2);
        const int32_t cb = ((-26 * ra - 86 * ga + 112 * ba + 128) >> 8) + 128;
        const int32_t cr = ((112 * ra - 102 * ga - 10 * ba + 128) >> 8) + 128;
        uvRow[ox0] = erhaiIspClampU8(cb, 16, 240);
        uvRow[ox1] = erhaiIspClampU8(cr, 16, 240);
      }
    } else {
      uint8_t *row0 = job->plane0 + (size_t)oy0 * job->stride0;
      uint8_t *row1 = job->plane0 + (size_t)oy1 * job->stride0;
      for (uint32_t bx = 0; bx < dstW / 2u; ++bx) {
        const uint32_t ox0 = bx * 2u;
        const uint32_t ox1 = ox0 + 1u;
        uint32_t sx0, sx1;
        if (useSxTab) {
          sx0 = sxStack[ox0];
          sx1 = sxStack[ox1];
        } else {
          sx0 = (uint32_t)(xPos >> 20); xPos += stepX;
          sx1 = (uint32_t)(xPos >> 20); xPos += stepX;
          if (sx0 < minS) sx0 = minS; else if (sx0 > maxSx) sx0 = maxSx;
          if (sx1 < minS) sx1 = minS; else if (sx1 > maxSx) sx1 = maxSx;
        }
        uint32_t lr[4], lg[4], lb[4];
        if (useBilinear) {
          erhaiIspSampleRgbBilinear(job->lin, job->srcW, sx0, sy0, job->effBayer, &lr[0], &lg[0], &lb[0]);
          erhaiIspSampleRgbBilinear(job->lin, job->srcW, sx1, sy0, job->effBayer, &lr[1], &lg[1], &lb[1]);
          erhaiIspSampleRgbBilinear(job->lin, job->srcW, sx0, sy1, job->effBayer, &lr[2], &lg[2], &lb[2]);
          erhaiIspSampleRgbBilinear(job->lin, job->srcW, sx1, sy1, job->effBayer, &lr[3], &lg[3], &lb[3]);
        } else {
          erhaiIspSampleRgb(job->lin, job->srcW, sx0, sy0, job->effBayer, &lr[0], &lg[0], &lb[0]);
          erhaiIspSampleRgb(job->lin, job->srcW, sx1, sy0, job->effBayer, &lr[1], &lg[1], &lb[1]);
          erhaiIspSampleRgb(job->lin, job->srcW, sx0, sy1, job->effBayer, &lr[2], &lg[2], &lb[2]);
          erhaiIspSampleRgb(job->lin, job->srcW, sx1, sy1, job->effBayer, &lr[3], &lg[3], &lb[3]);
        }
        uint8_t r8[4], g8[4], b8[4];
#if defined(__aarch64__)
        erhaiIspShade4Pixels(lr, lg, lb, mulR, mulG, mulB, clipLo, clipT, &ccm, lut, r8, g8, b8);
#else
        for (unsigned k = 0; k < 4u; ++k)
          erhaiIspShadePixelCcmFull(lr[k], lg[k], lb[k], mulR, mulG, mulB, full, &ccm, lut, &r8[k], &g8[k], &b8[k]);
#endif
        uint8_t *dsts[4] = {row0 + ox0 * 4u, row0 + ox1 * 4u, row1 + ox0 * 4u, row1 + ox1 * 4u};
        for (unsigned k = 0; k < 4u; ++k) {
          dsts[k][0] = b8[k];
          dsts[k][1] = g8[k];
          dsts[k][2] = r8[k];
          dsts[k][3] = 255u;
        }
      }
    }
  }
}

#ifdef __APPLE__
static inline void erhaiIspRenderStrip(void *ctx, size_t idx)
{
  const ErhaiIspRenderJob *job = (const ErhaiIspRenderJob *)ctx;
  const uint32_t totalBlocks = job->dstH / 2u;
  const uint32_t by0 = (uint32_t)((uint64_t)idx * totalBlocks / job->strips);
  const uint32_t by1 = (uint32_t)((uint64_t)(idx + 1u) * totalBlocks / job->strips);
  erhaiIspRenderBlocks(job, by0, by1);
}
#endif

// ----------------------------------------------------------------------------- 2D + 3D Denoise (420v)

typedef struct {
  const uint8_t *tmpY;
  const uint8_t *tmpUV;
  uint8_t *prevY;
  uint8_t *prevUV;
  uint8_t *dstY;
  uint8_t *dstUV;
  size_t strideY;
  size_t strideUV;
  uint32_t dstW;
  uint32_t dstH;
  int32_t ySpatialThresh;
  int32_t uvSpatialThresh;
  int32_t uvLumaGate;
  int32_t blkThresh;     // coherent 2x2 sum shift cutoff (tight -> zero ghosting)
  int32_t blkKnee;       // coherent 2x2 noise deadzone
  int32_t sadThresh;     // 2x2 SAD cutoff
  int32_t pixThresh;     // single-pixel luma hard cutoff
  int32_t uvTempThresh;  // chroma temporal diff cutoff
  int32_t yMaxAlpha;     // conservative <= 128 (0.50) -> fast decay, zero smear
  int32_t uvMaxAlpha;    // conservative <= 144 (0.56)
  int32_t yBlkSlope;     // Q8: (yMaxAlpha << 8) / (blkThresh - blkKnee)
  int32_t uvBlkSlope;    // Q8: (uvMaxAlpha << 8) / (blkThresh - blkKnee)
  int prevValid;
  uint32_t strips;
} ErhaiIspDenoiseJob;

static inline int32_t erhaiIspAbsI32(int32_t v)
{
  return v < 0 ? -v : v;
}

// Branchless 13-tap 5x5 diamond edge-preserving Sigma luma filter (hits independent Bayer quads
// at distance 2 for clean single-frame denoise with zero temporal ghosting and crisp edges).
static inline int32_t erhaiIspSigmaY5(const uint8_t *srcM2, const uint8_t *srcM1, const uint8_t *src,
                                      const uint8_t *srcP1, const uint8_t *srcP2,
                                      uint32_t x, int32_t thresh, const uint16_t recip[21])
{
  const int32_t c = src[x];
  int32_t sum = c * 4;
  int32_t wSum = 4;
  int32_t n, m;
  n = src[x - 1u];   m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? (n << 1) : 0; wSum += (m << 1);
  n = src[x + 1u];   m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? (n << 1) : 0; wSum += (m << 1);
  n = srcM1[x];      m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? (n << 1) : 0; wSum += (m << 1);
  n = srcP1[x];      m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? (n << 1) : 0; wSum += (m << 1);
  n = srcM1[x - 1u]; m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
  n = srcM1[x + 1u]; m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
  n = srcP1[x - 1u]; m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
  n = srcP1[x + 1u]; m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
  n = src[x - 2u];   m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
  n = src[x + 2u];   m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
  n = srcM2[x];      m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
  n = srcP2[x];      m = (erhaiIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
  return (sum * (int32_t)recip[wSum] + 16384) >> 15;
}

#if defined(__aarch64__)
// 16-pixel-wide bit-exact ARM NEON 13-tap 5x5 diamond Sigma luma filter.
static inline void erhaiIspSigmaY5RowNeon(const uint8_t *srcM2, const uint8_t *srcM1,
                                          const uint8_t *src, const uint8_t *srcP1,
                                          const uint8_t *srcP2, uint32_t w, int32_t thresh,
                                          const uint16_t recip[21], uint8_t *outRow)
{
  const uint8x16_t vThresh = vdupq_n_u8((uint8_t)(thresh < 0 ? 0 : (thresh > 255 ? 255 : thresh)));
  const uint8x16_t vOne = vdupq_n_u8(1u);
  const uint8x16_t vTwo = vdupq_n_u8(2u);
  const uint32x4_t vHalf = vdupq_n_u32(16384u);

  // Split kRecipQ15[0..20] into low/high byte 32-byte LUTs for branchless vqtbl2q_u8 lookup.
  static const uint8_t kRecipLo[32] = {
      0x00, 0x00, 0x00, 0xab, 0x00, 0x9a, 0x55, 0x49, 0x00, 0x39, 0xcd,
      0xa3, 0xab, 0xd9, 0x25, 0x89, 0x00, 0x88, 0x1c, 0xbd, 0x66,
      0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  static const uint8_t kRecipHi[32] = {
      0x00, 0x80, 0x40, 0x2a, 0x20, 0x19, 0x15, 0x12, 0x10, 0x0e, 0x0c,
      0x0b, 0x0a, 0x09, 0x09, 0x08, 0x08, 0x07, 0x07, 0x06, 0x06,
      0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  const uint8x16x2_t vRecLo = {{vld1q_u8(kRecipLo), vld1q_u8(kRecipLo + 16)}};
  const uint8x16x2_t vRecHi = {{vld1q_u8(kRecipHi), vld1q_u8(kRecipHi + 16)}};

  outRow[0] = src[0];
  outRow[1] = src[1];
  uint32_t x = 2u;
  for (; x + 18u <= w; x += 16u) {
    const uint8x16_t c = vld1q_u8(src + x);
    uint16x8_t sumLo = vshll_n_u8(vget_low_u8(c), 2);
    uint16x8_t sumHi = vshll_n_u8(vget_high_u8(c), 2);
    uint8x16_t wSum = vdupq_n_u8(4u);

#define ERHAI_ACC_W2(ptr)                                                     \
  do {                                                                        \
    const uint8x16_t n = vld1q_u8(ptr);                                       \
    const uint8x16_t m = vcleq_u8(vabdq_u8(n, c), vThresh);                   \
    const uint8x16_t nv = vandq_u8(n, m);                                     \
    sumLo = vaddq_u16(sumLo, vshll_n_u8(vget_low_u8(nv), 1));                 \
    sumHi = vaddq_u16(sumHi, vshll_n_u8(vget_high_u8(nv), 1));                \
    wSum = vaddq_u8(wSum, vandq_u8(m, vTwo));                                 \
  } while (0)

#define ERHAI_ACC_W1(ptr)                                                     \
  do {                                                                        \
    const uint8x16_t n = vld1q_u8(ptr);                                       \
    const uint8x16_t m = vcleq_u8(vabdq_u8(n, c), vThresh);                   \
    const uint8x16_t nv = vandq_u8(n, m);                                     \
    sumLo = vaddw_u8(sumLo, vget_low_u8(nv));                                 \
    sumHi = vaddw_u8(sumHi, vget_high_u8(nv));                                \
    wSum = vaddq_u8(wSum, vandq_u8(m, vOne));                                 \
  } while (0)

    ERHAI_ACC_W2(src + x - 1u);
    ERHAI_ACC_W2(src + x + 1u);
    ERHAI_ACC_W2(srcM1 + x);
    ERHAI_ACC_W2(srcP1 + x);
    ERHAI_ACC_W1(srcM1 + x - 1u);
    ERHAI_ACC_W1(srcM1 + x + 1u);
    ERHAI_ACC_W1(srcP1 + x - 1u);
    ERHAI_ACC_W1(srcP1 + x + 1u);
    ERHAI_ACC_W1(src + x - 2u);
    ERHAI_ACC_W1(src + x + 2u);
    ERHAI_ACC_W1(srcM2 + x);
    ERHAI_ACC_W1(srcP2 + x);
#undef ERHAI_ACC_W2
#undef ERHAI_ACC_W1

    const uint8x16_t rLo8 = vqtbl2q_u8(vRecLo, wSum);
    const uint8x16_t rHi8 = vqtbl2q_u8(vRecHi, wSum);
    const uint16x8_t invLo = vorrq_u16(vmovl_u8(vget_low_u8(rLo8)), vshll_n_u8(vget_low_u8(rHi8), 8));
    const uint16x8_t invHi = vorrq_u16(vmovl_u8(vget_high_u8(rLo8)), vshll_n_u8(vget_high_u8(rHi8), 8));

    const uint32x4_t p0 = vshrq_n_u32(vmlal_u16(vHalf, vget_low_u16(sumLo), vget_low_u16(invLo)), 15);
    const uint32x4_t p1 = vshrq_n_u32(vmlal_u16(vHalf, vget_high_u16(sumLo), vget_high_u16(invLo)), 15);
    const uint32x4_t p2 = vshrq_n_u32(vmlal_u16(vHalf, vget_low_u16(sumHi), vget_low_u16(invHi)), 15);
    const uint32x4_t p3 = vshrq_n_u32(vmlal_u16(vHalf, vget_high_u16(sumHi), vget_high_u16(invHi)), 15);

    const uint16x8_t qLo = vcombine_u16(vmovn_u32(p0), vmovn_u32(p1));
    const uint16x8_t qHi = vcombine_u16(vmovn_u32(p2), vmovn_u32(p3));
    vst1q_u8(outRow + x, vcombine_u8(vmovn_u16(qLo), vmovn_u16(qHi)));
  }
  for (; x + 2u < w; ++x)
    outRow[x] = (uint8_t)erhaiIspSigmaY5(srcM2, srcM1, src, srcP1, srcP2, x, thresh, recip);
  for (; x < w; ++x)
    outRow[x] = src[x];
}

// 8-pair-wide (16-byte) bit-exact ARM NEON 13-tap 5x5 diamond luma-gated UV spatial filter.
static inline void erhaiIspSigmaUv5RowNeon(const uint8_t *uvM2, const uint8_t *uvM1,
                                           const uint8_t *uv0, const uint8_t *uvP1,
                                           const uint8_t *uvP2,
                                           const uint8_t *yM2, const uint8_t *yM1,
                                           const uint8_t *y0, const uint8_t *yP1,
                                           const uint8_t *yP2,
                                           uint32_t uvW, int32_t uvSpT, int32_t uvYG,
                                           const uint16_t recip[21], uint8_t *outUv)
{
  const uint8x16_t vUvT = vdupq_n_u8((uint8_t)(uvSpT < 0 ? 0 : (uvSpT > 255 ? 255 : uvSpT)));
  const uint8x16_t vYgT = vdupq_n_u8((uint8_t)(uvYG < 0 ? 0 : (uvYG > 255 ? 255 : uvYG)));
  const uint8x16_t vOne = vdupq_n_u8(1u);
  const uint8x16_t vTwo = vdupq_n_u8(2u);
  const uint32x4_t vHalf = vdupq_n_u32(16384u);
  static const uint8_t kRecipLo[32] = {
      0x00, 0x00, 0x00, 0xab, 0x00, 0x9a, 0x55, 0x49, 0x00, 0x39, 0xcd,
      0xa3, 0xab, 0xd9, 0x25, 0x89, 0x00, 0x88, 0x1c, 0xbd, 0x66,
      0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  static const uint8_t kRecipHi[32] = {
      0x00, 0x80, 0x40, 0x2a, 0x20, 0x19, 0x15, 0x12, 0x10, 0x0e, 0x0c,
      0x0b, 0x0a, 0x09, 0x09, 0x08, 0x08, 0x07, 0x07, 0x06, 0x06,
      0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  const uint8x16x2_t vRecLo = {{vld1q_u8(kRecipLo), vld1q_u8(kRecipLo + 16)}};
  const uint8x16x2_t vRecHi = {{vld1q_u8(kRecipHi), vld1q_u8(kRecipHi + 16)}};

  outUv[0] = uv0[0]; outUv[1] = uv0[1];
  outUv[2] = uv0[2]; outUv[3] = uv0[3];
  uint32_t bx = 2u;
  for (; bx + 18u <= uvW; bx += 16u) {
    const uint32_t ox = bx * 2u;
    const uint8x16x2_t cUv = vld2q_u8(uv0 + ox);
    const uint8x16_t cCb = cUv.val[0];
    const uint8x16_t cCr = cUv.val[1];
    const uint8x16_t yc = vld2q_u8(y0 + ox).val[0];

    uint16x8_t cbLo = vshll_n_u8(vget_low_u8(cCb), 2), cbHi = vshll_n_u8(vget_high_u8(cCb), 2);
    uint16x8_t crLo = vshll_n_u8(vget_low_u8(cCr), 2), crHi = vshll_n_u8(vget_high_u8(cCr), 2);
    uint8x16_t wSum = vdupq_n_u8(4u);

#define ERHAI_UV_ACC(uPtr, yPtr, isW2)                                        \
  do {                                                                        \
    const uint8x16x2_t nUv = vld2q_u8(uPtr);                                  \
    const uint8x16_t ny = vld2q_u8(yPtr).val[0];                              \
    const uint8x16_t m = vandq_u8(                                            \
        vandq_u8(vcleq_u8(vabdq_u8(nUv.val[0], cCb), vUvT),                   \
                 vcleq_u8(vabdq_u8(nUv.val[1], cCr), vUvT)),                  \
        vcleq_u8(vabdq_u8(ny, yc), vYgT));                                    \
    const uint8x16_t cbv = vandq_u8(nUv.val[0], m);                           \
    const uint8x16_t crv = vandq_u8(nUv.val[1], m);                           \
    if (isW2) {                                                               \
      cbLo = vaddq_u16(cbLo, vshll_n_u8(vget_low_u8(cbv), 1));                \
      cbHi = vaddq_u16(cbHi, vshll_n_u8(vget_high_u8(cbv), 1));               \
      crLo = vaddq_u16(crLo, vshll_n_u8(vget_low_u8(crv), 1));                \
      crHi = vaddq_u16(crHi, vshll_n_u8(vget_high_u8(crv), 1));               \
      wSum = vaddq_u8(wSum, vandq_u8(m, vTwo));                               \
    } else {                                                                  \
      cbLo = vaddw_u8(cbLo, vget_low_u8(cbv));                                \
      cbHi = vaddw_u8(cbHi, vget_high_u8(cbv));                               \
      crLo = vaddw_u8(crLo, vget_low_u8(crv));                                \
      crHi = vaddw_u8(crHi, vget_high_u8(crv));                               \
      wSum = vaddq_u8(wSum, vandq_u8(m, vOne));                               \
    }                                                                         \
  } while (0)

    ERHAI_UV_ACC(uv0 + ox - 2u,  y0 + ox - 2u,  1);
    ERHAI_UV_ACC(uv0 + ox + 2u,  y0 + ox + 2u,  1);
    ERHAI_UV_ACC(uvM1 + ox,      yM1 + ox,      1);
    ERHAI_UV_ACC(uvP1 + ox,      yP1 + ox,      1);
    ERHAI_UV_ACC(uvM1 + ox - 2u, yM1 + ox - 2u, 0);
    ERHAI_UV_ACC(uvM1 + ox + 2u, yM1 + ox + 2u, 0);
    ERHAI_UV_ACC(uvP1 + ox - 2u, yP1 + ox - 2u, 0);
    ERHAI_UV_ACC(uvP1 + ox + 2u, yP1 + ox + 2u, 0);
    ERHAI_UV_ACC(uv0 + ox - 4u,  y0 + ox - 4u,  0);
    ERHAI_UV_ACC(uv0 + ox + 4u,  y0 + ox + 4u,  0);
    ERHAI_UV_ACC(uvM2 + ox,      yM2 + ox,      0);
    ERHAI_UV_ACC(uvP2 + ox,      yP2 + ox,      0);
#undef ERHAI_UV_ACC

    const uint8x16_t rLo8 = vqtbl2q_u8(vRecLo, wSum);
    const uint8x16_t rHi8 = vqtbl2q_u8(vRecHi, wSum);
    const uint16x8_t invLo = vorrq_u16(vmovl_u8(vget_low_u8(rLo8)), vshll_n_u8(vget_low_u8(rHi8), 8));
    const uint16x8_t invHi = vorrq_u16(vmovl_u8(vget_high_u8(rLo8)), vshll_n_u8(vget_high_u8(rHi8), 8));

    const uint8x16_t outCb = vcombine_u8(
        vmovn_u16(vcombine_u16(vmovn_u32(vshrq_n_u32(vmlal_u16(vHalf, vget_low_u16(cbLo), vget_low_u16(invLo)), 15)),
                               vmovn_u32(vshrq_n_u32(vmlal_u16(vHalf, vget_high_u16(cbLo), vget_high_u16(invLo)), 15)))),
        vmovn_u16(vcombine_u16(vmovn_u32(vshrq_n_u32(vmlal_u16(vHalf, vget_low_u16(cbHi), vget_low_u16(invHi)), 15)),
                               vmovn_u32(vshrq_n_u32(vmlal_u16(vHalf, vget_high_u16(cbHi), vget_high_u16(invHi)), 15)))));
    const uint8x16_t outCr = vcombine_u8(
        vmovn_u16(vcombine_u16(vmovn_u32(vshrq_n_u32(vmlal_u16(vHalf, vget_low_u16(crLo), vget_low_u16(invLo)), 15)),
                               vmovn_u32(vshrq_n_u32(vmlal_u16(vHalf, vget_high_u16(crLo), vget_high_u16(invLo)), 15)))),
        vmovn_u16(vcombine_u16(vmovn_u32(vshrq_n_u32(vmlal_u16(vHalf, vget_low_u16(crHi), vget_low_u16(invHi)), 15)),
                               vmovn_u32(vshrq_n_u32(vmlal_u16(vHalf, vget_high_u16(crHi), vget_high_u16(invHi)), 15)))));
    const uint8x16x2_t res = {{outCb, outCr}};
    vst2q_u8(outUv + ox, res);
  }
  for (; bx < uvW; ++bx) {
    const uint32_t ox0 = bx * 2u, ox1 = ox0 + 1u;
    if (bx >= 2u && bx + 2u < uvW) {
      const int32_t cCb = uv0[ox0], cCr = uv0[ox1], yc = y0[ox0];
      int32_t sumCb = cCb * 4, sumCr = cCr * 4, wSum = 4;
      const uint8_t *uPtrs[12] = {
          uv0 + ox0 - 2u,  uv0 + ox0 + 2u,  uvM1 + ox0,      uvP1 + ox0,
          uvM1 + ox0 - 2u, uvM1 + ox0 + 2u, uvP1 + ox0 - 2u, uvP1 + ox0 + 2u,
          uv0 + ox0 - 4u,  uv0 + ox0 + 4u,  uvM2 + ox0,      uvP2 + ox0};
      const uint8_t yVals[12] = {
          y0[ox0 - 2u],  y0[ox0 + 2u],  yM1[ox0],      yP1[ox0],
          yM1[ox0 - 2u], yM1[ox0 + 2u], yP1[ox0 - 2u], yP1[ox0 + 2u],
          y0[ox0 - 4u],  y0[ox0 + 4u],  yM2[ox0],      yP2[ox0]};
      static const int32_t kDW[12] = {2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1};
      for (int i = 0; i < 12; ++i) {
        const int32_t nCb = uPtrs[i][0], nCr = uPtrs[i][1];
        const int32_t ok = (int32_t)(erhaiIspAbsI32(nCb - cCb) <= uvSpT) &
                           (int32_t)(erhaiIspAbsI32(nCr - cCr) <= uvSpT) &
                           (int32_t)(erhaiIspAbsI32((int32_t)yVals[i] - yc) <= uvYG);
        const int32_t wt = ok ? kDW[i] : 0;
        sumCb += nCb * wt; sumCr += nCr * wt; wSum += wt;
      }
      const int32_t inv = (int32_t)recip[wSum];
      outUv[ox0] = (uint8_t)((sumCb * inv + 16384) >> 15);
      outUv[ox1] = (uint8_t)((sumCr * inv + 16384) >> 15);
    } else {
      outUv[ox0] = uv0[ox0];
      outUv[ox1] = uv0[ox1];
    }
  }
}
#endif

static inline void erhaiIspDenoiseBlocks(const ErhaiIspDenoiseJob *job, uint32_t by0, uint32_t by1)
{
  // Q15 reciprocals for 13-tap 5x5 diamond weight sums in [1..20].
  static const uint16_t kRecipQ15[21] = {
      0,    32768, 16384, 10923, 8192, 6554, 5461, 4681, 4096, 3641, 3277,
      2979, 2731,  2521,  2341,  2185, 2048, 1928, 1820, 1725, 1638,
  };
  const uint32_t w = job->dstW;
  const uint32_t h = job->dstH;
  const uint32_t uvW = w / 2u;
  const uint32_t uvH = h / 2u;
  const int32_t ySpT = job->ySpatialThresh;
  const int32_t uvSpT = job->uvSpatialThresh;
  const int32_t uvYG = job->uvLumaGate;
  const int32_t blkT = job->blkThresh;
  const int32_t blkK = job->blkKnee;
  const int32_t sadT = job->sadThresh;
  const int32_t pixT = job->pixThresh;
  const int32_t uvTmT = job->uvTempThresh;
  const int32_t yMaxA = job->yMaxAlpha;
  const int32_t uvMaxA = job->uvMaxAlpha;
  const int32_t ySlope = job->yBlkSlope;
  const int32_t uvSlope = job->uvBlkSlope;
  const int prevValid = job->prevValid;
#if defined(__aarch64__)
  uint8_t yRowBuf0[4096], yRowBuf1[4096], uvRowBuf[4096];
  const int useNeonRow = (w <= 4096u && w >= 20u);
#endif

  for (uint32_t by = by0; by < by1; ++by) {
    const uint32_t oy0 = by * 2u;
    const uint32_t oy1 = oy0 + 1u;
    const uint8_t *s0 = job->tmpY + (size_t)oy0 * w;
    const uint8_t *s1 = s0 + w;
    const uint8_t *s0M1 = (oy0 > 0u) ? (s0 - w) : s0;
    const uint8_t *s0M2 = (oy0 > 1u) ? (s0 - (size_t)2u * w) : s0M1;
    const uint8_t *s1P1 = (oy1 + 1u < h) ? (s1 + w) : s1;
    const uint8_t *s1P2 = (oy1 + 2u < h) ? (s1 + (size_t)2u * w) : s1P1;
    uint8_t *pY0 = job->prevY + (size_t)oy0 * w;
    uint8_t *pY1 = pY0 + w;
    uint8_t *dY0 = job->dstY + (size_t)oy0 * job->strideY;
    uint8_t *dY1 = job->dstY + (size_t)oy1 * job->strideY;

    const uint8_t *uv0 = job->tmpUV + (size_t)by * w;
    const uint8_t *uvM1 = (by > 0u) ? (uv0 - w) : uv0;
    const uint8_t *uvP1 = (by + 1u < uvH) ? (uv0 + w) : uv0;
    const uint8_t *uvM2 = (by > 1u) ? (uv0 - (size_t)2u * w) : uvM1;
    const uint8_t *uvP2 = (by + 2u < uvH) ? (uv0 + (size_t)2u * w) : uvP1;
    const uint8_t *yM1 = (by > 0u) ? (s0 - (size_t)2u * w) : s0;
    const uint8_t *yP1 = (by + 1u < uvH) ? (s0 + (size_t)2u * w) : s0;
    const uint8_t *yM2 = (by > 1u) ? (s0 - (size_t)4u * w) : yM1;
    const uint8_t *yP2 = (by + 2u < uvH) ? (s0 + (size_t)4u * w) : yP1;
    uint8_t *prevUv = job->prevUV + (size_t)by * w;
    uint8_t *dstUv = job->dstUV + (size_t)by * job->strideUV;

    const int innerY0 = (oy0 >= 2u && oy0 + 2u < h);
    const int innerY1 = (oy1 >= 2u && oy1 + 2u < h);
    const int innerUvY = (by >= 2u && by + 2u < uvH);

#if defined(__aarch64__)
    if (useNeonRow) {
      const uint8_t *y2d0 = s0;
      const uint8_t *y2d1 = s1;
      const uint8_t *uv2d = uv0;
      if (innerY0) {
        erhaiIspSigmaY5RowNeon(s0M2, s0M1, s0, s1, s1P1, w, ySpT, kRecipQ15, yRowBuf0);
        y2d0 = yRowBuf0;
      }
      if (innerY1) {
        erhaiIspSigmaY5RowNeon(s0M1, s0, s1, s1P1, s1P2, w, ySpT, kRecipQ15, yRowBuf1);
        y2d1 = yRowBuf1;
      }
      if (innerUvY) {
        erhaiIspSigmaUv5RowNeon(uvM2, uvM1, uv0, uvP1, uvP2, yM2, yM1, s0, yP1, yP2,
                                uvW, uvSpT, uvYG, kRecipQ15, uvRowBuf);
        uv2d = uvRowBuf;
      }

      if (!prevValid) {
        const uint8x16_t vYMin = vdupq_n_u8(16u), vYMax = vdupq_n_u8(235u);
        const uint8x16_t vUvMin = vdupq_n_u8(16u), vUvMax = vdupq_n_u8(240u);
        uint32_t x = 0u;
        for (; x + 16u <= w; x += 16u) {
          const uint8x16_t c0 = vminq_u8(vmaxq_u8(vld1q_u8(y2d0 + x), vYMin), vYMax);
          const uint8x16_t c1 = vminq_u8(vmaxq_u8(vld1q_u8(y2d1 + x), vYMin), vYMax);
          const uint8x16_t cu = vminq_u8(vmaxq_u8(vld1q_u8(uv2d + x), vUvMin), vUvMax);
          vst1q_u8(pY0 + x, c0); vst1q_u8(dY0 + x, c0);
          vst1q_u8(pY1 + x, c1); vst1q_u8(dY1 + x, c1);
          vst1q_u8(prevUv + x, cu); vst1q_u8(dstUv + x, cu);
        }
        for (; x < w; ++x) {
          const uint8_t c0 = erhaiIspClampU8(y2d0[x], 16, 235);
          const uint8_t c1 = erhaiIspClampU8(y2d1[x], 16, 235);
          const uint8_t cu = erhaiIspClampU8(uv2d[x], 16, 240);
          pY0[x] = c0; dY0[x] = c0;
          pY1[x] = c1; dY1[x] = c1;
          prevUv[x] = cu; dstUv[x] = cu;
        }
        continue;
      }

      for (uint32_t bx = 0; bx < uvW; ++bx) {
        const uint32_t ox0 = bx * 2u;
        const uint32_t ox1 = ox0 + 1u;
        const int32_t y00 = y2d0[ox0], y01 = y2d0[ox1];
        const int32_t y10 = y2d1[ox0], y11 = y2d1[ox1];
        const int32_t cb2d = uv2d[ox0], cr2d = uv2d[ox1];
        int32_t out00 = y00, out01 = y01, out10 = y10, out11 = y11;
        int32_t cbOut = cb2d, crOut = cr2d;
        const int32_t q00 = pY0[ox0], q01 = pY0[ox1], q10 = pY1[ox0], q11 = pY1[ox1];
        const int32_t d00 = erhaiIspAbsI32(y00 - q00);
        const int32_t d01 = erhaiIspAbsI32(y01 - q01);
        const int32_t d10 = erhaiIspAbsI32(y10 - q10);
        const int32_t d11 = erhaiIspAbsI32(y11 - q11);
        const int32_t sad = d00 + d01 + d10 + d11;
        const int32_t sumDiff = erhaiIspAbsI32((y00 + y01 + y10 + y11) - (q00 + q01 + q10 + q11));
        if (sumDiff < blkT && sad < sadT) {
          const int32_t aY = (sumDiff <= blkK) ? yMaxA : (((blkT - sumDiff) * ySlope) >> 8);
          if (d00 < pixT) out00 = ((256 - aY) * y00 + aY * q00 + 128) >> 8;
          if (d01 < pixT) out01 = ((256 - aY) * y01 + aY * q01 + 128) >> 8;
          if (d10 < pixT) out10 = ((256 - aY) * y10 + aY * q10 + 128) >> 8;
          if (d11 < pixT) out11 = ((256 - aY) * y11 + aY * q11 + 128) >> 8;

          const int32_t pCb = prevUv[ox0];
          const int32_t pCr = prevUv[ox1];
          const int32_t dCb = erhaiIspAbsI32(cb2d - pCb);
          const int32_t dCr = erhaiIspAbsI32(cr2d - pCr);
          const int32_t dC = dCb > dCr ? dCb : dCr;
          if (dC < uvTmT) {
            const int32_t aU = (sumDiff <= blkK) ? uvMaxA : (((blkT - sumDiff) * uvSlope) >> 8);
            cbOut = ((256 - aU) * cb2d + aU * pCb + 128) >> 8;
            crOut = ((256 - aU) * cr2d + aU * pCr + 128) >> 8;
          }
        }
        const uint8_t c00 = erhaiIspClampU8(out00, 16, 235);
        const uint8_t c01 = erhaiIspClampU8(out01, 16, 235);
        const uint8_t c10 = erhaiIspClampU8(out10, 16, 235);
        const uint8_t c11 = erhaiIspClampU8(out11, 16, 235);
        pY0[ox0] = c00; pY0[ox1] = c01; pY1[ox0] = c10; pY1[ox1] = c11;
        dY0[ox0] = c00; dY0[ox1] = c01; dY1[ox0] = c10; dY1[ox1] = c11;
        const uint8_t cbClamped = erhaiIspClampU8(cbOut, 16, 240);
        const uint8_t crClamped = erhaiIspClampU8(crOut, 16, 240);
        prevUv[ox0] = cbClamped; prevUv[ox1] = crClamped;
        dstUv[ox0] = cbClamped; dstUv[ox1] = crClamped;
      }
      continue;
    }
#endif

    for (uint32_t bx = 0; bx < uvW; ++bx) {
      const uint32_t ox0 = bx * 2u;
      const uint32_t ox1 = ox0 + 1u;

      // 1) Branchless 13-tap 5x5 diamond 2D spatial Sigma denoise for the 2x2 luma block (zero ghosting).
      const int32_t y00 = (innerY0 && ox0 >= 2u && ox0 + 2u < w)
                              ? erhaiIspSigmaY5(s0M2, s0M1, s0, s1, s1P1, ox0, ySpT, kRecipQ15)
                              : s0[ox0];
      const int32_t y01 = (innerY0 && ox1 >= 2u && ox1 + 2u < w)
                              ? erhaiIspSigmaY5(s0M2, s0M1, s0, s1, s1P1, ox1, ySpT, kRecipQ15)
                              : s0[ox1];
      const int32_t y10 = (innerY1 && ox0 >= 2u && ox0 + 2u < w)
                              ? erhaiIspSigmaY5(s0M1, s0, s1, s1P1, s1P2, ox0, ySpT, kRecipQ15)
                              : s1[ox0];
      const int32_t y11 = (innerY1 && ox1 >= 2u && ox1 + 2u < w)
                              ? erhaiIspSigmaY5(s0M1, s0, s1, s1P1, s1P2, ox1, ySpT, kRecipQ15)
                              : s1[ox1];

      // 2) Branchless 13-tap 5x5 diamond luma-gated spatial denoise on half-res UV (10x10 full-res reach).
      const int32_t cCb = uv0[ox0];
      const int32_t cCr = uv0[ox1];
      const int32_t yc = s0[ox0];
      int32_t cb2d = cCb;
      int32_t cr2d = cCr;
      if (innerUvY && bx >= 2u && bx + 2u < uvW) {
        int32_t sumCb = cCb * 4, sumCr = cCr * 4, wSum = 4;
        // 12 diamond neighbors: 4 axial dist-1 (w=2), 4 diagonal dist-1 (w=1), 4 axial dist-2 (w=1).
        const uint8_t *uPtrs[12] = {
            uv0 + ox0 - 2u,  uv0 + ox0 + 2u,  uvM1 + ox0,      uvP1 + ox0,
            uvM1 + ox0 - 2u, uvM1 + ox0 + 2u, uvP1 + ox0 - 2u, uvP1 + ox0 + 2u,
            uv0 + ox0 - 4u,  uv0 + ox0 + 4u,  uvM2 + ox0,      uvP2 + ox0,
        };
        const uint8_t yVals[12] = {
            s0[ox0 - 2u],  s0[ox0 + 2u],  yM1[ox0],      yP1[ox0],
            yM1[ox0 - 2u], yM1[ox0 + 2u], yP1[ox0 - 2u], yP1[ox0 + 2u],
            s0[ox0 - 4u],  s0[ox0 + 4u],  yM2[ox0],      yP2[ox0],
        };
        static const int32_t kDW[12] = {2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1};
        for (int i = 0; i < 12; ++i) {
          const int32_t nCb = uPtrs[i][0];
          const int32_t nCr = uPtrs[i][1];
          const int32_t ok = (int32_t)(erhaiIspAbsI32(nCb - cCb) <= uvSpT) &
                             (int32_t)(erhaiIspAbsI32(nCr - cCr) <= uvSpT) &
                             (int32_t)(erhaiIspAbsI32((int32_t)yVals[i] - yc) <= uvYG);
          const int32_t wt = ok ? kDW[i] : 0;
          sumCb += nCb * wt;
          sumCr += nCr * wt;
          wSum += wt;
        }
        const int32_t inv = (int32_t)kRecipQ15[wSum];
        cb2d = (sumCb * inv + 16384) >> 15;
        cr2d = (sumCr * inv + 16384) >> 15;
      }

      // 3) Coherent 2x2 block motion detector -> ghost-free temporal 3DNR for Y and UV.
      int32_t out00 = y00, out01 = y01, out10 = y10, out11 = y11;
      int32_t cbOut = cb2d, crOut = cr2d;
      if (prevValid) {
        const int32_t q00 = pY0[ox0], q01 = pY0[ox1], q10 = pY1[ox0], q11 = pY1[ox1];
        const int32_t d00 = erhaiIspAbsI32(y00 - q00);
        const int32_t d01 = erhaiIspAbsI32(y01 - q01);
        const int32_t d10 = erhaiIspAbsI32(y10 - q10);
        const int32_t d11 = erhaiIspAbsI32(y11 - q11);
        const int32_t sad = d00 + d01 + d10 + d11;
        const int32_t sumDiff = erhaiIspAbsI32((y00 + y01 + y10 + y11) - (q00 + q01 + q10 + q11));
        if (sumDiff < blkT && sad < sadT) {
          const int32_t aY = (sumDiff <= blkK) ? yMaxA : (((blkT - sumDiff) * ySlope) >> 8);
          if (d00 < pixT) out00 = ((256 - aY) * y00 + aY * q00 + 128) >> 8;
          if (d01 < pixT) out01 = ((256 - aY) * y01 + aY * q01 + 128) >> 8;
          if (d10 < pixT) out10 = ((256 - aY) * y10 + aY * q10 + 128) >> 8;
          if (d11 < pixT) out11 = ((256 - aY) * y11 + aY * q11 + 128) >> 8;

          const int32_t pCb = prevUv[ox0];
          const int32_t pCr = prevUv[ox1];
          const int32_t dCb = erhaiIspAbsI32(cb2d - pCb);
          const int32_t dCr = erhaiIspAbsI32(cr2d - pCr);
          const int32_t dC = dCb > dCr ? dCb : dCr;
          if (dC < uvTmT) {
            const int32_t aU = (sumDiff <= blkK) ? uvMaxA : (((blkT - sumDiff) * uvSlope) >> 8);
            cbOut = ((256 - aU) * cb2d + aU * pCb + 128) >> 8;
            crOut = ((256 - aU) * cr2d + aU * pCr + 128) >> 8;
          }
        }
      }

      const uint8_t c00 = erhaiIspClampU8(out00, 16, 235);
      const uint8_t c01 = erhaiIspClampU8(out01, 16, 235);
      const uint8_t c10 = erhaiIspClampU8(out10, 16, 235);
      const uint8_t c11 = erhaiIspClampU8(out11, 16, 235);
      pY0[ox0] = c00; pY0[ox1] = c01; pY1[ox0] = c10; pY1[ox1] = c11;
      dY0[ox0] = c00; dY0[ox1] = c01; dY1[ox0] = c10; dY1[ox1] = c11;

      const uint8_t cbClamped = erhaiIspClampU8(cbOut, 16, 240);
      const uint8_t crClamped = erhaiIspClampU8(crOut, 16, 240);
      prevUv[ox0] = cbClamped;
      prevUv[ox1] = crClamped;
      dstUv[ox0] = cbClamped;
      dstUv[ox1] = crClamped;
    }
  }
}

#ifdef __APPLE__
static inline void erhaiIspDenoiseStrip(void *ctx, size_t idx)
{
  const ErhaiIspDenoiseJob *job = (const ErhaiIspDenoiseJob *)ctx;
  const uint32_t totalBlocks = job->dstH / 2u;
  const uint32_t by0 = (uint32_t)((uint64_t)idx * totalBlocks / job->strips);
  const uint32_t by1 = (uint32_t)((uint64_t)(idx + 1u) * totalBlocks / job->strips);
  erhaiIspDenoiseBlocks(job, by0, by1);
}
#endif

// Render a MIPI RAW10 frame into 420v (is420v=1) or 32BGRA (is420v=0) with gain-adaptive
// demosaic, CCM, and optional 2D+3D denoise (when is420v=1 and dn != NULL).
static inline int erhaiIspRenderCore(const uint8_t *raw, size_t rawBytes,
                                     uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                                     uint32_t bayer, uint32_t black, int rotate180,
                                     ErhaiIspCcm baseCcm,
                                     uint16_t *lin, size_t linCount,
                                     ErhaiIspAwbState *awb,
                                     float sensorGain,
                                     ErhaiIspDenoiseBuf *dn,
                                     int is420v,
                                     uint8_t *plane0, size_t stride0,
                                     uint8_t *plane1, size_t stride1,
                                     uint32_t dstW, uint32_t dstH)
{
  if (!raw || !lin || !awb || !plane0 || bayer > 3u || black >= 1023u) return -1;
  if (srcW < 8 || srcH < 8 || (srcW & 3u) || (srcH & 1u)) return -1;
  if (srcStride < (uint64_t)(srcW / 4u) * 5u) return -1;
  if ((uint64_t)srcStride * srcH > rawBytes) return -1;
  if ((uint64_t)srcW * srcH > linCount) return -1;
  if (dstW < 4 || dstH < 4 || (dstW & 1u) || (dstH & 1u)) return -1;
  if (is420v) {
    if (!plane1 || stride0 < dstW || stride1 < dstW) return -1;
  } else {
    if (stride0 < (uint64_t)dstW * 4u) return -1;
  }
  if (!isfinite(sensorGain) || sensorGain < 1.0f) sensorGain = 1.0f;
  if (sensorGain > 64.0f) sensorGain = 64.0f;
  if (awb->initialized && (!isfinite(awb->gainR) || !isfinite(awb->gainB) || !isfinite(awb->digital) ||
                           awb->gainR <= 0.0f || awb->gainB <= 0.0f || awb->digital <= 0.0f ||
                           awb->gainR > 16.0f || awb->gainB > 16.0f || awb->digital > 16.0f)) {
    awb->initialized = 0;
  }

  uint32_t cropX = 0, cropY = 0, cropW = 0, cropH = 0;
  if (erhaiIspCropRect(srcW, srcH, dstW, dstH, &cropX, &cropY, &cropW, &cropH) != 0) return -1;

  const uint32_t strips = 6u;
  ErhaiIspUnpackJob ujob = {raw, lin, srcW, srcH, srcStride, black, rotate180, strips};
#ifdef __APPLE__
  dispatch_apply_f(strips, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &ujob, erhaiIspUnpackStrip);
#else
  erhaiIspUnpackRows(&ujob, 0, srcH);
#endif

  const uint32_t effBayer = rotate180 ? (bayer ^ 3u) : bayer;
  erhaiIspUpdateAwb(lin, srcW, srcH, effBayer, black, sensorGain, awb);

  // Map effective total gain (analogue * digital) into noiseLevel [0..256].
  const float effGain = sensorGain * awb->digital;
  uint32_t noiseLevel = 0u;
  if (effGain > 2.0f) {
    float norm = (effGain - 2.0f) / 12.0f; // ramps smoothly from 2x to 14x
    if (norm > 1.0f) norm = 1.0f;
    noiseLevel = (uint32_t)lrintf(norm * 256.0f);
  }

  const int runDenoise = (is420v && dn != NULL && noiseLevel > 0u && erhaiIspDenoiseEnsure(dn, dstW, dstH) == 0);
  if (dn && !runDenoise) {
    // Keep temporal history invalidated whenever denoise is bypassed or format is BGRA.
    dn->prevValid = 0;
  }

  const float scale = (4095.0f * 1024.0f) / (ERHAI_ISP_LUT_HEADROOM * (float)(1023u - black));
  const uint32_t mulR = erhaiIspClampU32((int32_t)lrintf(awb->gainR * awb->digital * scale), 1u, 1u << 20);
  const uint32_t mulG = erhaiIspClampU32((int32_t)lrintf(awb->digital * scale), 1u, 1u << 20);
  const uint32_t mulB = erhaiIspClampU32((int32_t)lrintf(awb->gainB * awb->digital * scale), 1u, 1u << 20);

  uint8_t *rPlane0 = runDenoise ? dn->tmpY : plane0;
  uint8_t *rPlane1 = runDenoise ? dn->tmpUV : plane1;
  const size_t rStride0 = runDenoise ? (size_t)dstW : stride0;
  const size_t rStride1 = runDenoise ? (size_t)dstW : stride1;

  ErhaiIspRenderJob rjob = {
      lin,    erhaiIspToneLut4096(), rPlane0, rPlane1, rStride0, rStride1,
      srcW,   srcH,                  cropX,   cropY,   cropW,    cropH,
      dstW,   dstH,                  effBayer,
      mulR,   mulG,                  mulB,    erhaiIspAdaptCcm(baseCcm, noiseLevel),
      strips, is420v,                noiseLevel >= 96u ? 1 : 0,
      1023u - black,
  };
#ifdef __APPLE__
  const uint32_t totalBlocks = dstH / 2u;
  const uint32_t rStrips = totalBlocks < strips ? totalBlocks : strips;
  rjob.strips = rStrips;
  dispatch_apply_f(rStrips, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &rjob, erhaiIspRenderStrip);
#else
  erhaiIspRenderBlocks(&rjob, 0, dstH / 2u);
#endif

  if (runDenoise) {
    const int32_t nl = (int32_t)noiseLevel;
    const int32_t ySpT = 6 + ((18 * nl) >> 8);
    const int32_t uvSpT = 10 + ((26 * nl) >> 8);
    const int32_t uvYG = 16 + ((24 * nl) >> 8);
    // Coherent 2x2 block motion detector + conservative temporal cap (<=0.50) eliminates ghosting.
    const int32_t blkT = 16 + ((20 * nl) >> 8);  // max 36 across 4 px (~9 avg shift -> 0 alpha)
    const int32_t blkK = blkT / 3;               // max 12 (~3 avg shift noise floor)
    const int32_t sadT = 20 + ((28 * nl) >> 8);  // max 48 across 4 px (~12 avg |diff|)
    const int32_t pixT = 10 + ((8 * nl) >> 8);   // max 18 single-pixel cutoff
    const int32_t uvTmT = 10 + ((10 * nl) >> 8); // max 20 chroma diff cutoff
    const int32_t yMaxA = (128 * nl) >> 8;       // <= 0.50 temporal cap (fast 2-3 frame settle)
    const int32_t uvMaxA = (144 * nl) >> 8;      // <= 0.56 temporal cap
    const int32_t ySlope = (yMaxA << 8) / (blkT - blkK);
    const int32_t uvSlope = (uvMaxA << 8) / (blkT - blkK);

    ErhaiIspDenoiseJob djob = {
        dn->tmpY, dn->tmpUV, dn->prevY, dn->prevUV, plane0, plane1,
        stride0,  stride1,   dstW,      dstH,
        ySpT,     uvSpT,     uvYG,      blkT,       blkK,   sadT,   pixT, uvTmT,
        yMaxA,    uvMaxA,    ySlope,    uvSlope,    dn->prevValid, strips,
    };
#ifdef __APPLE__
    djob.strips = rStrips;
    dispatch_apply_f(rStrips, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &djob, erhaiIspDenoiseStrip);
#else
    erhaiIspDenoiseBlocks(&djob, 0, dstH / 2u);
#endif
    dn->prevValid = 1;
  }
  return 0;
}

static inline int erhaiIspRenderEx(const uint8_t *raw, size_t rawBytes,
                                   uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                                   uint32_t bayer, uint32_t black, int rotate180,
                                   uint16_t *lin, size_t linCount,
                                   ErhaiIspAwbState *awb,
                                   float sensorGain,
                                   ErhaiIspDenoiseBuf *dn,
                                   int is420v,
                                   uint8_t *plane0, size_t stride0,
                                   uint8_t *plane1, size_t stride1,
                                   uint32_t dstW, uint32_t dstH)
{
  const ErhaiIspCcm baseCcm = ERHAI_ISP_DEFAULT_CCM;
  return erhaiIspRenderCore(raw, rawBytes, srcW, srcH, srcStride, bayer, black, rotate180, baseCcm,
                            lin, linCount, awb, sensorGain, dn, is420v, plane0, stride0, plane1, stride1, dstW, dstH);
}

static inline int erhaiIspRenderSensor(uint32_t sensor,
                                       const uint8_t *raw, size_t rawBytes,
                                       uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                                       uint32_t bayer, uint32_t black,
                                       uint16_t *lin, size_t linCount,
                                       ErhaiIspAwbState *awb,
                                       float sensorGain,
                                       ErhaiIspDenoiseBuf *dn,
                                       int is420v,
                                       uint8_t *plane0, size_t stride0,
                                       uint8_t *plane1, size_t stride1,
                                       uint32_t dstW, uint32_t dstH)
{
  const ErhaiIspSensorParams *sp = erhaiIspSensorParams(sensor);
  if (!sp) return -1;
  return erhaiIspRenderCore(raw, rawBytes, srcW, srcH, srcStride, bayer, black, sp->rotate180, sp->ccm,
                            lin, linCount, awb, sensorGain, dn, is420v, plane0, stride0, plane1, stride1, dstW, dstH);
}

static inline int erhaiIspRender(const uint8_t *raw, size_t rawBytes,
                                 uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                                 uint32_t bayer, uint32_t black, int rotate180,
                                 uint16_t *lin, size_t linCount,
                                 ErhaiIspAwbState *awb,
                                 int is420v,
                                 uint8_t *plane0, size_t stride0,
                                 uint8_t *plane1, size_t stride1,
                                 uint32_t dstW, uint32_t dstH)
{
  return erhaiIspRenderEx(raw, rawBytes, srcW, srcH, srcStride, bayer, black, rotate180,
                          lin, linCount, awb, 1.0f, NULL, is420v, plane0, stride0, plane1, stride1, dstW, dstH);
}
