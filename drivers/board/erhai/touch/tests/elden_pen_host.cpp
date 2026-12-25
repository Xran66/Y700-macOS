// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../EldenPen.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

using namespace erhaitouch::eldenpen;

static void putBe16(uint8_t *p, uint16_t v) {
    p[0] = uint8_t(v >> 8);
    p[1] = uint8_t(v & 0xff);
}
static uint16_t getLe16(const uint8_t *p) {
    return uint16_t(p[0] | (uint16_t(p[1]) << 8));
}

int main() {
    // 1. Descriptor sanity (both portrait and rot90)
    assert(kDescriptorPortrait.length > 40 && kDescriptorPortrait.length < 128);
    assert(kDescriptorRot90.length == kDescriptorPortrait.length);

    Decoder dec;
    uint8_t pkt[kFrameReadBytes];
    memset(pkt, 0, sizeof(pkt));
    Sample s{};

    // 2. Coordinate packet with NON-ZERO additive checksum tail_raw (0x5a) MUST be accepted!
    pkt[65] = 0x01;
    putBe16(pkt + 66, 1000);   // rawX
    putBe16(pkt + 68, 2000);   // rawY
    putBe16(pkt + 70, 4095);   // full AP501U pressure
    pkt[72] = uint8_t(int8_t(-25)); // signed tiltX = -25
    pkt[73] = uint8_t(int8_t(40));  // signed tiltY = +40
    putBe16(pkt + 74, 12);     // distance
    pkt[76] = 0x01;            // barrel button
    pkt[77] = 85;              // battery_raw
    pkt[78] = 0x5a;            // non-zero tail_raw (NOT a checksum!)
    assert(dec.decode(pkt, sizeof(pkt), s) == DecodeKind::Sample);
    assert(s.x == 1000 && s.y == 2000 && s.pressure == 4095);
    assert(s.tiltX == -25 && s.tiltY == 40);
    assert(s.flags == (kInRange | kTip | kBarrel));
    assert(s.batteryRaw == 85);

    // 3. Pack with fixedRot90=true, deg=0 -> x = 30399 - 2000 = 28399, y = 1000, tiltX = -40, tiltY = -25
    uint8_t rep[kReportBytes] = {};
    assert(packReport(s, true, 0, rep));
    assert(rep[0] == kReportId);
    assert(rep[1] == (kInRange | kTip | kBarrel));
    assert(getLe16(rep + 2) == 28399);
    assert(getLe16(rep + 4) == 1000);
    assert(getLe16(rep + 6) == 4095);
    assert(int8_t(rep[8]) == -40 && int8_t(rep[9]) == -25);

    // 4. Identity (0xF0) & Info (0xF2) must not drop active contact
    memset(pkt, 0, sizeof(pkt));
    pkt[65] = 0xf0; pkt[66] = 0xaa; pkt[71] = 0x55;
    assert(dec.decode(pkt, sizeof(pkt), s) == DecodeKind::Identity);
    assert(dec.active && dec.lastIdentity[0] == 0xaa && dec.lastIdentity[5] == 0x55);

    // 5. Out-of-range pressure (4096) or tilt (-61) MUST be rejected as RangeDrop
    memset(pkt, 0, sizeof(pkt));
    pkt[65] = 0x01; putBe16(pkt + 66, 500); putBe16(pkt + 68, 500); putBe16(pkt + 70, 4096);
    assert(dec.decode(pkt, sizeof(pkt), s) == DecodeKind::RangeDrop);
    putBe16(pkt + 70, 100); pkt[72] = uint8_t(int8_t(-61));
    assert(dec.decode(pkt, sizeof(pkt), s) == DecodeKind::RangeDrop);

    // 6. Release (0xFF) emits Release once, then Ignore if repeated
    memset(pkt, 0, sizeof(pkt));
    pkt[65] = 0xff;
    assert(dec.decode(pkt, sizeof(pkt), s) == DecodeKind::Release);
    assert(s.flags == 0 && s.pressure == 0 && s.x == 1000 && s.y == 2000);
    assert(dec.decode(pkt, sizeof(pkt), s) == DecodeKind::Ignore);

    printf("EldenPen AP501U host tests: PASSED\n");
    return 0;
}
