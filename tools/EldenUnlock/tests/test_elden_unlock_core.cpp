// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit tests for EldenUnlockCore.h & EldenAudioSpinGuard.h.

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "EldenAudioSpinGuard.h"
#include "EldenUnlockCore.h"

using namespace elden_unlock;

static void testCryptoAndVault() {
    // FIPS 180-4 SHA-256("abc")
    uint8_t digest[32] = {};
    sha256(reinterpret_cast<const uint8_t *>("abc"), 3, digest);
    assert(toHex(digest, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // AES-256-GCM + PBKDF2 vault roundtrip + AAD tampering rejection
    const uint8_t salt[kSaltLen] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t iv[kIvLen]     = {11,22,33,44,55,66,77,88,99,100,101,102};
    VaultEnvelope env;
    env.username = "erhai";
    env.defaultMode = "pin";
    env.handedness = "right";
    env.hidePattern = true;

    const std::string hwUuid = "11111111-2222-3333-4444-555555555555";
    const std::string pw = "TestPass!2026";
    assert(encryptSlot("2468", pw, env.username, hwUuid, "pin", salt, iv, kMinPbkdf2Iters, env.pinSlot));
    env.pinSlot.pinLength = 4;
    assert(encryptSlot("0-1-2-5-8", pw, env.username, hwUuid, "pattern", salt, iv, kMinPbkdf2Iters, env.patternSlot));

    // JSON roundtrip
    std::string json = serializeVaultJson(env);
    VaultEnvelope parsed;
    assert(parseVaultJson(json, parsed));
    assert(parsed.username == "erhai");
    assert(parsed.handedness == "right");
    assert(parsed.hidePattern == true);
    assert(parsed.pinSlot.enabled && parsed.patternSlot.enabled);

    // Valid decrypt
    std::string outPw;
    assert(decryptSlot(parsed.pinSlot, "2468", "erhai", hwUuid, parsed.version, "pin", outPw));
    assert(outPw == pw);
    assert(decryptSlot(parsed.patternSlot, "0-1-2-5-8", "erhai", hwUuid, parsed.version, "pattern", outPw));
    assert(outPw == pw);

    // Wrong PIN, wrong HW UUID (AAD), wrong slot name (AAD), tampered tag
    assert(!decryptSlot(parsed.pinSlot, "9999", "erhai", hwUuid, parsed.version, "pin", outPw));
    assert(outPw.empty());
    assert(!decryptSlot(parsed.pinSlot, "2468", "erhai", "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE", parsed.version, "pin", outPw));
    assert(!decryptSlot(parsed.pinSlot, "2468", "erhai", hwUuid, parsed.version, "pattern", outPw));
    parsed.pinSlot.tag[0] ^= 0x01;
    assert(!decryptSlot(parsed.pinSlot, "2468", "erhai", hwUuid, parsed.version, "pin", outPw));
}

static void testPinAndPatternNormalization() {
    std::string norm;
    assert(normalizePin("1234", norm) && norm == "1234");
    assert(normalizePin("12345678", norm) && norm == "12345678");
    assert(!normalizePin("123", norm));
    assert(!normalizePin("123456789", norm));
    assert(!normalizePin("12a4", norm));

    // All 8 collinear midpoint auto-insertions
    assert(patternMidpoint(0, 2) == 1 && patternMidpoint(2, 0) == 1);
    assert(patternMidpoint(3, 5) == 4 && patternMidpoint(5, 3) == 4);
    assert(patternMidpoint(6, 8) == 7 && patternMidpoint(8, 6) == 7);
    assert(patternMidpoint(0, 6) == 3 && patternMidpoint(6, 0) == 3);
    assert(patternMidpoint(1, 7) == 4 && patternMidpoint(7, 1) == 4);
    assert(patternMidpoint(2, 8) == 5 && patternMidpoint(8, 2) == 5);
    assert(patternMidpoint(0, 8) == 4 && patternMidpoint(8, 0) == 4);
    assert(patternMidpoint(2, 6) == 4 && patternMidpoint(6, 2) == 4);
    assert(patternMidpoint(0, 5) == -1);

    std::vector<uint8_t> raw, out;
    assert(parsePatternString("0-8-2-6", raw));
    assert(normalizePattern(raw, out));
    // 0 -> 8 inserts 4; 8 -> 2 inserts 5; 2 -> 6 skips 4 (already visited) -> 0-4-8-5-2-6
    assert(patternToCanonicalString(out) == "0-4-8-5-2-6");

    assert(parsePatternString("0-1-2", raw));
    assert(!normalizePattern(raw, out)); // < 4 nodes
}

static void testLockoutAndClockRollback() {
    LockoutState st;
    int64_t t = 1700000000;
    for (int i = 1; i <= 4; ++i) {
        auto d = recordFailedAttempt(st, t);
        assert(d.allowed && !d.forceNativePassword && d.failCount == static_cast<uint32_t>(i));
    }
    // 5th fail -> 30s cooldown
    auto d5 = recordFailedAttempt(st, t);
    assert(!d5.allowed && d5.cooldownRemaining == 30u && !d5.forceNativePassword);
    // Clock rollback must NOT bypass cooldown
    auto dBack = evaluateLockout(st, t - 10000);
    assert(!dBack.allowed && dBack.cooldownRemaining == 30u);
    // After 30s -> allowed again
    assert(evaluateLockout(st, t + 30).allowed);
    // Escalate to 10 fails -> force native password
    for (int i = 6; i <= 10; ++i) (void)recordFailedAttempt(st, t + 100 * i);
    auto d10 = evaluateLockout(st, t + 999999);
    assert(!d10.allowed && d10.forceNativePassword);
    // Reset on successful auth
    recordSuccessfulAuth(st, t + 1000000);
    assert(evaluateLockout(st, t + 1000000).allowed && st.failCount == 0u);
}

static void testDisplayAndKcPassword() {
    // Y700 Gen 4 1904x3040 16:10 display candidate selection (prefer HiDPI 1520x952 2x over stale 1x)
    std::vector<DisplayConfigCandidate> cands = {
        {3040, 1904, 1, 1, 0},
        {1520, 952,  2, 1, 1},
        {1216, 762,  2, 1, 2},
    };
    assert(selectPreferredDisplayCandidateIndex(cands, 2000u, kEldenPanelShortPx) == 1);
    assert(selectPreferredDisplayCandidateIndex(cands, 2500u, kEldenPanelShortPx) == 2);

    // /etc/kcpassword XOR decode
    const uint8_t kKey[11] = {0x7D,0x89,0x52,0x23,0xD2,0xBC,0xDD,0xEA,0xA3,0xB9,0x1F};
    const char *plain = "erhai123";
    uint8_t enc[12] = {};
    for (size_t i = 0; i < strlen(plain); ++i) enc[i] = static_cast<uint8_t>(plain[i] ^ kKey[i % 11]);
    enc[strlen(plain)] = static_cast<uint8_t>(0 ^ kKey[strlen(plain) % 11]);
    std::string dec;
    assert(decodeKcPassword(enc, sizeof(enc), dec) && dec == "erhai123");

    assert(bootArgsHasFlag("sheng-smp=1 autologin=1 sm8750-gpu=2", "autologin", "1"));
    assert(!bootArgsHasFlag("sheng-smp=1 myautologin=1", "autologin", "1"));
}

static void testAudioSpinGuard() {
    AudioSpinGuard g;
    assert(!g.shouldPoll(false, false));
    assert(g.shouldPoll(true, false));
    assert(isExpectedAudioMxdProcess("audiomxd", "/usr/sbin/audiomxd"));
    assert(!isExpectedAudioMxdProcess("otherd", "/usr/sbin/audiomxd"));

    // Baseline at t=1s
    AudioSpinSample s;
    s.consoleIsUid0 = true;
    s.targetPid = 420;
    s.nowNs = 1000000000ULL;
    s.targetCpuTimeNs = 100000000ULL;
    assert(g.evaluateSample(s).action == AudioSpinAction::None);

    // Sample 1: 75% CPU -> consecutiveHigh=1 (not stopped yet)
    s.nowNs += 1000000000ULL;
    s.targetCpuTimeNs += 750000000ULL;
    auto d1 = g.evaluateSample(s);
    assert(d1.action == AudioSpinAction::None && d1.consecutiveHigh == 1u);

    // Sample 2: 75% CPU -> StopTarget
    s.nowNs += 1000000000ULL;
    s.targetCpuTimeNs += 750000000ULL;
    auto d2 = g.evaluateSample(s);
    assert(d2.action == AudioSpinAction::StopTarget && d2.actionPid == 420 && g.isPausedByGuard());

    // Unlock / console user changes -> immediate ResumeTarget
    auto d3 = g.onConsoleUserChanged(false, 420, true);
    assert(d3.action == AudioSpinAction::ResumeTarget && d3.actionPid == 420 && !g.isPausedByGuard());
}

int main() {
    testCryptoAndVault();
    testPinAndPatternNormalization();
    testLockoutAndClockRollback();
    testDisplayAndKcPassword();
    testAudioSpinGuard();
    printf("test_elden_unlock_core: ALL PASS (crypto + vault + pattern + lockout + display + audioguard)\n");
    return 0;
}
