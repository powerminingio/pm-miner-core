// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_health_policy.cpp
 * @brief Hash-engine watchdog and recovery ladder
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "asic_health_policy.h"

namespace PMCore
{

AsicHealthPolicy::AsicHealthPolicy()
    : start_at_vr_cycle_(false), level_(0U), latched_(false), no_nonces_(false),
      degraded_(false), maintenance_failed_(false), consecutive_failures_(0U), retry_at_s_(0U),
      reboot_pending_(false), grace_until_s_(kAsicHealthGraceS), window_open_(false),
      window_start_s_(0U), hash_sum_(0U), hash_samples_(0U),
      healthy_since_s_(0U), silent_since_nonces_(0U), silent_expected_milli_(0U),
      hw_window_open_(false), hw_window_start_s_(0U),
      hw_window_errors_(0U), hw_window_nonces_(0U), hw_high_(false), hw_pct_(-1)
{
}

void AsicHealthPolicy::setStartAtVrCycle(bool start_at_vr_cycle)
{
    start_at_vr_cycle_ = start_at_vr_cycle;
}

void AsicHealthPolicy::onArmed(uint32_t now_s)
{
    grace_until_s_ = now_s + kAsicHealthGraceS;
    window_open_ = false;
    hw_window_open_ = false;
}

void AsicHealthPolicy::onActionResult(bool ok, uint32_t now_s)
{
    if (ok)
    {
        consecutive_failures_ = 0U;
        retry_at_s_ = 0U;
        maintenance_failed_ = false;
        return;
    }

    maintenance_failed_ = true;
    window_open_ = false;
    if (consecutive_failures_ < 0xFFU)
    {
        consecutive_failures_ = static_cast<uint8_t>(consecutive_failures_ + 1U);
    }
    if (consecutive_failures_ >= kAsicHealthMaxFailures)
    {
        retry_at_s_ = 0U;
        reboot_pending_ = true;
    }
    else
    {
        retry_at_s_ = now_s + kAsicHealthRetryS;
    }
}

void AsicHealthPolicy::restartWindow(uint32_t now_s)
{
    window_open_ = true;
    window_start_s_ = now_s;
    hash_sum_ = 0U;
    hash_samples_ = 0U;
}

AsicHealthAction AsicHealthPolicy::escalate(uint8_t recovery_reboots)
{
    uint8_t next = static_cast<uint8_t>(level_ + 1U);
    if ((level_ == 0U) && start_at_vr_cycle_)
    {
        next = 2U;
    }

    if ((next >= 4U) || ((next == 3U) && (recovery_reboots >= kAsicHealthMaxRecoveryReboots)))
    {
        level_ = 4U;
        latched_ = true;
        return AsicHealthAction::LATCH;
    }
    level_ = next;
    if (next == 1U)
    {
        return AsicHealthAction::REINIT;
    }
    if (next == 2U)
    {
        return AsicHealthAction::REINIT_VR;
    }
    return AsicHealthAction::REBOOT;
}

void AsicHealthPolicy::updateHwErrors(const AsicHealthSample &sample)
{
    if (!sample.mining || (sample.now_s < grace_until_s_))
    {
        hw_window_open_ = false;
        return;
    }
    if (!hw_window_open_)
    {
        hw_window_open_ = true;
        hw_window_start_s_ = sample.now_s;
        hw_window_errors_ = sample.hw_errors;
        hw_window_nonces_ = sample.valid_nonces;
        return;
    }
    if ((sample.now_s - hw_window_start_s_) < kAsicHwErrorWindowS)
    {
        return;
    }

    // Running counters: a reset (driver re-init) reads as a drop, which is
    // treated as zero for this window rather than as a huge wrap.
    const uint32_t errors =
        (sample.hw_errors >= hw_window_errors_) ? (sample.hw_errors - hw_window_errors_) : 0U;
    const uint32_t nonces = (sample.valid_nonces >= hw_window_nonces_)
                                ? (sample.valid_nonces - hw_window_nonces_)
                                : 0U;
    const uint64_t events = static_cast<uint64_t>(errors) + static_cast<uint64_t>(nonces);
    if (events >= kAsicHwErrorMinEvents)
    {
        hw_pct_ = static_cast<int32_t>((static_cast<uint64_t>(errors) * 100U) / events);
        if (static_cast<uint32_t>(hw_pct_) > kAsicHwErrorRaisePct)
        {
            hw_high_ = true;
        }
        else if (static_cast<uint32_t>(hw_pct_) < kAsicHwErrorClearPct)
        {
            hw_high_ = false;
        }
        else
        {
            // Between the thresholds: keep the last verdict.
        }
    }
    hw_window_start_s_ = sample.now_s;
    hw_window_errors_ = sample.hw_errors;
    hw_window_nonces_ = sample.valid_nonces;
}

bool AsicHealthPolicy::hwErrorRateHigh() const
{
    return hw_high_;
}

int32_t AsicHealthPolicy::hwErrorPct() const
{
    return hw_pct_;
}

AsicHealthAction AsicHealthPolicy::tick(const AsicHealthSample &sample, uint8_t recovery_reboots)
{
    updateHwErrors(sample);
    if (latched_)
    {
        return AsicHealthAction::NONE;
    }

    if (reboot_pending_)
    {
        reboot_pending_ = false;
        level_ = 2U;
        return escalate(recovery_reboots);
    }
    if ((retry_at_s_ != 0U) && (sample.now_s >= retry_at_s_))
    {
        retry_at_s_ = 0U;
        return AsicHealthAction::REINIT_VR;
    }

    if (!sample.mining || (sample.now_s < grace_until_s_) || (retry_at_s_ != 0U))
    {
        window_open_ = false;
        return AsicHealthAction::NONE;
    }
    if (!window_open_)
    {
        restartWindow(sample.now_s);
        silent_since_nonces_ = sample.valid_nonces;
        silent_expected_milli_ = 0U;
        return AsicHealthAction::NONE;
    }

    hash_sum_ += sample.hashrate_hps;
    hash_samples_++;
    if ((sample.now_s - window_start_s_) < kAsicHealthWindowS)
    {
        return AsicHealthAction::NONE;
    }

    const uint64_t mean = (hash_samples_ != 0U) ? (hash_sum_ / hash_samples_) : 0U;
    const bool no_nonces = judgeSilence(sample, mean);
    bool degraded = false;
    if ((sample.nominal_hps != 0U) && (hash_samples_ != 0U))
    {
        degraded = (mean * 100U) < (sample.nominal_hps * kAsicHealthDegradedPct);
    }
    no_nonces_ = no_nonces;
    degraded_ = degraded && !no_nonces;

    if (no_nonces || degraded)
    {
        healthy_since_s_ = 0U;
        window_open_ = false;
        return escalate(recovery_reboots);
    }

    if (healthy_since_s_ == 0U)
    {
        healthy_since_s_ = window_start_s_;
    }
    if ((sample.now_s - healthy_since_s_) >= kAsicHealthLadderResetS)
    {
        level_ = 0U;
    }
    restartWindow(sample.now_s);
    return AsicHealthAction::NONE;
}

bool AsicHealthPolicy::judgeSilence(const AsicHealthSample &sample, uint64_t mean_hps)
{
    if (sample.valid_nonces != silent_since_nonces_)
    {
        silent_since_nonces_ = sample.valid_nonces;
        silent_expected_milli_ = 0U;
        return false;
    }
    if (sample.hit_difficulty == 0U)
    {
        // Unknown hit difficulty: one silent window is enough.
        return true;
    }

    // Nonces expected in this window at the hit difficulty: hashes / (difficulty x 2^32),
    // counted in thousandths so a slow chip on a high difficulty still adds up.
    const uint64_t rate_hps = (sample.nominal_hps != 0U) ? sample.nominal_hps : mean_hps;
    const uint64_t hashes = rate_hps * static_cast<uint64_t>(sample.now_s - window_start_s_);
    const uint64_t hashes_per_milli =
        (static_cast<uint64_t>(sample.hit_difficulty) << 32U) / 1000U;
    const uint64_t expected_milli = hashes / hashes_per_milli;
    if (expected_milli > (UINT64_MAX - silent_expected_milli_))
    {
        silent_expected_milli_ = UINT64_MAX;
    }
    else
    {
        silent_expected_milli_ += expected_milli;
    }
    return silent_expected_milli_ >= (kAsicHealthMinExpectedNonces * 1000U);
}

void AsicHealthPolicy::restartMining(uint32_t now_s)
{
    const bool start_at_vr_cycle = start_at_vr_cycle_;
    *this = AsicHealthPolicy();
    start_at_vr_cycle_ = start_at_vr_cycle;
    onArmed(now_s);
}

bool AsicHealthPolicy::noNonces() const
{
    return no_nonces_;
}

bool AsicHealthPolicy::degraded() const
{
    return degraded_;
}

bool AsicHealthPolicy::maintenanceFailed() const
{
    return maintenance_failed_;
}

bool AsicHealthPolicy::latched() const
{
    return latched_;
}

uint8_t AsicHealthPolicy::level() const
{
    return level_;
}

bool AsicHealthPolicy::stableFor(uint32_t now_s, uint32_t seconds) const
{
    return (healthy_since_s_ != 0U) && ((now_s - healthy_since_s_) >= seconds);
}

} // namespace PMCore
