// SPDX-License-Identifier: BSD-2-Clause-Patent
// Derived from OPPO-Pad-Mini-macOS-Release OPDAudioSpinGuard.h (BSD-2-Clause-Patent).
// Zero-dependency C++17 state machine guarding `audiomxd` against the macOS 27.3
// UID-0 loginwindow 0ms-backoff CPU spin bug when console switches to loginwindow.

#pragma once

#include <cstdint>
#include <limits>
#include <string>

namespace elden_unlock {

struct AudioSpinGuardConfig {
    uint32_t spinThresholdPermille    = 300u;           // >= 30.0% of 1 CPU core
    uint32_t consecutiveSamplesToStop = 2u;             // >= 2 consecutive intervals above threshold
    uint64_t minSampleIntervalNs      = 250000000ULL;   // 250 ms minimum delta window
    uint64_t maxSampleIntervalNs      = 30000000000ULL; // 30 s max delta window
};

enum class AudioSpinAction : uint8_t {
    None = 0,
    StopTarget,
    ResumeTarget,
};

struct AudioSpinSample {
    uint64_t nowNs              = 0;
    bool     consoleIsUid0      = false;
    bool     touchAcquired      = false;
    int32_t  targetPid          = -1;
    uint64_t targetCpuTimeNs    = 0;
    bool     targetCpuTimeValid = true;
    bool     targetIsStopped    = false;
};

struct AudioSpinDecision {
    AudioSpinAction action          = AudioSpinAction::None;
    int32_t         actionPid       = -1;
    uint32_t        cpuPermille     = 0;
    uint32_t        consecutiveHigh = 0;
    bool            pausedByGuard   = false;
};

inline bool isConsoleAtLoginWindow(bool hasConsoleUser, uint32_t consoleUid, const std::string &consoleUser) {
    if (!hasConsoleUser || consoleUser.empty()) return true;
    if (consoleUser == "loginwindow") return true;
    return consoleUid == 0u;
}

inline bool isExpectedAudioMxdProcess(const std::string &comm, const std::string &execPath) {
    if (comm != "audiomxd") return false;
    if (execPath.empty()) return false;
    const size_t slash = execPath.find_last_of('/');
    const std::string base = (slash == std::string::npos) ? execPath : execPath.substr(slash + 1);
    return base == "audiomxd";
}

inline uint64_t machTicksToNs(uint64_t ticks, uint32_t numer, uint32_t denom) {
    if (ticks == 0 || numer == 0 || denom == 0) return 0;
    const unsigned __int128 prod = static_cast<unsigned __int128>(ticks) * static_cast<unsigned __int128>(numer);
    const unsigned __int128 ns = prod / static_cast<unsigned __int128>(denom);
    if (ns > static_cast<unsigned __int128>(std::numeric_limits<uint64_t>::max())) {
        return std::numeric_limits<uint64_t>::max();
    }
    return static_cast<uint64_t>(ns);
}

class AudioSpinGuard {
public:
    explicit AudioSpinGuard(const AudioSpinGuardConfig &cfg = AudioSpinGuardConfig{}) : cfg_(cfg) {
        if (cfg_.consecutiveSamplesToStop == 0u) cfg_.consecutiveSamplesToStop = 1u;
    }

    bool isPausedByGuard() const { return pausedByGuard_; }
    int32_t pausedPid() const { return pausedPid_; }
    uint32_t consecutiveHighSamples() const { return consecutiveHigh_; }
    uint32_t lastCpuPermille() const { return lastCpuPermille_; }

    bool shouldPoll(bool consoleIsUid0, bool touchAcquired) const {
        return consoleIsUid0 || touchAcquired || pausedByGuard_;
    }

    AudioSpinDecision onDaemonStartup(bool /*consoleIsUid0*/, int32_t liveTargetPid, bool liveTargetStopped) {
        resetSamplingState();
        pausedByGuard_ = false;
        pausedPid_ = -1;
        AudioSpinDecision d;
        if (liveTargetPid > 0 && liveTargetStopped) {
            d.action = AudioSpinAction::ResumeTarget;
            d.actionPid = liveTargetPid;
        }
        return d;
    }

    AudioSpinDecision onTouchRelease(int32_t liveTargetPid, bool liveTargetStopped = false) {
        resetSamplingState();
        AudioSpinDecision d;
        const bool wasPausedSamePid = (pausedByGuard_ && liveTargetPid > 0 && liveTargetPid == pausedPid_);
        pausedByGuard_ = false;
        pausedPid_ = -1;
        if (wasPausedSamePid || (liveTargetPid > 0 && liveTargetStopped)) {
            d.action = AudioSpinAction::ResumeTarget;
            d.actionPid = liveTargetPid;
        }
        return d;
    }

    AudioSpinDecision onConsoleUserChanged(bool consoleIsUid0, int32_t liveTargetPid, bool liveTargetStopped = false) {
        AudioSpinDecision d;
        if (!consoleIsUid0) {
            resetSamplingState();
            const bool wasPausedSamePid = (pausedByGuard_ && liveTargetPid > 0 && liveTargetPid == pausedPid_);
            pausedByGuard_ = false;
            pausedPid_ = -1;
            if (wasPausedSamePid || (liveTargetPid > 0 && liveTargetStopped)) {
                d.action = AudioSpinAction::ResumeTarget;
                d.actionPid = liveTargetPid;
            }
            return d;
        }
        d.pausedByGuard = pausedByGuard_;
        d.consecutiveHigh = consecutiveHigh_;
        d.cpuPermille = lastCpuPermille_;
        return d;
    }

    AudioSpinDecision onDaemonShutdown(int32_t liveTargetPid, bool liveTargetStopped = false) {
        resetSamplingState();
        AudioSpinDecision d;
        const bool wasPausedSamePid = (pausedByGuard_ && liveTargetPid > 0 && liveTargetPid == pausedPid_);
        pausedByGuard_ = false;
        pausedPid_ = -1;
        if (wasPausedSamePid || (liveTargetPid > 0 && liveTargetStopped)) {
            d.action = AudioSpinAction::ResumeTarget;
            d.actionPid = liveTargetPid;
        }
        return d;
    }

    void onStopSignalFailed() {
        pausedByGuard_ = false;
        pausedPid_ = -1;
        resetSamplingState();
    }

    AudioSpinDecision evaluateSample(const AudioSpinSample &s) {
        AudioSpinDecision d;
        if (!s.consoleIsUid0) {
            resetSamplingState();
            const bool wasPausedSamePid = (pausedByGuard_ && s.targetPid > 0 && s.targetPid == pausedPid_);
            pausedByGuard_ = false;
            pausedPid_ = -1;
            if (wasPausedSamePid || (s.targetPid > 0 && s.targetIsStopped)) {
                d.action = AudioSpinAction::ResumeTarget;
                d.actionPid = s.targetPid;
            }
            return d;
        }
        if (s.targetPid <= 0) {
            resetSamplingState();
            pausedByGuard_ = false;
            pausedPid_ = -1;
            return d;
        }
        if (pausedByGuard_) {
            if (s.targetPid != pausedPid_) {
                pausedByGuard_ = false;
                pausedPid_ = -1;
                if (s.targetCpuTimeValid) setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
                else resetSamplingState();
                return d;
            }
            if (s.targetCpuTimeValid && hasBaseline_ && s.targetCpuTimeNs > lastCpuTimeNs_) {
                pausedByGuard_ = false;
                pausedPid_ = -1;
                setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
                return d;
            }
            d.pausedByGuard = true;
            d.cpuPermille = lastCpuPermille_;
            return d;
        }
        if (!s.targetCpuTimeValid) return d;
        if (!hasBaseline_ || s.targetPid != trackedPid_ ||
            s.nowNs <= lastSampleNs_ || s.targetCpuTimeNs < lastCpuTimeNs_) {
            setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
            return d;
        }
        const uint64_t dtNs = s.nowNs - lastSampleNs_;
        if (dtNs < cfg_.minSampleIntervalNs) {
            d.consecutiveHigh = consecutiveHigh_;
            d.cpuPermille = lastCpuPermille_;
            return d;
        }
        if (dtNs > cfg_.maxSampleIntervalNs) {
            setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
            return d;
        }
        const uint64_t dCpuNs = s.targetCpuTimeNs - lastCpuTimeNs_;
        const unsigned __int128 permille128 =
            (static_cast<unsigned __int128>(dCpuNs) * 1000u) / static_cast<unsigned __int128>(dtNs);
        const uint32_t permille = (permille128 > static_cast<unsigned __int128>(std::numeric_limits<uint32_t>::max()))
            ? std::numeric_limits<uint32_t>::max()
            : static_cast<uint32_t>(permille128);

        lastSampleNs_ = s.nowNs;
        lastCpuTimeNs_ = s.targetCpuTimeNs;
        lastCpuPermille_ = permille;

        if (permille >= cfg_.spinThresholdPermille) {
            ++consecutiveHigh_;
            if (consecutiveHigh_ >= cfg_.consecutiveSamplesToStop) {
                pausedByGuard_ = true;
                pausedPid_ = s.targetPid;
                consecutiveHigh_ = 0u;
                d.action = AudioSpinAction::StopTarget;
                d.actionPid = s.targetPid;
                d.cpuPermille = permille;
                d.consecutiveHigh = 0u;
                d.pausedByGuard = true;
                return d;
            }
        } else {
            consecutiveHigh_ = 0u;
        }
        d.cpuPermille = permille;
        d.consecutiveHigh = consecutiveHigh_;
        d.pausedByGuard = false;
        return d;
    }

private:
    void setBaseline(int32_t pid, uint64_t nowNs, uint64_t cpuTimeNs) {
        trackedPid_ = pid;
        lastSampleNs_ = nowNs;
        lastCpuTimeNs_ = cpuTimeNs;
        hasBaseline_ = true;
        consecutiveHigh_ = 0u;
        lastCpuPermille_ = 0u;
    }

    void resetSamplingState() {
        trackedPid_ = -1;
        lastSampleNs_ = 0;
        lastCpuTimeNs_ = 0;
        hasBaseline_ = false;
        consecutiveHigh_ = 0u;
        lastCpuPermille_ = 0u;
    }

    AudioSpinGuardConfig cfg_;
    int32_t  trackedPid_      = -1;
    uint64_t lastSampleNs_    = 0;
    uint64_t lastCpuTimeNs_   = 0;
    bool     hasBaseline_     = false;
    uint32_t consecutiveHigh_ = 0u;
    uint32_t lastCpuPermille_ = 0u;
    bool     pausedByGuard_   = false;
    int32_t  pausedPid_       = -1;
};

} // namespace elden_unlock
