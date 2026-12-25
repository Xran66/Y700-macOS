// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace sm8750wifi {

constexpr uint32_t kWifiPollLegacyUs = 2000;
constexpr uint32_t kWifiPollBurstUs = 250;
constexpr uint32_t kWifiPollAwdlUs = 500;
constexpr uint32_t kWifiPollWarmUs = 1000;
constexpr uint32_t kWifiPollCoolUs = 2000;
constexpr uint32_t kWifiPollIdleUs = 6000;

constexpr uint64_t kWifiIdleBurstThresholdUs = 40000;   // 40 ms active request/response or stream
constexpr uint64_t kWifiIdleWarmThresholdUs = 300000;   // 300 ms warm tail
constexpr uint64_t kWifiIdleCoolThresholdUs = 2000000;  // 2 s quiet window before deep-idle 6 ms poll

inline uint32_t wifiAdaptivePollUs(bool enabled, uint64_t nowUs, uint64_t lastTrafficUs,
                                   bool blocked, bool awdlFast, bool live)
{
  if (!enabled) return kWifiPollLegacyUs;
  if (!live) return awdlFast ? kWifiPollAwdlUs : kWifiPollLegacyUs;
  if (blocked) return kWifiPollBurstUs;
  if (awdlFast) return kWifiPollAwdlUs;
  if (!lastTrafficUs || nowUs < lastTrafficUs) return kWifiPollCoolUs;
  const uint64_t idleUs = nowUs - lastTrafficUs;
  if (idleUs < kWifiIdleBurstThresholdUs) return kWifiPollBurstUs;
  if (idleUs < kWifiIdleWarmThresholdUs) return kWifiPollWarmUs;
  if (idleUs < kWifiIdleCoolThresholdUs) return kWifiPollCoolUs;
  return kWifiPollIdleUs;
}

}  // namespace sm8750wifi
