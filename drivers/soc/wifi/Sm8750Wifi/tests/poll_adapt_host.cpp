// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include "../WifiPollAdapt.h"

using namespace sm8750wifi;

int main()
{
  // Disabled mode must always return exact legacy 2 ms cadence.
  assert(wifiAdaptivePollUs(false, 100000, 100000, true, true, true) == kWifiPollLegacyUs);
  assert(wifiAdaptivePollUs(false, 10000000, 100000, false, false, true) == kWifiPollLegacyUs);
  assert(wifiAdaptivePollUs(false, 100000, 0, false, false, false) == kWifiPollLegacyUs);

  // Not live: keep legacy 2 ms unless AWDL fast wake is active.
  assert(wifiAdaptivePollUs(true, 100000, 100000, false, false, false) == kWifiPollLegacyUs);
  assert(wifiAdaptivePollUs(true, 100000, 100000, true, false, false) == kWifiPollLegacyUs);
  assert(wifiAdaptivePollUs(true, 100000, 0, false, true, false) == kWifiPollAwdlUs);

  // Blocked TX ring always uses burst cadence (250 us) to reclaim WBM completions quickly.
  assert(wifiAdaptivePollUs(true, 99999999, 1000, true, false, true) == kWifiPollBurstUs);
  assert(wifiAdaptivePollUs(true, 99999999, 1000, true, true, true) == kWifiPollBurstUs);

  // AWDL fast wake uses 500 us when not TX-blocked.
  assert(wifiAdaptivePollUs(true, 99999999, 1000, false, true, true) == kWifiPollAwdlUs);

  // Uninitialized or non-monotonic clock defaults safely to 2 ms cool tier.
  assert(wifiAdaptivePollUs(true, 100000, 0, false, false, true) == kWifiPollCoolUs);
  assert(wifiAdaptivePollUs(true, 50000, 100000, false, false, true) == kWifiPollCoolUs);

  // Active traffic tiers & exact boundary transitions.
  const uint64_t t0 = 1000000;
  assert(wifiAdaptivePollUs(true, t0, t0, false, false, true) == kWifiPollBurstUs);
  assert(wifiAdaptivePollUs(true, t0 + 39999, t0, false, false, true) == kWifiPollBurstUs);
  assert(wifiAdaptivePollUs(true, t0 + 40000, t0, false, false, true) == kWifiPollWarmUs);
  assert(wifiAdaptivePollUs(true, t0 + 299999, t0, false, false, true) == kWifiPollWarmUs);
  assert(wifiAdaptivePollUs(true, t0 + 300000, t0, false, false, true) == kWifiPollCoolUs);
  assert(wifiAdaptivePollUs(true, t0 + 1999999, t0, false, false, true) == kWifiPollCoolUs);
  assert(wifiAdaptivePollUs(true, t0 + 2000000, t0, false, false, true) == kWifiPollIdleUs);
  assert(wifiAdaptivePollUs(true, t0 + 60000000, t0, false, false, true) == kWifiPollIdleUs);

  printf("WIFI_POLL_ADAPT_HOST_PASS\n");
  return 0;
}
