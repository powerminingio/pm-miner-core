// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file voltage_autotune_policy.h
 * @brief Raise the hash-rail voltage one regulator step while chip quality is below green
 *
 * Pure policy, one tick per second. After a step, a mode switch or a return to hashing it waits
 * settle_s, then averages judge_s quality samples (tumbling windows, no buffer). A window whose
 * mean is below min_quality raises the voltage by one step, never above the ceiling; green windows
 * add up to hold_s, after which the unit is settled. It only ever raises: the voltage it reaches is
 * saved as the unit's own floor for that mode (DvfsController::raiseAutotunedVoltage()).
 *
 * PowerSupervisor (components/supervision) reads the inputs on thermal_mon, applies a
 * raise and reports whether it took. The gateway reads the published status.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMCore
{

enum class AutotuneState : uint8_t
{
    IDLE,       ///< Not hashing at the mode's own clock (held, throttled, gated, no work)
    TUNING,     ///< Settling or judging a window; no green window yet at this voltage
    HOLDING,    ///< Green windows adding up to hold_s
    SETTLED,    ///< Green for hold_s with no step
    AT_CEILING  ///< Below green at the ceiling: nothing more to raise
};

/// "idle", "tuning", "holding", "settled", "at_ceiling"
const char *autotuneStateName(AutotuneState state);

struct AutotuneLimits
{
    uint32_t max_voltage_mv; ///< per-ASIC ceiling
    float min_quality;       ///< green: a window mean at or above this
    uint32_t settle_s;
    uint32_t judge_s;        ///< quality samples per window
    uint32_t hold_s;
    uint32_t step_mv;        ///< per-ASIC; 0 disables the policy
};

struct AutotuneInputs
{
    bool eligible;       ///< hashing at the mode's own clock: not held, gated or throttled
    uint32_t mode_index; ///< a change starts over
    float quality;       ///< lowest chip quality now; negative = no reading this second
    uint32_t voltage_mv; ///< per-ASIC setpoint now
};

struct AutotuneStep
{
    bool raise;          ///< apply target_mv, then call applied()
    uint32_t target_mv;
    float window_mean;   ///< the window that asked for it
};

/// What /api/status reports.
struct AutotuneStatus
{
    AutotuneState state;
    uint32_t voltage_mv;     ///< per-ASIC setpoint
    uint32_t max_voltage_mv; ///< per-ASIC ceiling
    float quality_mean;      ///< last judged window; negative = none yet
    uint32_t held_s;         ///< green time at this voltage
};

class VoltageAutotunePolicy
{
  public:
    void configure(const AutotuneLimits &limits);

    /// One 1 Hz pass.
    AutotuneStep tick(const AutotuneInputs &in);

    /// Whether the raise from tick() took. Either way the next window waits settle_s:
    /// a failed raise is asked for again by the next window below green.
    void applied(bool ok);

    AutotuneState state() const
    {
        return state_;
    }
    float lastWindowMean() const
    {
        return last_mean_;
    }
    uint32_t heldS() const
    {
        return held_s_;
    }

  private:
    void restart();

    AutotuneLimits limits_ = {};
    AutotuneState state_ = AutotuneState::IDLE;
    bool have_mode_ = false;
    uint32_t mode_index_ = 0U;
    uint32_t settle_left_s_ = 0U;
    float window_sum_ = 0.0f;
    uint32_t window_count_ = 0U;
    uint32_t held_s_ = 0U;
    float last_mean_ = -1.0f;
};

/// Publish the status (the 1 Hz driver; one per firmware).
void publishAutotuneStatus(const AutotuneStatus &status);

/// The last published status, from any task. IDLE with a 0 ceiling until the first publish.
AutotuneStatus autotuneStatus();

} // namespace PMCore
