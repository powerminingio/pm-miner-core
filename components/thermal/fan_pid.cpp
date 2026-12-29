// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fan_pid.cpp
 * @brief Fan speed PID with input filter and output slew limit
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "fan_pid.h"
#include <algorithm>
#include <cmath>

namespace PMThermal
{

FanPid::FanPid(float initial_output_pct) : output_pct_(initial_output_pct), filtered_c_(NAN)
{
}

float FanPid::filterInput(float temperature_c, float dt_s)
{
    if (!filter_valid_)
    {
        filtered_c_ = temperature_c;
        filter_valid_ = true;
        return temperature_c;
    }
    const float previous = filtered_c_;
    const float alpha = dt_s / (INPUT_TAU_S + dt_s);
    filtered_c_ = previous + (alpha * (temperature_c - previous));
    return previous;
}

float FanPid::step(float temperature_c, const FanPidParams &params)
{
    const float dt_s = std::max(0.001f, params.dt_s);
    const float previous_c = filterInput(temperature_c, dt_s);
    const float current = std::min(params.output_max, std::max(params.output_min, output_pct_));

    // Bumpless start: preload the integral so that at zero error the PID asks for the speed the fan
    // is already at. From 0 it would have to climb through the whole min-speed floor first, leaving
    // the fan at its floor until the die is well over target, then overshoot.
    if (!integral_seeded_)
    {
        integral_ = (params.ki > 0.0f) ? (current / params.ki) : 0.0f;
        integral_seeded_ = true;
    }

    // P, I and D all see the filtered value; D on the measurement, so a
    // setpoint change does not kick.
    const float derivative = (filtered_c_ - previous_c) / dt_s;
    const float error = filtered_c_ - params.target_temp_c;
    const float integral_candidate = integral_ + (error * dt_s);
    const float raw = (params.kp * error) + (params.ki * integral_candidate) +
                      (params.kd * derivative);

    const float wanted = std::min(params.output_max, std::max(params.output_min, raw));
    const float rise_limit = current + (SLEW_UP_PCT_PER_S * dt_s);
    const float fall_limit = current - (SLEW_DOWN_PCT_PER_S * dt_s);
    const float limited = std::min(rise_limit, std::max(fall_limit, wanted));

    // Anti-windup: hold the integral while the output cannot follow it,
    // either at a bound or held back by the slew limit, in the error's
    // direction.
    const bool saturated = ((raw > params.output_max) && (error > 0.0f)) ||
                           ((raw < params.output_min) && (error < 0.0f));
    const bool slewed = ((limited < wanted) && (error > 0.0f)) ||
                        ((limited > wanted) && (error < 0.0f));
    if (!saturated && !slewed)
    {
        integral_ = integral_candidate;
    }

    output_pct_ = limited;
    return output_pct_;
}

void FanPid::hold(float temperature_c, float output_pct, float dt_s)
{
    (void)filterInput(temperature_c, std::max(0.001f, dt_s));
    output_pct_ = output_pct;
}

void FanPid::reset(float output_pct)
{
    integral_ = 0.0f;
    integral_seeded_ = false;
    filtered_c_ = NAN;
    filter_valid_ = false;
    output_pct_ = output_pct;
}

void FanPid::rescaleIntegral(float old_ki, float new_ki)
{
    if ((new_ki > 0.0f) && std::isfinite(new_ki) && std::isfinite(old_ki))
    {
        integral_ = integral_ * (old_ki / new_ki);
    }
    else
    {
        integral_ = 0.0f;
    }
}

} // namespace PMThermal
