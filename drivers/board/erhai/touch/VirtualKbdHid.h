// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Lenovo Y700 Gen 4 (elden) macOS bring-up contributors.
// Protocol architecture inspired by GuangYiDing/OPPO-Pad-Mini-macOS-Release (BSD-2-Clause-Patent).
//
// Zero-kernel-dependency protocol & HID descriptors for EldenVirtualKbdHID:
//   1. EldenVirtualKbdHID (VID 0x1af4, PID 0x4b42, Transport "USB", Built-In):
//      - Report ID 3 (9 bytes): Standard USB HID Boot Keyboard 6KRO [3, mods, 0, k0..k5]
//      - Report ID 4 (3 bytes): Consumer Control [4, usage_lo, usage_hi] (brightness/media/globe)
//   2. EldenKbdCtrlHID (VID 0x1af4, PID 0x4b43, UsagePage 0xFF00 / Usage 0x01):
//      - Feature Report ID 7 (12 bytes): [id=7, (ver<<4)|op, payload(9), xor_csum]
//      - Zero TCC / Accessibility prompts for non-root userland keyboards (EldenKeyboard.app).
//      - Works inside macOS Secure Event Input (login screen, password fields, sudo).

#ifndef ELDEN_VIRTUAL_KBD_HID_H
#define ELDEN_VIRTUAL_KBD_HID_H

#include <stdint.h>
#include <string.h>

namespace erhaitouch {
namespace vkbd {

constexpr uint32_t kVendorId       = 0x1af4u; // 6900 (matches ErhaiTouchHID family; non-Apple)
constexpr uint32_t kKbdProductId   = 0x4b42u; // 19266 ('KB') — Virtual Keyboard + Consumer
constexpr uint32_t kCtrlProductId  = 0x4b43u; // 19267 ('KC') — Vendor Control 0xFF00 (zero-TCC)
constexpr uint32_t kKbdLocationId  = 0x454b4200u; // 'EKB\0'
constexpr uint32_t kCtrlLocationId = 0x454b4300u; // 'EKC\0'

constexpr uint8_t  kKbdReportId       = 0x03u;
constexpr uint32_t kKbdReportLen      = 9u;    // [id=3, mods, reserved, k0..k5]
constexpr uint8_t  kConsumerReportId  = 0x04u;
constexpr uint32_t kConsumerReportLen = 3u;    // [id=4, usage_lo, usage_hi]

constexpr uint8_t  kInjectReportId    = 0x07u;
constexpr uint32_t kInjectReportLen   = 12u;   // [id=7, (ver<<4)|op, payload(9), csum]
constexpr uint8_t  kInjectVersion     = 1u;
constexpr uint32_t kMaxKeys           = 6u;    // 6KRO
constexpr uint8_t  kChecksumSeed      = 0x5Au;
constexpr uint16_t kMaxConsumerUsage  = 0x03FFu;
constexpr uint32_t kWatchdogTimeoutMs = 3000u; // Auto-release stuck keys after 3s silence
constexpr uint32_t kTapReleaseMs      = 14u;   // Auto-release duration for one-shot taps

// Standard USB HID Boot Keyboard (Report ID 3) + Consumer Control (Report ID 4)
constexpr uint8_t kVirtualKbdDescriptor[] = {
    // Collection 1: Generic Desktop / Keyboard
    0x05, 0x01,               // Usage Page (Generic Desktop)
    0x09, 0x06,               // Usage (Keyboard)
    0xa1, 0x01,               // Collection (Application)
    0x85, kKbdReportId,       //   Report ID (3)
    0x05, 0x07,               //   Usage Page (Keyboard/Keypad)
    0x19, 0xe0,               //   Usage Minimum (Left Control)
    0x29, 0xe7,               //   Usage Maximum (Right GUI)
    0x15, 0x00,               //   Logical Minimum (0)
    0x25, 0x01,               //   Logical Maximum (1)
    0x75, 0x01,               //   Report Size (1)
    0x95, 0x08,               //   Report Count (8)
    0x81, 0x02,               //   Input (Data, Var, Abs) - Modifiers
    0x95, 0x01,               //   Report Count (1)
    0x75, 0x08,               //   Report Size (8)
    0x81, 0x01,               //   Input (Const) - Reserved
    0x95, 0x05,               //   Report Count (5)
    0x75, 0x01,               //   Report Size (1)
    0x05, 0x08,               //   Usage Page (LEDs)
    0x19, 0x01,               //   Usage Minimum (Num Lock)
    0x29, 0x05,               //   Usage Maximum (Kana)
    0x91, 0x02,               //   Output (Data, Var, Abs) - LEDs
    0x95, 0x01,               //   Report Count (1)
    0x75, 0x03,               //   Report Size (3)
    0x91, 0x01,               //   Output (Const) - LED padding
    0x95, 0x06,               //   Report Count (6)
    0x75, 0x08,               //   Report Size (8)
    0x15, 0x00,               //   Logical Minimum (0)
    0x26, 0xff, 0x00,         //   Logical Maximum (255)
    0x05, 0x07,               //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,               //   Usage Minimum (0)
    0x2a, 0xff, 0x00,         //   Usage Maximum (255)
    0x81, 0x00,               //   Input (Data, Array) - 6 Keycodes
    0xc0,                     // End Collection

    // Collection 2: Consumer Control (brightness, media, globe)
    0x05, 0x0c,               // Usage Page (Consumer)
    0x09, 0x01,               // Usage (Consumer Control)
    0xa1, 0x01,               // Collection (Application)
    0x85, kConsumerReportId,  //   Report ID (4)
    0x15, 0x00,               //   Logical Minimum (0)
    0x26, 0xff, 0x03,         //   Logical Maximum (0x03FF)
    0x19, 0x00,               //   Usage Minimum (0)
    0x2a, 0xff, 0x03,         //   Usage Maximum (0x03FF)
    0x75, 0x10,               //   Report Size (16)
    0x95, 0x01,               //   Report Count (1)
    0x81, 0x00,               //   Input (Data, Array)
    0xc0,                     // End Collection
};

// Vendor-Defined Control HID (UsagePage 0xFF00 / Usage 0x01, Feature Report ID 7, 11 data bytes + ID = 12)
constexpr uint8_t kCtrlDescriptor[] = {
    0x06, 0x00, 0xff,         // Usage Page (Vendor Defined 0xFF00)
    0x09, 0x01,               // Usage (0x01 - Elden Virtual Keyboard Control)
    0xa1, 0x01,               // Collection (Application)
    0x85, kInjectReportId,    //   Report ID (7)
    0x09, 0x03,               //   Usage (0x03 - Virtual Keyboard Inject)
    0x15, 0x00,               //   Logical Minimum (0)
    0x26, 0xff, 0x00,         //   Logical Maximum (255)
    0x75, 0x08,               //   Report Size (8)
    0x95, 0x0b,               //   Report Count (11 data bytes)
    0xb1, 0x02,               //   Feature (Data, Var, Abs)
    0xc0,                     // End Collection
};

enum InjectOp : uint8_t {
    kOpSetKeyState = 1u, // Real-time 6KRO state: mods + keys[6]
    kOpConsumerTap = 2u, // Consumer Control one-shot tap (16-bit usage)
    kOpClearAll    = 3u, // Immediately release all modifiers & keys
    kOpKeyTap      = 4u, // Atomic single-key tap: mods + key (down -> auto-release)
};

constexpr uint8_t kModLCtrl  = 1u << 0;
constexpr uint8_t kModLShift = 1u << 1;
constexpr uint8_t kModLOpt   = 1u << 2;
constexpr uint8_t kModLCmd   = 1u << 3;
constexpr uint8_t kModRCtrl  = 1u << 4;
constexpr uint8_t kModRShift = 1u << 5;
constexpr uint8_t kModROpt   = 1u << 6;
constexpr uint8_t kModRCmd   = 1u << 7;

struct DecodedPacket {
    uint8_t  version;
    InjectOp op;
    uint8_t  mods;
    uint8_t  keys[kMaxKeys];
    uint16_t consumerUsage;
};

struct WatchdogState {
    uint8_t  activeMods;
    uint8_t  activeKeys[kMaxKeys];
    bool     hasActiveInput;
    uint64_t lastActivityMs;
    uint32_t watchdogReleases;
};

inline bool isValidKeyUsage(uint8_t usage) {
    return usage >= 0x04u && usage <= 0xDFu;
}

inline uint32_t normalizeKeys(const uint8_t *in, uint32_t count, uint8_t out[kMaxKeys]) {
    memset(out, 0, kMaxKeys);
    if (!in || count == 0u) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < count && n < kMaxKeys; ++i) {
        const uint8_t u = in[i];
        if (!isValidKeyUsage(u)) continue;
        bool dup = false;
        for (uint32_t j = 0u; j < n; ++j) {
            if (out[j] == u) { dup = true; break; }
        }
        if (!dup) out[n++] = u;
    }
    return n;
}

inline uint8_t computeChecksum(const uint8_t buf[kInjectReportLen]) {
    uint8_t x = kChecksumSeed;
    for (uint32_t i = 0u; i < kInjectReportLen - 1u; ++i) x ^= buf[i];
    return x;
}

inline void encodeSetKeyState(uint8_t mods, const uint8_t *keys, uint32_t count,
                              uint8_t out[kInjectReportLen]) {
    memset(out, 0, kInjectReportLen);
    out[0] = kInjectReportId;
    out[1] = static_cast<uint8_t>((kInjectVersion << 4) | static_cast<uint8_t>(kOpSetKeyState));
    out[2] = mods;
    uint8_t norm[kMaxKeys] = {};
    normalizeKeys(keys, count, norm);
    memcpy(out + 3, norm, kMaxKeys);
    out[11] = computeChecksum(out);
}

inline void encodeConsumerTap(uint16_t usage, uint8_t out[kInjectReportLen]) {
    memset(out, 0, kInjectReportLen);
    out[0] = kInjectReportId;
    out[1] = static_cast<uint8_t>((kInjectVersion << 4) | static_cast<uint8_t>(kOpConsumerTap));
    out[9] = static_cast<uint8_t>(usage & 0xffu);
    out[10] = static_cast<uint8_t>((usage >> 8) & 0xffu);
    out[11] = computeChecksum(out);
}

inline void encodeClearAll(uint8_t out[kInjectReportLen]) {
    memset(out, 0, kInjectReportLen);
    out[0] = kInjectReportId;
    out[1] = static_cast<uint8_t>((kInjectVersion << 4) | static_cast<uint8_t>(kOpClearAll));
    out[11] = computeChecksum(out);
}

inline void encodeKeyTap(uint8_t mods, uint8_t keyUsage, uint8_t out[kInjectReportLen]) {
    memset(out, 0, kInjectReportLen);
    out[0] = kInjectReportId;
    out[1] = static_cast<uint8_t>((kInjectVersion << 4) | static_cast<uint8_t>(kOpKeyTap));
    out[2] = mods;
    out[3] = isValidKeyUsage(keyUsage) ? keyUsage : 0u;
    out[11] = computeChecksum(out);
}

inline bool decodeInjectReport(const uint8_t in[kInjectReportLen], DecodedPacket &out) {
    if (!in) return false;
    memset(&out, 0, sizeof(out));
    if (in[0] != kInjectReportId) return false;
    if (computeChecksum(in) != in[11]) return false;

    const uint8_t ver = static_cast<uint8_t>((in[1] >> 4) & 0x0fu);
    const uint8_t op  = static_cast<uint8_t>(in[1] & 0x0fu);
    if (ver != kInjectVersion) return false;
    out.version = ver;

    switch (op) {
        case kOpSetKeyState: {
            out.op = kOpSetKeyState;
            out.mods = in[2];
            for (uint32_t i = 0u; i < kMaxKeys; ++i) {
                const uint8_t u = in[3 + i];
                if (u != 0u && !isValidKeyUsage(u)) return false;
            }
            normalizeKeys(in + 3, kMaxKeys, out.keys);
            return true;
        }
        case kOpConsumerTap: {
            out.op = kOpConsumerTap;
            const uint16_t cu = static_cast<uint16_t>(
                static_cast<uint32_t>(in[9]) | (static_cast<uint32_t>(in[10]) << 8));
            if (cu == 0u || cu > kMaxConsumerUsage) return false;
            out.consumerUsage = cu;
            return true;
        }
        case kOpClearAll: {
            out.op = kOpClearAll;
            return true;
        }
        case kOpKeyTap: {
            out.op = kOpKeyTap;
            out.mods = in[2];
            const uint8_t u = in[3];
            if (!isValidKeyUsage(u)) return false;
            out.keys[0] = u;
            return true;
        }
        default:
            return false;
    }
}

inline void buildBootKbdReport(uint8_t mods, const uint8_t keys[kMaxKeys],
                               uint8_t out[kKbdReportLen]) {
    out[0] = kKbdReportId;
    out[1] = mods;
    out[2] = 0u;
    if (keys) {
        memcpy(out + 3, keys, kMaxKeys);
    } else {
        memset(out + 3, 0, kMaxKeys);
    }
}

inline void buildConsumerReport(uint16_t usage, uint8_t out[kConsumerReportLen]) {
    out[0] = kConsumerReportId;
    out[1] = static_cast<uint8_t>(usage & 0xffu);
    out[2] = static_cast<uint8_t>((usage >> 8) & 0xffu);
}

inline void watchdogInit(WatchdogState &st) {
    memset(&st, 0, sizeof(st));
}

inline void watchdogUpdate(WatchdogState &st, uint8_t mods, const uint8_t keys[kMaxKeys],
                           uint64_t nowMs) {
    st.activeMods = mods;
    normalizeKeys(keys, kMaxKeys, st.activeKeys);
    st.hasActiveInput = (st.activeMods != 0u) || (st.activeKeys[0] != 0u);
    st.lastActivityMs = nowMs;
}

inline void watchdogClear(WatchdogState &st) {
    st.activeMods = 0u;
    memset(st.activeKeys, 0, kMaxKeys);
    st.hasActiveInput = false;
}

inline bool watchdogExpired(WatchdogState &st, uint64_t nowMs,
                            uint32_t timeoutMs = kWatchdogTimeoutMs) {
    if (!st.hasActiveInput) return false;
    if (nowMs < st.lastActivityMs) return false;
    if ((nowMs - st.lastActivityMs) < static_cast<uint64_t>(timeoutMs)) return false;
    st.activeMods = 0u;
    memset(st.activeKeys, 0, kMaxKeys);
    st.hasActiveInput = false;
    st.watchdogReleases++;
    return true;
}

}  // namespace vkbd
}  // namespace erhaitouch

#endif  // ELDEN_VIRTUAL_KBD_HID_H
