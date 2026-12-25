// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room Lenovo Legion Y700 Gen 4 (TB322FC / elden) AP501U SPI stylus decoder & HID codec.
// Hardware contract verified from stock TB322FC NT36536 firmware (109-byte buffer, pen bytes 65..78
// after stripping SPI address byte): 19040x30400 sensor axes, 0..4095 pressure, signed +/-60 deg tilt,
// no ColorOS 0x7f mailbox writes, no unverified 14-byte pen checksum.
#pragma once

#include "TouchRotation.h"
#include <stddef.h>
#include <stdint.h>

namespace erhaitouch::eldenpen {

constexpr int32_t kSensorW = 19040;
constexpr int32_t kSensorH = 30400;
constexpr int32_t kPressureMax = 4095;
constexpr int32_t kTiltMax = 60;
constexpr size_t kFrameReadBytes = 80; // 65B finger+checksum + 15B AP501U pen block (payload[65..79])
constexpr uint8_t kReportId = 1;
constexpr size_t kReportBytes = 10;

constexpr uint8_t kTip = 1u << 0;
constexpr uint8_t kBarrel = 1u << 1;
constexpr uint8_t kEraser = 1u << 2;
constexpr uint8_t kInvert = 1u << 3;
constexpr uint8_t kInRange = 1u << 4;

enum class DecodeKind : uint8_t {
    Ignore = 0,
    Sample,
    Release,
    Identity,
    Info,
    RangeDrop,
};

struct PenDescriptor {
    uint8_t bytes[128] = {};
    size_t length = 0;
};

constexpr PenDescriptor makeDescriptor(int32_t xMax, int32_t yMax) {
    PenDescriptor d;
    auto emit = [&](uint8_t tag, int32_t val, unsigned sz = 1) {
        d.bytes[d.length++] = uint8_t(tag | sz);
        const unsigned n = (sz == 3) ? 4u : sz;
        for (unsigned i = 0; i < n; ++i)
            d.bytes[d.length++] = uint8_t(uint32_t(val) >> (8u * i));
    };
    emit(0x04, 0x0d);       // Usage Page (Digitizers)
    emit(0x08, 0x02);       // Usage (Pen)
    emit(0xa0, 0x01);       // Collection (Application)
    emit(0x84, kReportId);  // Report ID (1)
    emit(0x08, 0x20);       // Usage (Stylus)
    emit(0xa0, 0x02);       // Collection (Logical)
    // 5 switch bits: Tip, Barrel, Eraser, Invert, In Range + 3 padding bits
    emit(0x08, 0x42); emit(0x08, 0x44); emit(0x08, 0x45); emit(0x08, 0x3c); emit(0x08, 0x32);
    emit(0x14, 0); emit(0x24, 1); emit(0x64, 0); emit(0x74, 1); emit(0x94, 5); emit(0x80, 0x02);
    emit(0x14, 0); emit(0x24, 1); emit(0x64, 0); emit(0x74, 1); emit(0x94, 3); emit(0x80, 0x03);
    // Generic Desktop X / Y (16-bit absolute)
    emit(0x04, 0x01);
    emit(0x08, 0x30);
    emit(0x14, 0); emit(0x24, xMax, 2); emit(0x64, 0); emit(0x74, 16); emit(0x94, 1); emit(0x80, 0x02);
    emit(0x08, 0x31);
    emit(0x14, 0); emit(0x24, yMax, 2); emit(0x64, 0); emit(0x74, 16); emit(0x94, 1); emit(0x80, 0x02);
    // Digitizer Tip Pressure (0..4095, 16-bit)
    emit(0x04, 0x0d);
    emit(0x08, 0x30);
    emit(0x14, 0); emit(0x24, kPressureMax, 2); emit(0x64, 0); emit(0x74, 16); emit(0x94, 1); emit(0x80, 0x02);
    // X Tilt / Y Tilt (-60..+60 deg, signed 8-bit)
    emit(0x08, 0x3d); emit(0x08, 0x3e);
    emit(0x14, -kTiltMax); emit(0x24, kTiltMax); emit(0x64, 0x14); emit(0x74, 8); emit(0x94, 2); emit(0x80, 0x02);
    emit(0xc0, 0, 0);
    emit(0xc0, 0, 0);
    return d;
}

constexpr PenDescriptor kDescriptorPortrait = makeDescriptor(kSensorW - 1, kSensorH - 1);
constexpr PenDescriptor kDescriptorRot90 = makeDescriptor(kSensorH - 1, kSensorW - 1);

struct Sample {
    int32_t x = 0;
    int32_t y = 0;
    int32_t pressure = 0;
    int8_t tiltX = 0;
    int8_t tiltY = 0;
    uint8_t flags = 0;
    uint8_t batteryRaw = 0;
};

struct Decoder {
    Sample last{};
    bool active = false;
    uint8_t lastIdentity[6] = {};
    uint32_t lastSerial = 0;
    uint16_t lastVendor = 0;
    uint16_t lastProduct = 0;

    static inline uint16_t be16(const uint8_t *p) {
        return uint16_t((uint16_t(p[0]) << 8u) | p[1]);
    }
    static inline int8_t s8(uint8_t b) {
        return int8_t(b < 128u ? int(b) : int(b) - 256);
    }

    DecodeKind decode(const uint8_t *payload, size_t len, Sample &out) {
        if (!payload || len < kFrameReadBytes) return DecodeKind::Ignore;
        const uint8_t *p = payload + 65; // stock point_data[66..79] after SPI addr strip
        const uint8_t kind = p[0];
        if (kind == 0xffu) {
            out = last;
            out.flags = 0;
            out.pressure = 0;
            out.tiltX = 0;
            out.tiltY = 0;
            const bool wasActive = active;
            active = false;
            return wasActive ? DecodeKind::Release : DecodeKind::Ignore;
        }
        if (kind == 0xf0u) {
            for (unsigned i = 0; i < 6; ++i) lastIdentity[i] = p[1 + i];
            return DecodeKind::Identity;
        }
        if (kind == 0xf2u) {
            lastSerial = uint32_t(p[1]) | (uint32_t(p[2]) << 8u) | (uint32_t(p[3] & 0x3fu) << 16u);
            lastVendor = uint16_t((p[3] >> 6u) | (uint16_t(p[4]) << 2u) | (uint16_t(p[5] & 0x3fu) << 10u));
            lastProduct = uint16_t((p[5] >> 6u) | (uint16_t(p[6]) << 2u) | (uint16_t(p[7] & 0x3fu) << 10u));
            return DecodeKind::Info;
        }
        if (kind != 0x01u) return DecodeKind::Ignore;

        const int32_t rx = int32_t(be16(p + 1));
        const int32_t ry = int32_t(be16(p + 3));
        const int32_t pressure = int32_t(be16(p + 5));
        const int8_t tx = s8(p[7]);
        const int8_t ty = s8(p[8]);
        const uint16_t distance = be16(p + 9);
        const uint8_t buttons = p[11] & 0x03u;
        const uint8_t batt = p[12];

        if (rx < 0 || rx > kSensorW || ry < 0 || ry > kSensorH ||
            pressure < 0 || pressure > kPressureMax ||
            tx < -kTiltMax || tx > kTiltMax || ty < -kTiltMax || ty > kTiltMax) {
            return DecodeKind::RangeDrop;
        }

        const int32_t cx = (rx == kSensorW) ? (kSensorW - 1) : rx;
        const int32_t cy = (ry == kSensorH) ? (kSensorH - 1) : ry;
        const bool inRange = (pressure != 0 || distance != 0);
        if (!inRange) {
            out = last;
            out.flags = 0;
            out.pressure = 0;
            out.tiltX = 0;
            out.tiltY = 0;
            const bool wasActive = active;
            active = false;
            return wasActive ? DecodeKind::Release : DecodeKind::Ignore;
        }

        uint8_t flags = kInRange;
        if (pressure != 0) flags |= kTip;
        if (buttons & 1u) flags |= kBarrel;
        if (buttons & 2u) flags |= kEraser;

        out = {cx, cy, pressure, tx, ty, flags, batt};
        last = out;
        active = true;
        return DecodeKind::Sample;
    }
};

// Map raw portrait sensor sample into HID report coordinates matching ErhaiTouchScreenHID:
// fixedRot90=true applies CW90 (x,y)->(kSensorH-1-y, x) matching Nt36536.cpp processContacts();
// deg (0/90/180/270) applies runtime WindowServer rotation via pat_rotate().
inline bool packReport(Sample s, bool fixedRot90, uint32_t deg, uint8_t out[kReportBytes]) {
    if (!out) return false;
    int32_t w = kSensorW, h = kSensorH;
    int32_t x = s.x, y = s.y;
    int32_t tx = s.tiltX, ty = s.tiltY;
    if (fixedRot90) {
        const int32_t nx = (kSensorH - 1) - y;
        const int32_t ny = x;
        const int32_t ntx = -ty;
        const int32_t nty = tx;
        x = nx; y = ny; tx = ntx; ty = nty;
        w = kSensorH; h = kSensorW;
    }
    const PatPoint rp = pat_rotate(deg, x, y, w, h);
    const int32_t rxMax = rp.width - 1;
    const int32_t ryMax = rp.height - 1;
    const int32_t descXMax = (fixedRot90 ? kSensorH : kSensorW) - 1;
    const int32_t descYMax = (fixedRot90 ? kSensorW : kSensorH) - 1;
    const int32_t outX = int32_t((int64_t(rp.x) * descXMax + rxMax / 2) / rxMax);
    const int32_t outY = int32_t((int64_t(rp.y) * descYMax + ryMax / 2) / ryMax);
    int32_t rtx = tx, rty = ty;
    switch (deg) {
    case 90:  rtx = -ty; rty = tx; break;
    case 180: rtx = -tx; rty = -ty; break;
    case 270: rtx = ty;  rty = -tx; break;
    default:  break;
    }
    const uint8_t flags = (s.flags & kInRange) ? s.flags : 0u;
    const int32_t pressure = (flags & (kTip | kEraser)) ? s.pressure : 0;
    if (!flags) { rtx = 0; rty = 0; }
    out[0] = kReportId;
    out[1] = flags;
    out[2] = uint8_t(outX & 0xff);
    out[3] = uint8_t((outX >> 8) & 0xff);
    out[4] = uint8_t(outY & 0xff);
    out[5] = uint8_t((outY >> 8) & 0xff);
    out[6] = uint8_t(pressure & 0xff);
    out[7] = uint8_t((pressure >> 8) & 0xff);
    out[8] = uint8_t(int8_t(rtx));
    out[9] = uint8_t(int8_t(rty));
    return true;
}

} // namespace erhaitouch::eldenpen
