// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit & negative-case tests for EldenVirtualKbdHID protocol (VirtualKbdHid.h).

#include "../VirtualKbdHid.h"
#include <assert.h>
#include <stdio.h>

using namespace erhaitouch::vkbd;

int main() {
    assert(sizeof(kVirtualKbdDescriptor) > 60);
    assert(sizeof(kCtrlDescriptor) == 23);
    assert(kVendorId == 0x1af4u && kKbdProductId == 0x4b42u && kCtrlProductId == 0x4b43u);

    uint8_t pkt[kInjectReportLen] = {};
    const uint8_t rawKeys[] = {0x04, 0x05, 0x04, 0x00, 0x06, 0x07, 0x08, 0x09, 0x0a};
    encodeSetKeyState(kModLCmd | kModLShift, rawKeys, sizeof(rawKeys), pkt);
    DecodedPacket dec{};
    assert(decodeInjectReport(pkt, dec));
    assert(dec.op == kOpSetKeyState);
    assert(dec.mods == (kModLCmd | kModLShift));
    assert(dec.keys[0] == 0x04 && dec.keys[1] == 0x05 && dec.keys[2] == 0x06);
    assert(dec.keys[3] == 0x07 && dec.keys[4] == 0x08 && dec.keys[5] == 0x09);

    uint8_t kbdRep[kKbdReportLen] = {};
    buildBootKbdReport(dec.mods, dec.keys, kbdRep);
    assert(kbdRep[0] == kKbdReportId && kbdRep[1] == dec.mods && kbdRep[2] == 0u);
    assert(kbdRep[3] == 0x04 && kbdRep[8] == 0x09);

    encodeConsumerTap(0x029Du, pkt);
    assert(decodeInjectReport(pkt, dec));
    assert(dec.op == kOpConsumerTap && dec.consumerUsage == 0x029Du);
    uint8_t conRep[kConsumerReportLen] = {};
    buildConsumerReport(dec.consumerUsage, conRep);
    assert(conRep[0] == kConsumerReportId && conRep[1] == 0x9Du && conRep[2] == 0x02u);

    encodeKeyTap(kModLCmd, 0x06u, pkt);
    assert(decodeInjectReport(pkt, dec));
    assert(dec.op == kOpKeyTap && dec.mods == kModLCmd && dec.keys[0] == 0x06u);

    encodeClearAll(pkt);
    assert(decodeInjectReport(pkt, dec));
    assert(dec.op == kOpClearAll);

    // Negative cases
    encodeSetKeyState(kModLShift, rawKeys, 1, pkt);
    pkt[11] ^= 0x01u;
    assert(!decodeInjectReport(pkt, dec));

    encodeSetKeyState(kModLShift, rawKeys, 1, pkt);
    pkt[0] = 0x06u;
    pkt[11] = computeChecksum(pkt);
    assert(!decodeInjectReport(pkt, dec));

    encodeSetKeyState(kModLShift, rawKeys, 1, pkt);
    pkt[1] = static_cast<uint8_t>((2u << 4) | kOpSetKeyState);
    pkt[11] = computeChecksum(pkt);
    assert(!decodeInjectReport(pkt, dec));

    memset(pkt, 0, sizeof(pkt));
    pkt[0] = kInjectReportId;
    pkt[1] = static_cast<uint8_t>((kInjectVersion << 4) | kOpSetKeyState);
    pkt[3] = 0x01u;
    pkt[11] = computeChecksum(pkt);
    assert(!decodeInjectReport(pkt, dec));

    pkt[3] = 0xE0u;
    pkt[11] = computeChecksum(pkt);
    assert(!decodeInjectReport(pkt, dec));

    encodeConsumerTap(0x0000u, pkt);
    assert(!decodeInjectReport(pkt, dec));
    encodeConsumerTap(0x0400u, pkt);
    assert(!decodeInjectReport(pkt, dec));

    encodeKeyTap(0u, 0x00u, pkt);
    assert(!decodeInjectReport(pkt, dec));

    // Watchdog state machine
    WatchdogState wd{};
    watchdogInit(wd);
    const uint8_t keyA[kMaxKeys] = {0x04u, 0, 0, 0, 0, 0};
    watchdogUpdate(wd, kModLCmd, keyA, 1000u);
    assert(wd.hasActiveInput);
    assert(!watchdogExpired(wd, 3999u));
    watchdogUpdate(wd, kModLCmd, keyA, 3500u);
    assert(!watchdogExpired(wd, 6499u));
    assert(watchdogExpired(wd, 6500u));
    assert(!wd.hasActiveInput && wd.activeMods == 0u && wd.activeKeys[0] == 0u);
    assert(wd.watchdogReleases == 1u);
    assert(!watchdogExpired(wd, 10000u));
    assert(wd.watchdogReleases == 1u);

    watchdogUpdate(wd, kModLShift, keyA, 12000u);
    watchdogClear(wd);
    assert(!watchdogExpired(wd, 20000u));

    printf("virtual_kbd_host: ALL PASS (descriptor + codec + negative + watchdog)\n");
    return 0;
}
