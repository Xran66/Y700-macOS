// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room SM8750 QUPv3_1 SE4 (spi@a90000) hardware SPI FIFO helper for ErhaiTouch.
// Register/clock facts from Linux mainline drivers/clk/qcom/gcc-sm8750.c,
// drivers/spi/spi-geni-qcom.c, drivers/soc/qcom/qcom-geni-se.c, and sm8750.dtsi.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace erhaitouch::genispi {

// SM8750 QUPv3_1 (geniqup@ac0000) SE4 (spi@a90000) and GCC (clock-controller@100000)
constexpr uint64_t kGccBase = 0x00100000ULL, kGccBytes = 0x60000ULL;
constexpr uint64_t kQup1Base = 0x00ac0000ULL, kQup1Bytes = 0x2000ULL;
constexpr uint64_t kSe4Base = 0x00a90000ULL, kSe4Bytes = 0x4000ULL;

constexpr uint32_t kQupHwVer = 0x0004u;
constexpr uint32_t kGccGpll0Status = 0x0000u;     // bit 31 = PLL locked/active
constexpr uint32_t kGccQup1Vote = 0x52008u;       // GCC_APCS_CLOCK_BRANCH_ENA_VOTE_1
constexpr uint32_t kVoteCore2x = 1u << 18;
constexpr uint32_t kVoteCore   = 1u << 19;
constexpr uint32_t kVoteMAhb   = 1u << 20;
constexpr uint32_t kVoteSAhb   = 1u << 21;
constexpr uint32_t kVoteS4     = 1u << 26;
constexpr uint32_t kVoteAll    = kVoteCore2x | kVoteCore | kVoteMAhb | kVoteSAhb | kVoteS4;

struct GccBranch {
    const char *name;
    uint32_t cbcr;
    uint32_t vote;
    bool hwcg;
};
constexpr GccBranch kBranches[] = {
    {"m-ahb",  0x23140u, kVoteMAhb,   true},
    {"s-ahb",  0x23144u, kVoteSAhb,   true},
    {"core",   0x23148u, kVoteCore,   false},
    {"core2x", 0x2315cu, kVoteCore2x, false},
    {"s4",     0x183ccu, kVoteS4,     false},
};
constexpr uint32_t kCbcrClkOff = 1u << 31, kCbcrHwCtl = 1u << 1;

// gcc_qupv3_wrap1_s4_clk_src RCG
constexpr uint32_t kRcgS4 = 0x183dcu;
constexpr uint32_t kRcgCmd = 0x00u, kRcgCfg = 0x04u, kRcgM = 0x08u, kRcgN = 0x0cu, kRcgD = 0x10u;
constexpr uint32_t kRcgDfsCmd = 0x14u, kRcgDfsPerf = 0x1cu, kRcgDfsM = 0x5cu, kRcgDfsN = 0x9cu;
constexpr uint32_t kRcgCmdUpdate = 1u << 0;
constexpr uint32_t kRcgDfsLevels = 8u;

// GENI SE common + SPI-specific register offsets
constexpr uint32_t kForceDefault = 0x020u, kOutputCtrl = 0x024u, kCgcCtrl = 0x028u;
constexpr uint32_t kGeniStatus = 0x040u, kSerMClkCfg = 0x048u, kIfDisable = 0x064u;
constexpr uint32_t kFwRevision = 0x068u, kClkSel = 0x07cu;
constexpr uint32_t kSpiCpha = 0x224u, kSpiLoopback = 0x22cu, kSpiCpol = 0x230u;
constexpr uint32_t kSpiDemuxOutInv = 0x24cu, kSpiDemuxSel = 0x250u;
constexpr uint32_t kByteGran = 0x254u, kDmaModeEn = 0x258u, kSpiTransCfg = 0x25cu;
constexpr uint32_t kTxPack0 = 0x260u, kTxPack1 = 0x264u, kSpiWordLen = 0x268u;
constexpr uint32_t kSpiTxTransLen = 0x26cu, kSpiRxTransLen = 0x270u;
constexpr uint32_t kSpiPrePostDly = 0x274u, kSpiDelayCnt = 0x278u;
constexpr uint32_t kRxPack0 = 0x284u, kRxPack1 = 0x288u;
constexpr uint32_t kMCmd0 = 0x600u, kMCmdCtrl = 0x604u;
constexpr uint32_t kMIrqStatus = 0x610u, kMIrqEn = 0x614u, kMIrqClear = 0x618u;
constexpr uint32_t kSIrqEn = 0x644u, kSIrqClear = 0x648u;
constexpr uint32_t kTxFifo = 0x700u, kRxFifo = 0x780u;
constexpr uint32_t kTxFifoStatus = 0x800u, kRxFifoStatus = 0x804u;
constexpr uint32_t kTxWatermark = 0x80cu, kRxWatermark = 0x810u, kRxRfrWatermark = 0x814u;
constexpr uint32_t kDmaTxIrqClr = 0xc44u, kDmaRxIrqClr = 0xd44u;
constexpr uint32_t kGsiEventEn = 0xe18u, kSeIrqEn = 0xe1cu;
constexpr uint32_t kHwParam0 = 0xe24u, kHwParam1 = 0xe28u, kDmaGeneralCfg = 0xe30u;

constexpr uint32_t kProtoSpi = 1u;
constexpr uint32_t kFifoIfDisable = 1u << 0;
constexpr uint32_t kMCmdActive = 1u << 0;
constexpr uint32_t kCmdAbort = 1u << 1, kCmdCancel = 1u << 2;
constexpr uint32_t kMCmdDone = 1u << 0, kMCmdCancel = 1u << 4, kMCmdAbort = 1u << 5;
constexpr uint32_t kMCommonIrqs = 0x7eu | (1u << 22) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 28) | (1u << 29);
constexpr uint32_t kDefaultCgc = 0x7fu, kDefaultOutputCtrl = 0x7fu, kDmaCgcOn = 0xfu;
constexpr uint32_t kSerClkEnable = 1u << 0, kClkDivShift = 4u, kClkDivMax = 0xfffu;
constexpr uint32_t kTxWordsMask = 0x0fffffffu, kRxWordsMask = 0x01ffffffu;
constexpr uint32_t kOpcodeShift = 27u;
constexpr uint32_t kSpiCmdTxOnly = 1u, kSpiCmdRxOnly = 2u, kSpiCmdTxRx = 7u;

// 8-bit MSB-first, 4 bytes per 32-bit FIFO word (geni_se_config_packing(8, 4, true))
constexpr uint32_t kSpiPackCfg0 = 0x0007f8feu;
constexpr uint32_t kSpiPackCfg1 = 0x000ffefeu;
constexpr uint32_t kSpiByteGran = 0u;
constexpr uint32_t kSpiWordLen8 = 4u;  // bpw(8) - MIN_WORD_LEN(4)

struct ClockChoice {
    bool ok = false;
    bool dfs = false;
    uint32_t level = 0;
    uint32_t sourceHz = 0;
    uint32_t divider = 1;
    uint32_t actualHz = 0;
    uint32_t serClkCfg = 0;
};

inline uint32_t decodeParentMap0Hz(uint32_t src) {
    switch (src & 7u) {
        case 0: return 19200000u;   // BI_TCXO
        case 1: return 600000000u;  // GPLL0_OUT_MAIN
        case 6: return 300000000u;  // GPLL0_OUT_EVEN
        default: return 0u;
    }
}

inline uint32_t decodeDfsLevelHz(uint32_t cfg, uint32_t mReg, uint32_t nReg) {
    const uint32_t parentHz = decodeParentMap0Hz((cfg >> 8) & 7u);
    if (!parentHz) return 0u;
    const uint32_t hdiv = cfg & 0x1fu;
    const uint32_t mode = (cfg >> 12) & 3u;
    uint64_t rate = (uint64_t(parentHz) * 2ULL) / uint64_t(hdiv + 1u);
    if (mode != 0u) {
        const uint32_t m = mReg & 0xffffu;
        const uint32_t nMinusM = (~nReg) & 0xffffu;
        const uint32_t n = m + nMinusM;
        if (!m || !n) return 0u;
        rate = (rate * uint64_t(m)) / uint64_t(n);
    }
    return uint32_t(rate);
}

inline uint32_t decodeFifoDepth(uint32_t hwParam0, uint32_t qupVer) {
    const uint32_t maj = qupVer >> 28;
    const uint32_t min = (qupVer >> 16) & 0xfffu;
    const bool wide = (maj == 3u && min >= 10u) || maj > 3u;
    return (hwParam0 >> 16) & (wide ? 0xffu : 0x3fu);
}

inline uint32_t decodeFifoWidth(uint32_t hwParam0) {
    return (hwParam0 >> 24) & 0x3fu;
}

inline uint32_t decodeProto(uint32_t fwRev) {
    return (fwRev >> 8) & 0xffu;
}

inline ClockChoice chooseSpiClock(uint32_t targetHz, const uint32_t *levels, unsigned count, bool isDfs) {
    ClockChoice best{};
    if (!targetHz || !levels || !count) return best;
    uint32_t bestDelta = 0xffffffffu;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t src = levels[i];
        if (!src) continue;
        uint32_t div = (src + targetHz - 1u) / targetHz;
        if (div < 1u) div = 1u;
        if (div > kClkDivMax) div = kClkDivMax;
        const uint32_t actual = src / div;
        if (!actual || actual > targetHz) continue;
        const uint32_t delta = targetHz - actual;
        if (!best.ok || delta < bestDelta || (delta == bestDelta && src < best.sourceHz)) {
            best.ok = true;
            best.dfs = isDfs;
            best.level = i;
            best.sourceHz = src;
            best.divider = div;
            best.actualHz = actual;
            best.serClkCfg = (div << kClkDivShift) | kSerClkEnable;
            bestDelta = delta;
        }
    }
    return best;
}

// Pure-logic polling FIFO transfer engine (testable on host with fake MMIO!).
// Streams optional 1- or 2-byte prefix + payload without heap or large stack buffers.
template <typename Rd, typename Wr, typename NowUs, typename DelayUs>
inline bool fifoTransfer(Rd &&rd, Wr &&wr, NowUs &&nowUs, DelayUs &&delayUs,
                         uint32_t txFifoDepth,
                         const uint8_t *txPrefix, unsigned txPrefixLen,
                         const uint8_t *txData, unsigned txDataLen,
                         uint8_t *rxOut, unsigned rxSkip, unsigned rxWant,
                         uint32_t timeoutUs = 25000u) {
    const unsigned txTotal = txPrefixLen + txDataLen;
    const unsigned rxTotal = rxWant ? (rxSkip + rxWant) : 0u;
    if (!txTotal && !rxTotal) return true;
    const bool doTx = txTotal > 0u;
    const bool doRx = rxTotal > 0u;
    const unsigned xferLen = (txTotal > rxTotal) ? txTotal : rxTotal;
    if (xferLen > 0xffffffu || txFifoDepth < 4u) return false;

    const uint64_t tStart = nowUs();
    while (rd(kGeniStatus) & kMCmdActive) {
        if (nowUs() - tStart > 5000u) return false;
        delayUs(1u);
    }

    wr(kTxWatermark, 0u);
    wr(kMIrqClear, 0xffffffffu);

    uint32_t opcode = 0u;
    if (doTx && doRx) {
        opcode = kSpiCmdTxRx;
        wr(kSpiTxTransLen, xferLen);
        wr(kSpiRxTransLen, xferLen);
    } else if (doTx) {
        opcode = kSpiCmdTxOnly;
        wr(kSpiTxTransLen, xferLen);
    } else {
        opcode = kSpiCmdRxOnly;
        wr(kSpiRxTransLen, xferLen);
    }

    wr(kMCmd0, opcode << kOpcodeShift);

    unsigned txSent = 0u;
    unsigned rxGot = 0u;
    const unsigned txGoal = doTx ? xferLen : 0u;
    const unsigned rxGoal = doRx ? xferLen : 0u;

    auto nextTxByte = [&](unsigned idx) -> uint8_t {
        if (idx < txPrefixLen) return txPrefix[idx];
        const unsigned di = idx - txPrefixLen;
        if (txData && di < txDataLen) return txData[di];
        return 0u;
    };

    auto pushTx = [&]() {
        if (txSent >= txGoal) return;
        uint32_t used = rd(kTxFifoStatus) & kTxWordsMask;
        while (txSent < txGoal && used < txFifoDepth) {
            uint32_t w = 0u;
            const unsigned n = (txGoal - txSent >= 4u) ? 4u : (txGoal - txSent);
            for (unsigned b = 0; b < n; ++b) {
                w |= uint32_t(nextTxByte(txSent + b)) << (8u * b);
            }
            wr(kTxFifo, w);
            txSent += n;
            ++used;
        }
    };

    auto drainRx = [&]() {
        if (rxGot >= rxGoal) return;
        uint32_t words = rd(kRxFifoStatus) & kRxWordsMask;
        while (words > 0u && rxGot < rxGoal) {
            const uint32_t w = rd(kRxFifo);
            const unsigned n = (rxGoal - rxGot >= 4u) ? 4u : (rxGoal - rxGot);
            for (unsigned b = 0; b < n; ++b) {
                const unsigned idx = rxGot + b;
                if (idx >= rxSkip && idx - rxSkip < rxWant) {
                    rxOut[idx - rxSkip] = uint8_t(w >> (8u * b));
                }
            }
            rxGot += n;
            --words;
        }
    };

    bool cmdDone = false;
    while (true) {
        pushTx();
        drainRx();
        const uint32_t irq = rd(kMIrqStatus);
        if (irq & kMCmdDone) {
            cmdDone = true;
            wr(kMIrqClear, irq);
            drainRx();
            if (txSent >= txGoal && rxGot >= rxGoal) return true;
            // Final small settle if last RX word is still committing to FIFO status
            for (unsigned r = 0; r < 16u && rxGot < rxGoal; ++r) {
                delayUs(1u);
                drainRx();
            }
            return txSent >= txGoal && rxGot >= rxGoal;
        }
        if (irq & (kMCmdCancel | kMCmdAbort)) {
            wr(kMIrqClear, irq);
            return false;
        }
        if (nowUs() - tStart > timeoutUs) {
            // Cancel/abort stuck command cleanly
            wr(kMCmdCtrl, kCmdCancel);
            delayUs(10u);
            if (rd(kGeniStatus) & kMCmdActive) {
                wr(kMCmdCtrl, kCmdAbort);
                delayUs(10u);
            }
            wr(kMIrqClear, 0xffffffffu);
            return false;
        }
        if (txSent >= txGoal && rxGot >= rxGoal && !cmdDone) {
            delayUs(1u);
        }
    }
}

}  // namespace erhaitouch::genispi
