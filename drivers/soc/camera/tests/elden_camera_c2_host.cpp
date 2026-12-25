// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for TB322FC GC08A8 Phase C2/C3 CAMSS + SMMU + ping-pong 30 fps live capture & AE.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>
#include <vector>
#include "../EldenCamssC2.h"

using namespace eldencamc2;

struct FakeC2Hw {
    std::unordered_map<uint32_t, uint32_t> camCc;
    std::unordered_map<uint32_t, uint32_t> phy;
    std::unordered_map<uint32_t, uint32_t> csid;
    std::unordered_map<uint32_t, uint32_t> tfe;
    std::unordered_map<uint32_t, uint32_t> smmu;

    bool railsOn = false;
    bool csiphyRailsVoted = false;
    bool mclkOn = false;
    bool mm1On = false;
    bool hfAxiOn = false;
    bool resetHigh = false;
    bool resetOwned = false;
    bool smmuLocked = false;
    bool sensorStreaming = false;
    bool corruptGuardOnFrame = false;
    bool injectSmmuFault = false;
    uint32_t dmaAllocCount = 0;
    uint32_t dmaFreeCount = 0;
    uint32_t regWrites = 0;
    uint64_t clockUs = 100000ULL;
    uint32_t framesEmitted = 0;
    uint32_t liveDelivered = 0;
    uint32_t liveCancelAfter = 0;
    uint32_t maxFramesToEmit = 4u;
    uint16_t synthR = 401u, synthGr = 602u, synthGb = 603u, synthB = 201u;
    uint8_t *lastDmaCpu = nullptr;
    uint64_t lastDmaBytes = 0;
    uint32_t lastArmedBus = kIovaWindowBase;
    uint32_t armedTargetHits[2] = {};
    uint32_t lastExpDelivered = 0;
    uint32_t lastGainDelivered = 0;
    SensorSpec spec = frontSpec();
    uint32_t reg16Writes = 0;

    explicit FakeC2Hw(SensorSpec s = frontSpec()) : spec(s) {
        smmu[smmu::kIdr0] = smmu::kIdr0S1ts | 128u;
        smmu[smmu::kIdr1] = (3u << 28) | 64u;
        smmu[smmu::kIdr2] = smmu::kIdr2Ptfs4k | (2u << 4);
        csid[0u] = 0x30000004u;
        tfe[0u]  = 0x20050000u;
        phy[csiphyStatus(12u)] = 0x00u;
        phy[csiphyStatus(13u)] = 0x00u;
        phy[csiphyStatus(14u)] = 0x01u;
        phy[csiphyStatus(15u)] = 0x40u;
        for (const auto &b : kC2Branches) camCc[b.off] = kCbcrClkOff;
        camCc[phyBranch(3u)] = kCbcrClkOff;
        camCc[phyTimerBranch(3u)] = kCbcrClkOff;
        for (const auto &r : kC2Rcgs) camCc[r.off + kRcgCfgOff] = 0u;
        camCc[phyTimerRcg(3u) + kRcgCfgOff] = 0u;
    }

    bool setReset(bool high) { resetOwned = true; resetHigh = high; return true; }
    void releaseReset() { resetOwned = false; }
    bool setRails(bool on, uint8_t *outEn) {
        railsOn = on;
        if (outEn) *outEn = on ? (spec.isRear ? 0xc9u : 0xc6u) : 0x80u;
        return true;
    }
    bool readRailsEnable(uint8_t &outEn) { outEn = railsOn ? (spec.isRear ? 0xc9u : 0xc6u) : 0x80u; return true; }
    bool voteCsiphyRailsOn() { csiphyRailsVoted = true; return true; }
    bool setMclk(bool on) { mclkOn = on; return true; }
    bool voteMm1(bool on) { mm1On = on; return true; }
    bool setHfAxi(bool on) { hfAxiOn = on; return true; }
    bool smmuLock(bool take) { smmuLocked = take; return true; }

    bool readReg16(uint8_t addr, uint16_t reg, uint16_t &outVal) {
        assert(addr == spec.i2cAddr);
        assert(railsOn && mclkOn && resetHigh);
        if (reg == spec.chipIdReg) {
            outVal = spec.expectedId;
            return true;
        }
        return false;
    }

    bool writeReg8Batch(uint8_t addr, const eldengc08a8::Reg8 *regs, size_t count) {
        assert(addr == spec.i2cAddr);
        for (size_t i = 0; i < count; ++i) {
            ++regWrites;
            if (regs[i].reg == eldengc08a8::kRegStreamCtrl) {
                sensorStreaming = (regs[i].val == 1u);
            }
        }
        return true;
    }

    bool writeReg16Batch(uint8_t addr, const eldens5kjns::Reg16 *regs, size_t count) {
        assert(addr == spec.i2cAddr);
        for (size_t i = 0; i < count; ++i) {
            ++reg16Writes;
            if (regs[i].reg == eldens5kjns::kRegStreamCtrl) {
                sensorStreaming = (regs[i].val == 0x0100u);
            }
        }
        return true;
    }

    uint32_t rdCamCc(uint32_t off) const { auto it = camCc.find(off); return it == camCc.end() ? 0u : it->second; }
    void wrCamCc(uint32_t off, uint32_t v) {
        if (off == kCcPll0 + kPllOpmode && (v & 1u)) camCc[kCcPll0] |= kPllLockDet;
        if (off == phyTimerRcg(3u)) { camCc[off] = v & ~(kRcgUpdate | kRcgRootOff); return; }
        if (off == phyBranch(3u) || off == phyTimerBranch(3u)) {
            camCc[off] = (v & kCbcrEnable) ? (v & ~kCbcrClkOff) : (v | kCbcrClkOff); return;
        }
        for (const auto &r : kC2Rcgs) {
            if (off == r.off) { camCc[off] = v & ~(kRcgUpdate | kRcgRootOff); return; }
        }
        for (const auto &b : kC2Branches) {
            if (off == b.off) { camCc[off] = (v & kCbcrEnable) ? (v & ~kCbcrClkOff) : (v | kCbcrClkOff); return; }
        }
        camCc[off] = v;
    }

    uint32_t rdPhy(uint32_t off) const { auto it = phy.find(off); return it == phy.end() ? 0u : it->second; }
    void wrPhy(uint32_t off, uint32_t v) { phy[off] = v; }

    void writeSyntheticRaw10(uint8_t *buf) {
        const uint32_t stride = spec.stride;
        for (uint32_t y = 0; y < spec.height; ++y) {
            uint8_t *row = buf + uint64_t(y) * stride;
            const uint16_t p0 = (y & 1u) ? synthGb : synthR;
            const uint16_t p1 = (y & 1u) ? synthB  : synthGr;
            for (uint32_t x = 0; x < spec.width; x += 4u) {
                uint8_t *g = row + (x / 4u) * 5u;
                g[0] = uint8_t(p0 >> 2);
                g[1] = uint8_t(p1 >> 2);
                g[2] = uint8_t(p0 >> 2);
                g[3] = uint8_t(p1 >> 2);
                g[4] = uint8_t((p0 & 3u) | ((p1 & 3u) << 2) | ((p0 & 3u) << 4) | ((p1 & 3u) << 6));
            }
        }
        if (corruptGuardOnFrame) {
            buf[spec.frameBytes + 123u] = 0x5au;
        }
    }

    uint32_t rdCsid(uint32_t off) {
        if (off == kCsidBufStatus && sensorStreaming && (tfe[kWm0 + kWmCfg] & kWmEnable) && framesEmitted < maxFramesToEmit) {
            if (clockUs >= 100000ULL + uint64_t(framesEmitted + 1u) * 33000ULL) {
                ++framesEmitted;
                const uint32_t slotArena = frameArenaBytes(spec.frameBytes);
                const uint32_t rel = lastArmedBus >= kIovaWindowBase ? (lastArmedBus - kIovaWindowBase) : 0u;
                const unsigned tIdx = (rel >= slotArena) ? 1u : 0u;
                ++armedTargetHits[tIdx];
                if (lastDmaCpu && rel + spec.frameBytes <= lastDmaBytes) {
                    writeSyntheticRaw10(lastDmaCpu + rel);
                }
                csid[kCsidBufStatus] |= kCsidBufRdi0;
                csid[kCsidRdiStatus] |= kRdiInputSof | kRdiInputEof | kRdiRupDone;
            }
        }
        auto it = csid.find(off);
        return it == csid.end() ? 0u : it->second;
    }
    void wrCsid(uint32_t off, uint32_t v) {
        if (off == kCsidRstCmd) { csid[kCsidTopStatus] |= kCsidRstDone; return; }
        if (off == kCsidTopClear) { csid[kCsidTopStatus] &= ~v; return; }
        if (off == kCsidBufClear) { csid[kCsidBufStatus] &= ~v; return; }
        if (off == kCsidRxClear)  { csid[kCsidRxStatus]  &= ~v; return; }
        if (off == kCsidRdiClear) { csid[kCsidRdiStatus] &= ~v; return; }
        csid[off] = v;
    }

    uint32_t rdTfe(uint32_t off) const { auto it = tfe.find(off); return it == tfe.end() ? 0u : it->second; }
    void wrTfe(uint32_t off, uint32_t v) {
        if (off == kWm0 + kWmImageAddr) lastArmedBus = v << 8;
        tfe[off] = v;
    }

    uint32_t rdSmmu(uint32_t off) const {
        if (injectSmmuFault && (off & 0xfffu) == smmu::kCbFsr && off >= 16u * 4096u) return 0x40000002u;
        auto it = smmu.find(off);
        return it == smmu.end() ? 0u : it->second;
    }
    void wrSmmu(uint32_t off, uint32_t v) { smmu[off] = v; }

    bool dmaAlloc(uint64_t bytes, DmaBuf &d) {
        ++dmaAllocCount;
        d.cpu = static_cast<uint8_t *>(calloc(1, size_t(bytes)));
        lastDmaCpu = d.cpu;
        lastDmaBytes = bytes;
        d.bytes = bytes;
        d.pageCount = uint32_t(bytes / kIovaPageBytes);
        d.pagePas = static_cast<uint64_t *>(calloc(d.pageCount, sizeof(uint64_t)));
        for (uint32_t i = 0; i < d.pageCount; ++i) d.pagePas[i] = 0x100000000ULL + uint64_t(i) * kIovaPageBytes;
        d.tablePages = tablePagesForRange(kIovaWindowBase, uint32_t(bytes));
        d.tableBytes = uint64_t(d.tablePages) * kIovaPageBytes;
        d.tables = static_cast<uint64_t *>(calloc(d.tablePages * 512u, sizeof(uint64_t)));
        for (unsigned i = 0; i < d.tablePages; ++i) d.tablePagePa[i] = 0x200000000ULL + uint64_t(i) * kIovaPageBytes;
        return true;
    }
    void dmaFree(DmaBuf &d) {
        ++dmaFreeCount;
        free(d.cpu);
        free(d.pagePas);
        free(d.tables);
        lastDmaCpu = nullptr;
        lastDmaBytes = 0;
        d = DmaBuf{};
    }
    void cacheClean(const void *, uint64_t) {}
    void cacheInvalidate(const void *, uint64_t) {}
    uint64_t nowUs() const { return clockUs; }
    uint64_t hostTicks() const { return clockUs * 24ULL; }
    void udelay(unsigned us) { clockUs += us; }
    void msleep(unsigned ms) { clockUs += uint64_t(ms) * 1000ULL; }
    void delayUs(unsigned us) { clockUs += us; }

    bool liveCancelled() const { return liveCancelAfter > 0u && liveDelivered >= liveCancelAfter; }
    void liveFrame(const uint8_t *buf, uint32_t bytes, uint32_t exposure, uint32_t gain,
                   uint64_t sequence, uint64_t sofTicks, uint64_t) {
        assert(buf && bytes == spec.frameBytes);
        assert(sequence >= 1u && sofTicks > 0u);
        ++liveDelivered;
        lastExpDelivered = exposure;
        lastGainDelivered = gain;
    }
};

int main() {
    static_assert(eldengc08a8::kRaw10Stride == 4080u, "RAW10 stride must be 4080");
    static_assert(eldengc08a8::kRaw10FrameBytes == 9987840u, "RAW10 frame bytes must be 9,987,840");
    static_assert(frameArenaBytes(eldengc08a8::kRaw10FrameBytes) == 10055680u, "single target arena");
    static_assert(frameArenaBytes(eldengc08a8::kRaw10FrameBytes) * 2u == 20111360u, "dual ping-pong arena");
    static_assert(tablePagesForRange(kIovaWindowBase, 20111360u) == 12u, "L1+L2+10xL3 = 12 table pages");
    static_assert(csiphySettle(336000000ULL, 400000000ULL) == 31u, "GC08A8 336 MHz settle count must be 31");
    static_assert(csiphyLaneMask(4u) == 0xd5u, "4-lane CSIPHY mask must be 0xd5");
    static_assert(csidRxCfg0(4u, 4u) == 0x00532103u, "CSID RX_CFG0 for 4 lanes PHY4");
    static_assert(kThumbW == 136u && kThumbH == 102u && kThumbBytes == 41616u, "24x thumbnail geometry");

    // 1. Bounded Phase C2 3-frame capture + Bayer + thumbnail
    {
        FakeC2Hw hw;
        std::vector<uint8_t> thumb(kThumbBytes, 0);
        const CaptureResult r = runCaptureC2(hw, thumb.data(), 3u);
        assert(r.ok && r.cleanOff && !r.quarantined && r.zeroLeak && r.wl2868cEndEnable == 0x80u);
        assert(r.frames == 3u && r.settle == 31u);
        assert(r.stats.guardOk && r.stats.nonZeroBytes == eldengc08a8::kRaw10FrameBytes);
        assert(r.stats.bayerMean[0] == 401u && r.stats.bayerMean[1] == 602u &&
               r.stats.bayerMean[2] == 603u && r.stats.bayerMean[3] == 201u);
        assert(r.thumbValid && thumb[0] == 100u && thumb[1] == 150u && thumb[2] == 50u);
        assert(hw.dmaAllocCount == 1u && hw.dmaFreeCount == 1u);
    }

    // 2. Continuous Phase C3 ping-pong 12-frame live stream + 50 Hz AE + clean cancel drain
    {
        FakeC2Hw hw;
        hw.maxFramesToEmit = 20u;
        hw.liveCancelAfter = 12u;
        // Simulate dark scene (luma ~110 => above black = 46 < 145) so AE boosts exposure/gain
        hw.synthR = 110u; hw.synthGr = 110u; hw.synthGb = 110u; hw.synthB = 110u;
        const CaptureResult r = runLiveC2(hw, 50u);
        assert(r.ok && r.cleanOff && !r.quarantined && r.zeroLeak && r.wl2868cEndEnable == 0x80u);
        assert(hw.liveDelivered == 12u);
        assert(hw.armedTargetHits[0] >= 5u && hw.armedTargetHits[1] >= 5u);  // verified ping-pong alternation!
        assert(r.aeSamples >= 2u);
        assert(hw.lastGainDelivered > eldengc08a8::kDefaultGain);  // AE boosted gain for dark scene!
        assert(hw.dmaAllocCount == 1u && hw.dmaFreeCount == 1u);
        assert(!hw.railsOn && !hw.mclkOn && !hw.mm1On && !hw.hfAxiOn && !hw.sensorStreaming);
    }

    // 3. Live guard corruption MUST trigger quarantine (DMA pinned, S2CR faulted)
    {
        FakeC2Hw hw;
        hw.maxFramesToEmit = 5u;
        hw.liveCancelAfter = 5u;
        hw.corruptGuardOnFrame = true;
        const CaptureResult r = runLiveC2(hw, 50u);
        assert(!r.ok && r.quarantined && r.guardFault && !r.cleanOff);
        assert(hw.dmaAllocCount == 1u && hw.dmaFreeCount == 0u);
        assert(hw.rdSmmu(smmu::s2crOff(r.smmuSlot)) == smmu::kS2crFault);
    }

    // 4. SMMU fault MUST trigger quarantine
    {
        FakeC2Hw hw;
        hw.injectSmmuFault = true;
        const CaptureResult r = runCaptureC2(hw, nullptr, 1u);
        assert(!r.ok && r.quarantined && (r.fault.fsr & smmu::kFsrFaults) != 0u);
        assert(hw.dmaFreeCount == 0u);
    }

    // 5. Rear S5KJNS Phase R1 3-cycle probe + Phase R2/R3 12-frame 4080x3072 ping-pong live + 50 Hz AE + 36 MiB SMMU
    {
        FakeC2Hw hw(rearSpec());
        const auto pr = eldens5kjns::probeRear(hw, 3u);
        assert(pr.ok && pr.zeroLeak && pr.chipId == 0x38eeu && pr.cyclesPassed == 3u && pr.wl2868cEndEnable == 0x80u);
        assert(!hw.railsOn && !hw.mclkOn && !hw.resetOwned);
    }
    {
        FakeC2Hw hw(rearSpec());
        hw.maxFramesToEmit = 14u;
        hw.liveCancelAfter = 12u;
        hw.synthR = 100u; hw.synthGr = 100u; hw.synthGb = 100u; hw.synthB = 100u;
        const CaptureResult r = runLiveSensor(hw, rearSpec(), 50u);
        assert(r.ok && r.cleanOff && !r.quarantined && r.zeroLeak && r.wl2868cEndEnable == 0x80u);
        assert(r.chipId == 0x38eeu && r.settle == 29u);
        assert(hw.liveDelivered == 12u);
        assert(hw.armedTargetHits[0] >= 5u && hw.armedTargetHits[1] >= 5u);
        assert(r.aeSamples >= 2u);
        assert(hw.lastGainDelivered > eldens5kjns::kDefaultGain || hw.lastExpDelivered > eldens5kjns::kDefaultExp);
        assert(hw.reg16Writes >= 325u);
        assert(hw.dmaAllocCount == 1u && hw.dmaFreeCount == 1u);
        assert(!hw.railsOn && !hw.mclkOn && !hw.mm1On && !hw.hfAxiOn && !hw.sensorStreaming);
    }

    puts("elden_camera_c2_host: ALL PASS (Front GC08A8 C2/C3 + Rear S5KJNS R1/R2/R3 4080x3072 ping-pong live + AE, quarantine fence)");
    return 0;
}
