// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file voltage_autotune_policy.cpp
 * @brief Voltage autotune policy (see the header)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "voltage_autotune_policy.h"
#include <atomic>
#include <cmath>
#include <cstring>

namespace PMCore
{

const char *autotuneStateName(AutotuneState state)
{
    switch (state)
    {
    case AutotuneState::TUNING:
        return "tuning";
    case AutotuneState::HOLDING:
        return "holding";
    case AutotuneState::SETTLED:
        return "settled";
    case AutotuneState::AT_CEILING:
        return "at_ceiling";
    case AutotuneState::IDLE:
    default:
        return "idle";
    }
}

void VoltageAutotunePolicy::configure(const AutotuneLimits &limits)
{
    limits_ = limits;
    have_mode_ = false;
    state_ = AutotuneState::IDLE;
}

void VoltageAutotunePolicy::restart()
{
    settle_left_s_ = limits_.settle_s;
    window_sum_ = 0.0f;
    window_count_ = 0U;
    held_s_ = 0U;
    state_ = AutotuneState::TUNING;
}

AutotuneStep VoltageAutotunePolicy::tick(const AutotuneInputs &in)
{
    AutotuneStep step = {false, 0U, -1.0f};
    if (!in.eligible || (limits_.step_mv == 0U) || (limits_.judge_s == 0U))
    {
        // Held, gated, throttled or no work: a window must not span it, nor a hold.
        state_ = AutotuneState::IDLE;
        return step;
    }
    if (!have_mode_ || (in.mode_index != mode_index_))
    {
        have_mode_ = true;
        mode_index_ = in.mode_index;
        restart();
    }
    else if (state_ == AutotuneState::IDLE)
    {
        restart();
    }
    else
    {
        // Carrying on.
    }

    if (settle_left_s_ > 0U)
    {
        settle_left_s_--;
        return step;
    }
    if (std::isnan(in.quality) || (in.quality < 0.0f))
    {
        return step; // no reading this second: the window waits for one
    }
    window_sum_ += in.quality;
    window_count_++;
    if (window_count_ < limits_.judge_s)
    {
        return step;
    }

    const float mean = window_sum_ / static_cast<float>(window_count_);
    last_mean_ = mean;
    window_sum_ = 0.0f;
    window_count_ = 0U;
    if (mean >= limits_.min_quality)
    {
        if (held_s_ < limits_.hold_s)
        {
            held_s_ += limits_.judge_s;
        }
        state_ = (held_s_ >= limits_.hold_s) ? AutotuneState::SETTLED : AutotuneState::HOLDING;
        return step;
    }

    held_s_ = 0U;
    if (in.voltage_mv >= limits_.max_voltage_mv)
    {
        state_ = AutotuneState::AT_CEILING;
        return step;
    }
    const uint32_t target = in.voltage_mv + limits_.step_mv;
    step.raise = true;
    step.target_mv = (target > limits_.max_voltage_mv) ? limits_.max_voltage_mv : target;
    step.window_mean = mean;
    state_ = AutotuneState::TUNING;
    return step;
}

void VoltageAutotunePolicy::applied(bool ok)
{
    (void)ok;
    settle_left_s_ = limits_.settle_s;
}

// ===== published status =====

namespace
{
std::atomic<uint8_t> s_state{static_cast<uint8_t>(AutotuneState::IDLE)};
std::atomic<uint32_t> s_voltage_mv{0U};
std::atomic<uint32_t> s_max_voltage_mv{0U};
std::atomic<uint32_t> s_quality_bits{0xBF800000U}; // -1.0f
std::atomic<uint32_t> s_held_s{0U};
} // namespace

void publishAutotuneStatus(const AutotuneStatus &status)
{
    uint32_t bits = 0U;
    static_assert(sizeof(bits) == sizeof(status.quality_mean), "float is 32 bits");
    std::memcpy(&bits, &status.quality_mean, sizeof(bits));
    s_state.store(static_cast<uint8_t>(status.state), std::memory_order_relaxed);
    s_voltage_mv.store(status.voltage_mv, std::memory_order_relaxed);
    s_max_voltage_mv.store(status.max_voltage_mv, std::memory_order_relaxed);
    s_quality_bits.store(bits, std::memory_order_relaxed);
    s_held_s.store(status.held_s, std::memory_order_relaxed);
}

AutotuneStatus autotuneStatus()
{
    AutotuneStatus status = {};
    status.state = static_cast<AutotuneState>(s_state.load(std::memory_order_relaxed));
    status.voltage_mv = s_voltage_mv.load(std::memory_order_relaxed);
    status.max_voltage_mv = s_max_voltage_mv.load(std::memory_order_relaxed);
    const uint32_t bits = s_quality_bits.load(std::memory_order_relaxed);
    std::memcpy(&status.quality_mean, &bits, sizeof(bits));
    status.held_s = s_held_s.load(std::memory_order_relaxed);
    return status;
}

} // namespace PMCore
