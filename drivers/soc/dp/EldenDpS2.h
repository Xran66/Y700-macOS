// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room SM8750 (TB322FC / elden) DisplayPort S2a protocol:
//   - Exact SM8750 QMP DP PHY v6/v8 SERDES/TX/swing tables (from qmp-sm8750-dp.tbl & stock-elden.dts)
//   - DISPCC DPTX0 Pixel0 M/N/D rational solver (src_sel=2 -> DP0_PHY_PLL_VCO_DIV_CLK)
//   - MSA MVID/NVID & Transfer Unit (TU) calculator
//   - DPCD Link Training (CR/EQ/fallback) helpers
// Zero kernel dependencies: compiled identically by Sm8750Dp.cpp and ASan/UBSan host tests.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "EldenDpS1.h"

namespace sm8750dp {

// ---------------------------------------------------------------------------
// 1. SM8750 QMP DP PHY v6/v8 register offsets (verified mainline sm8750_usb3dpphy_cfg)
// ---------------------------------------------------------------------------
constexpr uint32_t kEldenSerdesResetsmCtrl  = 0x118u; // QSERDES_V8_COM_RESETSM_CNTRL
constexpr uint32_t kEldenDpPhyTx01LaneCtl   = 0x078u; // QSERDES_DP_PHY_TX0_TX1_LANE_CTL
constexpr uint32_t kEldenDpPhyTx23LaneCtl   = 0x09cu; // QSERDES_DP_PHY_TX2_TX3_LANE_CTL
constexpr uint32_t kEldenDpPhySpare0        = 0x0c8u; // QSERDES_DP_PHY_SPARE0

// QMP TX0 / TX1 offsets (QSERDES_V8_TX_*)
constexpr uint32_t kEldenTxEmpPost1Lvl      = 0x00cu;
constexpr uint32_t kEldenTxDrvLvl           = 0x014u;
constexpr uint32_t kEldenTxTransceiverBias  = 0x054u;
constexpr uint32_t kEldenTxHighzDrvrEn      = 0x058u;
constexpr uint32_t kEldenTxPolInv           = 0x05cu;

// DP0 AHB INTR_STATUS2 (0x0024) bits
constexpr uint32_t kDpIntr2ReadyVideo       = 1u << 0;
constexpr uint32_t kDpIntr2IdleSent         = 1u << 3;
constexpr uint32_t kDpIntr2EnablesMask      = 0x249u << 2;

// DP0 LINK additional offsets (from kEldenDpOffLink = 0x1000)
constexpr uint32_t kLinkMvid                = 0x010u;
constexpr uint32_t kLinkNvid                = 0x018u;
constexpr uint32_t kLinkStartHorVer         = 0x020u;
constexpr uint32_t kLinkSyncWidthPol        = 0x024u;
constexpr uint32_t kLinkValidBoundary       = 0x030u;
constexpr uint32_t kLinkValidBoundary2      = 0x034u;

// DP0 P0 (stream 0 / TPG) additional offsets (from kEldenDpOffP0 = 0x2000)
constexpr uint32_t kP0VsyncPeriodF1         = 0x020u;
constexpr uint32_t kP0VsyncPulseF0          = 0x024u;
constexpr uint32_t kP0VsyncPulseF1          = 0x028u;
constexpr uint32_t kP0DisplayVStartF0       = 0x02cu;
constexpr uint32_t kP0DisplayVEndF0         = 0x034u;
constexpr uint32_t kP0ActiveHctl            = 0x050u;
constexpr uint32_t kP0HsyncSkew             = 0x058u;
constexpr uint32_t kP0TpgCfgCtrl            = 0x064u;
constexpr uint32_t kP0CompressionDto        = 0x07cu;

// ---------------------------------------------------------------------------
// 2. Exact SM8750 QMP DP PHY tables (100% match to qmp-sm8750-dp.tbl & stock-elden.dts)
// ---------------------------------------------------------------------------
struct Sm8750RegVal8 {
    uint16_t off;
    uint8_t val;
};

constexpr Sm8750RegVal8 kSm8750SerdesCommon[20] = {
    { 0x017cu, 0x15u }, { 0x0110u, 0x3bu }, { 0x00e4u, 0x02u }, { 0x00e0u, 0x0cu },
    { 0x00e8u, 0x06u }, { 0x0164u, 0x30u }, { 0x00f4u, 0x0fu }, { 0x0078u, 0x36u },
    { 0x0074u, 0x16u }, { 0x0070u, 0x06u }, { 0x0090u, 0x00u }, { 0x0174u, 0x12u },
    { 0x00a0u, 0x3fu }, { 0x00a4u, 0x00u }, { 0x0140u, 0x00u }, { 0x00bcu, 0x0au },
    { 0x007cu, 0x14u }, { 0x013cu, 0x00u }, { 0x00dcu, 0x17u }, { 0x0170u, 0x0fu },
};

constexpr Sm8750RegVal8 kSm8750DpTxShared[11] = {
    { 0x00c8u, 0x40u }, { 0x0020u, 0x30u }, { 0x002cu, 0x3bu }, { 0x0008u, 0x0fu },
    { 0x001cu, 0x03u }, { 0x00c0u, 0x0fu }, { 0x0060u, 0x00u }, { 0x00c4u, 0x00u },
    { 0x003cu, 0x0cu }, { 0x0040u, 0x0cu }, { 0x0024u, 0x04u },
};

struct Sm8750DpRateCfg {
    uint8_t  bwCode;      // 0x06 RBR, 0x0a HBR, 0x14 HBR2, 0x1e HBR3
    uint32_t linkKhz;     // 162000 / 270000 / 540000 / 810000
    uint32_t vcoDivKhz;   // 810000 / 1350000 / 1350000 / 1350000
    uint8_t  hsclkSel1;   // SERDES +0x3c
    uint8_t  decStart;    // SERDES +0x88
    uint8_t  frac2;       // SERDES +0x94
    uint8_t  frac3;       // SERDES +0x98
    uint8_t  lockCmp1;    // SERDES +0x80
    uint8_t  lockCmp2;    // SERDES +0x84
    uint8_t  lockCmpEn;   // SERDES +0x120
    uint8_t  vcocal1;     // SERDES +0x58
    uint8_t  vcocal2;     // SERDES +0x5c
    uint8_t  phyVcoDiv;   // DP_PHY +0x70
    uint8_t  nvidMult;    // 1 (RBR/HBR), 2 (HBR2), 3 (HBR3)
};

constexpr Sm8750DpRateCfg kSm8750DpRates[4] = {
    { 0x06u, 162000u,  810000u, 0x05u, 0x34u, 0xc0u, 0x0bu, 0x37u, 0x04u, 0x04u, 0x71u, 0x0cu, 0x01u, 1u },
    { 0x0au, 270000u, 1350000u, 0x03u, 0x34u, 0xc0u, 0x0bu, 0x07u, 0x07u, 0x08u, 0x71u, 0x0cu, 0x01u, 1u },
    { 0x14u, 540000u, 1350000u, 0x01u, 0x46u, 0x00u, 0x05u, 0x0fu, 0x0eu, 0x08u, 0x97u, 0x10u, 0x02u, 2u },
    { 0x1eu, 810000u, 1350000u, 0x00u, 0x34u, 0xc0u, 0x0bu, 0x17u, 0x15u, 0x08u, 0x71u, 0x0cu, 0x00u, 3u },
};

// Exact TB322FC stock-elden.dts & qmp-sm8750-dp.tbl swing/pre-emphasis matrices (index = (swing<<2)|pre)
constexpr uint8_t kSm8750SwingLow[16]  = {
    0x27u, 0x2fu, 0x36u, 0x3fu,
    0x31u, 0x3eu, 0x3fu, 0xffu,
    0x36u, 0x3fu, 0xffu, 0xffu,
    0x3fu, 0xffu, 0xffu, 0xffu,
};
constexpr uint8_t kSm8750PreLow[16]    = {
    0x20u, 0x2du, 0x34u, 0x3au,
    0x20u, 0x2eu, 0x35u, 0xffu,
    0x20u, 0x2eu, 0xffu, 0xffu,
    0x22u, 0xffu, 0xffu, 0xffu,
};
constexpr uint8_t kSm8750SwingHigh[16] = {
    0x22u, 0x32u, 0x36u, 0x3au,
    0x29u, 0x39u, 0x3fu, 0xffu,
    0x30u, 0x3fu, 0xffu, 0xffu,
    0x3fu, 0xffu, 0xffu, 0xffu,
};
constexpr uint8_t kSm8750PreHigh[16]   = {
    0x20u, 0x2cu, 0x35u, 0x3bu,
    0x22u, 0x2eu, 0x36u, 0xffu,
    0x22u, 0x31u, 0xffu, 0xffu,
    0x24u, 0xffu, 0xffu, 0xffu,
};

constexpr int findSm8750RateIndexByKhz(uint32_t rateKhz) {
    for (int i = 0; i < 4; ++i) {
        if (kSm8750DpRates[i].linkKhz == rateKhz) return i;
    }
    return -1;
}

constexpr int findSm8750RateIndexByBw(uint8_t bwCode) {
    for (int i = 0; i < 4; ++i) {
        if (kSm8750DpRates[i].bwCode == bwCode) return i;
    }
    return -1;
}

constexpr bool lookupSm8750SwingPre(uint8_t bwCode, uint8_t swing, uint8_t pre,
                                    uint8_t &outVx, uint8_t &outPx) {
    if (swing > 3u || pre > 3u) return false;
    const bool high = (bwCode >= 0x14u);
    const uint8_t idx = uint8_t((swing << 2) | pre);
    const uint8_t v = high ? kSm8750SwingHigh[idx] : kSm8750SwingLow[idx];
    const uint8_t p = high ? kSm8750PreHigh[idx]   : kSm8750PreLow[idx];
    if (v == 0xffu || p == 0xffu) return false;
    outVx = uint8_t(v | 0x20u); // MUX_EN bit 5
    outPx = uint8_t(p | 0x20u);
    return true;
}

constexpr uint8_t sm8750DpPhyPdCtl(uint8_t lanes, bool reverseOrient) {
    if (lanes >= 4u) return 0x7du;
    return reverseOrient ? 0x6du : 0x75u;
}

constexpr uint8_t sm8750DpPhyModeReg(bool reverseOrient) {
    return reverseOrient ? 0x4cu : 0x5cu;
}

constexpr uint8_t sm8750DpPhySpare0(uint8_t lanes, bool reverseOrient) {
    return uint8_t((reverseOrient ? 0x20u : 0x10u) | (lanes & 0x0fu));
}

constexpr void sm8750DpTxLaneBiasAndDrvr(uint8_t lanes, bool reverseOrient,
                                         uint8_t &b0, uint8_t &b1,
                                         uint8_t &d0, uint8_t &d1) {
    if (lanes >= 4u) {
        b0 = 0x3fu; b1 = 0x3fu; d0 = 0x10u; d1 = 0x10u;
    } else if (lanes == 2u) {
        b0 = reverseOrient ? 0x3fu : 0x15u;
        b1 = reverseOrient ? 0x15u : 0x3fu;
        d0 = 0x10u; d1 = 0x10u;
    } else {
        b0 = reverseOrient ? 0x3eu : 0x15u;
        b1 = reverseOrient ? 0x15u : 0x3eu;
        d0 = reverseOrient ? 0x13u : 0x10u;
        d1 = reverseOrient ? 0x10u : 0x13u;
    }
}

// ---------------------------------------------------------------------------
// 3. DISPCC Pixel0 M/N/D Rational Solver (`clk_rcg2_dp_set_rate`)
// ---------------------------------------------------------------------------
struct Pixel0Mnd {
    uint32_t m = 1, n = 1, d = 1;
    uint32_t mReg = 0, nReg = 0, dReg = 0;
    bool useMnd = false;
};

inline Pixel0Mnd solvePixel0Mnd(uint32_t targetKhz, uint32_t parentKhz) {
    Pixel0Mnd r{};
    if (targetKhz == 0u || parentKhz == 0u || targetKhz >= parentKhz) return r;
    uint32_t a = targetKhz, b = parentKhz;
    while (b != 0u) {
        const uint32_t g = a % b;
        a = b;
        b = g;
    }
    if (targetKhz / a <= 0xffffu && parentKhz / a <= 0xffffu) {
        r.m = targetKhz / a;
        r.n = parentKhz / a;
    } else {
        uint64_t bestErr = ~0ULL;
        uint64_t bestQ = 1ULL;
        r.m = 1u; r.n = 2u;
        for (uint64_t q = 1ULL; q <= 0xffffULL; ++q) {
            const uint64_t p = (q * targetKhz + parentKhz / 2ULL) / parentKhz;
            if (p == 0ULL || p > 0xffffULL) continue;
            const uint64_t lhs = p * parentKhz;
            const uint64_t rhs = q * targetKhz;
            const uint64_t err = (lhs > rhs) ? (lhs - rhs) : (rhs - lhs);
            if (err * bestQ < bestErr * q) {
                bestErr = err;
                bestQ = q;
                r.m = uint32_t(p);
                r.n = uint32_t(q);
            }
        }
    }
    r.useMnd = (r.m != r.n);
    if (r.useMnd) {
        const uint32_t twoDiff = 2u * (r.n - r.m);
        r.d    = (r.n < r.m) ? r.m : ((r.n > twoDiff) ? twoDiff : r.n);
        r.mReg = r.m & 0xffffu;
        r.nReg = (~(r.n - r.m)) & 0xffffu;
        r.dReg = (~r.d) & 0xffffu;
    }
    return r;
}

// ---------------------------------------------------------------------------
// 4. MSA MVID/NVID & Transfer Unit (TU) Calculator
// ---------------------------------------------------------------------------
inline void computeDpMvidNvid(uint32_t pixelM, uint32_t pixelN,
                              uint8_t bwCode, bool widebus,
                              uint32_t &outMvid, uint32_t &outNvid) {
    if (pixelN == 0u) {
        outMvid = 0u;
        outNvid = 0x8000u;
        return;
    }
    const int ri = findSm8750RateIndexByBw(bwCode);
    const uint64_t mult = (ri >= 0) ? kSm8750DpRates[ri].nvidMult : 1ULL;
    uint64_t mvid = uint64_t(pixelM) * 5ULL;
    uint64_t nvid = uint64_t(pixelN);
    if (nvid < 0x8000ULL) {
        const uint64_t factor = 0x8000ULL / nvid;
        mvid *= factor;
        nvid *= factor;
    }
    if (widebus) mvid *= 2ULL;
    nvid *= mult;
    outMvid = uint32_t(mvid);
    outNvid = uint32_t(nvid);
}

struct DpTuCalc {
    uint32_t tuReg = 0;
    uint32_t validBoundary = 0;
    uint32_t validBoundary2 = 0;
    bool fromTable = false;
};

struct DpTuTableRow {
    uint32_t pclkKhz;
    uint16_t w, htot, delay;
    uint8_t  bwCode, lanes, tu, vb, lo, up, dn;
};

constexpr DpTuTableRow kSm8750TuRows[] = {
    { 148500u, 1920u, 2200u, 43u, 0x1eu, 2u, 31u, 11u,  0u, 0u,  0u },
    { 148500u, 1920u, 2200u, 31u, 0x0au, 4u, 31u, 14u, 13u, 1u,  4u },
    { 148500u, 1920u, 2200u, 38u, 0x14u, 2u, 31u, 14u, 13u, 1u,  4u },
    { 148500u, 1920u, 2200u, 55u, 0x14u, 4u, 39u,  9u,  8u, 1u,  3u },
    {  74250u, 1280u, 1650u, 76u, 0x14u, 1u, 51u, 22u, 21u, 9u, 11u },
    { 297000u, 3840u, 4400u, 31u, 0x14u, 4u, 31u, 14u, 13u, 1u,  4u },
};

inline uint64_t dpQ32Div(uint64_t n, uint64_t d) {
    if (d == 0ULL) return 0ULL;
    const uint64_t q = n / d;
    uint64_t r = n % d;
    while (r >> 32) {
        r >>= 1;
        d >>= 1;
    }
    return (q << 32) | ((r << 32) / d);
}

constexpr uint32_t dpQ32Ceil(uint64_t x) {
    return uint32_t((x + 0xffffffffULL) >> 32);
}

inline DpTuCalc calcSm8750DpTu(const DpExternalTiming &em, uint8_t bwCode, uint8_t lanes) {
    DpTuCalc res{};
    const int ri = findSm8750RateIndexByBw(bwCode);
    const uint32_t pclkKhz = em.pixelHz / 1000u;
    if (ri < 0 || lanes == 0u || pclkKhz == 0u || em.horizontal.active == 0u) return res;

    for (size_t i = 0; i < sizeof(kSm8750TuRows) / sizeof(kSm8750TuRows[0]); ++i) {
        const auto &f = kSm8750TuRows[i];
        if (f.pclkKhz == pclkKhz && f.w == em.horizontal.active && f.htot == em.horizontal.total &&
            f.bwCode == bwCode && f.lanes == lanes) {
            res.tuReg = f.tu;
            res.validBoundary = uint32_t(f.vb) | (uint32_t(f.delay) << 16);
            res.validBoundary2 = (f.lo || f.up || f.dn)
                ? (1u | (uint32_t(f.lo) << 1) | (uint32_t(f.up) << 16) | (uint32_t(f.dn) << 20))
                : 0u;
            res.fromTable = true;
            return res;
        }
    }

    const uint32_t rate = kSm8750DpRates[ri].linkKhz;
    const uint64_t r0 = dpQ32Div(uint64_t(pclkKhz) * 24ULL,
                                 uint64_t(rate) * uint64_t(lanes) * 8ULL);
    uint64_t r = r0;
    if ((em.horizontal.active % lanes) != 0u && r < (1ULL << 32)) {
        r = (r / 1000ULL) * 1001ULL;
        if (r > (1ULL << 32)) r = (1ULL << 32);
    }
    uint32_t best = 64u;
    uint64_t bestErr = ~0ULL;
    for (uint32_t t = 32u; t <= 64u; ++t) {
        const uint64_t s = r * t;
        const uint64_t e = (uint64_t(dpQ32Ceil(s)) << 32) - s;
        if (e < bestErr) {
            bestErr = e;
            best = t;
        }
    }
    uint32_t v = dpQ32Ceil(r * best);
    if (v == 0u) v = 1u;
    if (v > best) v = best;
    const uint32_t ntus = uint32_t(em.horizontal.active) * 3u / v;
    const uint64_t s0 = r0 * best;
    uint64_t d = ((uint64_t(v) << 32) > s0) ? ((uint64_t(v) << 32) - s0) : 0ULL;
    d *= uint64_t(ntus) + 1ULL;
    const uint32_t xb = (d >= (1ULL << 32)) ? dpQ32Ceil(d) : 0u;
    const uint32_t xp = (xb * 8u + 23u) / 24u;
    const uint32_t xl = xp ? uint32_t((uint64_t(xp) * rate + pclkKhz - 1u) / pclkKhz) : 0u;
    uint32_t dl = xl + best - v + uint32_t((4ULL * rate + pclkKhz - 1u) / pclkKhz);
    if (dl > 0xffffu) dl = 0xffffu;

    res.tuReg = best - 1u;
    res.validBoundary = v | (dl << 16);
    res.validBoundary2 = 0u;
    res.fromTable = false;
    return res;
}

// ---------------------------------------------------------------------------
// 5. Link Training Helpers (CR / EQ / Level Adjust / Rate-Lane Fallback)
// ---------------------------------------------------------------------------
constexpr bool dpCrOk(const uint8_t s[6], uint8_t lanes) {
    for (uint8_t i = 0; i < lanes; ++i) {
        if (((s[i >> 1] >> (4u * (i & 1u))) & 0x01u) == 0u) return false;
    }
    return true;
}

constexpr bool dpEqOk(const uint8_t s[6], uint8_t lanes) {
    for (uint8_t i = 0; i < lanes; ++i) {
        if (((s[i >> 1] >> (4u * (i & 1u))) & 0x07u) != 0x07u) return false;
    }
    return (s[2] & 0x01u) != 0u;
}

constexpr void dpAdjustLevels(const uint8_t s[6], uint8_t lanes, uint8_t &outSwing, uint8_t &outPre) {
    uint8_t v = 0u, p = 0u;
    for (uint8_t i = 0; i < lanes; ++i) {
        const uint8_t a = (s[4u + (i >> 1)] >> (4u * (i & 1u))) & 0x0fu;
        if ((a & 3u) > v) v = a & 3u;
        if ((a >> 2) > p) p = a >> 2;
    }
    if (p > uint8_t(3u - v)) p = uint8_t(3u - v);
    outSwing = v;
    outPre = p;
}

constexpr uint8_t dpEncodeTrainLaneByte(uint8_t swing, uint8_t pre) {
    return uint8_t((swing & 3u) | ((pre & 3u) << 3) |
                   ((swing >= 3u) ? 0x04u : 0u) |
                   ((pre >= 3u) ? 0x20u : 0u));
}

inline bool dpTrainFallback(bool eqStage, const uint8_t s[6],
                            int &rateIdx, int maxRateIdx, uint8_t &lanes) {
    if (!eqStage) {
        if (rateIdx > 0) { --rateIdx; return true; }
        if (lanes > 1u && dpCrOk(s, uint8_t(lanes / 2u))) {
            lanes = uint8_t(lanes / 2u);
            rateIdx = maxRateIdx;
            return true;
        }
        return false;
    }
    if (!dpCrOk(s, lanes)) {
        if (rateIdx > 0) { --rateIdx; return true; }
        return false;
    }
    if (lanes > 1u) {
        lanes = uint8_t(lanes / 2u);
        rateIdx = maxRateIdx;
        return true;
    }
    return false;
}

}  // namespace sm8750dp
