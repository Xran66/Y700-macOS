// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room Lenovo TB322FC (elden) charge-limit & bypass state machine over standard
// Qualcomm BATTMGR PBM_OP_BATTERY_SET (0x31) prop=10 (BATT_CHG_CTRL_LIM, uA).
//
// Hard safety invariants:
//   - NEVER touches OPlus vendor opcodes, USB SETs, or ErhaiPump (SC8547A stays permanently banned).
//   - ONLY ever emits {opcode=0x31, property=10, value in {0, 13000000}}.
//   - Stock FCC ceiling (13000000 uA) preserves stock ADSP StepChgJeit (10000 mA) thermal/JEITA protection.
//   - Forces restore to 13000000 uA on stop/reboot/poweroff, PMIC-GLINK disconnect/reconnect,
//     return to Stock mode, or emergency low SOC (<= 10.00%).
//   - Zero writes in Stock mode when never dirtied.
#pragma once
#include <stdint.h>
#include "BatteryBattmgr.h"
#include "ChargeModel.h"

namespace erhaipower {

constexpr uint32_t kEldenFccStockUA = 13000000u;
constexpr uint32_t kEldenFccHoldUA = 0u;
constexpr uint32_t kEldenEmergencySocCenti = 1000u;   // 10.00% hard floor: always allow charging
constexpr uint32_t kEldenDefaultHysteresisCenti = 400u; // 4.00% band (e.g., 76-80%)
constexpr int32_t kEldenOverTempHoldCentiC = 4500;    // 45.00 C host-side secondary thermal hold (backs ADSP JEITA)
constexpr int32_t kEldenOverTempResumeCentiC = 4200;  // 42.00 C release hysteresis
constexpr uint64_t kEldenWriteCooldownMs = 10000u;
constexpr uint32_t kEldenChargeWriteTag = 0x454c444eu; // "ELDN"

enum class EldenChargeMode : uint8_t {
    Stock = 0,       // Stock charging (or custom AppleSMC CHLS / erhai-charge-limit 55..99%)
    Bypass = 1,      // Hold battery net current ~0 mA while on external power (> 10% SOC)
    Limit80 = 2,     // 76-80% hysteresis band
    Window4060 = 3,  // 40-60% plugged storage band
};

inline bool validEldenChargeMode(uint64_t raw) {
    return raw <= uint64_t(EldenChargeMode::Window4060);
}

inline const char *eldenChargeModeName(EldenChargeMode mode) {
    switch (mode) {
    case EldenChargeMode::Stock: return "stock";
    case EldenChargeMode::Bypass: return "bypass";
    case EldenChargeMode::Limit80: return "limit80";
    case EldenChargeMode::Window4060: return "window4060";
    default: return "stock";
    }
}

struct EldenChargeInput {
    bool enabled = false;           // boot-arg elden-charge-ctrl=1
    bool ready = false;             // PMIC-GLINK channel & charger PD ready
    bool stopping = false;          // stop() / system poweroff / restart
    bool telemetryValid = false;    // SOC & voltage valid in latest cycle
    bool online = false;            // long-edge or short-edge external power online
    uint32_t socCenti = 0;          // 0..10000 (hundredths of a percent)
    int32_t tempCentiC = 2500;      // hundredths of a degree C
    EldenChargeMode mode = EldenChargeMode::Stock;
    unsigned smcLimit = 0;          // 0, 55..100 from AppleSMC CHLS / erhai-charge-limit
};

struct EldenChargeWrite {
    bool valid = false;
    uint32_t opcode = 0;
    uint32_t property = 0;
    uint32_t value = 0;
};

struct EldenChargeControlRequest {
    bool hasMode = false, modeNumber = false;
    uint64_t modeValue = 0;
    bool hasLimit = false, limitNumber = false;
    uint64_t limitValue = 0;
    bool hasSuspend = false;        // Always rejected on elden (no OPlus input-suspend)
};

enum class EldenControlAnswer : uint8_t { Apply, BadArgument, NotPrivileged, Unsupported };

inline EldenControlAnswer judgeEldenControls(const EldenChargeControlRequest &r, bool ctrlEnabled, bool privileged) {
    if (!ctrlEnabled || r.hasSuspend) return EldenControlAnswer::Unsupported;
    if (!r.hasMode && !r.hasLimit) return EldenControlAnswer::BadArgument;
    if (!privileged) return EldenControlAnswer::NotPrivileged;
    if (r.hasMode && (!r.modeNumber || !validEldenChargeMode(r.modeValue)))
        return EldenControlAnswer::BadArgument;
    if (r.hasLimit && (!r.limitNumber || r.limitValue > ChargeModel::kLimitMax ||
                       !ChargeModel::validLimit(unsigned(r.limitValue))))
        return EldenControlAnswer::BadArgument;
    return EldenControlAnswer::Apply;
}

struct EldenChargeLimit {
    bool held = false;              // Combined hold state (modeHeld || thermalHeld)
    bool modeHeld = false;          // SOC/mode hysteresis state
    bool thermalHeld = false;       // Thermal hysteresis state (battery >= 45.00 C)
    bool dirty = false;             // True whenever FCC=0 was sent or may be active in ADSP
    bool restorePending = false;    // Sticky restore request after transport reset
    bool inFlight = false;
    uint32_t pendingValue = kEldenFccStockUA;
    uint32_t appliedFccUA = kEldenFccStockUA;
    uint32_t targetFccUA = kEldenFccStockUA;
    uint32_t effectiveLimitPct = 0;
    uint64_t backoffUntilMs = 0;
    uint32_t writesSent = 0;
    uint32_t writesOk = 0;
    uint32_t writesFailed = 0;
    int32_t lastResult = 0;
    EldenChargeMode lastMode = EldenChargeMode::Stock;

    bool isHeld() const { return held && dirty && appliedFccUA == kEldenFccHoldUA; }
    bool needsRestore() const { return dirty || restorePending || (inFlight && pendingValue == kEldenFccHoldUA); }

    // Called on PMIC-GLINK link drop or charger PD restart.
    // Never silently re-latches Bypass across a broken transport; arms restore if dirty.
    void onTransportReset(bool /*newPd*/) {
        if (inFlight && pendingValue == kEldenFccHoldUA) dirty = true;
        inFlight = false;
        backoffUntilMs = 0;
        if (dirty) restorePending = true;
        held = false;
        modeHeld = false;
        thermalHeld = false;
    }

    // Returns true when Bypass should be cleared back to Stock on transport reset.
    static EldenChargeMode modeAfterTransportReset(EldenChargeMode current) {
        return current == EldenChargeMode::Bypass ? EldenChargeMode::Stock : current;
    }

    // Host-side secondary over-temperature guard (45.00 C hold / 42.00 C release); zero effect at normal temp.
    bool evaluateThermalHold(const EldenChargeInput &in) const {
        if (!in.enabled || in.stopping || restorePending) return false;
        if (!in.telemetryValid || !in.online || in.socCenti > 10000u || in.socCenti <= kEldenEmergencySocCenti)
            return false;
        if (in.tempCentiC >= kEldenOverTempHoldCentiC) return true;
        if (in.tempCentiC <= kEldenOverTempResumeCentiC) return false;
        return thermalHeld;
    }

    bool evaluateModeHold(const EldenChargeInput &in, uint32_t &outLimitPct) const {
        outLimitPct = 0;
        if (!in.enabled || in.stopping || restorePending) return false;
        if (!in.telemetryValid || in.socCenti > 10000u) return false;
        if (in.socCenti <= kEldenEmergencySocCenti) return false;

        bool modeHold = false;
        switch (in.mode) {
        case EldenChargeMode::Bypass:
            outLimitPct = 0;
            modeHold = in.online;
            break;
        case EldenChargeMode::Limit80:
            outLimitPct = 80u;
            if (!in.online) modeHold = false;
            else if (in.socCenti >= 8000u) modeHold = true;
            else if (in.socCenti <= 7600u) modeHold = false;
            else modeHold = modeHeld;
            break;
        case EldenChargeMode::Window4060:
            outLimitPct = 60u;
            if (!in.online) modeHold = false;
            else if (in.socCenti >= 6000u) modeHold = true;
            else if (in.socCenti <= 4000u) modeHold = false;
            else modeHold = modeHeld;
            break;
        case EldenChargeMode::Stock:
        default:
            if (in.smcLimit >= ChargeModel::kLimitMin && in.smcLimit < ChargeModel::kLimitMax) {
                outLimitPct = in.smcLimit;
                if (!in.online) modeHold = false;
                else {
                    const uint32_t hi = in.smcLimit * 100u;
                    const uint32_t lo = hi > kEldenDefaultHysteresisCenti ? hi - kEldenDefaultHysteresisCenti : 0u;
                    if (in.socCenti >= hi) modeHold = true;
                    else if (in.socCenti <= lo) modeHold = false;
                    else modeHold = modeHeld;
                }
            }
            break;
        }
        return modeHold;
    }

    // Compute desired hold state (true -> FCC=0, false -> FCC=13000000) without mutating wire state.
    bool evaluateHold(const EldenChargeInput &in, uint32_t &outLimitPct) const {
        return evaluateModeHold(in, outLimitPct) || evaluateThermalHold(in);
    }

    EldenChargeWrite decide(const EldenChargeInput &in, uint64_t nowMs) {
        EldenChargeWrite w = {};
        if (!in.enabled || !in.ready || in.mode != lastMode) {
            if (in.mode != lastMode) {
                // Re-evaluate fresh on mode switch; clear backoff so user clicks respond immediately.
                backoffUntilMs = 0;
                lastMode = in.mode;
            }
        }
        if (!in.enabled || !in.ready || in.stopping) {
            // If stopping and dirty, we MUST still emit the restore write while channel is ready!
            if (in.enabled && in.ready && in.stopping && !inFlight && (dirty || restorePending)) {
                return emitWrite(kEldenFccStockUA);
            }
            if (!in.enabled) {
                held = false;
                modeHeld = false;
                thermalHeld = false;
                targetFccUA = kEldenFccStockUA;
                effectiveLimitPct = 0;
            }
            return w;
        }
        if (inFlight) return w;

        if (restorePending) {
            if (nowMs < backoffUntilMs) return w;
            targetFccUA = kEldenFccStockUA;
            held = false;
            modeHeld = false;
            thermalHeld = false;
            return emitWrite(kEldenFccStockUA);
        }

        uint32_t limPct = 0;
        const bool wantMode = evaluateModeHold(in, limPct);
        const bool wantThermal = evaluateThermalHold(in);
        const bool wantHold = wantMode || wantThermal;
        effectiveLimitPct = limPct;
        modeHeld = wantMode;
        thermalHeld = wantThermal;
        held = wantHold;
        targetFccUA = wantHold ? kEldenFccHoldUA : kEldenFccStockUA;

        if (wantHold) {
            if (dirty && appliedFccUA == kEldenFccHoldUA) return w;
            if (nowMs < backoffUntilMs) return w;
            return emitWrite(kEldenFccHoldUA);
        } else {
            // Zero writes in Stock when never dirtied.
            if (!dirty) return w;
            if (nowMs < backoffUntilMs) return w;
            return emitWrite(kEldenFccStockUA);
        }
    }

    void onSendFailed(uint64_t nowMs) {
        if (!inFlight) return;
        inFlight = false;
        ++writesFailed;
        lastResult = -1;
        backoffUntilMs = nowMs + kEldenWriteCooldownMs;
    }

    void onAck(int32_t result, uint64_t nowMs) {
        if (!inFlight) return;
        inFlight = false;
        lastResult = result;
        if (result == 0) {
            ++writesOk;
            appliedFccUA = pendingValue;
            if (pendingValue == kEldenFccHoldUA) {
                dirty = true;
            } else {
                dirty = false;
                restorePending = false;
            }
            backoffUntilMs = 0;
        } else {
            ++writesFailed;
            // Conservative: if a Hold write timed out or errored, it may still have taken effect in ADSP.
            if (pendingValue == kEldenFccHoldUA) dirty = true;
            backoffUntilMs = nowMs + kEldenWriteCooldownMs;
        }
    }

private:
    EldenChargeWrite emitWrite(uint32_t fccUA) {
        EldenChargeWrite w = {};
        const uint32_t safeVal = (fccUA == kEldenFccHoldUA) ? kEldenFccHoldUA : kEldenFccStockUA;
        w.valid = true;
        w.opcode = PBM_OP_BATTERY_SET;
        w.property = PbmPropChargeControlLimit;
        w.value = safeVal;
        inFlight = true;
        pendingValue = safeVal;
        if (safeVal == kEldenFccHoldUA) dirty = true;
        ++writesSent;
        return w;
    }
};

} // namespace erhaipower
