// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room SM8750 (TB322FC / elden) DisplayPort Alt-Mode S1 protocol & hardware model.
// Zero kernel dependencies: compiled identically by Sm8750Dp.cpp and ASan/UBSan host tests.
// Hardware truth sources: TB322FC stock-elden.dts, DpHw.h, DpuHw.h, Sm8750UsbHw.h, UsbHostHw.h, qmp-sm8750-dp.tbl.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "DpHw.h"
#include "DpEdid.h"
#include "DpLinkTrain.h"
#include "DpExternalModes.h"
#include "EldenFsa4480.h"

namespace sm8750dp {

// ---------------------------------------------------------------------------
// 1. SM8750 (TB322FC) exact MMIO addresses & offsets
// ---------------------------------------------------------------------------
constexpr uint64_t kEldenGccPhys         = 0x00100000ULL;
constexpr uint32_t kEldenGccUsb3AuxOff   = 0x39064u; // GCC_USB3_PRIM_PHY_AUX_CLK
constexpr uint32_t kEldenGccUsb3ComOff   = 0x39068u; // GCC_USB3_PRIM_PHY_COM_AUX_CLK
constexpr uint32_t kEldenGccUsb3PipeOff  = 0x3906cu; // GCC_USB3_PRIM_PHY_PIPE_CLK
constexpr uint32_t kEldenGccPhyGdscOff   = 0x50018u; // GCC_USB3_PHY_GDSC (bit31 PWR_ON, bit0 SW_COLLAPSE)

constexpr uint64_t kEldenTcsrUsb3Page    = 0x0f207000ULL; // 0x0f204008 + 0x3000 = 0x0f207008
constexpr uint32_t kEldenTcsrUsb3Off     = 0x008u;        // TCSR_USB3_CLKREF_EN (bit0 enable)

constexpr uint64_t kEldenDispccPhys      = 0x0af00000ULL;
constexpr uint32_t kEldenDispccSize      = 0x00010000u;
constexpr uint32_t kEldenCcMdssGdsc      = 0x9000u;
constexpr uint32_t kEldenCcAhbCbcr       = 0x80b0u;
constexpr uint32_t kEldenCcMdpCbcr       = 0x8010u;

constexpr uint32_t kEldenCbcrEnable      = 1u << 0;
constexpr uint32_t kEldenCbcrClkOff      = 1u << 31;
constexpr uint32_t kEldenGdscSwCollapse  = 1u << 0;
constexpr uint32_t kEldenGdscPwrOn       = 1u << 31;
constexpr uint32_t kEldenRcgCmdUpdate    = 1u << 0;

constexpr uint64_t kEldenQmpPhys         = 0x088e8000ULL;
constexpr uint32_t kEldenQmpSize         = 0x00004000u;
constexpr uint32_t kEldenComPhyMode      = 0x00u; // 1=USB3, 2=DP(4L), 3=USB3+DP(2L)
constexpr uint32_t kEldenComSwReset      = 0x04u;
constexpr uint32_t kEldenComPowerDown    = 0x08u; // 1=power on
constexpr uint32_t kEldenComSwi          = 0x0cu;
constexpr uint32_t kEldenComTypec        = 0x10u; // 0x2=Normal(CC1), 0x3=Reverse(CC2)
constexpr uint32_t kEldenComTypecPwrdn   = 0x14u;
constexpr uint32_t kEldenComResetOvrd    = 0x1cu; // bit0=DP_RST, bit1=DP_MUX, bit2=USB_RST, bit3=USB_MUX

// QMP DP PHY v6/v8 (qcom,phy-version = <0x800> in TB322FC stock-elden.dts)
constexpr uint32_t kEldenDpPhyAuxIntMask  = 0x54u;
constexpr uint32_t kEldenDpPhyAuxIntClear = 0x58u;
constexpr uint32_t kEldenSerdesBiasEn     = 0xdcu;

// DP0 Controller window: 0x0af54000 (size 0x4000 covers AHB/AUX/LINK/P0/P1)
constexpr uint64_t kEldenDpCtrlPhys      = kDpAhb;
constexpr uint32_t kEldenDpCtrlSize      = 0x00004000u;
constexpr uint32_t kEldenDpOffAhb        = 0x0000u;
constexpr uint32_t kEldenDpOffAux        = 0x0200u;
constexpr uint32_t kEldenDpOffLink       = 0x1000u;
constexpr uint32_t kEldenDpOffP0         = 0x2000u;

// DP0 AHB INTR_STATUS (0x0020) bit positions (msm dp_reg.h): ACK=(bit<<1), EN=(bit<<2)
constexpr uint32_t kDpIntrAuxDone        = 1u << 3;
constexpr uint32_t kDpIntrWrongAddr      = 1u << 6;
constexpr uint32_t kDpIntrTimeout        = 1u << 9;
constexpr uint32_t kDpIntrNackDefer      = 1u << 12;
constexpr uint32_t kDpIntrWrongCnt       = 1u << 15;
constexpr uint32_t kDpIntrI2cNack        = 1u << 18;
constexpr uint32_t kDpIntrI2cDefer       = 1u << 21;
constexpr uint32_t kDpIntrPllUnlock      = 1u << 24;
constexpr uint32_t kDpIntrAuxError       = 1u << 27;
constexpr uint32_t kDpIntrStatus1Mask    = kDpIntrAuxDone | kDpIntrWrongAddr | kDpIntrTimeout |
                                           kDpIntrNackDefer | kDpIntrWrongCnt | kDpIntrI2cNack |
                                           kDpIntrI2cDefer | kDpIntrPllUnlock | kDpIntrAuxError;
constexpr uint32_t kDpIntrEnables1Mask   = kDpIntrStatus1Mask << 2;
constexpr uint32_t kDpIntrRetryMask      = kDpIntrTimeout | kDpIntrNackDefer | kDpIntrI2cDefer | kDpIntrAuxError;

// DP0 AUX block offsets (from kEldenDpOffAux = 0x0200)
constexpr uint32_t kAuxRegCtrl           = 0x30u; // bit0=ENABLE, bit1=RESET
constexpr uint32_t kAuxRegData           = 0x34u; // bit0=READ, [15:8]=DATA, [23:16]=INDEX, bit31=INDEX_WRITE
constexpr uint32_t kAuxRegTransCtrl      = 0x38u; // bit8=I2C, bit9=GO, bit10=NO_SEND_STOP, bit11=NO_SEND_ADDR
constexpr uint32_t kAuxRegTimeoutCount   = 0x3cu;
constexpr uint32_t kAuxRegLimits         = 0x40u;
constexpr uint32_t kAuxRegStatus         = 0x44u;
constexpr uint32_t kAuxRegPhyIntClear    = 0x4cu;
constexpr uint32_t kAuxRegPhyIntStatus   = 0xbcu;

constexpr uint32_t kAuxCtrlEnable        = 1u << 0;
constexpr uint32_t kAuxCtrlReset         = 1u << 1;
constexpr uint32_t kAuxTransI2c          = 1u << 8;
constexpr uint32_t kAuxTransGo           = 1u << 9;
constexpr uint32_t kAuxTransNoStop       = 1u << 10;
constexpr uint32_t kAuxTransNoAddr       = 1u << 11;

// TB322FC stock-elden.dts qcom,aux-cfg0..9-settings (byte-identical to qmp-sm8750-dp.tbl)
constexpr uint8_t kEldenAuxCfg[10] = {
    0x00u, 0x13u, 0xa4u, 0x00u, 0x0au,
    0x26u, 0x0au, 0x03u, 0xb7u, 0x03u,
};

// RPMh cmd-db physical window (verified in boards/elden/board.toml)
constexpr uint64_t kEldenCmdDbPhys       = 0x81c60000ULL;
constexpr uint32_t kEldenCmdDbBytes      = 0x20000u;
constexpr uint32_t kEldenCmdDbMagic      = 0x0c0330dbu;
constexpr uint32_t kEldenVrmModeOff      = 0x8u;
constexpr uint32_t kEldenVrmVoltageOff   = 0x0u;
constexpr uint32_t kEldenVrmEnableOff    = 0x4u;
constexpr uint32_t kEldenVrmModeHpm      = 7u;

// ---------------------------------------------------------------------------
// 2. FSA4480 Break-Before-Make SBU Arbitration (preserves USB2 0x18 / 0x98)
// ---------------------------------------------------------------------------
struct Fsa4480SbuAction {
    bool valid = false;
    bool changed = false;
    uint8_t breakEn = 0;   // step 1: disconnect SBU [6:5] while keeping DEVICE|USB2
    uint8_t targetSel = 0; // step 2: program SBU select [6:5] while keeping USB2 [4:3]
    uint8_t targetEn = 0;  // step 3: re-enable SBU [6:5] if enableDp, keep DEVICE|USB2
};

// orientation: 0 = normal (CC1), 1 = reverse (CC2).
// swapPolarity=false matches Linux mainline fsa4480.c (normal->0x00, reverse->0x60).
// swapPolarity=true flips SBU1/SBU2 polarity (normal->0x60, reverse->0x00).
constexpr Fsa4480SbuAction planFsa4480Sbu(uint8_t curEn, uint8_t curSel,
                                          bool enableDp, uint8_t orientation,
                                          bool swapPolarity) {
    if (enableDp && orientation > 1u) return {};
    const uint8_t baseEn = uint8_t((curEn & ~kFsa4480EnableSbu) | kFsa4480EnableDevice | kFsa4480EnableUsb);
    const uint8_t baseSel = uint8_t((curSel & ~kFsa4480SelSbuReverse) | kFsa4480SelUsb);
    const bool sbuRev = enableDp ? ((orientation == 1u) ^ swapPolarity) : false;
    const uint8_t targetSel = uint8_t(baseSel | (sbuRev ? kFsa4480SelSbuReverse : 0u));
    const uint8_t targetEn  = uint8_t(baseEn | (enableDp ? kFsa4480EnableSbu : 0u));
    const bool changed = ((curEn & 0xf8u) != (targetEn & 0xf8u)) ||
                         ((curSel & 0x78u) != (targetSel & 0x78u));
    return {true, changed, baseEn, targetSel, targetEn};
}

// ---------------------------------------------------------------------------
// 3. QMP DP_COM Coexistence Planner (never resets COM when USB3/combo active)
// ---------------------------------------------------------------------------
struct QmpComAction {
    bool needComReset = false;
    uint32_t modeCtrl = 0;           // 0x02 = DP 4L, 0x03 = USB3 + DP 2L
    uint32_t typecCtrl = 0;          // 0x02 = Normal (CC1), 0x03 = Reverse (CC2)
    uint32_t resetOvrdClearMask = 0; // bits to clear in RESET_OVRD_CTRL (0x03 = DP_RST|DP_MUX)
};

constexpr QmpComAction planQmpComForDp(uint32_t prevMode, bool comboTwoLane,
                                       bool reverseOrient, bool usb3Live) {
    QmpComAction a{};
    a.typecCtrl = reverseOrient ? 0x03u : 0x02u;
    a.resetOvrdClearMask = kOvrdDpReset | kOvrdDpResetMux; // 0x03
    if (comboTwoLane || usb3Live) {
        a.needComReset = false;
        a.modeCtrl = (prevMode & ~0x3u) | 0x03u;
    } else {
        a.needComReset = true;
        a.modeCtrl = 0x02u;
    }
    return a;
}

// ---------------------------------------------------------------------------
// 4. DP AUX Transaction Control & Header Helpers
// ---------------------------------------------------------------------------
constexpr uint32_t buildAuxTransCtrl(bool native, bool read, bool noStop) {
    uint32_t v = kAuxTransGo;
    if (!native) {
        v |= kAuxTransI2c;
        if (noStop) v |= kAuxTransNoStop;
        if (!read) v |= kAuxTransNoAddr;
    }
    return v;
}

constexpr void encodeAuxHeader(bool read, uint32_t addr, uint32_t len, uint8_t out[4]) {
    out[0] = uint8_t(((addr >> 16) & 0x0fu) | (read ? 0x10u : 0x00u));
    out[1] = uint8_t((addr >> 8) & 0xffu);
    out[2] = uint8_t(addr & 0xffu);
    out[3] = uint8_t((len > 0u ? len - 1u : 0u) & 0xffu);
}

// Extract ASCII monitor name from EDID 18-byte descriptor tag 0xFC (if present).
inline void extractEdidMonitorName(const uint8_t *edid, size_t len, char out[14]) {
    out[0] = 0;
    if (!edid || len < kEdidBlockBytes) return;
    for (size_t off = 54; off <= 108; off += 18) {
        if (edid[off] == 0u && edid[off + 1] == 0u && edid[off + 2] == 0u && edid[off + 3] == 0xfcu) {
            size_t n = 0;
            for (size_t i = 0; i < 13; ++i) {
                const uint8_t c = edid[off + 5 + i];
                if (c == 0x0au || c == 0x00u) break;
                out[n++] = (c >= 0x20u && c <= 0x7eu) ? char(c) : 0x20;
            }
            while (n > 0 && out[n - 1] == 0x20) --n;
            out[n] = 0;
            return;
        }
    }
}

// Minimal self-contained RPMh cmd-db VRM (slave id 4) resource lookup.
inline uint32_t findCmdDbVrmAddr(const uint8_t *db, size_t dbBytes, const char *name) {
    if (!db || dbBytes < 144u || !name) return 0u;
    const uint32_t magic = le32At(db + 4u);
    if (magic != kEldenCmdDbMagic) return 0u;
    for (unsigned s = 0; s < 8u; ++s) {
        const size_t sh = 8u + size_t(s) * 16u;
        const uint16_t slaveId = uint16_t(db[sh] | (db[sh + 1] << 8));
        const uint16_t hdrOffset = uint16_t(db[sh + 2] | (db[sh + 3] << 8));
        const uint16_t cnt = uint16_t(db[sh + 10] | (db[sh + 11] << 8));
        if (slaveId != 4u || cnt == 0u) continue; // 4 = VRM
        const size_t base = 144u + size_t(hdrOffset);
        if (base + size_t(cnt) * 24u > dbBytes) return 0u;
        for (unsigned i = 0; i < cnt; ++i) {
            const uint8_t *ent = db + base + size_t(i) * 24u;
            bool match = true;
            for (unsigned j = 0; j < 8u; ++j) {
                const uint8_t want = (name[j] != 0) ? uint8_t(name[j]) : 0u;
                if (ent[j] != want) { match = false; break; }
                if (want == 0u) {
                    for (unsigned k = j + 1u; k < 8u; ++k) {
                        if (ent[k] != 0u) { match = false; break; }
                    }
                    break;
                }
            }
            if (match) return le32At(ent + 16u);
        }
    }
    return 0u;
}

}  // namespace sm8750dp
