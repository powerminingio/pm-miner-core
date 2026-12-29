// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fan_rpm_limiter.cpp
 * @brief Fan-speed cap in RPM as a duty limit (see the header)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "fan_rpm_limiter.h"

namespace PMThermal
{

void FanRpmLimiter::setCap(uint16_t cap_rpm, uint16_t full_duty_rpm)
{
    cap_rpm_ = cap_rpm;
    full_duty_rpm_ = full_duty_rpm;
}

void FanRpmLimiter::sample(uint8_t duty_pct, uint16_t rpm)
{
    // The PID dithers by a percent around its point: that is steady.
    const uint8_t moved = (duty_pct > last_duty_pct_) ? static_cast<uint8_t>(duty_pct - last_duty_pct_)
                                                      : static_cast<uint8_t>(last_duty_pct_ - duty_pct);
    last_duty_pct_ = duty_pct;
    if (moved > 1U)
    {
        steady_samples_ = 0U;
        return;
    }
    if (steady_samples_ < kSteadySamples)
    {
        steady_samples_++;
        return;
    }
    if ((duty_pct == 0U) || (rpm < kMinLearnRpm))
    {
        return;
    }
    const float ratio = static_cast<float>(rpm) / static_cast<float>(duty_pct);
    rpm_per_pct_ = (rpm_per_pct_ <= 0.0f) ? ratio
                                          : (rpm_per_pct_ + (kRatioAlpha * (ratio - rpm_per_pct_)));
}

uint8_t FanRpmLimiter::limitPercent(uint8_t max_pct) const
{
    if (cap_rpm_ == 0U)
    {
        return max_pct;
    }
    const float ratio = (rpm_per_pct_ > 0.0f) ? rpm_per_pct_
                                              : (static_cast<float>(full_duty_rpm_) / 100.0f);
    if (ratio <= 0.0f)
    {
        return max_pct;
    }
    const float limit = (static_cast<float>(cap_rpm_) * kAimFraction) / ratio;
    // Rounded down: a percent too many would pass the cap.
    return (limit >= static_cast<float>(max_pct)) ? max_pct : static_cast<uint8_t>(limit);
}

} // namespace PMThermal
