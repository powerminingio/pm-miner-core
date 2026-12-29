// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fan_rpm_limiter.h
 * @brief Turns a fan-speed cap in RPM into a duty limit, from the fan's own tach
 *
 * Pure arithmetic (no RTOS, no I/O). A PWM fan's speed follows its duty nearly in proportion, so
 * the ratio measured at whatever duty the fan runs gives the duty that makes the cap, and it
 * corrects itself as the duty closes in on it. It is learned per unit, because fans of one type
 * differ. Until it is known, and on a fan without a tach, the board's own figure for full duty
 * stands in.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMThermal
{

class FanRpmLimiter
{
  public:
    /// The duty must hold this long before its RPM counts: the rotor follows with a lag.
    static constexpr uint8_t kSteadySamples = 5U;
    /// Aim this far under the cap: the tach counts 30 RPM steps in its 1 s window.
    static constexpr float kAimFraction = 0.99f;
    /// Slower than this is a stall or no signal, not a speed to learn from.
    static constexpr uint16_t kMinLearnRpm = 300U;

    /**
     * @param cap_rpm       Cap in RPM; 0 = no cap
     * @param full_duty_rpm What 100 % duty is taken to make until the tach has answered
     */
    void setCap(uint16_t cap_rpm, uint16_t full_duty_rpm);

    /// One reading a second: the duty the fan was given and the RPM it measured.
    void sample(uint8_t duty_pct, uint16_t rpm);

    /// Highest duty that keeps the fan at or under the cap, at most @p max_pct.
    uint8_t limitPercent(uint8_t max_pct) const;

    bool capped() const
    {
        return cap_rpm_ != 0U;
    }

  private:
    static constexpr float kRatioAlpha = 1.0f / 16.0f;

    uint16_t cap_rpm_ = 0U;
    uint16_t full_duty_rpm_ = 0U;
    float rpm_per_pct_ = 0.0f; ///< measured; 0 = not yet
    uint8_t last_duty_pct_ = 0U;
    uint8_t steady_samples_ = 0U;
};

} // namespace PMThermal
