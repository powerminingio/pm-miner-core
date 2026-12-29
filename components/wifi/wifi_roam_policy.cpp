// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_roam_policy.cpp
 * @brief Wi-Fi roaming decisions (pure; see the header for the policy)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "wifi_roam_policy.h"

namespace PMWifi
{

WifiRoamPolicy::WifiRoamPolicy()
    : samples_{}, count_(0U), next_(0U), sum_(0), scan_pending_(false), scan_since_ms_(0U),
      rescan_wait_(false), rescan_since_ms_(0U), holdoff_(false), holdoff_since_ms_(0U)
{
}

uint32_t WifiRoamPolicy::elapsed(uint32_t now_ms, uint32_t since_ms)
{
    return now_ms - since_ms; // unsigned: correct across a wrap
}

void WifiRoamPolicy::onOffline()
{
    count_ = 0U;
    next_ = 0U;
    sum_ = 0;
    scan_pending_ = false;
}

void WifiRoamPolicy::sample(int8_t rssi_dbm)
{
    if (count_ == kRoamWindowSamples)
    {
        sum_ = static_cast<int16_t>(sum_ - samples_[next_]);
    }
    else
    {
        count_++;
    }
    samples_[next_] = rssi_dbm;
    sum_ = static_cast<int16_t>(sum_ + rssi_dbm);
    next_ = static_cast<uint8_t>((next_ + 1U) % kRoamWindowSamples);
}

RoamAction WifiRoamPolicy::tick(uint32_t now_ms)
{
    if (scan_pending_)
    {
        if (elapsed(now_ms, scan_since_ms_) >= kRoamScanTimeoutMs)
        {
            scan_pending_ = false;
            rescan_wait_ = true;
            rescan_since_ms_ = now_ms;
        }
        return RoamAction::NONE;
    }

    // Weak: mean < threshold, compared as sums so nothing is rounded.
    const int16_t count = static_cast<int16_t>(count_);
    if ((count_ < kRoamWindowSamples) || (sum_ >= static_cast<int16_t>(kRoamWeakRssiDbm * count)))
    {
        return RoamAction::NONE;
    }
    if (rescan_wait_ && (elapsed(now_ms, rescan_since_ms_) < kRoamRescanMs))
    {
        return RoamAction::NONE;
    }
    if (holdoff_ && (elapsed(now_ms, holdoff_since_ms_) < kRoamHoldoffMs))
    {
        return RoamAction::NONE;
    }

    scan_pending_ = true;
    scan_since_ms_ = now_ms;
    return RoamAction::SCAN;
}

RoamAction WifiRoamPolicy::onScanResult(bool found, int8_t candidate_rssi_dbm,
                                        bool candidate_is_current, uint32_t now_ms)
{
    if (!scan_pending_)
    {
        return RoamAction::NONE;
    }
    scan_pending_ = false;

    // candidate >= mean + gain, as sums.
    const int16_t count = static_cast<int16_t>(count_);
    const bool stronger =
        (count_ > 0U) && (static_cast<int16_t>(candidate_rssi_dbm * count) >=
                          static_cast<int16_t>(sum_ + (kRoamMinGainDb * count)));
    if (found && !candidate_is_current && stronger)
    {
        onRoamed(now_ms);
        return RoamAction::ROAM;
    }

    rescan_wait_ = true;
    rescan_since_ms_ = now_ms;
    return RoamAction::NONE;
}

void WifiRoamPolicy::onRoamed(uint32_t now_ms)
{
    holdoff_ = true;
    holdoff_since_ms_ = now_ms;
}

int8_t WifiRoamPolicy::meanRssi() const
{
    if (count_ == 0U)
    {
        return 0;
    }
    return static_cast<int8_t>(sum_ / static_cast<int16_t>(count_));
}

} // namespace PMWifi
