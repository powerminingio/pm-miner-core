// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fan_pid.h
 * @brief Fan speed PID with input filter and output slew limit
 *
 * Pure arithmetic (no RTOS, no I/O) so it can be unit-tested on the host.
 * ThermalController feeds it the controlling zone's temperature once per poll.
 *
 * Why the filter and the slew limit: the controlling sensor is often coarse (the SiC450 reads whole
 * degrees C) and sits right at the target, so its reading flips by one LSB every few seconds. With
 * the derivative on the raw reading, each flip would kick the fan by Kp + Kd/dt points for one
 * poll. The EMA turns that dither into a smooth sub-degree value, and the slew limit bounds how
 * fast the fan can audibly change whatever the gains are.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMThermal
{

/**
 * @brief Per-cycle PID parameters (taken from ThermalConfig each call)
 */
struct FanPidParams
{
    float target_temp_c; ///< Setpoint (degrees C)
    float kp;            ///< Proportional gain (percent per degree C)
    float ki;            ///< Integral gain (percent per degree C second)
    float kd;            ///< Derivative gain (percent per degree C per second)
    float output_min;    ///< Lowest output (percent)
    float output_max;    ///< Highest output (percent)
    float dt_s;          ///< Cycle period (seconds, > 0)
};

/**
 * @brief Filtered, slew-limited PID for fan speed
 */
class FanPid
{
public:
    /** Time constant of the EMA on the input temperature (seconds). */
    static constexpr float INPUT_TAU_S = 8.0f;
    /** Fastest output rise (percent per second). */
    static constexpr float SLEW_UP_PCT_PER_S = 2.0f;
    /** Fastest output fall (percent per second). */
    static constexpr float SLEW_DOWN_PCT_PER_S = 1.0f;

    /**
     * @param initial_output_pct Output the fan is at before the first step
     */
    explicit FanPid(float initial_output_pct);

    /**
     * @brief Run one cycle
     *
     * @param temperature_c Controlling temperature (finite)
     * @param params Gains, bounds and period
     * @return Output in percent, within [output_min, output_max], not rounded
     */
    float step(float temperature_c, const FanPidParams &params);

    /**
     * @brief Track the temperature while something else forces the output
     *
     * Used while a safety path holds the fan (critical temperature). The
     * filter keeps following the input and the output state is set to
     * @p output_pct, so leaving the safety path ramps from there. The
     * integral does not accumulate.
     */
    void hold(float temperature_c, float output_pct, float dt_s);

    /**
     * @brief Forget the filter; ramp on from @p output_pct
     *
     * The integral is re-seeded on the next step so that, at zero error, the
     * PID asks for the speed the fan is at (bumpless).
     */
    void reset(float output_pct);

    /**
     * @brief Keep the integral's contribution continuous across a Ki change
     *
     * Ki * integral is what the integral adds to the output; rescaling the
     * accumulator keeps that term unchanged, so a retune does not jump.
     */
    void rescaleIntegral(float old_ki, float new_ki);

    /** @brief Current (unrounded) output state in percent */
    float output() const
    {
        return output_pct_;
    }

    /** @brief Current filtered temperature (NAN before the first sample) */
    float filteredTemperature() const
    {
        return filtered_c_;
    }

private:
    /** Advance the EMA; returns the previous filtered value. */
    float filterInput(float temperature_c, float dt_s);

    float output_pct_;
    float filtered_c_;
    float integral_ = 0.0f;
    bool filter_valid_ = false;
    bool integral_seeded_ = false;
};

} // namespace PMThermal
