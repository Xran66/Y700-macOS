// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Lenovo TB322FC EldenChargeLimit (0x31 prop=10) state machine.
// Build: c++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -I.. -I../protocol elden_charge_limit.cpp -o /tmp/test_elden_charge_limit && /tmp/test_elden_charge_limit
#include "EldenChargeLimit.h"
#include <assert.h>
#include <stdio.h>
using namespace erhaipower;

static EldenChargeInput baseIn() {
    EldenChargeInput in;
    in.enabled = true;
    in.ready = true;
    in.telemetryValid = true;
    in.online = true;
    in.socCenti = 5000;
    in.mode = EldenChargeMode::Stock;
    return in;
}

static void assertWireSafe(const EldenChargeWrite &w) {
    assert(w.valid);
    assert(w.opcode == PBM_OP_BATTERY_SET);
    assert(w.opcode == 0x31u);
    assert(w.property == PbmPropChargeControlLimit);
    assert(w.property == 10u);
    assert(w.value == kEldenFccHoldUA || w.value == kEldenFccStockUA);
}

int main() {
    // 1. Disabled / Stock never emits any SET writes.
    {
        EldenChargeLimit ctrl;
        EldenChargeInput in = baseIn();
        in.enabled = false;
        in.mode = EldenChargeMode::Bypass;
        assert(!ctrl.decide(in, 1000).valid);
        assert(ctrl.writesSent == 0 && !ctrl.dirty);

        in.enabled = true;
        in.mode = EldenChargeMode::Stock;
        in.socCenti = 9700;
        assert(!ctrl.decide(in, 2000).valid);
        assert(ctrl.writesSent == 0 && !ctrl.dirty && !ctrl.isHeld());
    }

    // 2. Limit80 hysteresis: >=80% holds (0 uA), 77% stays held, <=76% resumes (13000000 uA), 78% stays charging.
    {
        EldenChargeLimit ctrl;
        EldenChargeInput in = baseIn();
        in.mode = EldenChargeMode::Limit80;

        in.socCenti = 7999;
        assert(!ctrl.decide(in, 1000).valid);
        assert(!ctrl.isHeld());

        in.socCenti = 8000;
        auto w = ctrl.decide(in, 2000);
        assertWireSafe(w);
        assert(w.value == kEldenFccHoldUA);
        ctrl.onAck(0, 2050);
        assert(ctrl.isHeld() && ctrl.dirty && ctrl.effectiveLimitPct == 80u);

        // Inside band (77%) stays held with zero extra writes
        in.socCenti = 7700;
        assert(!ctrl.decide(in, 3000).valid);
        assert(ctrl.isHeld());

        // Dropping to <=76% restores 13000000 uA
        in.socCenti = 7600;
        w = ctrl.decide(in, 4000);
        assertWireSafe(w);
        assert(w.value == kEldenFccStockUA);
        ctrl.onAck(0, 4050);
        assert(!ctrl.isHeld() && !ctrl.dirty);

        // Rising back to 78% stays charging (zero writes)
        in.socCenti = 7800;
        assert(!ctrl.decide(in, 5000).valid);
        assert(!ctrl.isHeld());
    }

    // 3. Window4060 hysteresis: >=60% holds, 50% stays held, <=40% resumes.
    {
        EldenChargeLimit ctrl;
        EldenChargeInput in = baseIn();
        in.mode = EldenChargeMode::Window4060;

        in.socCenti = 6000;
        auto w = ctrl.decide(in, 1000);
        assertWireSafe(w);
        assert(w.value == 0u);
        ctrl.onAck(0, 1050);
        assert(ctrl.isHeld() && ctrl.effectiveLimitPct == 60u);

        in.socCenti = 4100;
        assert(!ctrl.decide(in, 2000).valid);
        assert(ctrl.isHeld());

        in.socCenti = 4000;
        w = ctrl.decide(in, 3000);
        assertWireSafe(w);
        assert(w.value == kEldenFccStockUA);
        ctrl.onAck(0, 3050);
        assert(!ctrl.isHeld() && !ctrl.dirty);
    }

    // 4. Bypass mode + emergency 10% SOC floor + unplug release.
    {
        EldenChargeLimit ctrl;
        EldenChargeInput in = baseIn();
        in.mode = EldenChargeMode::Bypass;
        in.socCenti = 5000;

        auto w = ctrl.decide(in, 1000);
        assertWireSafe(w);
        assert(w.value == 0u);
        ctrl.onAck(0, 1050);
        assert(ctrl.isHeld());

        // Emergency low SOC (<= 10.00%) forces release to 13000000 uA even in Bypass!
        in.socCenti = 1000;
        w = ctrl.decide(in, 2000);
        assertWireSafe(w);
        assert(w.value == kEldenFccStockUA);
        ctrl.onAck(0, 2050);
        assert(!ctrl.isHeld() && !ctrl.dirty);

        // Re-engage bypass at 50%, then unplug -> restores 13000000 uA
        in.socCenti = 5000;
        w = ctrl.decide(in, 3000);
        assert(w.valid && w.value == 0u);
        ctrl.onAck(0, 3050);
        in.online = false;
        w = ctrl.decide(in, 4000);
        assertWireSafe(w);
        assert(w.value == kEldenFccStockUA);
        ctrl.onAck(0, 4050);
        assert(!ctrl.dirty);
    }

    // 5. Native AppleSMC CHLS / erhai-charge-limit (e.g. 85%) works in Stock mode.
    {
        EldenChargeLimit ctrl;
        EldenChargeInput in = baseIn();
        in.mode = EldenChargeMode::Stock;
        in.smcLimit = 85;
        in.socCenti = 8500;
        auto w = ctrl.decide(in, 1000);
        assertWireSafe(w);
        assert(w.value == 0u);
        ctrl.onAck(0, 1050);
        assert(ctrl.isHeld() && ctrl.effectiveLimitPct == 85u);

        in.socCenti = 8100; // 85 - 4 = 81
        w = ctrl.decide(in, 2000);
        assertWireSafe(w);
        assert(w.value == kEldenFccStockUA);
        ctrl.onAck(0, 2050);
        assert(!ctrl.isHeld() && !ctrl.dirty);
    }

    // 6. Stop / Reboot / Poweroff forces restore to 13000000 uA even while SOC=95% in Bypass.
    {
        EldenChargeLimit ctrl;
        EldenChargeInput in = baseIn();
        in.mode = EldenChargeMode::Bypass;
        in.socCenti = 9500;
        auto w = ctrl.decide(in, 1000);
        assert(w.valid && w.value == 0u);
        ctrl.onAck(0, 1050);
        assert(ctrl.needsRestore());

        in.stopping = true;
        w = ctrl.decide(in, 2000);
        assertWireSafe(w);
        assert(w.value == kEldenFccStockUA);
        ctrl.onAck(0, 2020);
        assert(!ctrl.needsRestore() && !ctrl.dirty);
    }

    // 7. PMIC-GLINK disconnect/reconnect clears Bypass->Stock and forces 13000000 uA restore.
    {
        EldenChargeLimit ctrl;
        EldenChargeInput in = baseIn();
        in.mode = EldenChargeMode::Bypass;
        in.socCenti = 9000;
        auto w = ctrl.decide(in, 1000);
        assert(w.valid && w.value == 0u);
        // Simulate transport drop while SET=0 is in flight!
        ctrl.onTransportReset(false);
        in.mode = EldenChargeLimit::modeAfterTransportReset(in.mode);
        assert(in.mode == EldenChargeMode::Stock);
        assert(ctrl.needsRestore() && ctrl.restorePending);

        // Link comes back up -> MUST emit 13000000 uA immediately
        w = ctrl.decide(in, 2000);
        assertWireSafe(w);
        assert(w.value == kEldenFccStockUA);
        ctrl.onAck(0, 2050);
        assert(!ctrl.needsRestore() && !ctrl.restorePending && !ctrl.dirty);
    }

    // 8. Error / timeout backoff prevents tight-looping GLINK.
    {
        EldenChargeLimit ctrl;
        EldenChargeInput in = baseIn();
        in.mode = EldenChargeMode::Limit80;
        in.socCenti = 8500;
        auto w = ctrl.decide(in, 1000);
        assert(w.valid && w.value == 0u);
        ctrl.onAck(-60, 3500); // timeout
        assert(ctrl.writesFailed == 1 && ctrl.dirty);
        assert(!ctrl.decide(in, 5000).valid); // inside 10s cooldown
        w = ctrl.decide(in, 13600);           // past cooldown -> retries
        assertWireSafe(w);
    }

    // 9. Control privilege & input-suspend rejection.
    {
        EldenChargeControlRequest r;
        r.hasMode = r.modeNumber = true; r.modeValue = 2;
        assert(judgeEldenControls(r, false, true) == EldenControlAnswer::Unsupported);
        assert(judgeEldenControls(r, true, false) == EldenControlAnswer::NotPrivileged);
        assert(judgeEldenControls(r, true, true) == EldenControlAnswer::Apply);
        r.modeValue = 9;
        assert(judgeEldenControls(r, true, true) == EldenControlAnswer::BadArgument);
        r.modeValue = 2; r.hasSuspend = true;
        assert(judgeEldenControls(r, true, true) == EldenControlAnswer::Unsupported);
    }

    // 10. Over-temperature secondary protection (45.00 C hold / 42.00 C hysteresis release) + emergency SOC override.
    {
        EldenChargeLimit ctrl;
        EldenChargeInput in = baseIn();
        in.mode = EldenChargeMode::Stock;
        in.socCenti = 5000;
        in.tempCentiC = 4499;
        assert(!ctrl.decide(in, 1000).valid && !ctrl.thermalHeld);

        // Hits 45.00 C while plugged -> emits FCC=0 hold
        in.tempCentiC = 4500;
        auto w = ctrl.decide(in, 2000);
        assertWireSafe(w);
        assert(w.value == 0u);
        ctrl.onAck(0, 2050);
        assert(ctrl.isHeld() && ctrl.thermalHeld);

        // 43.50 C inside hysteresis band -> stays held
        in.tempCentiC = 4350;
        assert(!ctrl.decide(in, 3000).valid && ctrl.isHeld() && ctrl.thermalHeld);

        // Cools to 42.00 C -> restores 13000000 uA
        in.tempCentiC = 4200;
        w = ctrl.decide(in, 4000);
        assertWireSafe(w);
        assert(w.value == kEldenFccStockUA);
        ctrl.onAck(0, 4050);
        assert(!ctrl.isHeld() && !ctrl.thermalHeld && !ctrl.dirty);

        // Limit80 at 78% (inside SOC hysteresis band) heated to 46 C then cooled to 41 C must release cleanly!
        in.mode = EldenChargeMode::Limit80;
        in.socCenti = 7800;
        in.tempCentiC = 4600;
        w = ctrl.decide(in, 5000);
        assertWireSafe(w);
        assert(w.value == 0u);
        ctrl.onAck(0, 5050);
        assert(ctrl.thermalHeld);

        in.tempCentiC = 4100;
        w = ctrl.decide(in, 6000);
        assertWireSafe(w);
        assert(w.value == kEldenFccStockUA);
        ctrl.onAck(0, 6050);
        assert(!ctrl.isHeld() && !ctrl.thermalHeld);

        // Emergency low SOC (<= 10%) overrides thermal hold back to ADSP JEITA
        in.tempCentiC = 4700;
        in.socCenti = 5000;
        w = ctrl.decide(in, 7000);
        assert(w.valid && w.value == 0u);
        ctrl.onAck(0, 7050);
        in.socCenti = 1000;
        w = ctrl.decide(in, 8000);
        assertWireSafe(w);
        assert(w.value == kEldenFccStockUA);
        ctrl.onAck(0, 8050);
        assert(!ctrl.isHeld() && !ctrl.thermalHeld);
    }

    printf("PASS: all 10 EldenChargeLimit host unit test suites passed!\n");
    return 0;
}
