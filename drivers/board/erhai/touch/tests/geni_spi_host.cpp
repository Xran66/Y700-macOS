// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include "../GeniSpi.h"

using namespace erhaitouch::genispi;

struct FakeSe {
    uint32_t txLen = 0, rxLen = 0, cmd0 = 0, irqStat = 0, status = 0;
    std::vector<uint8_t> txWire;
    std::vector<uint32_t> rxFifo;
    size_t rxPos = 0;
    uint64_t ticks = 0;

    void stageRx(const std::vector<uint8_t> &bytes) {
        rxFifo.clear();
        rxPos = 0;
        for (size_t i = 0; i < bytes.size(); i += 4) {
            uint32_t w = 0;
            for (size_t b = 0; b < 4 && i + b < bytes.size(); ++b)
                w |= uint32_t(bytes[i + b]) << (8 * b);
            rxFifo.push_back(w);
        }
    }
    uint32_t rd(uint32_t off) {
        switch (off) {
            case kGeniStatus: return status;
            case kTxFifoStatus: return 0;
            case kRxFifoStatus: return uint32_t(rxFifo.size() - rxPos);
            case kRxFifo: return rxPos < rxFifo.size() ? rxFifo[rxPos++] : 0u;
            case kMIrqStatus: return irqStat;
            default: return 0;
        }
    }
    void wr(uint32_t off, uint32_t v) {
        switch (off) {
            case kSpiTxTransLen: txLen = v; break;
            case kSpiRxTransLen: rxLen = v; break;
            case kMCmd0:
                cmd0 = v;
                txWire.clear();
                irqStat = 0;
                status = kMCmdActive;
                break;
            case kTxFifo: {
                const size_t rem = txLen - txWire.size();
                const size_t n = rem < 4 ? rem : 4;
                for (size_t b = 0; b < n; ++b) txWire.push_back(uint8_t(v >> (8 * b)));
                if (txWire.size() >= txLen) {
                    irqStat = kMCmdDone;
                    status = 0;
                }
                break;
            }
            case kMIrqClear: irqStat &= ~v; break;
            default: break;
        }
    }
};

int main() {
    // 1. Clock choice & DFS decoding
    assert(decodeDfsLevelHz((1u << 8) | 11u, 0, 0) == 100000000u);  // GPLL0 / 6
    assert(decodeDfsLevelHz((0u << 8) | 1u, 0, 0) == 19200000u);    // TCXO / 1
    assert(decodeDfsLevelHz((6u << 8) | 7u, 0, 0) == 75000000u);    // GPLL0_EVEN / 4
    // M/N mode: 300 MHz * 4 / 15 = 80 MHz -> N-M = 11 -> ~11
    assert(decodeDfsLevelHz((6u << 8) | 1u | (2u << 12), 4u, ~11u) == 80000000u);

    const uint32_t dfsLevels[] = {19200000u, 50000000u, 100000000u};
    const auto clk = chooseSpiClock(10000000u, dfsLevels, 3, true);
    assert(clk.ok && clk.actualHz == 10000000u && clk.divider == 5u && clk.level == 1u);

    // 2. FIFO depth decoding for QUPv3 3.10+ (wide mask)
    assert(decodeFifoDepth((32u << 24) | (16u << 16), 0x30100000u) == 16u);
    assert(decodeFifoWidth((32u << 24) | (16u << 16)) == 32u);
    assert(decodeProto(0x00000102u) == kProtoSpi);

    // 3. Prefixed pure-TX transfer (1 header + 7 bytes = 8 bytes -> 2 FIFO words)
    FakeSe se{};
    uint8_t hdr = 0x85;
    uint8_t payload[7] = {1, 2, 3, 4, 5, 6, 7};
    bool ok = fifoTransfer(
        [&](uint32_t o) { return se.rd(o); },
        [&](uint32_t o, uint32_t v) { se.wr(o, v); },
        [&]() { return se.ticks++; },
        [&](uint32_t us) { se.ticks += us; },
        16u, &hdr, 1u, payload, 7u, nullptr, 0u, 0u);
    assert(ok);
    assert((se.cmd0 >> kOpcodeShift) == kSpiCmdTxOnly);
    assert(se.txLen == 8u && se.txWire.size() == 8u);
    assert(se.txWire[0] == 0x85 && se.txWire[1] == 1 && se.txWire[7] == 7);

    // 4. Full-duplex TX+RX readAfter2 (2 header bytes + 80 payload bytes = 82 bytes)
    FakeSe se2{};
    std::vector<uint8_t> fakeRx(82);
    fakeRx[0] = 0xde; fakeRx[1] = 0xad;
    for (size_t i = 0; i < 80; ++i) fakeRx[2 + i] = uint8_t(0x30 + i);
    se2.stageRx(fakeRx);
    uint8_t pfx[2] = {0x04, 0x00};
    uint8_t out[80]{};
    ok = fifoTransfer(
        [&](uint32_t o) { return se2.rd(o); },
        [&](uint32_t o, uint32_t v) { se2.wr(o, v); },
        [&]() { return se2.ticks++; },
        [&](uint32_t us) { se2.ticks += us; },
        16u, pfx, 2u, nullptr, 0u, out, 2u, 80u);
    assert(ok);
    assert((se2.cmd0 >> kOpcodeShift) == kSpiCmdTxRx);
    assert(se2.txLen == 82u && se2.rxLen == 82u && se2.txWire.size() == 82u);
    assert(se2.txWire[0] == 0x04 && se2.txWire[1] == 0x00 && se2.txWire[81] == 0x00);
    for (size_t i = 0; i < 80; ++i) assert(out[i] == uint8_t(0x30 + i));

    printf("GENI_SPI_HOST_PASS\n");
    return 0;
}
